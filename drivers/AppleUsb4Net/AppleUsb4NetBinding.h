/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * AppleUsb4Net's side of AppleUsb4: the open device, and the calls AppleUsb4 hands out
 * for it. Those are plain function pointers into AppleUsb4, used for every packet and
 * also at DISPATCH_LEVEL, so the lock of AppleDeviceHandle.h can't cover them: rundown
 * protection does. AppleUsb4 can be replaced while Windows runs only if both let go.
 *
 * What can go wrong (written before the code; repo AGENTS.md):
 *
 *   N1  the device is still open when Windows asks: every update of AppleUsb4 needs a
 *       restart. AppleDeviceHandle.h lets go of it (its H1 to H12);
 *   N2  a call is inside AppleUsb4 when the question has been answered, or starts after
 *       it: it runs into code and registers that have gone;
 *   N3  the wait for the calls does not end: a caller waits for the lock, or for a packet
 *       to come back, between Enter and Leave. Nothing but the one call belongs there;
 *   N4  the question comes between opening the device and publishing its calls: they
 *       would be there for a handle that has gone. Both happen under the lock;
 *   N5  the calls of the old driver are used again after the new one has come;
 *   N6  the new AppleUsb4 has another version of the interface: the handle to it must not
 *       stay either;
 *   N7  Windows keeps the link up while AppleUsb4 is away: packets vanish and nobody
 *       looks for another way. The worker takes the link down, and up again later;
 *   N8  the address changes with a new AppleUsb4. Windows has read it once, when the
 *       adapter started, so only an answer from before that counts;
 *   N9  the adapter goes in the middle of a question;
 *   N10 the display is off, so nothing wakes the worker, and AppleUsb4 comes back: a link
 *       that was up stays down until somebody looks at the screen. The new AppleUsb4
 *       needs a while for its link, so the first look at it is too early to give up;
 *   N11 the cable went at the same time, or AppleUsb4 does not come back, and the worker
 *       looks for the link all night.
 *
 * Open and Close belong to one owner that does one at a time, at PASSIVE_LEVEL.
 */

#include "../../common/pnp/AppleDeviceHandle.h"
#include "../AppleUsb4/AppleUsb4Ioctl.h"

typedef struct _USB4NET_BINDING {
    APPLE_DEVICE_HANDLE      Device;
    BOOLEAN                  Bound; /* Device's lock */
    EX_RUNDOWN_REF           Calls; /* run down unless Bound */
    APPLE_USB4_NET_INTERFACE Iface; /* Calls */
} USB4NET_BINDING, *PUSB4NET_BINDING;

/* A link that was up when AppleUsb4 went, in units of 100 ns. */
#define USB4NET_LINK_LOOK 600000000ull /* 60 s: longer than a new link takes */

typedef struct _USB4NET_LINK_WATCH {
    BOOLEAN   Lost;
    BOOLEAN   Back; /* AppleUsb4 is there again */
    ULONGLONG Until;
} USB4NET_LINK_WATCH, *PUSB4NET_LINK_WATCH;

/* The worker, at each look: whether to look again although the display is off. */
static __inline BOOLEAN
Usb4NetLinkWatch(_Inout_ PUSB4NET_LINK_WATCH Watch, _In_ BOOLEAN WasUp, _In_ BOOLEAN Bound,
                 _In_ BOOLEAN Up, _In_ ULONGLONG Now)
{
    if (Up) {
        Watch->Lost = FALSE;
    } else if (WasUp && !Bound) {
        Watch->Lost = TRUE;
        Watch->Back = FALSE;
        Watch->Until = Now + USB4NET_LINK_LOOK;
    } else if (Watch->Lost && Bound && !Watch->Back) {
        Watch->Back = TRUE;
        Watch->Until = Now + USB4NET_LINK_LOOK; /* N10 */
    } else if (Watch->Lost && Now >= Watch->Until) {
        Watch->Lost = FALSE; /* N11 */
    }
    return Watch->Lost;
}

static APPLE_DEVICE_HANDLE_LEAVE Usb4NetBindingLetGo;

