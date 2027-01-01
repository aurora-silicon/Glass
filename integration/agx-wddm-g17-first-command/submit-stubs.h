/* SPDX-License-Identifier: MIT
 * What the real submit and job open call (included by the helper-page
 * cases.c, in front of the driver's functions). */
#pragma once

/* What the next submit meets on its way: one refusal at a time. */
enum model_fail { FAIL_NONE, FAIL_EPOCH, FAIL_SYNC, FAIL_MAPPER, FAIL_ACQUIRE, FAIL_FLUSH, FAIL_COUNT };
static struct {
    enum model_fail fail;
    AGXW_PRIMARY_WRITE_SET *give; /* the write set the next submit acquires */
    BOOLEAN moves_in_open;        /* its pages move while the job opens */
    unsigned given, epochs;
} x;

static VOID AgxwG17rMarkIdleBrokenLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot, USHORT Ddi, ULONG Where);

static PVOID ExAllocatePool2(uint64_t F, SIZE_T N, ULONG T)
{
    static _Alignas(64) uint8_t arena[64u << 20];
    static size_t used;
    PVOID p = arena + used;
    (void)F; (void)T;
    used += (N + 63u) & ~(size_t)63u;
    assert(used <= sizeof(arena));
    return p;
}
static VOID ExFreePoolWithTag(PVOID P, ULONG T) { (void)P; (void)T; }
static LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *F)
{ if (F != NULL) F->QuadPart = 10000000; return (LARGE_INTEGER){(LONGLONG)m.now}; }
int agxw_context_lookup(const struct agxw_context_table *T, uint32_t Id, uint32_t G, struct agxw_context_slot *Out)
{ (void)T; (void)Id; (void)G; (void)Out; return -1; }
/* No case sends a resource plan. */
int agxw_g17_compute_plan_resources(const uint8_t *P, size_t B, uint64_t C, struct agxw_g17_compute_resource_plan *Out)
{ (void)P; (void)B; (void)C; (void)Out; return AGXW_G17_COMPUTE_ENOTSUPP; }

static NTSTATUS AgxwUnifiedNoProducerRefuse(PAGXW_ADAPTER A, const uint8_t *C, uint32_t N, const struct agxw_submit_private *P,
                                            uint32_t B, UINT F)
{ (void)A; (void)C; (void)N; (void)P; (void)B; (void)F; return STATUS_SUCCESS; }
static NTSTATUS AgxwG17rSocReleaseLocked(AGXW_G17R_STATE *St) { (void)St; return STATUS_SUCCESS; }
static BOOLEAN AgxwG17rPowerLostLocked(AGXW_G17R_STATE *St) { (void)St; return FALSE; }
static NTSTATUS AgxwG17rColdRestartLocked(AGXW_G17R_STATE *St) { (void)St; return STATUS_SUCCESS; }
static VOID AgxwG17rNoteComputeRefusal(AGXW_G17R_STATE *St, const AGXW_G17R_VM *V, ULONG S, const struct ntasi_kmd_uapi_cmd_header *H,
                                       const void *P, uint32_t B, UINT F, ULONG C, uint32_t Step, int32_t R, int32_t E)
{ (void)St; (void)V; (void)S; (void)H; (void)P; (void)B; (void)F; (void)C; (void)Step; (void)R; (void)E; }
static VOID AgxwG17rNoteEvidence(AGXW_G17R_STATE *St, const AGXW_G17R_VM *V, ULONG S, USHORT D, uint32_t Site,
                                 const struct ntasi_kmd_uapi_cmd_header *H, const void *P, uint32_t B, UINT F, ULONG C,
                                 const struct agxw_g17_job_refusal *E)
{ (void)St; (void)V; (void)S; (void)D; (void)Site; (void)H; (void)P; (void)B; (void)F; (void)C; (void)E; }
static VOID AgxwG17rNoteRefusal(AGXW_G17R_STATE *St, const AGXW_G17R_VM *V, ULONG S, USHORT D, uint32_t Site,
                                const struct ntasi_kmd_uapi_cmd_header *H, const void *P, uint32_t B, UINT F, ULONG C)
{ (void)St; (void)V; (void)S; (void)D; (void)Site; (void)H; (void)P; (void)B; (void)F; (void)C; }
static VOID AgxwG17rNoteWalkedLocked(AGXW_G17R_STATE *St, const AGXW_G17R_VM *V) { (void)St; (void)V; }
static VOID AgxwG17rRecordBinding(AGXW_G17R_STATE *St, USHORT D, const AGXW_G17R_VM *V, ULONG W) { (void)St; (void)D; (void)V; (void)W; }
static VOID AgxwG17rRecordPool(AGXW_G17R_STATE *St, ULONG W, const AGXW_G17_POOL_COUNTERS *P) { (void)St; (void)W; (void)P; }
static VOID AgxwG17SessionPoolCounters(PAGXW_ADAPTER A, AGXW_G17_POOL_COUNTERS *P) { (void)A; P->unused = 0; }
static VOID AgxwG17rSchedulePersist(AGXW_G17R_STATE *St, struct agxw_g17_job *J, LONG R) { (void)St; (void)J; (void)R; }
static uint64_t AgxwG17rElapsedUs(LARGE_INTEGER S, LARGE_INTEGER F) { (void)S; (void)F; return 0u; }
static uint32_t AgxwG17rCollectObjects(PAGXW_ADAPTER A, struct agxw_g17_job *J, struct agxw_g17_vm_object *O, uint32_t N)
{ (void)A; (void)J; (void)O; (void)N; return 3u; }
static BOOLEAN AgxwG17RenderHasTaWatch(PAGXW_ADAPTER A) { (void)A; return FALSE; }

