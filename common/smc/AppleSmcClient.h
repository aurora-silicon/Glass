/* SPDX-License-Identifier: MIT */
#ifndef AURORA_COMMON_SMC_CLIENT_H
#define AURORA_COMMON_SMC_CLIENT_H

/*
 * Header-only kernel client transport for AppleSmcGpio's diagnostic IOCTL
 * surface on GUID_DEVINTERFACE_APPLE_SMC.  PASSIVE_LEVEL only.
 *
 * AppleSmcGpio can be replaced while Windows runs, so a client that stays open
 * lets go of it when Windows asks (AppleDeviceHandle.h) and finds the next one
 * later.  Until then a call returns STATUS_DEVICE_NOT_READY: that says nothing
 * about the SMC, its keys or its session, and whoever remembers any of them has
 * to ask again after the next open.
 *
 * Failure modes addressed (written before code; repo AGENTS.md):
 *   C1 (S3) Stack-allocated caller returning on failed fresh Open without Close:
 *           if AppleDeviceHandleOpen registers a PnP notice and then fails under
 *           an H6 removal race (STATUS_DELETE_PENDING), AppleSmcClientOpen
 *           immediately unregisters it when no prior registration existed so no
 *           callback can outlive the stack frame (H8).
 *   C2 (H9) Persistent caller reopening while a prior PnP registration is alive:
 *           failed reopen keeps the existing registration alive so REMOVE_COMPLETE
 *           or CANCEL_REMOVE still clears Leaving.
 *   C3 (S5) STATUS_UNSUCCESSFUL (SMC key-not-found) never drops the handle; only
 *           transport-gone statuses (STATUS_DEVICE_REMOVED, STATUS_NO_SUCH_DEVICE,
 *           STATUS_INVALID_HANDLE, STATUS_DELETE_PENDING) drop it while keeping
 *           the PnP registration alive.
 *   C4      Pended IRP exceeding TimeoutMs raises to APC_LEVEL before checking
 *           the completion event and calling IoCancelIrp, then waits for
 *           completion so stack buffers remain valid.
 *   C5      AppleSmcClientOneShot always enforces APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS
 *           and closes the client on both failed open and completion.
 *
 * Open, Drop and Close belong to one owner thread that does one at a time.
 */

#if !defined(_NTDDK_) && !defined(_WDMDDK_) && !defined(_NTIFS_)
#include <ntddk.h>
#endif

#include "../pnp/AppleDeviceHandle.h"
#include "AppleSmcDiagProtocol.h"

/* As long as the SMC itself may take for an answer (APPLE_SMC_SESSION_POLL_LIMIT). */
#define APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS 500u

typedef struct _APPLE_SMC_CLIENT {
    APPLE_DEVICE_HANDLE Device;
    ULONG SessionEpoch;
    BOOLEAN NoCooldown; /* this SMC driver does not know GET_COOLDOWN */
} APPLE_SMC_CLIENT, *PAPPLE_SMC_CLIENT;

static __inline BOOLEAN
AppleSmcClientIsTransportGoneStatus(_In_ NTSTATUS Status)
{
    return (Status == STATUS_DEVICE_REMOVED ||
            Status == STATUS_NO_SUCH_DEVICE ||
            Status == STATUS_INVALID_HANDLE ||
            Status == STATUS_DELETE_PENDING) ? TRUE : FALSE;
}

/* Once, before anything else. */
static __inline VOID
AppleSmcClientInit(_Out_ PAPPLE_SMC_CLIENT Client)
{
    if (Client != NULL) {
        AppleDeviceHandleInit(&Client->Device);
        Client->SessionEpoch = 0u;
        Client->NoCooldown = FALSE;
    }
}

/* A look: the next call may still find it closed. */
static __inline BOOLEAN
AppleSmcClientIsOpen(_In_ const APPLE_SMC_CLIENT *Client)
{
    if (Client == NULL)
        return FALSE;
    return AppleDeviceHandleIsOpen(&Client->Device);
}

/* Monotonic non-zero session epoch while open; 0 when closed. */
static __inline ULONG
AppleSmcClientEpoch(_In_ const APPLE_SMC_CLIENT *Client)
{
    if (Client == NULL || !AppleDeviceHandleIsOpen(&Client->Device))
        return 0u;
    return Client->SessionEpoch;
}

