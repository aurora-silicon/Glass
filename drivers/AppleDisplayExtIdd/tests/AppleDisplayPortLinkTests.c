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
    int before_unregister;      /* a notice (action + 1) that comes just before the registration ends */
    int in_notice;
    struct registration reg[16];
    int regs;
    SRWLOCK *lock;
} w;

static void AcquireSRWLockExclusive(SRWLOCK *l) { CHECK(!l->held); l->held = 1; }
static void ReleaseSRWLockExclusive(SRWLOCK *l) { CHECK(l->held); l->held = 0; }

static int handle_index(HANDLE h)
{
    intptr_t i = (intptr_t)h;
    CHECK(i > 0 && i <= w.handles);
    return (int)i;
}

static BOOL CloseHandle(HANDLE h)
{
    int i = handle_index(h);
    CHECK(w.handle_device[i] != 0);     /* closed twice */
    CHECK(w.lock->held);
    w.handle_device[i] = 0;
    return TRUE;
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
    puts("AppleDisplayPortLink: PASS");
    return 0;
}
