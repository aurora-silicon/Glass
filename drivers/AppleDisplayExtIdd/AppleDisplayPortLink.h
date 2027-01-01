/* SPDX-License-Identifier: MIT */
/*
 * AppleDisplayPortLink.h -- a handle to one AppleDisplayExt port that is kept open for a long time.
 *
 * Windows does not remove a device while someone holds a handle to it, so a handle that stays open
 * makes every update and restart of AppleDisplayExt wait for the next restart of the computer. A link
 * gives its handle back when Windows asks for the device and opens a new one when the device is back.
 *
 * One thread uses a link (IddLinkBegin/IddLinkEnd around each request). IddLinkClose is for whoever
 * has ended that thread. Windows calls IddLinkNotice on a thread of its own. An all-zero link is a
 * closed link. Include <windows.h> and <cfgmgr32.h> first.
 *
 * What can go wrong, and what the link does about it:
 *
 *  L1  The handle is open while Windows asks: the removal is refused. -> IddLinkNotice closes it before
 *      it answers.
 *  L2  The handle is closed under a running request, and the request goes to whatever gets the same
 *      handle value next. -> The lock is held during a request; the notice waits for it.
 *  L3  The thread opens a new handle between the question and the removal. -> Asked is set; Begin says
 *      IddLinkAsked and opens nothing.
 *  L4  Someone else refuses the removal: the device stays, and the link would be closed for good. ->
 *      QUERYREMOVEFAILED clears Asked.
 *  L5  The device goes without a question. -> REMOVEPENDING and REMOVECOMPLETE close the handle too.
 *  L6  The registration belongs to an earlier handle: the new one would not be announced, and a late
 *      notice about the old device would close it. -> One registration per handle: Begin ends the old
 *      one before it opens, and registers the new handle.
 *  L7  CM_Unregister_Notification waits for running notices: from a notice, or with the lock held, it
 *      never returns. -> Only Begin and Close call it, without the lock.
 *  L8  Registering fails, so nobody would tell us. -> The handle is closed at the end of each request.
 *  L9  "Windows is asking" looks like "no screen": the monitor would leave and come back although
 *      nothing was removed. -> IddLinkAsked is a result of its own.
 *  L10 The device comes back between two requests and nobody notices: the new driver would wait for a
 *      picture that was sent to the old one. -> The first Begin after a removal always says IddLinkGone.
 *  L11 Windows asks between opening and registering: the removal is refused once, as before. It says
 *      QUERYREMOVEFAILED to a link that was never asked, which changes nothing.
 *  L12 The notice runs before CM_Register_Notification has returned. -> The handle is stored before;
 *      the notice does not need the registration's handle.
 *  L13 Opening takes long or waits for Windows, while a notice waits for the lock and Windows for the
 *      notice. -> The port is opened without the lock.
 *  L14 Windows asks or removes just before the old registration ends: nobody would tell how it went on.
 *      -> Begin says IddLinkGone and starts afresh.
 *  L15 An overlapped request (WAIT_EVENT) blocks without holding Lock, so a notice cannot rely on Lock
 *      alone to prevent CloseHandle while the worker still holds the handle (handle-reuse / UAF).
 *      -> IddLinkMarkPending sets InFlight and resets IdleEvent before releasing Lock. While InFlight
 *      is TRUE, IddLinkNotice signals WakeEvent, calls CancelIoEx under Lock, releases Lock, and waits
 *      INFINITE on IdleEvent; CloseHandle never runs until the worker finishes GetOverlappedResult and
 *      calls IddLinkEndOverlapped (which drops Handle if Asked/Removed/Failed and signals IdleEvent).
 *  L16 DEVICEQUERYREMOVE sets Asked, then DEVICEREMOVEPENDING/DEVICEREMOVECOMPLETE sets Removed while
 *      Asked is still TRUE. An overlapped caller skipping removal cleanup because Asked is TRUE would
 *      leak HCMNOTIFICATION and wedge forever. -> Overlapped callers reuse IddLinkBegin/IddLinkClose,
 *      so Handle == NULL && Removed == TRUE always returns IddLinkGone, unregisters Notice outside
 *      Lock, and clears Asked, Removed, and WakeEvent (including when removal arrives during
 *      CM_Register_Notification, L12).
 *  L17 Closing WakeEvent/IdleEvent while Notice is still registered would let a late callback touch
 *      destroyed event handles. -> IddLinkClose resets WakeEvent without destroying events (safe for
 *      re-use inside IddLinkBegin); IddLinkDestroyOverlapped calls IddLinkClose (which waits for all
 *      notices via CM_Unregister_Notification) before closing WakeEvent and IdleEvent.
 */
#pragma once

typedef HANDLE (*IDD_LINK_OPEN)(UINT32 Port);

