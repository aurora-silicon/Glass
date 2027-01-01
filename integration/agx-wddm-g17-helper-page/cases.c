/* SPDX-License-Identifier: MIT
 * The model around the driver's functions (gen-functions.c) and one case for
 * each failure of FAILURE-MODES.md. */
#include "model.h"

static struct {
    AGXW_G17R_STATE st;
    struct _AGXW_ADAPTER adapter;
    struct model_boot boot;
    struct agxw_g17_job job;
    AGXW_G17R_PENDING_SUBMIT queue[AGXW_G17R_PENDING_GLOBAL];
    AGXW_PROCESS process[4];
    /* One three-level table per process, in 16 KiB pages. */
    _Alignas(16384) uint64_t root[4][2048];
    uint64_t mid[4][2048], leaf[4][2048], spare[2048];
    AGXW_PAGE_TABLE_SHADOW shadow[9]; /* mid[0..3], leaf[0..3], spare */
    ULONGLONG now;
    UINT ran[64], last_told;
    unsigned nran, halts, loses, polls, waits, gpu_offs, objects_hole;
    unsigned opens, open_refused, open_lost, replays, no_job, completed, cancelled, quarantined, retired_sets, unproven;
    unsigned refuse_nth; /* the nth publication from here on is refused, with nothing written */
    unsigned unsettled; /* the last command's counters lag */
    UINT restore_at_ms;  /* 0 = never: the page comes back when the clock gets there */
    unsigned restore_process;
} m;
static unsigned checks, failed;
static const char *current;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("FAIL %s: %s (line %d)\n", current, #x, __LINE__); } } while (0)

static AGXW_G17R_STATE *AgxwG17rState(PAGXW_ADAPTER A) { return A->Render; }
static ULONGLONG KeQueryInterruptTime(void) { return m.now; }
static uint64_t AgxwG17rProfileVaLimit(const AGXW_G17R_STATE *St) { (void)St; return 1ull << 42; }
static uint64_t AgxwG17rResolveTableCpuLocked(AGXW_G17R_STATE *St, uint64_t P) { (void)St; return P; }
static BOOLEAN AgxwG17rIsV27Recoverable(const struct model_boot *B) { return B->v27 != 0; }
static VOID AgxwG17rRecord(AGXW_G17R_STATE *St, USHORT D, USHORT R, LONG S, ULONG W, ULONGLONG X)
{ (void)St; (void)D; (void)R; (void)S; (void)W; (void)X; }
static VOID AgxwG17rSyncHeadNotifyLocked(AGXW_G17R_STATE *St) { (void)St; }
static VOID AgxwG17rHaltLocked(AGXW_G17R_STATE *St, LONG R, ULONG W) { (void)St; (void)R; (void)W; }
static VOID AgxwG17rVmSyncHead(AGXW_G17R_VM *V) { V->Inflight = V->InflightCount != 0u; }
static VOID AgxwDetachSourceAliasesOnResetLocked(PAGXW_ADAPTER A, BOOLEAN B, ULONG C) { (void)A; (void)B; (void)C; }
static VOID AgxwG17rSyncOutstanding(AGXW_G17R_STATE *St) { (void)St; }
static int agxw_g17_job_needs_settle(const struct agxw_g17_job *J) { (void)J; return 0; }
static int agxw_g17_job_tail_needs_settle(const struct agxw_g17_job *J) { (void)J; return 0; }
/* The core's rules: a job with a graphics part proves nothing and goes to nobody until its first render ran,
 * and nothing is pipelined behind a kind that never ran. With the other firmware (v27) the graphics part is
 * there from the open, and an idle job goes to anybody once its counters settled. */
static int agxw_g17_job_handoff_ready(struct agxw_g17_job *J)
{ return J != NULL && !J->faulted && m.st.InflightSlot == 0u && m.unsettled == 0u && (!J->graphics_ready || J->succeeded || m.boot.v27 != 0); }
static int agxw_g17_job_retirement_proven(struct agxw_g17_job *J) { return agxw_g17_job_handoff_ready(J) && m.unproven == 0u; }
static int agxw_g17_job_can_pipeline(struct agxw_g17_job *J, const void *P, uint32_t B) { (void)P; (void)B; return J->generation != 0u; }
static int agxw_g17_job_can_pipeline_compute_cmd(struct agxw_g17_job *J, const void *P, uint32_t B) { (void)P; (void)B; return J->compute_generation != 0u; }
static int agxw_g17_job_flush_doorbell(struct agxw_g17_job *J) { J->defer_doorbell = 0u; return 0; }
static BOOLEAN AgxwG17rVmHasStandardPrimaryInflight(const AGXW_G17R_VM *V) { (void)V; return FALSE; }
static BOOLEAN AgxwG17rVmHasTimestampInflight(const AGXW_G17R_VM *V) { (void)V; return FALSE; }
static BOOLEAN AgxwG17rComputeTouchesQueries(const void *P, uint32_t B) { (void)P; (void)B; return FALSE; }
static BOOLEAN AgxwG17rSameRootPipelineAllowedLocked(AGXW_G17R_STATE *St, ULONG A, ULONG B)
{ return St->Vm[A].Root == St->Vm[B].Root; }
static BOOLEAN AgxwPrimaryWritesHasStandardPrimary(const AGXW_PRIMARY_WRITE_SET *S) { return S != NULL && S->standard; }
static BOOLEAN AgxwPrimaryWritesPublished(const AGXW_PRIMARY_WRITE_SET *S) { return S->published; }
static BOOLEAN AgxwPrimaryWritesIsPublished(const AGXW_PRIMARY_WRITE_SET *S) { return S != NULL && S->published; }
static NTSTATUS AgxwPrimaryWritesValidateLocked(PAGXW_ADAPTER A, AGXW_PRIMARY_WRITE_SET *S, BOOLEAN C)
{ (void)A; (void)C; return S != NULL && S->moved ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS; }
static VOID AgxwPrimaryWritesPublishedLocked(AGXW_PRIMARY_WRITE_SET *S) { if (S != NULL) S->published = TRUE; }
static VOID AgxwPrimaryWritesCancelLocked(PAGXW_ADAPTER A, AGXW_PRIMARY_WRITE_SET **S) { (void)A; m.cancelled += *S != NULL; *S = NULL; }
static NTSTATUS AgxwPrimaryWritesCompleteLocked(PAGXW_ADAPTER A, AGXW_PRIMARY_WRITE_SET **S)
{ (void)A; if (*S != NULL && !(*S)->published) return STATUS_INVALID_DEVICE_STATE; m.completed += *S != NULL; *S = NULL; return STATUS_SUCCESS; }
static VOID AgxwPrimaryWritesQuarantineLocked(PAGXW_ADAPTER A, AGXW_PRIMARY_WRITE_SET **S) { (void)A; m.quarantined += *S != NULL; *S = NULL; }

static unsigned proc_of(const AGXW_G17R_VM *V) { return (unsigned)((AGXW_PROCESS *)V->Process - m.process); }
static BOOLEAN page_mapped(unsigned p)
{ return (m.root[p][16] & 1u) != 0u && (m.mid[p][0] & 1u) != 0u && (m.leaf[p][0] & 1u) != 0u; }
static void take_page(unsigned p) { m.mid[p][0] = 0u; m.leaf[p][0] = 0u; }
static void give_page(unsigned p) { m.leaf[p][0] = 0x4000u | 1u; m.mid[p][0] = (uint64_t)(uintptr_t)m.leaf[p] | 1u; }

static VOID AgxwG17rLose(AGXW_G17R_STATE *St, struct agxw_g17_job *J, LONG R) { (void)J; (void)R; m.loses++; St->Lost = 1; }

/* What the GPU does with a published command. */
static NTSTATUS AgxwG17rPublish(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot, ULONG OwnerSlot,
                                const struct ntasi_kmd_uapi_cmd_header *H, const void *P, uint32_t B,
                                const struct agxw_g17_compute_resource_plan *C,
                                const struct agxw_g17_render_resource_plan *R, UINT Fence, ULONG Ctx, ULONG Gen,
                                uint64_t Usc, AGXW_PRIMARY_WRITE_SET *W, BOOLEAN Skip, BOOLEAN Final, BOOLEAN *Lost)
{
    const BOOLEAN render = H->cmd_type == NTASI_KMD_UAPI_CMD_RENDER;
    AGXW_G17R_INFLIGHT_SLOT *s;
    (void)C; (void)R; (void)Ctx; (void)Gen; (void)Usc;
    *Lost = FALSE;
    if (Vm->Redirected || Vm->Stale || Vm->JobBroken)
        return STATUS_INVALID_PARAMETER;
    if (!Skip && !NT_SUCCESS(AgxwPrimaryWritesValidateLocked(St->Adapter, W, TRUE)))
        return STATUS_DEVICE_NOT_READY;
    m.no_job += St->SharedJob == NULL || Vm->Job != St->SharedJob;
    if (B != 0u && *(const uint8_t *)P == MODEL_BAD)
        return STATUS_INVALID_PARAMETER;
    if (render && !Vm->Job->graphics_ready) {
        assert(Vm->InflightCount == 0u);
        Vm->Job->graphics_ready = 1u; /* built around this render, its new objects checked next */
        if (m.objects_hole != 0u) {
            Vm->JobBroken = TRUE;
            return STATUS_INVALID_PARAMETER;
        }
    }
    if (m.refuse_nth != 0u && --m.refuse_nth == 0u)
        return STATUS_INVALID_PARAMETER;
    m.replays += P == NULL;
    if (render)
        Vm->Job->succeeded = 0u;
    AgxwPrimaryWritesPublishedLocked(W);
    if (!page_mapped(proc_of(Vm)))
        m.halts++;
    m.ran[m.nran++] = Fence;
    s = &Vm->InflightSlots[(Vm->InflightHead + Vm->InflightCount++) % AGXW_G17R_MAX_INFLIGHT];
    *s = (AGXW_G17R_INFLIGHT_SLOT){Fence, OwnerSlot, Final, !render, W};
    Vm->Inflight = TRUE;
    Vm->InflightFence = Fence;
    St->InflightSlot = Slot;
    return STATUS_SUCCESS;
}
static NTSTATUS AgxwG17rHandOffToVmLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot, USHORT Ddi, ULONG Ctx,
                                          BOOLEAN *Lost)
{
    (void)Ddi; (void)Ctx;
    *Lost = FALSE;
    if (St->SharedJob == NULL || Vm->Stale || Vm->JobBroken)
        return STATUS_INVALID_DEVICE_STATE;
    if (!agxw_g17_job_handoff_ready(St->SharedJob))
        return STATUS_INVALID_PARAMETER;
    if (St->SharedJobOwner != 0u)
        St->Vm[St->SharedJobOwner].Job = NULL;
    St->SharedJobOwner = St->ActiveSlot = Slot;
    Vm->Job = St->SharedJob;
    return STATUS_SUCCESS;
}
static VOID AgxwG17rDropOutstanding(AGXW_G17R_STATE *St);
#ifndef MODEL_SUBMIT
/* The first command of a session opens the job: it can be refused with nothing
 * published, and it can lose the adapter, which it then does by itself. */
