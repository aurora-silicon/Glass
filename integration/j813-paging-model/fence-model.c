/* SPDX-License-Identifier: MIT
 *
 * The fence program's stand-in for dxgkrnl and for the rest of the driver
 * (FAILURE-MODES-178-fence.md). What it models:
 *
 * - dxgkrnl's scheduler. DxgkCbSynchronizeExecution runs the routine at
 *   MODEL_DIRQL. DxgkCbNotifyInterrupt is accepted only there. A DMA_COMPLETED
 *   or DMA_PAGE_FAULTED is accepted only for a fence a submit DDI accepted
 *   and newer than the last one reported; anything else is the 0x119 the
 *   real scheduler raises (F4, F5). A DMA_PREEMPTED's LastCompletedFenceId is
 *   kept (F17).
 * - Where LastCompletedFence may change. Its value at every entry into
 *   DxgkCbSynchronizeExecution must equal its value at the previous exit, so
 *   any write outside the boundary is seen (F8); it must never go backwards.
 * - The GPU. A virtual submit the inner path accepts is in flight until the
 *   case completes it through the real AgxwCompletionNotifySchedulerEx (as the
 *   G17 ring does).
 * - The submit path below the real DDI and the real
 *   AgxwSubmitCommandVirtualAdmitted: AgxwSubmitCommandVirtualInner condensed
 *   to its G17 path, over the real AgxwSubmitArgumentsValidate, the real
 *   adapter gate (AgxwSubmitAdapterAdmitsLocked), the real AgxwSubmitG17Locked
 *   and, inside the G17 render submit, the real AgxwUnifiedNoProducerRefuse
 *   (J813.c). G17Render.c's own checks are stood in for: fm.exit makes one of
 *   them refuse with that function's journal reason and status.
 * - The legacy FIFO. DxgkDdiSubmitCommand's paging fence is queued there and
 *   delivered by the real AgxwLegacyNotificationTry, held behind an older GPU
 *   fence as AgxwG17RenderHoldsFence holds it.
 * - The DDI journal: every entry, with the IRQL it was written at (F9).
 * - The try-lock. fm.sync_busy makes ExTryToAcquireFastMutex fail (F10).
 */
KIRQL model_irql = PASSIVE_LEVEL;

#define FM_FENCES 256u
#define FM_JOURNAL 256u
enum fm_kind { FM_NONE = 0, FM_GPU = 1, FM_CPU = 2, FM_HELD = 3, FM_REFUSED = 4 };
/* FM_REFUSE: the lift is off (the no-producer refusal); FM_OTHER: an inner
 * exit that skipped the tail's STATUS_INVALID_PARAMETER (F16). */
enum fm_outcome { FM_ACCEPT = 0, FM_REFUSE = 1, FM_OTHER = 2 };
/* G17Render.c's checks the model stands in for. */
enum fm_exit { FX_NONE = 0, FX_CONTEXT, FX_MARKED, FX_VM, FX_PRIVATE, FX_DMA, FX_LOST };
static struct {
    /* Every fence a submit DDI saw, and what became of it. */
    struct { UINT fence; enum fm_kind kind; BOOLEAN done; } f[FM_FENCES];
    unsigned nf;
    enum fm_outcome outcome;           /* what the inner path answers the next virtual submit */
    enum fm_exit exit;
    unsigned first_draw_passes;
    BOOLEAN gate_closed, preempt_closed, held_alloc_fail, held_enqueue_fail, sync_busy, tdr_closed;
    /* The legacy FIFO. */
    uint64_t fifo[64];
    unsigned fifo_head, fifo_count;
    /* dxgkrnl. */
    UINT os_last;                      /* the newest fence reported completed or faulted */
    BOOLEAN os_reported_any;
    UINT reports[64];
    unsigned nreports;
    UINT preempt_lcf;
    BOOLEAN preempted;
    unsigned bad_reports;              /* 0x119: a report of a fence not accepted, refused, or not newer */
    char bad_what[160];
    /* The boundary. */
    LONG lcf_exit;
    unsigned outside_writes, backwards, dirql_violations, syncs;
    char violation[160];
    /* The deferred timer and the journal. */
    unsigned armed;
    struct { USHORT ddi, reason; LONG status; ULONG where; ULONGLONG detail; } j[FM_JOURNAL];
    unsigned nj;
    LONG64 qpc;
    ULONGLONG elapsed;
    unsigned heap_blocked, heap_waits;
    BOOLEAN stop_on_wait, preempt_on_wait;
} fm;

