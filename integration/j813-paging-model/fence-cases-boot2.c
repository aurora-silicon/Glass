/* SPDX-License-Identifier: MIT
 *
 * Boot 2's fence and completion path (FAILURE-MODES-boot2-fence.md).
 *
 * The eighth program, lost (item 4, the lost-session exits). run.py builds
 * out/gen-lost.c: fence-shim.h, this file's MODEL part, the real types and
 * constants of km/AppleAgxWddmUnifiedRender.c, this file's STUBS part, the REAL
 * code of every loss site, the loss helpers, the service, NotifyHeads and the
 * reset (km/AppleAgxWddmUnifiedRender.c) and AgxwG17SessionGpuOffLocked
 * (km/AppleAgxWddmUnifiedGpu.c), copied unchanged, then this file's CASES part. It
 * links the real core/agxw_agx3_boot.c (the stop, its readback, the power-off)
 * and core/agxw_vm.c (the fence ring).
 *
 * The model stands in for the register file (the two firmware roles'
 * CPU_CONTROL and CPU_STATUS and the GFX and GPX power-state words, as
 * gpu-off-cases.c has them), the job core (scripted results), dxgkrnl's
 * DxgkCbNotifyInterrupt and KeBugCheckEx (a longjmp back to the case).
 *
 * Output: "PASS|FAIL LOST <case>: ...", "LOST END" last.
 */

/* ------------------------------------------------------------------------ */
#if defined(BOOT2_LOST_MODEL)

#include <setjmp.h>
#include "agxw_vm.h"
#include "agxw_agx3_job.h"
#include "agxw_agx3_refusal.h"
#include "agxw_clock.h"
#if defined(__has_include)
#if __has_include("agxw_g15_boot.h")
#include "agxw_g15_boot.h"
#endif
#if __has_include("agxw_agx3_pmc.h")
#include "agxw_agx3_pmc.h"
#define HARNESS_HAS_PMC 1
#endif
#endif
#include "kmd_uapi.h"

/* The WDK names the copied code uses beyond fence-shim.h. */
typedef struct { int Unused; } WORK_QUEUE_ITEM;
typedef struct { int Signaled; } KEVENT, *PKEVENT;
typedef void *PIO_WORKITEM, *PFILE_OBJECT, *PDEVICE_OBJECT, *PKTHREAD;
typedef struct { void *Unused[4]; } APPLE_SMC_CLIENT;
typedef struct { int Unused; } APPLE_DEVICE_HANDLE;
typedef struct _AGXW_G17_UMA_SLAB AGXW_G17_UMA_SLAB;
typedef struct _AGXW_G17_UMA_CHUNK AGXW_G17_UMA_CHUNK;
typedef struct _AGXW_PRIMARY_WRITE_SET AGXW_PRIMARY_WRITE_SET;
typedef struct _AGXW_G17_POOL_COUNTERS {
    ULONG Hits;
    ULONG Live;
    ULONG64 LiveUs;
    LONG PrewarmStatus;
} AGXW_G17_POOL_COUNTERS;
typedef enum { KernelMode = 0 } KPROCESSOR_MODE;
typedef enum { Executive = 0 } KWAIT_REASON;
typedef enum { KeyValuePartialInformation = 2 } KEY_VALUE_INFORMATION_CLASS;
typedef struct _KEY_VALUE_PARTIAL_INFORMATION {
    ULONG TitleIndex;
    ULONG Type;
    ULONG DataLength;
    UCHAR Data[1];
} KEY_VALUE_PARTIAL_INFORMATION, *PKEY_VALUE_PARTIAL_INFORMATION;
#define IO_NO_INCREMENT 0
#define KEY_READ 0x20019u
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define POOL_FLAG_NON_PAGED 0x40ull
#undef KeMemoryBarrier
#define KeMemoryBarrier() ((void)0)
static inline VOID KeClearEvent(PKEVENT Event) { if (Event != NULL) Event->Signaled = 0; }
static inline LONG KeResetEvent(PKEVENT Event)
{
    LONG prev = Event != NULL ? Event->Signaled : 0;
    if (Event != NULL) Event->Signaled = 0;
    return prev;
}
static inline LONG KeSetEvent(PKEVENT Event, LONG Increment, BOOLEAN Wait)
{
    LONG prev = Event != NULL ? Event->Signaled : 0;
    (void)Increment; (void)Wait;
    if (Event != NULL) Event->Signaled = 1;
    return prev;
}
static inline VOID KeStallExecutionProcessor(ULONG Microseconds) { (void)Microseconds; }
static inline void agxw_g14_v27_2_job_set_barriers_ctx(struct agxw_g17_job *j, uint32_t f, uint32_t c, uint16_t v, uint16_t d)
{ (void)j; (void)f; (void)c; (void)v; (void)d; }
static inline void agxw_g14_v27_2_job_set_usc_base(struct agxw_g17_job *j, uint64_t b)
{ (void)j; (void)b; }
static inline void agxw_g15_job_set_barriers_ctx(struct agxw_g17_job *j, uint32_t f, uint64_t c, uint16_t v, uint16_t d)
{ (void)j; (void)f; (void)c; (void)v; (void)d; }
static inline void agxw_g15_job_set_cross_slot_barrier(struct agxw_g17_job *j) { (void)j; }
static inline void agxw_g15_job_forget_vm(struct agxw_g17_job *j, uint64_t ttb0) { (void)j; (void)ttb0; }
static inline void agxw_g15_job_set_barrier_mode(struct agxw_g17_job *j, uint32_t m) { (void)j; (void)m; }
static inline void agxw_g15_job_set_cluster_ta_mode(struct agxw_g17_job *j, uint32_t m) { (void)j; (void)m; }
static inline void agxw_g15_job_set_scrub_mode(struct agxw_g17_job *j, uint32_t m) { (void)j; (void)m; }
static inline int agxw_g14_v27_2_boot_has_fault_snapshot(const struct agxw_g17_boot *b) { (void)b; return 0; }
#ifndef HARNESS_HAS_PMC
struct agxw_g17_pmc { uint32_t raised; };
static inline int agxw_g17_pmc_restore(struct agxw_g17_pmc *pmc) { (void)pmc; return 0; }
#endif
#define VIDEO_TDR_FAILURE 0x116u
#ifndef STATUS_TIMEOUT
#define STATUS_TIMEOUT ((NTSTATUS)0x00000102L)
#endif
#ifndef STATUS_CONFLICTING_ADDRESSES
#define STATUS_CONFLICTING_ADDRESSES ((NTSTATUS)0xC0000018L)
#endif