static NTSTATUS AgxwG17rOpenJob(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, uint32_t VmId, ULONG ContextId,
                                const struct ntasi_kmd_uapi_cmd_header *H, const uint8_t *P, uint32_t B,
                                const struct agxw_g17_render_resource_plan *R, UINT Fence)
{
    (void)ContextId; (void)H; (void)P; (void)B; (void)R; (void)Fence;
    m.opens++;
    if (m.open_lost) {
        AgxwG17rLose(St, NULL, AGXW_G17_JOB_ERR_FIRMWARE);
        AgxwG17rDropOutstanding(St);
        return STATUS_INVALID_PARAMETER;
    }
    if (m.open_refused) {
        m.open_refused--;
        Vm->JobBroken = TRUE;
        return STATUS_INVALID_PARAMETER;
    }
    m.job = (struct agxw_g17_job){.graphics_ready = H->cmd_type == NTASI_KMD_UAPI_CMD_RENDER || m.boot.v27 != 0};
    St->SharedJob = Vm->Job = &m.job;
    St->SharedJobOwner = St->ActiveSlot = VmId;
    return STATUS_SUCCESS;
}
#endif
/* What the teardown of a device waits with: one service step, then a pause. */
static BOOLEAN AgxwG17rTakeTimeoutLocked(AGXW_G17R_STATE *St) { (void)St; return FALSE; }
static VOID AgxwCompletionWakeFromG17Irq(PAGXW_ADAPTER A) { (void)A; }
static int AgxwG17rServiceActiveLocked(AGXW_G17R_STATE *St, BOOLEAN Defer);
static VOID KeWaitForSingleObject(int *E, int R, int M, BOOLEAN A, LARGE_INTEGER *T)
{ (void)E; (void)R; (void)M; (void)A; m.now += (ULONGLONG)-T->QuadPart; }
static BOOLEAN AgxwG17rDriverPdesIntactLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *V) { (void)St; (void)V; return FALSE; }
#ifndef MODEL_SUBMIT
static BOOLEAN AgxwG17rObjectsIntactLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *V, ULONG S, USHORT D, ULONG M)
{ (void)St; (void)V; (void)S; (void)D; (void)M; return m.objects_hole == 0u; }
#endif
static VOID AgxwG17rCaptureDriverPdesLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *V) { (void)St; (void)V; }
static VOID AgxwG17rClearDriverPdeSnapLocked(AGXW_G17R_VM *V) { V->DriverPdeSnapValid = FALSE; }

