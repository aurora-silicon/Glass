/* SPDX-License-Identifier: MIT */
#ifndef AURORA_COMMON_SMC_CLIENT_H
#define AURORA_COMMON_SMC_CLIENT_H

/*
 * Header-only kernel client transport for AppleSmcGpio's diagnostic IOCTL
 * surface on GUID_DEVINTERFACE_APPLE_SMC.
 *
 * PASSIVE_LEVEL only for Open/Close/CallHandle/OneShot/CallIrp.
 */

#if !defined(_NTDDK_) && !defined(_WDMDDK_) && !defined(_NTIFS_)
#include <ntddk.h>
#endif

#include "AppleSmcDiagProtocol.h"

/* As long as the SMC itself may take for an answer (APPLE_SMC_SESSION_POLL_LIMIT). */
#define APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS 500u

typedef struct _APPLE_SMC_CLIENT {
    HANDLE Handle;
    PFILE_OBJECT FileObject;
    PDEVICE_OBJECT DeviceObject;
    BOOLEAN Open;
    BOOLEAN NoCooldown; /* this SMC driver does not know GET_COOLDOWN */
} APPLE_SMC_CLIENT, *PAPPLE_SMC_CLIENT;

static __inline VOID
AppleSmcClientInit(_Out_ PAPPLE_SMC_CLIENT Client)
{
    if (Client != NULL)
        RtlZeroMemory(Client, sizeof(*Client));
}

static __inline VOID
AppleSmcClientClose(_Inout_ PAPPLE_SMC_CLIENT Client)
{
    if (Client == NULL)
        return;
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
 * FILE_SYNCHRONOUS_IO_NONALERT.  Idempotent when Client->Open is already TRUE.
 * When KeepDevObj is TRUE, also references the FILE_OBJECT and caches the
 * related DEVICE_OBJECT for direct IRP callers (AppleSmcClientCallIrp) and
 * object-lifetime pinning.
 */
static __inline NTSTATUS
AppleSmcClientOpen(
    _Inout_ PAPPLE_SMC_CLIENT Client,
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
    if (Client->Open)
        return STATUS_SUCCESS;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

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
    Client->NoCooldown = FALSE;
    Client->Open = TRUE;
    return STATUS_SUCCESS;
}

/*
 * Synchronous handle IOCTL round-trip (ZwDeviceIoControlFile).
 * Because the handle was opened with FILE_SYNCHRONOUS_IO_NONALERT,
 * STATUS_PENDING cannot legally return; if it ever does, convert it to
 * STATUS_INVALID_DEVICE_STATE so callers never read an in-flight output buffer.
 */
static __inline NTSTATUS
AppleSmcClientCallHandle(
    _In_ PAPPLE_SMC_CLIENT Client,
    _Inout_ PAPPLE_SMCGPIO_DIAG_IN In,
    _Out_ PAPPLE_SMCGPIO_DIAG_OUT Out)
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    if (Client == NULL || In == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Client->Open || Client->Handle == NULL)
        return STATUS_DEVICE_NOT_READY;

    In->Version = APPLE_SMCGPIO_DIAG_VERSION;
    RtlZeroMemory(Out, sizeof(*Out));
    RtlZeroMemory(&iosb, sizeof(iosb));

    status = ZwDeviceIoControlFile(Client->Handle, NULL, NULL, NULL, &iosb,
                                   APPLE_SMC_DIAG_IOCTL,
                                   In, (ULONG)sizeof(*In),
                                   Out, (ULONG)sizeof(*Out));
    if (status == STATUS_PENDING)
        status = STATUS_INVALID_DEVICE_STATE;
    return status;
}

/*
 * Direct IRP IOCTL round-trip (IoBuildDeviceIoControlRequest).
 * When TimeoutMs > 0, waits at most TimeoutMs milliseconds; on timeout,
 * cancels the IRP and waits for completion so stack buffers stay valid.
 * When TimeoutMs == 0, waits indefinitely until completion.
 */
static __inline NTSTATUS
AppleSmcClientCallIrp(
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

    if (DevObj == NULL || FileObj == NULL || In == NULL || Out == NULL)
        return STATUS_INVALID_PARAMETER;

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
                IoCancelIrp(irp);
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
 * GET_COOLDOWN on an open client (KeepDevObj): *UntilMs becomes the interrupt time at which the SMC's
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

    if (Client == NULL || !Client->Open || Client->NoCooldown)
        return;
    RtlZeroMemory(&in, sizeof(in));
    in.Version = APPLE_SMCGPIO_DIAG_VERSION;
    in.Function = APPLE_SMCGPIO_DIAG_GET_COOLDOWN;
    status = AppleSmcClientCallIrp(Client->DeviceObject, Client->FileObject, &in, &out,
                                   APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS);
    if (status == STATUS_INVALID_DEVICE_REQUEST)
        Client->NoCooldown = TRUE;
    if (NT_SUCCESS(status))
        *UntilMs = AppleSmcCooldownUntil(AppleSmcCooldownMsLeft(&out), KeQueryInterruptTime() / 10000ULL);
}

static __inline BOOLEAN
AppleSmcClientCooling(_In_ uint64_t UntilMs)
{
    return AppleSmcCooldownHolds(UntilMs, KeQueryInterruptTime() / 10000ULL) != 0;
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
    status = AppleSmcClientOpen(&cli, FILE_READ_DATA | SYNCHRONIZE, FALSE);
    if (!NT_SUCCESS(status))
        return status;

    RtlZeroMemory(&inBuf, sizeof(inBuf));
    inBuf.Version = APPLE_SMCGPIO_DIAG_VERSION;
    inBuf.Function = Function;
    if (Key != NULL)
        RtlCopyMemory(inBuf.Key, Key, 4u);
    inBuf.Size = Size;

    status = AppleSmcClientCallHandle(&cli, &inBuf, dst);
    AppleSmcClientClose(&cli);
    return status;
}

#endif /* AURORA_COMMON_SMC_CLIENT_H */