/* The registry, as the journal's flush writer uses it. */
#include <wchar.h>
typedef wchar_t WCHAR;
typedef const WCHAR *PCWSTR;
typedef struct { USHORT Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
#define PLUGPLAY_REGKEY_DRIVER 2u
#define KEY_WRITE 0x20006u
#define REG_BINARY 3u
#define REG_DWORD 4u

/* The platform as AgxwG17SessionGpuOffLocked reads it (km/AppleAgxWddmUnifiedGpu.c). */
#include "../../include/AppleMemoryFloorInterface.h"
struct agxw_g17_platform {
    struct agxw_g17_boot boot;
    volatile LONG dead;
    struct agxw_g17_stopped_regs stopped;
    struct agxw_g17_pmc pmc;
    const APPLE_MEMORY_FLOOR_INTERFACE *memory_floor;
};

KIRQL model_irql;

/* The register file (gpu-off-cases.c's): time in microseconds, one tick a read. */
#define LPMGR_GPX 0xe80000u
#define LPMGR_GFX 0xe80110u
#define LCPU_CONTROL 0x44u
#define LCPU_STATUS 0x48u
#define LCPU_RUN (1u << 4)
static struct {
    uint64_t now;
    uint32_t control[3];
    uint32_t gpx, gfx;
    int fw_stuck, gfx_stuck, gpx_stuck;
    unsigned after_off; /* accesses after the adapter was dead */
} hw;

/* The model's state. */
#define LOST_JOURNAL 64
static struct {
    AGXW_ADAPTER adapter;
    struct agxw_g17_platform platform;
    PVOID render_slot;
    volatile LONG *lost; /* the session's Lost (set by the case) */
    ULONGLONG time;      /* KeQueryInterruptTime, 100 ns */
    /* the job core's script */
    int service_result, service_faults_boot, submit_result, submit_faults_job, open_result, open_published;
    uint64_t service_tag;
    unsigned intact_calls, intact_fail_on;
    int poll_result;
    int retire_unproven; /* agxw_g17_job_retirement_proven answers 0 */
    int handoff_ready;   /* agxw_g17_job_handoff_ready answers 1 */
    HANDLE drops_marked; /* the process AgxwProcessDroppedUpdatesLocked marks */
    /* what the case saw */
    unsigned drops, drops_unsafe;     /* fences marked DROPPED; of them, while the GPU could run */
    unsigned reports, faults, faults_unsafe, reports_lost_unsafe;
    UINT fault_fence, completed_fences[8];
    unsigned completed;
    unsigned lost_unsafe;             /* Lost seen set while the GPU could run */
    unsigned lock_errors;
    unsigned dirql_spinlocks, dirql_timer_arms; /* H1: a spin lock or a timer arm above DISPATCH_LEVEL */
    unsigned persist_calls;                     /* L8: AgxwG17SessionPersistJob, and the last job it named */
    const void *persisted_job;
    int bugchecked;
    ULONG bug_code;
    ULONG_PTR bug_p[4];
    unsigned drops_at_bugcheck, faults_at_bugcheck;
    LONG lost_at_bugcheck;
    jmp_buf jb;
    struct { USHORT ddi, reason; LONG status; ULONG where; ULONGLONG detail; } journal[LOST_JOURNAL];
    unsigned journal_count;
    /* the driver key: every REG_DWORD written, last value kept */
    struct { char name[64]; ULONG value; unsigned writes; } reg[32];
    unsigned reg_count;
    uint8_t pages[8][0x4000]; /* AgxwG17SessionAllocate */
    unsigned pages_used;
    /* Item 50: real TTBAT + handoff backing, ASID TLBIs, handoff script and event trace. */
    uint8_t ttbs[1024];
    uint8_t handoff[64];
    unsigned asid_tlbis, all_tlbis;
    uint32_t last_asid;
    int handoff_result, compute_check_result;
    unsigned handoff_calls;
    struct { uint32_t kind; uint32_t arg; uint64_t ttb0; } events[64];
    unsigned event_count;
} lm;

enum {
    LEV_TLBI_ASID = 1,
    LEV_HANDOFF   = 2,
    LEV_SUBMIT    = 3
};

static uint64_t lm_ttb0(uint32_t ctx)
{
    uint64_t v = 0u;
    if (ctx < 64u)
        memcpy(&v, lm.ttbs + (size_t)ctx * 16u, sizeof(v));
    return v;
}

static void lm_event(uint32_t kind, uint32_t arg, uint64_t ttb0)
{
    if (lm.event_count < 64u) {
        lm.events[lm.event_count].kind = kind;
        lm.events[lm.event_count].arg = arg;
        lm.events[lm.event_count].ttb0 = ttb0;
    }
    lm.event_count++;
}

static void lhw_trap(void)
{
    if (lm.adapter.G17GpuOff != 0)
        hw.after_off++;
}

/* The GPU confirmed off: the adapter dead, both roles stopped, GFX and GPX
 * reading OFF. Or the firmware never started: nothing can run. */
static int lost_safe(void)
{
    if (lm.platform.boot.trace.cpu_started_mask == 0u)
        return 1;
    return lm.adapter.G17GpuOff != 0 && ((hw.gfx >> 4) & 0xfu) == 0u && ((hw.gpx >> 4) & 0xfu) == 0u &&
           (hw.control[AGXW_G17_WINDOW_GFX] & LCPU_RUN) == 0u &&
           (hw.control[AGXW_G17_WINDOW_GFX1] & LCPU_RUN) == 0u;
}

static void lost_observe(void)
{
    if (lm.lost != NULL && *lm.lost != 0 && !lost_safe())
        lm.lost_unsafe++;
}

/* Every fence drop of the copied code passes here (the macro below). */
static uint32_t lost_fence_drop(struct agxw_vm_g17_fence_ring *ring, uint32_t slot)
{
    unsigned n = 0;

    for (uint32_t i = 0; ring != NULL && i < ring->count; i++) {
        const struct agxw_vm_g17_fence *f = &ring->entries[(ring->head + i) % AGXW_VM_G17_FENCES];
        if ((slot == AGXW_VM_G17_ALL_SLOTS || f->slot == slot) &&
            (f->state == AGXW_VM_G17_FENCE_QUEUED || f->state == AGXW_VM_G17_FENCE_PUBLISHED))
            n++;
    }
    lm.drops += n;
    if (n != 0u && !lost_safe())
        lm.drops_unsafe += n;
    lost_observe();
    return (agxw_vm_g17_fence_drop)(ring, slot);
}
/* A poll after the off would be a lost session serviced: trapped. TTBAT
 * context operations run through the real core/agxw_agx3_boot.c against
 * lm.ttbs so retract/publish/ASID-TLBI order is verified directly. */
static int lost_boot_poll(struct agxw_g17_boot *b) { (void)b; lhw_trap(); return lm.poll_result; }
/* The journal's ring writer: the record kept for the checks, then the real one. */
static void lost_journal_record(struct agxw_g17_ddi_journal *j, uint16_t ddi, uint16_t reason, int32_t status,
                                uint32_t where, uint64_t detail);
#define agxw_g17_ddi_journal_record(j, d, r, s, w, x) lost_journal_record((j), (d), (r), (s), (w), (x))
#define agxw_vm_g17_fence_drop(r, s) lost_fence_drop((r), (s))
#define agxw_g17_boot_poll(b) lost_boot_poll((b))

static uint32_t lr32(void *c, uint32_t window, uint32_t offset)
{
    (void)c;
    lhw_trap();
    if (window == AGXW_G17_WINDOW_SGX) {
        uint32_t *w = offset == LPMGR_GPX ? &hw.gpx : offset == LPMGR_GFX ? &hw.gfx : NULL;
        if (w == NULL) return 0u;
        if (!((w == &hw.gfx && hw.gfx_stuck) || (w == &hw.gpx && hw.gpx_stuck)))
            *w = (*w & ~0xf0u) | ((*w & 0xfu) << 4);
        return *w;
    }
    if (window == AGXW_G17_WINDOW_GFX || window == AGXW_G17_WINDOW_GFX1) {
        if (offset == LCPU_CONTROL) return hw.control[window];
        if (offset == LCPU_STATUS)
            return (hw.control[window] & 0x30u) == 0u && !hw.fw_stuck ? 0x22u : 0x21u;
        return 1u << 17;
    }
    return 0u;
}
static void lw32(void *c, uint32_t window, uint32_t offset, uint32_t value)
{
    (void)c;
    lhw_trap();
    if (window == AGXW_G17_WINDOW_SGX) {
        uint32_t *w = offset == LPMGR_GPX ? &hw.gpx : offset == LPMGR_GFX ? &hw.gfx : NULL;
        if (w != NULL) *w = (*w & 0xf0u) | (value & ~0xf0u);
        return;
    }
    if ((window == AGXW_G17_WINDOW_GFX || window == AGXW_G17_WINDOW_GFX1) && offset == LCPU_CONTROL)
        hw.control[window] = value;
}
static uint64_t lr64(void *c, uint32_t w, uint32_t o) { (void)c; (void)w; (void)o; lhw_trap(); return 0u; }
static void lw64(void *c, uint32_t w, uint32_t o, uint64_t v) { (void)c; (void)w; (void)o; (void)v; lhw_trap(); }
static void lsleep_us(void *c, uint32_t us) { (void)c; hw.now += us; }
static void lstall_us(void *c, uint32_t us) { (void)c; hw.now += us; }
static uint64_t lcounter(void *c) { (void)c; return ++hw.now; }
static void lbarrier(void *c) { (void)c; }
static void ltlbi_all(void *c) { (void)c; lhw_trap(); lm.all_tlbis++; }
static void ltlbi_asid(void *c, uint32_t asid)
{
    (void)c;
    lhw_trap();
    lm.asid_tlbis++;
    lm.last_asid = asid;
    lm_event(LEV_TLBI_ASID, asid, lm_ttb0(asid));
}
static int lalloc_dma(void *c, uint32_t role, uint8_t ep, uint64_t size, uint64_t *physical)
{ (void)c; (void)role; (void)ep; (void)size; (void)physical; return -1; }
VOID AgxwG17SessionTlbiAsid(uint32_t Asid) { ltlbi_asid(NULL, Asid); }
VOID AgxwG17SessionTlbiAll(void) { ltlbi_all(NULL); }

/* The kernel. */
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *Frequency)
{
    LARGE_INTEGER v;
    if (Frequency != NULL) Frequency->QuadPart = 10000000;
    v.QuadPart = (LONGLONG)lm.time;
    return v;
}
static ULONGLONG KeQueryInterruptTime(void) { return lm.time; }
static NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE Mode, BOOLEAN Alertable, LARGE_INTEGER *Interval)
{
    (void)Mode; (void)Alertable;
    lm.time += Interval->QuadPart < 0 ? (ULONGLONG)-Interval->QuadPart : 1u;
    return STATUS_SUCCESS;
}
static NTSTATUS KeWaitForSingleObject(PVOID Obj, KWAIT_REASON Reason, KPROCESSOR_MODE Mode,
                                      BOOLEAN Alertable, LARGE_INTEGER *Timeout)
{
    (void)Reason; (void)Mode; (void)Alertable;
    if (Obj != NULL && ((PKEVENT)Obj)->Signaled)
        return STATUS_SUCCESS;
    if (Timeout != NULL)
        lm.time += Timeout->QuadPart < 0 ? (ULONGLONG)-Timeout->QuadPart : 1u;
    return STATUS_TIMEOUT;
}
static void RtlInitUnicodeString(UNICODE_STRING *U, PCWSTR S)
{
    U->Buffer = (WCHAR *)S;
    U->Length = (USHORT)(wcslen(S) * sizeof(WCHAR));
    U->MaximumLength = U->Length;
}
static NTSTATUS IoOpenDeviceRegistryKey(PVOID Pdo, ULONG Which, ULONG Access, HANDLE *Key)
{ (void)Pdo; (void)Which; (void)Access; *Key = (HANDLE)(uintptr_t)1; return STATUS_SUCCESS; }
static NTSTATUS ZwSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG Index, ULONG Type, PVOID Data, ULONG Size)
{
    char name[64];
    unsigned i, n = Name->Length / sizeof(WCHAR);

    (void)Key; (void)Index;
    for (i = 0; i < n && i < sizeof(name) - 1u; i++)
        name[i] = (char)Name->Buffer[i];
    name[i] = 0;
    if (Type != REG_DWORD || Size != sizeof(ULONG))
        return STATUS_SUCCESS;
    for (i = 0; i < lm.reg_count; i++)
        if (strcmp(lm.reg[i].name, name) == 0)
            break;
    if (i == lm.reg_count && lm.reg_count < 32u)
        strcpy(lm.reg[lm.reg_count++].name, name);
    if (i < 32u) {
        lm.reg[i].value = *(const ULONG *)Data;
        lm.reg[i].writes++;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS ZwFlushKey(HANDLE Key) { (void)Key; return STATUS_SUCCESS; }
static NTSTATUS ZwClose(HANDLE Key) { (void)Key; return STATUS_SUCCESS; }
static NTSTATUS ZwQueryValueKey(HANDLE Key, PUNICODE_STRING Name, KEY_VALUE_INFORMATION_CLASS Class,
                                PVOID Info, ULONG Length, PULONG ResultLength)
{ (void)Key; (void)Name; (void)Class; (void)Info; (void)Length; if (ResultLength) *ResultLength = 0u; return STATUS_NOT_FOUND; }
VOID KeAcquireSpinLock(KSPIN_LOCK *Lock, KIRQL *OldIrql)
{
    (void)Lock;
    if (model_irql > DISPATCH_LEVEL)
        lm.dirql_spinlocks++; /* H1: an IRQL bugcheck or a hang on the machine */
    *OldIrql = model_irql;
}
VOID KeReleaseSpinLock(KSPIN_LOCK *Lock, KIRQL OldIrql) { (void)Lock; (void)OldIrql; }
/* The flush request: a DDI's critical region defers it to a work item. */
typedef enum { DelayedWorkQueue = 1 } WORK_QUEUE_TYPE;
static BOOLEAN KeAreApcsDisabled(void) { return lm.adapter.DeviceLock.Held != 0; }
static unsigned lwork_queued;
static void ExQueueWorkItem(WORK_QUEUE_ITEM *Item, WORK_QUEUE_TYPE Type) { (void)Item; (void)Type; lwork_queued++; }
static void KeEnterCriticalRegion(void) {}
static void KeLeaveCriticalRegion(void) {}
static void ExAcquirePushLockExclusive(EX_PUSH_LOCK *Lock)
{
    if (Lock->Held) lm.lock_errors++; /* would wait for itself */
    Lock->Held = 1;
}
static void ExReleasePushLockExclusive(EX_PUSH_LOCK *Lock)
{
    if (!Lock->Held) lm.lock_errors++;
    Lock->Held = 0;
}
static PVOID ExAllocatePool2(ULONG64 Flags, SIZE_T Bytes, ULONG Tag) { (void)Flags; (void)Tag; return calloc(1, Bytes); }
static void ExFreePoolWithTag(PVOID P, ULONG Tag) { (void)Tag; free(P); }
__attribute__((noreturn)) static void KeBugCheckEx(ULONG Code, ULONG_PTR P1, ULONG_PTR P2, ULONG_PTR P3,
                                                   ULONG_PTR P4)
{
    lm.bugchecked = 1;
    lm.bug_code = Code;
    lm.bug_p[0] = P1; lm.bug_p[1] = P2; lm.bug_p[2] = P3; lm.bug_p[3] = P4;
    lm.drops_at_bugcheck = lm.drops;
    lm.faults_at_bugcheck = lm.faults;
    lm.lost_at_bugcheck = lm.lost != NULL ? *lm.lost : 0;
    longjmp(lm.jb, 1);
}

/* The driver's own functions the copied code calls (km/AppleAgxWddm.h). */
BOOLEAN AgxwUsesAgx3Backend(const AGXW_ADAPTER *Adapter) { return Adapter == &lm.adapter; }
BOOLEAN AgxwDiagnosticsCountersEnabled(const AGXW_ADAPTER *Adapter) { (void)Adapter; return FALSE; }
BOOLEAN AgxwIsUnifiedOwner(const AGXW_ADAPTER *Adapter) { return Adapter == &lm.adapter; }
PVOID *AgxwG17SessionRenderSlot(PAGXW_ADAPTER Adapter) { return Adapter == &lm.adapter ? &lm.render_slot : NULL; }
static struct agxw_g17_platform *AgxwG17SessionPlatform(PAGXW_ADAPTER Adapter)
{ return Adapter == &lm.adapter ? &lm.platform : NULL; }
VOID AgxwG17SessionReportWork(PAGXW_ADAPTER Adapter, BOOLEAN Working)
{ (void)Adapter; (void)Working; } /* no memory speed floor in this model */
VOID AgxwG17SessionFollowPowerCap(PAGXW_ADAPTER Adapter)
{ (void)Adapter; } /* no GPU power cap in this model */
VOID AgxwG17SessionPoolCounters(PAGXW_ADAPTER Adapter, AGXW_G17_POOL_COUNTERS *Counters)
{ (void)Adapter; memset(Counters, 0, sizeof(*Counters)); }
NTSTATUS AgxwUnifiedNoProducerRefuse(PAGXW_ADAPTER Adapter, const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                  const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                  UINT SubmissionFenceId)
{ (void)Adapter; (void)Cmdbuf; (void)CmdbufSize; (void)Private; (void)PrivateBytes; (void)SubmissionFenceId;
  return STATUS_SUCCESS; } /* the lift on: GPU work reaches the firmware */
NTSTATUS AgxwPrimaryWritesAcquireLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, const struct agxw_submit_private *P,
                                        uint32_t Bytes, AGXW_PRIMARY_WRITE_SET **Set)
{ (void)Adapter; (void)VmId; (void)P; (void)Bytes; *Set = NULL; return STATUS_SUCCESS; }
NTSTATUS AgxwPrimaryWritesValidateLocked(PAGXW_ADAPTER Adapter, AGXW_PRIMARY_WRITE_SET *Set, BOOLEAN Check)
{ (void)Adapter; (void)Set; (void)Check; return STATUS_SUCCESS; }
VOID AgxwPrimaryWritesPublishedLocked(AGXW_PRIMARY_WRITE_SET *Set) { (void)Set; }
NTSTATUS AgxwPrimaryWritesCompleteLocked(PAGXW_ADAPTER Adapter, AGXW_PRIMARY_WRITE_SET **Set)
{ (void)Adapter; (void)Set; return STATUS_SUCCESS; }
VOID AgxwPrimaryWritesCancelLocked(PAGXW_ADAPTER Adapter, AGXW_PRIMARY_WRITE_SET **Set) { (void)Adapter; (void)Set; }
VOID AgxwPrimaryWritesReleaseAfterDrainedRecoveryLocked(PAGXW_ADAPTER Adapter, AGXW_PRIMARY_WRITE_SET **Set)
{ (void)Adapter; (void)Set; }
VOID AgxwPrimaryWritesQuarantineLocked(PAGXW_ADAPTER Adapter, AGXW_PRIMARY_WRITE_SET **Set)
{ (void)Adapter; (void)Set; }
BOOLEAN AgxwPrimaryWritesHasStandardPrimary(const AGXW_PRIMARY_WRITE_SET *Set) { (void)Set; return FALSE; }
BOOLEAN AgxwPrimaryWritesPublished(const AGXW_PRIMARY_WRITE_SET *Set) { (void)Set; return FALSE; }
BOOLEAN AgxwPrimaryWritesIsPublished(const AGXW_PRIMARY_WRITE_SET *Set) { (void)Set; return FALSE; }
BOOLEAN AgxwCompletionArmFastPoll(PAGXW_ADAPTER Adapter) { (void)Adapter; return TRUE; }
LONG AgxwCompletionThreadWakeCount(PAGXW_ADAPTER Adapter) { (void)Adapter; return 0; }
VOID AgxwDetachSourceAliasesOnResetLocked(PAGXW_ADAPTER Adapter, BOOLEAN DropAll, uint32_t FaultVmId)
{ (void)Adapter; (void)DropAll; (void)FaultVmId; }
VOID AgxwG17DiagGet(ULONG *IsrState, ULONG *IsrEnters, ULONG *IsrExits, ULONG *SyncState)
{ if (IsrState) *IsrState = 0u; if (IsrEnters) *IsrEnters = 0u; if (IsrExits) *IsrExits = 0u; if (SyncState) *SyncState = 0u; }
VOID AgxwG17SessionPmcCounters(PAGXW_ADAPTER Adapter, ULONG *Raised, LONG *Status)
{ (void)Adapter; if (Raised) *Raised = 0u; if (Status) *Status = 0; }
ULONG AgxwG17SessionPowerLostLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; return 0u; }
ULONG AgxwG17SessionSocReleaseLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; return 0u; }
HANDLE AgxwProcessOwnerPidLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    const PAGXW_PROCESS p = (PAGXW_PROCESS)Process;
    (void)Adapter;
    return p != NULL && p->Magic == AGXW_PROCESS_MAGIC ? p->OwnerProcessId : NULL;
}
static inline BOOLEAN AgxwSkipDirectFlush(PAGXW_ADAPTER Adapter) { (void)Adapter; return TRUE; }
NTSTATUS AgxwSyncAllCpuAuthShadowsForGpuLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint32_t SyncFlags)
{ (void)Adapter; (void)VmId; (void)SyncFlags; return STATUS_SUCCESS; }
NTSTATUS AgxwSyncExplicitSubmitReadRangesForGpuLocked(PAGXW_ADAPTER Adapter, uint32_t VmId,
                                                    const struct agxw_submit_private *Private,
                                                    uint32_t PrivateBytes, struct ntasi_agx_uat_walk_cache *WalkCache)
{ (void)Adapter; (void)VmId; (void)Private; (void)PrivateBytes; (void)WalkCache; return STATUS_SUCCESS; }
NTSTATUS AgxwSyncLinkedCdmStreamForGpuLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t BaseVa, uint64_t EndVa,
                                             PULONG LinksSyncedOut)
{ (void)Adapter; (void)VmId; (void)BaseVa; (void)EndVa; if (LinksSyncedOut) *LinksSyncedOut = 0u; return STATUS_SUCCESS; }
NTSTATUS AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t GpuVa,
                                                         uint64_t Length, struct ntasi_agx_uat_walk_cache *WalkCache)
{ (void)Adapter; (void)VmId; (void)GpuVa; (void)Length; (void)WalkCache; return STATUS_SUCCESS; }
NTSTATUS AgxwFlushShadowCopyInQueueLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; return STATUS_SUCCESS; }
VOID AgxwDiscardShadowCopyInQueueLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; }
NTSTATUS AgxwBeginAllocationShadowCopyEpochLocked(PAGXW_ADAPTER Adapter, uint64_t *EpochOut)
{ (void)Adapter; if (EpochOut) *EpochOut = 0u; return STATUS_SUCCESS; }
NTSTATUS AgxwEndAllocationShadowCopyEpochLocked(PAGXW_ADAPTER Adapter, uint64_t Epoch)
{ (void)Adapter; (void)Epoch; return STATUS_SUCCESS; }
BOOLEAN AgxwG17RenderHasLiveShadowSlabs(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }
const struct agxw_hardware_profile *AgxwHardwareProfile(PAGXW_ADAPTER Adapter)
{ (void)Adapter; return agxw_profile_lookup(AGXW_PROFILE_J813); }
VOID AgxwG17SessionPersistJob(PAGXW_ADAPTER Adapter, struct agxw_g17_job *Job, LONG Result)
{
    (void)Adapter; (void)Result;
    lm.persist_calls++;
    if (Job != NULL)
        lm.persisted_job = Job; /* G17.c:1681: p->job = Job, then AgxwJobTrace is written from p->job */
}
PUCHAR AgxwG17SessionAllocate(SIZE_T Size, BOOLEAN WriteCombined, uint64_t *Physical)
{
    (void)Size; (void)WriteCombined;
    if (lm.pages_used >= 8u) return NULL;
    *Physical = 0x800000000ull + (uint64_t)lm.pages_used * 0x4000u;
    return lm.pages[lm.pages_used++];
}
BOOLEAN AgxwCompletionArmPoll(PAGXW_ADAPTER Adapter)
{
    (void)Adapter;
    if (model_irql > DISPATCH_LEVEL)
        lm.dirql_timer_arms++; /* H1: KeSetTimer is limited to DISPATCH_LEVEL */
    return TRUE;
}
BOOLEAN AgxwCompletionWakeFromG17Irq(PAGXW_ADAPTER Adapter) { (void)Adapter; return TRUE; }
BOOLEAN AgxwG17IrqRingHasPending(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }
BOOLEAN AgxwG17IrqActive(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }
/* Process.c's dropped-update mark: one drop for lm.drops_marked. */
BOOLEAN AgxwProcessDroppedUpdatesLocked(PAGXW_ADAPTER Adapter, HANDLE Process, LONG *Count, uint64_t *FirstVa,
                                        ULONG *Detail, ULONG *Operation, ULONG *Level, ULONG *Flags)
{
    (void)Adapter;
    *Count = Process != NULL && Process == lm.drops_marked ? 1 : 0;
    *FirstVa = 0x1000000u;
    *Detail = *Operation = *Level = *Flags = 0u;
    return *Count != 0;
}
BOOLEAN AgxwCompletionQueueDpc(PAGXW_ADAPTER Adapter) { (void)Adapter; return TRUE; }
BOOLEAN AgxwCompletionRetryLegacyNotification(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }

/* dxgkrnl's side of a report: a fault must leave only with the GPU off, and
 * nothing may be reported once Lost is set while the GPU could still run. */
NTSTATUS AgxwCompletionNotifySchedulerEx(PAGXW_ADAPTER Adapter, const struct agxw_completion_notification *N,
                                         PBOOLEAN Subsumed)
{
    *Subsumed = FALSE;
    if ((LONG)(N->submission_fence_id - (UINT)Adapter->LastCompletedFence) <= 0) {
        *Subsumed = TRUE;
        return STATUS_SUCCESS;
    }
    lm.reports++;
    if (!N->succeeded) {
        lm.faults++;
        lm.fault_fence = N->submission_fence_id;
        if (!lost_safe())
            lm.faults_unsafe++;
    } else if (lm.completed < 8u) {
        lm.completed_fences[lm.completed++] = N->submission_fence_id;
    }
    if (lm.lost != NULL && *lm.lost != 0 && !lost_safe())
        lm.reports_lost_unsafe++;
    Adapter->LastCompletedFence = (LONG)N->submission_fence_id;
    return STATUS_SUCCESS;
}