static BOOLEAN AgxwUsesAgx3Backend(PAGXW_ADAPTER A) { (void)A; return TRUE; }
static BOOLEAN AgxwPagingGpuDeadLocked(PAGXW_ADAPTER A) { return A->G17GpuOff != 0; }
static BOOLEAN AgxwPagingAdapterReady(PAGXW_ADAPTER A) { (void)A; return TRUE; }
static ULONGLONG AgxwPagingOwnerWait100nsLocked(PAGXW_ADAPTER A) { (void)A; return 11000ull * 10000ull; }
static NTSTATUS AgxwPagingGpuOffLocked(PAGXW_ADAPTER A, UINT O) { (void)O; m.gpu_offs++; A->G17GpuOff = 1; return STATUS_SUCCESS; }
static VOID AgxwPagingWalkedWaitNoteLocked(PAGXW_ADAPTER A, ULONGLONG S) { (void)A; (void)S; }
static BOOLEAN AgxwG17RenderProcessWalkedLocked(PAGXW_ADAPTER A, HANDLE P) { (void)A; (void)P; return TRUE; }
static VOID AgxwG17RenderPrepareIdleWaitLocked(PAGXW_ADAPTER A) { (void)A; }
static VOID AgxwPagingUnlock(PAGXW_ADAPTER A) { (void)A; }
static VOID AgxwPagingLock(PAGXW_ADAPTER A) { (void)A; }
static VOID KeDelayExecutionThread(int M, int A, LARGE_INTEGER *T) { (void)M; (void)A; (void)T; }
#define KernelMode 0
#define AGXW_PAGING_OWNER_POLL_MS 10
#define PASSIVE 0
static VOID AgxwG17RenderWaitIdleEvent(PAGXW_ADAPTER A, LONGLONG T);
static UINT AgxwUpdateFlagsValue(const MODEL_UPDATE_FLAGS *F) { return F->Value; }
static PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID V) { return (PHYSICAL_ADDRESS){(LONGLONG)(uintptr_t)V}; }
static BOOLEAN AgxwPageTableShadowLiveValid(PAGXW_PAGE_TABLE_SHADOW S) { return S->Live; }
static BOOLEAN AgxwFindPageTableShadowByCanonicalPhysicalLocked(PAGXW_ADAPTER A, uint64_t P, HANDLE H, PAGXW_PAGE_TABLE_SHADOW *Out)
{
    (void)A; (void)H;
    *Out = NULL;
    for (unsigned i = 0; i < 9u; i++)
        if (m.shadow[i].CanonicalPhysicalAddress == P)
            *Out = &m.shadow[i];
    return TRUE;
}

static BOOLEAN AgxwDxgkPteConvert(const DXGK_PTE *S, struct agxw_dxgk_pte *D)
{
    *D = (struct agxw_dxgk_pte){.page_address = S->Address, .valid = (uint8_t)S->Valid, .segment = (uint8_t)S->Segment};
    return S->Address % 4096u == 0u;
}

#ifdef MODEL_SUBMIT
#include "submit-stubs.h"
#endif
#include "gen-functions.c"

static void retire(void);
static int AgxwG17rServiceActiveLocked(AGXW_G17R_STATE *St, BOOLEAN Defer)
{
    (void)Defer;
    if (St->InflightSlot != 0u)
        retire();
    return St->PendingCount != 0u && St->Lost == 0 ? AgxwG17rDrainPendingLocked(St) : 0;
}

