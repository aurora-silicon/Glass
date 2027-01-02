/* SPDX-License-Identifier: MIT */
/*
 * AppleCentauriHfpAudio: the device, the headsets and the pump.
 *
 * Headsets.  The profile driver publishes one HCI-bypass interface per paired
 * hands-free device, also while it is switched off.  The PnP callback only
 * records arrivals and removals in a small table; a work item opens and closes
 * the interfaces to match.  Opening one tells the profile driver this side does
 * 16 kHz as well (so a headset that has mSBC gets a wideband link, and others
 * one with CVSD, which the controller converts to PCM), reads whether the
 * service-level connection is up, and keeps a connection-status request
 * pending, which completes when that changes.  The endpoints then go to a
 * connected headset (hfp_pick_headset).
 *
 * Streaming.  A stream's prepare opens the voice link (STREAM_OPEN, counted
 * across the render and capture streams) and starts the pump; its release
 * undoes both.  The pump is a system thread woken every few milliseconds by
 * a high-resolution timer.  Each pass it advances the render ring into the
 * render FIFO, trades SCO packets with AppleCentauriBluetooth (each received
 * packet answered by one of the same size from the render FIFO), and
 * advances the capture ring out of the capture FIFO.
 *
 * Locks.  Lock (a wait lock) covers the open headsets, which of them has the
 * endpoints, and the STREAM_OPEN count, and is held across the profile driver's
 * IOCTLs.  InterfaceLock (a wait lock) covers the interface table.  StreamLock
 * (a spin lock) covers the streams' positions and rings, which the pump touches
 * at DISPATCH.  Order: Lock, then InterfaceLock or StreamLock; nothing holds
 * StreamLock while it waits.
 */

#include <initguid.h>

#include "AppleCentauriHfpAudio.h"

#include <wdmguid.h>
#include <bthhfpddi.h>

#include "CentauriBluetoothIoctl.h"

/* Exported by ntoskrnl and declared by ntifs.h, but not this WDK's ntddk.h. */
NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(
    HANDLE Handle,
    BOOLEAN Alertable,
    PLARGE_INTEGER Timeout
    );

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD HfpEvtDeviceAdd;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP HfpEvtDeviceCleanup;
static EVT_WDF_DEVICE_PREPARE_HARDWARE HfpEvtPrepareHardware;
static EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT HfpEvtSelfManagedIoInit;
static EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP HfpEvtSelfManagedIoCleanup;
static EVT_WDF_WORKITEM HfpEvtWork;
static EVT_WDF_REQUEST_COMPLETION_ROUTINE HfpStatusComplete;
static DRIVER_NOTIFICATION_CALLBACK_ROUTINE HfpInterfaceChange;
static KSTART_ROUTINE HfpPumpThread;
static EXT_CALLBACK HfpPumpTimer;

#define HFP_LOG(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_INFO_LEVEL, "AppleCentauriHfpAudio: " fmt "\n", \
               __VA_ARGS__)

/* The profile driver's IOCTLs.  STREAM_OPEN sets up the voice link with the
 * headset and can take seconds; the rest answer at once. */
#define HFP_PROFILE_IOCTL_MS   5000u
#define HFP_STREAM_OPEN_MS     60000u
/* The transport's IOCTLs never wait. */
#define HFP_TRANSPORT_IOCTL_MS 200u

/* --------------------------------------------------------------- IOCTLs -- */

static NTSTATUS HfpIoctl(WDFIOTARGET Target, BOOLEAN Internal, ULONG Code, PVOID In,
                         ULONG InLength, PVOID Out, ULONG OutLength, ULONG TimeoutMs,
                         PULONG_PTR Bytes)
{
    WDF_MEMORY_DESCRIPTOR in;
    WDF_MEMORY_DESCRIPTOR out;
    WDF_REQUEST_SEND_OPTIONS options;
    ULONG_PTR bytes = 0;
    NTSTATUS status;

    if (In != NULL)
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, In, InLength);
    if (Out != NULL)
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&out, Out, OutLength);
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(TimeoutMs));

    if (Internal)
        status = WdfIoTargetSendInternalIoctlSynchronously(
            Target, NULL, Code, In != NULL ? &in : NULL, Out != NULL ? &out : NULL,
            &options, &bytes);
    else
        status = WdfIoTargetSendIoctlSynchronously(
            Target, NULL, Code, In != NULL ? &in : NULL, Out != NULL ? &out : NULL,
            &options, &bytes);
    if (Bytes != NULL)
        *Bytes = bytes;
    return status;
}

/* ---------------------------------------------------- connection status -- */

static VOID HfpStatusComplete(WDFREQUEST Request, WDFIOTARGET Target,
                              PWDF_REQUEST_COMPLETION_PARAMS Params, WDFCONTEXT Context)
{
    PHFP_HEADSET h = (PHFP_HEADSET)Context;

    UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(Target);

    h->StatusResult = Params->IoStatus.Status;
    InterlockedExchange(&h->StatusDone, 1);
    WdfWorkItemEnqueue(h->Adapter->WorkItem);
    /* Last: once idle, the request may be sent again or deleted. */
    KeSetEvent(&h->StatusIdle, IO_NO_INCREMENT, FALSE);
}