/* The refusals between the parse and the publication. */
static NTSTATUS AgxwG17rVmMapperLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *V, ULONG W)
{ (void)St; (void)V; (void)W; return x.fail == FAIL_MAPPER ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS; }
static BOOLEAN AgxwG17RenderHasLiveShadowSlabs(PAGXW_ADAPTER A) { (void)A; return TRUE; }
static BOOLEAN AgxwSkipDirectFlush(PAGXW_ADAPTER A) { (void)A; return TRUE; }
static NTSTATUS AgxwBeginAllocationShadowCopyEpochLocked(PAGXW_ADAPTER A, uint64_t *E)
{ (void)A; if (x.fail == FAIL_EPOCH) return STATUS_DEVICE_BUSY; x.epochs++; *E = 1u; return STATUS_SUCCESS; }
static NTSTATUS AgxwEndAllocationShadowCopyEpochLocked(PAGXW_ADAPTER A, uint64_t E) { (void)A; (void)E; x.epochs--; return STATUS_SUCCESS; }
static VOID AgxwDiscardShadowCopyInQueueLocked(PAGXW_ADAPTER A) { (void)A; }
static NTSTATUS AgxwFlushShadowCopyInQueueLocked(PAGXW_ADAPTER A)
{ (void)A; return x.fail == FAIL_FLUSH ? STATUS_DEVICE_BUSY : STATUS_SUCCESS; }
static NTSTATUS AgxwSyncAllCpuAuthShadowsForGpuLocked(PAGXW_ADAPTER A, uint32_t V, uint32_t F)
{ (void)A; (void)V; (void)F; return x.fail == FAIL_SYNC ? STATUS_DEVICE_BUSY : STATUS_SUCCESS; }
static NTSTATUS AgxwSyncExplicitSubmitReadRangesForGpuLocked(PAGXW_ADAPTER A, uint32_t V, const struct agxw_submit_private *P,
                                                             uint32_t B, struct ntasi_agx_uat_walk_cache *C)
{ (void)A; (void)V; (void)P; (void)B; (void)C; return STATUS_SUCCESS; }
static NTSTATUS AgxwSyncLinkedCdmStreamForGpuLocked(PAGXW_ADAPTER A, uint32_t V, uint64_t B, uint64_t E, ULONG *N)
{ (void)A; (void)V; (void)B; (void)E; *N = 0u; return STATUS_SUCCESS; }
static NTSTATUS AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(PAGXW_ADAPTER A, uint32_t V, uint64_t G, uint64_t L,
                                                                struct ntasi_agx_uat_walk_cache *C)
{ (void)A; (void)V; (void)G; (void)L; (void)C; return STATUS_SUCCESS; }
static NTSTATUS AgxwPrimaryWritesAcquireLocked(PAGXW_ADAPTER A, uint32_t V, const struct agxw_submit_private *P, uint32_t B,
                                               AGXW_PRIMARY_WRITE_SET **Set)
{
    (void)A; (void)V; (void)P; (void)B;
    if (x.fail == FAIL_ACQUIRE)
        return STATUS_INVALID_PARAMETER;
    *Set = x.give;
    x.given += x.give != NULL;
    return STATUS_SUCCESS;
}

