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
 * Open, Drop and Close belong to one owner thread that does one at a time.
 */

#if !defined(_NTDDK_) && !defined(_WDMDDK_) && !defined(_NTIFS_)
#include <ntddk.h>
#endif

#include "../pnp/AppleDeviceHandle.h"
#include "AppleSmcDiagProtocol.h"

typedef struct _APPLE_SMC_CLIENT {
    APPLE_DEVICE_HANDLE Device;
    ULONG SessionEpoch;
} APPLE_SMC_CLIENT, *PAPPLE_SMC_CLIENT;

/* Once, before anything else. */
static __inline VOID
AppleSmcClientInit(_Out_ PAPPLE_SMC_CLIENT Client)
{
    if (Client != NULL) {
        AppleDeviceHandleInit(&Client->Device);
        Client->SessionEpoch = 0u;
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
    BOOLEAN wasOpen;
    NTSTATUS status;

    if (Client == NULL || DriverObject == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    wasOpen = AppleDeviceHandleIsOpen(&Client->Device);
    status = AppleDeviceHandleOpen(&Client->Device, DriverObject,
                                   &kAppleSmcInterfaceGuid, DesiredAccess);
    if (NT_SUCCESS(status) && !wasOpen) {
        Client->SessionEpoch++;
        if (Client->SessionEpoch == 0u)
            Client->SessionEpoch = 1u;
    }
    return status;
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
 * Bounded cancelable IRP timeout for diagnostic SMC IOCTLs, matching Linux's
 * SMC_TIMEOUT_MS (500 ms) and AppleSmcGpio's APPLE_SMC_SESSION_POLL_LIMIT
 * (500000 us).  When AppleSmcGpio handles the request in its preprocess
 * callback, IoCallDriver completes synchronously and this timer is never
 * armed; it only engages if the IRP is forwarded to GpioClx (e.g. while
 * AppleSmcGpio is unpublished during stop/D3) and pended on a queue.
 */
#define APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS 500u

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
    return status;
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
