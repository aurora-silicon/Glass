/* SPDX-License-Identifier: MIT */
/*
 * Host contract tests for common/smc/AppleSmcClient.h (included unchanged)
 * against a simulated PnP manager + IRP dispatch layer.
 *
 * Failure modes verified (matching AppleSmcClient.h C1..C5):
 *   C1 (S3): fresh stack-allocated Open losing an H6 QUERY_REMOVE race returns
 *            STATUS_DELETE_PENDING and unregisters the PnP callback before
 *            returning so subsequent REMOVE_COMPLETE never touches freed stack.
 *   C2 (H9): persistent client that already owns a PnP registration keeps it
 *            across a failed reopen so REMOVE_COMPLETE clears Leaving and the
 *            next Open succeeds against the replacement device.
 *   C3 (S5): STATUS_UNSUCCESSFUL (SMC key-not-found) keeps the handle open;
 *            STATUS_DEVICE_REMOVED drops the handle while keeping the PnP
 *            registration alive.
 *   C4:      pended IRP exceeding TimeoutMs raises to APC_LEVEL before
 *            checking the event and calling IoCancelIrp, then waits for
 *            completion and returns STATUS_CANCELLED.
 *   C5:      AppleSmcClientOneShot passes APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS
 *            (500 ms, never 0) and leaves zero open handles or live PnP
 *            registrations on both success and H6 failed open.
 */

#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -- Minimal ntddk.h shim for host testing --------------------------------- */

#define _NTDDK_
#define _In_
#define _Out_
#define _Out_opt_
#define _Inout_
#define _Inout_opt_
#define _In_reads_bytes_opt_(n)
#define VOID void
#define TRUE 1
#define FALSE 0
#define UNICODE_NULL 0
#define PASSIVE_LEVEL 0
#define APC_LEVEL 1
#define OBJ_KERNEL_HANDLE 1
#define OBJ_CASE_INSENSITIVE 2
#define FILE_ATTRIBUTE_NORMAL 0
#define FILE_SHARE_READ 1
#define FILE_SHARE_WRITE 2
#define FILE_OPEN 1
#define FILE_SYNCHRONOUS_IO_NONALERT 0x20
#define FILE_READ_DATA 0x0001u
#define SYNCHRONIZE 0x00100000u
#define GENERIC_READ 0x80000000u
#define STATUS_SUCCESS ((NTSTATUS)0x00000000)
#define STATUS_PENDING ((NTSTATUS)0x00000103)
#define STATUS_TIMEOUT ((NTSTATUS)0x00000102)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xC0000001u)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000Du)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xC0000010u)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184u)
#define STATUS_DELETE_PENDING ((NTSTATUS)0xC0000056u)
#define STATUS_DEVICE_DOES_NOT_EXIST ((NTSTATUS)0xC00000C0u)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3u)
#define STATUS_DEVICE_REMOVED ((NTSTATUS)0xC00002B6u)
#define STATUS_NO_SUCH_DEVICE ((NTSTATUS)0xC000000Eu)
#define STATUS_INVALID_HANDLE ((NTSTATUS)0xC0000008u)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009Au)
#define STATUS_CANCELLED ((NTSTATUS)0xC0000120u)
#define NT_SUCCESS(s) ((s) >= 0)

typedef int32_t NTSTATUS;
typedef uint32_t ULONG, ACCESS_MASK;
typedef int64_t LONGLONG;
typedef unsigned char BOOLEAN, KIRQL;
typedef void *PVOID, *HANDLE;
typedef uint16_t WCHAR, *PZZWSTR;

typedef union {
    LONGLONG QuadPart;
} LARGE_INTEGER;

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t Data4[8];
} GUID;

typedef struct {
    const WCHAR *Buffer;
} UNICODE_STRING;

typedef struct {
    const UNICODE_STRING *Name;
} OBJECT_ATTRIBUTES;

typedef struct {
    NTSTATUS Status;
    uintptr_t Information;
} IO_STATUS_BLOCK;

typedef struct {
    int unused;
} DRIVER_OBJECT, *PDRIVER_OBJECT;

typedef struct {
    uint16_t Version;
    uint16_t Size;
    GUID Event;
    PVOID FileObject;
} TARGET_DEVICE_REMOVAL_NOTIFICATION;

typedef NTSTATUS DRIVER_NOTIFICATION_CALLBACK_ROUTINE(PVOID, PVOID);