/* ---- driving it ------------------------------------------------------------ */
#define MID(p) (0x1000000ull + 0x1000ull * (p))
#define LEAF(p) (0x2000000ull + 0x1000ull * (p))
#define SPARE 0x3000000ull
static AGXW_PAGE_TABLE_SHADOW twin(uint64_t canonical, unsigned p, uint64_t *table, UCHAR level)
{
    return (AGXW_PAGE_TABLE_SHADOW){.CanonicalPhysicalAddress = canonical, .OwnerProcess = &m.process[p],
        .HardwareCpuAddress = (volatile LONG64 *)table, .HardwarePhysicalAddress = {(LONGLONG)(uintptr_t)table},
        .TableLevel = level, .LevelRecorded = TRUE, .Live = TRUE};
}
static uint64_t names(const uint64_t *table) { return (uint64_t)(uintptr_t)table | 1u; }
static void begin(const char *name)
{
    current = name;
    memset(&m, 0, sizeof(m));
    m.now = 1000000000ull;
    m.boot.running = 1;
    m.adapter.Render = &m.st;
    m.st.Adapter = &m.adapter;
    m.st.Boot = &m.boot;
    m.st.SharedContext = 5u;
    m.st.SharedJob = &m.job;
    m.job.graphics_ready = m.job.succeeded = m.job.generation = m.job.compute_generation = 1u;
    m.st.PendingQueue = m.queue;
    m.st.HelperHoldMs = AGXW_G17R_HELPER_HOLD_MS;
    for (unsigned p = 0; p < 4u; p++) {
        m.process[p] = (AGXW_PROCESS){AGXW_PROCESS_MAGIC, (HANDLE)(uintptr_t)(100u + p),
                                      p < 3u ? &m.process[p + 1u] : NULL, (uint64_t)(uintptr_t)m.root[p]};
        m.root[p][16] = names(m.mid[p]);
        m.shadow[p] = twin(MID(p), p, m.mid[p], 1u);
        m.shadow[4u + p] = twin(LEAF(p), p, m.leaf[p], 0u);
        give_page(p);
    }
    m.adapter.ProcessList = &m.process[0];
    m.shadow[8] = twin(SPARE, 0u, m.spare, 0u);
}
static void vm(ULONG slot, unsigned p)
{
    AGXW_G17R_VM *v = &m.st.Vm[slot];
    v->Assigned = v->Published = TRUE;
    v->Context = 5u;
    v->Process = &m.process[p];
    v->Root = (uint64_t)(uintptr_t)m.root[p];
    v->Job = &m.job;
}
static void queue(ULONG slot, UINT fence, BOOLEAN final, AGXW_PRIMARY_WRITE_SET *w)
{
    AGXW_G17R_PENDING_SUBMIT *p = &m.queue[(m.st.PendingHead + m.st.PendingCount++) % AGXW_G17R_PENDING_GLOBAL];
    memset(p, 0, sizeof(*p));
    p->Slot = slot;
    p->Fence = fence;
    p->FinalInSubmit = final;
    p->PrimaryWrites = w;
    p->Header.cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    m.st.Vm[slot].PendingCount++;
    if (final)
        (void)agxw_vm_g17_fence_push(&m.st.Fences, fence, slot, AGXW_VM_G17_FENCE_QUEUED);
}
static void retire(void)
{
    AGXW_G17R_VM *v = &m.st.Vm[m.st.InflightSlot];
    for (uint32_t i = 0u; i < v->InflightCount; i++) {
        AGXW_G17R_INFLIGHT_SLOT *s = &v->InflightSlots[(v->InflightHead + i) % AGXW_G17R_MAX_INFLIGHT];
        struct agxw_vm_g17_fence *f = agxw_vm_g17_fence_find(&m.st.Fences, s->Fence, s->OwnerSlot);
        if (s->FinalInSubmit && f != NULL)
            f->state = AGXW_VM_G17_FENCE_RETIRED;
        m.retired_sets += s->PrimaryWrites != NULL;
        if (s->Compute)
            v->Job->compute_generation++;
        else
            v->Job->succeeded = 1u, v->Job->generation++;
    }
    v->InflightHead = (v->InflightHead + v->InflightCount) % AGXW_G17R_MAX_INFLIGHT;
    v->InflightCount = 0u;
    v->Inflight = FALSE;
    m.st.InflightSlot = 0u;
}
/* The driver's poll: `ms` later, look again. */
static void poll(unsigned ms)
{
    m.now += (ULONGLONG)ms * 10000u;
    m.polls++;
    if (m.restore_at_ms != 0u && m.now >= 1000000000ull + (ULONGLONG)m.restore_at_ms * 10000u)
        give_page(m.restore_process);
    if (m.st.InflightSlot == 0u && m.st.PendingCount != 0u && m.st.Lost == 0)
        (void)AgxwG17rDrainPendingLocked(&m.st);
}
static VOID AgxwG17RenderWaitIdleEvent(PAGXW_ADAPTER A, LONGLONG T) { (void)A; (void)T; m.waits++; poll(1u); }
/* One command of `slot` that ran with the page mapped. */
static void warm(ULONG slot, UINT fence) { queue(slot, fence, TRUE, NULL); poll(0u); retire(); }
/* The fences the notify path would report to Windows by now, in its order:
 * 1 when they are exactly the `n` in `want`. */
static int told(const UINT *want, unsigned n)
{
    struct agxw_vm_g17_fence f;
    unsigned k = 0u;

    while (agxw_vm_g17_fence_report(&m.st.Fences, m.last_told, &f) == AGXW_VM_G17_REPORT_SEND) {
        if (k >= n || f.fence != want[k++])
            return 0;
        m.last_told = f.fence;
        (void)agxw_vm_g17_fence_pop(&m.st.Fences, f.fence);
    }
    return k == n;
}
#define TOLD(...) told((const UINT[]){__VA_ARGS__}, (unsigned)(sizeof((const UINT[]){__VA_ARGS__}) / sizeof(UINT)))

