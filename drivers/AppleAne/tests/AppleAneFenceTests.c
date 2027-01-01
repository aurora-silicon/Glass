/* SPDX-License-Identifier: MIT */
/* See run-host-tests.sh: the functions under test come from AppleAneMcdm.c.
 * They run against a model of the Windows scheduler, which refuses what Windows
 * answers with bug check 0x119: a fence that it did not wait for. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRUE 1
#define FALSE 0
#define CONST const
#define VOID void
#define _In_
#define _In_opt_
#define _Out_
#define _Inout_
#define NT_SUCCESS(s) ((s) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_WAIT_0 0
#define STATUS_WAIT_1 1
#define STATUS_UNSUCCESSFUL (-1)
#define STATUS_INVALID_PARAMETER (-2)
#define IO_NO_INCREMENT 0
#define ANE_MCDM_WORK_RING_SIZE 64u
#define ANE_SUBMIT_MAGIC 0x414e4553u
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define InterlockedExchange(p, v) (*(p) = (v))
#define InterlockedIncrement(p) (++*(p))
#define InterlockedCompareExchange(p, n, o) (*(p))
#define KeSetEvent(e, i, w) ((void)((e)->signaled = 1))
#define PsTerminateSystemThread(s) ((void)(s))
#define KeWaitForMultipleObjects(n, o, ...) wait_multiple((n), (o))
typedef int32_t NTSTATUS, LONG;
typedef uint32_t UINT, ULONG;
typedef unsigned char BOOLEAN;
typedef int KIRQL, KSPIN_LOCK;
typedef struct { int signaled; int manual; } KEVENT;
typedef void *PVOID, *HANDLE, *ANE_HW_HANDLE;
typedef struct { UINT Magic, ProgramHandle, ProcedureId, RepeatCount; } ANE_SUBMIT_EXEC_REQ;
typedef struct { UINT NodeOrdinal, FenceId; BOOLEAN HasExecReq; ANE_SUBMIT_EXEC_REQ ExecReq; } ANE_MCDM_WORK_ITEM;
enum { DXGK_INTERRUPT_DMA_COMPLETED = 1, DXGK_INTERRUPT_DMA_PREEMPTED };
typedef struct {
    int InterruptType;
    struct { UINT SubmissionFenceId, NodeOrdinal, EngineOrdinal; } DmaCompleted;
    struct { UINT PreemptionFenceId, NodeOrdinal, EngineOrdinal, LastCompletedFenceId; } DmaPreempted;
} DXGKARGCB_NOTIFY_INTERRUPT_DATA;
typedef struct {
    HANDLE DeviceHandle;
    void (*DxgkCbNotifyInterrupt)(HANDLE, DXGKARGCB_NOTIFY_INTERRUPT_DATA *);
    BOOLEAN (*DxgkCbQueueDpc)(HANDLE);
    NTSTATUS (*DxgkCbSynchronizeExecution)(HANDLE, BOOLEAN (*)(PVOID), PVOID, ULONG, BOOLEAN *);
} DXGKRNL_INTERFACE;
typedef struct {
    DXGKRNL_INTERFACE DxgkInterface;
    BOOLEAN Started, Stopping, HasInterrupt;
    ANE_HW_HANDLE Hw;
    LONG FencesSubmitted, FencesCompleted, LastSubmittedFence, LastCompletedFence;
    KSPIN_LOCK WorkLock, NotifyLock;
    KEVENT WorkEvent, StopEvent;
    ANE_MCDM_WORK_ITEM WorkRing[ANE_MCDM_WORK_RING_SIZE];
    ULONG WorkHead, WorkTail;
    BOOLEAN WorkRunning, WorkAborted, PreemptPending;
    UINT PreemptFenceId, PreemptNode;
} ANE_MCDM_ADAPTER;
typedef struct { ANE_MCDM_ADAPTER *Adapter; DXGKARGCB_NOTIFY_INTERRUPT_DATA Data; } ANE_SYNC_NOTIFY_CTX;
typedef struct { UINT PreemptionFenceId, NodeOrdinal; } DXGKARG_PREEMPTCOMMAND;
typedef struct { UINT CurrentFence; } DXGKARG_QUERYCURRENTFENCE;
typedef struct { UINT LastAbortedFenceId; } DXGKARG_RESETENGINE;

static ANE_MCDM_ADAPTER A;
static const char *Case;
static int Failed;
static void fail(const char *what, UINT id)
{
    printf("FAIL %s: %s (fence %u)\n", Case, what, id);
    Failed = 1;
}
static void KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *old)
{
    if (*l) { printf("FAIL %s: a lock is taken twice\n", Case); exit(1); }
    *l = 1; *old = 0;
}
static void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL old) { (void)old; *l = 0; }

/* The scheduler: fences it waits for, in order, and one preemption. */
static UINT Wait[64], NWait, NextFence, Preempt, LastDone, Completed, Preempted, Ran;
static int WorkerTurns, UseEvents;
static void (*During)(UINT run);

