/* SPDX-License-Identifier: MIT */
#ifndef AURORA_COMMON_DEVICE_HANDLE_H
#define AURORA_COMMON_DEVICE_HANDLE_H

/*
 * A kernel handle to another driver's device that lets go when Windows wants to remove
 * that device. Windows refuses to remove a device while somebody
 * holds it open, so an open handle makes every update of the other driver ask for
 * a restart. (WDFIOTARGET does the same for KMDF drivers.)
 *
 * What can go wrong (written before the code; repo AGENTS.md):
 *
 *   H1  the handle, or the reference to its file object, is still there when the
 *       question has been answered: the update asks for a restart;
 *   H2  a call is on its way to the device when the question comes, or starts after it;
 *   H3  the owner opens the device again between the answer and the removal;
 *   H4  Windows drops the removal and nobody opens the device again;
 *   H5  the device goes without a question, and the handle to it stays;
 *   H6  the question, or the end of the device, comes while the device is being opened.
 *       A callback finds the handle there to let go of, and no caller can use it yet.
 *       The open keeps a reference of its own for the registration, so at worst this one
 *       removal is refused, and the next one works;
 *   H7  registering or unregistering waits for the callback, and the callback for the
 *       lock: neither is done with the lock held;
 *   H8  the callback runs after the owner has gone;
 *   H9  the registration that would hear the end of a removal goes in the middle of
 *       it: the new one is there before the old one goes;
 *   H10 the registration fails: a handle without one would refuse every removal, so
 *       the open fails and the owner tries again;
 *   H11 the owner uses the device without Acquire, through something the other driver has
 *       handed out (pointers to its functions), and still does when the device has gone.
 *       The owner's leave routine ends that before the handle goes.
 *
 * It is made for a device there is only one of. If several offer the interface, the owner
 * must not go from one to another: a question to the first, heard through its old
 * registration while the second is being opened, would leave Leaving set for good.
 *
 * Open, Drop and Close belong to one owner that does one at a time, at PASSIVE_LEVEL
 * and never inside Acquire. Calls to the device go between Acquire and Release. The lock
 * is a kernel mutex: its owner gets no normal kernel APC, so nothing suspends it there.
 */

#if !defined(_NTDDK_) && !defined(_WDMDDK_) && !defined(_NTIFS_)
#include <ntddk.h>
#endif

/* PASSIVE_LEVEL, with the lock held: it calls nothing in this file. */
typedef VOID APPLE_DEVICE_HANDLE_LEAVE(_In_opt_ PVOID Context);

typedef struct _APPLE_DEVICE_HANDLE {
    KMUTEX Lock;
    HANDLE Handle;               /* Lock */
    PFILE_OBJECT FileObject;     /* Lock */
    PDEVICE_OBJECT DeviceObject; /* Lock */
    BOOLEAN Ready;               /* Lock: registered, so callers may use the handle (H6) */
    BOOLEAN Leaving;             /* Lock: asked to go, and no end of it yet (H3) */
    PVOID Notice;                /* the owner's registration */
    APPLE_DEVICE_HANDLE_LEAVE *Leave; /* or NULL (H11) */
    PVOID LeaveContext;
} APPLE_DEVICE_HANDLE, *PAPPLE_DEVICE_HANDLE;

static __inline VOID
AppleDeviceHandleInit(_Out_ PAPPLE_DEVICE_HANDLE Device)
{
    RtlZeroMemory(Device, sizeof(*Device));
    KeInitializeMutex(&Device->Lock, 0u);
}

/* After Init and before the first Open: Leave runs each time a handle is about to go,
 * whatever the reason, and never without one (H11). */
static __inline VOID
AppleDeviceHandleOnLeave(
    _Inout_ PAPPLE_DEVICE_HANDLE Device,
    _In_ APPLE_DEVICE_HANDLE_LEAVE *Leave,
    _In_opt_ PVOID Context)
{
    Device->Leave = Leave;
    Device->LeaveContext = Context;
}