/* STATUS_SUCCESS when it is open already. */
static __inline NTSTATUS
AppleSmcClientOpen(
    _Inout_ PAPPLE_SMC_CLIENT Client,
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ ACCESS_MASK DesiredAccess)
{
    ULONG prevSlot;
    BOOLEAN hadEntry;
    NTSTATUS status;

    if (Client == NULL || DriverObject == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    prevSlot = Client->Device.Current;
    hadEntry = (Client->Device.Slots[prevSlot].Entry != NULL)
                   ? TRUE
                   : FALSE;
    status = AppleDeviceHandleOpen(&Client->Device, DriverObject,
                                   &kAppleSmcInterfaceGuid, DesiredAccess);
    if (!NT_SUCCESS(status)) {
        /* C1 (S3): a fresh open that registered a PnP notice and then lost an H6
         * removal race must not leave a dangling callback on a caller's stack. */
        if (!hadEntry &&
            Client->Device.Slots[Client->Device.Current].Entry != NULL)
            AppleDeviceHandleClose(&Client->Device);
        return status;
    }
    if (Client->Device.Current != prevSlot || Client->SessionEpoch == 0u) {
        Client->SessionEpoch++;
        if (Client->SessionEpoch == 0u)
            Client->SessionEpoch = 1u;
        Client->NoCooldown = FALSE;
    }
    return STATUS_SUCCESS;
}

/* After an error: the next open starts afresh. */
static __inline VOID
AppleSmcClientDrop(_Inout_ PAPPLE_SMC_CLIENT Client)
{
    if (Client != NULL)
        AppleDeviceHandleDrop(&Client->Device);
}

/* The end of the client: before its memory or its driver goes. */
static __inline VOID
AppleSmcClientClose(_Inout_ PAPPLE_SMC_CLIENT Client)
{
    if (Client != NULL)
        AppleDeviceHandleClose(&Client->Device);
}

/*
 * Direct IRP IOCTL round-trip (IoBuildDeviceIoControlRequest).
 * When TimeoutMs > 0, waits at most TimeoutMs milliseconds; on timeout,
 * cancels the IRP and waits for completion so stack buffers stay valid.
 * When TimeoutMs == 0, waits indefinitely until completion.
 */
static __inline NTSTATUS
AppleSmcClientSend(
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

static __inline NTSTATUS
AppleSmcClientCall(
    _Inout_ PAPPLE_SMC_CLIENT Client,
    _In_ const APPLE_SMCGPIO_DIAG_IN *In,
    _Out_ PAPPLE_SMCGPIO_DIAG_OUT Out,
    _In_ ULONG TimeoutMs)
{
    NTSTATUS status;

    if (Client == NULL || In == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    RtlZeroMemory(Out, sizeof(*Out));
    if (!AppleDeviceHandleAcquire(&Client->Device))
        return STATUS_DEVICE_NOT_READY;
    status = AppleSmcClientSend(Client->Device.DeviceObject,
                                Client->Device.FileObject, In, Out, TimeoutMs);
    AppleDeviceHandleRelease(&Client->Device);
    if (AppleSmcClientIsTransportGoneStatus(status))
        AppleSmcClientDrop(Client);
    return status;
}

/*
 * GET_COOLDOWN on an open client: *UntilMs becomes the interrupt time at which the SMC's
 * last request to cool down ends.  Without an answer it stays as it is, so that a lost answer does not
 * end the cool-down early and a lost SMC driver does not keep it on.  A driver that does not know the
 * function is asked once per open.
 */
static __inline VOID
AppleSmcClientAskCooldown(_Inout_ PAPPLE_SMC_CLIENT Client, _Inout_ uint64_t *UntilMs)
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    if (Client == NULL || UntilMs == NULL || !AppleSmcClientIsOpen(Client) || Client->NoCooldown)
        return;
    RtlZeroMemory(&in, sizeof(in));
    in.Version = APPLE_SMCGPIO_DIAG_VERSION;
    in.Function = APPLE_SMCGPIO_DIAG_GET_COOLDOWN;
    status = AppleSmcClientCall(Client, &in, &out, APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS);
    if (status == STATUS_INVALID_DEVICE_REQUEST)
        Client->NoCooldown = TRUE;
    if (NT_SUCCESS(status))
        *UntilMs = AppleSmcCooldownUntil(AppleSmcCooldownMsLeft(&out),
                                         KeQueryInterruptTime() / 10000ULL);
}

static __inline BOOLEAN
AppleSmcClientCooling(_In_ uint64_t UntilMs)
{
    return AppleSmcCooldownHolds(UntilMs, KeQueryInterruptTime() / 10000ULL) != 0;
}

/* Open, one diagnostic function, close: for a driver that needs the SMC once in a while. */
static __inline NTSTATUS
AppleSmcClientOneShot(
    _In_ PDRIVER_OBJECT DriverObject,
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
    status = AppleSmcClientOpen(&cli, DriverObject, FILE_READ_DATA);
    if (!NT_SUCCESS(status)) {
        AppleSmcClientClose(&cli);
        return status;
    }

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
