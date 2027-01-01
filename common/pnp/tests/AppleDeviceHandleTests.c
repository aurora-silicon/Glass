/* SPDX-License-Identifier: MIT */
/*
 * AppleDeviceHandle.h, unchanged, against the simulated PnP manager. The names H1 to H11
 * are the header's.
 */
#include "SimulatedPnp.h"
#include "../AppleDeviceHandle.h"

/* -- The owner -------------------------------------------------------------- */

static const GUID interface = { 1, 2, 3, { 4 } };
static DRIVER_OBJECT driver;

static NTSTATUS open_it(APPLE_DEVICE_HANDLE *h)
{
    return AppleDeviceHandleOpen(h, &driver, &interface, GENERIC_READ);
}
/* 1: the device answered, 0: not open, -1: open, and the device is gone */
static int call(APPLE_DEVICE_HANDLE *h)
{
    int rc = 1;
    if (!AppleDeviceHandleAcquire(h))
        return 0;
    pthread_mutex_lock(&big);
    CHECK(h->FileObject != NULL && h->DeviceObject == h->FileObject->dev);
    CHECK(!h->DeviceObject->asked); /* H2 */
    if (h->DeviceObject->present)
        h->DeviceObject->calls++;
    else
        rc = -1;
    pthread_mutex_unlock(&big);
    AppleDeviceHandleRelease(h);
    return rc;
}
static void finish(void)
{
    struct registration *r;
    CHECK(registered == 0 && pool == 0);
    while ((r = regs) != NULL) { regs = r->next; free(r); }
}

/* H1, H3, H4, H5 */
static void one_after_the_other(void)
{
    struct device a = { .present = true }, b = { .present = true };
    APPLE_DEVICE_HANDLE h;
    int before;

    AppleDeviceHandleInit(&h);
    machine = NULL;
    CHECK(open_it(&h) == STATUS_DEVICE_DOES_NOT_EXIST && !AppleDeviceHandleIsOpen(&h) && call(&h) == 0);
    CHECK(AppleDeviceHandleOpen(&h, NULL, &interface, GENERIC_READ) == STATUS_INVALID_PARAMETER);

    machine = &a;
    CHECK(open_it(&h) == 0 && open_it(&h) == 0 && a.refs == 2 && registered == 1);
    CHECK(AppleDeviceHandleIsOpen(&h) && call(&h) == 1);
    tell(&a, 0xcb3a4009u); /* somebody's own event */
    CHECK(call(&h) == 1);

    CHECK(ask(&a) == 0); /* H1 */
    CHECK(!AppleDeviceHandleIsOpen(&h) && call(&h) == 0 && open_it(&h) == STATUS_DELETE_PENDING); /* H3 */
    CHECK(a.refs == 0);
    keep(&a);
    CHECK(open_it(&h) == 0 && call(&h) == 1 && registered == 1); /* H4 */
    tell(&a, 0xcb3a4006u); /* asked, and Windows has not counted the handles yet */
    before = creates;
    CHECK(open_it(&h) == STATUS_DELETE_PENDING && creates == before && a.refs == 0); /* H3 */
    keep(&a);
    CHECK(open_it(&h) == 0);

    CHECK(ask(&a) == 0);
    take_away(&a);
    CHECK(open_it(&h) == STATUS_DEVICE_DOES_NOT_EXIST);
    machine = &b;
    CHECK(open_it(&h) == 0 && call(&h) == 1 && b.refs == 2 && registered == 1);

    take_away(&b); /* H5 */
    CHECK(b.refs == 0 && call(&h) == 0);
    b.present = true;
    CHECK(open_it(&h) == 0);
    AppleDeviceHandleDrop(&h);
    CHECK(b.refs == 0 && call(&h) == 0 && registered == 1 && open_it(&h) == 0 && registered == 1);

    AppleDeviceHandleClose(&h);
    CHECK(b.refs == 0 && registered == 0);
    AppleDeviceHandleClose(&h);
    CHECK(open_it(&h) == 0 && ask(&b) == 0);
    AppleDeviceHandleClose(&h); /* the owner goes in the middle of a removal */
    keep(&b);
    CHECK(open_it(&h) == 0);
    AppleDeviceHandleClose(&h);
    finish();
}

