/* SPDX-License-Identifier: MIT */
/*
 * AppleUsb4NetBinding.h, unchanged, against the simulated PnP manager of common/pnp and
 * an AppleUsb4 whose calls notice when the device behind them has gone. The names N1 to
 * N6, N9 to N11 are the header's; N7 and N8 are the driver's.
 */
#include "../../../common/pnp/tests/SimulatedPnp.h"

/* -- What the header needs beyond that --------------------------------------- */

#define _KERNEL_MODE 1
#define GENERIC_WRITE 0x40000000u
#define METHOD_BUFFERED 0
#define FILE_ANY_ACCESS 0
#define CTL_CODE(d, f, m, a) (((uint32_t)(d) << 16) | ((a) << 14) | ((f) << 2) | (m))
#define STATUS_REVISION_MISMATCH ((NTSTATUS)0xC0000059u)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3u)
typedef uint64_t ULONGLONG;
#define KeMemoryBarrier() atomic_thread_fence(memory_order_seq_cst)

typedef struct {
    _Atomic int users;  /* -1: run down */
    _Atomic bool waiting;
} EX_RUNDOWN_REF;

static void ExInitializeRundownProtection(EX_RUNDOWN_REF *r)
{
    atomic_store(&r->users, 0);
    atomic_store(&r->waiting, false);
}
static void ExReInitializeRundownProtection(EX_RUNDOWN_REF *r)
{
    CHECK(atomic_load(&r->users) == -1); /* only after a wait has ended */
    atomic_store(&r->waiting, false);
    atomic_store(&r->users, 0);
}
static BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *r)
{
    int users = atomic_load(&r->users);
    while (users >= 0 && !atomic_load(&r->waiting))
        if (atomic_compare_exchange_weak(&r->users, &users, users + 1))
            return TRUE;
    return FALSE;
}
static void ExReleaseRundownProtection(EX_RUNDOWN_REF *r) { CHECK(atomic_fetch_sub(&r->users, 1) > 0); }
static void ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r)
{
    int none = 0;
    CHECK(atomic_load(&r->users) >= 0); /* one wait for one initialize */
    atomic_store(&r->waiting, true);
    while (!atomic_compare_exchange_weak(&r->users, &none, -1)) {
        none = 0;
        usleep(1);
    }
}

static NTSTATUS ZwDeviceIoControlFile(HANDLE h, void *event, void *apc, void *ctx, IO_STATUS_BLOCK *iosb,
                                      uint32_t code, const void *in, ULONG inlen, void *out, ULONG outlen);

#include "../AppleUsb4NetBinding.h"

/* -- AppleUsb4 ---------------------------------------------------------------- */

static uint32_t offered = APPLE_USB4_NET_IFACE_VERSION;
static NTSTATUS answer_status;
static void (*during_ioctl)(void);

static void use(struct device *dev)
{
    int i;
    for (i = 0; i < 2; i++) { /* at the start of the call and at its end */
        pthread_mutex_lock(&big);
        CHECK(dev->present && !dev->asked); /* N2, N5 */
        dev->calls++;
        pthread_mutex_unlock(&big);
    }
}
static BOOLEAN query_link(void *ctx, BOOLEAN *up, uint32_t *gbps, uint8_t mac[6])
{
    use(ctx);
    *up = TRUE; *gbps = 40; mac[0] = 2;
    return TRUE;
}
static NTSTATUS send_eth(void *ctx, const uint8_t *frame, uint32_t len) { (void)frame; (void)len; use(ctx); return 0; }
static BOOLEAN recv_eth(void *ctx, uint8_t *buf, uint32_t cap, uint32_t *len)
{
    (void)buf; (void)cap; (void)len;
    use(ctx);
    return FALSE;
}
static NTSTATUS ZwDeviceIoControlFile(HANDLE h, void *event, void *apc, void *ctx, IO_STATUS_BLOCK *iosb,
                                      uint32_t code, const void *in, ULONG inlen, void *out, ULONG outlen)
{
    APPLE_USB4_NET_INTERFACE *iface = out;
    (void)event; (void)apc; (void)ctx; (void)iosb; (void)in; (void)inlen;
    CHECK(code == IOCTL_APPLE_USB4_NET_GET_IFACE && outlen == sizeof(*iface) && locks_held == 1);
    hook(&during_ioctl);
    if (!NT_SUCCESS(answer_status))
        return answer_status;
    *iface = (APPLE_USB4_NET_INTERFACE){ offered, sizeof(*iface), ((FILE_OBJECT *)h)->dev,
                                         query_link, send_eth, recv_eth, NULL };
    return STATUS_SUCCESS;
}