/* Sends the pending connection-status request.  Lock held. */
static VOID HfpStatusSendLocked(PHFP_HEADSET h)
{
    WDF_REQUEST_REUSE_PARAMS reuse;
    NTSTATUS status;

    if (h->StatusRequest == NULL || h->Target == NULL || ReadAcquire(&h->Adapter->Stopping) != 0)
        return;

    /* The work item can get here before the last completion is through: its
     * KeSetEvent must not mark the request sent below as idle. */
    (VOID)KeWaitForSingleObject(&h->StatusIdle, Executive, KernelMode, FALSE, NULL);

    WDF_REQUEST_REUSE_PARAMS_INIT(&reuse, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);
    status = WdfRequestReuse(h->StatusRequest, &reuse);
    if (!NT_SUCCESS(status))
        return;

    h->StatusImmediate = FALSE; /* answer when it changes */
    h->StatusConnected = FALSE;
    status = WdfIoTargetFormatRequestForIoctl(h->Target, h->StatusRequest,
                                              IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE,
                                              h->StatusIn, NULL, h->StatusOut, NULL);
    if (!NT_SUCCESS(status)) {
        HFP_LOG("connection status request not formatted: %08x", status);
        return;
    }
    WdfRequestSetCompletionRoutine(h->StatusRequest, HfpStatusComplete, h);

    KeClearEvent(&h->StatusIdle);
    if (!WdfRequestSend(h->StatusRequest, h->Target, WDF_NO_SEND_OPTIONS)) {
        KeSetEvent(&h->StatusIdle, IO_NO_INCREMENT, FALSE);
        HFP_LOG("connection status request not sent: %08x",
                WdfRequestGetStatus(h->StatusRequest));
    }
}

/* Lock held.  Looks at a completed status request and sends the next one. */
static VOID HfpStatusTakeLocked(PHFP_HEADSET h)
{
    NTSTATUS status;

    if (h->Target == NULL || InterlockedExchange(&h->StatusDone, 0) == 0)
        return;

    status = h->StatusResult;
    if (NT_SUCCESS(status)) {
        h->Connected = h->StatusConnected ? TRUE : FALSE;
        HfpStatusSendLocked(h);
    } else if (status != STATUS_CANCELLED) {
        /* Not re-sent: the interface is most likely going away, and its
         * removal closes it here. */
        HFP_LOG("connection status failed: %08x", status);
    }
}

/* ------------------------------------------------------------ headsets -- */

/* NarrowbandOnly = 1 in the service's Parameters key keeps every link at CVSD,
 * to tell a fault of the wideband path from one of the link. */
static BOOLEAN HfpNarrowbandOnly(VOID)
{
    DECLARE_CONST_UNICODE_STRING(name, L"NarrowbandOnly");
    WDFKEY key;
    ULONG value = 0;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ,
                                                       WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return FALSE;
    if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value)))
        value = 0;
    WdfRegistryClose(key);
    return value != 0u ? TRUE : FALSE;
}

/* Lock held.  Opens the profile driver of one headset; the interface name is
 * already in OpenName. */
static NTSTATUS HfpOpenLocked(PHFP_HEADSET h, ULONG Arrival, USHORT Length)
{
    PHFP_ADAPTER a = h->Adapter;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_TARGET_OPEN_PARAMS open;
    BTHHFP_AUDIO_DEVICE_CAPABILTIES caps;
    UNICODE_STRING link;
    WDFIOTARGET target = NULL;
    BOOL immediate = TRUE;
    BOOL connected = FALSE;
    NTSTATUS status;

    link.Buffer = a->OpenName;
    link.Length = Length;
    link.MaximumLength = (USHORT)sizeof(a->OpenName);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = a->Device;
    status = WdfIoTargetCreate(a->Device, &attributes, &target);
    if (!NT_SUCCESS(status))
        return status;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &link, STANDARD_RIGHTS_ALL);
    status = WdfIoTargetOpen(target, &open);
    if (!NT_SUCCESS(status))
        goto fail;

    /* The profile driver then offers the headset mSBC next to CVSD.  Which of
     * the two a link got is in its air mode, so nothing here depends on it.
     * Older profile drivers do not know the IOCTL and stay with CVSD. */
    BTHHFP_AUDIO_DEVICE_CAPABILTIES_INIT(&caps);
    caps.Supports16kHzSampling = HfpNarrowbandOnly() ? FALSE : TRUE;
    status = HfpIoctl(target, FALSE, IOCTL_BTHHFP_DEVICE_INDICATE_AUDIO_DEVICE_CAPABILITIES,
                      &caps, sizeof(caps), NULL, 0, HFP_PROFILE_IOCTL_MS, NULL);
    if (!NT_SUCCESS(status))
        HFP_LOG("capabilities not taken: %08x", status);

    status = HfpIoctl(target, FALSE, IOCTL_BTHHFP_DEVICE_GET_CONNECTION_STATUS_UPDATE,
                      &immediate, sizeof(immediate), &connected, sizeof(connected),
                      HFP_PROFILE_IOCTL_MS, NULL);
    if (!NT_SUCCESS(status))
        goto fail;

    /* The request kept pending; a child of the target, so it goes with it. */
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = target;
    status = WdfRequestCreate(&attributes, target, &h->StatusRequest);
    if (!NT_SUCCESS(status))
        goto fail;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = h->StatusRequest;
    status = WdfMemoryCreatePreallocated(&attributes, &h->StatusImmediate,
                                         sizeof(h->StatusImmediate), &h->StatusIn);
    if (!NT_SUCCESS(status))
        goto fail;
    status = WdfMemoryCreatePreallocated(&attributes, &h->StatusConnected,
                                         sizeof(h->StatusConnected), &h->StatusOut);
    if (!NT_SUCCESS(status))
        goto fail;

    h->Target = target;
    h->TargetArrival = Arrival;
    h->Connected = connected ? TRUE : FALSE;
    HfpStatusSendLocked(h);
    HFP_LOG("headset %u opened, %s", (ULONG)(h - a->Headsets),
            connected ? "connected" : "not connected");
    return STATUS_SUCCESS;