/* H6, H9, H10 */
static struct device *target;
static APPLE_DEVICE_HANDLE *target_handle;
static int refused;
static bool undecided;
static void question(void) { refused = ask(target); undecided = true; }
static void answer(void) { if (undecided) { undecided = false; keep(target); } }
static void vanish(void) { take_away(target); }
static void early_call(void) { refused = call(target_handle); }

static void in_the_middle_of_an_open(void)
{
    struct device a = { .present = true };
    APPLE_DEVICE_HANDLE h;

    machine = target = &a;
    AppleDeviceHandleInit(&h);
    after_create = question;
    CHECK(open_it(&h) == 0 && refused == 1); /* H6: refused once, not a loss */
    answer();
    CHECK(call(&h) == 1 && ask(&a) == 0);
    keep(&a);

    before_register = answer;
    before_unregister = question;
    CHECK(open_it(&h) == STATUS_DELETE_PENDING && a.refs == 0 && call(&h) == 0 && registered == 1);
    answer();
    CHECK(open_it(&h) == 0 && call(&h) == 1); /* H9 */

    AppleDeviceHandleDrop(&h);
    after_register = question; /* H6, H1: registered, and Open is not done */
    CHECK(open_it(&h) == STATUS_DELETE_PENDING && refused == 1 && a.refs == 0 && call(&h) == 0);
    answer();
    CHECK(open_it(&h) == 0 && call(&h) == 1);
    AppleDeviceHandleDrop(&h);
    after_register = vanish; /* H6, H5 */
    CHECK(open_it(&h) == STATUS_DELETE_PENDING && a.refs == 0 && !AppleDeviceHandleIsOpen(&h));
    a.present = true;
    CHECK(open_it(&h) == 0 && call(&h) == 1 && registered == 1);
    AppleDeviceHandleDrop(&h);
    target_handle = &h;
    after_register = early_call; /* H6: nobody uses it before Open is done */
    CHECK(open_it(&h) == 0 && refused == 0 && call(&h) == 1);

    AppleDeviceHandleDrop(&h);
    register_fails = true;
    CHECK(open_it(&h) == STATUS_INSUFFICIENT_RESOURCES && a.refs == 0 && call(&h) == 0); /* H10 */
    register_fails = false;
    CHECK(open_it(&h) == 0);
    AppleDeviceHandleClose(&h);
    CHECK(a.refs == 0);
    finish();
}

/* H12: once for each handle, before it goes, whatever makes it go */
static int left;
static bool left_too_late;
static void leave(void *ctx)
{
    struct device *dev = ctx;
    CHECK(locks_held == 1);
    pthread_mutex_lock(&big);
    left_too_late |= !dev->asked && dev->refs == 0;
    pthread_mutex_unlock(&big);
    left++;
}

static void something_handed_out(void)
{
    static const WCHAR path[] = { '\\', 'D', 0 };
    struct device a = { .present = true };
    APPLE_DEVICE_HANDLE h;
    UNICODE_STRING name;

    machine = target = &a;
    RtlInitUnicodeString(&name, path);
    AppleDeviceHandleInit(&h);
    AppleDeviceHandleOnLeave(&h, leave, &a);
    CHECK(AppleDeviceHandleOpenName(&h, NULL, &name, GENERIC_READ) == STATUS_INVALID_PARAMETER);
    AppleDeviceHandleDrop(&h);
    CHECK(left == 0); /* there was none */

    CHECK(AppleDeviceHandleOpenName(&h, &driver, &name, GENERIC_READ) == 0 && call(&h) == 1);
    CHECK(AppleDeviceHandleOpenName(&h, &driver, &name, GENERIC_READ) == 0 && left == 0);
    CHECK(ask(&a) == 0 && left == 1);
    CHECK(AppleDeviceHandleOpenName(&h, &driver, &name, GENERIC_READ) == STATUS_DELETE_PENDING);
    take_away(&a);
    CHECK(left == 1); /* it had gone at the question */
    a.present = true;
    CHECK(AppleDeviceHandleOpenName(&h, &driver, &name, GENERIC_READ) == 0);
    take_away(&a);
    CHECK(left == 2);
    a.present = true;
    CHECK(open_it(&h) == 0); /* and by its interface */
    AppleDeviceHandleDrop(&h);
    CHECK(left == 3);
    AppleDeviceHandleDrop(&h);
    CHECK(left == 3);
    after_register = question; /* H6: a handle that never got ready */
    CHECK(AppleDeviceHandleOpenName(&h, &driver, &name, GENERIC_READ) == STATUS_DELETE_PENDING);
    CHECK(left == 4);
    answer();
    CHECK(open_it(&h) == 0);
    AppleDeviceHandleClose(&h);
    CHECK(left == 5 && !left_too_late && a.refs == 0);
    finish();
}