/* The job core (core/agxw_agx3_job.h, agxw_agx3_translate.h), scripted. */
int agxw_g17_single_command_barriers(uint16_t vdm_barrier, uint16_t cdm_barrier)
{ return vdm_barrier == 0u && cdm_barrier == 0u ? 0 : -1; }
int agxw_g17_command_barriers(uint16_t vdm_barrier, uint16_t cdm_barrier, uint32_t vdm_count, uint32_t cdm_count)
{
    int v_ok = (vdm_barrier == 0xffffu || (uint32_t)vdm_barrier <= vdm_count);
    int c_ok = (cdm_barrier == 0xffffu || (uint32_t)cdm_barrier <= cdm_count);
    return (v_ok && c_ok) ? 0 : -1;
}
int agxw_g17_compute_plan_resources(const uint8_t *payload, size_t bytes, uint64_t usc_capacity_bytes,
                                    struct agxw_g17_compute_resource_plan *out)
{ (void)payload; (void)bytes; (void)usc_capacity_bytes; if (out) { memset(out, 0, sizeof(*out)); out->valid = 1u; } return 0; }
int agxw_g17_render_plan_resources(const uint8_t *payload, size_t bytes, uint64_t usc_capacity_bytes,
                                   struct agxw_g17_render_resource_plan *out)
{ (void)payload; (void)bytes; (void)usc_capacity_bytes; if (out) { memset(out, 0, sizeof(*out)); out->valid = 1u; } return 0; }
int agxw_g17_job_open(struct agxw_g17_job *job, struct agxw_g17_boot *boot, const struct agxw_g17_job_ops *ops,
                      const uint8_t *gfx, const struct agxw_g17_job_vm *vm, const void *first, size_t bytes)
{
    (void)boot; (void)ops; (void)gfx; (void)vm; (void)first; (void)bytes;
    lhw_trap();
    if (lm.open_published) job->published = 1u;
    return lm.open_result;
}
int agxw_g17_job_open_ex(struct agxw_g17_job *job, struct agxw_g17_boot *boot, const struct agxw_g17_job_ops *ops,
                         const uint8_t *gfx, const struct agxw_g17_job_vm *vm, const void *first, size_t bytes,
                         const struct agxw_g17_render_resource_plan *render_plan)
{ (void)render_plan; return agxw_g17_job_open(job, boot, ops, gfx, vm, first, bytes); }
int agxw_g17_job_open_compute(struct agxw_g17_job *job, struct agxw_g17_boot *boot,
                              const struct agxw_g17_job_ops *ops, const uint8_t *gfx,
                              const struct agxw_g17_job_vm *vm, const void *first, size_t bytes)
{ return agxw_g17_job_open(job, boot, ops, gfx, vm, first, bytes); }
int agxw_g17_job_prepare_graphics(struct agxw_g17_job *job, const void *p, size_t b)
{ (void)p; (void)b; lhw_trap(); job->graphics_ready = 1u; return 0; }
int agxw_g17_job_prepare_graphics_ex(struct agxw_g17_job *job, const void *p, size_t b,
                                     const struct agxw_g17_render_resource_plan *render_plan)
{ (void)render_plan; return agxw_g17_job_prepare_graphics(job, p, b); }
int agxw_g17_job_submit(struct agxw_g17_job *job, const void *c, size_t b, uint64_t tag,
                        const struct agxw_g17_job_expect *expect)
{
    (void)c; (void)b; (void)expect;
    lhw_trap();
    lm_event(LEV_SUBMIT, (uint32_t)tag, lm_ttb0(5u));
    if (lm.submit_result != 0 && lm.submit_faults_job) job->faulted = 1u;
    if (lm.submit_result == 0) job->generation++;
    return lm.submit_result;
}
int agxw_g17_job_submit_ex(struct agxw_g17_job *job, const void *c, size_t b,
                           const struct agxw_g17_render_resource_plan *render_plan, uint64_t tag,
                           const struct agxw_g17_job_expect *expect)
{ (void)render_plan; return agxw_g17_job_submit(job, c, b, tag, expect); }
int agxw_g17_job_submit_compute(struct agxw_g17_job *job, const void *p, size_t b, uint64_t tag)
{ return agxw_g17_job_submit(job, p, b, tag, NULL); }
int agxw_g17_job_submit_compute_ex(struct agxw_g17_job *job, const void *p, size_t b,
                                   const struct agxw_g17_compute_resource_plan *resource_plan, uint64_t tag)
{ (void)resource_plan; return agxw_g17_job_submit_compute(job, p, b, tag); }
int agxw_g17_job_flush_doorbell(struct agxw_g17_job *job) { (void)job; return 0; }
void agxw_g17_job_set_barriers(struct agxw_g17_job *job, uint16_t vdm_barrier, uint16_t cdm_barrier)
{ (void)job; (void)vdm_barrier; (void)cdm_barrier; }
int agxw_g17_job_handoff(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm)
{
    lhw_trap();
    lm.handoff_calls++;
    lm_event(LEV_HANDOFF, vm != NULL ? vm->context : 0u, vm != NULL ? lm_ttb0(vm->context) : 0u);
    if (lm.handoff_result != 0)
        return lm.handoff_result;
    if (job != NULL)
        job->handoffs++;
    return 0;
}
int agxw_g17_job_handoff_fast(struct agxw_g17_job *job, const struct agxw_g17_job_vm *vm)
{ return agxw_g17_job_handoff(job, vm); }
int agxw_g17_job_check_compute_vm(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                                  const void *p, size_t b)
{
    (void)job; (void)mapper; (void)p; (void)b;
    return lm.compute_check_result;
}
int agxw_g17_job_check_render_vm(struct agxw_g17_job *job, struct agxw_kernel_uat_mapper *mapper,
                                 const void *p, size_t b)
{ (void)job; (void)mapper; (void)p; (void)b; return 0; }
int agxw_g17_job_service(struct agxw_g17_job *job, uint64_t *tag)
{
    (void)job;
    lhw_trap();
    *tag = lm.service_tag;
    /* A firmware crash: the job core faults the boot itself (core/agxw_agx3_job.c:1927). */
    if (lm.service_result < 0 && lm.service_faults_boot)
        agxw_g17_boot_fault(&lm.platform.boot, AGXW_G17_JOB_ERR_FIRMWARE, 0x4a4f42u);
    return lm.service_result;
}
int agxw_g17_job_retirement_proven(struct agxw_g17_job *job) { (void)job; return !lm.retire_unproven; }
int agxw_g17_job_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{ (void)generation; return agxw_g17_job_retirement_proven(job); }
int agxw_g17_job_compute_generation_retired_proven(struct agxw_g17_job *job, uint32_t generation)
{ (void)generation; return agxw_g17_job_retirement_proven(job); }
const struct agxw_g17_job_generation *agxw_g17_job_generation_record(const struct agxw_g17_job *job,
                                                                     uint32_t generation)
{ (void)job; (void)generation; return NULL; }
int agxw_g17_job_can_pipeline(const struct agxw_g17_job *job, const void *command, size_t bytes)
{ (void)job; (void)command; (void)bytes; return 0; }
int agxw_g17_job_can_pipeline_compute_cmd(const struct agxw_g17_job *job, const void *payload, size_t bytes)
{ (void)job; (void)payload; (void)bytes; return 0; }
int agxw_g17_job_needs_settle(const struct agxw_g17_job *job) { (void)job; return 0; }
int agxw_g17_job_tail_needs_settle(const struct agxw_g17_job *job) { (void)job; return 0; }
int agxw_g17_job_read_timestamps(const struct agxw_g17_job *job, uint32_t generation, uint64_t *ta_start,
                                 uint64_t *ta_end, uint64_t *frag_start, uint64_t *frag_end)
{ (void)job; (void)generation; (void)ta_start; (void)ta_end; (void)frag_start; (void)frag_end; return 0; }
int agxw_g17_job_read_compute_timestamps(const struct agxw_g17_job *job, uint32_t generation, uint64_t *start_out,
                                         uint64_t *end_out)
{ (void)job; (void)generation; (void)start_out; (void)end_out; return 0; }
int agxw_g17_job_handoff_ready(struct agxw_g17_job *job) { (void)job; return lm.handoff_ready; }
int agxw_g17_job_check_compute(struct agxw_g17_job *job, const void *p, size_t b) { (void)job; (void)p; (void)b; return 0; }
void agxw_g17_job_stall_progress(struct agxw_g17_job *job, int snap, struct agxw_g17_stall_progress *out)
{ (void)job; (void)snap; memset(out, 0, sizeof(*out)); }

#endif /* BOOT2_LOST_MODEL */

/* ------------------------------------------------------------------------ */
#if defined(BOOT2_LOST_STUBS)

/* The session: one render state, its jobs and pending queues. */
static AGXW_G17R_STATE lst;
static struct agxw_g17_job ljobs[4];
static AGXW_G17R_PENDING_SUBMIT lpending[4][AGXW_G17R_PENDING];

/* G17Render.c's own helpers that the cases do not exercise: journal records
 * kept for the checks, everything else does nothing. */
static void lost_journal_record(struct agxw_g17_ddi_journal *j, uint16_t ddi, uint16_t reason, int32_t status,
                                uint32_t where, uint64_t detail)
{
    if (lm.journal_count < LOST_JOURNAL) {
        lm.journal[lm.journal_count].ddi = ddi;
        lm.journal[lm.journal_count].reason = reason;
        lm.journal[lm.journal_count].status = status;
        lm.journal[lm.journal_count].where = where;
        lm.journal[lm.journal_count].detail = detail;
    }
    lm.journal_count++;
    (agxw_g17_ddi_journal_record)(j, ddi, reason, status, where, detail);
}
static VOID AgxwG17rPersistRefusal(AGXW_G17R_STATE *St) { (void)St; }
static VOID AgxwG17rNoteComputeRefusal(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot,
                                       const struct ntasi_kmd_uapi_cmd_header *Header, const void *Payload,
                                       uint32_t Bytes, UINT Fence, ULONG ContextId, uint32_t Step, int32_t Result,
                                       int32_t Status) {}
static VOID AgxwG17rNoteEvidence(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot,
                                 USHORT Ddi, uint32_t Site,
                                 const struct ntasi_kmd_uapi_cmd_header *Header,
                                 const void *Payload, uint32_t Bytes, UINT Fence, ULONG ContextId,
                                 const struct agxw_g17_job_refusal *Evidence)
{
    (void)St; (void)Vm; (void)Slot; (void)Ddi; (void)Site; (void)Header;
    (void)Payload; (void)Bytes; (void)Fence; (void)ContextId; (void)Evidence;
}
static VOID AgxwG17rNoteRefusal(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot, USHORT Ddi,
                                uint32_t Site, const struct ntasi_kmd_uapi_cmd_header *Header, const void *Payload,
                                uint32_t Bytes, UINT Fence, ULONG ContextId) {}
static VOID AgxwG17rNoteTib(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot) {}
static VOID AgxwG17rNoteNotify(AGXW_G17R_STATE *St, NTSTATUS Sync, BOOLEAN DpcCalled, BOOLEAN Dpc, BOOLEAN Fault) {}
static VOID AgxwG17rRecordBinding(AGXW_G17R_STATE *St, USHORT Ddi, const AGXW_G17R_VM *Vm, ULONG Where) {}
static VOID AgxwG17rRecordPool(AGXW_G17R_STATE *St, ULONG Where, const AGXW_G17_POOL_COUNTERS *Before) {}
static BOOLEAN AgxwG17rScrubLocked(AGXW_G17R_STATE *St, struct agxw_g17_job *Job, USHORT Ddi, ULONG Where)
{ return TRUE; }
static uint64_t AgxwG17rElapsedUs(LARGE_INTEGER Start, LARGE_INTEGER Frequency) { return 0u; }
static uint32_t AgxwG17rCollectObjects(PAGXW_ADAPTER Adapter, struct agxw_g17_job *Job,
                                       struct agxw_g17_vm_object *Out, uint32_t Capacity) { return 1u; }
static NTSTATUS AgxwG17rVmMapperLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Where) { return STATUS_SUCCESS; }
static NTSTATUS AgxwG17rRebindJob(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, uint32_t VmId, PAGXW_CONTEXT Context)
{ return STATUS_SUCCESS; }
/* The driver-object check: scripted to fail on its intact_fail_on'th call. */
static BOOLEAN AgxwG17rObjectsIntactLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot, USHORT Ddi,
                                           uint32_t Flags)
{ return lm.intact_fail_on == 0u || ++lm.intact_calls != lm.intact_fail_on; }
static BOOLEAN AgxwG17rObjectsSliceIntactLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot, USHORT Ddi,
                                                uint32_t Flags, uint32_t StartIndex, uint32_t Count)
{ (void)StartIndex; (void)Count; return AgxwG17rObjectsIntactLocked(St, Vm, Slot, Ddi, Flags); }
static uint32_t AgxwG17rCollectObjectsPrefixCheck(PAGXW_ADAPTER Adapter, struct agxw_g17_job *Job,
                                                  struct agxw_g17_vm_object *Out, uint32_t Capacity,
                                                  uint32_t PrevCount, BOOLEAN *PrefixUnchanged)
{
    (void)PrevCount;
    if (PrefixUnchanged != NULL) *PrefixUnchanged = FALSE;
    return AgxwG17rCollectObjects(Adapter, Job, Out, Capacity);
}
static VOID AgxwG17rCaptureDriverPdesLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm) { (void)St; (void)Vm; }
static VOID AgxwG17rNotifyPmpBusy(AGXW_G17R_STATE *St, BOOLEAN Busy) { (void)St; (void)Busy; }
static NTSTATUS AgxwG17rSocReleaseLocked(AGXW_G17R_STATE *St) { (void)St; return STATUS_SUCCESS; }
static NTSTATUS AgxwG17rColdRestartLocked(AGXW_G17R_STATE *St) { (void)St; return STATUS_DEVICE_HARDWARE_ERROR; }
static uint64_t AgxwG17rReadHwTimestampDelta(const struct agxw_g17_job *Job, uint32_t Gen, BOOLEAN Compute, uint64_t Prev)
{ (void)Job; (void)Gen; (void)Compute; (void)Prev; return 0u; }
static uint64_t AgxwG17rResolveTimestampVaPaLocked(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, uint64_t Va, uint64_t Hint)
{ (void)St; (void)Vm; (void)Va; (void)Hint; return 0u; }
static VOID AgxwG17rSyncG14ObjectsLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, uint32_t Count)
{ (void)St; (void)Vm; (void)Count; }
VOID AgxwG17RenderDrainRetiredUmaSlabsLocked(PAGXW_ADAPTER Adapter, BOOLEAN FlushTlbFirst)
{ (void)Adapter; (void)FlushTlbFirst; }
VOID AgxwG17RenderFlushJournalDeferred(PAGXW_ADAPTER Adapter) { (void)Adapter; }
static VOID AgxwG17rCaptureFaultVdmLocked(PAGXW_ADAPTER Adapter, struct agxw_g17_job *Job, BOOLEAN Force)
{ (void)Adapter; (void)Job; (void)Force; }
static BOOLEAN AgxwG17rDriverPdesIntactLocked(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm)
{ (void)St; (void)Vm; return FALSE; }
static VOID AgxwG17rHangWatchLocked(AGXW_G17R_STATE *St) { (void)St; }
#ifdef HARNESS_LACKS_AgxwG17rIdlePollLocked
static BOOLEAN AgxwG17rIdlePollLocked(AGXW_G17R_STATE *St, ULONGLONG Now) { (void)St; (void)Now; return FALSE; }
#endif
static VOID AgxwG17rQueueSmcThermal(AGXW_G17R_STATE *St) { (void)St; }
static BOOLEAN AgxwG17rRecoverG15FaultLocked(AGXW_G17R_STATE *St, ULONG Slot, AGXW_G17R_VM *Vm, UINT HeadFence,
                                             LONG Result, BOOLEAN ContextOnly)
{ (void)St; (void)Slot; (void)Vm; (void)HeadFence; (void)Result; (void)ContextOnly; return FALSE; }
static int AgxwG17rRecoverIdleLocked(AGXW_G17R_STATE *St) { (void)St; return -1; }
static int AgxwG17rRefillPipelineLocked(AGXW_G17R_STATE *St, ULONG Slot) { (void)St; (void)Slot; return 0; }
static BOOLEAN AgxwG17rTryRecoverTimeoutLocked(AGXW_G17R_STATE *St) { (void)St; return FALSE; }
static ULONG AgxwG17rWalkLocked(AGXW_G17R_STATE *St, uint64_t Root, uint64_t Va, uint64_t Walk[3])
{ (void)St; (void)Root; (void)Va; if (Walk) memset(Walk, 0, sizeof(uint64_t) * 3u); return 0u; }
static VOID AgxwG17rWriteHangDiag(AGXW_G17R_STATE *St, PAGXW_ADAPTER Adapter, HANDLE Key)
{ (void)St; (void)Adapter; (void)Key; }
static VOID AgxwG17rWriteTimestampPa(uint64_t Pa, uint64_t Ns) { (void)Pa; (void)Ns; }

