/* SPDX-License-Identifier: MIT */
/*
 * Host test of AppleDisplayPortLink.h against a small model of Windows: one device that can be asked for,
 * kept, removed and brought back. The names L1..L14 are the header's list of what can go wrong.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void VOID;
typedef void *PVOID;
typedef void *HANDLE;
typedef int BOOL;
typedef uint32_t DWORD;
typedef uint32_t UINT32;
typedef uint32_t CONFIGRET;
typedef struct registration *HCMNOTIFICATION;
typedef struct { int held; } SRWLOCK;
#define TRUE 1
#define FALSE 0
#define CALLBACK
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define ERROR_SUCCESS 0u
#define CR_SUCCESS 0u
#define CR_FAILURE 0x13u
#define INFINITE 0xFFFFFFFFu
#define WAIT_OBJECT_0 0u
#define WAIT_FAILED 0xFFFFFFFFu
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define _In_
#define _In_opt_
#define _Inout_
#define _Out_
#define _In_reads_bytes_(n)
typedef enum { CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE, CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE } CM_NOTIFY_FILTER_TYPE;
typedef enum {
    CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL, CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL,
    CM_NOTIFY_ACTION_DEVICEQUERYREMOVE, CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED,
    CM_NOTIFY_ACTION_DEVICEREMOVEPENDING, CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE,
    CM_NOTIFY_ACTION_DEVICECUSTOMEVENT
} CM_NOTIFY_ACTION;
typedef struct {
    DWORD cbSize, Flags; CM_NOTIFY_FILTER_TYPE FilterType; DWORD Reserved;
    union { struct { HANDLE hTarget; } DeviceHandle; } u;
} CM_NOTIFY_FILTER;
typedef void *PCM_NOTIFY_EVENT_DATA;
typedef DWORD (*PCM_NOTIFY_CALLBACK)(HCMNOTIFICATION, PVOID, CM_NOTIFY_ACTION, PCM_NOTIFY_EVENT_DATA, DWORD);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "%s:%d: %s: %s\n", __FILE__, __LINE__, __func__, #x); exit(1); } } while (0)

struct registration { int live; int device; PCM_NOTIFY_CALLBACK call; void *context; };

static struct {
    int device;                 /* number of the device now there, 0: none */
    int next_device;
    int handle_device[64];      /* device of each open handle, 0: closed */
    int handles;                /* handles made so far */
    int fail_open, fail_register;
    int ask_during_register;    /* Windows asks before CM_Register_Notification returns */
    int remove_during_register; /* Windows sends REMOVECOMPLETE during CM_Register_Notification */
    int before_unregister;      /* a notice (action + 1) that comes just before the registration ends */
    int in_notice;
    int in_flight;              /* worker thread currently holds device handle outside Lock */
    int fail_wait;              /* WaitForSingleObject returns WAIT_FAILED */
    int cancel_count;
    void (*on_wait_idle)(void); /* simulates worker completing GetOverlappedResult while notice waits */
    int event_live[32];
    int event_signaled[32];
    int events;
    struct registration reg[16];
    int regs;
    SRWLOCK *lock;
} w;

static void AcquireSRWLockExclusive(SRWLOCK *l) { CHECK(!l->held); l->held = 1; }
static void ReleaseSRWLockExclusive(SRWLOCK *l) { CHECK(l->held); l->held = 0; }

static int is_event_handle(HANDLE h)
{
    intptr_t v = (intptr_t)h;
    return v >= 1001 && v <= 1000 + w.events;
}

static int event_index(HANDLE h)
{
    intptr_t i = (intptr_t)h - 1000;
    CHECK(i > 0 && i <= w.events && w.event_live[i]);
    return (int)i;
}

static int handle_index(HANDLE h)
{
    intptr_t i = (intptr_t)h;
    CHECK(i > 0 && i <= w.handles);
    return (int)i;
}

static HANDLE CreateEventW(PVOID sec, BOOL manual, BOOL initial, const void *name)
{
    UNREFERENCED_PARAMETER(sec);
    UNREFERENCED_PARAMETER(name);
    CHECK(manual == TRUE);
    CHECK(w.events + 1 < 32);
    w.events++;
    w.event_live[w.events] = 1;
    w.event_signaled[w.events] = initial ? 1 : 0;
    return (HANDLE)(intptr_t)(1000 + w.events);
}