fail:
    h->StatusRequest = NULL;
    h->StatusIn = NULL;
    h->StatusOut = NULL;
    WdfObjectDelete(target); /* closes it and deletes its children */
    return status;
}

/* Lock held.  Takes the endpoints away from the headset that has them. */
static VOID HfpDeactivateLocked(PHFP_ADAPTER a)
{
    PHFP_HEADSET h = a->Active;

    if (h == NULL)
        return;
    InterlockedExchange(&a->Plugged, 0);

    /* Streams still prepared lose their reference to this link; their
     * release will not close it a second time. */
    WdfSpinLockAcquire(a->StreamLock);
    if (a->RenderStream != NULL)
        a->RenderStream->Opened = FALSE;
    if (a->CaptureStream != NULL)
        a->CaptureStream->Opened = FALSE;
    WdfSpinLockRelease(a->StreamLock);
    if (a->StreamOpenSent)
        (VOID)HfpIoctl(h->Target, FALSE, IOCTL_BTHHFP_STREAM_CLOSE, NULL, 0, NULL, 0,
                       HFP_PROFILE_IOCTL_MS, NULL);
    a->StreamOpens = 0;
    a->StreamOpenSent = FALSE;
    a->Active = NULL;
    HFP_LOG("headset %u gave the endpoints up", (ULONG)(h - a->Headsets));
}

/* Lock held. */
static VOID HfpCloseLocked(PHFP_HEADSET h)
{
    PHFP_ADAPTER a = h->Adapter;

    if (h->Target == NULL)
        return;
    if (a->Active == h)
        HfpDeactivateLocked(a);

    (VOID)WdfRequestCancelSentRequest(h->StatusRequest);
    (VOID)KeWaitForSingleObject(&h->StatusIdle, Executive, KernelMode, FALSE, NULL);
    InterlockedExchange(&h->StatusDone, 0);

    WdfObjectDelete(h->Target);
    h->Target = NULL;
    h->TargetArrival = 0;
    h->Connected = FALSE;
    h->StatusRequest = NULL;
    h->StatusIn = NULL;
    h->StatusOut = NULL;
    HFP_LOG("headset %u closed", (ULONG)(h - a->Headsets));
}

/* Lock held.  Brings one headset in line with its interface. */
static VOID HfpFollowInterfaceLocked(PHFP_HEADSET h)
{
    PHFP_ADAPTER a = h->Adapter;
    BOOLEAN present;
    BOOLEAN failed;
    ULONG arrival;
    USHORT length;
    NTSTATUS status;

    WdfWaitLockAcquire(a->InterfaceLock, NULL);
    present = h->Present;
    failed = h->Failed;
    arrival = h->Arrival;
    length = h->Length;
    RtlCopyMemory(a->OpenName, h->Name, length);
    WdfWaitLockRelease(a->InterfaceLock);

    if (h->Target != NULL && (!present || h->TargetArrival != arrival))
        HfpCloseLocked(h);
    if (h->Target != NULL || !present || failed)
        return;

    status = HfpOpenLocked(h, arrival, length);
    if (!NT_SUCCESS(status)) {
        HFP_LOG("headset %u not opened: %08x", (ULONG)(h - a->Headsets), status);
        WdfWaitLockAcquire(a->InterfaceLock, NULL);
        if (h->Arrival == arrival)
            h->Failed = TRUE;
        WdfWaitLockRelease(a->InterfaceLock);
    }
}

/* Brings the headsets in line with their interfaces and their last status,
 * and the endpoints in line with the headsets. */