static NTSTATUS AneDdiQueryCurrentFence(_In_ CONST HANDLE hAdapter,
                                        _Inout_ DXGKARG_QUERYCURRENTFENCE *pCurrentFence);

static UINT query_fence(void)
{
    DXGKARG_QUERYCURRENTFENCE q = { 0 };
    (void)AneDdiQueryCurrentFence(&A, &q);
    return q.CurrentFence;
}

static void notify(HANDLE h, DXGKARGCB_NOTIFY_INTERRUPT_DATA *d)
{
    (void)h;
    if (!A.Started || A.Stopping) {
        fail("notification while stopped", (UINT)d->InterruptType);
        return;
    }
    if (d->InterruptType == DXGK_INTERRUPT_DMA_COMPLETED) {
        UINT id = d->DmaCompleted.SubmissionFenceId;
        if (!NWait || Wait[0] != id) { fail("invalid fence ID, Windows stops with 0x119", id); return; }
        memmove(Wait, Wait + 1, --NWait * sizeof(Wait[0]));
        LastDone = id; ++Completed;
        if (query_fence() != id)
            fail("current fence lags behind completion", query_fence());
    } else {
        if (!Preempt || d->DmaPreempted.PreemptionFenceId != Preempt)
            fail("a preemption nobody waits for", d->DmaPreempted.PreemptionFenceId);
        if (d->DmaPreempted.LastCompletedFenceId != LastDone)
            fail("wrong last completed fence", d->DmaPreempted.LastCompletedFenceId);
        Preempt = 0; NWait = 0; ++Preempted;
        if (query_fence() != LastDone)
            fail("current fence disagrees with preemption", query_fence());
    }
}
static BOOLEAN queue_dpc(HANDLE h)
{
    (void)h;
    if (query_fence() != LastDone)
        fail("current fence lags in DPC", query_fence());
    return TRUE;
}
static NTSTATUS sync_exec(HANDLE h, BOOLEAN (*fn)(PVOID), PVOID ctx, ULONG m, BOOLEAN *ret)
{
    (void)h; (void)m; *ret = fn(ctx); return STATUS_SUCCESS;
}
static NTSTATUS wait_multiple(ULONG n, PVOID *objs)
{
    if (UseEvents) {
        for (ULONG i = 0; i < n; ++i) {
            KEVENT *e = (KEVENT *)objs[i];
            if (e->signaled) {
                if (!e->manual) e->signaled = 0;
                return (NTSTATUS)i;
            }
        }
        return STATUS_WAIT_0;
    }
    return WorkerTurns-- > 0 ? STATUS_WAIT_1 : STATUS_WAIT_0;
}
static NTSTATUS AneHwExecuteExisting(ANE_HW_HANDLE hw, UINT p, UINT q, UINT n)
{
    (void)hw; (void)p; (void)q; (void)n;
    if (A.WorkLock) fail("the engine runs under WorkLock", 0);
    ++Ran;
    if (During) During(Ran);
    return STATUS_SUCCESS;
}

#include "fence.inc"