/* A look without the lock: it may be stale, so only Acquire decides. */
static __inline BOOLEAN
AppleDeviceHandleIsOpen(_In_ const APPLE_DEVICE_HANDLE *Device)
{
    return *(const volatile BOOLEAN *)&Device->Ready;
}

static __inline VOID
AppleDeviceHandleLock(_Inout_ PAPPLE_DEVICE_HANDLE Device)
{
    (VOID)KeWaitForSingleObject(&Device->Lock, Executive, KernelMode, FALSE, NULL);
}

static __inline VOID
AppleDeviceHandleRelease(_Inout_ PAPPLE_DEVICE_HANDLE Device)
{
    (VOID)KeReleaseMutex(&Device->Lock, FALSE);
}

/* TRUE: open, and it stays open until Release (H2). */
static __inline BOOLEAN
AppleDeviceHandleAcquire(_Inout_ PAPPLE_DEVICE_HANDLE Device)
{
    AppleDeviceHandleLock(Device);
    if (Device->Ready)
        return TRUE;
    AppleDeviceHandleRelease(Device);
    return FALSE;
}

static __inline VOID
AppleDeviceHandleLetGoLocked(_Inout_ PAPPLE_DEVICE_HANDLE Device)
{
    Device->Ready = FALSE;
    if (Device->Handle == NULL)
        return;
    if (Device->Leave != NULL)
        Device->Leave(Device->LeaveContext); /* H11 */
    ObDereferenceObject(Device->FileObject); /* H1 */
    (VOID)ZwClose(Device->Handle);
    Device->FileObject = NULL;
    Device->DeviceObject = NULL;
    Device->Handle = NULL;
}

/* Three events, one GUID but for its first word (wdmguid.h; not every driver here
 * links a library that has them). */
static __inline BOOLEAN
AppleDeviceHandleIsEvent(_In_ const GUID *Event, _In_ ULONG First)
{
    const GUID want = {
        First, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f }
    };

    return RtlCompareMemory(Event, &want, sizeof(want)) == sizeof(want);
}

static DRIVER_NOTIFICATION_CALLBACK_ROUTINE AppleDeviceHandleNotice;

static __inline NTSTATUS
AppleDeviceHandleNotice(_In_ PVOID NotificationStructure, _Inout_opt_ PVOID Context)
{
    const TARGET_DEVICE_REMOVAL_NOTIFICATION *notice =
        (const TARGET_DEVICE_REMOVAL_NOTIFICATION *)NotificationStructure;
    PAPPLE_DEVICE_HANDLE device = (PAPPLE_DEVICE_HANDLE)Context;
    const BOOLEAN asked = AppleDeviceHandleIsEvent(&notice->Event, 0xcb3a4006u);
    const BOOLEAN kept = AppleDeviceHandleIsEvent(&notice->Event, 0xcb3a4007u);
    const BOOLEAN gone = AppleDeviceHandleIsEvent(&notice->Event, 0xcb3a4008u);

    if (device == NULL || (!asked && !kept && !gone))
        return STATUS_SUCCESS;

    AppleDeviceHandleLock(device); /* H2 */
    if (!kept)
        AppleDeviceHandleLetGoLocked(device); /* H1, H5 */
    device->Leaving = asked;                  /* H3, H4 */
    AppleDeviceHandleRelease(device);
    return STATUS_SUCCESS;
}

/* TRUE: it is not open, and nothing speaks against opening it. Otherwise Status is the
 * answer to the open. */