/* M3's calls (FAILURE-MODES-boot2-fence.md W) in a tree before their rule:
 * no answer, so the cases FAIL. */
#ifdef HARNESS_LACKS_AgxwG17RenderProcessWalkedLocked
BOOLEAN AgxwG17RenderProcessWalkedLocked(PAGXW_ADAPTER Adapter, HANDLE Process) { return FALSE; }
#endif
#ifdef HARNESS_LACKS_AgxwG17RenderProcessInflightLocked
BOOLEAN AgxwG17RenderProcessInflightLocked(PAGXW_ADAPTER Adapter, HANDLE Process) { return FALSE; }
#endif

#endif /* BOOT2_LOST_STUBS */

/* ------------------------------------------------------------------------ */
#if defined(BOOT2_LOST_CASES)

static const char *lcase;
static unsigned lfails;

#define LCHECK(cond, ...) do {                                                  \
        printf("%s LOST %s: ", (cond) ? "PASS" : "FAIL", lcase);                \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) lfails++;                                                  \
    } while (0)

#define LSLOT_CTX(v) (5u + (v))
static AGXW_PROCESS lprocs[16];
static inline HANDLE lproc_handle(unsigned v)
{
    lprocs[v & 15u].Magic = AGXW_PROCESS_MAGIC;
    lprocs[v & 15u].Adapter = &lm.adapter;
    lprocs[v & 15u].OwnerProcessId = (HANDLE)(uintptr_t)(0x1000u + (v));
    return (HANDLE)&lprocs[v & 15u];
}
#define LPROCESS(v) lproc_handle(v)

/* A running session: both firmware roles started, GFX and GPX on, nothing
 * in flight, dxgkrnl told every fence up to 10. The lift on (boot 2). */
static void lbegin(const char *name)
{
    struct agxw_g17_boot *b = &lm.platform.boot;

    lcase = name;
    memset(&hw, 0, sizeof(hw));
    memset(&lm, 0, sizeof(lm));
    memset(&lst, 0, sizeof(lst));
    memset(ljobs, 0, sizeof(ljobs));
    memset(lpending, 0, sizeof(lpending));
    model_irql = PASSIVE_LEVEL;
    hw.gpx = hw.gfx = 0xffu;
    hw.control[AGXW_G17_WINDOW_GFX] = hw.control[AGXW_G17_WINDOW_GFX1] = LCPU_RUN;
    b->ops.read32 = lr32;
    b->ops.write32 = lw32;
    b->ops.read64 = lr64;
    b->ops.write64 = lw64;
    b->ops.sleep_us = lsleep_us;
    b->ops.stall_us = lstall_us;
    b->ops.counter = lcounter;
    b->ops.barrier = lbarrier;
    b->ops.tlbi_all = ltlbi_all;
    b->ops.tlbi_asid = ltlbi_asid;
    b->ops.alloc_dma = lalloc_dma;
    b->config.regions[AGXW_G17_REGION_TTBS].physical = 0x900000000ull;
    b->config.regions[AGXW_G17_REGION_TTBS].cpu = lm.ttbs;
    b->config.regions[AGXW_G17_REGION_TTBS].size = sizeof(lm.ttbs);
    b->config.regions[AGXW_G17_REGION_HANDOFF].physical = 0x900010000ull;
    b->config.regions[AGXW_G17_REGION_HANDOFF].cpu = lm.handoff;
    b->config.regions[AGXW_G17_REGION_HANDOFF].size = sizeof(lm.handoff);
    b->ticks_per_us = 1u;
    b->attempted = 1u;
    b->running = 1u;
    b->roles[AGXW_G17_ROLE_GFX].window = AGXW_G17_WINDOW_GFX;
    b->roles[AGXW_G17_ROLE_GFX1].window = AGXW_G17_WINDOW_GFX1;
    for (unsigned r = 0; r < AGXW_G17_ROLES; r++)
        b->roles[r].cpu_started = 1u;
    b->trace.cpu_started_mask = (1u << AGXW_G17_ROLES) - 1u;
    lm.adapter.LastCompletedFence = 10;
    lm.adapter.J813FirstDrawLift = TRUE;
    lst.Magic = AGXW_G17R_MAGIC;
    agxw_g17_ddi_journal_init(&lst.Journal);
    lwork_queued = 0u;
    lst.Adapter = &lm.adapter;
    lst.Boot = b;
    lm.render_slot = &lst;
    lm.lost = &lst.Lost;
    lm.service_result = AGXW_G17_JOB_SERVICE_PENDING;
    lm.time = 1000000000ull;
}

/* VM v (1..3) of process LPROCESS(v): its job open, generation `running` in
 * flight (0: none), `queued` behind it (0: none). */
static void lvm(ULONG v, UINT running, UINT queued)
{
    AGXW_G17R_VM *vm = &lst.Vm[v];

    vm->Context = LSLOT_CTX(v);
    vm->Assigned = TRUE;
    vm->Published = TRUE;
    vm->Process = LPROCESS(v);
    vm->Job = &ljobs[v];
    vm->Pending = lpending[v];
    vm->Ordinal = 1u;
    ljobs[v].graphics_ready = 1u;
    lst.ContextsBusy |= UINT64_C(1) << vm->Context;
    if (running != 0u) {
#ifndef HARNESS_LACKS_AgxwG17rVmPushInflight
        AgxwG17rVmPushInflight(&lst, vm, v, v, running, 1u, FALSE, TRUE, (LONGLONG)lm.time, 0, NULL);
#else
        vm->Inflight = TRUE;
        vm->InflightFence = running;
#endif
        vm->Submits = 1u;
        (void)agxw_vm_g17_fence_push(&lst.Fences, running, v, AGXW_VM_G17_FENCE_PUBLISHED);
    }
    if (queued != 0u) {
        AGXW_G17R_PENDING_SUBMIT *p = &vm->Pending[(vm->PendingHead + vm->PendingCount) % AGXW_G17R_PENDING];
        p->Fence = queued;
        p->Bytes = 16u;
        p->Header.cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
        p->Header.size = 16u;
        p->ContextId = 0x100u + v;
        vm->PendingCount++;
        (void)agxw_vm_g17_fence_push(&lst.Fences, queued, v, AGXW_VM_G17_FENCE_QUEUED);
    }
    AgxwG17rSyncOutstanding(&lst);
}

/* VM v assigned and published, with no job yet: its first submit opens one. */
static void lvm_empty(ULONG v)
{
    AGXW_G17R_VM *vm = &lst.Vm[v];

    vm->Context = LSLOT_CTX(v);
    vm->Assigned = TRUE;
    vm->Published = TRUE;
    vm->Process = LPROCESS(v);
    lst.ContextsBusy |= UINT64_C(1) << vm->Context;
}

static NTSTATUS lsubmit(ULONG v, UINT fence)
{
    struct { struct ntasi_kmd_uapi_cmd_header h; uint8_t payload[16]; } cmd;
    AGXW_CONTEXT context = {0x100u + v};
    BOOLEAN arm = FALSE;
    NTSTATUS status;

    memset(&cmd, 0, sizeof(cmd));
    cmd.h.cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    cmd.h.size = sizeof(cmd.payload);
    ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
#if defined(HARNESS_SUBMIT_WAKE_TA) && HARNESS_SUBMIT_WAKE_TA
    {
        BOOLEAN wake_ta = FALSE;
        status = AgxwG17RenderSubmitLocked(&lm.adapter, &context, v, (const uint8_t *)&cmd, sizeof(cmd), NULL, 0u,
                                           fence, &arm, &wake_ta);
    }
#else
    status = AgxwG17RenderSubmitLocked(&lm.adapter, &context, v, (const uint8_t *)&cmd, sizeof(cmd), NULL, 0u,
                                       fence, &arm);
#endif
    ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
    lost_observe();
    return status;
}

/* The 2 ms poll, `passes` times (it takes DeviceLock itself). */
static void lpoll(unsigned passes)
{
    while (passes-- != 0u) {
        AgxwG17RenderService(&lm.adapter);
        lost_observe();
    }
}

static int ljournal_has(USHORT ddi, USHORT reason, int success)
{
    for (unsigned i = 0; i < lm.journal_count && i < LOST_JOURNAL; i++)
        if (lm.journal[i].ddi == ddi && lm.journal[i].reason == reason &&
            (success ? lm.journal[i].status == STATUS_SUCCESS : lm.journal[i].status != STATUS_SUCCESS))
            return 1;
    return 0;
}

/* The common verdict of a loss that must end with the GPU confirmed off. */
static void lsafe_end(const char *site, unsigned want_drops, UINT want_fault)
{
    if (!lm.bugchecked)
        lpoll(2); /* L15: the poll once more after the loss touches nothing */
    LCHECK(!lm.bugchecked && lst.Lost != 0 && lost_safe() && lm.adapter.G17GpuOff != 0,
           "%s: the session is lost with the GPU confirmed off: the firmware stopped on both roles (read back), "
           "GFX and GPX power-gated (PS_ACTUAL), the adapter dead (bugcheck %d, Lost %d, GpuOff %d, "
           "CPU_CONTROL 0x%x 0x%x, GFX 0x%x GPX 0x%x)", site, lm.bugchecked, (int)lst.Lost,
           (int)lm.adapter.G17GpuOff, hw.control[AGXW_G17_WINDOW_GFX], hw.control[AGXW_G17_WINDOW_GFX1], hw.gfx,
           hw.gpx);
    LCHECK(lm.drops >= want_drops && lm.drops_unsafe == 0u,
           "%s: no fence is dropped while the GPU may still run it (L1: %u dropped, %u of them before the off)",
           site, lm.drops, lm.drops_unsafe);
    LCHECK(lm.lost_unsafe == 0u && lm.reports_lost_unsafe == 0u,
           "%s: Lost is never visible while the GPU may still run (L3: seen %u times, %u reports then)", site,
           lm.lost_unsafe, lm.reports_lost_unsafe);
    if (want_fault != 0u)
        LCHECK(lm.faults == 1u && lm.fault_fence == want_fault && lm.faults_unsafe == 0u,
               "%s: the faulted fence %u is reported once, only after the GPU is off (L2: %u faults, last %u, "
               "%u before the off)", site, want_fault, lm.faults, lm.fault_fence, lm.faults_unsafe);
    LCHECK(hw.after_off == 0u && lm.lock_errors == 0u,
           "%s: nothing reaches a register after the off, and DeviceLock is never taken twice (L15, L13: %u "
           "accesses, %u lock errors)", site, hw.after_off, lm.lock_errors);
    LCHECK(ljournal_has(AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_LOST, 1),
           "%s: the journal names the confirmed off (SERVICE / LOST, status 0) (L14)", site);
}

/* The common verdict of a loss whose stop cannot be confirmed: the system
 * stops before anything is dropped, reported or marked lost. */
static void lstop_end(const char *site)
{
    LCHECK(lm.bugchecked && lm.bug_code == VIDEO_TDR_FAILURE && lm.bug_p[0] == (ULONG_PTR)&lm.adapter &&
               lm.bug_p[1] == 0x47313748u,
           "%s: the unconfirmed stop ends in a deliberate system stop (KeBugCheckEx VIDEO_TDR_FAILURE, P1 the "
           "adapter, P2 'G17H') (L6: bugcheck %d, code 0x%x, P2 0x%llx, step %llu, last 0x%llx)", site,
           lm.bugchecked, lm.bug_code, (unsigned long long)lm.bug_p[1], (unsigned long long)lm.bug_p[2],
           (unsigned long long)lm.bug_p[3]);
    LCHECK(lm.drops_at_bugcheck == 0u && lm.faults_at_bugcheck == 0u && lm.lost_at_bugcheck == 0 &&
               lm.drops_unsafe == 0u && lm.faults_unsafe == 0u,
           "%s: before the system stop nothing is dropped, reported or marked lost (L6: %u drops, %u faults, "
           "Lost %d; %u drops and %u faults with the GPU on)", site, lm.drops_at_bugcheck, lm.faults_at_bugcheck,
           (int)lm.lost_at_bugcheck, lm.drops_unsafe, lm.faults_unsafe);
    LCHECK(ljournal_has(AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_LOST, 0),
           "%s: the journal names the unconfirmed off before the stop (SERVICE / LOST, the failure) (L14)", site);
}

#define LRUN(stmt) do { if (setjmp(lm.jb) == 0) { stmt; } } while (0)

/* S1: an open that published, then failed (G17Render.c AgxwG17rOpenJob). */
static void l1_open_lost(void)
{
    NTSTATUS status = STATUS_SUCCESS;

    lbegin("l1_open_lost");
    lvm(1, 11, 0);
    lvm_empty(2);
    lm.open_result = AGXW_G17_JOB_ERR_FIRMWARE;
    lm.open_published = 1;
    LRUN(status = lsubmit(2, 12));
    LCHECK(!NT_SUCCESS(status) || lm.bugchecked, "S1: the submit that lost the session is refused (0x%x)",
           (unsigned)status);
    lsafe_end("S1 open", 1u, 0u);
}

/* S2: the publish lost the session after the census (G17Render.c:2146-2149). */
static void l2_publish_census_lost(void)
{
    NTSTATUS status = STATUS_SUCCESS;

    lbegin("l2_publish_census_lost");
    lst.LegacyGlobalLose = TRUE;
    lvm(1, 11, 0);
    lvm_empty(2);
    lm.intact_fail_on = 2u; /* OpenJob sets ObjectsVerified; 2nd call is the post-prepare census */
    LRUN(status = lsubmit(2, 12));
    LCHECK(!NT_SUCCESS(status) || lm.bugchecked, "S2: the submit that lost the session is refused (0x%x)",
           (unsigned)status);
    lsafe_end("S2 census", 1u, 0u);
}

/* S2: the job core faulted the job at its submit (G17Render.c:2172-2177). */
static void l2b_publish_job_faulted(void)
{
    NTSTATUS status = STATUS_SUCCESS;

    lbegin("l2b_publish_job_faulted");
    lvm(1, 11, 0);
    lvm(2, 0, 0);
    lm.submit_result = AGXW_G17_JOB_ERR_FIRMWARE;
    lm.submit_faults_job = 1;
    LRUN(status = lsubmit(2, 12));
    LCHECK(!NT_SUCCESS(status) || lm.bugchecked, "S2: the submit that lost the session is refused (0x%x)",
           (unsigned)status);
    lsafe_end("S2 job faulted", 1u, 0u);
}

/* S3: the job's service failed, the boot not faulted by the job core. */
static void l3_service_fault(void)
{
    lbegin("l3_service_fault");
    lvm(1, 11, 12);
    lm.service_result = AGXW_G17_JOB_ERR_STATE;
    LRUN(lpoll(1));
    lsafe_end("S3 service", 1u, 11u);
}

/* S3, L7: a firmware crash, which the job core turned into agxw_g17_boot_fault. */
static void l3b_firmware_crash(void)
{
    lbegin("l3b_firmware_crash");
    lvm(1, 11, 12);
    lm.service_result = AGXW_G17_JOB_ERR_FIRMWARE;
    lm.service_faults_boot = 1;
    LRUN(lpoll(1));
    LCHECK(lm.platform.boot.trace.status == AGXW_G17_JOB_ERR_FIRMWARE,
           "L14: the job core's first failure stays the boot's recorded one (%d)", lm.platform.boot.trace.status);
    lsafe_end("S3 firmware crash", 1u, 11u);
}

/* S4, L16: 11 retired, then 12 could not be published (the job faulted). */
static void l4_pending_publish_lost(void)
{
    lbegin("l4_pending_publish_lost");
    lvm(1, 11, 12);
    lvm(2, 13, 0);
    lm.service_result = AGXW_G17_JOB_SERVICE_RETIRED;
    lm.service_tag = 11u;
    lm.submit_result = AGXW_G17_JOB_ERR_FIRMWARE;
    lm.submit_faults_job = 1;
    LRUN(lpoll(1));
    LCHECK(lm.completed == 1u && lm.completed_fences[0] == 11u,
           "S4: the fence that really retired (11) is still reported, as completed (%u reports, first %u)",
           lm.completed, lm.completed_fences[0]);
    lsafe_end("S4 pending publish", 1u, 12u);
}

/* S5: a TDR with work outstanding, consumed by the next poll. */
static void l5_tdr(void)
{
    lbegin("l5_tdr");
    lvm(1, 11, 12);
    LRUN((void)AgxwG17RenderTimeout(&lm.adapter, FALSE); lpoll(1));
    lsafe_end("S5 TDR", 2u, 0u);
}