static __inline VOID
Usb4NetBindingLetGo(_In_opt_ PVOID Context)
{
    PUSB4NET_BINDING binding = (PUSB4NET_BINDING)Context;

    if (binding == NULL || !binding->Bound)
        return;
    ExWaitForRundownProtectionRelease(&binding->Calls); /* N2 */
    RtlZeroMemory(&binding->Iface, sizeof(binding->Iface)); /* N5 */
    binding->Bound = FALSE;
}

static __inline VOID
Usb4NetBindingInit(_Out_ PUSB4NET_BINDING Binding)
{
    RtlZeroMemory(Binding, sizeof(*Binding));
    AppleDeviceHandleInit(&Binding->Device);
    AppleDeviceHandleOnLeave(&Binding->Device, Usb4NetBindingLetGo, Binding);
    ExInitializeRundownProtection(&Binding->Calls);
    ExWaitForRundownProtectionRelease(&Binding->Calls);
}

/* STATUS_SUCCESS when it is open already. Optional 6-byte Mac is pushed to AppleUsb4
 * when NDIS has already cached our adapter MAC so TBIP_LOGIN_RESPONSE stays aligned. */
static __inline NTSTATUS
Usb4NetBindingOpenMac(
    _Inout_ PUSB4NET_BINDING Binding,
    _In_ PDRIVER_OBJECT DriverObject,
    _In_opt_ const uint8_t *Mac)
{
    APPLE_USB4_NET_INTERFACE iface;
    IO_STATUS_BLOCK iosb;
    UNICODE_STRING name;
    NTSTATUS status;

    RtlInitUnicodeString(&name, APPLE_USB4_DEVICE_NAME);
    status = AppleDeviceHandleOpenName(&Binding->Device, DriverObject, &name,
                                       GENERIC_READ | GENERIC_WRITE); /* N1 */
    if (!NT_SUCCESS(status))
        return status;
    if (!AppleDeviceHandleAcquire(&Binding->Device)) /* N4 */
        return STATUS_DELETE_PENDING;
    if (!Binding->Bound) {
        RtlZeroMemory(&iface, sizeof(iface));
        status = ZwDeviceIoControlFile(Binding->Device.Handle, NULL, NULL, NULL, &iosb,
                                       IOCTL_APPLE_USB4_NET_GET_IFACE,
                                       (PVOID)(uintptr_t)Mac, Mac != NULL ? 6u : 0u,
                                       &iface, sizeof(iface));
        if (NT_SUCCESS(status) &&
            (iface.Version != APPLE_USB4_NET_IFACE_VERSION || iface.Size != sizeof(iface) ||
             iface.QueryLink == NULL || iface.SendEthernet == NULL ||
             iface.RecvEthernet == NULL))
            status = STATUS_REVISION_MISMATCH; /* N6 */
        if (NT_SUCCESS(status)) {
            Binding->Iface = iface;
            KeMemoryBarrier();
            ExReInitializeRundownProtection(&Binding->Calls);
            Binding->Bound = TRUE;
        }
    }
    AppleDeviceHandleRelease(&Binding->Device);
    if (!NT_SUCCESS(status))
        AppleDeviceHandleDrop(&Binding->Device); /* N6 */
    return status;
}

static __inline NTSTATUS
Usb4NetBindingOpen(_Inout_ PUSB4NET_BINDING Binding, _In_ PDRIVER_OBJECT DriverObject)
{
    return Usb4NetBindingOpenMac(Binding, DriverObject, NULL);
}

/* The calls of AppleUsb4, good until Leave, or NULL. Any IRQL up to DISPATCH_LEVEL. */
static __inline const APPLE_USB4_NET_INTERFACE *
Usb4NetBindingEnter(_Inout_ PUSB4NET_BINDING Binding)
{
    return ExAcquireRundownProtection(&Binding->Calls) ? &Binding->Iface : NULL;
}

static __inline VOID
Usb4NetBindingLeave(_Inout_ PUSB4NET_BINDING Binding)
{
    ExReleaseRundownProtection(&Binding->Calls);
}

/* The owner is done, and nobody calls Enter any more (N9). */
static __inline VOID
Usb4NetBindingClose(_Inout_ PUSB4NET_BINDING Binding)
{
    AppleDeviceHandleClose(&Binding->Device);
}