/* H11: switching from device A to device B while regA is still retiring */
static struct device *target_b;
static void tell_qr_a(void) { tell(target, 0xcb3a4006u); }
static void tell_rc_a(void) { tell(target, 0xcb3a4008u); }
static void tell_qr_b(void) { tell(target_b, 0xcb3a4006u); }

static void switching_devices(void)
{
    struct device a = { .present = true }, b = { .present = true };
    APPLE_DEVICE_HANDLE h;
    int before;

    target = &a;
    target_b = &b;

    /* F4-A: QUERY_REMOVE(A) right before unregistering regA must not close B or wedge Leaving */
    machine = &a;
    AppleDeviceHandleInit(&h);
    CHECK(open_it(&h) == 0);
    AppleDeviceHandleDrop(&h);
    machine = &b;
    before_unregister = tell_qr_a;
    CHECK(open_it(&h) == 0 && call(&h) == 1 && b.refs == 2 && registered == 1);
    tell(&a, 0xcb3a4008u);
    CHECK(open_it(&h) == 0 && call(&h) == 1);
    AppleDeviceHandleClose(&h);
    CHECK(a.refs == 0 && b.refs == 0);
    finish();

    /* F4-B: QUERY_REMOVE(A) after ZwCreateFile(B) before publishing B must not wedge Leaving */
    machine = &a;
    AppleDeviceHandleInit(&h);
    CHECK(open_it(&h) == 0);
    AppleDeviceHandleDrop(&h);
    machine = &b;
    after_create = tell_qr_a;
    CHECK(open_it(&h) == 0 && call(&h) == 1 && b.refs == 2 && registered == 1);
    tell(&a, 0xcb3a4008u);
    CHECK(open_it(&h) == 0 && call(&h) == 1);
    AppleDeviceHandleClose(&h);
    CHECK(a.refs == 0 && b.refs == 0);
    finish();

    /* F4-C1: REMOVE_COMPLETE(A) right before unregister must not close healthy B */
    machine = &a;
    AppleDeviceHandleInit(&h);
    CHECK(open_it(&h) == 0);
    AppleDeviceHandleDrop(&h);
    machine = &b;
    before_unregister = tell_rc_a;
    CHECK(open_it(&h) == 0 && call(&h) == 1 && b.refs == 2 && registered == 1);
    AppleDeviceHandleClose(&h);
    CHECK(a.refs == 0 && b.refs == 0);
    finish();

    /* F4-C2: REMOVE_COMPLETE(A) right before unregister must not clear B's Leaving (H3) */
    machine = &a;
    AppleDeviceHandleInit(&h);
    CHECK(open_it(&h) == 0);
    AppleDeviceHandleDrop(&h);
    machine = &b;
    after_register = tell_qr_b;
    before_unregister = tell_rc_a;
    CHECK(open_it(&h) == STATUS_DELETE_PENDING && b.refs == 0 && call(&h) == 0 && registered == 1);
    before = creates;
    CHECK(open_it(&h) == STATUS_DELETE_PENDING && creates == before);
    keep(&b);
    CHECK(open_it(&h) == 0 && call(&h) == 1);
    AppleDeviceHandleClose(&h);
    CHECK(a.refs == 0 && b.refs == 0);
    finish();

    /* F4-D: registration failure on B after abandoning A must unregister stale regA */
    machine = &a;
    AppleDeviceHandleInit(&h);
    CHECK(open_it(&h) == 0);
    AppleDeviceHandleDrop(&h);
    machine = &b;
    register_fails = true;
    CHECK(open_it(&h) == STATUS_INSUFFICIENT_RESOURCES && b.refs == 0 && registered == 0);
    register_fails = false;
    tell(&a, 0xcb3a4006u);
    CHECK(open_it(&h) == 0 && call(&h) == 1 && b.refs == 2 && registered == 1);
    AppleDeviceHandleClose(&h);
    CHECK(a.refs == 0 && b.refs == 0);
    finish();
}