static VOID HfpReconcile(PHFP_ADAPTER a)
{
    PHFP_HEADSET before;
    BOOLEAN notify;
    uint32_t connected = 0;
    uint32_t current;
    uint32_t pick;
    ULONG i;

    WdfWaitLockAcquire(a->Lock, NULL);
    before = a->Active;

    if (ReadAcquire(&a->Stopping) != 0) {
        for (i = 0; i < HFP_MAX_HEADSETS; i++)
            HfpCloseLocked(&a->Headsets[i]);
        goto out;
    }

    for (i = 0; i < HFP_MAX_HEADSETS; i++) {
        PHFP_HEADSET h = &a->Headsets[i];

        HfpStatusTakeLocked(h);
        HfpFollowInterfaceLocked(h);
        if (h->Target != NULL && h->Connected)
            connected |= 1u << i;
    }

    current = a->Active != NULL ? (uint32_t)(a->Active - a->Headsets) : HFP_NO_HEADSET;
    pick = hfp_pick_headset(connected, current, a->PumpUsers != 0);
    if (pick != current) {
        HfpDeactivateLocked(a);
        if (pick != HFP_NO_HEADSET) {
            a->Active = &a->Headsets[pick];
            InterlockedExchange(&a->Plugged, 1);
            HFP_LOG("headset %u has the endpoints", pick);
        }
    }

out:
    notify = (a->Active != before) ? TRUE : FALSE;
    WdfWaitLockRelease(a->Lock);
    if (notify)
        HfpAcxNotifyJacks(a);
}

static VOID HfpEvtWork(WDFWORKITEM WorkItem)
{
    HfpReconcile(HfpGetAdapter((WDFDEVICE)WdfWorkItemGetParentObject(WorkItem)));
}

/* PASSIVE_LEVEL.  Records the change; the work item acts on it. */
static NTSTATUS HfpInterfaceChange(PVOID NotificationStructure, PVOID Context)
{
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION n =
        (PDEVICE_INTERFACE_CHANGE_NOTIFICATION)NotificationStructure;
    PHFP_ADAPTER a = (PHFP_ADAPTER)Context;
    ULONG match = HFP_NO_HEADSET;
    ULONG unused = HFP_NO_HEADSET;
    BOOLEAN arrival;
    USHORT length;
    ULONG i;

    if (ReadAcquire(&a->Stopping) != 0 || n->SymbolicLinkName == NULL)
        return STATUS_SUCCESS;
    if (IsEqualGUID(&n->Event, &GUID_DEVICE_INTERFACE_ARRIVAL))
        arrival = TRUE;
    else if (IsEqualGUID(&n->Event, &GUID_DEVICE_INTERFACE_REMOVAL))
        arrival = FALSE;
    else
        return STATUS_SUCCESS;

    length = n->SymbolicLinkName->Length;
    if (length == 0u || (length & 1u) != 0u ||
        length > (HFP_LINK_NAME_CHARS - 1u) * sizeof(WCHAR))
        return STATUS_SUCCESS;

    WdfWaitLockAcquire(a->InterfaceLock, NULL);
    for (i = 0; i < HFP_MAX_HEADSETS; i++) {
        PHFP_HEADSET e = &a->Headsets[i];
        UNICODE_STRING name;

        name.Buffer = e->Name;
        name.Length = e->Length;
        name.MaximumLength = (USHORT)sizeof(e->Name);
        if (e->Length != 0u && RtlEqualUnicodeString(&name, n->SymbolicLinkName, TRUE)) {
            match = i;
            break;
        }
        if (!e->Present && (unused == HFP_NO_HEADSET || e->Length == 0u))
            unused = i;
    }

    if (arrival) {
        if (match == HFP_NO_HEADSET)
            match = unused;
        if (match != HFP_NO_HEADSET) {
            PHFP_HEADSET e = &a->Headsets[match];

            if (++a->Arrivals == 0u)
                a->Arrivals = 1u;
            RtlCopyMemory(e->Name, n->SymbolicLinkName->Buffer, length);
            e->Length = length;
            e->Arrival = a->Arrivals;
            e->Failed = FALSE;
            e->Present = TRUE;
        }
    } else if (match != HFP_NO_HEADSET) {
        a->Headsets[match].Present = FALSE;
    }
    WdfWaitLockRelease(a->InterfaceLock);

    if (match != HFP_NO_HEADSET)
        WdfWorkItemEnqueue(a->WorkItem);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------- transport -- */

static VOID HfpTransportClose(PHFP_ADAPTER a)
{
    if (a->Pump.Transport != NULL) {
        WdfObjectDelete(a->Pump.Transport);
        a->Pump.Transport = NULL;
    }
}

static NTSTATUS HfpTransportOpen(PHFP_ADAPTER a)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_TARGET_OPEN_PARAMS open;
    WDFIOTARGET target = NULL;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(name, L"\\Device\\AppleCentauriBluetooth");

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = a->Device;
    status = WdfIoTargetCreate(a->Device, &attributes, &target);
    if (!NT_SUCCESS(status))
        return status;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &name, GENERIC_READ | GENERIC_WRITE);
    status = WdfIoTargetOpen(target, &open);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(target);
        return status;
    }
    a->Pump.Transport = target;
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------------- pump -- */