/* -- AppleUsb4Net -------------------------------------------------------------- */

static DRIVER_OBJECT driver;

static bool packet(USB4NET_BINDING *b)
{
    const APPLE_USB4_NET_INTERFACE *usb4 = Usb4NetBindingEnter(b);
    if (usb4 == NULL)
        return false;
    CHECK(usb4->SendEthernet(usb4->Context, NULL, 0) == 0);
    Usb4NetBindingLeave(b);
    return true;
}

static struct device *target;
static pthread_t asker;
static int refused;
static void *question(void *p) { refused = ask(p); return NULL; }
static void question_from_outside(void)
{
    pthread_create(&asker, NULL, question, target);
    usleep(2000); /* it waits for the lock now */
}

static void done(USB4NET_BINDING *b, struct device *dev)
{
    struct registration *r;
    Usb4NetBindingClose(b);
    CHECK(!packet(b) && dev->refs == 0 && registered == 0 && pool == 0);
    while ((r = regs) != NULL) { regs = r->next; free(r); }
}

static void one_after_the_other(void)
{
    struct device a = { .present = true }, b = { .present = true };
    const APPLE_USB4_NET_INTERFACE *usb4;
    USB4NET_BINDING n;

    machine = NULL;
    Usb4NetBindingInit(&n);
    CHECK(!packet(&n) && Usb4NetBindingOpen(&n, &driver) == STATUS_DEVICE_DOES_NOT_EXIST && !packet(&n));
    machine = &a;
    CHECK(Usb4NetBindingOpen(&n, &driver) == 0 && packet(&n));
    usb4 = Usb4NetBindingEnter(&n);
    CHECK(Usb4NetBindingOpen(&n, &driver) == 0 && usb4->Context == &a); /* no second start */
    Usb4NetBindingLeave(&n);

    CHECK(ask(&a) == 0 && !packet(&n)); /* N1, N2 */
    CHECK(Usb4NetBindingOpen(&n, &driver) == STATUS_DELETE_PENDING && !packet(&n));
    keep(&a);
    CHECK(Usb4NetBindingOpen(&n, &driver) == 0 && packet(&n));

    CHECK(ask(&a) == 0);
    take_away(&a);
    machine = &b;
    CHECK(!packet(&n) && Usb4NetBindingOpen(&n, &driver) == 0 && packet(&n));
    usb4 = Usb4NetBindingEnter(&n);
    CHECK(usb4 != NULL && usb4->Context == &b); /* N5 */
    Usb4NetBindingLeave(&n);

    CHECK(ask(&b) == 0);
    keep(&b);
    offered++; /* N6 */
    CHECK(Usb4NetBindingOpen(&n, &driver) == STATUS_REVISION_MISMATCH && !packet(&n) && b.refs == 0);
    CHECK(Usb4NetBindingOpen(&n, &driver) == STATUS_REVISION_MISMATCH && ask(&b) == 0);
    keep(&b);
    offered--;
    answer_status = STATUS_DEVICE_NOT_READY;
    CHECK(Usb4NetBindingOpen(&n, &driver) == STATUS_DEVICE_NOT_READY && !packet(&n) && b.refs == 0);
    answer_status = 0;
    CHECK(Usb4NetBindingOpen(&n, &driver) == 0 && packet(&n));
    done(&n, &b);
}

static void a_question_while_binding(void)
{
    struct device a = { .present = true };
    USB4NET_BINDING n;

    machine = target = &a;
    Usb4NetBindingInit(&n);
    during_ioctl = question_from_outside; /* N4 */
    CHECK(Usb4NetBindingOpen(&n, &driver) == 0);
    pthread_join(asker, NULL);
    CHECK(refused == 0 && !packet(&n));
    keep(&a);
    CHECK(Usb4NetBindingOpen(&n, &driver) == 0 && packet(&n));

    CHECK(Usb4NetBindingEnter(&n) != NULL); /* N2: the question waits for the call */
    question_from_outside();
    CHECK(!a.asked && a.refs == 2 && !packet(&n));
    Usb4NetBindingLeave(&n);
    pthread_join(asker, NULL);
    CHECK(refused == 0 && a.asked);
    done(&n, &a); /* N9 */
}