typedef struct {
    int is_event;
    int signaled;
    pthread_mutex_t m;
} KEVENT, *PKEVENT;

typedef struct {
    int is_event;
    pthread_mutex_t m;
} KMUTEX;

typedef struct sim_device {
    int id;
    int open_handles;
    int file_refs;
} DEVICE_OBJECT, *PDEVICE_OBJECT;

typedef struct sim_file {
    PDEVICE_OBJECT dev;
    int refs;
} FILE_OBJECT, *PFILE_OBJECT;

typedef struct sim_irp_stack {
    PFILE_OBJECT FileObject;
} IO_STACK_LOCATION;

typedef struct sim_irp {
    ULONG Ioctl;
    PDEVICE_OBJECT DevObj;
    const void *InBuf;
    ULONG InLen;
    void *OutBuf;
    ULONG OutLen;
    PKEVENT Event;
    IO_STATUS_BLOCK *Iosb;
    IO_STACK_LOCATION NextStack;
    BOOLEAN Cancelled;
} IRP, *PIRP;

enum { Executive, KernelMode, NotificationEvent, EventCategoryTargetDeviceChange };
static int g_file_type_val;
static int *g_file_type_ptr = &g_file_type_val;
static int **IoFileObjectType = &g_file_type_ptr;

/* -- Simulated PnP + IRP environment --------------------------------------- */

typedef struct sim_notice {
    BOOLEAN live;
    PDEVICE_OBJECT dev;
    DRIVER_NOTIFICATION_CALLBACK_ROUTINE *cb;
    PVOID ctx;
} SIM_NOTICE;

#define MAX_SIM_NOTICES 32

static KIRQL g_irql = PASSIVE_LEVEL;
static PDEVICE_OBJECT g_current_dev = NULL;
static SIM_NOTICE g_notices[MAX_SIM_NOTICES];
static int g_live_notices = 0;

/* Test hooks */
static BOOLEAN g_inject_h6_query_remove_during_register = FALSE;
static NTSTATUS g_next_ioctl_status = STATUS_SUCCESS;
static BOOLEAN g_next_ioctl_pend = FALSE;
static BOOLEAN g_last_cancel_at_apc = FALSE;
static BOOLEAN g_last_cancelled = FALSE;
static LONGLONG g_last_wait_quad = 0;
static int g_cancel_count = 0;
static uint32_t g_last_ioctl_func = 0;

static void check(bool cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "apple-smc-client: FAIL: %s\n", what);
        exit(1);
    }
}

static void RtlZeroMemory(void *p, size_t n) { memset(p, 0, n); }
static void RtlCopyMemory(void *d, const void *s, size_t n) { memcpy(d, s, n); }
static size_t RtlCompareMemory(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    size_t i;
    for (i = 0; i < n; i++) {
        if (pa[i] != pb[i])
            return i;
    }
    return n;
}

static KIRQL KeGetCurrentIrql(void) { return g_irql; }
static uint64_t KeQueryInterruptTime(void) { return 0u; }
static void KeRaiseIrql(KIRQL NewIrql, KIRQL *OldIrql)
{
    *OldIrql = g_irql;
    g_irql = NewIrql;
}
static void KeLowerIrql(KIRQL OldIrql) { g_irql = OldIrql; }

static void KeInitializeMutex(KMUTEX *m, ULONG level)
{
    (void)level;
    m->is_event = 0;
    pthread_mutex_init(&m->m, NULL);
}

static void KeReleaseMutex(KMUTEX *m, BOOLEAN wait)
{
    (void)wait;
    pthread_mutex_unlock(&m->m);
}

static void KeInitializeEvent(KEVENT *e, int type, BOOLEAN state)
{
    (void)type;
    e->is_event = 1;
    e->signaled = state ? 1 : 0;
    pthread_mutex_init(&e->m, NULL);
}

static int KeReadStateEvent(KEVENT *e) { return e->signaled; }