/* S6: the idle poll found a fault with nothing in flight. */
static void l6_idle_fault(void)
{
    lbegin("l6_idle_fault");
    lst.IdleServiceMs = 1u;
    lm.poll_result = -10;
    LRUN(lpoll(1));
    lsafe_end("S6 idle", 0u, 0u);
}

/* S7: DestroyDevice with work that never went idle. */
static void l7_destroy_busy(void)
{
    lbegin("l7_destroy_busy");
    lvm(1, 11, 12);
    LRUN(ExAcquirePushLockExclusive(&lm.adapter.DeviceLock); (void)AgxwG17rVmDestroy(&lm.adapter, 1u, NULL);
         ExReleasePushLockExclusive(&lm.adapter.DeviceLock); lost_observe());
    lsafe_end("S7 destroy", 1u, 11u);
}

/* S8: the same, with no retained record left for the job. */
static void l8_destroy_no_record(void)
{
    lbegin("l8_destroy_no_record");
    lvm(1, 11, 12);
    lst.NextRetained = AGXW_G17R_RETAINED;
    LRUN(ExAcquirePushLockExclusive(&lm.adapter.DeviceLock); (void)AgxwG17rVmDestroy(&lm.adapter, 1u, NULL);
         ExReleasePushLockExclusive(&lm.adapter.DeviceLock); lost_observe());
    lsafe_end("S8 destroy, no record", 1u, 11u);
}

/* S9: VidMm changed a table under running work and the mappings stay wrong. */
static void l9_page_table_changed(void)
{
    lbegin("l9_page_table_changed");
    lvm(1, 11, 12);
    lm.intact_fail_on = 1u;
    LRUN(ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
         AgxwG17RenderPageTableChangedLocked(&lm.adapter, LPROCESS(1), 1u);
         ExReleasePushLockExclusive(&lm.adapter.DeviceLock); lost_observe());
    lsafe_end("S9 page table", 1u, 11u);
}

/* S10: a dropped level-0 update under running work. */
static void l10_update_dropped(void)
{
    lbegin("l10_update_dropped");
    lvm(1, 11, 12);
    LRUN(ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
         AgxwG17RenderNoteDroppedLocked(&lm.adapter, LPROCESS(1), 1u << 22, STATUS_INVALID_PARAMETER, 0u, 1);
         ExReleasePushLockExclusive(&lm.adapter.DeviceLock); lost_observe());
    lsafe_end("S10 dropped update", 1u, 11u);
}

/* L6: the firmware never reads stopped. */
static void l11_firmware_stuck(void)
{
    lbegin("l11_firmware_stuck");
    lvm(1, 11, 12);
    hw.fw_stuck = 1;
    lm.service_result = AGXW_G17_JOB_ERR_STATE;
    LRUN(lpoll(1));
    lstop_end("S3, the firmware stuck");
}

/* L6: GFX never reads OFF. */
static void l12_power_stuck(void)
{
    lbegin("l12_power_stuck");
    lvm(1, 11, 12);
    hw.gfx_stuck = 1;
    LRUN(ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
         AgxwG17RenderNoteDroppedLocked(&lm.adapter, LPROCESS(1), 1u << 22, STATUS_INVALID_PARAMETER, 0u, 1);
         ExReleasePushLockExclusive(&lm.adapter.DeviceLock); lost_observe());
    lstop_end("S10, GFX stuck");
}

/* L8 (a guard): a session whose firmware never started has nothing to stop. */
static void l13_never_started(void)
{
    lbegin("l13_never_started");
    lvm(1, 11, 12);
    lm.platform.boot.running = 0u;
    lm.platform.boot.trace.cpu_started_mask = 0u;
    for (unsigned r = 0; r < AGXW_G17_ROLES; r++)
        lm.platform.boot.roles[r].cpu_started = 0u;
    lm.intact_fail_on = 1u;
    LRUN(ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
         AgxwG17RenderPageTableChangedLocked(&lm.adapter, LPROCESS(1), 1u);
         ExReleasePushLockExclusive(&lm.adapter.DeviceLock); lost_observe());
    LCHECK(!lm.bugchecked && lst.Lost != 0 && lm.drops == 1u,
           "L8: with no firmware CPU ever started the loss needs no stop and is no system stop (bugcheck %d, "
           "Lost %d, %u dropped)", lm.bugchecked, (int)lst.Lost, lm.drops);
}

/* L9: a second loss after the off (S3, then DestroyDevice) touches nothing. */
static void l14_halt_twice(void)
{
    lbegin("l14_halt_twice");
    lvm(1, 11, 12);
    lm.service_result = AGXW_G17_JOB_ERR_STATE;
    LRUN(lpoll(1); ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
         (void)AgxwG17rVmDestroy(&lm.adapter, 1u, NULL); ExReleasePushLockExclusive(&lm.adapter.DeviceLock));
    lsafe_end("S3 then S7", 1u, 11u);
}

/* L10: a loss above PASSIVE cannot run the off: the system stops. */
static void l15_above_passive(void)
{
    lbegin("l15_above_passive");
    lvm(1, 11, 12);
    lm.intact_fail_on = 1u;
    LRUN(ExAcquirePushLockExclusive(&lm.adapter.DeviceLock); model_irql = DISPATCH_LEVEL;
         AgxwG17RenderPageTableChangedLocked(&lm.adapter, LPROCESS(1), 1u); model_irql = PASSIVE_LEVEL;
         ExReleasePushLockExclusive(&lm.adapter.DeviceLock));
    model_irql = PASSIVE_LEVEL;
    lstop_end("S9 above PASSIVE");
}

/* ---- 14b, gate item T: the TDR reset (FAILURE-MODES-boot2-fence.md T1-T8).
 * The reset is AgxwG17RenderTimeout(FALSE), what AgxwResetFromTimeout calls
 * on the G17 adapter; the restart is AgxwG17RenderTimeout(TRUE). */
#define TCHECK(cond, ...) do {                                                  \
        printf("%s TDR %s: ", (cond) ? "PASS" : "FAIL", lcase);                 \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) lfails++;                                                  \
    } while (0)

/* T1, T7: a hung job (11 running, 12 queued); the reset at PASSIVE, no lock held. */
static void t1_reset_stops_before_success(void)
{
    NTSTATUS reset = STATUS_PENDING, restart = STATUS_PENDING;
    int safe_at_return = 0, lost_at_return = 0;

    lbegin("t1_reset_stops_before_success");
    lvm(1, 11, 12);
    LRUN(reset = AgxwG17RenderTimeout(&lm.adapter, FALSE); safe_at_return = lost_safe() &&
         lm.adapter.G17GpuOff != 0; lost_at_return = lst.Lost != 0);
    TCHECK(!lm.bugchecked && reset == STATUS_SUCCESS && safe_at_return && lost_at_return,
           "T1: the reset reports success only with the GPU confirmed off and the session lost (bugcheck %d, "
           "status 0x%x, GPU off at return %d, Lost %d, CPU_CONTROL 0x%x 0x%x, GFX 0x%x GPX 0x%x)",
           lm.bugchecked, (unsigned)reset, safe_at_return, lost_at_return, hw.control[AGXW_G17_WINDOW_GFX],
           hw.control[AGXW_G17_WINDOW_GFX1], hw.gfx, hw.gpx);
    TCHECK(lm.drops_unsafe == 0u && lm.lost_unsafe == 0u && lm.lock_errors == 0u &&
               lm.adapter.DeviceLock.Held == 0,
           "T1, T2: nothing dropped or marked lost before the off; DeviceLock taken once and released (%u, %u, "
           "%u lock errors, held %d)", lm.drops_unsafe, lm.lost_unsafe, lm.lock_errors,
           (int)lm.adapter.DeviceLock.Held);
    LRUN(restart = AgxwG17RenderTimeout(&lm.adapter, TRUE); lpoll(2));
    TCHECK(!lm.bugchecked && restart == STATUS_SUCCESS && hw.after_off == 0u && lst.Fences.count == 0u &&
               lm.reports == 0u,
           "T7: the restart reports success and touches nothing; the poll then pops both dropped fences with no "
           "report (status 0x%x, accesses after the off %u, ring %u, reports %u)", (unsigned)restart,
           hw.after_off, lst.Fences.count, lm.reports);
}

/* T3: the reset nested above PASSIVE with the GPU still on: it cannot wait. */
static void t2_nested_reset_gpu_on(void)
{
    NTSTATUS reset = STATUS_PENDING;

    lbegin("t2_nested_reset_gpu_on");
    lvm(1, 11, 12);
    LRUN(model_irql = MODEL_DIRQL; reset = AgxwG17RenderTimeout(&lm.adapter, FALSE));
    model_irql = PASSIVE_LEVEL;
    TCHECK(lm.bugchecked && lm.bug_code == VIDEO_TDR_FAILURE && lm.bug_p[1] == 0x47313754u &&
               lm.bug_p[2] == MODEL_DIRQL,
           "T3: a reset above PASSIVE over a GPU that may run is a deliberate system stop (VIDEO_TDR_FAILURE, P2 "
           "'G17T', P3 the IRQL) (bugcheck %d, code 0x%x, P2 0x%llx, P3 %llu, status 0x%x)", lm.bugchecked,
           lm.bug_code, (unsigned long long)lm.bug_p[1], (unsigned long long)lm.bug_p[2], (unsigned)reset);
    TCHECK(lm.drops_at_bugcheck == 0u && lm.lost_at_bugcheck == 0 && lm.lock_errors == 0u &&
               lm.adapter.DeviceLock.Held == 0,
           "T3: nothing dropped or marked lost, and no lock taken above PASSIVE (%u drops, Lost %d, %u lock "
           "errors, held %d)", lm.drops_at_bugcheck, (int)lm.lost_at_bugcheck, lm.lock_errors,
           (int)lm.adapter.DeviceLock.Held);
}

/* T3, T5 (a guard): a fault reported after the halt, then a reset nested in it. */
static void t3_nested_reset_after_fault(void)
{
    NTSTATUS reset = STATUS_PENDING;

    lbegin("t3_nested_reset_after_fault");
    lvm(1, 11, 12);
    lm.service_result = AGXW_G17_JOB_ERR_STATE;
    LRUN(lpoll(1); model_irql = MODEL_DIRQL; reset = AgxwG17RenderTimeout(&lm.adapter, FALSE));
    model_irql = PASSIVE_LEVEL;
    TCHECK(!lm.bugchecked && reset == STATUS_SUCCESS && lm.faults == 1u && lm.faults_unsafe == 0u &&
               hw.after_off == 0u && lm.lock_errors == 0u,
           "T3, T5: after a fault reported with the GPU off, a nested reset reports success at once and touches "
           "nothing (bugcheck %d, status 0x%x, faults %u, %u before the off, accesses %u, lock errors %u)",
           lm.bugchecked, (unsigned)reset, lm.faults, lm.faults_unsafe, hw.after_off, lm.lock_errors);
}

/* T4 (a guard): no firmware CPU ever started. */
static void t4_reset_never_started(void)
{
    NTSTATUS reset = STATUS_PENDING;

    lbegin("t4_reset_never_started");
    lvm(1, 11, 12);
    lm.platform.boot.running = 0u;
    lm.platform.boot.trace.cpu_started_mask = 0u;
    for (unsigned r = 0; r < AGXW_G17_ROLES; r++)
        lm.platform.boot.roles[r].cpu_started = 0u;
    LRUN(reset = AgxwG17RenderTimeout(&lm.adapter, FALSE); lpoll(1));
    TCHECK(!lm.bugchecked && reset == STATUS_SUCCESS && lm.lock_errors == 0u,
           "T4: with no firmware CPU ever started the reset needs no stop and is no system stop (bugcheck %d, "
           "status 0x%x)", lm.bugchecked, (unsigned)reset);
}

/* T6: the off cannot be confirmed during the reset. */
static void t5_reset_firmware_stuck(void)
{
    NTSTATUS reset = STATUS_PENDING;

    lbegin("t5_reset_firmware_stuck");
    lvm(1, 11, 12);
    hw.fw_stuck = 1;
    LRUN(reset = AgxwG17RenderTimeout(&lm.adapter, FALSE));
    TCHECK(lm.bugchecked && lm.bug_code == VIDEO_TDR_FAILURE && lm.bug_p[1] == 0x47313748u &&
               lm.drops_at_bugcheck == 0u && lm.lost_at_bugcheck == 0,
           "T6: the reset's unconfirmed off is a deliberate system stop before anything is dropped or marked "
           "lost (bugcheck %d, code 0x%x, P2 0x%llx, %u drops, Lost %d, status 0x%x)", lm.bugchecked, lm.bug_code,
           (unsigned long long)lm.bug_p[1], lm.drops_at_bugcheck, (int)lm.lost_at_bugcheck, (unsigned)reset);
}

/* T8 (a guard): the lift off: no GPU work, the reset as before. */
static void t6_reset_lift_off(void)
{
    NTSTATUS reset = STATUS_PENDING;

    lbegin("t6_reset_lift_off");
    lm.adapter.J813FirstDrawLift = FALSE;
    LRUN(reset = AgxwG17RenderTimeout(&lm.adapter, FALSE));
    TCHECK(!lm.bugchecked && reset == STATUS_SUCCESS && lst.TimeoutPending == 0 && lst.Lost == 0 &&
               lm.adapter.G17GpuOff == 0 && lm.adapter.DeviceLock.Held == 0 && lm.lock_errors == 0u,
           "T8: with the lift off the reset records and reports success, changing nothing (bugcheck %d, status "
           "0x%x, pending %d, Lost %d, GpuOff %d)", lm.bugchecked, (unsigned)reset, (int)lst.TimeoutPending,
           (int)lst.Lost, (int)lm.adapter.G17GpuOff);
}

/* ---- H1 (FAILURE-MODES-boot2-fence.md H1-1..H1-4): nothing above DISPATCH takes a spin lock. */

static unsigned ljournal_lines(USHORT ddi, USHORT reason)
{
    unsigned n = 0;
    for (unsigned i = 0; i < lm.journal_count && i < LOST_JOURNAL; i++)
        n += lm.journal[i].ddi == ddi && lm.journal[i].reason == reason;
    return n;
}

/* H1-1: the 'G17T' stop at DIRQL takes no lock; at DISPATCH it still journals. */
static void t7_stop_above_dispatch_no_lock(void)
{
    unsigned locks_dirql, lines_dirql, lines_dispatch;
    int stop_dirql, stop_dispatch;

    lbegin("t7_stop_above_dispatch_no_lock");
    lvm(1, 11, 12);
    LRUN(model_irql = MODEL_DIRQL; (void)AgxwG17RenderTimeout(&lm.adapter, FALSE));
    model_irql = PASSIVE_LEVEL;
    stop_dirql = lm.bugchecked && lm.bug_p[1] == 0x47313754u;
    locks_dirql = lm.dirql_spinlocks;
    lines_dirql = ljournal_lines(AGXW_G17_DDI_RESET, AGXW_G17_REASON_TIMEOUT);
    lbegin("t7_stop_above_dispatch_no_lock");
    lvm(1, 11, 12);
    LRUN(model_irql = DISPATCH_LEVEL; (void)AgxwG17RenderTimeout(&lm.adapter, FALSE));
    model_irql = PASSIVE_LEVEL;
    stop_dispatch = lm.bugchecked && lm.bug_p[1] == 0x47313754u;
    lines_dispatch = ljournal_lines(AGXW_G17_DDI_RESET, AGXW_G17_REASON_TIMEOUT);
    TCHECK(stop_dirql && locks_dirql == 0u && lines_dirql == 0u,
           "H1-1: at DIRQL the 'G17T' stop comes with no journal record and no spin lock (stop %d, %u locks, "
           "%u lines)", stop_dirql, locks_dirql, lines_dirql);
    TCHECK(stop_dispatch && lines_dispatch == 1u && lm.dirql_spinlocks == 0u,
           "H1-4: at DISPATCH the same stop still journals its line before the bugcheck (stop %d, %u lines)",
           stop_dispatch, lines_dispatch);
}