static BOOL SetEvent(HANDLE h)
{
    w.event_signaled[event_index(h)] = 1;
    return TRUE;
}

static BOOL ResetEvent(HANDLE h)
{
    w.event_signaled[event_index(h)] = 0;
    return TRUE;
}

static BOOL CancelIoEx(HANDLE h, PVOID ov)
{
    UNREFERENCED_PARAMETER(ov);
    CHECK(w.lock->held);
    CHECK(w.handle_device[handle_index(h)] != 0);
    w.cancel_count++;
    return TRUE;
}

static DWORD WaitForSingleObject(HANDLE h, DWORD ms)
{
    int idx = event_index(h);
    CHECK(ms == INFINITE);              /* L15: never time out and close under worker */
    CHECK(!w.lock->held);               /* L15: must not hold Lock while waiting */
    if (w.fail_wait) {
        return WAIT_FAILED;
    }
    if (!w.event_signaled[idx] && w.on_wait_idle != NULL) {
        w.on_wait_idle();
    }
    CHECK(w.event_signaled[idx]);
    return WAIT_OBJECT_0;
}

static BOOL CloseHandle(HANDLE h)
{
    if (is_event_handle(h)) {
        int i = event_index(h);
        w.event_live[i] = 0;
        return TRUE;
    }
    {
        int i = handle_index(h);
        CHECK(w.handle_device[i] != 0);     /* closed twice */
        CHECK(w.lock->held);
        CHECK(!w.in_flight);                /* L15: never close while overlapped IO holds h */
        w.handle_device[i] = 0;
        return TRUE;
    }
}

static HANDLE open_port(UINT32 port)
{
    CHECK(port == 1u);
    CHECK(!w.lock->held);               /* L13 */
    if (w.device == 0 || w.fail_open) return INVALID_HANDLE_VALUE;
    CHECK(w.handles + 1 < 64);
    w.handle_device[++w.handles] = w.device;
    return (HANDLE)(intptr_t)w.handles;
}

static void tell(int device, CM_NOTIFY_ACTION action)
{
    int i;
    for (i = 0; i < w.regs; i++) {
        if (w.reg[i].live && w.reg[i].device == device) {
            w.in_notice = 1;
            CHECK(w.reg[i].call(&w.reg[i], w.reg[i].context, action, NULL, 0) == ERROR_SUCCESS);
            w.in_notice = 0;
        }
    }
}

static CONFIGRET CM_Register_Notification(
    CM_NOTIFY_FILTER *f, PVOID context, PCM_NOTIFY_CALLBACK call, HCMNOTIFICATION *out)
{
    struct registration *r = &w.reg[w.regs];
    CHECK(!w.lock->held);
    CHECK(f->cbSize == sizeof(*f) && f->Flags == 0 && f->FilterType == CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE);
    CHECK(w.handle_device[handle_index(f->u.DeviceHandle.hTarget)] != 0);
    if (w.fail_register) return CR_FAILURE;
    CHECK(++w.regs < 16);
    *r = (struct registration){ 1, w.handle_device[handle_index(f->u.DeviceHandle.hTarget)], call, context };
    if (w.ask_during_register) {
        w.ask_during_register = 0;
        tell(r->device, CM_NOTIFY_ACTION_DEVICEQUERYREMOVE);
    }
    if (w.remove_during_register) {
        w.remove_during_register = 0;
        tell(r->device, CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE);
    }
    *out = r;
    return CR_SUCCESS;
}

static CONFIGRET CM_Unregister_Notification(HCMNOTIFICATION r)
{
    CHECK(!w.in_notice && !w.lock->held);   /* L7 */
    CHECK(r->live);
    if (w.before_unregister) {
        CM_NOTIFY_ACTION action = (CM_NOTIFY_ACTION)(w.before_unregister - 1);
        w.before_unregister = 0;
        tell(r->device, action);
    }
    r->live = 0;
    return CR_SUCCESS;
}

#include "../AppleDisplayPortLink.h"

static IDD_PORT_LINK link;

static void start(void)
{
    memset(&w, 0, sizeof(w));
    memset(&link, 0, sizeof(link));
    w.lock = &link.Lock;
    w.device = w.next_device = 1;
}