/* StreamLock held.  Completes the packets the position crossed.  Under the
 * lock on purpose: the stream's cleanup takes it to unhook the stream, so the
 * stream cannot go away mid-call.  ACX allows this at DISPATCH_LEVEL. */
static VOID HfpNotifyCrossed(PHFP_STREAM s, ULONGLONG Old, ULONGLONG Now)
{
    ULONGLONG packet;

    for (packet = Old / s->PacketSize; packet < s->Position / s->PacketSize; packet++) {
        s->LastPacketQpc = Now;
        (VOID)AcxRtStreamNotifyPacketComplete(s->Stream, packet, Now);
    }
}

static VOID HfpPumpRing(PHFP_ADAPTER a, BOOLEAN Render, ULONGLONG Now)
{
    PHFP_PUMP p = &a->Pump;
    HFP_FIFO *fifo = Render ? &p->RenderFifo : &p->CaptureFifo;
    PHFP_STREAM s;

    WdfSpinLockAcquire(a->StreamLock);
    s = Render ? a->RenderStream : a->CaptureStream;
    if (s != NULL && s->ResetFifo) {
        hfp_fifo_reset(fifo, HFP_FIFO_TARGET, HFP_FIFO_LIMIT);
        s->ResetFifo = FALSE;
    }
    if (s != NULL && s->Running && s->PacketCount != 0u && s->PacketSize != 0u) {
        ULONGLONG old = s->Position;
        uint32_t due = hfp_clock_due(&s->Clock, Now, (uint64_t)a->QpcFrequency.QuadPart,
                                     HFP_CLOCK_MAX_GAP_MS);

        if (Render)
            s->Position = hfp_rt_render(&s->Gate, s->Buffers, s->PacketCount, s->PacketSize,
                                        old, due, fifo);
        else
            s->Position = hfp_rt_capture(s->Buffers, s->PacketCount, s->PacketSize, old,
                                         due, fifo);
        HfpNotifyCrossed(s, old, Now);
    }
    WdfSpinLockRelease(a->StreamLock);
}

/* Counts the packets in a WRITE batch from `Offset` on: the ones not taken. */
static ULONG HfpCountPackets(const uint8_t *Buffer, size_t Offset, size_t Length)
{
    uint16_t handle;
    uint8_t status;
    uint8_t payload;
    ULONG count = 0;
    size_t n;

    while (Offset < Length &&
           (n = hfp_sco_parse(Buffer + Offset, Length - Offset, &handle, &status,
                              &payload)) != 0u) {
        count++;
        Offset += n;
    }
    return count;
}

/* Sends the WRITE batch; FALSE if the transport failed. */
static BOOLEAN HfpScoFlush(PHFP_ADAPTER a, size_t *TxLength)
{
    PHFP_PUMP p = &a->Pump;
    ULONG taken = 0;
    NTSTATUS status;

    if (*TxLength == 0u)
        return TRUE;
    status = HfpIoctl(p->Transport, TRUE, IOCTL_CEN_BT_SCO_WRITE, p->Tx, (ULONG)*TxLength,
                      &taken, sizeof(taken), HFP_TRANSPORT_IOCTL_MS, NULL);
    if (status == STATUS_INVALID_PARAMETER || status == STATUS_INVALID_DEVICE_STATE) {
        /* The first packet was refused: the link changed under the batch.
         * The next STATE resynchronises; nothing to tear down. */
        p->Session.TxRefused += HfpCountPackets(p->Tx, 0, *TxLength);
    } else if (!NT_SUCCESS(status)) {
        *TxLength = 0;
        return FALSE;
    } else {
        size_t done = taken < *TxLength ? taken : *TxLength;
        ULONG refused = HfpCountPackets(p->Tx, done, *TxLength);

        p->Session.TxRefused += refused;
        p->Session.TxPackets += HfpCountPackets(p->Tx, 0, *TxLength) - refused;
    }
    *TxLength = 0;
    return TRUE;
}