static UINT submit(void)
{
    ANE_SUBMIT_EXEC_REQ r = { ANE_SUBMIT_MAGIC, 1, 0, 256 };
    UINT id = ++NextFence;
    Wait[NWait++] = id;
    AneMcdmQueueWork(&A, 0, id, &r);
    return id;
}
static void preempt(void)
{
    DXGKARG_PREEMPTCOMMAND c = { ++NextFence, 0 };
    Preempt = c.PreemptionFenceId;
    (void)AneDdiPreemptCommand(&A, &c);
}
static void reset_engine(void)
{
    DXGKARG_RESETENGINE r = { 0 };
    UINT want = NWait ? Wait[NWait - 1] : LastDone;
    (void)AneDdiResetEngine(&A, &r);
    if (r.LastAbortedFenceId != want) fail("wrong last aborted fence", r.LastAbortedFenceId);
    LastDone = want; NWait = 0; Preempt = 0;
    if (query_fence() != LastDone) fail("current fence behind engine reset", query_fence());
}
static void reset_timeout(void)
{
    UINT want = NWait ? Wait[NWait - 1] : LastDone;
    (void)AneDdiResetFromTimeout(&A);
    LastDone = want; NWait = 0; Preempt = 0;
    if (query_fence() != LastDone) fail("current fence behind adapter reset", query_fence());
}
static void begin_stop(void)
{
    AneMcdmBeginStop(&A);
    KeSetEvent(&A.StopEvent, IO_NO_INCREMENT, FALSE);
}
static void worker(void) { WorkerTurns = 1; AneMcdmWorkerThread(&A); }
static void begin_at(const char *name, int irq, UINT startFence)
{
    memset(&A, 0, sizeof(A));
    A.Started = TRUE; A.HasInterrupt = (BOOLEAN)irq; A.Hw = &A;
    A.StopEvent.manual = 1;
    A.DxgkInterface = (DXGKRNL_INTERFACE){ &A, notify, queue_dpc, irq ? sync_exec : NULL };
    NWait = Preempt = LastDone = Completed = Preempted = Ran = 0;
    NextFence = startFence;
    During = NULL; UseEvents = 0; Case = name;
}
static void begin(const char *name, int irq) { begin_at(name, irq, 0); }
static void end(UINT completed, UINT preempted, UINT ran)
{
    if (Completed != completed || Preempted != preempted || Ran != ran || NWait || Preempt) {
        printf("FAIL %s: completed %u/%u, preempted %u/%u, ran %u/%u, still waiting %u%s\n", Case, Completed,
               completed, Preempted, preempted, Ran, ran, NWait, Preempt ? ", preemption without an answer" : "");
        Failed = 1;
    }
    if (A.WorkRunning || A.WorkAborted || A.PreemptPending || A.WorkLock || A.NotifyLock)
        fail("state left behind", 0);
}

static void at1_preempt(UINT n) { if (n == 1) preempt(); }
static void at1_reset(UINT n) { if (n == 1) reset_engine(); }
static void at1_reset_submit(UINT n) { if (n == 1) { reset_engine(); submit(); } }
static void at1_preempt_reset(UINT n) { if (n == 1) { preempt(); reset_engine(); } }
static void at2_reset_preempt(UINT n) { if (n == 2) { reset_engine(); submit(); preempt(); } }
static void at2_reset_twice(UINT n) { if (n == 2) { reset_engine(); reset_engine(); } }
static void at2_reset_submit_reset(UINT n) { if (n == 2) { reset_engine(); submit(); reset_engine(); } }
static void at2_reset_submit_preempt_reset(UINT n) { if (n == 2) { reset_engine(); submit(); preempt(); reset_engine(); } }
static void at3_reset_preempt(UINT n) { if (n == 3) { reset_engine(); submit(); preempt(); } }
static void at1_timeout(UINT n) { if (n == 1) reset_timeout(); }
static void at2_timeout_preempt(UINT n) { if (n == 2) { reset_timeout(); submit(); preempt(); } }
static void at1_preempt_timeout(UINT n) { if (n == 1) { preempt(); reset_timeout(); } }
static void at1_stop(UINT n) { if (n == 1) { preempt(); begin_stop(); NWait = Preempt = 0; } }
static void at1_stop_direct(UINT n) { if (n == 1) { begin_stop(); NWait = Preempt = 0; } }