/* H1-2: success over a GPU already off, at DIRQL: no record, no timer. */
static void t8_off_success_above_dispatch(void)
{
    NTSTATUS reset = STATUS_PENDING;
    unsigned locks, arms;

    lbegin("t8_off_success_above_dispatch");
    lvm(1, 11, 12);
    lm.service_result = AGXW_G17_JOB_ERR_STATE;
    LRUN(lpoll(1)); /* the halt: the GPU off */
    locks = lm.dirql_spinlocks;
    arms = lm.dirql_timer_arms;
    LRUN(model_irql = MODEL_DIRQL; reset = AgxwG17RenderTimeout(&lm.adapter, FALSE));
    model_irql = PASSIVE_LEVEL;
    TCHECK(!lm.bugchecked && reset == STATUS_SUCCESS && lm.adapter.G17GpuOff != 0 &&
               lm.dirql_spinlocks == locks && lm.dirql_timer_arms == arms && hw.after_off == 0u,
           "H1-2: over a GPU already off, a reset at DIRQL reports success with no spin lock and no timer arm "
           "(status 0x%x, %u locks, %u arms)", (unsigned)reset, lm.dirql_spinlocks - locks,
           lm.dirql_timer_arms - arms);
}

/* H1-3: the unified owner without the lift, at DIRQL: no record. */
static void t9_unified_success_above_dispatch(void)
{
    NTSTATUS reset = STATUS_PENDING;

    lbegin("t9_unified_success_above_dispatch");
    lm.adapter.J813FirstDrawLift = FALSE;
    LRUN(model_irql = MODEL_DIRQL; reset = AgxwG17RenderTimeout(&lm.adapter, FALSE));
    model_irql = PASSIVE_LEVEL;
    TCHECK(!lm.bugchecked && reset == STATUS_SUCCESS && lm.dirql_spinlocks == 0u && lm.dirql_timer_arms == 0u,
           "H1-3: the unified owner's reset at DIRQL reports success with no spin lock (status 0x%x, %u locks)",
           (unsigned)reset, lm.dirql_spinlocks);
}

/* ---- L8 (FAILURE-MODES-boot2-fence.md L8-1..L8-4): a refused open never replaces an accepted
 * job's persisted trace. */
#define OCHECK(cond, ...) do {                                                  \
        printf("%s L8 %s: ", (cond) ? "PASS" : "FAIL", lcase);                  \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) lfails++;                                                  \
    } while (0)

/* The flush the next PASSIVE journal write makes (outside DeviceLock). */
static void ldrain(void)
{
    (void)InterlockedExchange(&lst.JournalUrgent, 1);
    (void)InterlockedExchange(&lst.JournalDirty, 1);
    AgxwG17RenderFlushJournal(&lm.adapter);
}

/* VM v's first submit opens its job: accepted (published) or refused BUSY (job item 90). */
static struct agxw_g17_job *lopen(ULONG v, UINT fence, int accepted)
{
    lvm_empty(v);
    lm.open_result = accepted ? 0 : AGXW_G17_JOB_ERR_BUSY;
    lm.open_published = accepted;
    (void)lsubmit(v, fence);
    lm.open_result = 0;
    lm.open_published = 0;
    return lst.Vm[v].Job;
}

/* L8-1: the accepted job's trace already written, then a second process's refused open. */
static void o1_refused_open_keeps_written_trace(void)
{
    struct agxw_g17_job *a, *b;
    unsigned calls;

    lbegin("o1_refused_open_keeps_written_trace");
    a = lopen(1, 11, 1);
    ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
    AgxwG17rSchedulePersist(&lst, a, 0); /* as a stall or a loss of the accepted job does */
    ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
    ldrain();
    calls = lm.persist_calls;
    b = lopen(2, 12, 0);
    ldrain();
    OCHECK(a != NULL && a->published && b != NULL && !b->published && lm.persisted_job == a && lst.PersistJob != b,
           "L8-1: after the accepted job's trace is written, a refused open does not replace it (persisted %s, "
           "%u more persists)", lm.persisted_job == a ? "the accepted job" : lm.persisted_job == b ? "the refused job"
                                                                                                : "another",
           lm.persist_calls - calls);
}

/* L8-2: an accepted job not yet persisted, then a refused open: not scheduled either. */
static void o2_refused_open_not_scheduled(void)
{
    struct agxw_g17_job *a, *b;

    lbegin("o2_refused_open_not_scheduled");
    a = lopen(1, 11, 1);
    b = lopen(2, 12, 0);
    ldrain();
    OCHECK(a != NULL && a->published && b != NULL && lm.persisted_job != b && lst.PersistJob != b,
           "L8-2: with an accepted job in the session, a refused open's trace is never scheduled, so no later "
           "persist can write it (persisted %s)", lm.persisted_job == b ? "the refused job" : "nothing of it");
}

/* L8-4 (a guard): with no accepted job, a refused open's trace is still persisted. */
static void o3_only_refusal_persisted(void)
{
    struct agxw_g17_job *b;

    lbegin("o3_only_refusal_persisted");
    b = lopen(1, 11, 0);
    ldrain();
    OCHECK(b != NULL && lm.persisted_job == b,
           "L8-4: the refused open of the session's first job is still persisted (it is the only evidence)");
}

/* ---- M3's calls (FAILURE-MODES-boot2-fence.md W1-W12). */
#define WCHECK(cond, ...) do {                                                  \
        printf("%s M3 %s: ", (cond) ? "PASS" : "FAIL", lcase);                  \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) lfails++;                                                  \
    } while (0)

/* VM v's generation in flight retires and is reported (the poll). */
static void lretire(ULONG v)
{
    lm.service_result = AGXW_G17_JOB_SERVICE_RETIRED;
    lm.service_tag = lst.Vm[v].InflightFence;
    lpoll(1);
    lm.service_result = AGXW_G17_JOB_SERVICE_PENDING;
}

static BOOLEAN lwalked(HANDLE Process)
{
    BOOLEAN walked;

    ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
    walked = AgxwG17RenderProcessWalkedLocked(&lm.adapter, Process);
    ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
    return walked;
}

/* W1: an accepted submit published at once marks its process; another stays unwalked. */
static void w1_walked_published(void)
{
    NTSTATUS status;

    lbegin("w1_walked_published");
    lvm(1, 0, 0);
    lvm(2, 0, 0);
    status = lsubmit(1, 11);
    WCHECK(status == STATUS_SUCCESS && lwalked(LPROCESS(1)) && !lwalked(LPROCESS(2)),
           "W1: the process of an accepted, published submit is walked; one with none is not (status 0x%x)",
           (unsigned)status);
}

/* W1: an accepted submit queued behind a running generation marks its process. */
static void w2_walked_queued(void)
{
    NTSTATUS status;

    lbegin("w2_walked_queued");
    lvm(1, 11, 0); /* set up running, not through a submit: unmarked */
    status = lsubmit(1, 12);
    WCHECK(status == STATUS_SUCCESS && lst.Vm[1].PendingCount == 1u && lwalked(LPROCESS(1)),
           "W1: the process of an accepted submit queued behind a running generation is walked (status 0x%x, "
           "pending %u)", (unsigned)status, lst.Vm[1].PendingCount);
}

/* W2: refused submits mark nothing, an open job's included. */
static void w3_refused_not_walked(void)
{
    NTSTATUS s1, s2;

    lbegin("w3_refused_not_walked");
    lvm(1, 0, 0);
    lvm_empty(2);
    lm.submit_result = AGXW_G17_JOB_ERR_STATE; /* the job core refuses: nothing written, not faulted */
    s1 = lsubmit(1, 11);
    lm.submit_result = 0;
    lm.intact_fail_on = 2u;                    /* the open's check passes, the publish's refuses */
    s2 = lsubmit(2, 12);
    WCHECK(!NT_SUCCESS(s1) && !NT_SUCCESS(s2) && lst.Vm[2].Job != NULL && lst.Lost == 0 &&
               !lwalked(LPROCESS(1)) && !lwalked(LPROCESS(2)),
           "W2: a refused submit, one after its job's open included, walks nothing (0x%x, 0x%x, job %d, Lost %d)",
           (unsigned)s1, (unsigned)s2, lst.Vm[2].Job != NULL, (int)lst.Lost);
}

/* W3: sticky through DestroyDevice and a loss. */
static void w4_walked_sticky(void)
{
    BOOLEAN after_destroy, after_loss;

    lbegin("w4_walked_sticky");
    lvm(1, 0, 0);
    (void)lsubmit(1, 11);
    lretire(1);
    ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
    (void)AgxwG17rVmDestroy(&lm.adapter, 1u, NULL);
    ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
    after_destroy = lwalked(LPROCESS(1));
    lvm(2, 13, 0);
    lm.service_result = AGXW_G17_JOB_ERR_STATE;
    LRUN(lpoll(1));
    after_loss = lwalked(LPROCESS(1));
    WCHECK(after_destroy && after_loss && !lm.bugchecked && lst.Lost != 0,
           "W3: walked stays TRUE after the VM is destroyed and after the session is lost (%d, %d)",
           after_destroy, after_loss);
}

/* W4: more walked processes than the table holds: every process walked. */
static void w5_walked_overflow(void)
{
    unsigned accepted = 0;

    lbegin("w5_walked_overflow");
    lvm(1, 0, 0);
    for (unsigned i = 0; i < 80u; i++) {
        lst.Vm[1].Process = (HANDLE)(uintptr_t)(0x5000u + i);
        if (lsubmit(1, 11u + i) == STATUS_SUCCESS)
            accepted++;
        lretire(1);
    }
    WCHECK(accepted == 80u && lwalked((HANDLE)(uintptr_t)0x5000u) && lwalked((HANDLE)(uintptr_t)0x504fu) &&
               lwalked((HANDLE)(uintptr_t)0x9999u),
           "W4: past the table, every process reads walked, the first and the last included (%u accepted)",
           accepted);
}

/* W5: no session, or no process: nothing walked. */
static void w6_walked_none(void)
{
    BOOLEAN null_process, no_session;

    lbegin("w6_walked_none");
    lvm(1, 0, 0);
    (void)lsubmit(1, 11);
    null_process = lwalked(NULL);
    lm.render_slot = NULL;
    no_session = lwalked(LPROCESS(1));
    lm.render_slot = &lst;
    WCHECK(!null_process && !no_session, "W5: a NULL process, or no G17 session, is not walked (%d, %d)",
           null_process, no_session);
}

static BOOLEAN linflight(HANDLE Process)
{
    BOOLEAN inflight;

    ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
    inflight = AgxwG17RenderProcessInflightLocked(&lm.adapter, Process);
    ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
    return inflight;
}

/* W6: a destroyed device's job, retained and still running, is its process's. */
static void i1_inflight_retained(void)
{
    lbegin("i1_inflight_retained");
    lvm(1, 11, 0);
    lst.Vm[AGXW_VM_CONTEXT_COUNT] = lst.Vm[1]; /* the record DestroyDevice's RETAIN makes */
    lst.Vm[AGXW_VM_CONTEXT_COUNT].Retained = TRUE;
    lst.Vm[AGXW_VM_CONTEXT_COUNT].Assigned = FALSE;
    memset(&lst.Vm[1], 0, sizeof(lst.Vm[1]));
    lst.NextRetained = 1u;
    WCHECK(linflight(LPROCESS(1)), "W6: a retained slot's running generation keeps its process in flight");
}

/* W7: a queued generation alone, a running one, and an unproven retirement. */
static void i2_inflight_queued_running_unproven(void)
{
    BOOLEAN running, queued_only, idle, unproven;

    lbegin("i2_inflight_queued_running_unproven");
    lvm(1, 11, 12);
    running = linflight(LPROCESS(1));
    lst.Vm[1].Inflight = FALSE; /* only the queued one left */
    queued_only = linflight(LPROCESS(1));
    lvm(2, 0, 0);
    idle = linflight(LPROCESS(2));
    lm.retire_unproven = 1;
    unproven = linflight(LPROCESS(2));
    WCHECK(running && queued_only && !idle && unproven,
           "W7: running, queued-only and an unproven retirement are in flight; a healthy idle job is not "
           "(%d, %d, %d, %d)", running, queued_only, idle, unproven);
}

/* W8: a lost session, a faulted job and a broken VM. */
static void i3_inflight_lost_faulted_broken(void)
{
    BOOLEAN faulted, broken_contained, broken_legacy, lost;

    lbegin("i3_inflight_lost_faulted_broken");
    lvm(1, 0, 0);
    lvm(2, 0, 0);
    lvm_empty(3);
    ljobs[1].faulted = 1u;
    faulted = linflight(LPROCESS(1));
    lst.Vm[3].JobBroken = TRUE;
    broken_contained = linflight(LPROCESS(3));
    lst.LegacyGlobalLose = TRUE;
    broken_legacy = linflight(LPROCESS(3));
    lst.LegacyGlobalLose = FALSE;
    ljobs[1].faulted = 0u;
    lst.Vm[3].JobBroken = FALSE;
    lvm(1, 11, 0);
    lm.service_result = AGXW_G17_JOB_ERR_STATE; /* VM 1's job fails: the session is lost (after the off) */
    LRUN(lpoll(1));
    lost = linflight(LPROCESS(2)); /* VM 2's job is idle, but on a lost session */
    WCHECK(faulted && !broken_contained && broken_legacy && lost && lst.Lost != 0,
           "W8: a faulted job, a legacy broken VM (not contained idle), and any job on a lost session are in flight (%d, %d/%d, %d)",
           faulted, broken_contained, broken_legacy, lost);
}

/* W9: only the process's own VMs count; nothing for NULL or no session. */
static void i4_inflight_other_process(void)
{
    BOOLEAN mine, other, null_process, no_session;

    lbegin("i4_inflight_other_process");
    lvm(1, 11, 0);
    lvm(2, 0, 0);
    mine = linflight(LPROCESS(1));
    other = linflight(LPROCESS(2));
    null_process = linflight(NULL);
    lm.render_slot = NULL;
    no_session = linflight(LPROCESS(1));
    lm.render_slot = &lst;
    WCHECK(mine && !other && !null_process && !no_session,
           "W9: another process's running work does not count; a NULL process or no session is not in flight "
           "(%d, %d, %d, %d)", mine, other, null_process, no_session);
}

/* ---- M3's call (c): a walked TTBAT context goes to no other VM (W11, W12). */

/* CreateDevice for VM v of process LPROCESS(v), through the VM backend, then
 * SetRootPageTable with a distinct physical root for VM v (Item 50 H9). */
#define LVM_ROOT(v) (0x700000000ull + (uint64_t)(v) * 0x10000u)
#define LTTB(root, ctx) ((uint64_t)(root) | 1u | ((uint64_t)(ctx) << 48))

static int32_t lcreate(ULONG v)
{
    struct agxw_vm_description desc;
    int32_t r;

    memset(&desc, 0, sizeof(desc));
    desc.process_cookie = (uint64_t)(uintptr_t)LPROCESS(v);
    desc.pasid = v;
    ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
    r = AgxwG17rVmCreate(&lm.adapter, v, &desc);
    if (r == 0)
        (void)AgxwG17RenderSetRootLocked(&lm.adapter, v, LVM_ROOT(v));
    ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
    return r;
}

static void ldestroy(ULONG v)
{
    ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
    (void)AgxwG17rVmDestroy(&lm.adapter, v, NULL);
    ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
}

/* VM 1 created, its job opened by an accepted submit (11), retired, then the
 * device destroyed: its shared job parked on retained slot AGXW_VM_CONTEXT_COUNT. */
static uint32_t lwalked_then_destroyed(void)
{
    uint32_t ctx;

    (void)lcreate(1);
    ctx = lst.Vm[1].Context;
    (void)lsubmit(1, 11);
    lretire(1);
    ldestroy(1);
    return ctx;
}

/* The driver key's REG_DWORD (-1: never written). */
static long long lreg(const char *name)
{
    for (unsigned i = 0; i < lm.reg_count; i++)
        if (strcmp(lm.reg[i].name, name) == 0)
            return lm.reg[i].value;
    return -1;
}

static void lflush(void)
{
    (void)InterlockedExchange(&lst.JournalUrgent, 1);
    (void)InterlockedExchange(&lst.JournalDirty, 1);
    AgxwG17RenderFlushJournal(&lm.adapter);
}

/* Item 50 (lifts R1): every client VM shares TTBAT slot 5 across unlimited churn. */
static void c1_shared_slot_reused_across_churn(void)
{
    uint32_t walked, next;
    int ok = 1;

    lbegin("c1_shared_slot_reused_across_churn");
    walked = lwalked_then_destroyed();
    for (unsigned i = 0; i < 80u; i++) {
        if (lcreate(2) != 0 || lst.Vm[2].Context != walked)
            ok = 0;
        ldestroy(2);
    }
    (void)lcreate(2);
    next = lst.Vm[2].Context;
    WCHECK(ok && walked == 5u && next == 5u && lst.WalkedSlotsRetired == 0,
           "Item 50 (R1 lifted): slot 5 is reused across 80+ create/destroy cycles with zero retired slots "
           "(walked %u, next %u, retired %ld)", walked, next, (long)lst.WalkedSlotsRetired);
}