typedef enum _IDD_LINK_RESULT {
    IddLinkGone = 0,    /* no such device now */
    IddLinkAsked,       /* Windows wants to remove the device and has not decided: change nothing */
    IddLinkOpen         /* the handle can be used until IddLinkEnd */
} IDD_LINK_RESULT;

typedef struct _IDD_PORT_LINK {
    SRWLOCK        Lock;       /* Handle, Asked, Removed, InFlight */
    HANDLE         Handle;     /* NULL: none */
    BOOL           Asked;
    BOOL           Removed;
    BOOL           InFlight;   /* TRUE while overlapped IO uses Handle without Lock */
    HANDLE         WakeEvent;  /* optional manual-reset: signaled on QUERYREMOVE / REMOVE */
    HANDLE         IdleEvent;  /* optional manual-reset: signaled while !InFlight */
    HCMNOTIFICATION Notice;    /* the using thread's; NULL: not registered */
} IDD_PORT_LINK, *PIDD_PORT_LINK;

static VOID IddLinkDropHandleLocked(_Inout_ PIDD_PORT_LINK Link)
{
    if (Link->Handle != NULL) {
        CloseHandle(Link->Handle);
        Link->Handle = NULL;
    }
}

static DWORD CALLBACK IddLinkNotice(
    _In_ HCMNOTIFICATION Notice, _In_opt_ PVOID Context, _In_ CM_NOTIFY_ACTION Action,
    _In_reads_bytes_(EventDataSize) PCM_NOTIFY_EVENT_DATA EventData, _In_ DWORD EventDataSize)
{
    PIDD_PORT_LINK Link = (PIDD_PORT_LINK)Context;
    HANDLE OldHandle = NULL;
    BOOL WaitIdle = FALSE;

    UNREFERENCED_PARAMETER(Notice);
    UNREFERENCED_PARAMETER(EventData);
    UNREFERENCED_PARAMETER(EventDataSize);
    AcquireSRWLockExclusive(&Link->Lock);
    switch (Action) {
    case CM_NOTIFY_ACTION_DEVICEQUERYREMOVE:
        Link->Asked = TRUE;
        if (Link->WakeEvent != NULL) {
            SetEvent(Link->WakeEvent);
        }
        if (Link->InFlight && Link->IdleEvent != NULL) {
            OldHandle = Link->Handle;
            if (OldHandle != NULL) {
                (VOID)CancelIoEx(OldHandle, NULL);
            }
            WaitIdle = TRUE;
        } else {
            IddLinkDropHandleLocked(Link);
        }
        break;
    case CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED:
        Link->Asked = FALSE;
        if (!Link->Removed && Link->WakeEvent != NULL) {
            ResetEvent(Link->WakeEvent);
        }
        break;
    case CM_NOTIFY_ACTION_DEVICEREMOVEPENDING:
    case CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE:
        Link->Removed = TRUE;
        if (Link->WakeEvent != NULL) {
            SetEvent(Link->WakeEvent);
        }
        if (Link->InFlight && Link->IdleEvent != NULL) {
            OldHandle = Link->Handle;
            if (OldHandle != NULL) {
                (VOID)CancelIoEx(OldHandle, NULL);
            }
            WaitIdle = TRUE;
        } else {
            IddLinkDropHandleLocked(Link);
        }
        break;
    default:
        break;
    }
    ReleaseSRWLockExclusive(&Link->Lock);

    if (WaitIdle) {
        /* Wait until the worker finishes GetOverlappedResult and signals IdleEvent (L15). */
        if (WaitForSingleObject(Link->IdleEvent, INFINITE) == WAIT_OBJECT_0) {
            AcquireSRWLockExclusive(&Link->Lock);
            if (!Link->InFlight && Link->Handle == OldHandle) {
                IddLinkDropHandleLocked(Link);
            }
            ReleaseSRWLockExclusive(&Link->Lock);
        }
    }
    return ERROR_SUCCESS;
}

static VOID IddLinkClose(_Inout_ PIDD_PORT_LINK Link)
{
    if (Link->Notice != NULL) {
        CM_Unregister_Notification(Link->Notice);
        Link->Notice = NULL;
    }
    AcquireSRWLockExclusive(&Link->Lock);
    IddLinkDropHandleLocked(Link);
    Link->Asked = FALSE;
    Link->Removed = FALSE;
    if (Link->WakeEvent != NULL) {
        ResetEvent(Link->WakeEvent);
    }
    ReleaseSRWLockExclusive(&Link->Lock);
}

