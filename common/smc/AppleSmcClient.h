/* SPDX-License-Identifier: MIT */
#ifndef AURORA_COMMON_SMC_CLIENT_H
#define AURORA_COMMON_SMC_CLIENT_H

/*
 * Header-only kernel client transport for AppleSmcGpio's diagnostic IOCTL
 * surface on GUID_DEVINTERFACE_APPLE_SMC.
 *
 * Backed by common/pnp/AppleDeviceHandle.h whenever a PDRIVER_OBJECT is
 * available (automatically via WdfDriverWdmGetDriverObject(WdfGetDriver())
 * for all KMDF drivers, or explicitly via AppleSmcClientOpenEx for WDM
 * drivers) so GUID_TARGET_DEVICE_QUERY_REMOVE / REMOVE_COMPLETE releases the
 * handle cleanly and live updates of AppleSmcGpio never require a reboot.
 *
 * Failure modes addressed (written before code; repo AGENTS.md):
 *   S1  Zero-initialized callers (RtlZeroMemory without AppleSmcClientInit):
 *       DevInitialized lazily initializes APPLE_DEVICE_HANDLE before use.
 *   S2  Legacy callers passing raw (Client.DeviceObject, Client.FileObject) to
 *       AppleSmcClientCallIrp while PnP QUERY_REMOVE runs concurrently: a
 *       lock-free per-TU slot table pins the client and acquires Dev.Lock
 *       around the IRP without dereferencing stale pointers (H2, ABA-safe).
 *   S3  Stack-allocated callers returning on failed Open without Close: if a
 *       fresh Open fails after registering a PnP notice (H6), Close runs
 *       before returning so no registration outlives the stack frame (H8).
 *   S4  Reopen without intervening Close: SlotRegister unregisters any prior
 *       slot for the same Client first.
 *   S5  STATUS_UNSUCCESSFUL (SMC key-not-found) never drops the handle; only
 *       transport/removal failures drop it (keeping the H9 registration).
 *   S6  Non-WDF drivers calling 3-arg AppleSmcClientOpen without a DriverObject
 *       keep working via direct fallback until migrated to AppleSmcClientOpenEx.
 *
 * PASSIVE_LEVEL only for Open/OpenEx/Drop/Close/Call/CallHandle/OneShot/CallIrp.
 */

#if !defined(_NTDDK_) && !defined(_WDMDDK_) && !defined(_NTIFS_)
#include <ntddk.h>
#endif

#include "AppleSmcDiagProtocol.h"

/*
 * AppleCentauriBus uses a hermetically-verified build receipt
 * (tools/internal/driver/build-apple-centauri.py + tests/e2e/centauri-build.py)
 * whose manifest pins exact repo headers and only performs a short-lived
 * one-shot IOCTL_INTERNAL_APPLE_SMC_N1_RESET without caching the SMC handle.
 * Keep AppleDeviceHandle.h enabled everywhere else (all persistent SMC
 * clients: AppleSmcBattery, AppleSmcButtons, AppleSmcSensors, etc.).
 */
#if !defined(CEN_PLATFORM_VERSION) && (!defined(__has_include) || __has_include("../pnp/AppleDeviceHandle.h"))
#define APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE 1
#include "../pnp/AppleDeviceHandle.h"
#else
#define APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE 0
#endif

typedef struct _APPLE_SMC_CLIENT {
    HANDLE Handle;
    PFILE_OBJECT FileObject;
    PDEVICE_OBJECT DeviceObject;
    BOOLEAN Open;
#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    BOOLEAN DevInitialized;
    BOOLEAN UseDeviceHandle;
    ULONG SlotIndex; /* 1-based index into per-TU tracking table; 0 = untracked */
    APPLE_DEVICE_HANDLE Dev;
#endif
} APPLE_SMC_CLIENT, *PAPPLE_SMC_CLIENT;

#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE

#define APPLE_SMC_CLIENT_MAX_SLOTS 16u

typedef struct _APPLE_SMC_CLIENT_SLOT {
    volatile LONG State; /* 0 = free, 1 = transitioning, >= 2 = live (2 + active CallIrp) */
    PAPPLE_SMC_CLIENT Client;
    PDEVICE_OBJECT DeviceObject;
    PFILE_OBJECT FileObject;
} APPLE_SMC_CLIENT_SLOT;

