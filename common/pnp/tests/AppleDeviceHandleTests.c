/* SPDX-License-Identifier: MIT */
/*
 * AppleDeviceHandle.h, unchanged, against a simulated PnP manager: a device that
 * comes and goes, its open handles and references, and the registrations with the
 * callbacks that run for them. The names H1 to H10 are the header's.
 */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* -- What the header needs from ntddk.h ------------------------------------ */

#define _NTDDK_
#define _In_
#define _Out_
#define _Inout_
#define _Inout_opt_
#define VOID void
#define TRUE 1
#define FALSE 0
#define UNICODE_NULL 0
#define PASSIVE_LEVEL 0
#define OBJ_KERNEL_HANDLE 1
#define OBJ_CASE_INSENSITIVE 2
#define FILE_ATTRIBUTE_NORMAL 0
#define FILE_SHARE_READ 1
#define FILE_SHARE_WRITE 2
#define FILE_OPEN 1
#define FILE_SYNCHRONOUS_IO_NONALERT 0x20
#define SYNCHRONIZE 0x100000u
#define GENERIC_READ 0x80000000u
#define STATUS_SUCCESS 0
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000Du)
#define STATUS_DELETE_PENDING ((NTSTATUS)0xC0000056u)
#define STATUS_DEVICE_DOES_NOT_EXIST ((NTSTATUS)0xC00000C0u)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009Au)
#define NT_SUCCESS(s) ((s) >= 0)

typedef int32_t NTSTATUS;
typedef uint32_t ULONG, ACCESS_MASK;
typedef unsigned char BOOLEAN;
typedef void *PVOID, *HANDLE;
typedef uint16_t WCHAR, *PZZWSTR;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID;
typedef struct { const WCHAR *Buffer; } UNICODE_STRING;
typedef struct { const UNICODE_STRING *Name; } OBJECT_ATTRIBUTES;
typedef struct { int unused; } IO_STATUS_BLOCK, DRIVER_OBJECT, *PDRIVER_OBJECT;
typedef struct { uint16_t Version, Size; GUID Event; PVOID FileObject; } TARGET_DEVICE_REMOVAL_NOTIFICATION;
typedef NTSTATUS DRIVER_NOTIFICATION_CALLBACK_ROUTINE(PVOID, PVOID);
typedef struct { pthread_mutex_t m; } KMUTEX;
typedef struct device DEVICE_OBJECT, *PDEVICE_OBJECT;
typedef struct { struct device *dev; int refs; } FILE_OBJECT, *PFILE_OBJECT; /* the handle's is one */
enum { Executive, KernelMode, EventCategoryTargetDeviceChange };
static int file_type, *IoFileObjectType_ = &file_type, **IoFileObjectType = &IoFileObjectType_;

/* -- The simulated machine -------------------------------------------------- */

struct device {
    bool present, asked;
    int refs; /* handles and file object references */
    int calls;
};
struct registration {
    struct device *dev;
    DRIVER_NOTIFICATION_CALLBACK_ROUTINE *fn;
    void *ctx;
    int running;
    bool removed, freed;
    struct registration *next;
};

static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t idle = PTHREAD_COND_INITIALIZER;
static struct device *machine; /* what the interface name leads to */
static struct registration *regs;
static int registered, pool, creates, checks;
static bool register_fails;
static void (*after_create)(void), (*before_register)(void), (*after_register)(void),
    (*before_unregister)(void);
static _Thread_local int locks_held;