static int open_handles(void)
{
    int i, n = 0;
    for (i = 1; i <= w.handles; i++) n += w.handle_device[i] != 0;
    return n;
}

static int registrations(void)
{
    int i, n = 0;
    for (i = 0; i < w.regs; i++) n += w.reg[i].live;
    return n;
}

/* One request of the using thread. */
static IDD_LINK_RESULT use(int works)
{
    HANDLE h;
    IDD_LINK_RESULT r = IddLinkBegin(&link, 1u, open_port, &h);
    CHECK(link.Lock.held == (r == IddLinkOpen));                        /* L2 */
    if (r == IddLinkOpen) {
        CHECK(w.handle_device[handle_index(h)] != 0);
        CHECK(!works || w.handle_device[handle_index(h)] == w.device);
        IddLinkEnd(&link, !works);
    } else {
        CHECK(h == INVALID_HANDLE_VALUE);
    }
    CHECK(!link.Lock.held);
    return r;
}

/* Windows removes a device only when nobody has it open. */
static int ask(void)
{
    tell(w.device, CM_NOTIFY_ACTION_DEVICEQUERYREMOVE);
    return open_handles() == 0;
}

static void removed(int with_pending)
{
    int device = w.device;
    w.device = 0;
    if (with_pending) tell(device, CM_NOTIFY_ACTION_DEVICEREMOVEPENDING);
    tell(device, CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE);
}

static void arrives(void) { w.device = ++w.next_device; }

static void finish(void)
{
    IddLinkClose(&link);
    CHECK(open_handles() == 0 && registrations() == 0);
    IddLinkClose(&link);
}

static void test_one_handle_is_kept(void)
{
    start();
    CHECK(use(1) == IddLinkOpen && use(1) == IddLinkOpen && use(1) == IddLinkOpen);
    CHECK(w.handles == 1 && w.regs == 1 && open_handles() == 1);
    finish();
}

static void test_no_device(void)
{
    start();
    w.device = 0;
    CHECK(use(1) == IddLinkGone && use(1) == IddLinkGone && w.regs == 0);
    arrives();
    CHECK(use(1) == IddLinkOpen);
    finish();
}

/* L1, L3, L6, L10 */
static void test_update(int with_pending)
{
    int round;
    start();
    CHECK(use(1) == IddLinkOpen);
    for (round = 0; round < 4; round++) {
        CHECK(ask());
        CHECK(use(1) == IddLinkAsked && use(1) == IddLinkAsked && open_handles() == 0);
        removed(with_pending);
        if (round & 1) CHECK(use(1) == IddLinkGone && use(1) == IddLinkGone);
        arrives();
        if (!(round & 1)) CHECK(use(1) == IddLinkGone);
        CHECK(use(1) == IddLinkOpen && registrations() == 1 && open_handles() == 1);
    }
    finish();
}

/* L4, L9 */
static void test_someone_else_refuses(void)
{
    start();
    CHECK(use(1) == IddLinkOpen);
    CHECK(ask());
    CHECK(use(1) == IddLinkAsked);
    tell(w.device, CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED);
    CHECK(use(1) == IddLinkOpen && registrations() == 1 && open_handles() == 1);
    CHECK(w.reg[w.regs - 1].live);                                      /* L6 */
    CHECK(ask());
    removed(1);
    arrives();
    CHECK(use(1) == IddLinkGone && use(1) == IddLinkOpen);
    finish();
}

/* L11 */
static void test_refusal_without_question(void)
{
    start();
    CHECK(use(1) == IddLinkOpen);
    tell(w.device, CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED);
    tell(w.device, CM_NOTIFY_ACTION_DEVICECUSTOMEVENT);
    CHECK(use(1) == IddLinkOpen && w.handles == 1);
    finish();
}

/* L5, L6: the running request fails, then the notice comes, before or after the next device is there. */
static void test_surprise_removal(int late)
{
    int old;
    start();
    CHECK(use(1) == IddLinkOpen);
    old = w.device;
    w.device = 0;
    CHECK(use(0) == IddLinkOpen && use(1) == IddLinkGone);
    if (late) {
        arrives();
        CHECK(use(1) == IddLinkOpen);
    }
    tell(old, CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE);
    if (!late) arrives();
    CHECK(use(1) == IddLinkOpen && registrations() == 1 && open_handles() == 1);
    CHECK(w.handles == 2);
    CHECK(ask());
    finish();
}