static VOID HfpPumpSco(PHFP_ADAPTER a, ULONGLONG Now)
{
    PHFP_PUMP p = &a->Pump;
    CEN_BT_SCO_STATE state;
    ULONG_PTR got;
    size_t tx = 0;
    size_t n;
    NTSTATUS status;
    ULONG i;

    if (p->Transport == NULL) {
        if (Now < p->TransportRetryQpc)
            return;
        if (!NT_SUCCESS(HfpTransportOpen(a))) {
            p->TransportRetryQpc =
                Now + (ULONGLONG)a->QpcFrequency.QuadPart * HFP_TRANSPORT_RETRY_MS / 1000u;
            return;
        }
    }

    RtlZeroMemory(&state, sizeof(state));
    status = HfpIoctl(p->Transport, TRUE, IOCTL_CEN_BT_SCO_STATE, NULL, 0, &state,
                      sizeof(state), HFP_TRANSPORT_IOCTL_MS, &got);
    if (!NT_SUCCESS(status) || got < sizeof(state) ||
        state.Version != CEN_BT_SCO_STATE_VERSION) {
        HfpTransportClose(a);
        p->TransportRetryQpc =
            Now + (ULONGLONG)a->QpcFrequency.QuadPart * HFP_TRANSPORT_RETRY_MS / 1000u;
        return;
    }
    if (hfp_sco_session_sync(&p->Session, state.Ready != 0u && state.Up != 0u, state.Handle,
                             state.AirMode, state.Generation)) {
        /* Audio queued for one link is not played on the next. */
        hfp_fifo_reset(&p->RenderFifo, HFP_FIFO_TARGET, HFP_FIFO_LIMIT);
        hfp_fifo_reset(&p->CaptureFifo, HFP_FIFO_TARGET, HFP_FIFO_LIMIT);
    }
    if (!p->Session.Up)
        return;

    while ((n = hfp_sco_prime(&p->Session, p->Tx + tx, sizeof(p->Tx) - tx)) != 0u)
        tx += n;

    for (i = 0; i < HFP_READS_PER_PASS; i++) {
        size_t off = 0;

        status = HfpIoctl(p->Transport, TRUE, IOCTL_CEN_BT_SCO_READ, NULL, 0, p->Rx,
                          sizeof(p->Rx), HFP_TRANSPORT_IOCTL_MS, &got);
        if (!NT_SUCCESS(status))
            goto broken;
        if (got == 0u || got > sizeof(p->Rx))
            break;

        while (off < got) {
            uint16_t handle;
            uint8_t pstatus;
            uint8_t payload;
            uint8_t answer;
            size_t len = hfp_sco_parse(p->Rx + off, got - off, &handle, &pstatus, &payload);

            if (len == 0u)
                break;
            answer = hfp_sco_rx(&p->Session, p->Rx + off, len, &p->CaptureFifo);
            if (answer != 0u) {
                if (sizeof(p->Tx) - tx < HFP_SCO_HEADER_BYTES + (size_t)answer &&
                    !HfpScoFlush(a, &tx))
                    goto broken;
                tx += hfp_sco_tx(&p->Session, answer, &p->RenderFifo, p->Tx + tx,
                                 sizeof(p->Tx) - tx);
            }
            off += len;
        }
        if (sizeof(p->Rx) - got >= CEN_BT_SCO_PACKET_MAX)
            break; /* room for another packet went unused: nothing more queued */
    }
    if (HfpScoFlush(a, &tx))
        return;

broken:
    HfpTransportClose(a);
    p->TransportRetryQpc =
        Now + (ULONGLONG)a->QpcFrequency.QuadPart * HFP_TRANSPORT_RETRY_MS / 1000u;
}

static VOID HfpPumpTimer(PEX_TIMER Timer, PVOID Context)
{
    PHFP_ADAPTER a = (PHFP_ADAPTER)Context;

    UNREFERENCED_PARAMETER(Timer);
    KeSetEvent(&a->Pump.Tick, IO_NO_INCREMENT, FALSE);
}

/* What the voice link carried, in the device key as VoiceLinkV1 (the words are
 * at hfp_sco_session_record): how a call went can be told after it. */
static VOID HfpPumpRecord(PHFP_ADAPTER a)
{
    DECLARE_CONST_UNICODE_STRING(name, L"VoiceLinkV1");
    uint32_t record[HFP_RECORD_WORDS];
    WDFKEY key;

    hfp_sco_session_record(&a->Pump.Session, record);
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(a->Device, PLUGPLAY_REGKEY_DEVICE,
                                             KEY_READ | KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES,
                                             &key)))
        return;
    (VOID)WdfRegistryAssignValue(key, &name, REG_BINARY, sizeof(record), record);
    WdfRegistryClose(key);
}

static VOID HfpPumpThread(PVOID Context)
{
    PHFP_ADAPTER a = (PHFP_ADAPTER)Context;
    PHFP_PUMP p = &a->Pump;
    PVOID events[2];
    LARGE_INTEGER timeout;
    NTSTATUS status;

    events[0] = &p->Stop;
    events[1] = &p->Tick;
    (VOID)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);

    hfp_sco_session_init(&p->Session);
    hfp_fifo_reset(&p->RenderFifo, HFP_FIFO_TARGET, HFP_FIFO_LIMIT);
    hfp_fifo_reset(&p->CaptureFifo, HFP_FIFO_TARGET, HFP_FIFO_LIMIT);
    p->TransportRetryQpc = 0;

    for (;;) {
        ULONGLONG now;

        timeout.QuadPart = -(LONGLONG)HFP_PUMP_TIMEOUT_MS * 10000;
        status = KeWaitForMultipleObjects(2, events, WaitAny, Executive, KernelMode, FALSE,
                                          &timeout, NULL);
        if (status == STATUS_WAIT_0)
            break;

        now = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
        HfpPumpRing(a, TRUE, now);
        HfpPumpSco(a, now);
        HfpPumpRing(a, FALSE, now);
    }

    HfpTransportClose(a);
    HfpPumpRecord(a);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* Lock held. */