static unsigned fm_find(UINT fence)
{
    for (unsigned i = 0; i < fm.nf; i++)
        if (fm.f[i].fence == fence)
            return i;
    return FM_FENCES;
}
static void fm_note(UINT fence, enum fm_kind kind)
{
    unsigned i = fm_find(fence);

    if (i == FM_FENCES && fm.nf < FM_FENCES) {
        i = fm.nf++;
        fm.f[i].fence = fence;
    }
    if (i != FM_FENCES) {
        fm.f[i].kind = kind;
        fm.f[i].done = FALSE;
    }
}
static BOOLEAN fm_newer(UINT a, UINT b) { return (LONG)(a - b) > 0; }

/* ---- the kernel ---- */
VOID KeAcquireSpinLock(KSPIN_LOCK *Lock, KIRQL *OldIrql)
{
    (void)Lock;
    if (model_irql > DISPATCH_LEVEL) {
        fm.dirql_violations++;
        snprintf(fm.violation, sizeof(fm.violation), "a spin lock taken at IRQL %u", model_irql);
    }
    *OldIrql = model_irql;
    model_irql = DISPATCH_LEVEL;
}
VOID KeReleaseSpinLock(KSPIN_LOCK *Lock, KIRQL OldIrql) { (void)Lock; model_irql = OldIrql; }
BOOLEAN ExTryToAcquireFastMutex(FAST_MUTEX *Mutex)
{
    if (fm.sync_busy || Mutex->Owned)
        return FALSE;
    Mutex->Owned = 1;
    return TRUE;
}
VOID ExReleaseFastMutex(FAST_MUTEX *Mutex) { Mutex->Owned = 0; }
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *Frequency)
{
    LARGE_INTEGER v;

    (void)Frequency;
    v.QuadPart = ++fm.qpc;
    return v;
}
BOOLEAN KeSetTimer(KTIMER *Timer, LARGE_INTEGER DueTime, KDPC *Dpc)
{
    (void)Timer;
    (void)DueTime;
    (void)Dpc;
    fm.armed++;
    return FALSE;
}

/* ---- dxgkrnl ---- */
static NTSTATUS fm_synchronize(HANDLE DeviceHandle, PKSYNCHRONIZE_ROUTINE Routine, PVOID Context,
                               ULONG MessageNumber, PBOOLEAN ReturnValue);
static VOID fm_notify(HANDLE DeviceHandle, DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data);
static AGXW_ADAPTER *fm_adapter;

static NTSTATUS fm_synchronize(HANDLE DeviceHandle, PKSYNCHRONIZE_ROUTINE Routine, PVOID Context,
                               ULONG MessageNumber, PBOOLEAN ReturnValue)
{
    KIRQL old = model_irql;
    LONG entry = fm_adapter->LastCompletedFence;

    (void)DeviceHandle;
    (void)MessageNumber;
    fm.syncs++;
    if (entry != fm.lcf_exit) {
        fm.outside_writes++;
        snprintf(fm.violation, sizeof(fm.violation),
                 "LastCompletedFence %u written outside the boundary (it was %u at the last exit)",
                 (UINT)entry, (UINT)fm.lcf_exit);
    }
    model_irql = MODEL_DIRQL;
    *ReturnValue = Routine(Context);
    model_irql = old;
    if (fm_newer((UINT)fm.lcf_exit, (UINT)fm_adapter->LastCompletedFence)) {
        fm.backwards++;
        snprintf(fm.violation, sizeof(fm.violation), "LastCompletedFence went back from %u to %u",
                 (UINT)fm.lcf_exit, (UINT)fm_adapter->LastCompletedFence);
    }
    fm.lcf_exit = fm_adapter->LastCompletedFence;
    return STATUS_SUCCESS;
}