/* L6: the device was replaced between a failed request and the next one. */
static void test_replaced_after_failure(void)
{
    int old;
    start();
    CHECK(use(1) == IddLinkOpen);
    old = w.device;
    arrives();
    CHECK(use(0) == IddLinkOpen && use(1) == IddLinkOpen);
    tell(old, CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE);
    CHECK(use(1) == IddLinkOpen && w.handles == 2);
    CHECK(ask() && use(1) == IddLinkAsked);
    finish();
}

/* L14 */
static void test_notice_before_the_registration_ends(CM_NOTIFY_ACTION action)
{
    start();
    CHECK(use(0) == IddLinkOpen && open_handles() == 0 && registrations() == 1);
    w.before_unregister = (int)action + 1;
    CHECK(use(1) == IddLinkGone && w.handles == 1 && registrations() == 0);
    CHECK(use(1) == IddLinkOpen && registrations() == 1);
    CHECK(ask());
    finish();
}

/* L8 */
static void test_not_registered(void)
{
    start();
    w.fail_register = 1;
    CHECK(use(1) == IddLinkOpen && open_handles() == 0);
    CHECK(use(1) == IddLinkOpen && open_handles() == 0 && ask());
    w.fail_register = 0;
    CHECK(use(1) == IddLinkOpen && open_handles() == 1 && registrations() == 1);
    finish();
}

/* L12 */
static void test_asked_while_registering(void)
{
    start();
    w.ask_during_register = 1;
    CHECK(use(1) == IddLinkAsked && open_handles() == 0 && registrations() == 1);
    removed(1);
    arrives();
    CHECK(use(1) == IddLinkGone && use(1) == IddLinkOpen);
    finish();
}

static void test_failed_request(void)
{
    start();
    CHECK(use(0) == IddLinkOpen && open_handles() == 0);
    CHECK(use(1) == IddLinkOpen && w.handles == 2 && registrations() == 1);
    CHECK(ask());
    finish();
}

/* The thread was ended at any point; the next one starts afresh. */
static void test_close_and_go_on(void)
{
    start();
    CHECK(use(1) == IddLinkOpen);
    CHECK(ask());
    finish();
    CHECK(use(1) == IddLinkOpen);
    removed(1);
    finish();
    arrives();
    CHECK(use(1) == IddLinkOpen);
    finish();
}

static int open_events(void)
{
    int i, n = 0;
    for (i = 1; i <= w.events; i++) n += w.event_live[i];
    return n;
}

static HANDLE g_overlapped_handle;

static void worker_finish_overlapped(void)
{
    /* Worker wakes from WaitForMultipleObjects, sees handle STILL open, finishes GetOverlappedResult. */
    CHECK(w.in_flight);
    CHECK(w.cancel_count > 0);
    CHECK(w.event_signaled[event_index(link.WakeEvent)] == 1);
    CHECK(w.handle_device[handle_index(g_overlapped_handle)] != 0);
    w.in_flight = 0;
    IddLinkEndOverlapped(&link, FALSE);
}

/* L15, L16, L17: overlapped QUERYREMOVE -> REMOVECOMPLETE -> reopen across multiple live updates. */
static void test_overlapped_update(int with_pending)
{
    int round;
    HANDLE h;

    start();
    CHECK(IddLinkInitOverlapped(&link));
    CHECK(open_events() == 2);
    w.on_wait_idle = worker_finish_overlapped;

    for (round = 0; round < 4; round++) {
        CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkOpen);
        CHECK(link.Lock.held);
        CHECK(w.event_signaled[event_index(link.WakeEvent)] == 0);
        g_overlapped_handle = h;
        w.in_flight = 1;
        w.cancel_count = 0;
        IddLinkMarkPending(&link);
        CHECK(!link.Lock.held);
        CHECK(w.event_signaled[event_index(link.IdleEvent)] == 0);

        /* QUERYREMOVE arrives while overlapped IO is pending without holding Lock (L15). */
        CHECK(ask());
        CHECK(!w.in_flight);
        CHECK(w.cancel_count == 1);
        CHECK(open_handles() == 0 && registrations() == 1);
        CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkAsked && h == INVALID_HANDLE_VALUE);

        /* REMOVECOMPLETE arrives while Asked is still TRUE (L16). */
        removed(with_pending);
        CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkGone && h == INVALID_HANDLE_VALUE);
        CHECK(registrations() == 0);            /* no leaked HCMNOTIFICATION */
        CHECK(!link.Asked && !link.Removed);    /* not wedged */
        CHECK(w.event_signaled[event_index(link.WakeEvent)] == 0);

        /* Device returns: next Begin opens a fresh handle & fresh registration. */
        arrives();
    }

    /* Final open + clean shutdown destroys notice before events (L17). */
    CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkOpen);
    IddLinkEnd(&link, FALSE);
    CHECK(open_handles() == 1 && registrations() == 1);
    IddLinkDestroyOverlapped(&link);
    CHECK(open_handles() == 0 && registrations() == 0 && open_events() == 0);
}

