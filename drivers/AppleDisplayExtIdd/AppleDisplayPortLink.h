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
 */
#pragma once

typedef HANDLE (*IDD_LINK_OPEN)(UINT32 Port);

typedef enum _IDD_LINK_RESULT {
    IddLinkGone = 0,    /* no such device now */
    IddLinkAsked,       /* Windows wants to remove the device and has not decided: change nothing */
    IddLinkOpen         /* the handle can be used until IddLinkEnd */
} IDD_LINK_RESULT;

typedef struct _IDD_PORT_LINK {
    SRWLOCK        Lock;       /* Handle, Asked, Removed */
    HANDLE         Handle;     /* NULL: none */
    BOOL           Asked;
    BOOL           Removed;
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

    UNREFERENCED_PARAMETER(Notice);
    UNREFERENCED_PARAMETER(EventData);
    UNREFERENCED_PARAMETER(EventDataSize);
    AcquireSRWLockExclusive(&Link->Lock);
    switch (Action) {
    case CM_NOTIFY_ACTION_DEVICEQUERYREMOVE:
        Link->Asked = TRUE;
        IddLinkDropHandleLocked(Link);
        break;
    case CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED:
        Link->Asked = FALSE;
        break;
    case CM_NOTIFY_ACTION_DEVICEREMOVEPENDING:
    case CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE:
        Link->Removed = TRUE;
        IddLinkDropHandleLocked(Link);
        break;
    default:
        break;
    }
    ReleaseSRWLockExclusive(&Link->Lock);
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
    ReleaseSRWLockExclusive(&Link->Lock);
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