static void h1(void)
{
    begin("H1 drain"); vm(1u, 0u); warm(1u, 1u); take_page(0u);
    queue(1u, 2u, TRUE, NULL);
    poll(1u); poll(1u);
    CHECK(m.nran == 1u && m.st.PendingCount == 1u && m.st.HelperHolds == 1);
    give_page(0u); poll(1u);
    CHECK(m.nran == 2u && m.ran[1] == 2u && m.halts == 0u && m.st.PendingCount == 0u);
    CHECK(m.st.HelperHoldSlot == 0u && m.st.HelperHoldExpired == 0 && m.st.HelperHoldLongestMs == 1);

    begin("H1 refill"); vm(1u, 0u); warm(1u, 1u);
    queue(1u, 2u, TRUE, NULL); poll(0u);          /* in flight */
    take_page(0u); queue(1u, 3u, TRUE, NULL);
    (void)AgxwG17rRefillPipelineLocked(&m.st, 1u);
    CHECK(m.nran == 2u && m.st.PendingCount == 1u && m.halts == 0u);
    retire(); poll(1u); give_page(0u); poll(1u);
    CHECK(m.nran == 3u && m.halts == 0u);
}
/* What submit asks before it publishes directly, for one more command of slot. */
static BOOLEAN submit_queues(ULONG slot, UINT fence)
{ return model_helper_missing(&m.st, &m.st.Vm[slot], slot, fence); }
static void h1_submit(void)
{
    begin("H1 submit"); vm(1u, 0u); warm(1u, 1u);
    CHECK(!submit_queues(1u, 2u));
    take_page(0u);
    CHECK(submit_queues(1u, 2u));
}
static void h2(void)
{
    begin("H2 never used"); vm(1u, 0u); take_page(0u);
    queue(1u, 1u, TRUE, NULL); poll(0u);
    CHECK(m.nran == 1u && m.st.HelperHolds == 0);
    begin("H2 switched off"); vm(1u, 0u); warm(1u, 1u); take_page(0u); m.st.HelperHoldMs = 0u;
    queue(1u, 2u, TRUE, NULL); poll(0u);
    CHECK(m.nran == 2u && m.st.HelperHolds == 0 && m.halts == 1u); /* the driver before this change */
}
static void h3(void)
{
    begin("H3 sibling device"); vm(1u, 0u); vm(2u, 0u); vm(3u, 1u); warm(1u, 1u); take_page(0u); take_page(1u);
    queue(2u, 2u, TRUE, NULL); poll(1u);
    CHECK(m.nran == 1u && m.st.HelperHolds == 1 && m.st.HelperHoldLastPid == 100);
    give_page(0u); poll(1u); retire();
    queue(3u, 3u, TRUE, NULL); poll(1u);          /* another program, which never had it */
    CHECK(m.nran == 3u && m.st.HelperHolds == 1);

    begin("H3 no process"); vm(1u, 0u); vm(2u, 1u); take_page(1u);
    m.st.Vm[1].Process = m.st.Vm[2].Process = NULL; m.st.Vm[1].WindowBaseUsed = TRUE;
    CHECK(!submit_queues(2u, 1u));                /* two without a process are not siblings */
}
static NTSTATUS update(unsigned p, UINT level, UINT flags, UINT start, UINT count, DXGK_PTE *e)
{
    DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE u = {level, DXGK_PAGETABLEUPDATE_CPU_VIRTUAL, start, count, &m.process[p],
                                               {(PVOID)(uintptr_t)MID(p)}, e, {flags}};
    BOOLEAN held = TRUE;
    return AgxwPagingWalkedIdleWaitLocked(&m.adapter, &m.process[p], FALSE, DXGK_OPERATION_UPDATE_PAGE_TABLE, &u, &held);
}
static BOOLEAN takes_nothing(UINT index, DXGK_PTE *e)
{
    DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE u = {1u, DXGK_PAGETABLEUPDATE_CPU_VIRTUAL, index, 1u, &m.process[0],
                                               {(PVOID)(uintptr_t)MID(0)}, e, {0u}};
    return AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &u);
}
static void h4(void)
{
    DXGK_PTE on = {1u, 0u, LEAF(0)}, off = {0u}, two[2] = {{1u, 0u, LEAF(0)}, {0u}};

    begin("H4 update that gives"); vm(1u, 0u); warm(1u, 1u); take_page(0u); queue(1u, 2u, TRUE, NULL); poll(1u);
    CHECK(update(0u, 1u, 0u, 0u, 1u, &on) == STATUS_SUCCESS && m.waits == 0u);
    CHECK(update(0u, 1u, 0u, 0u, 2u, two) == STATUS_SUCCESS && m.waits == 0u); /* entry 1 was empty already */
    CHECK(update(0u, 1u, 2u, 0u, 1u, &on) == STATUS_SUCCESS && m.waits == 0u);
    give_page(0u); poll(1u);
    CHECK(m.nran == 2u && m.halts == 0u && m.st.HelperHoldExpired == 0);

    begin("H4 update that takes"); vm(1u, 0u); m.mid[0][7] = 0x8000u | 1u; warm(1u, 1u); take_page(0u);
    queue(1u, 2u, TRUE, NULL); poll(1u);
    CHECK(update(0u, 1u, 0u, 7u, 1u, &off) == STATUS_SUCCESS && m.waits >= 90u); /* until the hold ended */
    CHECK(m.gpu_offs == 0u && m.st.HelperHoldExpired == 1 && m.nran == 1u);

    /* Entry 7 names the spare table; each update leaves it valid in VidMm's eyes. */
    begin("H4 valid over valid"); vm(1u, 0u); m.mid[0][7] = names(m.spare); warm(1u, 1u); take_page(0u);
    queue(1u, 2u, TRUE, NULL); poll(1u);
    DXGK_PTE same = {1u, 0u, SPARE}, unknown = {1u, 0u, 0x4000000u}, aperture = {1u, 1u, 0x5000u}, bad = {1u, 0u, 1u};
    CHECK(update(0u, 1u, 0u, 7u, 1u, &same) == STATUS_SUCCESS && m.waits == 0u);
    m.shadow[8].OwnerProcess = &m.process[1];     /* refused: written invalid */
    CHECK(!takes_nothing(7u, &same));
    m.shadow[8].OwnerProcess = &m.process[0]; m.shadow[8].RootOwner = &m.process[0];
    CHECK(!takes_nothing(7u, &same));
    m.shadow[8].RootOwner = NULL; m.shadow[8].TableLevel = 1u;
    CHECK(!takes_nothing(7u, &same));
    m.shadow[8].TableLevel = 0u;
    CHECK(takes_nothing(7u, &same) && !takes_nothing(7u, &unknown) && !takes_nothing(7u, &aperture) &&
          !takes_nothing(7u, &bad));
    CHECK(update(0u, 1u, 0u, 7u, 1u, &on) == STATUS_SUCCESS && m.waits >= 90u); /* another table */

    begin("H4 valid over empty"); vm(1u, 0u); warm(1u, 1u); take_page(0u); queue(1u, 2u, TRUE, NULL); poll(1u);
    CHECK(takes_nothing(7u, &same) && takes_nothing(7u, &unknown) && takes_nothing(7u, &aperture) &&
          !takes_nothing(7u, &bad));
    m.shadow[8].OwnerProcess = &m.process[1];     /* refused: stays empty */
    CHECK(takes_nothing(7u, &same));
    m.shadow[8].OwnerProcess = &m.process[0]; m.shadow[8].TableLevel = 1u;
    CHECK(update(0u, 1u, 0u, 7u, 1u, &same) == STATUS_SUCCESS && m.waits >= 90u); /* in use at another level */

    begin("H4 new table"); vm(1u, 0u); warm(1u, 1u); take_page(0u); queue(1u, 2u, TRUE, NULL); poll(1u);
    DXGK_PTE news[3] = {{0u}, {1u, 0u, 0x4000000u}, {1u, 0u, SPARE}};
    DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE n = {1u, 0u, 5u, 3u, &m.process[0], {(PVOID)(uintptr_t)0x4400000u}, news, {2u}};
    CHECK(AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &n));
    m.shadow[8].TableLevel = 1u;
    CHECK(!AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &n));                     /* takes the spare one along */
    n.NumPageTableEntries = 2u; CHECK(AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &n));
    n.pPageTableEntries = &news[2]; n.Flags.Value = 3u;                                /* one entry, repeated */
    CHECK(!AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &n));
    m.shadow[8].TableLevel = 0u; CHECK(AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &n));
    n.Flags.Value = 1u; CHECK(!AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &n)); /* unknown, not new */

    begin("H4 other shapes"); vm(1u, 0u); m.mid[0][7] = names(m.spare); warm(1u, 1u); take_page(0u);
    queue(1u, 2u, TRUE, NULL); poll(1u);
    DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE u = {1u, 0u, 0u, 1u, &m.process[0], {(PVOID)(uintptr_t)MID(0)}, &on, {0u}};
    CHECK(AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &u));
    u.Flags.Value = 2u; CHECK(!AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &u)); /* clears entry 7 */
    /* InitialUpdate on a non-empty non-leaf twin zeroes the entire twin first,
     * even when the valid entry lies inside [StartIndex, StartIndex + Num). */
    u.StartIndex = 7u; u.NumPageTableEntries = 1u; u.pPageTableEntries = &same; u.Flags.Value = 0u;
    CHECK(AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &u));
    u.Flags.Value = 2u;
    CHECK(!AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &u));
    /* Target twin recorded at a different level is unnamed and zeroed. */
    u.StartIndex = 0u; u.NumPageTableEntries = 1u; u.pPageTableEntries = &on; u.Flags.Value = 0u;
    m.mid[0][7] = 0u; m.shadow[0].TableLevel = 0u;
    CHECK(!AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &u));
    m.shadow[0].TableLevel = 1u; m.mid[0][7] = names(m.spare);
    u.Flags.Value = 4u; CHECK(!AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &u)); /* eviction */
    u.Flags.Value = 0u; u.StartIndex = 2047u; u.NumPageTableEntries = 2u;
    CHECK(!AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &u));                     /* past the table */
    u.StartIndex = 0u; u.NumPageTableEntries = 1u; u.PageTableLevel = 0u;
    CHECK(!AgxwUpdatePageTableTakesNothingLocked(&m.adapter, &u));
    CHECK(!AgxwG17RenderProcessHeldLocked(&m.adapter, &m.process[1]));                 /* not its hold */

    begin("H4 work of the process runs"); vm(1u, 0u); warm(1u, 1u); queue(1u, 2u, TRUE, NULL); poll(0u);
    take_page(0u); queue(1u, 3u, TRUE, NULL);
    CHECK(!AgxwG17RenderProcessHeldLocked(&m.adapter, &m.process[0]));
}
static void h5(void)
{
    unsigned n;

    begin("H5 ends"); vm(1u, 0u); warm(1u, 1u); take_page(0u); queue(1u, 2u, TRUE, NULL); poll(0u);
    CHECK(m.st.FastPollNeeded == 2);
    for (n = 0u; m.st.PendingCount != 0u && n < 1000u; n++)
        poll(1u);
    CHECK(n == AGXW_G17R_HELPER_HOLD_MS && m.nran == 1u && m.halts == 0u && m.loses == 0u);
    CHECK(m.st.HelperHoldExpired == 1 && m.st.Vm[1].JobBroken && TOLD(1u, 2u));
    CHECK(m.st.ContainedLastSite == (LONG)((AGXW_G17R_CONTAIN_HELPER_PAGE << 8) | 1u) && m.st.FastPollNeeded == 0);

    /* Where the drain does not hold, submit does not queue for the page. */
    begin("H5 not containable"); vm(1u, 0u); warm(1u, 1u); take_page(0u); m.st.LegacyGlobalLose = TRUE;
    CHECK(!submit_queues(1u, 2u));
    queue(1u, 2u, TRUE, NULL);
    CHECK(AgxwG17rHelperHoldLocked(&m.st) == AGXW_G17R_HELPER_RUN);
}
static void h6(void)
{
    begin("H6 sleep in between"); vm(1u, 0u); warm(1u, 1u); take_page(0u); queue(1u, 2u, TRUE, NULL); poll(1u);
    poll(3600000u);
    CHECK(m.st.PendingCount == 1u && m.st.HelperHoldExpired == 0 && m.nran == 1u);
    give_page(0u); poll(1u);
    CHECK(m.nran == 2u && m.halts == 0u);
}
/* Fence 3 of VM 1 ran in part when its page goes away; the rest of it is held
 * until the hold ends. Another program's command waits behind it. */