/* The job core: what it checks, and what an open leaves behind. */
static int model_check(const void *P, size_t B) { return B != 0u && *(const uint8_t *)P == MODEL_BAD ? AGXW_G17_JOB_ERR_TRANSLATE : 0; }
static int agxw_g17_job_check_render_vm(struct agxw_g17_job *J, struct agxw_kernel_uat_mapper *M, const void *P, size_t B)
{ (void)J; (void)M; return model_check(P, B); }
static int agxw_g17_job_check_compute_vm(struct agxw_g17_job *J, struct agxw_kernel_uat_mapper *M, const void *P, size_t B)
{ (void)J; (void)M; return model_check(P, B); }
static int model_open(struct agxw_g17_job *J, const void *P, size_t B, uint32_t graphics)
{
    m.opens++;
    if (m.open_lost) {
        J->published = J->faulted = 1u;
        return AGXW_G17_JOB_ERR_FIRMWARE;
    }
    if (m.open_refused != 0u) {
        m.open_refused--;
        return AGXW_G17_JOB_ERR_TRANSLATE;
    }
    if (model_check(P, B) != 0)
        return AGXW_G17_JOB_ERR_TRANSLATE;
    J->published = 1u;
    J->graphics_ready = graphics || m.boot.v27 != 0; /* generation 1 is this command; a compute job has none */
    if (x.moves_in_open)
        x.give->moved = TRUE;
    return 0;
}
static int agxw_g17_job_open_ex(struct agxw_g17_job *J, struct model_boot *Bt, const int *O, const uint8_t *G, const struct agxw_g17_job_vm *V,
                                const void *P, size_t B, const struct agxw_g17_render_resource_plan *R)
{ (void)Bt; (void)O; (void)G; (void)V; (void)R; return model_open(J, P, B, 1u); }
static int agxw_g17_job_open_compute(struct agxw_g17_job *J, struct model_boot *Bt, const int *O, const uint8_t *G,
                                     const struct agxw_g17_job_vm *V, const void *P, size_t B)
{ (void)Bt; (void)O; (void)G; (void)V; return model_open(J, P, B, 0u); }
static int AgxwG17rRetractActiveLocked(AGXW_G17R_STATE *St, USHORT D, ULONG W) { (void)D; (void)W; St->ActiveSlot = 0u; return 0; }
static int AgxwG17rPublishActiveLocked(AGXW_G17R_STATE *St, ULONG S, USHORT D, ULONG W) { (void)D; (void)W; St->ActiveSlot = S; return 0; }
static BOOLEAN AgxwG17rObjectsIntactLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *V, ULONG S, USHORT D, ULONG M)
{
    (void)M;
    if (m.objects_hole == 0u)
        return TRUE;
    if (D == AGXW_G17_DDI_JOB_OPEN) /* H11 looks at the hole alone */
        AgxwG17rMarkIdleBrokenLocked(St, V, S, D, 0u);
    return FALSE;
}