/* N2, N3, N5, N9: senders, the owner and the PnP manager at the same time */
static atomic_bool stop;
static atomic_int updates;
static void *sender(void *p)
{
    long sent = 0;
    while (!atomic_load(&stop))
        sent += packet(p);
    return (void *)sent;
}
static void *pnp(void *p)
{
    struct device *dev = p;
    while (!atomic_load(&stop)) {
        if (ask(dev) != 0) {
            keep(dev);
            continue;
        }
        take_away(dev);
        atomic_fetch_add(&updates, 1);
        pthread_mutex_lock(&big);
        dev->present = true;
        pthread_mutex_unlock(&big);
        usleep(20);
    }
    return NULL;
}
static void all_at_once(void)
{
    struct device a = { .present = true };
    USB4NET_BINDING *n = malloc(sizeof(*n));
    pthread_t threads[3];
    void *result[3];
    int i;

    machine = &a;
    Usb4NetBindingInit(n);
    pthread_create(&threads[0], NULL, sender, n);
    pthread_create(&threads[1], NULL, sender, n);
    pthread_create(&threads[2], NULL, pnp, &a);
    while (atomic_load(&updates) < 300)
        if (!packet(n))
            (void)Usb4NetBindingOpen(n, &driver);
    atomic_store(&stop, true);
    for (i = 0; i < 3; i++)
        pthread_join(threads[i], &result[i]);
    CHECK(Usb4NetBindingOpen(n, &driver) == 0 && packet(n));
    CHECK((long)result[0] > 0 && (long)result[1] > 0);
    done(n, &a);
    free(n);
}

/* N10, N11: a look every second; the numbers are seconds */
#define SECOND 10000000ull
static BOOLEAN look(USB4NET_LINK_WATCH *w, BOOLEAN was_up, BOOLEAN bound, BOOLEAN up, unsigned at)
{
    return Usb4NetLinkWatch(w, was_up, bound, up, at * SECOND);
}
static void a_lost_link(void)
{
    USB4NET_LINK_WATCH w = { FALSE, FALSE, 0 };
    unsigned t;

    /* nothing was up, or only the cable went: sleep with the display */
    CHECK(!look(&w, FALSE, FALSE, FALSE, 1) && !look(&w, FALSE, TRUE, FALSE, 2));
    CHECK(!look(&w, TRUE, TRUE, TRUE, 3) && !look(&w, TRUE, TRUE, FALSE, 4));

    /* AppleUsb4 goes, is back after 50 s and has its link 50 s later */
    CHECK(look(&w, TRUE, FALSE, FALSE, 100));
    for (t = 101; t < 150; t++)
        CHECK(look(&w, FALSE, FALSE, FALSE, t));
    for (; t < 200; t++)
        CHECK(look(&w, FALSE, TRUE, FALSE, t));
    CHECK(!look(&w, FALSE, TRUE, TRUE, t) && !look(&w, TRUE, TRUE, TRUE, t + 1));

    /* the same again, but the link does not come: 60 s from its return, then sleep */
    CHECK(look(&w, TRUE, FALSE, FALSE, 300) && look(&w, FALSE, TRUE, FALSE, 310));
    CHECK(look(&w, FALSE, TRUE, FALSE, 369) && !look(&w, FALSE, TRUE, FALSE, 370));
    CHECK(!look(&w, FALSE, TRUE, FALSE, 371) && !look(&w, FALSE, FALSE, FALSE, 372));

    /* AppleUsb4 does not come back */
    CHECK(look(&w, TRUE, FALSE, FALSE, 400) && look(&w, FALSE, FALSE, FALSE, 459));
    CHECK(!look(&w, FALSE, FALSE, FALSE, 460) && !look(&w, FALSE, FALSE, FALSE, 461));
}

int main(void)
{
    alarm(60);
    one_after_the_other();
    a_question_while_binding();
    a_lost_link();
    all_at_once();
    printf("usb4net binding: %d checks passed\n", checks);
    return 0;
}