static void part_ran(const char *name, BOOLEAN moved, unsigned unproven, int v27)
{
    static AGXW_PRIMARY_WRITE_SET w;

    w = (AGXW_PRIMARY_WRITE_SET){FALSE, moved};
    begin(name); vm(1u, 0u); vm(2u, 1u); warm(1u, 1u); warm(2u, 2u);
    queue(1u, 3u, FALSE, NULL); poll(0u); retire();
    m.unproven = unproven; m.boot.v27 = v27;
    take_page(0u); queue(1u, 3u, FALSE, NULL); queue(1u, 3u, TRUE, &w); queue(2u, 4u, TRUE, NULL);
    for (unsigned n = 0u; n < 300u && m.st.InflightSlot == 0u && m.st.Lost == 0; n++)
        poll(1u);
}
static void h7(void)
{
    AGXW_PRIMARY_WRITE_SET w = {FALSE, FALSE};

    part_ran("H7 part of the submit ran", FALSE, 0u, 0);
    CHECK(m.loses == 0u && m.halts == 0u && m.st.Vm[1].JobBroken && !m.st.Vm[2].JobBroken);
    CHECK(m.completed == 1u && m.cancelled == 0u && m.nran == 4u && m.ran[3] == 4u);
    retire(); CHECK(TOLD(1u, 2u, 3u, 4u));
    /* Where the refusal could not finish the frame, the rest runs. */
    part_ran("H7 retirement not proven", FALSE, 1u, 0);
    CHECK(m.loses == 0u && m.nran == 4u && m.ran[3] == 3u && !m.st.Vm[1].JobBroken);
    part_ran("H7 target moved", TRUE, 0u, 0);
    CHECK(m.loses == 0u && m.nran == 4u && m.ran[3] == 3u && !m.st.Vm[1].JobBroken);
    part_ran("H7 queue dropped with the program", FALSE, 0u, 1);
    CHECK(m.loses == 0u && m.cancelled == 0u && m.nran == 4u && m.ran[3] == 3u && !m.st.Vm[1].JobBroken);
    begin("H7 write set given back"); vm(1u, 0u); warm(1u, 1u); take_page(0u); queue(1u, 2u, TRUE, &w);
    for (unsigned n = 0u; n < 300u && m.st.PendingCount != 0u; n++)
        poll(1u);
    CHECK(m.loses == 0u && m.nran == 1u && m.halts == 0u);
}
static void h8(void)
{
    begin("H8 order"); vm(1u, 0u); vm(2u, 1u); warm(1u, 1u); warm(2u, 2u); take_page(0u);
    queue(1u, 3u, TRUE, NULL); queue(2u, 4u, TRUE, NULL); poll(1u);
    CHECK(m.nran == 2u && TOLD(1u, 2u));
    give_page(0u); poll(1u); retire(); poll(1u);
    CHECK(m.nran == 4u && m.ran[2] == 3u && m.ran[3] == 4u && m.halts == 0u);
    CHECK(TOLD(3u));
    retire();
    CHECK(TOLD(4u));
}
static void h9(void)
{
    begin("H9 queue dropped"); vm(1u, 0u); vm(2u, 1u); warm(1u, 1u); warm(2u, 2u); take_page(0u); take_page(1u);
    queue(1u, 3u, TRUE, NULL);
    for (unsigned n = 0u; n < 60u; n++)
        poll(1u);
    AgxwG17rDropOutstanding(&m.st);
    CHECK(m.st.FastPollNeeded == 0 && m.st.HelperHoldSlot == 0u);
    queue(1u, 9u, TRUE, NULL);                    /* the same program, with nothing held */
    CHECK(!AgxwG17RenderProcessHeldLocked(&m.adapter, &m.process[0]));
    AgxwG17rDropOutstanding(&m.st);
    queue(2u, 10u, TRUE, NULL);
    for (unsigned n = 0u; n < 60u; n++)
        poll(1u);
    CHECK(m.st.PendingCount == 1u && m.st.HelperHoldExpired == 0 && m.st.HelperHolds == 2);
}
static void h10(void)
{
    unsigned n;

    begin("H10 the rest of a refused program"); vm(1u, 0u); vm(2u, 1u); warm(1u, 1u); warm(2u, 2u); take_page(0u);
    queue(1u, 3u, TRUE, NULL); queue(1u, 4u, TRUE, NULL); queue(2u, 5u, TRUE, NULL);
    for (n = 0u; n < 300u && m.st.PendingCount != 0u; n++)
        poll(1u);
    CHECK(n <= AGXW_G17R_HELPER_HOLD_MS + 2u);    /* one wait for the program, not one per command */
    CHECK(m.nran == 3u && m.ran[2] == 5u && m.halts == 0u && m.loses == 0u);
    CHECK(TOLD(1u, 2u, 3u, 4u));
    retire();
    CHECK(TOLD(5u));
    CHECK(!m.st.Vm[2].JobBroken);
}
static void h11(void)
{
    begin("H11 hole under queued work"); vm(1u, 0u); warm(1u, 1u); take_page(0u); queue(1u, 2u, TRUE, NULL); poll(1u);
    m.objects_hole = 1u;
    AgxwG17RenderPageTableChangedLocked(&m.adapter, &m.process[0], 1u);
    CHECK(m.loses == 0u && !m.st.Vm[1].ObjectsVerified && m.st.PendingCount == 1u);
    begin("H11 dropped update"); vm(1u, 0u); warm(1u, 1u); take_page(0u); queue(1u, 2u, TRUE, NULL); poll(1u);
    AgxwG17RenderNoteDroppedLocked(&m.adapter, &m.process[0], 0u, STATUS_INVALID_PARAMETER, 0u, 1);
    CHECK(m.loses == 0u && m.st.Vm[1].JobBroken);
    give_page(0u); poll(1u);
    CHECK(m.nran == 1u && m.st.PendingCount == 0u && m.halts == 0u);
    begin("H11 running work still loses"); vm(1u, 0u); warm(1u, 1u); queue(1u, 2u, TRUE, NULL); poll(0u);
    AgxwG17RenderNoteDroppedLocked(&m.adapter, &m.process[0], 0u, STATUS_INVALID_PARAMETER, 0u, 1);
    CHECK(m.loses == 1u);
}