static void fm_report(UINT fence, const char *what)
{
    unsigned i = fm_find(fence);

    if (i == FM_FENCES || fm.f[i].kind == FM_REFUSED || fm.f[i].kind == FM_NONE ||
        (fm.os_reported_any && !fm_newer(fence, fm.os_last))) {
        fm.bad_reports++;
        snprintf(fm.bad_what, sizeof(fm.bad_what), "%s for fence %u (%s; last reported %u)", what, fence,
                 i == FM_FENCES ? "never submitted" : fm.f[i].kind == FM_REFUSED ? "refused" : "not newer",
                 fm.os_last);
        return;
    }
    fm.f[i].done = TRUE;
    fm.os_last = fence;
    fm.os_reported_any = TRUE;
    if (fm.nreports < 64u)
        fm.reports[fm.nreports++] = fence;
}

static VOID fm_notify(HANDLE DeviceHandle, DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data)
{
    (void)DeviceHandle;
    if (model_irql != MODEL_DIRQL) {
        fm.dirql_violations++;
        snprintf(fm.violation, sizeof(fm.violation), "DxgkCbNotifyInterrupt called at IRQL %u", model_irql);
    }
    switch (Data->InterruptType) {
    case DXGK_INTERRUPT_DMA_COMPLETED:
        fm_report(Data->DmaCompleted.SubmissionFenceId, "DMA_COMPLETED");
        break;
    case DXGK_INTERRUPT_DMA_PAGE_FAULTED:
        fm_report(Data->DmaPageFaulted.FaultedFenceId, "DMA_PAGE_FAULTED");
        break;
    case DXGK_INTERRUPT_DMA_PREEMPTED:
        fm.preempt_lcf = Data->DmaPreempted.LastCompletedFenceId;
        fm.preempted = TRUE;
        break;
    default:
        fm.bad_reports++;
        snprintf(fm.bad_what, sizeof(fm.bad_what), "interrupt type %d", (int)Data->InterruptType);
        break;
    }
}

/* ---- the rest of the driver ---- */
BOOLEAN AgxwUsesAgx3Backend(const AGXW_ADAPTER *Adapter) { (void)Adapter; return TRUE; }
BOOLEAN AgxwDiagnosticsCountersEnabled(const AGXW_ADAPTER *Adapter) { (void)Adapter; return FALSE; }
BOOLEAN AgxwTdrSubmitAdmissionOpen(PAGXW_ADAPTER Adapter) { (void)Adapter; return !fm.tdr_closed; }
BOOLEAN AgxwG17RenderWorkOutstanding(PAGXW_ADAPTER Adapter)
{
    (void)Adapter;
    for (unsigned i = 0; i < fm.nf; i++)
        if ((fm.f[i].kind == FM_GPU || fm.f[i].kind == FM_HELD) && !fm.f[i].done)
            return TRUE;
    return FALSE;
}
BOOLEAN AgxwG17IrqRingHasPending(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }
BOOLEAN AgxwG17IrqActive(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }
BOOLEAN AgxwG17RenderNeedsFastPoll(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }
VOID AgxwG17RenderJournal(PAGXW_ADAPTER Adapter, USHORT Ddi, USHORT Reason, LONG Status, ULONG Where,
                          ULONGLONG Detail)
{
    (void)Adapter;
    if (model_irql > DISPATCH_LEVEL) {
        fm.dirql_violations++;
        snprintf(fm.violation, sizeof(fm.violation), "the DDI journal written at IRQL %u", model_irql);
    }
    if (fm.nj < FM_JOURNAL) {
        fm.j[fm.nj].ddi = Ddi;
        fm.j[fm.nj].reason = Reason;
        fm.j[fm.nj].status = Status;
        fm.j[fm.nj].where = Where;
        fm.j[fm.nj].detail = Detail;
        fm.nj++;
    }
}
VOID AgxwG17RenderJournalPresentDrainRefused(PAGXW_ADAPTER Adapter, ULONG Flags, ULONG Fence)
{
    (void)Adapter;
    (void)Flags;
    (void)Fence;
}
BOOLEAN AgxwSubmitDrainGateAcquire(PAGXW_ADAPTER Adapter) { (void)Adapter; return !fm.gate_closed; }
VOID AgxwSubmitDrainGateRelease(PAGXW_ADAPTER Adapter) { (void)Adapter; }
BOOLEAN AgxwSubmitPreemptAdmissionAcquire(PAGXW_ADAPTER Adapter, ULONG *Epoch)
{
    (void)Adapter;
    *Epoch = 1u;
    return !fm.preempt_closed;
}
VOID AgxwSubmitPreemptAdmissionRelease(PAGXW_ADAPTER Adapter) { (void)Adapter; }
static VOID AgxwSubmitPreemptAdmissionReleaseNoWake(PAGXW_ADAPTER Adapter) { (void)Adapter; }
BOOLEAN AgxwSubmitPreemptAdmissionIsClosed(PAGXW_ADAPTER Adapter) { (void)Adapter; return fm.preempt_closed; }