static NTSTATUS HfpPumpStart(PHFP_ADAPTER a)
{
    PHFP_PUMP p = &a->Pump;
    OBJECT_ATTRIBUTES attributes;
    HANDLE handle;
    NTSTATUS status;

    if (p->Thread != NULL)
        return STATUS_SUCCESS;

    KeClearEvent(&p->Stop);
    KeClearEvent(&p->Tick);
    p->Timer = ExAllocateTimer(HfpPumpTimer, a, EX_TIMER_HIGH_RESOLUTION);
    if (p->Timer == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, &attributes, NULL, NULL,
                                  HfpPumpThread, a);
    if (!NT_SUCCESS(status))
        goto fail;
    status = ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                       (PVOID *)&p->Thread, NULL);
    if (!NT_SUCCESS(status)) {
        /* Cannot wait for it without the object: stop it and let it go. */
        KeSetEvent(&p->Stop, IO_NO_INCREMENT, FALSE);
        (VOID)ZwWaitForSingleObject(handle, FALSE, NULL);
        ZwClose(handle);
        p->Thread = NULL;
        goto fail;
    }
    ZwClose(handle);

    (VOID)ExSetTimer(p->Timer, -(LONGLONG)HFP_PUMP_PERIOD_US * 10,
                     (LONGLONG)HFP_PUMP_PERIOD_US * 10, NULL);
    return STATUS_SUCCESS;

fail:
    (VOID)ExDeleteTimer(p->Timer, TRUE, TRUE, NULL);
    p->Timer = NULL;
    return status;
}

/* PASSIVE_LEVEL; Lock held, or the device is going away. */
static VOID HfpPumpStop(PHFP_ADAPTER a)
{
    PHFP_PUMP p = &a->Pump;

    if (p->Timer != NULL) {
        (VOID)ExDeleteTimer(p->Timer, TRUE, TRUE, NULL);
        p->Timer = NULL;
    }
    if (p->Thread != NULL) {
        KeSetEvent(&p->Stop, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(p->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(p->Thread);
        p->Thread = NULL;
    }
}

/* ------------------------------------------------------------- streams -- */

NTSTATUS HfpStreamAcquire(PHFP_ADAPTER Adapter, PHFP_STREAM Stream)
{
    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN opened;
    BOOLEAN pumped;

    WdfWaitLockAcquire(Adapter->Lock, NULL);
    if (Adapter->Active == NULL || ReadAcquire(&Adapter->Stopping) != 0) {
        status = STATUS_DEVICE_NOT_READY;
        goto out;
    }

    WdfSpinLockAcquire(Adapter->StreamLock);
    opened = Stream->Opened;
    pumped = Stream->Pumped;
    WdfSpinLockRelease(Adapter->StreamLock);

    if (!opened) {
        if (Adapter->StreamOpens == 0) {
            /* Sets up the voice link; busy means it is up already. */
            status = HfpIoctl(Adapter->Active->Target, FALSE, IOCTL_BTHHFP_STREAM_OPEN,
                              NULL, 0, NULL, 0, HFP_STREAM_OPEN_MS, NULL);
            if (status == STATUS_DEVICE_BUSY)
                status = STATUS_SUCCESS;
            if (!NT_SUCCESS(status)) {
                HFP_LOG("stream open failed: %08x", status);
                goto out;
            }
            Adapter->StreamOpenSent = TRUE;
        }
        Adapter->StreamOpens++;
        WdfSpinLockAcquire(Adapter->StreamLock);
        Stream->Opened = TRUE;
        WdfSpinLockRelease(Adapter->StreamLock);
    }

    if (!pumped) {
        if (Adapter->PumpUsers == 0) {
            status = HfpPumpStart(Adapter);
            if (!NT_SUCCESS(status)) {
                HFP_LOG("pump not started: %08x", status);
                goto out; /* the caller's release undoes the open */
            }
        }
        Adapter->PumpUsers++;
        WdfSpinLockAcquire(Adapter->StreamLock);
        Stream->Pumped = TRUE;
        WdfSpinLockRelease(Adapter->StreamLock);
    }

out:
    WdfWaitLockRelease(Adapter->Lock);
    return status;
}

VOID HfpStreamRelease(PHFP_ADAPTER Adapter, PHFP_STREAM Stream)
{
    BOOLEAN opened;
    BOOLEAN pumped;

    WdfWaitLockAcquire(Adapter->Lock, NULL);

    WdfSpinLockAcquire(Adapter->StreamLock);
    opened = Stream->Opened;
    pumped = Stream->Pumped;
    Stream->Opened = FALSE;
    Stream->Pumped = FALSE;
    WdfSpinLockRelease(Adapter->StreamLock);

    if (opened && Adapter->StreamOpens > 0 && --Adapter->StreamOpens == 0 &&
        Adapter->StreamOpenSent) {
        if (Adapter->Active != NULL)
            (VOID)HfpIoctl(Adapter->Active->Target, FALSE, IOCTL_BTHHFP_STREAM_CLOSE, NULL,
                           0, NULL, 0, HFP_PROFILE_IOCTL_MS, NULL);
        Adapter->StreamOpenSent = FALSE;
    }
    if (pumped && Adapter->PumpUsers > 0 && --Adapter->PumpUsers == 0) {
        HfpPumpStop(Adapter);
        /* A connected headset may have waited for this stream to go. */
        if (Adapter->Active == NULL && ReadAcquire(&Adapter->Stopping) == 0)
            WdfWorkItemEnqueue(Adapter->WorkItem);
    }

    WdfWaitLockRelease(Adapter->Lock);
}

/* -------------------------------------------------------------- device -- */

static NTSTATUS HfpEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw,
                                      WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);

    /* ACX takes circuits only here.  The jacks say whether a headset is there. */
    return HfpAcxCreateCircuits(HfpGetAdapter(Device));
}