/* Item 50 (lifts R2): a walked shared job parked at DestroyDevice is handed off to VM 2. */
static void c2_handoff_of_walked_succeeds(void)
{
    uint32_t walked;
    NTSTATUS st;

    lbegin("c2_handoff_of_walked_succeeds");
    walked = lwalked_then_destroyed();
    lm.handoff_ready = 1;
    (void)lcreate(2);
    st = lsubmit(2, 12);
    lretire(2);
    WCHECK(st == STATUS_SUCCESS && walked == 5u && lst.Vm[2].Context == 5u &&
               lst.SharedJobOwner == 2u && lst.ActiveSlot == 2u && lst.HandOffSwitches == 1 &&
               lst.WalkedHandOffsRefused == 0 && lm.completed == 2u && lm.completed_fences[1] == 12u,
           "Item 50 (R2 lifted): VM 2 takes over the walked shared job on slot 5 and retires fence 12 "
           "(status 0x%x, switches %ld, refused %ld, completed %u)", (unsigned)st, (long)lst.HandOffSwitches,
           (long)lst.WalkedHandOffsRefused, lm.completed);
}

/* Item 50 counts: flush writes zero retired/refused and records AgxwHandOffSwitches. */
static void c3_item50_counts_written(void)
{
    long long retired, refused, switches;

    lbegin("c3_item50_counts_written");
    (void)lwalked_then_destroyed();
    lm.handoff_ready = 1;
    (void)lcreate(2);
    (void)lsubmit(2, 12);
    lretire(2);
    ldestroy(2);
    lflush();
    retired = lreg("AgxwWalkedSlotsRetired");
    refused = lreg("AgxwWalkedHandOffsRefused");
    switches = lreg("AgxwHandOffSwitches");
    WCHECK(retired == 0 && refused == 0 && switches == 1,
           "Item 50 counts: flush writes WalkedSlotsRetired=0, WalkedHandOffsRefused=0, HandOffSwitches=1 "
           "(%lld, %lld, %lld)", retired, refused, switches);
}

/* ---- Item 50 multi-VM per-submit hand-off (H1-H10) --------------------- */
#define HCHECK(cond, ...) do {                                                  \
        printf("%s ITEM50 %s: ", (cond) ? "PASS" : "FAIL", lcase);              \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) lfails++;                                                  \
    } while (0)

/* H1-H6: alternating per-submit hand-off between VM 1 (A) and VM 2 (B): A -> B -> A -> B. */
static void h1_alternating_multi_vm_handoff(void)
{
    NTSTATUS s1, s2, s3, s4;
    uint64_t empty_ttb, a_ttb, b_ttb;
    unsigned ev_before_b;

    lbegin("h1_alternating_multi_vm_handoff");
    lm.handoff_ready = 1;
    (void)lcreate(1);
    (void)lcreate(2);
    empty_ttb = LTTB(lst.EmptyRoot, 5u);
    a_ttb = LTTB(LVM_ROOT(1), 5u);
    b_ttb = LTTB(LVM_ROOT(2), 5u);
    s1 = lsubmit(1, 11);
    lretire(1);
    ev_before_b = lm.event_count;
    s2 = lsubmit(2, 12);
    /* Verify strict H1/H2/H5 order for A -> B switch:
     *   [0] TLBI_ASID(5) with TTBAT[5] == EmptyRoot (retract A)
     *   [1] HANDOFF(5) with TTBAT[5] == EmptyRoot (rebind while retracted)
     *   [2] TLBI_ASID(5) with TTBAT[5] == B (publish B)
     *   [3] SUBMIT(12) with TTBAT[5] == B */
    HCHECK(lm.event_count >= ev_before_b + 4u &&
               lm.events[ev_before_b + 0u].kind == LEV_TLBI_ASID &&
               lm.events[ev_before_b + 0u].ttb0 == empty_ttb &&
               lm.events[ev_before_b + 1u].kind == LEV_HANDOFF &&
               lm.events[ev_before_b + 1u].ttb0 == empty_ttb &&
               lm.events[ev_before_b + 2u].kind == LEV_TLBI_ASID &&
               lm.events[ev_before_b + 2u].ttb0 == b_ttb &&
               lm.events[ev_before_b + 3u].kind == LEV_SUBMIT &&
               lm.events[ev_before_b + 3u].ttb0 == b_ttb,
           "H1/H2/H5: A->B switch retracts to EmptyRoot + TLBI ASIDE1OS(5), rebinds while retracted, publishes B + "
           "TLBI ASIDE1OS(5), then submits (events %u..%u)", ev_before_b, lm.event_count);
    lretire(2);
    s3 = lsubmit(1, 13);
    lretire(1);
    s4 = lsubmit(2, 14);
    lretire(2);
    HCHECK(s1 == STATUS_SUCCESS && s2 == STATUS_SUCCESS && s3 == STATUS_SUCCESS && s4 == STATUS_SUCCESS &&
               lst.HandOffSwitches == 3 && lm.handoff_calls == 3u && lst.ActiveSlot == 2u &&
               lm_ttb0(5u) == b_ttb && lm.completed == 4u && lm.completed_fences[0] == 11u &&
               lm.completed_fences[1] == 12u && lm.completed_fences[2] == 13u &&
               lm.completed_fences[3] == 14u && lm.adapter.G17GpuOff == 0 && lm.all_tlbis == 0u,
           "H1-H6: alternating A->B->A->B submits retired 11..14 on shared slot 5 with 3 switches and ASID-only "
           "TLBIs (switches %ld, asid_tlbis %u, all_tlbis %u, completed %u, ttb0 0x%llx vs A 0x%llx B 0x%llx)",
           (long)lst.HandOffSwitches, lm.asid_tlbis, lm.all_tlbis, lm.completed,
           (unsigned long long)lm_ttb0(5u), (unsigned long long)a_ttb, (unsigned long long)b_ttb);
}

/* Global FIFO pending queue across two VMs: 11(A) running, 12(B), 13(A), 14(B) queued. */
static void h2_cross_vm_global_fifo(void)
{
    NTSTATUS s1, s2, s3, s4;
    uint64_t a_ttb, b_ttb;

    lbegin("h2_cross_vm_global_fifo");
    lm.handoff_ready = 1;
    (void)lcreate(1);
    (void)lcreate(2);
    a_ttb = LTTB(LVM_ROOT(1), 5u);
    b_ttb = LTTB(LVM_ROOT(2), 5u);
    s1 = lsubmit(1, 11);
    s2 = lsubmit(2, 12);
    s3 = lsubmit(1, 13);
    s4 = lsubmit(2, 14);
    HCHECK(s1 == STATUS_SUCCESS && s2 == STATUS_SUCCESS && s3 == STATUS_SUCCESS && s4 == STATUS_SUCCESS &&
               lst.InflightSlot == 1u && lst.PendingCount == 3u && lst.ActiveSlot == 1u && lm_ttb0(5u) == a_ttb,
           "FIFO: while 11(A) runs on slot 5, 12(B)/13(A)/14(B) queue globally without disturbing TTBAT[5] "
           "(inflight %lu, pending %u, active %lu)", (unsigned long)lst.InflightSlot, lst.PendingCount,
           (unsigned long)lst.ActiveSlot);
    lretire(1); /* retires 11, auto-hands off to B and publishes 12 */
    HCHECK(lst.InflightSlot == 2u && lst.ActiveSlot == 2u && lm_ttb0(5u) == b_ttb && lst.PendingCount == 2u,
           "FIFO: retiring 11(A) auto-hands off to B and publishes 12 (inflight %lu, active %lu, pending %u)",
           (unsigned long)lst.InflightSlot, (unsigned long)lst.ActiveSlot, lst.PendingCount);
    lretire(2); /* retires 12, auto-hands off to A and publishes 13 */
    HCHECK(lst.InflightSlot == 1u && lst.ActiveSlot == 1u && lm_ttb0(5u) == a_ttb && lst.PendingCount == 1u,
           "FIFO: retiring 12(B) auto-hands off to A and publishes 13 (inflight %lu, active %lu, pending %u)",
           (unsigned long)lst.InflightSlot, (unsigned long)lst.ActiveSlot, lst.PendingCount);
    lretire(1); /* retires 13, auto-hands off to B and publishes 14 */
    HCHECK(lst.InflightSlot == 2u && lst.ActiveSlot == 2u && lm_ttb0(5u) == b_ttb && lst.PendingCount == 0u,
           "FIFO: retiring 13(A) auto-hands off to B and publishes 14 (inflight %lu, active %lu, pending %u)",
           (unsigned long)lst.InflightSlot, (unsigned long)lst.ActiveSlot, lst.PendingCount);
    lretire(2); /* retires 14 */
    HCHECK(lst.InflightSlot == 0u && lst.HandOffSwitches == 3 && lm.completed == 4u &&
               lm.completed_fences[0] == 11u && lm.completed_fences[1] == 12u &&
               lm.completed_fences[2] == 13u && lm.completed_fences[3] == 14u,
           "FIFO: fences retired in strict submission order 11,12,13,14 with 3 hand-offs (switches %ld, completed %u)",
           (long)lst.HandOffSwitches, lm.completed);
}

/* H9: SetRoot on non-current VM B while VM A is running leaves TTBAT[5] on A,
 * and publishes B's new root on B's next submit hand-off. */
static void h3_h9_setroot_non_current_vm(void)
{
    const uint64_t b_new_root = 0x790000000ull;
    NTSTATUS sr, s2;

    lbegin("h3_h9_setroot_non_current_vm");
    lm.handoff_ready = 1;
    (void)lcreate(1);
    (void)lcreate(2);
    (void)lsubmit(1, 11);
    ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
    sr = AgxwG17RenderSetRootLocked(&lm.adapter, 2u, b_new_root);
    ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
    HCHECK(sr == STATUS_SUCCESS && lst.Vm[2].Root == b_new_root && lst.ActiveSlot == 1u &&
               lm_ttb0(5u) == LTTB(LVM_ROOT(1), 5u),
           "H9: SetRoot on non-current VM B during A's run updates B's recorded root without touching TTBAT[5] "
           "(status 0x%x, TTBAT[5] 0x%llx)", (unsigned)sr, (unsigned long long)lm_ttb0(5u));
    lretire(1);
    s2 = lsubmit(2, 12);
    HCHECK(s2 == STATUS_SUCCESS && lst.ActiveSlot == 2u && lm_ttb0(5u) == LTTB(b_new_root, 5u),
           "H9: VM B's next submit hand-off publishes B's new root into TTBAT[5] (status 0x%x, TTBAT[5] 0x%llx)",
           (unsigned)s2, (unsigned long long)lm_ttb0(5u));
    lretire(2);
}

/* H10 (active idle): DestroyDevice of active idle VM 1 retracts TTBAT[5] to
 * EmptyRoot + TLBI ASIDE1OS(5) and parks SharedJob so VM 2 can take over. */
static void h4_h10_destroy_active_idle_retracts(void)
{
    unsigned tlbis_before;
    NTSTATUS s2;

    lbegin("h4_h10_destroy_active_idle_retracts");
    lm.handoff_ready = 1;
    (void)lcreate(1);
    (void)lcreate(2);
    (void)lsubmit(1, 11);
    lretire(1);
    tlbis_before = lm.asid_tlbis;
    ldestroy(1);
    HCHECK(lst.ActiveSlot == 0u && lst.ActiveRoot == 0u && lm_ttb0(5u) == LTTB(lst.EmptyRoot, 5u) &&
               lm.asid_tlbis > tlbis_before && lst.SharedJobOwner == 0u &&
               lst.Vm[AGXW_VM_CONTEXT_COUNT].Job == lst.SharedJob && lst.Lost == 0,
           "H10: destroying active idle VM 1 retracts TTBAT[5] to EmptyRoot + TLBI ASIDE1OS(5) and parks SharedJob "
           "(active %lu, TTBAT[5] 0x%llx, tlbis %u -> %u)", (unsigned long)lst.ActiveSlot,
           (unsigned long long)lm_ttb0(5u), tlbis_before, lm.asid_tlbis);
    s2 = lsubmit(2, 12);
    lretire(2);
    HCHECK(s2 == STATUS_SUCCESS && lst.ActiveSlot == 2u && lm_ttb0(5u) == LTTB(LVM_ROOT(2), 5u) &&
               lm.completed == 2u,
           "H10: after VM 1's destroy, VM 2 hands off the parked SharedJob and retires fence 12 (0x%x)",
           (unsigned)s2);
}

/* H10 (non-current idle): DestroyDevice of non-current VM 2 leaves running VM 1 untouched. */
static void h5_h10_destroy_non_current_leaves_active(void)
{
    lbegin("h5_h10_destroy_non_current_leaves_active");
    lm.handoff_ready = 1;
    (void)lcreate(1);
    (void)lcreate(2);
    (void)lsubmit(1, 11);
    ldestroy(2);
    HCHECK(!lst.Vm[2].Assigned && lst.ActiveSlot == 1u && lst.InflightSlot == 1u &&
               lm_ttb0(5u) == LTTB(LVM_ROOT(1), 5u) && lst.Lost == 0,
           "H10: destroying idle non-current VM 2 leaves active running VM 1 and TTBAT[5] untouched");
    lretire(1);
    HCHECK(lm.completed == 1u && lm.completed_fences[0] == 11u && lst.Lost == 0,
           "H10: VM 1's running fence 11 retires cleanly after VM 2's destroy");
}

/* H10 (active busy): DestroyDevice of a VM whose job never goes idle confirms GPU off (H8). */
static void h6_h10_destroy_busy_gpu_off(void)
{
    lbegin("h6_h10_destroy_busy_gpu_off");
    lm.handoff_ready = 1;
    (void)lcreate(1);
    (void)lsubmit(1, 11);
    LRUN(ldestroy(1));
    lsafe_end("Item 50 H10 busy destroy", 0u, 11u);
}

/* H8: hardware TTBAT publish failure during queued cross-VM hand-off confirms GPU off. */
static void h7_handoff_publish_failure_gpu_off(void)
{
    lbegin("h7_handoff_publish_failure_gpu_off");
    lst.LegacyGlobalLose = TRUE;
    lm.handoff_ready = 1;
    (void)lcreate(1);
    (void)lcreate(2);
    (void)lsubmit(1, 11);
    (void)lsubmit(2, 12);
    lm.handoff_result = AGXW_G17_JOB_ERR_MAPPING; /* queued B's handoff fails during drain */
    lm.service_result = AGXW_G17_JOB_SERVICE_RETIRED;
    lm.service_tag = 11u;
    LRUN(lpoll(1));
    HCHECK(lm.completed == 1u && lm.completed_fences[0] == 11u,
           "H8: retired fence 11 is still completed before reporting faulted queued fence 12 (%u completed)",
           lm.completed);
    lsafe_end("Item 50 H8 queued handoff fail", 0u, 12u);
}

/* ---- Item 17: counts in their own REG_DWORDs (FAILURE-MODES-boot2-fence.md C1-C5). */
#define KCHECK(cond, ...) do {                                                  \
        printf("%s COUNTS %s: ", (cond) ? "PASS" : "FAIL", lcase);              \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) lfails++;                                                  \
    } while (0)

/* C1-C4: every count the end-of-boot read needs, at the journal's flush, from
 * the adapter's and the session's own counters. */
static void k1_counts_written(void)
{
    AGXW_DEVICE device = {LPROCESS(1)};
    AGXW_CONTEXT context = {0x101u, &device};
    NTSTATUS binds;
    static const struct { const char *name; long long want; } want[] = {
        {"AgxwRefusedFenceSeen", 5}, {"AgxwRefusedFenceCompleted", 3}, {"AgxwRefusedFenceCovered", 1},
        {"AgxwRefusedFenceLateSilenced", 1}, {"AgxwRefusedFenceOverflow", 0}, {"AgxwSubmitOutOfOrder", 2},
        {"AgxwNoProducerRefused", 9}, {"AgxwBindsDroppedRefused", 1}};
    unsigned ok = 0;

    lbegin("k1_counts_written");
    lvm(1, 0, 0);
    lm.adapter.RefusedFenceSeen = 5;
    lm.adapter.RefusedFenceCompleted = 3;
    lm.adapter.RefusedFenceCovered = 1;
    lm.adapter.RefusedFenceLateSilenced = 1;
    lm.adapter.SubmitOutOfOrder = 2;
    _Static_assert(AGXW_UNIFIED_NP_KINDS == 4, "the no-producer kinds k1 sums");
    lm.adapter.J813NoProducerRefused[0] = 3;
    lm.adapter.J813NoProducerRefused[1] = 2;
    lm.adapter.J813NoProducerRefused[2] = 3;
    lm.adapter.J813NoProducerRefused[3] = 1; /* the total: 9 */
    lm.drops_marked = LPROCESS(1);
    ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
    binds = AgxwG17RenderBindsDroppedLocked(&lm.adapter, &context, 1u, 11u);
    ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
    lflush();
    for (unsigned i = 0; i < RTL_NUMBER_OF(want); i++) {
        long long got = lreg(want[i].name);
        KCHECK(got == want[i].want, "the flush writes %s = %lld (%lld)", want[i].name, want[i].want, got);
        ok += got == want[i].want;
    }
    KCHECK(binds == STATUS_INVALID_DEVICE_STATE, "C3: the binds-dropped refusal counted is the real one (0x%x)",
           (unsigned)binds);
}