/* Submit.c's preempt-held record (its own private type). */
typedef struct _AGXW_PREEMPT_HELD_SUBMIT {
    LIST_ENTRY AdapterLink;
    DXGKARG_SUBMITCOMMANDVIRTUAL Submit;
    ULONG AdmissionEpoch;
} AGXW_PREEMPT_HELD_SUBMIT, *PAGXW_PREEMPT_HELD_SUBMIT;
static AGXW_PREEMPT_HELD_SUBMIT fm_held;
static PAGXW_PREEMPT_HELD_SUBMIT AgxwSubmitPreemptHeldAllocate(PAGXW_ADAPTER Adapter,
                                                               const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
                                                               ULONG AdmissionEpoch)
{
    (void)Adapter;
    if (fm.held_alloc_fail)
        return NULL;
    fm_held.Submit = *Submit;
    fm_held.AdmissionEpoch = AdmissionEpoch;
    return &fm_held;
}
static BOOLEAN AgxwSubmitPreemptHeldEnqueue(PAGXW_ADAPTER Adapter, PAGXW_PREEMPT_HELD_SUBMIT Record)
{
    (void)Adapter;
    if (fm.held_enqueue_fail)
        return FALSE;
    fm_note(Record->Submit.SubmissionFenceId, FM_HELD);
    return TRUE;
}
static VOID AgxwSubmitPreemptHeldFree(PAGXW_PREEMPT_HELD_SUBMIT Record) { (void)Record; }

/* AgxwSubmitCommandVirtualAdmitted's G14 ordering path (not taken on G17). */
typedef struct _AGXW_FENCE_DEPENDENCY_SUBMIT { int Unused; } AGXW_FENCE_DEPENDENCY_SUBMIT,
    *PAGXW_FENCE_DEPENDENCY_SUBMIT;