static NTSTATUS KeWaitForSingleObject(void *obj, int reason, int mode,
                                      BOOLEAN alertable, LARGE_INTEGER *timeout)
{
    int *tag = (int *)obj;
    (void)reason;
    (void)mode;
    (void)alertable;

    if (*tag == 0) {
        KMUTEX *m = (KMUTEX *)obj;
        pthread_mutex_lock(&m->m);
        return STATUS_SUCCESS;
    } else {
        KEVENT *e = (KEVENT *)obj;
        if (timeout != NULL) {
            g_last_wait_quad = timeout->QuadPart;
            if (!e->signaled)
                return STATUS_TIMEOUT;
            return STATUS_SUCCESS;
        }
        check(e->signaled != 0, "indefinite wait only after event signaled");
        return STATUS_SUCCESS;
    }
}

static void RtlInitUnicodeString(UNICODE_STRING *u, const WCHAR *s) { u->Buffer = s; }
static void InitializeObjectAttributes(OBJECT_ATTRIBUTES *a, UNICODE_STRING *n,
                                       ULONG attr, HANDLE root, PVOID sd)
{
    (void)attr;
    (void)root;
    (void)sd;
    a->Name = n;
}

static void ExFreePool(void *p) { free(p); }

static NTSTATUS IoGetDeviceInterfaces(const GUID *iface, PVOID pdo, ULONG flags,
                                      PZZWSTR *out)
{
    WCHAR *buf;
    (void)iface;
    (void)pdo;
    (void)flags;
    if (g_current_dev == NULL)
        return STATUS_DEVICE_DOES_NOT_EXIST;
    buf = (WCHAR *)calloc(4, sizeof(WCHAR));
    buf[0] = (WCHAR)'S';
    buf[1] = (WCHAR)'M';
    buf[2] = (WCHAR)'C';
    *out = buf;
    return STATUS_SUCCESS;
}

static NTSTATUS ZwCreateFile(HANDLE *out, ACCESS_MASK acc, OBJECT_ATTRIBUTES *attrs,
                             IO_STATUS_BLOCK *iosb, PVOID alloc, ULONG fattr,
                             ULONG share, ULONG disp, ULONG opts, PVOID ea, ULONG ealen)
{
    FILE_OBJECT *f;
    (void)acc;
    (void)attrs;
    (void)iosb;
    (void)alloc;
    (void)fattr;
    (void)share;
    (void)disp;
    (void)opts;
    (void)ea;
    (void)ealen;
    if (g_current_dev == NULL)
        return STATUS_DEVICE_DOES_NOT_EXIST;
    f = (FILE_OBJECT *)calloc(1, sizeof(*f));
    f->dev = g_current_dev;
    f->refs = 1;
    g_current_dev->open_handles++;
    g_current_dev->file_refs++;
    *out = f;
    return STATUS_SUCCESS;
}

static void ObReferenceObject(PVOID obj)
{
    FILE_OBJECT *f = (FILE_OBJECT *)obj;
    f->refs++;
    f->dev->file_refs++;
}

static NTSTATUS ObReferenceObjectByHandle(HANDLE h, ACCESS_MASK acc, void *type,
                                          int mode, PVOID *out, PVOID info)
{
    FILE_OBJECT *f = (FILE_OBJECT *)h;
    (void)acc;
    (void)type;
    (void)mode;
    (void)info;
    ObReferenceObject(f);
    *out = f;
    return STATUS_SUCCESS;
}

static void ObDereferenceObject(PVOID obj)
{
    FILE_OBJECT *f = (FILE_OBJECT *)obj;
    f->refs--;
    f->dev->file_refs--;
    check(f->refs >= 0 && f->dev->file_refs >= 0, "file refcount underflow");
    if (f->refs == 0)
        free(f);
}

static NTSTATUS ZwClose(HANDLE h)
{
    FILE_OBJECT *f = (FILE_OBJECT *)h;
    f->dev->open_handles--;
    check(f->dev->open_handles >= 0, "handle refcount underflow");
    ObDereferenceObject(f);
    return STATUS_SUCCESS;
}

static PDEVICE_OBJECT IoGetRelatedDeviceObject(PFILE_OBJECT f) { return f->dev; }

static void fire_pnp_event(PDEVICE_OBJECT dev, ULONG event_first)
{
    TARGET_DEVICE_REMOVAL_NOTIFICATION n;
    int i;

    RtlZeroMemory(&n, sizeof(n));
    n.Event.Data1 = event_first;
    n.Event.Data2 = 0x46f0u;
    n.Event.Data3 = 0x11d0u;
    n.Event.Data4[0] = 0xb0u;
    n.Event.Data4[1] = 0x8fu;
    n.Event.Data4[2] = 0x00u;
    n.Event.Data4[3] = 0x60u;
    n.Event.Data4[4] = 0x97u;
    n.Event.Data4[5] = 0x13u;
    n.Event.Data4[6] = 0x05u;
    n.Event.Data4[7] = 0x3fu;

    for (i = 0; i < MAX_SIM_NOTICES; i++) {
        if (g_notices[i].live && g_notices[i].dev == dev)
            g_notices[i].cb(&n, g_notices[i].ctx);
    }
}