int main(void)
{
    for (int irq = 0; irq < 2; ++irq) {
        begin("three jobs", irq); submit(); submit(); submit(); worker(); end(3, 0, 3);
        begin("preemption while idle", irq); submit(); worker(); preempt(); end(1, 1, 1);
        begin("preemption before the first job runs", irq); submit(); submit(); preempt(); worker(); end(0, 1, 0);
        /* The live update of 2027-01-01: Windows takes the engine back in the middle of a burst. */
        begin("preemption in a running job", irq); submit(); submit(); During = at1_preempt; worker();
        During = NULL; submit(); submit(); worker(); end(3, 1, 3);
        begin("engine reset in a running job", irq); submit(); submit(); During = at1_reset; worker(); end(0, 0, 1);
        begin("new job right after a reset", irq); submit(); During = at1_reset_submit; worker(); end(1, 0, 2);
        begin("reset instead of a preemption", irq); submit(); submit(); submit(); During = at1_preempt_reset; worker();
        During = NULL; submit(); worker(); end(1, 0, 2);
        begin("idle reset after acknowledged preemption", irq); submit(); submit(); submit(); During = at1_preempt; worker(); reset_engine(); end(1, 1, 1);
        begin("idle reset after idle preemption", irq); submit(); worker(); submit(); submit(); preempt(); reset_engine(); end(1, 1, 1);
        begin("preemption after a reset", irq); submit(); worker(); submit(); During = at2_reset_preempt; worker(); end(1, 1, 2);
        begin("second reset while aborted work returns", irq); submit(); worker(); submit(); During = at2_reset_twice; worker(); end(1, 0, 2);
        begin("second reset with new submit while aborted work returns", irq); submit(); worker(); submit(); During = at2_reset_submit_reset; worker(); end(1, 0, 2);
        begin("preemption and second reset while aborted work returns", irq); submit(); worker(); submit(); During = at2_reset_submit_preempt_reset; worker(); end(1, 1, 2);
        begin("adapter reset in a running job", irq); submit(); During = at1_timeout; worker(); end(0, 0, 1);
        begin("preemption after an adapter reset", irq); submit(); worker(); submit(); submit(); During = at2_timeout_preempt; worker(); end(1, 1, 2);
        begin("adapter reset instead of a preemption", irq); submit(); submit(); submit(); During = at1_preempt_timeout; worker();
        During = NULL; submit(); worker(); end(1, 0, 2);
        begin_at("wrap through UINT_MAX on reset and preempt", irq, 0xFFFFFFFDu);
        submit(); submit(); worker(); submit(); submit(); During = at3_reset_preempt; worker(); end(2, 1, 3);
        begin_at("wrap through UINT_MAX on idle preempt then reset", irq, 0xFFFFFFFEu);
        submit(); worker(); submit(); submit(); preempt(); reset_engine(); end(1, 1, 1);
        begin_at("wrap through UINT_MAX on pending preempt then reset", irq, 0xFFFFFFFEu);
        submit(); submit(); submit(); During = at1_preempt_reset; worker(); end(0, 0, 1);
        begin("stop in a running job", irq); submit(); submit(); During = at1_stop; worker(); end(0, 0, 1);
        begin("direct stop in a running job", irq); submit(); submit(); During = at1_stop_direct; worker(); end(0, 0, 1);
        begin("preemption after stop", irq); submit(); worker(); begin_stop();
        {
            DXGKARG_PREEMPTCOMMAND c = { ++NextFence, 0 };
            (void)AneDdiPreemptCommand(&A, &c);
        }
        end(1, 0, 1);
        begin("both events signaled on stop", irq); submit();
        A.Stopping = TRUE; A.Started = FALSE; KeSetEvent(&A.StopEvent, IO_NO_INCREMENT, FALSE);
        NWait = 0; UseEvents = 1; AneMcdmWorkerThread(&A);
        if (Ran || A.WorkTail != 0) fail("worker dequeued after StopEvent", A.WorkTail);
        end(0, 0, 0);
        begin("late submit after stop", irq); begin_stop();
        {
            ANE_SUBMIT_EXEC_REQ r = { ANE_SUBMIT_MAGIC, 1, 0, 256 };
            AneMcdmQueueWork(&A, 0, ++NextFence, &r);
        }
        if (A.WorkHead != A.WorkTail || A.WorkEvent.signaled) fail("submit accepted after stop", A.WorkHead);
        end(0, 0, 0);
    }
    puts(Failed ? "AppleAne fences: FAILED" : "AppleAne fences: all tests passed");
    return Failed;
}