static BOOLEAN AgxwSubmitIsOrderedPacket(const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit) { (void)Submit; return FALSE; }
static NTSTATUS AgxwSubmitFenceDependencyResolveContext(PAGXW_ADAPTER Adapter,
                                                        const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
                                                        PAGXW_CONTEXT *Context)
{
    (void)Adapter;
    (void)Submit;
    *Context = NULL;
    return STATUS_NOT_SUPPORTED;
}
static BOOLEAN AgxwSubmitFenceDependencyClaimFast(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context)
{
    (void)Adapter;
    (void)Context;
    return FALSE;
}
static PAGXW_FENCE_DEPENDENCY_SUBMIT AgxwSubmitFenceDependencyAllocate(PAGXW_CONTEXT Context,
                                                                       const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
                                                                       ULONG AdmissionEpoch)
{
    (void)Context;
    (void)Submit;
    (void)AdmissionEpoch;
    return NULL;
}
static BOOLEAN AgxwSubmitFenceDependencyEnqueue(PAGXW_ADAPTER Adapter, PAGXW_FENCE_DEPENDENCY_SUBMIT Record,
                                                BOOLEAN AtContextHead, BOOLEAN ReleaseActive
#ifdef AGXW_SUBMIT_HEAP_WAIT_BUDGET_100NS
                                                , BOOLEAN Wake
#endif
                                                )
{
    (void)Adapter;
    (void)Record;
    (void)AtContextHead;
    (void)ReleaseActive;
    return FALSE;
}
static VOID AgxwSubmitFenceDependencyFree(PAGXW_FENCE_DEPENDENCY_SUBMIT Record) { (void)Record; }
static unsigned fm_flip_wakes;
VOID AgxwQueueDisplayFlipWorker(PAGXW_ADAPTER Adapter) { (void)Adapter; fm_flip_wakes++; }
static int AgxwSubmitFenceDependencyEvaluate(PAGXW_ADAPTER Adapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{
    (void)Adapter;
    (void)Submit;
    return AGXW_SUBMIT_FENCE_READY;
}
static VOID AgxwSubmitFenceDependencyReleaseActive(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context)
{
    (void)Adapter;
    (void)Context;
}
BOOLEAN AgxwCompletionKickFenceDependencies(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }

/* The J813 profile, the unified owner, and G17Render.c's side of AgxwSubmitG17Locked. */
static struct agxw_hardware_profile fm_profile = { .id = AGXW_PROFILE_J813 };
static AGXW_CONTEXT fm_context = { .ContextId = 7u };
const struct agxw_hardware_profile *AgxwHardwareProfile(PAGXW_ADAPTER Adapter) { (void)Adapter; return &fm_profile; }
BOOLEAN AgxwIsUnifiedOwner(const AGXW_ADAPTER *Adapter) { (void)Adapter; return TRUE; }
BOOLEAN AgxwG17RenderFirstDrawPassFirst(PAGXW_ADAPTER Adapter) { (void)Adapter; return fm.first_draw_passes++ == 0u; }
VOID AgxwG17RenderJournalVersionRefused(PAGXW_ADAPTER Adapter, LONG Status, ULONG Site, ULONG Version)
{
    AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRIVATE_DATA, Status, Site, Version);
}
NTSTATUS AgxwG17RenderResolveContextLocked(PAGXW_ADAPTER Adapter, HANDLE hContext, PAGXW_CONTEXT *Context,
                                           uint32_t *VmId)
{
    (void)Adapter;
    (void)hContext;
    if (fm.exit == FX_CONTEXT)
        return STATUS_INVALID_HANDLE;
    *Context = &fm_context;
    *VmId = 1u;
    return STATUS_SUCCESS;
}
/* G17Render.c:2390-2416: a process whose binds were dropped is refused, journalled. */
NTSTATUS AgxwG17RenderBindsDroppedLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context, uint32_t VmId,
                                         UINT SubmissionFenceId)
{
    (void)Context;
    (void)SubmissionFenceId;
    if (fm.exit != FX_MARKED)
        return STATUS_SUCCESS;
    AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_BINDS_DROPPED, 1, VmId, 0u);
    return STATUS_INVALID_DEVICE_STATE;
}
BOOLEAN AgxwG17RenderVmWalkLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint32_t *Context,
                                  uint64_t *TtbatPhysical)
{
    (void)Adapter;
    (void)VmId;
    if (fm.exit == FX_VM)
        return FALSE;
    *Context = 5u;
    *TtbatPhysical = 0x10000u;
    return TRUE;
}
int agxw_profile_is_unified(const struct agxw_hardware_profile *profile)
{
    return profile != NULL && profile->id != AGXW_PROFILE_G14;
}
int agxw_profile_submit_private_validate(const struct agxw_hardware_profile *profile,
                                         const struct agxw_submit_private *submit, uint32_t blob_size)
{
    (void)profile;
    (void)submit;
    (void)blob_size;
    return fm.exit == FX_PRIVATE ? -1 : 0;
}
int agxw_dma_fetch_command_profile(const struct agxw_hardware_profile *profile,
                                   const struct agxw_dma_copy_source *source, uint64_t gpu_va,
                                   uint32_t declared_size, void *cmdbuf_out, size_t cmdbuf_capacity,
                                   struct agxw_dma_header *header_out, uint64_t *failure_va)
{
    (void)profile;
    (void)source;
    (void)declared_size;
    if (fm.exit == FX_DMA) {
        *failure_va = gpu_va;
        return AGXW_DMA_COPY_ERR_TRANSLATION;
    }
    memset(cmdbuf_out, 0, cmdbuf_capacity);
    header_out->cmdbuf_size = (uint32_t)(cmdbuf_capacity < 64u ? cmdbuf_capacity : 64u);
    return AGXW_DMA_COPY_OK;
}
/* Submit.c's DMA readers, only named by AgxwSubmitG17Locked here. */
static int AgxwSubmitG17Read64(void *Context, uint64_t PhysicalAddress, uint64_t *Value)
{
    (void)Context;
    (void)PhysicalAddress;
    *Value = 0u;
    return -1;
}
static int AgxwSubmitReadPhysical(void *Context, uint64_t PhysicalAddress, void *Destination, size_t Size)
{
    (void)Context;
    (void)PhysicalAddress;
    (void)Destination;
    (void)Size;
    return -1;
}
/* Copied from J813.c by run.py. */
NTSTATUS AgxwUnifiedNoProducerRefuse(PAGXW_ADAPTER Adapter, const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                  const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                  UINT SubmissionFenceId);
/* G17Render.c:2063-2098: the no-producer refusal first (2086), then the lost
 * session; accepted work is in flight on the GPU. */