/* C5: written at every journal write, the later values replacing the earlier. */
static void k2_counts_follow(void)
{
    long long first, second;

    lbegin("k2_counts_follow");
    lm.adapter.RefusedFenceCompleted = 1;
    lflush();
    first = lreg("AgxwRefusedFenceCompleted");
    lm.adapter.RefusedFenceCompleted = 4;
    lflush();
    second = lreg("AgxwRefusedFenceCompleted");
    KCHECK(first == 1 && second == 4, "C5: each journal write writes the counts again (%lld, then %lld)", first,
           second);
}

/* ---- Item 18: device and process churn sampled in the journal (FAILURE-MODES-boot2-fence.md J1-J6). */
#define JCHECK(cond, ...) do {                                                  \
        printf("%s JOURNAL %s: ", (cond) ? "PASS" : "FAIL", lcase);             \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) lfails++;                                                  \
    } while (0)

/* Entries of (ddi, reason[, status]) still in the real ring (its last 64). */
static unsigned lring(USHORT Ddi, USHORT Reason, int AnyStatus, LONG Status)
{
    unsigned n = 0, live = lst.Journal.total < AGXW_G17_DDI_JOURNAL_ENTRIES ? lst.Journal.total
                                                                           : AGXW_G17_DDI_JOURNAL_ENTRIES;

    for (unsigned i = 0; i < live; i++) {
        const struct agxw_g17_ddi_entry *e = &lst.Journal.entries[i];
        n += e->ddi == Ddi && e->reason == Reason && (AnyStatus || e->status == Status);
    }
    return n;
}

/* dwm's restart loop: a process, its device, the device destroyed (no submit). */
static void lchurn(unsigned Cycles)
{
    for (unsigned i = 0; i < Cycles; i++) {
        struct agxw_vm_description desc;
        memset(&desc, 0, sizeof(desc));
        desc.process_cookie = (uint64_t)(uintptr_t)LPROCESS(3);
        desc.pasid = 3u;
        AgxwG17RenderJournal(&lm.adapter, AGXW_G17_DDI_CREATE_PROCESS, AGXW_G17_REASON_RESERVATION,
                             STATUS_PENDING, 0u, 0x1000000u);
        AgxwG17RenderJournal(&lm.adapter, AGXW_G17_DDI_CREATE_PROCESS, AGXW_G17_REASON_OK, STATUS_SUCCESS, 0u,
                             0x1000000u);
        ExAcquirePushLockExclusive(&lm.adapter.DeviceLock);
        (void)AgxwG17rVmCreate(&lm.adapter, 3u, &desc);
        ExReleasePushLockExclusive(&lm.adapter.DeviceLock);
        ldestroy(3);
    }
}

/* J1: churn around one rare record; the rare record survives. */
static void j1_churn_sampled(void)
{
    unsigned rare, cdev, ddev, cproc, pend;

    lbegin("j1_churn_sampled");
    lchurn(50u);
    AgxwG17RenderJournal(&lm.adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_FENCE_REFUSED,
                         AGXW_REFUSED_FENCE_JOURNAL_QUEUED, 1u, 0x0b0000000cull);
    lchurn(50u);
    rare = lring(AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_FENCE_REFUSED, 1, 0);
    cdev = lring(AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_OK, 1, 0);
    ddev = lring(AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_OK, 1, 0);
    cproc = lring(AGXW_G17_DDI_CREATE_PROCESS, AGXW_G17_REASON_OK, 1, 0);
    pend = lring(AGXW_G17_DDI_CREATE_PROCESS, AGXW_G17_REASON_RESERVATION, 0, STATUS_PENDING);
    JCHECK(rare == 1u && lst.Journal.total <= AGXW_G17_DDI_JOURNAL_ENTRIES + 16u,
           "J1: after 100 churn cycles the rare SUBMIT record is still in the ring (%u; %u entries written in all)",
           rare, lst.Journal.total);
    JCHECK(cdev <= 18u && ddev <= 18u && cproc <= 18u && pend <= 18u,
           "J1: each churn kind keeps at most its first 16, then 32 and 64 (CREATE_DEVICE %u, DESTROY_DEVICE %u, "
           "CREATE_PROCESS %u, PENDING %u)", cdev, ddev, cproc, pend);
}

/* J2: a rare record of the same DDI after the churn is never sampled. */
static void j2_rare_same_ddi_kept(void)
{
    unsigned range;

    lbegin("j2_rare_same_ddi_kept");
    lchurn(40u);
    AgxwG17RenderJournal(&lm.adapter, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_CONTEXT_RANGE,
                         STATUS_INSUFFICIENT_RESOURCES, AGXW_G17R_WHERE(3u, 0u, 0u), 0xffffull);
    lchurn(40u);
    range = lring(AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_CONTEXT_RANGE, 1, 0);
    JCHECK(range == 1u, "J2: a CREATE_DEVICE CONTEXT_RANGE failure after 40 devices is kept in the ring (%u)",
           range);
}

/* J3: the journalled churn entry carries its kind's running total. */
static void j3_running_total(void)
{
    int found = 0;

    lbegin("j3_running_total");
    lchurn(32u);
    for (unsigned i = 0; i < AGXW_G17_DDI_JOURNAL_ENTRIES && i < lst.Journal.total; i++) {
        const struct agxw_g17_ddi_entry *e = &lst.Journal.entries[i];
        if (e->ddi == AGXW_G17_DDI_CREATE_DEVICE && e->reason == AGXW_G17_REASON_OK && (e->where >> 16) == 32u &&
            (e->where & 0xffffu) == AGXW_G17R_WHERE(3u, e->where >> 8 & 0xffu, 0u))
            found = 1;
    }
    JCHECK(found, "J3: the 32nd CREATE_DEVICE entry carries 32 in where bits 16-31, its vm and context kept");
}

/* J5: other DDIs are not sampled. */
static void j4_other_ddis_unsampled(void)
{
    unsigned submits;

    lbegin("j4_other_ddis_unsampled");
    for (unsigned i = 0; i < 40u; i++)
        AgxwG17RenderJournal(&lm.adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_OK, STATUS_SUCCESS, i, i);
    submits = lring(AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_OK, 1, 0);
    JCHECK(submits == 40u, "J5: 40 SUBMIT / OK records are all journalled (%u)", submits);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
#ifdef HARNESS_LACKS_AgxwG17rHaltLocked
    printf("LOST NOTE: this tree has no AgxwG17rHaltLocked\n");
#endif
    l1_open_lost();
    l2_publish_census_lost();
    l2b_publish_job_faulted();
    l3_service_fault();
    l3b_firmware_crash();
    l4_pending_publish_lost();
    l5_tdr();
    l6_idle_fault();
    l7_destroy_busy();
    l8_destroy_no_record();
    l9_page_table_changed();
    l10_update_dropped();
    l11_firmware_stuck();
    l12_power_stuck();
    l13_never_started();
    l14_halt_twice();
    l15_above_passive();
    t1_reset_stops_before_success();
    t2_nested_reset_gpu_on();
    t3_nested_reset_after_fault();
    t4_reset_never_started();
    t5_reset_firmware_stuck();
    t6_reset_lift_off();
    t7_stop_above_dispatch_no_lock();
    t8_off_success_above_dispatch();
    t9_unified_success_above_dispatch();
    o1_refused_open_keeps_written_trace();
    o2_refused_open_not_scheduled();
    o3_only_refusal_persisted();
    w1_walked_published();
    w2_walked_queued();
    w3_refused_not_walked();
    w4_walked_sticky();
    w5_walked_overflow();
    w6_walked_none();
    i1_inflight_retained();
    i2_inflight_queued_running_unproven();
    i3_inflight_lost_faulted_broken();
    i4_inflight_other_process();
    c1_shared_slot_reused_across_churn();
    c2_handoff_of_walked_succeeds();
    c3_item50_counts_written();
    h1_alternating_multi_vm_handoff();
    h2_cross_vm_global_fifo();
    h3_h9_setroot_non_current_vm();
    h4_h10_destroy_active_idle_retracts();
    h5_h10_destroy_non_current_leaves_active();
    h6_h10_destroy_busy_gpu_off();
    h7_handoff_publish_failure_gpu_off();
    k1_counts_written();
    k2_counts_follow();
    j1_churn_sampled();
    j2_rare_same_ddi_kept();
    j3_running_total();
    j4_other_ddis_unsampled();
    printf("LOST END failures=%u\n", lfails);
    return 0;
}

#endif /* BOOT2_LOST_CASES */

/* ------------------------------------------------------------------------ */
/* The fence program's boot 2 cases: F1 (FAILURE-MODES-boot2-fence.md R1-R8).
 * fence-cases.c includes this part before its main, so its helpers are in
 * scope; the real code is Submit.c's and Completion.c's (run.py fence()).
 * Output: "PASS|FAIL F1 <case>: ...". */
#if defined(BOOT2_FENCE_CASES)

#define RCHECK(cond, ...) do {                                                  \
        printf("%s F1 %s: ", (cond) ? "PASS" : "FAIL", fcase);                  \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) ffails++;                                                  \
    } while (0)

/* The fence never reached the GPU (the model's G17 stand-in did not take it). */
static BOOLEAN rnot_run(UINT Fence)
{
    unsigned i = fm_find(Fence);
    return i == FM_FENCES || fm.f[i].kind != FM_GPU;
}
/* QueryCurrentFence's answer never reaches a GPU fence still running. */
static BOOLEAN rqcf_honest(UINT Qcf, UINT *Running)
{
    for (unsigned i = 0; i < fm.nf; i++)
        if (fm.f[i].kind == FM_GPU && !fm.f[i].done && !fm_newer(fm.f[i].fence, Qcf)) {
            *Running = fm.f[i].fence;
            return FALSE;
        }
    return TRUE;
}

/* R1: 11 accepted, 13 refused (predecessor 11), then 12 enters. */
static void r1_older_entry_after_refused(void)
{
    NTSTATUS s12;
    UINT qcf, running = 0u;
    ULONGLONG detail = 0u;

    fbegin("r1_older_entry_after_refused", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    (void)fsubmit(13u, FM_REFUSE);
    s12 = fsubmit(12u, FM_ACCEPT);
    RCHECK(s12 == STATUS_INVALID_PARAMETER && rnot_run(12u),
           "R1: 12, entering after the newer 13, is refused before anything runs (0x%08x, ran %d)", (unsigned)s12,
           !rnot_run(12u));
    (void)fcomplete(11u, TRUE);
    qcf = fqcf();
    RCHECK(rqcf_honest(qcf, &running),
           "R1: after 11 completes QueryCurrentFence (%u) never answers a fence still running (%u)", qcf, running);
    RCHECK(FA.SubmitOutOfOrder == 1 &&
               fjournal(AGXW_G17_DDI_SUBMIT, AGXW_REFUSED_FENCE_JOURNAL_OUT_OF_ORDER, &detail) >= 0 &&
               detail == (((ULONGLONG)13u << 32) | 12u),
           "R8: counted (%d) and journalled: SUBMIT FENCE_REFUSED OUT_OF_ORDER, newest 13, fence 12 (0x%llx)",
           FA.SubmitOutOfOrder, (unsigned long long)detail);
    RCHECK(qcf == 13u && (UINT)FA.LastCompletedFence == 13u,
           "R5: 13 counts once 11 is reported, and 12 is covered with it (QueryCurrentFence %u, notion %u)", qcf,
           (UINT)FA.LastCompletedFence);
    fend();
}

/* R2, the executor's case (b): Y's DDI for 13 enters, X's whole DDI for 12
 * runs on another CPU, then Y answers its refusal. */
static void r2_two_ddis_at_once(void)
{
    DXGKARG_SUBMITCOMMANDVIRTUAL y;
    LONG64 ypred;
    NTSTATUS s12, s13;
    UINT qcf, running = 0u;

    fbegin("r2_two_ddis_at_once", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    fpacket(&y, 13u);
    ypred = AgxwCompletionNoteSubmitFence(&FA, 13u);           /* Y: its DDI's first step */
    s12 = fsubmit(12u, FM_ACCEPT);                              /* X: the whole DDI */
    s13 = AgxwSubmitVirtualAnswer(&FA, &y, ypred, STATUS_INVALID_PARAMETER); /* Y: its refusal */
    fm_note(13u, FM_REFUSED);
    RCHECK(s12 == STATUS_INVALID_PARAMETER && rnot_run(12u) && s13 == STATUS_INVALID_PARAMETER,
           "R2: X's 12, entering while Y's newer 13 is inside its DDI, is refused before anything runs (0x%08x, "
           "ran %d)", (unsigned)s12, !rnot_run(12u));
    (void)fcomplete(11u, TRUE);
    qcf = fqcf();
    RCHECK(rqcf_honest(qcf, &running),
           "R2: after 11 completes QueryCurrentFence (%u) never answers a fence still running (%u)", qcf, running);
    fend();
}

/* R2b: the legacy DDI's paging 13 enters first, then the virtual DDI's 12. */
static void r3_legacy_then_virtual(void)
{
    NTSTATUS s12;

    fbegin("r3_legacy_then_virtual", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    fpaging(13u);
    s12 = fsubmit(12u, FM_ACCEPT);
    RCHECK(s12 == STATUS_INVALID_PARAMETER && rnot_run(12u),
           "R2b: the virtual DDI's 12, entering after the legacy DDI's newer 13, is refused (0x%08x, ran %d)",
           (unsigned)s12, !rnot_run(12u));
    fend();
}

/* R3 (a guard): a flagged resubmission of an older fence is admitted. */
static void r4_resubmission_admitted(void)
{
    NTSTATUS s;

    fbegin("r4_resubmission_admitted", 10u);
    (void)fsubmit(11u, FM_ACCEPT);
    (void)fsubmit(12u, FM_ACCEPT);
    (void)fcomplete(11u, TRUE);
    s = fresubmit(12u, FM_ACCEPT);
    RCHECK(s == STATUS_SUCCESS && FA.SubmitOutOfOrder == 0,
           "R3: a flagged resubmission at or below the newest is admitted as before (0x%08x, out of order %d)",
           (unsigned)s, FA.SubmitOutOfOrder);
}

/* R6: the legacy DDI cannot refuse an out-of-order entry: counted, journalled. */
static void r5_legacy_out_of_order(void)
{
    ULONGLONG detail = 0u;

    fbegin("r5_legacy_out_of_order", 10u);
    (void)fsubmit(13u, FM_ACCEPT);
    fpaging(12u);
    RCHECK(FA.SubmitOutOfOrder == 1 &&
               fjournal(AGXW_G17_DDI_SUBMIT, AGXW_REFUSED_FENCE_JOURNAL_OUT_OF_ORDER, &detail) >= 0 &&
               detail == (((ULONGLONG)13u << 32) | 12u),
           "R6: the legacy DDI's 12 after 13 is counted (%d) and journalled (0x%llx); it cannot be refused",
           FA.SubmitOutOfOrder, (unsigned long long)detail);
    fend();
}

/* R7 (a guard): the first fence, and the wrap. */
static void r6_first_and_wrap(void)
{
    NTSTATUS a, b, c;

    fbegin("r6_first_and_wrap", 0xfffffffdu);
    a = fsubmit(0xfffffffeu, FM_ACCEPT);
    b = fsubmit(0xffffffffu, FM_ACCEPT);
    c = fsubmit(0u, FM_ACCEPT);
    RCHECK(a == STATUS_SUCCESS && b == STATUS_SUCCESS && c == STATUS_SUCCESS && FA.SubmitOutOfOrder == 0,
           "R7: the first fence and the fences across the wrap are admitted (0x%08x 0x%08x 0x%08x, %d)",
           (unsigned)a, (unsigned)b, (unsigned)c, FA.SubmitOutOfOrder);
}

static void boot2_fence_cases(void)
{
    r1_older_entry_after_refused();
    r2_two_ddis_at_once();
    r3_legacy_then_virtual();
    r4_resubmission_admitted();
    r5_legacy_out_of_order();
    r6_first_and_wrap();
}

#endif /* BOOT2_FENCE_CASES */