/* L12 + L15 + L16: QUERYREMOVEFAILED, removal during CM_Register_Notification, and wait failure safety. */
static void test_overlapped_edge_cases(void)
{
    HANDLE h;

    /* 1. QUERYREMOVE while InFlight -> QUERYREMOVEFAILED resets WakeEvent and reopens cleanly. */
    start();
    CHECK(IddLinkInitOverlapped(&link));
    w.on_wait_idle = worker_finish_overlapped;
    CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkOpen);
    g_overlapped_handle = h;
    w.in_flight = 1;
    w.cancel_count = 0;
    IddLinkMarkPending(&link);
    CHECK(ask());
    CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkAsked);
    tell(w.device, CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED);
    CHECK(w.event_signaled[event_index(link.WakeEvent)] == 0);
    CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkOpen);
    IddLinkEnd(&link, FALSE);
    CHECK(registrations() == 1 && open_handles() == 1);
    IddLinkDestroyOverlapped(&link);
    CHECK(open_handles() == 0 && registrations() == 0 && open_events() == 0);

    /* 2. REMOVECOMPLETE during CM_Register_Notification unregisters & resets cleanly (L12 + L16). */
    start();
    CHECK(IddLinkInitOverlapped(&link));
    w.remove_during_register = 1;
    CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkGone && h == INVALID_HANDLE_VALUE);
    CHECK(open_handles() == 0 && registrations() == 0);
    CHECK(!link.Asked && !link.Removed);
    CHECK(w.event_signaled[event_index(link.WakeEvent)] == 0);
    CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkOpen);
    IddLinkEnd(&link, FALSE);
    IddLinkDestroyOverlapped(&link);
    CHECK(open_handles() == 0 && registrations() == 0 && open_events() == 0);

    /* 3. Wait failure never closes handle while worker still holds it (L15 UAF guard). */
    start();
    CHECK(IddLinkInitOverlapped(&link));
    w.fail_wait = 1;
    CHECK(IddLinkBegin(&link, 1u, open_port, &h) == IddLinkOpen);
    g_overlapped_handle = h;
    w.in_flight = 1;
    IddLinkMarkPending(&link);
    tell(w.device, CM_NOTIFY_ACTION_DEVICEQUERYREMOVE);
    CHECK(open_handles() == 1);                 /* notice did NOT close while InFlight */
    CHECK(w.handle_device[handle_index(h)] != 0);
    w.in_flight = 0;
    IddLinkEndOverlapped(&link, FALSE);         /* worker safely drops handle */
    CHECK(open_handles() == 0);
    IddLinkDestroyOverlapped(&link);
    CHECK(open_handles() == 0 && registrations() == 0 && open_events() == 0);
}

int main(void)
{
    test_one_handle_is_kept();
    test_no_device();
    test_update(0);
    test_update(1);
    test_someone_else_refuses();
    test_refusal_without_question();
    test_surprise_removal(0);
    test_surprise_removal(1);
    test_replaced_after_failure();
    test_notice_before_the_registration_ends(CM_NOTIFY_ACTION_DEVICEQUERYREMOVE);
    test_notice_before_the_registration_ends(CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE);
    test_not_registered();
    test_asked_while_registering();
    test_failed_request();
    test_close_and_go_on();
    test_overlapped_update(0);
    test_overlapped_update(1);
    test_overlapped_edge_cases();
    puts("AppleDisplayPortLink: PASS");
    return 0;
}