NTSTATUS AgxwG17RenderSubmitLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context, uint32_t VmId,
                                   const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                   const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                   UINT SubmissionFenceId, BOOLEAN *ArmPoll
#if defined(HARNESS_SUBMIT_WAKE_TA) && HARNESS_SUBMIT_WAKE_TA
                                   , BOOLEAN *WakeTaWatch
#endif
                                   )
{
    NTSTATUS status;

    (void)Context;
#if defined(HARNESS_SUBMIT_WAKE_TA) && HARNESS_SUBMIT_WAKE_TA
    if (WakeTaWatch != NULL) *WakeTaWatch = FALSE;
#endif
    *ArmPoll = FALSE;
    status = AgxwUnifiedNoProducerRefuse(Adapter, Cmdbuf, CmdbufSize, Private, PrivateBytes, SubmissionFenceId);
    if (!NT_SUCCESS(status))
        return status;
    if (fm.exit == FX_LOST) {
        AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_LOST, STATUS_DEVICE_HARDWARE_ERROR,
                             VmId, SubmissionFenceId);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    fm_note(SubmissionFenceId, FM_GPU);
    *ArmPoll = TRUE;
    return STATUS_SUCCESS;
}
VOID AgxwG17ProbeSyncMessageLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; }
VOID AgxwG17DiagNoteSync(ULONG Stage) { (void)Stage; }
BOOLEAN AgxwG17RenderHasLiveShadowSlabs(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }
NTSTATUS AgxwBeginAllocationShadowCopyEpochLocked(PAGXW_ADAPTER Adapter, uint64_t *EpochOut)
{ (void)Adapter; if (EpochOut != NULL) *EpochOut = 1u; return STATUS_SUCCESS; }
NTSTATUS AgxwEndAllocationShadowCopyEpochLocked(PAGXW_ADAPTER Adapter, uint64_t Epoch)
{ (void)Adapter; (void)Epoch; return STATUS_SUCCESS; }
NTSTATUS AgxwFlushShadowCopyInQueueLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; return STATUS_SUCCESS; }
VOID AgxwDiscardShadowCopyInQueueLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; }
NTSTATUS AgxwSyncNonPrimaryShadowRangeForGpuLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t GpuVa, uint64_t Length)
{ (void)Adapter; (void)VmId; (void)GpuVa; (void)Length; return STATUS_SUCCESS; }
NTSTATUS AgxwVideoNodeSubmitLegacy(PAGXW_ADAPTER Adapter, CONST DXGKARG_SUBMITCOMMAND *Submit)
{ (void)Adapter; (void)Submit; return STATUS_INVALID_PARAMETER; }
NTSTATUS AgxwVideoNodeSubmitVirtual(PAGXW_ADAPTER Adapter, CONST DXGKARG_SUBMITCOMMANDVIRTUAL *Submit)
{ (void)Adapter; (void)Submit; return STATUS_INVALID_PARAMETER; }
UINT AgxwVideoNodeQueryCurrentFence(PAGXW_ADAPTER Adapter, UINT NodeOrdinal)
{ (void)Adapter; (void)NodeOrdinal; return 0u; }

