/* SPDX-License-Identifier: MIT */
#ifndef AURORA_COMMON_SIMULATED_PNP_H
#define AURORA_COMMON_SIMULATED_PNP_H

/*
 * A simulated PnP manager for host tests of AppleDeviceHandle.h and of what is built on
 * it: a device that comes and goes, its open handles and references, and the
 * registrations with the callbacks that run for them. Include it first.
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
#define _In_opt_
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
typedef struct { const WCHAR *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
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
    CHECK(oa->Name->Buffer[0] == 'P' || oa->Name->Buffer[0] == '\\'); /* interface, name */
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

#endif /* AURORA_COMMON_SIMULATED_PNP_H */