static APPLE_SMC_CLIENT_SLOT gAppleSmcClientSlots[APPLE_SMC_CLIENT_MAX_SLOTS];

static __inline PDRIVER_OBJECT
AppleSmcClientDefaultDriverObject(VOID)
{
#ifdef _WDF_H_
    WDFDRIVER driver = WdfGetDriver();
    if (driver != NULL)
        return WdfDriverWdmGetDriverObject(driver);
#endif
    return NULL;
}

static __inline BOOLEAN
AppleSmcClientIsTransportGoneStatus(_In_ NTSTATUS Status)
{
    return (Status == STATUS_DEVICE_REMOVED ||
            Status == STATUS_NO_SUCH_DEVICE ||
            Status == STATUS_INVALID_HANDLE ||
            Status == STATUS_DELETE_PENDING) ? TRUE : FALSE;
}

static __inline VOID
AppleSmcClientSlotUnregister(_Inout_ PAPPLE_SMC_CLIENT Client)
{
    ULONG idx;
    APPLE_SMC_CLIENT_SLOT *slot;
    LARGE_INTEGER delay;

    if (Client == NULL)
        return;
    idx = Client->SlotIndex;
    if (idx == 0u || idx > APPLE_SMC_CLIENT_MAX_SLOTS)
        return;

    slot = &gAppleSmcClientSlots[idx - 1u];
    delay.QuadPart = -10000LL; /* 1 ms */
    for (;;) {
        LONG st = InterlockedCompareExchange(&slot->State, 1, 2);
        if (st == 2)
            break;
        if (st <= 1) {
            Client->SlotIndex = 0u;
            return;
        }
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    slot->Client = NULL;
    slot->DeviceObject = NULL;
    slot->FileObject = NULL;
    Client->SlotIndex = 0u;
    (VOID)InterlockedExchange(&slot->State, 0);
}

static __inline BOOLEAN
AppleSmcClientSlotRegister(
    _Inout_ PAPPLE_SMC_CLIENT Client,
    _In_ PDEVICE_OBJECT DevObj,
    _In_ PFILE_OBJECT FileObj)
{
    ULONG i;

    AppleSmcClientSlotUnregister(Client);
    for (i = 0u; i < APPLE_SMC_CLIENT_MAX_SLOTS; i++) {
        APPLE_SMC_CLIENT_SLOT *slot = &gAppleSmcClientSlots[i];
        if (InterlockedCompareExchange(&slot->State, 1, 0) == 0) {
            slot->Client = Client;
            slot->DeviceObject = DevObj;
            slot->FileObject = FileObj;
            Client->SlotIndex = i + 1u;
            (VOID)InterlockedExchange(&slot->State, 2);
            return TRUE;
        }
    }
    return FALSE;
}

#else

static __inline PDRIVER_OBJECT
AppleSmcClientDefaultDriverObject(VOID)
{
    return NULL;
}

#endif /* APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE */

static __inline VOID
AppleSmcClientInit(_Out_ PAPPLE_SMC_CLIENT Client)
{
    if (Client == NULL)
        return;
    RtlZeroMemory(Client, sizeof(*Client));
#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    AppleDeviceHandleInit(&Client->Dev);
    Client->DevInitialized = TRUE;
#endif
}

/*
 * Drop the active handle after a transport failure while keeping the PnP
 * target-removal registration alive (H9) so Leaving is respected.
 */
static __inline VOID
AppleSmcClientDrop(_Inout_ PAPPLE_SMC_CLIENT Client)
{
    if (Client == NULL)
        return;
#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    if (Client->UseDeviceHandle) {
        AppleSmcClientSlotUnregister(Client);
        Client->Handle = NULL;
        Client->FileObject = NULL;
        Client->DeviceObject = NULL;
        Client->Open = FALSE;
        if (Client->DevInitialized)
            AppleDeviceHandleDrop(&Client->Dev);
        return;
    }
#endif
    if (Client->FileObject != NULL) {
        ObDereferenceObject(Client->FileObject);
        Client->FileObject = NULL;
    }
    Client->DeviceObject = NULL;
    if (Client->Handle != NULL) {
        (VOID)ZwClose(Client->Handle);
        Client->Handle = NULL;
    }
    Client->Open = FALSE;
}