static BOOL IddLinkInitOverlapped(_Out_ PIDD_PORT_LINK Link)
{
    memset(Link, 0, sizeof(*Link));
    Link->WakeEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    Link->IdleEvent = CreateEventW(NULL, TRUE, TRUE, NULL);
    if (Link->WakeEvent == NULL || Link->IdleEvent == NULL) {
        if (Link->WakeEvent != NULL) {
            CloseHandle(Link->WakeEvent);
            Link->WakeEvent = NULL;
        }
        if (Link->IdleEvent != NULL) {
            CloseHandle(Link->IdleEvent);
            Link->IdleEvent = NULL;
        }
        return FALSE;
    }
    return TRUE;
}

static VOID IddLinkDestroyOverlapped(_Inout_ PIDD_PORT_LINK Link)
{
    IddLinkClose(Link);
    if (Link->WakeEvent != NULL) {
        CloseHandle(Link->WakeEvent);
        Link->WakeEvent = NULL;
    }
    if (Link->IdleEvent != NULL) {
        CloseHandle(Link->IdleEvent);
        Link->IdleEvent = NULL;
    }
}

static VOID IddLinkRegister(_Inout_ PIDD_PORT_LINK Link, _In_ HANDLE Handle)
{
    CM_NOTIFY_FILTER Filter;

    memset(&Filter, 0, sizeof(Filter));
    Filter.cbSize = sizeof(Filter);
    Filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
    Filter.u.DeviceHandle.hTarget = Handle;
    if (CM_Register_Notification(&Filter, Link, IddLinkNotice, &Link->Notice) != CR_SUCCESS) {
        Link->Notice = NULL;
    }
}

/* IddLinkOpen: *Handle is valid and the lock is held until IddLinkEnd. The notice only ever closes a
 * handle: no other thread stores one while the lock is free. */
static IDD_LINK_RESULT IddLinkBegin(
    _Inout_ PIDD_PORT_LINK Link, _In_ UINT32 Port, _In_ IDD_LINK_OPEN Open, _Out_ HANDLE *Handle)
{
    IDD_LINK_RESULT Result = IddLinkGone;
    HANDLE New;

    *Handle = INVALID_HANDLE_VALUE;
    AcquireSRWLockExclusive(&Link->Lock);
    if (Link->Handle == NULL && !Link->Asked) {
        ReleaseSRWLockExclusive(&Link->Lock);
        if (Link->Notice != NULL) {
            CM_Unregister_Notification(Link->Notice);
            Link->Notice = NULL;
        }
        if (Link->Asked || Link->Removed) {     /* L10, L14; no notice runs now */
            IddLinkClose(Link);
            return IddLinkGone;
        }
        New = Open(Port);
        if (New == INVALID_HANDLE_VALUE) {
            return IddLinkGone;
        }
        Link->Handle = New;
        IddLinkRegister(Link, New);
        AcquireSRWLockExclusive(&Link->Lock);
    }
    if (Link->Handle != NULL) {
        *Handle = Link->Handle;
        return IddLinkOpen;
    }
    if (!Link->Removed) {
        Result = IddLinkAsked;
    }
    ReleaseSRWLockExclusive(&Link->Lock);
    if (Result == IddLinkGone) {
        IddLinkClose(Link);
    }
    return Result;
}

/* Failed: the request did not work, so the next one starts with a new handle. */
static VOID IddLinkEnd(_Inout_ PIDD_PORT_LINK Link, _In_ BOOL Failed)
{
    if (Failed || Link->Notice == NULL) {
        IddLinkDropHandleLocked(Link);
    }
    ReleaseSRWLockExclusive(&Link->Lock);
}

/*
 * Overlapped counterpart to IddLinkEnd when DeviceIoControl returned
 * ERROR_IO_PENDING while Lock was held: marks the IO in flight, clears
 * IdleEvent, and releases Lock so IddLinkNotice can cancel it (L15).
 */
static VOID IddLinkMarkPending(_Inout_ PIDD_PORT_LINK Link)
{
    Link->InFlight = TRUE;
    if (Link->IdleEvent != NULL) {
        ResetEvent(Link->IdleEvent);
    }
    ReleaseSRWLockExclusive(&Link->Lock);
}

/*
 * Completes an in-flight overlapped request after GetOverlappedResult returns.
 * Drops Handle if Failed, unregistered, or PnP asked/removed, then signals
 * IdleEvent so any waiting IddLinkNotice can finish cleanly (L15, L17).
 */
static VOID IddLinkEndOverlapped(_Inout_ PIDD_PORT_LINK Link, _In_ BOOL Failed)
{
    AcquireSRWLockExclusive(&Link->Lock);
    Link->InFlight = FALSE;
    if (Failed || Link->Notice == NULL || Link->Asked || Link->Removed) {
        IddLinkDropHandleLocked(Link);
    }
    if (Link->IdleEvent != NULL) {
        SetEvent(Link->IdleEvent);
    }
    ReleaseSRWLockExclusive(&Link->Lock);
}