/* The state a cold restart leaves: no job, but the programs still know the page. */
static void cold(void)
{
    m.st.SharedJob = NULL;
    m.st.SharedJobOwner = m.st.ActiveSlot = 0u;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++) {
        m.st.Vm[v].Job = NULL;
        m.st.Vm[v].RanFenceValid = FALSE;
    }
}
static void h12(void)
{
    AGXW_PRIMARY_WRITE_SET w = {FALSE};
    unsigned n;

    begin("H12 first command waits"); vm(1u, 0u); warm(1u, 1u); cold(); take_page(0u);
    CHECK(submit_holds(&m.st, &m.st.Vm[1], 1u, 2u));
    queue(1u, 2u, TRUE, NULL); poll(1u); poll(1u);
    CHECK(m.nran == 1u && m.opens == 0u && m.st.HelperHolds == 1 && m.st.FastPollNeeded == 2);
    CHECK(AgxwG17RenderProcessHeldLocked(&m.adapter, &m.process[0])); /* the update that gives it back may pass */
    give_page(0u); poll(1u);
    CHECK(m.opens == 1u && m.nran == 2u && m.ran[1] == 2u && m.replays == 1u && m.no_job == 0u && m.halts == 0u);
    retire(); queue(1u, 3u, TRUE, NULL); poll(1u);
    CHECK(m.opens == 1u && m.nran == 3u && m.replays == 1u && m.loses == 0u);
    retire(); CHECK(TOLD(1u, 2u, 3u));

    begin("H12 not held"); vm(1u, 0u); warm(1u, 1u); cold();
    CHECK(!submit_holds(&m.st, &m.st.Vm[1], 1u, 2u));   /* the page is there: the submit opens the job */
    take_page(0u); m.st.PendingQueue = NULL;
    CHECK(!submit_holds(&m.st, &m.st.Vm[1], 1u, 2u));   /* no open got as far as the queue */
    m.st.PendingQueue = m.queue; m.st.HelperHoldMs = 0u;
    CHECK(!submit_holds(&m.st, &m.st.Vm[1], 1u, 2u));

    begin("H12 page never comes"); vm(1u, 0u); vm(2u, 1u); warm(1u, 1u); warm(2u, 2u); cold(); take_page(0u);
    queue(1u, 3u, TRUE, &w); queue(2u, 4u, TRUE, NULL);
    for (n = 0u; n < 300u && m.st.PendingCount != 0u; n++)
        poll(1u);
    CHECK(n <= AGXW_G17R_HELPER_HOLD_MS + 2u && m.st.HelperHoldExpired == 1 && m.st.Vm[1].JobBroken);
    CHECK(m.opens == 1u && m.st.SharedJobOwner == 2u && m.nran == 3u && m.ran[2] == 4u); /* the other program's job */
    CHECK(m.halts == 0u && m.loses == 0u && m.no_job == 0u && !m.st.Vm[2].JobBroken);
    retire(); CHECK(TOLD(1u, 2u, 3u, 4u));

    begin("H12 open refused"); vm(1u, 0u); vm(2u, 1u); warm(1u, 1u); warm(2u, 2u); cold(); take_page(0u);
    m.open_refused = 1u;
    queue(1u, 3u, FALSE, NULL); queue(1u, 3u, TRUE, &w); queue(2u, 4u, TRUE, NULL); poll(1u);
    give_page(0u); poll(1u);
    CHECK(m.opens == 2u && m.st.SharedJobOwner == 2u && m.st.Vm[1].JobBroken && !m.st.Vm[2].JobBroken && m.loses == 0u);
    CHECK(m.nran == 3u && m.ran[2] == 4u && m.no_job == 0u);
    retire(); CHECK(TOLD(1u, 2u, 3u, 4u));

    begin("H12 target moved"); vm(1u, 0u); vm(2u, 1u); vm(3u, 2u); warm(1u, 1u); warm(2u, 2u); cold(); take_page(0u);
    w = (AGXW_PRIMARY_WRITE_SET){FALSE, TRUE};
    queue(1u, 3u, TRUE, &w); poll(1u);
    m.st.Vm[3].Redirected = TRUE; queue(3u, 4u, TRUE, NULL); queue(2u, 5u, TRUE, NULL);
    give_page(0u); poll(1u);
    CHECK(m.opens == 1u && m.st.SharedJobOwner == 2u && m.nran == 3u && m.ran[2] == 5u && m.loses == 0u);
    CHECK(m.st.Vm[1].JobBroken && m.st.Vm[3].JobBroken && !m.st.Vm[2].JobBroken);
    retire(); CHECK(TOLD(1u, 2u, 3u, 4u, 5u));
    w = (AGXW_PRIMARY_WRITE_SET){FALSE, FALSE};

    begin("H12 open loses the GPU"); vm(1u, 0u); warm(1u, 1u); cold(); take_page(0u);
    m.open_lost = 1u;
    queue(1u, 2u, TRUE, &w); poll(1u); give_page(0u); poll(1u);
    CHECK(m.opens == 1u && m.loses == 1u && m.nran == 1u && m.st.PendingCount == 0u && m.st.FastPollNeeded == 0);
    CHECK(m.st.Fences.count == 2u && m.st.Fences.entries[(m.st.Fences.head + 1u) % AGXW_VM_G17_FENCES].state ==
                                         AGXW_VM_G17_FENCE_FAULTED); /* reported, never as done */

    begin("H12 dropped while held without job"); vm(1u, 0u); vm(2u, 1u); warm(1u, 1u); warm(2u, 2u); cold();
    take_page(0u); queue(1u, 3u, TRUE, NULL); queue(2u, 4u, TRUE, NULL); poll(1u);
    CHECK(m.st.Vm[1].Job == NULL && m.st.Vm[1].PendingCount == 1u);
    AgxwG17RenderNoteDroppedLocked(&m.adapter, &m.process[0], 0u, STATUS_INVALID_PARAMETER, 0u, 1);
    CHECK(m.loses == 0u && m.opens == 0u && m.st.Vm[1].JobBroken && !m.st.Vm[2].JobBroken);
    give_page(0u); poll(1u);
    CHECK(m.opens == 1u && m.st.SharedJobOwner == 2u && m.nran == 3u && m.ran[2] == 4u && m.loses == 0u);
    retire(); CHECK(TOLD(1u, 2u, 3u, 4u));

    begin("H12 dropped behind hold without job"); vm(1u, 0u); vm(2u, 1u); warm(1u, 1u); warm(2u, 2u); cold();
    take_page(0u); queue(1u, 3u, TRUE, NULL); queue(2u, 4u, TRUE, NULL); poll(1u);
    CHECK(m.st.Vm[2].Job == NULL && m.st.Vm[2].PendingCount == 1u);
    AgxwG17RenderNoteDroppedLocked(&m.adapter, &m.process[1], 0u, STATUS_INVALID_PARAMETER, 0u, 1);
    CHECK(m.loses == 1u && m.st.PendingCount == 0u && m.opens == 0u);
}
static void h13(void)
{
    begin("H13 device goes away"); vm(1u, 0u); vm(2u, 1u); warm(1u, 1u); warm(2u, 2u); cold(); take_page(0u);
    queue(1u, 3u, TRUE, NULL); poll(1u);
    CHECK(AgxwG17rWaitIdleLocked(&m.st, 1u, 1000u));
    CHECK(m.st.HelperHoldExpired == 1 && m.opens == 0u && m.loses == 0u && m.halts == 0u);
    CHECK(AgxwG17rWaitIdleLocked(&m.st, 2u, 1000u));    /* nothing queued: at once, without a job */
}

int main(void)
{
    h1(); h1_submit(); h2(); h3(); h4(); h5(); h6(); h7(); h8(); h9(); h10(); h11(); h12(); h13();
    printf("%u checks, %u failed\n", checks, failed);
    return failed != 0u;
}