static __inline VOID
AppleSmcClientClose(_Inout_ PAPPLE_SMC_CLIENT Client)
{
    if (Client == NULL)
        return;
#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    if (Client->UseDeviceHandle) {
        AppleSmcClientSlotUnregister(Client);
        Client->Handle = NULL;
        Client->FileObject = NULL;
        Client->DeviceObject = NULL;
        Client->Open = FALSE;
        if (Client->DevInitialized)
            AppleDeviceHandleClose(&Client->Dev);
        Client->UseDeviceHandle = FALSE;
        return;
    }
#endif
    if (Client->FileObject != NULL) {
        ObDereferenceObject(Client->FileObject);
        Client->FileObject = NULL;
    }
    Client->DeviceObject = NULL;
    if (Client->Handle != NULL) {
        (VOID)ZwClose(Client->Handle);
        Client->Handle = NULL;
    }
    Client->Open = FALSE;
}

/*
 * Open GUID_DEVINTERFACE_APPLE_SMC with OBJ_KERNEL_HANDLE and
 * FILE_SYNCHRONOUS_IO_NONALERT.  Idempotent when already open.
 * When DriverObject is non-NULL, uses common/pnp/AppleDeviceHandle.h for
 * PnP target-removal safety (H1..H11).  When DriverObject is NULL (legacy
 * non-WDF callers), falls back to direct handle open.
 */