#ifdef AGXW_SUBMIT_HEAP_WAIT_BUDGET_100NS
/* Advance virtual time by the requested relative wait, never wall time. */
#define min(a, b) ((a) < (b) ? (a) : (b))
enum { Executive, KernelMode };
static ULONGLONG KeQueryInterruptTime(void) { return fm.elapsed; }
static VOID AgxwSubmitDiagDdiFinish(
    PAGXW_ADAPTER Adapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *Submit,
    uint32_t VmId, uint32_t OwnerPid, uint64_t PlanVa,
    LONG Stage, NTSTATUS Status)
{
    (void)Adapter; (void)Submit; (void)VmId; (void)OwnerPid;
    (void)PlanVa; (void)Stage; (void)Status;
}
static NTSTATUS KeWaitForSingleObject(LONG *event, int reason, int mode,
                                      BOOLEAN alertable, LARGE_INTEGER *delay)
{
    if (event != &fm_adapter->PriorEventRetirementEvent || delay->QuadPart >= 0)
        abort();
    fm.elapsed += (ULONGLONG)-delay->QuadPart;
    fm.heap_waits++;
    if (fm.stop_on_wait)
        fm_adapter->SubmitStopping = TRUE;
    if (fm.preempt_on_wait)
        fm.preempt_closed = TRUE;
    return STATUS_TIMEOUT;
}
#endif

/* The real AgxwSubmitCommandVirtualInner condensed to its G17 path: the
 * argument checks, the adapter gate (a poisoned adapter; the stop gate) under
 * DeviceLock, AgxwSubmitG17Locked, and the tail, which answers
 * STATUS_INVALID_PARAMETER for every failure. The scheduler and present
 * packets ahead of it always answer STATUS_SUCCESS and are not modelled. */
static NTSTATUS AgxwSubmitCommandVirtualInner(CONST HANDLE hAdapter, CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand
#if defined(HARNESS_NONBLOCKING_SHADOW_GATE) && HARNESS_NONBLOCKING_SHADOW_GATE
                                              , BOOLEAN NonBlockingShadowGate
#endif
#ifdef AGXW_SUBMIT_HEAP_WAIT_BUDGET_100NS
                                              , BOOLEAN AllowTrim, AGXW_VM_HEAP_RELIEF *Relief
#endif
                                              )
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    uint8_t cmdbuf[256];
    uint32_t vm_id = UINT32_MAX;
    BOOLEAN arm_poll = FALSE;
#if defined(HARNESS_SUBMIT_WAKE_TA) && HARNESS_SUBMIT_WAKE_TA
    BOOLEAN wake_ta = FALSE;
#endif
    NTSTATUS status;

#if defined(HARNESS_NONBLOCKING_SHADOW_GATE) && HARNESS_NONBLOCKING_SHADOW_GATE
    (void)NonBlockingShadowGate;