static __inline BOOLEAN
AppleDeviceHandleMayOpen(
    _Inout_ PAPPLE_DEVICE_HANDLE Device,
    _In_ PDRIVER_OBJECT DriverObject,
    _Out_ NTSTATUS *Status)
{
    BOOLEAN open;
    BOOLEAN leaving;

    *Status = STATUS_INVALID_PARAMETER;
    if (DriverObject == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    AppleDeviceHandleLock(Device);
    open = Device->Ready;
    leaving = Device->Leaving;
    AppleDeviceHandleRelease(Device);
    *Status = open ? STATUS_SUCCESS : STATUS_DELETE_PENDING; /* H3 */
    return !open && !leaving;
}

/* Open a device by its name. STATUS_SUCCESS when it is open already. */
static __inline NTSTATUS
AppleDeviceHandleOpenName(
    _Inout_ PAPPLE_DEVICE_HANDLE Device,
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING Name,
    _In_ ACCESS_MASK Access)
{
    OBJECT_ATTRIBUTES attrs;
    IO_STATUS_BLOCK iosb;
    HANDLE handle = NULL;
    PFILE_OBJECT file = NULL;
    PVOID notice = NULL;
    NTSTATUS status;

    if (!AppleDeviceHandleMayOpen(Device, DriverObject, &status))
        return status;

    InitializeObjectAttributes(&attrs, Name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    status = ZwCreateFile(&handle, Access | SYNCHRONIZE, &attrs, &iosb, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0u);
    if (!NT_SUCCESS(status))
        return status;
    status = ObReferenceObjectByHandle(handle, 0u, *IoFileObjectType, KernelMode,
                                       (PVOID *)&file, NULL);
    if (!NT_SUCCESS(status)) {
        (VOID)ZwClose(handle);
        return status;
    }

    ObReferenceObject(file);
    AppleDeviceHandleLock(Device); /* H6: from here on a callback can let go of it */
    Device->Handle = handle;
    Device->FileObject = file;
    Device->DeviceObject = IoGetRelatedDeviceObject(file);
    AppleDeviceHandleRelease(Device);

    status = IoRegisterPlugPlayNotification(EventCategoryTargetDeviceChange, 0u, file,
                                            DriverObject, AppleDeviceHandleNotice, Device,
                                            &notice); /* H7 */
    ObDereferenceObject(file);
    if (NT_SUCCESS(status)) {
        if (Device->Notice != NULL)
            (VOID)IoUnregisterPlugPlayNotificationEx(Device->Notice); /* H7, H9 */
        Device->Notice = notice;
    }

    AppleDeviceHandleLock(Device);
    if (NT_SUCCESS(status) && (Device->Handle == NULL || Device->Leaving))
        status = STATUS_DELETE_PENDING; /* H6 */
    if (NT_SUCCESS(status))
        Device->Ready = TRUE;
    else
        AppleDeviceHandleLetGoLocked(Device); /* H6, H10 */
    AppleDeviceHandleRelease(Device);
    return status;
}

/* Open the first device that offers this interface. STATUS_SUCCESS when it is open already. */
static __inline NTSTATUS
AppleDeviceHandleOpen(
    _Inout_ PAPPLE_DEVICE_HANDLE Device,
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ const GUID *Interface,
    _In_ ACCESS_MASK Access)
{
    PZZWSTR links = NULL;
    UNICODE_STRING name;
    NTSTATUS status;

    if (!AppleDeviceHandleMayOpen(Device, DriverObject, &status))
        return status;

    status = IoGetDeviceInterfaces(Interface, NULL, 0u, &links);
    if (!NT_SUCCESS(status))
        return status;
    if (links == NULL || links[0] == UNICODE_NULL) {
        if (links != NULL)
            ExFreePool(links);
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }
    RtlInitUnicodeString(&name, links);
    status = AppleDeviceHandleOpenName(Device, DriverObject, &name, Access);
    ExFreePool(links);
    return status;
}

/* After a call has failed: the next Open starts afresh. The registration stays (H9). */
static __inline VOID
AppleDeviceHandleDrop(_Inout_ PAPPLE_DEVICE_HANDLE Device)
{
    AppleDeviceHandleLock(Device);
    AppleDeviceHandleLetGoLocked(Device);
    AppleDeviceHandleRelease(Device);
}

/* The owner is done. No callback runs any more afterwards (H8). */
static __inline VOID
AppleDeviceHandleClose(_Inout_ PAPPLE_DEVICE_HANDLE Device)
{
    AppleDeviceHandleDrop(Device);
    if (Device->Notice != NULL) {
        (VOID)IoUnregisterPlugPlayNotificationEx(Device->Notice); /* H7 */
        Device->Notice = NULL;
    }
    Device->Leaving = FALSE;
}

#endif /* AURORA_COMMON_DEVICE_HANDLE_H */