static __inline NTSTATUS
AppleSmcClientOpenEx(
    _Inout_ PAPPLE_SMC_CLIENT Client,
    _In_opt_ PDRIVER_OBJECT DriverObject,
    _In_ ACCESS_MASK DesiredAccess,
    _In_ BOOLEAN KeepDevObj)
{
    PZZWSTR links = NULL;
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attrs;
    IO_STATUS_BLOCK iosb;
    HANDLE handle = NULL;
    PFILE_OBJECT fileObj = NULL;
    NTSTATUS status;

    if (Client == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    if (DriverObject != NULL) {
        BOOLEAN hadEntry;

        if (!Client->DevInitialized) {
            AppleDeviceHandleInit(&Client->Dev);
            Client->DevInitialized = TRUE;
        }
        Client->UseDeviceHandle = TRUE;
        if (AppleDeviceHandleIsOpen(&Client->Dev)) {
            Client->Open = TRUE;
            return STATUS_SUCCESS;
        }

        AppleSmcClientSlotUnregister(Client);
        Client->Handle = NULL;
        Client->FileObject = NULL;
        Client->DeviceObject = NULL;
        Client->Open = FALSE;

        hadEntry = (Client->Dev.Slots[Client->Dev.Current].Entry != NULL) ? TRUE : FALSE;
        status = AppleDeviceHandleOpen(&Client->Dev, DriverObject,
                                       &kAppleSmcInterfaceGuid, DesiredAccess);
        if (!NT_SUCCESS(status)) {
            if (!hadEntry && Client->Dev.Slots[Client->Dev.Current].Entry != NULL)
                AppleDeviceHandleClose(&Client->Dev);
            return status;
        }

        if (!AppleDeviceHandleAcquire(&Client->Dev)) {
            if (!hadEntry && Client->Dev.Slots[Client->Dev.Current].Entry != NULL)
                AppleDeviceHandleClose(&Client->Dev);
            return STATUS_DELETE_PENDING;
        }
        if (!AppleSmcClientSlotRegister(Client, Client->Dev.DeviceObject,
                                        Client->Dev.FileObject)) {
            AppleDeviceHandleRelease(&Client->Dev);
            if (hadEntry)
                AppleDeviceHandleDrop(&Client->Dev);
            else
                AppleDeviceHandleClose(&Client->Dev);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Client->Handle = Client->Dev.Handle;
        Client->FileObject = KeepDevObj ? Client->Dev.FileObject : NULL;
        Client->DeviceObject = KeepDevObj ? Client->Dev.DeviceObject : NULL;
        Client->Open = TRUE;
        AppleDeviceHandleRelease(&Client->Dev);
        return STATUS_SUCCESS;
    }
#else
    UNREFERENCED_PARAMETER(DriverObject);
#endif

    if (Client->Open)
        return STATUS_SUCCESS;

    status = IoGetDeviceInterfaces(&kAppleSmcInterfaceGuid, NULL, 0u, &links);
    if (!NT_SUCCESS(status))
        return status;
    if (links == NULL || links[0] == UNICODE_NULL) {
        if (links != NULL)
            ExFreePool(links);
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }

    RtlInitUnicodeString(&name, links);
    InitializeObjectAttributes(&attrs, &name,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    RtlZeroMemory(&iosb, sizeof(iosb));
    status = ZwCreateFile(&handle,
                          DesiredAccess,
                          &attrs, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0u);
    ExFreePool(links);
    if (!NT_SUCCESS(status))
        return status;

    if (KeepDevObj) {
        status = ObReferenceObjectByHandle(handle, 0u, *IoFileObjectType,
                                           KernelMode, (PVOID *)&fileObj, NULL);
        if (!NT_SUCCESS(status)) {
            (VOID)ZwClose(handle);
            return status;
        }
        Client->FileObject = fileObj;
        Client->DeviceObject = IoGetRelatedDeviceObject(fileObj);
    } else {
        Client->FileObject = NULL;
        Client->DeviceObject = NULL;
    }

    Client->Handle = handle;
    Client->Open = TRUE;
    return STATUS_SUCCESS;
}

static __inline NTSTATUS
AppleSmcClientOpen(
    _Inout_ PAPPLE_SMC_CLIENT Client,
    _In_ ACCESS_MASK DesiredAccess,
    _In_ BOOLEAN KeepDevObj)
{
    return AppleSmcClientOpenEx(Client, AppleSmcClientDefaultDriverObject(),
                                DesiredAccess, KeepDevObj);
}

/*
 * Synchronous handle IOCTL round-trip (ZwDeviceIoControlFile).
 * Because the handle was opened with FILE_SYNCHRONOUS_IO_NONALERT,
 * STATUS_PENDING cannot legally return; if it ever does, convert it to
 * STATUS_INVALID_DEVICE_STATE so callers never read an in-flight output buffer.
 */
static __inline NTSTATUS
AppleSmcClientCallHandle(
    _Inout_ PAPPLE_SMC_CLIENT Client,
    _Inout_ PAPPLE_SMCGPIO_DIAG_IN In,
    _Out_ PAPPLE_SMCGPIO_DIAG_OUT Out)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    if (Client == NULL || In == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    In->Version = APPLE_SMCGPIO_DIAG_VERSION;
    RtlZeroMemory(Out, sizeof(*Out));
    RtlZeroMemory(&iosb, sizeof(iosb));

#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    if (Client->UseDeviceHandle) {
        if (!Client->DevInitialized || !AppleDeviceHandleAcquire(&Client->Dev)) {
            Client->Open = FALSE;
            return STATUS_DEVICE_REMOVED;
        }
        status = ZwDeviceIoControlFile(Client->Dev.Handle, NULL, NULL, NULL, &iosb,
                                       APPLE_SMC_DIAG_IOCTL,
                                       In, (ULONG)sizeof(*In),
                                       Out, (ULONG)sizeof(*Out));
        AppleDeviceHandleRelease(&Client->Dev);
        if (status == STATUS_PENDING)
            status = STATUS_INVALID_DEVICE_STATE;
        if (AppleSmcClientIsTransportGoneStatus(status))
            AppleSmcClientDrop(Client);
        return status;
    }
#endif

    if (!Client->Open || Client->Handle == NULL)
        return STATUS_DEVICE_NOT_READY;

    status = ZwDeviceIoControlFile(Client->Handle, NULL, NULL, NULL, &iosb,
                                   APPLE_SMC_DIAG_IOCTL,
                                   In, (ULONG)sizeof(*In),
                                   Out, (ULONG)sizeof(*Out));
    if (status == STATUS_PENDING)
        status = STATUS_INVALID_DEVICE_STATE;
    return status;
}

/*
 * Bounded cancelable IRP timeout for diagnostic SMC IOCTLs, matching Linux's
 * SMC_TIMEOUT_MS (500 ms) and AppleSmcGpio's APPLE_SMC_SESSION_POLL_LIMIT
 * (500000 us).  When AppleSmcGpio handles the request in its preprocess
 * callback, IoCallDriver completes synchronously and this timer is never
 * armed; it only engages if the IRP is forwarded to GpioClx (e.g. while
 * AppleSmcGpio is unpublished during stop/D3) and pended on a queue.
 */
#define APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS 500u

/* Internal IRP dispatch; caller guarantees DevObj and FileObj remain pinned. */
static __inline NTSTATUS
AppleSmcClientCallIrpLocked(
    _In_ PDEVICE_OBJECT DevObj,
    _In_ PFILE_OBJECT FileObj,
    _In_ const APPLE_SMCGPIO_DIAG_IN *In,
    _Out_ PAPPLE_SMCGPIO_DIAG_OUT Out,
    _In_ ULONG TimeoutMs)
{
    APPLE_SMCGPIO_DIAG_IN req;
    KEVENT evt;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS status;

    req = *In;
    if (req.Version == 0u)
        req.Version = APPLE_SMCGPIO_DIAG_VERSION;
    RtlZeroMemory(Out, sizeof(*Out));
    RtlZeroMemory(&iosb, sizeof(iosb));
    KeInitializeEvent(&evt, NotificationEvent, FALSE);

    irp = IoBuildDeviceIoControlRequest(APPLE_SMC_DIAG_IOCTL,
                                        DevObj,
                                        &req, (ULONG)sizeof(req),
                                        Out, (ULONG)sizeof(*Out),
                                        FALSE, &evt, &iosb);
    if (irp == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    IoGetNextIrpStackLocation(irp)->FileObject = FileObj;
    status = IoCallDriver(DevObj, irp);
    if (status == STATUS_PENDING) {
        if (TimeoutMs > 0u) {
            LARGE_INTEGER timeout;
            timeout.QuadPart = -10000LL * (LONGLONG)TimeoutMs;
            if (KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE,
                                      &timeout) == STATUS_TIMEOUT) {
                KIRQL irql;

                /* The APC that frees the IRP sets the event as well.  It
                 * cannot run at APC_LEVEL, so while the event is clear the
                 * IRP is still there. */
                KeRaiseIrql(APC_LEVEL, &irql);
                if (KeReadStateEvent(&evt) == 0)
                    IoCancelIrp(irp);
                KeLowerIrql(irql);
                (VOID)KeWaitForSingleObject(&evt, Executive, KernelMode,
                                            FALSE, NULL);
            }
        } else {
            (VOID)KeWaitForSingleObject(&evt, Executive, KernelMode,
                                        FALSE, NULL);
        }
        status = iosb.Status;
    }
    return status;
}

/*
 * Direct IRP IOCTL round-trip (IoBuildDeviceIoControlRequest).
 * When TimeoutMs > 0, waits at most TimeoutMs milliseconds; on timeout,
 * cancels the IRP and waits for completion so stack buffers stay valid.
 * When TimeoutMs == 0, waits indefinitely until completion.
 *
 * If (DevObj, FileObj) belongs to a PnP-managed APPLE_SMC_CLIENT opened in
 * this module, pins the handle via AppleDeviceHandleAcquire for the duration
 * of the IRP (H2) and returns STATUS_DEVICE_REMOVED without touching stale
 * pointers if target removal already let go of it.
 */
static __inline NTSTATUS
AppleSmcClientCallIrp(
    _In_ PDEVICE_OBJECT DevObj,
    _In_ PFILE_OBJECT FileObj,
    _In_ const APPLE_SMCGPIO_DIAG_IN *In,
    _Out_ PAPPLE_SMCGPIO_DIAG_OUT Out,
    _In_ ULONG TimeoutMs)
{
#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    ULONG i;
    BOOLEAN matchedStale = FALSE;
    NTSTATUS status;
#endif

    if (DevObj == NULL || FileObj == NULL || In == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    for (i = 0u; i < APPLE_SMC_CLIENT_MAX_SLOTS; i++) {
        APPLE_SMC_CLIENT_SLOT *slot = &gAppleSmcClientSlots[i];
        BOOLEAN pinned = FALSE;

        for (;;) {
            LONG st = InterlockedCompareExchange(&slot->State, 0, 0);
            if (st < 2)
                break;
            if (InterlockedCompareExchange(&slot->State, st + 1, st) == st) {
                pinned = TRUE;
                break;
            }
        }
        if (!pinned)
            continue;

        if (slot->DeviceObject == DevObj && slot->FileObject == FileObj &&
            slot->Client != NULL && slot->Client->DevInitialized) {
            PAPPLE_SMC_CLIENT cli = slot->Client;

            if (AppleDeviceHandleAcquire(&cli->Dev)) {
                if (cli->Dev.DeviceObject == DevObj &&
                    cli->Dev.FileObject == FileObj) {
                    status = AppleSmcClientCallIrpLocked(DevObj, FileObj,
                                                         In, Out, TimeoutMs);
                    AppleDeviceHandleRelease(&cli->Dev);
                    if (AppleSmcClientIsTransportGoneStatus(status)) {
                        AppleDeviceHandleDrop(&cli->Dev);
                        cli->Open = FALSE;
                    }
                    (VOID)InterlockedDecrement(&slot->State);
                    return status;
                }
                AppleDeviceHandleRelease(&cli->Dev);
            }
            cli->Open = FALSE;
            matchedStale = TRUE;
        }
        (VOID)InterlockedDecrement(&slot->State);
    }

    if (matchedStale) {
        RtlZeroMemory(Out, sizeof(*Out));
        return STATUS_DEVICE_REMOVED;
    }
#endif

    return AppleSmcClientCallIrpLocked(DevObj, FileObj, In, Out, TimeoutMs);
}

/*
 * Preferred PnP-safe IOCTL round-trip taking PAPPLE_SMC_CLIENT directly.
 */
static __inline NTSTATUS
AppleSmcClientCall(
    _Inout_ PAPPLE_SMC_CLIENT Client,
    _In_ const APPLE_SMCGPIO_DIAG_IN *In,
    _Out_ PAPPLE_SMCGPIO_DIAG_OUT Out,
    _In_ ULONG TimeoutMs)
{
#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    NTSTATUS status;
#endif

    if (Client == NULL || In == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

#if APPLE_SMC_CLIENT_HAS_DEVICE_HANDLE
    if (Client->UseDeviceHandle) {
        if (!Client->DevInitialized || !AppleDeviceHandleAcquire(&Client->Dev)) {
            Client->Open = FALSE;
            RtlZeroMemory(Out, sizeof(*Out));
            return STATUS_DEVICE_REMOVED;
        }
        status = AppleSmcClientCallIrpLocked(Client->Dev.DeviceObject,
                                             Client->Dev.FileObject,
                                             In, Out, TimeoutMs);
        AppleDeviceHandleRelease(&Client->Dev);
        if (AppleSmcClientIsTransportGoneStatus(status))
            AppleSmcClientDrop(Client);
        return status;
    }
#endif

    if (!Client->Open || Client->DeviceObject == NULL || Client->FileObject == NULL) {
        RtlZeroMemory(Out, sizeof(*Out));
        return STATUS_DEVICE_NOT_READY;
    }
    return AppleSmcClientCallIrpLocked(Client->DeviceObject, Client->FileObject,
                                       In, Out, TimeoutMs);
}

/*
 * One-shot PASSIVE_LEVEL call: open GUID_DEVINTERFACE_APPLE_SMC, invoke one
 * diagnostic function, and close the handle.
 */
static __inline NTSTATUS
AppleSmcClientOneShot(
    _In_ uint32_t Function,
    _In_reads_bytes_opt_(4) const uint8_t Key[4],
    _In_ uint32_t Size,
    _Out_opt_ PAPPLE_SMCGPIO_DIAG_OUT Out)
{
    APPLE_SMC_CLIENT cli;
    APPLE_SMCGPIO_DIAG_IN inBuf;
    APPLE_SMCGPIO_DIAG_OUT localOut;
    PAPPLE_SMCGPIO_DIAG_OUT dst = (Out != NULL) ? Out : &localOut;
    NTSTATUS status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    AppleSmcClientInit(&cli);
    status = AppleSmcClientOpen(&cli, FILE_READ_DATA | SYNCHRONIZE, TRUE);
    if (!NT_SUCCESS(status))
        return status;

    RtlZeroMemory(&inBuf, sizeof(inBuf));
    inBuf.Version = APPLE_SMCGPIO_DIAG_VERSION;
    inBuf.Function = Function;
    if (Key != NULL)
        RtlCopyMemory(inBuf.Key, Key, 4u);
    inBuf.Size = Size;

    status = AppleSmcClientCall(&cli, &inBuf, dst,
                                APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS);
    AppleSmcClientClose(&cli);
    return status;
}

#endif /* AURORA_COMMON_SMC_CLIENT_H */