static NTSTATUS IoRegisterPlugPlayNotification(int cat, ULONG flags, PVOID target,
                                               PDRIVER_OBJECT drv,
                                               DRIVER_NOTIFICATION_CALLBACK_ROUTINE *cb,
                                               PVOID ctx, PVOID *entry)
{
    FILE_OBJECT *f = (FILE_OBJECT *)target;
    int i;
    (void)cat;
    (void)flags;
    (void)drv;

    for (i = 0; i < MAX_SIM_NOTICES; i++) {
        if (!g_notices[i].live) {
            g_notices[i].live = TRUE;
            g_notices[i].dev = f->dev;
            g_notices[i].cb = cb;
            g_notices[i].ctx = ctx;
            g_live_notices++;
            *entry = &g_notices[i];
            if (g_inject_h6_query_remove_during_register) {
                g_inject_h6_query_remove_during_register = FALSE;
                fire_pnp_event(f->dev, 0xcb3a4006u); /* QUERY_REMOVE */
            }
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS IoUnregisterPlugPlayNotificationEx(PVOID entry)
{
    SIM_NOTICE *n = (SIM_NOTICE *)entry;
    check(n != NULL && n->live, "double or invalid PnP unregister");
    n->live = FALSE;
    n->dev = NULL;
    n->cb = NULL;
    n->ctx = NULL;
    g_live_notices--;
    return STATUS_SUCCESS;
}

static PIRP IoBuildDeviceIoControlRequest(ULONG ioctl, PDEVICE_OBJECT dev,
                                          const void *inBuf, ULONG inLen,
                                          void *outBuf, ULONG outLen,
                                          BOOLEAN internal, PKEVENT evt,
                                          IO_STATUS_BLOCK *iosb)
{
    IRP *irp = (IRP *)calloc(1, sizeof(*irp));
    (void)internal;
    irp->Ioctl = ioctl;
    irp->DevObj = dev;
    irp->InBuf = inBuf;
    irp->InLen = inLen;
    irp->OutBuf = outBuf;
    irp->OutLen = outLen;
    irp->Event = evt;
    irp->Iosb = iosb;
    return irp;
}

static IO_STACK_LOCATION *IoGetNextIrpStackLocation(PIRP irp)
{
    return &irp->NextStack;
}

static BOOLEAN IoCancelIrp(PIRP irp)
{
    g_cancel_count++;
    g_last_cancelled = TRUE;
    g_last_cancel_at_apc = (g_irql == APC_LEVEL) ? TRUE : FALSE;
    irp->Cancelled = TRUE;
    irp->Iosb->Status = STATUS_CANCELLED;
    irp->Event->signaled = 1;
    free(irp);
    return TRUE;
}

static NTSTATUS IoCallDriver(PDEVICE_OBJECT dev, PIRP irp)
{
    NTSTATUS st = g_next_ioctl_status;
    check(dev != NULL && irp->NextStack.FileObject != NULL, "IRP targets valid device/file");
    check(irp->NextStack.FileObject->dev == dev, "FileObject matches DeviceObject");
    check(irp->InLen >= sizeof(uint32_t) * 2u, "valid DIAG_IN length");
    {
        const uint32_t *words = (const uint32_t *)irp->InBuf;
        g_last_ioctl_func = words[1];
    }
    if (g_next_ioctl_pend) {
        g_next_ioctl_pend = FALSE;
        return STATUS_PENDING;
    }
    irp->Iosb->Status = st;
    irp->Event->signaled = 1;
    free(irp);
    return st;
}

/* Include the real header under test, unchanged. */
#include "../AppleSmcClient.h"

static DRIVER_OBJECT g_drv;

/* C1 (S3): stack-allocated client returning on failed fresh Open without Close. */
static NTSTATUS open_stack_client_h6_without_close(void)
{
    APPLE_SMC_CLIENT stack_cli;
    AppleSmcClientInit(&stack_cli);
    return AppleSmcClientOpen(&stack_cli, &g_drv, FILE_READ_DATA);
}

static void test_c1_stack_failed_open_cleanup(void)
{
    DEVICE_OBJECT dev = { .id = 1 };
    NTSTATUS st;

    g_current_dev = &dev;
    g_inject_h6_query_remove_during_register = TRUE;
    st = open_stack_client_h6_without_close();
    check(st == STATUS_DELETE_PENDING, "C1: H6 race returns STATUS_DELETE_PENDING");
    check(g_live_notices == 0, "C1: fresh failed open unregistered PnP callback (no stack UAF)");
    check(dev.open_handles == 0 && dev.file_refs == 0, "C1: no leaked handle or file refs");

    /* Firing REMOVE_COMPLETE after stack frame returned must be a safe no-op. */
    fire_pnp_event(&dev, 0xcb3a4008u);
    check(g_live_notices == 0, "C1: REMOVE_COMPLETE after stack return is clean");
}

/* C2 (H9): persistent client keeps PnP notice across failed reopen, then adopts new device. */
static void test_c2_persistent_h9_and_takeover(void)
{
    DEVICE_OBJECT dev1 = { .id = 10 };
    DEVICE_OBJECT dev2 = { .id = 20 };
    APPLE_SMC_CLIENT cli;
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;

    g_current_dev = &dev1;
    AppleSmcClientInit(&cli);
    check(AppleSmcClientOpen(&cli, &g_drv, FILE_READ_DATA) == STATUS_SUCCESS, "C2: initial open");
    check(AppleSmcClientIsOpen(&cli) && g_live_notices == 1, "C2: open with 1 notice");

    /* Windows initiates live update: QUERY_REMOVE releases dev1 handle immediately. */
    fire_pnp_event(&dev1, 0xcb3a4006u);
    check(!AppleSmcClientIsOpen(&cli), "C2: handle closed on QUERY_REMOVE");
    check(dev1.open_handles == 0 && dev1.file_refs == 0, "C2: dev1 refs dropped for update");
    check(g_live_notices == 1, "C2: PnP notice stays registered (H9)");

    /* Call during update returns STATUS_DEVICE_NOT_READY. */
    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_STATUS;
    check(AppleSmcClientCall(&cli, &in, &out, APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS) ==
              STATUS_DEVICE_NOT_READY,
          "C2: call during update returns STATUS_DEVICE_NOT_READY");

    /* Reopen while Leaving returns STATUS_DELETE_PENDING and KEEPS the H9 notice! */
    check(AppleSmcClientOpen(&cli, &g_drv, FILE_READ_DATA) == STATUS_DELETE_PENDING,
          "C2: reopen while Leaving rejected");
    check(g_live_notices == 1, "C2: H9 notice preserved across persistent failed reopen");

    /* REMOVE_COMPLETE clears Leaving; replacement dev2 publishes interface. */
    fire_pnp_event(&dev1, 0xcb3a4008u);
    g_current_dev = &dev2;
    check(AppleSmcClientOpen(&cli, &g_drv, FILE_READ_DATA) == STATUS_SUCCESS,
          "C2: reopen binds replacement device");
    check(AppleSmcClientIsOpen(&cli) && g_live_notices == 1, "C2: live on dev2 with 1 notice");
    check(dev2.open_handles == 1, "C2: dev2 handle open");

    AppleSmcClientClose(&cli);
    check(g_live_notices == 0 && dev2.open_handles == 0 && dev2.file_refs == 0,
          "C2: clean close");
}

/* C3 (S5): key-not-found keeps handle open; transport-gone drops handle but keeps notice. */
static void test_c3_status_classification(void)
{
    DEVICE_OBJECT dev = { .id = 30 };
    APPLE_SMC_CLIENT cli;
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;

    g_current_dev = &dev;
    AppleSmcClientInit(&cli);
    check(AppleSmcClientOpen(&cli, &g_drv, FILE_READ_DATA) == STATUS_SUCCESS, "C3: open");

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    g_next_ioctl_status = STATUS_UNSUCCESSFUL;
    check(AppleSmcClientCall(&cli, &in, &out, APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS) ==
              STATUS_UNSUCCESSFUL,
          "C3: key-not-found propagated");
    check(AppleSmcClientIsOpen(&cli) && dev.open_handles == 1,
          "C3: STATUS_UNSUCCESSFUL never drops handle (S5)");

    g_next_ioctl_status = STATUS_DEVICE_REMOVED;
    check(AppleSmcClientCall(&cli, &in, &out, APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS) ==
              STATUS_DEVICE_REMOVED,
          "C3: DEVICE_REMOVED propagated");
    check(!AppleSmcClientIsOpen(&cli) && dev.open_handles == 0 && g_live_notices == 1,
          "C3: DEVICE_REMOVED drops handle while preserving H9 notice");

    g_next_ioctl_status = STATUS_SUCCESS;
    AppleSmcClientClose(&cli);
    check(g_live_notices == 0, "C3: close cleans up notice");
}

/* C4: pended IRP timeout cancels safely at APC_LEVEL and returns STATUS_CANCELLED. */
static void test_c4_bounded_timeout_and_apc_cancel(void)
{
    DEVICE_OBJECT dev = { .id = 40 };
    APPLE_SMC_CLIENT cli;
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS st;

    check(APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS == 500u, "C4: default timeout is 500 ms");
    g_current_dev = &dev;
    AppleSmcClientInit(&cli);
    check(AppleSmcClientOpen(&cli, &g_drv, FILE_READ_DATA) == STATUS_SUCCESS, "C4: open");

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    g_next_ioctl_pend = TRUE;
    g_last_cancelled = FALSE;
    g_last_cancel_at_apc = FALSE;
    g_last_wait_quad = 0;
    g_cancel_count = 0;

    st = AppleSmcClientCall(&cli, &in, &out, APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS);
    check(st == STATUS_CANCELLED, "C4: timed-out pended IRP returns STATUS_CANCELLED");
    check(g_last_wait_quad == -10000LL * 500LL, "C4: relative 500 ms wait passed");
    check(g_cancel_count == 1 && g_last_cancelled && g_last_cancel_at_apc,
          "C4: IoCancelIrp called once at APC_LEVEL");
    check(g_irql == PASSIVE_LEVEL, "C4: IRQL restored to PASSIVE_LEVEL");

    AppleSmcClientClose(&cli);
    check(g_live_notices == 0 && dev.open_handles == 0 && dev.file_refs == 0, "C4: clean close");
}

/* C5: AppleSmcClientOneShot enforces 500 ms timeout and cleans up on H6 failure & success. */
static void test_c5_oneshot_timeout_and_cleanup(void)
{
    DEVICE_OBJECT dev = { .id = 50 };
    uint8_t key[4] = { 1u, 0u, 0u, 0u };
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS st;

    g_current_dev = &dev;
    g_next_ioctl_pend = TRUE;
    g_last_wait_quad = 0;
    g_last_ioctl_func = 0;
    st = AppleSmcClientOneShot(&g_drv, APPLE_SMCGPIO_DIAG_SET_MTP_RESET, key, 0u, &out);
    check(st == STATUS_CANCELLED, "C5: OneShot cancels timed-out pended IRP");
    check(g_last_wait_quad == -10000LL * (LONGLONG)APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS,
          "C5: OneShot uses APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS (not infinite 0)");
    check(g_last_ioctl_func == APPLE_SMCGPIO_DIAG_SET_MTP_RESET, "C5: function propagated");
    check(g_live_notices == 0 && dev.open_handles == 0 && dev.file_refs == 0,
          "C5: OneShot leaves zero leaked handles or notices");

    g_inject_h6_query_remove_during_register = TRUE;
    st = AppleSmcClientOneShot(&g_drv, APPLE_SMCGPIO_DIAG_SET_DP2HDMI_POWER, key, 0u, &out);
    check(st == STATUS_DELETE_PENDING, "C5: OneShot propagates H6 STATUS_DELETE_PENDING");
    check(g_live_notices == 0 && dev.open_handles == 0 && dev.file_refs == 0,
          "C5: OneShot cleans up completely on failed H6 open");
}

int main(void)
{
    test_c1_stack_failed_open_cleanup();
    test_c2_persistent_h9_and_takeover();
    test_c3_status_classification();
    test_c4_bounded_timeout_and_apc_cancel();
    test_c5_oneshot_timeout_and_cleanup();
    printf("common-smc: AppleSmcClient C1..C5 (S3/H9/S5/500ms-cancel/OneShot) passed\n");
    return 0;
}