#define CHECK(c) do { atomic_fetch_add((_Atomic int *)&checks, 1); \
    if (!(c)) { printf("FAIL %s:%d %s\n", __func__, __LINE__, #c); exit(1); } } while (0)

static void hook(void (**h)(void))
{
    void (*f)(void) = *h;
    if (f != NULL) { *h = NULL; f(); }
}
static int KeGetCurrentIrql(void) { return PASSIVE_LEVEL; }
#define RtlZeroMemory(p, n) memset(p, 0, n)
static size_t RtlCompareMemory(const void *a, const void *b, size_t n)
{
    size_t i;
    for (i = 0; i < n && ((const char *)a)[i] == ((const char *)b)[i]; i++) { }
    return i;
}
static void KeInitializeMutex(KMUTEX *k, ULONG level) { (void)level; pthread_mutex_init(&k->m, NULL); }
static NTSTATUS KeWaitForSingleObject(KMUTEX *k, int why, int mode, BOOLEAN alertable, void *timeout)
{
    (void)why; (void)mode; (void)alertable; (void)timeout;
    CHECK(locks_held == 0);
    pthread_mutex_lock(&k->m);
    locks_held++;
    return STATUS_SUCCESS;
}
static int KeReleaseMutex(KMUTEX *k, BOOLEAN wait)
{
    (void)wait;
    CHECK(locks_held == 1);
    locks_held--;
    pthread_mutex_unlock(&k->m);
    return 0;
}
static NTSTATUS IoGetDeviceInterfaces(const GUID *guid, void *pdo, ULONG flags, PZZWSTR *links)
{
    (void)guid; (void)pdo; (void)flags;
    *links = calloc(4, sizeof(WCHAR));
    pthread_mutex_lock(&big);
    pool++;
    if (machine != NULL && machine->present)
        (*links)[0] = 'P';
    pthread_mutex_unlock(&big);
    return STATUS_SUCCESS;
}
static void ExFreePool(void *p) { pthread_mutex_lock(&big); pool--; pthread_mutex_unlock(&big); free(p); }
static void RtlInitUnicodeString(UNICODE_STRING *s, const WCHAR *t) { s->Buffer = t; }
#define InitializeObjectAttributes(a, n, f, r, s) ((a)->Name = (n))
static NTSTATUS ZwCreateFile(HANDLE *h, ACCESS_MASK access, OBJECT_ATTRIBUTES *oa, IO_STATUS_BLOCK *iosb,
                             void *size, ULONG attr, ULONG share, ULONG disp, ULONG options, void *ea,
                             ULONG ealen)
{
    NTSTATUS status = STATUS_DEVICE_DOES_NOT_EXIST;
    (void)iosb; (void)size; (void)attr; (void)share; (void)disp; (void)ea; (void)ealen;
    CHECK((access & SYNCHRONIZE) != 0 && options == FILE_SYNCHRONOUS_IO_NONALERT);
    CHECK(oa->Name->Buffer[0] == 'P');
    pthread_mutex_lock(&big);
    creates++;
    if (machine != NULL && machine->asked) {
        status = STATUS_DELETE_PENDING; /* a driver that agreed to go refuses new opens */
    } else if (machine != NULL && machine->present) {
        FILE_OBJECT *f = calloc(1, sizeof(*f));
        f->dev = machine;
        f->refs = 1;
        machine->refs++;
        *h = f;
        status = STATUS_SUCCESS;
    }
    pthread_mutex_unlock(&big);
    if (NT_SUCCESS(status))
        hook(&after_create);
    return status;
}
static NTSTATUS ObReferenceObjectByHandle(HANDLE h, ACCESS_MASK access, int *type, int mode, PVOID *out, void *info)
{
    (void)access; (void)type; (void)mode; (void)info;
    pthread_mutex_lock(&big);
    ((FILE_OBJECT *)h)->refs++;
    ((FILE_OBJECT *)h)->dev->refs++;
    pthread_mutex_unlock(&big);
    *out = h;
    return STATUS_SUCCESS;
}
static void ObReferenceObject(PFILE_OBJECT f)
{
    pthread_mutex_lock(&big);
    f->refs++;
    f->dev->refs++;
    pthread_mutex_unlock(&big);
}
static void ObDereferenceObject(PFILE_OBJECT f)
{
    bool last;
    pthread_mutex_lock(&big);
    f->dev->refs--;
    last = --f->refs == 0;
    pthread_mutex_unlock(&big);
    if (last)
        free(f);
}
static NTSTATUS ZwClose(HANDLE h)
{
    ObDereferenceObject(h);
    return STATUS_SUCCESS;
}
static PDEVICE_OBJECT IoGetRelatedDeviceObject(PFILE_OBJECT f) { return f->dev; }
static NTSTATUS IoRegisterPlugPlayNotification(int category, ULONG flags, PVOID data, PDRIVER_OBJECT driver,
                                               DRIVER_NOTIFICATION_CALLBACK_ROUTINE *fn, PVOID ctx, PVOID *entry)
{
    struct registration *r;
    CHECK(category == EventCategoryTargetDeviceChange && flags == 0 && driver != NULL);
    CHECK(locks_held == 0); /* H7 */
    hook(&before_register);
    if (register_fails)
        return STATUS_INSUFFICIENT_RESOURCES;
    r = calloc(1, sizeof(*r));
    r->dev = ((FILE_OBJECT *)data)->dev;
    r->fn = fn;
    r->ctx = ctx;
    pthread_mutex_lock(&big);
    r->next = regs;
    regs = r;
    registered++;
    pthread_mutex_unlock(&big);
    *entry = r;
    hook(&after_register);
    return STATUS_SUCCESS;
}
static NTSTATUS IoUnregisterPlugPlayNotificationEx(PVOID entry)
{
    struct registration *r = entry;
    CHECK(locks_held == 0); /* H7 */
    hook(&before_unregister);
    pthread_mutex_lock(&big);
    r->removed = true;
    while (r->running != 0)
        pthread_cond_wait(&idle, &big);
    registered--;
    pthread_mutex_unlock(&big);
    return STATUS_SUCCESS;
}

#include "../AppleDeviceHandle.h"

/* -- The PnP manager -------------------------------------------------------- */

static void tell(struct device *dev, uint32_t first)
{
    struct registration *r;
    TARGET_DEVICE_REMOVAL_NOTIFICATION n = { 1, sizeof(n), { first, 0x46f0, 0x11d0,
        { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f } }, NULL };

    pthread_mutex_lock(&big);
    for (r = regs; r != NULL; r = r->next) {
        if (r->removed || r->dev != dev)
            continue;
        r->running++;
        pthread_mutex_unlock(&big);
        CHECK(r->fn(&n, r->ctx) == STATUS_SUCCESS);
        pthread_mutex_lock(&big);
        r->running--;
        pthread_cond_broadcast(&idle);
    }
    pthread_mutex_unlock(&big);
}
static int ask(struct device *dev)
{
    int refs;
    tell(dev, 0xcb3a4006u);
    pthread_mutex_lock(&big);
    refs = dev->refs;
    dev->asked = refs == 0;
    pthread_mutex_unlock(&big);
    return refs;
}
static void keep(struct device *dev)
{
    pthread_mutex_lock(&big);
    dev->asked = false;
    pthread_mutex_unlock(&big);
    tell(dev, 0xcb3a4007u);
}
static void take_away(struct device *dev)
{
    pthread_mutex_lock(&big);
    dev->present = false;
    dev->asked = false;
    pthread_mutex_unlock(&big);
    tell(dev, 0xcb3a4008u);
}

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
    switching_devices();
    all_at_once();
    the_owner_goes();
    printf("device handle: %d checks passed\n", checks);
    return 0;
}