static NTSTATUS HfpEvtSelfManagedIoInit(WDFDEVICE Device)
{
    PHFP_ADAPTER a = HfpGetAdapter(Device);
    NTSTATUS status;

    InterlockedExchange(&a->Stopping, 0);
    status = IoRegisterPlugPlayNotification(
        EventCategoryDeviceInterfaceChange,
        PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
        (PVOID)&GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS,
        WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(Device)), HfpInterfaceChange, a,
        &a->NotificationEntry);
    if (!NT_SUCCESS(status))
        HFP_LOG("interface notification not registered: %08x", status);
    return status;
}

static VOID HfpEvtSelfManagedIoCleanup(WDFDEVICE Device)
{
    PHFP_ADAPTER a = HfpGetAdapter(Device);
    ULONG i;

    InterlockedExchange(&a->Stopping, 1);
    if (a->NotificationEntry != NULL) {
        (VOID)IoUnregisterPlugPlayNotificationEx(a->NotificationEntry);
        a->NotificationEntry = NULL;
    }
    WdfWorkItemFlush(a->WorkItem);

    WdfWaitLockAcquire(a->Lock, NULL);
    for (i = 0; i < HFP_MAX_HEADSETS; i++)
        HfpCloseLocked(&a->Headsets[i]);
    WdfWaitLockRelease(a->Lock);

    /* A status completion during the close may have queued one more pass. */
    WdfWorkItemFlush(a->WorkItem);
    HfpAcxNotifyJacks(a);
}

static VOID HfpEvtDeviceCleanup(WDFOBJECT Object)
{
    /* Streams are gone by now and released the pump; this is the backstop. */
    HfpPumpStop(HfpGetAdapter((WDFDEVICE)Object));
}

static NTSTATUS HfpEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attributes;
    ACX_DEVICEINIT_CONFIG acxInit;
    ACX_DEVICE_CONFIG acxDevice;
    WDF_WORKITEM_CONFIG work;
    WDFDEVICE device;
    PHFP_ADAPTER a;
    NTSTATUS status;
    ULONG i;

    UNREFERENCED_PARAMETER(Driver);

    ACX_DEVICEINIT_CONFIG_INIT(&acxInit);
    status = AcxDeviceInitInitialize(Init, &acxInit);
    if (!NT_SUCCESS(status))
        return status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = HfpEvtPrepareHardware;
    pnp.EvtDeviceSelfManagedIoInit = HfpEvtSelfManagedIoInit;
    pnp.EvtDeviceSelfManagedIoCleanup = HfpEvtSelfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, HFP_ADAPTER);
    attributes.EvtCleanupCallback = HfpEvtDeviceCleanup;
    status = WdfDeviceCreate(&Init, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    a = HfpGetAdapter(device);
    a->Device = device;
    for (i = 0; i < HFP_MAX_HEADSETS; i++) {
        a->Headsets[i].Adapter = a;
        KeInitializeEvent(&a->Headsets[i].StatusIdle, NotificationEvent, TRUE);
    }
    (VOID)KeQueryPerformanceCounter(&a->QpcFrequency);
    KeInitializeEvent(&a->Pump.Stop, NotificationEvent, FALSE);
    KeInitializeEvent(&a->Pump.Tick, SynchronizationEvent, FALSE);

    ACX_DEVICE_CONFIG_INIT(&acxDevice);
    status = AcxDeviceInitialize(device, &acxDevice);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWaitLockCreate(&attributes, &a->Lock);
    if (!NT_SUCCESS(status))
        return status;
    status = WdfWaitLockCreate(&attributes, &a->InterfaceLock);
    if (!NT_SUCCESS(status))
        return status;
    status = WdfSpinLockCreate(&attributes, &a->StreamLock);
    if (!NT_SUCCESS(status))
        return status;

    /* Before the notification is registered: it can fire during registration. */
    WDF_WORKITEM_CONFIG_INIT(&work, HfpEvtWork);
    work.AutomaticSerialization = FALSE;
    status = WdfWorkItemCreate(&work, &attributes, &a->WorkItem);
    if (!NT_SUCCESS(status))
        return status;

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    ACX_DRIVER_CONFIG acxConfig;
    WDFDRIVER driver;
    NTSTATUS status;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&config, HfpEvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config,
                             &driver);
    if (!NT_SUCCESS(status))
        return status;

    ACX_DRIVER_CONFIG_INIT(&acxConfig);
    return AcxDriverInitialize(driver, &acxConfig);
}