/* H2, H7, H8: callers, one owner and the PnP manager at the same time */
static atomic_bool stop;
static atomic_long calls_done, removals;

static void *caller(void *p)
{
    long done = 0;
    while (!atomic_load(&stop))
        if (call(p) == 1) {
            done++;
            atomic_fetch_add(&calls_done, 1);
        }
    return (void *)done;
}
static void *pnp(void *p)
{
    struct device *dev = p;
    unsigned round;
    long removed = 0;

    for (round = 0; !atomic_load(&stop); round++) {
        if (round % 7u == 6u) {
            take_away(dev); /* without a question */
        } else if (ask(dev) != 0 || round % 3u == 0u) {
            keep(dev);
            continue;
        } else {
            usleep(20);
            pthread_mutex_lock(&big);
            CHECK(dev->refs == 0);
            pthread_mutex_unlock(&big);
            take_away(dev);
        }
        removed++;
        atomic_fetch_add(&removals, 1);
        pthread_mutex_lock(&big);
        dev->present = true;
        pthread_mutex_unlock(&big);
        usleep(20);
    }
    return (void *)removed;
}
static void all_at_once(void)
{
    struct device a = { .present = true };
    APPLE_DEVICE_HANDLE *h = malloc(sizeof(*h));
    pthread_t threads[3];
    void *done[3];
    int i;

    machine = &a;
    AppleDeviceHandleInit(h);
    atomic_store(&stop, false);
    pthread_create(&threads[0], NULL, caller, h);
    pthread_create(&threads[1], NULL, caller, h);
    pthread_create(&threads[2], NULL, pnp, &a);
    /* On a busy machine the others may not have had their turn by then. */
    for (i = 0; i < 20000 || atomic_load(&removals) < 100 || atomic_load(&calls_done) < 100; i++) {
        (void)open_it(h);
        if (i % 5 == 0)
            AppleDeviceHandleDrop(h);
        if (i % 97 == 0)
            AppleDeviceHandleClose(h);
    }
    atomic_store(&stop, true);
    for (i = 0; i < 3; i++)
        pthread_join(threads[i], &done[i]);
    keep(&a);
    CHECK(open_it(h) == 0 && call(h) == 1);
    AppleDeviceHandleClose(h);
    free(h);
    CHECK(a.refs == 0 && a.calls > 0 && (long)done[2] > 0);
    finish();
}

/* H8 */
static void *slow_question(void *p) { (void)ask(p); return NULL; }

static void the_owner_goes(void)
{
    int i;
    for (i = 0; i < 300; i++) {
        struct device a = { .present = true };
        APPLE_DEVICE_HANDLE *h = malloc(sizeof(*h));
        pthread_t t;

        machine = &a;
        AppleDeviceHandleInit(h);
        CHECK(open_it(h) == 0);
        pthread_create(&t, NULL, slow_question, &a);
        if (i % 2 != 0)
            usleep(30);
        AppleDeviceHandleClose(h);
        free(h);
        pthread_join(t, NULL);
        CHECK(a.refs == 0);
        finish();
    }
}

int main(void)
{
    alarm(60);
    one_after_the_other();
    in_the_middle_of_an_open();
    something_handed_out();
    switching_devices();
    all_at_once();
    the_owner_goes();
    printf("device handle: %d checks passed\n", checks);
    return 0;
}