#endif
#ifdef AGXW_SUBMIT_HEAP_WAIT_BUDGET_100NS
    if (fm.heap_blocked != 0u) {
        fm.heap_blocked--;
        *Relief = AgxwVmHeapWaitForRetirement;
        return STATUS_WORKING_SET_QUOTA;
    }
#endif
    if (fm.outcome == FM_OTHER)
        return STATUS_NOT_SUPPORTED;
    if (!NT_SUCCESS(AgxwSubmitArgumentsValidate(adapter, pSubmitCommand)))
        return STATUS_INVALID_PARAMETER;
    status = AgxwSubmitAdapterAdmitsLocked(adapter);
    if (NT_SUCCESS(status))
#if defined(HARNESS_SUBMIT_WAKE_TA) && HARNESS_SUBMIT_WAKE_TA
        status = AgxwSubmitG17Locked(adapter, pSubmitCommand, cmdbuf, sizeof(cmdbuf), &vm_id, &arm_poll, &wake_ta);
#else
        status = AgxwSubmitG17Locked(adapter, pSubmitCommand, cmdbuf, sizeof(cmdbuf), &vm_id, &arm_poll);
#endif
    return NT_SUCCESS(status) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

/* DxgkDdiSubmitCommand's helpers. */
static BOOLEAN AgxwCddLegacySubmitValid(PAGXW_ADAPTER Adapter, CONST DXGKARG_SUBMITCOMMAND *Submit)
{
    (void)Adapter;
    (void)Submit;
    return TRUE;
}
static BOOLEAN fm_enqueue(PAGXW_ADAPTER Adapter, UINT Fence, BOOLEAN Fault, BOOLEAN Paging)
{
    if (fm.fifo_count >= 64u)
        return FALSE;
    fm.fifo[(fm.fifo_head + fm.fifo_count) % 64u] = agxw_scheduler_notification_pack(Fence, Fault, Paging);
    fm.fifo_count++;
    Adapter->LegacySchedulerCount = fm.fifo_count;
    fm_note(Fence, FM_CPU);
    return TRUE;
}
BOOLEAN AgxwCompletionEnqueueImmediateFence(PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault)
{
    return fm_enqueue(Adapter, SubmissionFenceId, Fault, FALSE);
}
BOOLEAN AgxwCompletionEnqueuePagingFence(PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault)
{
    return fm_enqueue(Adapter, SubmissionFenceId, Fault, TRUE);
}
NTSTATUS AgxwCompletionDrainApplicationRing(PAGXW_ADAPTER Adapter) { (void)Adapter; return STATUS_SUCCESS; }

/* Copied from Completion.c by run.py; declared here for the FIFO drain. */
static NTSTATUS AgxwLegacyNotificationTry(PAGXW_ADAPTER Adapter, uint64_t Packed);

/* AgxwCompletionRetryLegacyNotification: the FIFO in order, through the real
 * AgxwLegacyNotificationTry, a CPU-completed fence held behind an older GPU
 * fence still in flight (AgxwG17RenderHoldsFence). */
BOOLEAN AgxwCompletionRetryLegacyNotification(PAGXW_ADAPTER Adapter)
{
    while (fm.fifo_count != 0u) {
        uint64_t packed = fm.fifo[fm.fifo_head];
        UINT fence = (UINT)(uint32_t)packed;
        BOOLEAN held = FALSE;

        for (unsigned i = 0; i < fm.nf; i++)
            if ((fm.f[i].kind == FM_GPU || fm.f[i].kind == FM_HELD) && !fm.f[i].done &&
                fm_newer(fence, fm.f[i].fence))
                held = TRUE;
        if (held || !NT_SUCCESS(AgxwLegacyNotificationTry(Adapter, packed)))
            break;
        fm.fifo_head = (fm.fifo_head + 1u) % 64u;
        fm.fifo_count--;
        Adapter->LegacySchedulerCount = fm.fifo_count;
    }
    return fm.fifo_count != 0u;
}
