/* SPDX-License-Identifier: MIT
 *
 * The rest of the kernel, as the paging code sees it: what the functions in
 * OTHER files (Memory.c, G17Render.c, the update and flush paths of
 * Paging.c that this harness does not take) answer. Each case sets the
 * answers it needs; the defaults are a healthy, idle adapter. Included once
 * into out/gen-paging.c, before the copied paging functions.
 */

KIRQL model_irql = PASSIVE_LEVEL;
int model_lock_depth;

#define MODEL_ALLOCATIONS 8192
static struct {
    HANDLE allocation[MODEL_ALLOCATIONS];   /* allocations the kernel knows */
    uint64_t stamp[MODEL_ALLOCATIONS];      /* part 8: each one's CreateGeneration */
    uint64_t next_stamp;
    /* Part 8 (the coordinator's P2 addition): handles that are real heap
     * blocks, read through as the real code reads an allocation (its Magic),
     * so a read after the block is freed is caught (AddressSanitizer). */
    HANDLE heap_handle[16];
    unsigned heap_handles;
    /* Part 8: an allocation Windows destroyed whose destroy Memory.c deferred
     * (a flip slot or an open count still held it): DestroyPending. */
    BOOLEAN destroy_pending[MODEL_ALLOCATIONS];
    /* Part 8 (the delta reader's M2): open-allocation handles
     * (AGXW_OPEN_ALLOCATION nodes, from OpenAllocation) and the allocation
     * each opens. Memory.c's AgxwAllocationFromDriverHandle resolves one to
     * its allocation by reading through it; its lookups by value walk only
     * the allocation list, where no open node is. */
    struct { HANDLE open; HANDLE allocation; } open[8];
    unsigned opens;
    BOOLEAN busy[MODEL_ALLOCATIONS];        /* owner busy: the GPU as user */
    /* the kernel's own CPU writer of an allocation's pages: active, honours
     * the revoked mark, the mark; writes it made after an unmap returned */
    BOOLEAN cpu_user[MODEL_ALLOCATIONS], cpu_honours[MODEL_ALLOCATIONS], cpu_revoked[MODEL_ALLOCATIONS];
    unsigned cpu_writes, cpu_writes_after_return;
    BOOLEAN unmap_returned;
    NTSTATUS busy_status;                   /* what "busy" answers */
    UINT pctx;                              /* the system context's class */
    HANDLE paging_process;                  /* the process of a virtual op */
    NTSTATUS transfer_status;
    unsigned raw_table_journal;
    uint64_t plan_size;                     /* every allocation's size (the paging plan) */
    BOOLEAN native_local;                   /* allocations are local-segment ones (the non-G17 adapter) */
    /* detail 185: GPU work still writes the shadow a leaf's old binding names;
     * the gate is held past its bound (the work never completes) */
    BOOLEAN shadow_writer, gate_never;
    unsigned gate_waits;
    /* updates the writer check let through because the adapter was dead */
    unsigned applies_dead;
    /* the GPU off (km/AppleAgxWddmUnifiedGpu.c): the step it fails at (0 = it is
     * confirmed) and the last values it read; its calls, the poison seen at
     * the call, and the accesses to the GPU layer after it (each a trap) */
    ULONG gpu_off_fail_step;
    ULONG64 gpu_off_last;
    unsigned gpu_off_calls, after_off;
    LONG poisoned_at_off;
    BOOLEAN gpu_off;
    /* the G17 journal */
    unsigned journal;
    ULONG journal_where;
    ULONGLONG journal_detail;
    unsigned local_virtual_ops, frame_ops;  /* Memory.c's local VIRTUAL path taken; frame copies and fills */
    unsigned local_fill_ops, local_discard_ops;
    unsigned frame_fail_at;                 /* part 8: the frame copy or fill with this ordinal fails (0 = none) */
    /* the twin-reserve exhaustion journal (AgxwG17RenderJournalTwinExhausted) */
    unsigned twin_journal;
    ULONG twin_journal_twins, twin_journal_in_use;
    ULONG64 twin_journal_pid;
    BOOLEAN g14;                            /* AgxwUsesAgx3Backend answers FALSE */
    unsigned g17_flush_notes, tlbi;         /* FLUSH_TLB: G17 notes, per-ASID invalidations */
    /* Item 50: active-published TTBAT slot and native ASID invalidations (Boot 183). */
    unsigned g17_asid_flushes;
    uint32_t g17_last_flushed_asid;
    HANDLE g17_published_process;
    uint32_t g17_published_ctx;
    BOOLEAN g17_published_explicit;
    HANDLE pte_change_proc[16];
    unsigned pte_changes;
    /* SetRootPageTable: what hContext resolves to, what the G17 backend was handed */
    uint32_t set_root_vm_id;
    PAGXW_DEVICE set_root_device;
    unsigned set_root_published;
    uint64_t set_root_root;
    /* what a root holds at the moment SetRoot publishes it (cases set the probe) */
    int (*publish_probe)(uint64_t root);
    int publish_zero;
    /* time (100 ns) and waits: an owner that clears after so many waits,
     * and waits made with the device lock held (must stay 0) */
    ULONGLONG time;
    unsigned delays, busy_clear_after, delay_with_lock;
    void (*on_delay)(void);                 /* a case's change while the lock is free */
    /* The display: its translation (the aperture pages its DART maps), the
     * range our unmap revoked, the removal request the flip worker services,
     * the switch's acknowledgement (after so many waits, 0 = never), our
     * display copy of the range (class B), and its reads. */
    BOOLEAN dart[262144];
    SIZE_T revoke_first, revoke_pages;
    BOOLEAN revoke_active, removal_requested, worker_never, switched, display_lost;
    LONG removal_state;
    unsigned removal_waits, ack_after, display_reads_after_return;
    BOOLEAN copy_active, copy_honours;
    BOOLEAN unmap_scanout_fails;            /* the display's UnmapScanout fails */
    unsigned pending_present_steps;         /* a pending present names the surface this long */
    unsigned released_with_pending;         /* releases made while it did (must stay 0) */
    void (*display_release)(SIZE_T first, SIZE_T pages);   /* the case's ledger release */
    /* VidMm's CPU pages and their physical addresses (MmGetPhysicalAddress) */
    struct { uintptr_t va; uint64_t pa; } cpu_page[16];
    unsigned cpu_pages;
    /* COPY's review (C54-C57): the direct-binding records (process, VA,
     * allocation) UPDATE's apply makes and the removal drops, the driver-
     * range skip note, the mutation note and the directory re-assert */
    struct { HANDLE process; uint64_t va; HANDLE allocation; } binding[64];
    unsigned bindings, leaf_skip_notes, leaf_skipped, leaf_skipped_valid, mutations, pt_changed;
    HANDLE mutation_process;
    uint64_t mutation_va, mutation_length;
    UINT pt_changed_level;
    /* the dropped-update journal (AgxwG17RenderNoteDroppedLocked) */
    unsigned drop_journal;
    ULONG drop_where;
    ULONGLONG drop_detail;
    /* Boot 2 (M3): the fence worker's calls (G17Render.c at c7acf5b3): the
     * processes with an accepted submit (walked, sticky) and those with work
     * in flight, which clears after so many waits (0: never). */
    HANDLE walked[8], inflight[8];
    unsigned walkeds, inflights, inflight_clear_after;
    /* Boot 2 (M1): the shadow gate is free but the writer stays (a read-only
     * submission's reference, which takes no gate), clearing after so many
     * waits (0: never); the model time of the GPU off. */
    BOOLEAN gate_keeps_writer;
    unsigned writer_clear_after;
    ULONGLONG gpu_off_time;
    /* Boot 2 (item 21): the leaf transaction refuses as Memory.c does for a
     * shared surface needing direct backing (detail 197, NOT_SUPPORTED). */
    BOOLEAN leaf_shared_refusal;
} model;

static unsigned model_frames;            /* the CPU work's physical frames (below) */

static void model_reset(void)
{
    memset(&model, 0, sizeof(model));
    model_frames = 0;
    model.busy_status = STATUS_DEVICE_BUSY;
    model.plan_size = UINT64_C(64) << 20;
    model.pctx = AGXW_SET_ROOT_SYSTEM_CONTEXT_GLOBAL;
    model_irql = PASSIVE_LEVEL;
    model_lock_depth = 0;
}

/* The allocation list by value: what Memory.c's lookups by value walk. */
static int model_allocation_index_by_value(HANDLE h)
{
    for (int i = 0; i < MODEL_ALLOCATIONS; i++)
        if (model.allocation[i] == h && h != NULL)
            return i;
    return -1;
}

/* AgxwAllocationFromDriverHandle: an allocation handle, or an open handle's
 * allocation. */
static int model_allocation_index(HANDLE h)
{
    for (unsigned i = 0; h != NULL && i < model.opens; i++)
        if (model.open[i].open == h)
            return model_allocation_index_by_value(model.open[i].allocation);
    return model_allocation_index_by_value(h);
}

static void model_add_allocation(HANDLE h)
{
    for (int i = 0; i < MODEL_ALLOCATIONS; i++)
        if (model.allocation[i] == NULL) { model.allocation[i] = h; model.stamp[i] = ++model.next_stamp; return; }
}

/* Memory.c (part 8, point 2(a)): the allocation's stamp, its CreateGeneration;
 * 0 for a handle the kernel does not know. The real one resolves the handle
 * by reading through it (AgxwAllocationFromDriverHandle reads Magic and
 * Adapter): for a heap handle the model reads the block too. */
static int model_heap_handle(HANDLE h)
{
    for (unsigned i = 0; i < model.heap_handles; i++)
        if (model.heap_handle[i] == h) return 1;
    return 0;
}

/* N3: every Memory.c stand-in that the real code reaches by resolving a
 * handle through AgxwAllocationFromDriverHandle reads a heap handle's block
 * as the real one reads Magic. */
static void model_touch(HANDLE h)
{
    if (h != NULL && model_heap_handle(h))
        (void)*(volatile const uint32_t *)h;
}

/* Memory.c: DestroyPending of the live allocation with this handle value and
 * stamp, found by value. */
BOOLEAN AgxwAllocationDestroyPendingByLookupLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t Stamp)
{
    int i = model_allocation_index_by_value(Allocation);
    (void)Adapter;
    return i >= 0 && Stamp != 0u && model.stamp[i] == Stamp && model.destroy_pending[i];
}

/* Memory.c (P2): the lookup by value, which never reads the handle. */
uint64_t AgxwAllocationStampByLookupLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    int i = model_allocation_index_by_value(Allocation);
    (void)Adapter;
    return i >= 0 ? model.stamp[i] : 0u;
}

/* Memory.c (M2): the allocation a live handle resolves to, read through it. */
HANDLE AgxwAllocationResolveLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    int i;
    (void)Adapter;
    model_touch(Allocation);
    i = model_allocation_index(Allocation);
    return i >= 0 ? model.allocation[i] : NULL;
}

uint64_t AgxwAllocationStampLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    int i;
    (void)Adapter;
    if (Allocation != NULL && model_heap_handle(Allocation))
        (void)*(volatile const uint32_t *)Allocation;
    i = model_allocation_index(Allocation);
    return i >= 0 ? model.stamp[i] : 0u;
}

static void model_set_busy(HANDLE h, BOOLEAN busy)
{
    int i = model_allocation_index(h);
    if (i >= 0) model.busy[i] = busy;
}

NTSTATUS AgxwStandardBackingMutationReadyLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    int i;
    model_touch(Handle);
    i = model_allocation_index(Handle);
    (void)Adapter;
    return i >= 0 && (model.busy[i] || model.cpu_user[i]) ? model.busy_status : STATUS_SUCCESS;
}
/* Memory.c's ruling-2 split (stand-ins): the kernel CPU users of a standard
 * primary's pages, and the mark that makes them drop out. */
BOOLEAN AgxwStandardBackingCpuUserLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    int i;
    model_touch(Handle);
    i = model_allocation_index(Handle);
    (void)Adapter;
    return i >= 0 && model.cpu_user[i];
}
VOID AgxwStandardBackingRevokeCpuUsersLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    int i;
    model_touch(Handle);
    i = model_allocation_index(Handle);
    (void)Adapter;
    if (i >= 0) model.cpu_revoked[i] = TRUE;
}
VOID AgxwStandardBackingClearRevokedLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    int i = model_allocation_index(Handle);
    (void)Adapter;
    if (i >= 0) model.cpu_revoked[i] = FALSE;
}
/* One step of every active CPU writer, run while the device lock is free. */
static void model_cpu_writer_step(void)
{
    for (int i = 0; i < MODEL_ALLOCATIONS; i++) {
        if (!model.cpu_user[i]) continue;
        if (model.cpu_revoked[i] && model.cpu_honours[i]) {
            model.cpu_user[i] = FALSE;              /* drops out at its next row */
            continue;
        }
        model.cpu_writes++;
        if (model.unmap_returned) model.cpu_writes_after_return++;
    }
}

BOOLEAN AgxwGetAllocationPagingPlan(PAGXW_ADAPTER Adapter, HANDLE Handle,
                                    struct agxw_allocation_plan *Plan)
{
    (void)Adapter;
    if (Plan != NULL) {
        memset(Plan, 0, sizeof(*Plan));
        Plan->allocation_size = Plan->requested_size = model.plan_size;
        if (model.native_local) {
            Plan->native_local = 1u;
            Plan->supported_segment_set = AGXW_LOCAL_SEGMENT_SET;
        } else {
            Plan->supported_segment_set = AGXW_APERTURE_SEGMENT_SET;
        }
    }
    return model_allocation_index(Handle) >= 0;
}

BOOLEAN AgxwUsesAgx3Backend(const AGXW_ADAPTER *Adapter) { (void)Adapter; return !model.g14; }
BOOLEAN AgxwDiagnosticsCountersEnabled(const AGXW_ADAPTER *Adapter) { (void)Adapter; return FALSE; }
VOID AgxwVaDiagFlushIfDirty(PAGXW_ADAPTER Adapter, ULONG Kind) { (void)Adapter; (void)Kind; }
VOID AgxwCompletionNotePagingActivity(PAGXW_ADAPTER Adapter) { (void)Adapter; }
VOID AgxwG17RenderJournalRawTablePage(PAGXW_ADAPTER Adapter, ULONG Where, uint64_t Physical)
{ (void)Adapter; (void)Where; (void)Physical; model.raw_table_journal++; }
/* Memory.c's gate: acquired once the shadow writer's work completes, or
 * STATUS_IO_TIMEOUT after its bound (3 x 5 s) when the work never does. */
NTSTATUS AgxwAcquireAllocationShadowSubmission(PAGXW_ADAPTER Adapter)
{
    (void)Adapter;
    model.gate_waits++;
    if (model.shadow_writer && model.gate_never) {
        model.time += UINT64_C(15) * 10000000u;
        return STATUS_IO_TIMEOUT;
    }
    if (!model.gate_keeps_writer)
        model.shadow_writer = FALSE;
    return STATUS_SUCCESS;
}
VOID AgxwReleaseAllocationShadowSubmission(PAGXW_ADAPTER Adapter) { (void)Adapter; }
NTSTATUS AgxwMemoryPagingTransferLocked(PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{ (void)Adapter; (void)Args; return model.transfer_status; }
NTSTATUS AgxwMemoryPagingFillLocked(PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{ (void)Adapter; (void)Args; model.local_fill_ops++; return model.transfer_status; }
NTSTATUS AgxwMemoryPagingDiscardContentLocked(PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args)
{ (void)Adapter; (void)Args; model.local_discard_ops++; return STATUS_SUCCESS; }
/* Memory.c's VIRTUAL_TRANSFER and VIRTUAL_FILL: local-segment allocations
 * only, the rest refused exactly as Memory.c refuses them (an aperture
 * allocation: INVALID_ADDRESS, INVALID_DEVICE_STATE). */
NTSTATUS AgxwMemoryPagingTransferVirtualLocked(PAGXW_ADAPTER Adapter, HANDLE Process, uint32_t VmId,
                                               const DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL *T)
{
    (void)Adapter; (void)Process; (void)VmId;
    model.local_virtual_ops++;
    return model.native_local && T->TransferSizeInBytes != 0u ? model.transfer_status
           : T->TransferSizeInBytes == 0u ? STATUS_SUCCESS : STATUS_INVALID_ADDRESS;
}
NTSTATUS AgxwMemoryPagingFillVirtualLocked(PAGXW_ADAPTER Adapter, HANDLE Process,
                                           const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *F)
{
    (void)Adapter; (void)Process;
    model.local_virtual_ops++;
    return model.native_local && F->FillSizeInBytes != 0u ? model.transfer_status
           : F->FillSizeInBytes == 0u ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
}
/* Physical memory the CPU work reaches: 16 KiB frames, by frame number. */
#define MODEL_FRAMES 16
static struct { uint64_t frame; uint8_t bytes[16384]; } model_frame[MODEL_FRAMES];
static uint8_t *model_frame_bytes(uint64_t frame)
{
    for (unsigned i = 0; i < model_frames; i++)
        if (model_frame[i].frame == frame) return model_frame[i].bytes;
    if (model_frames < MODEL_FRAMES) {
        model_frame[model_frames].frame = frame;
        memset(model_frame[model_frames].bytes, 0, 16384);
        return model_frame[model_frames++].bytes;
    }
    return NULL;
}
/* Memory.c's CPU work on one 16 KiB frame (the aperture VIRTUAL_TRANSFER and
 * VIRTUAL_FILL): the bytes [Offset, Offset + Bytes) of the frame. */
NTSTATUS AgxwMemoryPagingFrameCopyLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t DestinationPhysical,
                                         uint64_t SourcePhysical, SIZE_T Offset, SIZE_T Bytes)
{
    uint8_t *d = model_frame_bytes(DestinationPhysical >> 14), *s = model_frame_bytes(SourcePhysical >> 14);
    (void)Adapter; (void)Allocation;
    if (d == NULL || s == NULL || Offset > 16384u || Bytes > 16384u - Offset) return STATUS_INSUFFICIENT_RESOURCES;
    memmove(d + Offset, s + Offset, Bytes);
    model.frame_ops++;
    return STATUS_SUCCESS;
}
NTSTATUS AgxwMemoryPagingFrameFillLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t DestinationPhysical,
                                         SIZE_T Offset, SIZE_T Bytes, UINT Pattern, uint64_t PatternPhase)
{
    uint8_t *d = model_frame_bytes(DestinationPhysical >> 14);
    (void)Adapter; (void)Allocation;
    if (d == NULL || Offset > 16384u || Bytes > 16384u - Offset) return STATUS_INSUFFICIENT_RESOURCES;
    if (model.frame_fail_at != 0u && model.frame_ops + 1u == model.frame_fail_at) {
        model.frame_fail_at = 0u;                       /* once */
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (SIZE_T i = 0; i < Bytes; i++) d[Offset + i] = (uint8_t)(Pattern >> (8u * (unsigned)((PatternPhase + i) & 3u)));
    model.frame_ops++;
    return STATUS_SUCCESS;
}
/* Memory.c: the revoked mark of any allocation (AgxwStandardBackingRevokeCpuUsersLocked sets it). */
BOOLEAN AgxwAllocationBackingRevokedLocked(PAGXW_ADAPTER Adapter, HANDLE Handle)
{
    int i = model_allocation_index(Handle);
    (void)Adapter;
    return i >= 0 && model.cpu_revoked[i];
}

/* Paging.c functions this harness does not take (the evidence writer, the
 * system-context lookups): same signatures. */
static VOID AgxwPagingPersistEvidence(PAGXW_ADAPTER Adapter) { (void)Adapter; }
UINT AgxwPagingClassifySystemContextLocked(PAGXW_ADAPTER Adapter, PVOID Context)
{ (void)Adapter; (void)Context; return model.pctx; }
static PAGXW_DEVICE AgxwPagingDeviceFromSystemContextLocked(PAGXW_ADAPTER Adapter, PVOID Context)
{ (void)Adapter; (void)Context; return NULL; }
static HANDLE AgxwPagingProcessFromSystemContextLocked(PAGXW_ADAPTER Adapter, PVOID Context)
{ (void)Adapter; (void)Context; return model.paging_process; }

/* What SetRootPageTable and FLUSH_TLB reach in other files (Context.c,
 * G17Render.c, Uat.c), and the two G17 journal encoders (core/agxw_agx3_boot.c,
 * the same bit layout, not linked: that core needs the whole G17 graph). */
BOOLEAN AgxwResolveSetRootContextLocked(HANDLE hContext, PAGXW_ADAPTER Adapter, uint32_t *VmId,
                                        UINT *ContextKind, PAGXW_DEVICE *Device, UINT *Detail)
{
    (void)hContext; (void)Adapter;
    *VmId = model.set_root_vm_id;
    *ContextKind = AGXW_SET_ROOT_CONTEXT_USER;
    *Device = model.set_root_device;
    *Detail = AGXW_SET_ROOT_DETAIL_NONE;
    return model.set_root_vm_id != 0u;
}
NTSTATUS AgxwG17RenderSetRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Root)
{
    (void)Adapter; (void)VmId;
    model.set_root_published++;
    model.set_root_root = Root;
    model.publish_zero = model.publish_probe ? model.publish_probe(Root) : -1;
    return STATUS_SUCCESS;
}
/* Bug 4's SetRoot counts and journal (G17Render.c; the setroot program runs the real one). */
VOID AgxwG17RenderNoteSetRootLocked(PAGXW_ADAPTER Adapter, ULONG Detail, LONG Status, LONG ProcessMarks,
                                    ULONG64 Value)
{ (void)Adapter; (void)Detail; (void)Status; (void)ProcessMarks; (void)Value; }
static void model_add_cpu_page(void *va, uint64_t pa)
{
    if (model.cpu_pages < 16u) {
        model.cpu_page[model.cpu_pages].va = (uintptr_t)va;
        model.cpu_page[model.cpu_pages++].pa = pa;
    }
}
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID BaseAddress)
{
    PHYSICAL_ADDRESS r;
    r.QuadPart = 0;
    for (unsigned i = 0; i < model.cpu_pages; i++)
        if ((uintptr_t)BaseAddress >= model.cpu_page[i].va && (uintptr_t)BaseAddress < model.cpu_page[i].va + 16384u)
            r.QuadPart = (LONGLONG)(model.cpu_page[i].pa + ((uintptr_t)BaseAddress - model.cpu_page[i].va));
    return r;
}
VOID AgxwG17RenderFlushJournal(PAGXW_ADAPTER Adapter) { (void)Adapter; }
VOID AgxwG17RenderNoteFlushTlb(PAGXW_ADAPTER Adapter) { (void)Adapter; model.g17_flush_notes++; if (model.gpu_off) model.after_off++; }
VOID AgxwG17RenderFlushTlbForRootLocked(PAGXW_ADAPTER Adapter, HANDLE Process, uint64_t RootPhysical)
{ (void)Process; (void)RootPhysical; AgxwG17RenderNoteFlushTlb(Adapter); }
VOID AgxwG17RenderNotePteChangeLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    (void)Adapter;
    if (model.pte_changes < 16u)
        model.pte_change_proc[model.pte_changes] = Process;
    model.pte_changes++;
}
static unsigned model_pte_changes_of(HANDLE Process)
{
    unsigned n = 0;
    for (unsigned i = 0; i < model.pte_changes && i < 16u; i++)
        if (model.pte_change_proc[i] == Process) n++;
    return n;
}
VOID AgxwG17RenderNoteVmUatMutationLocked(PAGXW_ADAPTER Adapter, HANDLE Process) { (void)Adapter; (void)Process; }
BOOLEAN AgxwG17RenderHasLongComputeLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }
VOID AgxwG17RenderPrepareIdleWaitLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; }
VOID AgxwG17RenderWaitIdleEvent(PAGXW_ADAPTER Adapter, LONGLONG Timeout100ns)
{
    LARGE_INTEGER interval;
    (void)Adapter;
    interval.QuadPart = Timeout100ns < 0 ? Timeout100ns : -Timeout100ns;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}
PVOID AgxwG17RenderPrewarmUmaChunksUnlocked(PAGXW_ADAPTER Adapter, ULONG NeededSlabs)
{ (void)Adapter; (void)NeededSlabs; return NULL; }
VOID AgxwG17RenderCommitPrewarmedUmaChunksLocked(PAGXW_ADAPTER Adapter, PVOID ChunkList)
{ (void)Adapter; (void)ChunkList; }
VOID AgxwG17RenderFreePrewarmedUmaChunksUnlocked(PVOID ChunkList) { (void)ChunkList; }
VOID AgxwG17RenderSetUmaPrewarmAllowLocked(PAGXW_ADAPTER Adapter, BOOLEAN Allow) { (void)Adapter; (void)Allow; }
BOOLEAN AgxwG17RenderHasUmaPrewarmRequestLocked(PAGXW_ADAPTER Adapter) { (void)Adapter; return FALSE; }
BOOLEAN AgxwG17RenderTakeUmaPrewarmRequestLocked(PAGXW_ADAPTER Adapter, ULONG *NeededSlabsOut)
{ (void)Adapter; if (NeededSlabsOut != NULL) *NeededSlabsOut = 0u; return FALSE; }
VOID AgxwDisplayWaitApertureRemoval(PAGXW_ADAPTER Adapter, LONGLONG Timeout100ns)
{
    LARGE_INTEGER interval;
    (void)Adapter;
    interval.QuadPart = Timeout100ns < 0 ? Timeout100ns : -Timeout100ns;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}
VOID AgxwDisplayRevokeAllocationLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle)
{ (void)Adapter; (void)AllocationHandle; }
VOID AgxwDisplayEndAllocationRevoke(PAGXW_ADAPTER Adapter) { (void)Adapter; }
VOID AgxwDetachAllocationSourceAliasesByHandleLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle, BOOLEAN FlushDirty)
{ (void)Adapter; (void)AllocationHandle; (void)FlushDirty; }
static NTSTATUS AgxwFindAllocationShadowPhysicalLocked(PAGXW_ADAPTER Adapter, uint64_t PhysicalAddress,
                                                       AGXW_ALLOCATION **AllocationOut, SIZE_T *PageIndexOut)
{ (void)Adapter; (void)PhysicalAddress; if (AllocationOut) *AllocationOut = NULL; if (PageIndexOut) *PageIndexOut = 0u; return STATUS_NOT_FOUND; }
VOID AgxwShadowUatLeafRefIncLocked(PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, uint64_t Pte)
{ (void)Adapter; (void)OwnerProcess; (void)Pte; }
VOID AgxwShadowUatLeafRefDecDeferredLocked(PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, uint64_t Pte, PVOID *DeferredHead)
{ (void)Adapter; (void)OwnerProcess; (void)Pte; (void)DeferredHead; }
VOID AgxwShadowUatLeafTransferOwnerLocked(PAGXW_ADAPTER Adapter, HANDLE OldOwner, HANDLE NewOwner,
                                          const AGXW_PAGE_TABLE_SHADOW *Shadow)
{ (void)Adapter; (void)OldOwner; (void)NewOwner; (void)Shadow; }
VOID AgxwShadowReleaseDeferredListLocked(PAGXW_ADAPTER Adapter, PVOID DeferredHead, BOOLEAN AllowCopyBack,
                                         BOOLEAN RequireZeroLeafRef)
{ (void)Adapter; (void)DeferredHead; (void)AllowCopyBack; (void)RequireZeroLeafRef; }
ULONG AgxwCollectShadowBackingFramesForAperturePfnsLocked(PAGXW_ADAPTER Adapter, const uint64_t *SortedPfns,
                                                          ULONG PfnCount, uint64_t *OutFrames, ULONG OutCapacity,
                                                          BOOLEAN *AnyWriteInflightOut, BOOLEAN *OverflowOut)
{
    (void)Adapter; (void)SortedPfns; (void)PfnCount; (void)OutFrames; (void)OutCapacity;
    if (AnyWriteInflightOut != NULL) *AnyWriteInflightOut = FALSE;
    if (OverflowOut != NULL) *OverflowOut = FALSE;
    return 0u;
}
ULONG AgxwRetireShadowsForUnmappedApertureLocked(PAGXW_ADAPTER Adapter, const uint64_t *SortedPfns, ULONG PfnCount,
                                                 uint64_t *RevokeFramesOut, ULONG RevokeFramesCapacity,
                                                 PVOID *DeferredHead, ULONG *CursorBucket,
                                                 BOOLEAN *RevokeOverflowOut)
{
    (void)Adapter; (void)SortedPfns; (void)PfnCount; (void)RevokeFramesOut; (void)RevokeFramesCapacity;
    (void)DeferredHead; (void)CursorBucket;
    if (RevokeOverflowOut != NULL) *RevokeOverflowOut = FALSE;
    return 0u;
}
NTSTATUS AgxwMemoryPagingMergeFillLocked(PAGXW_ADAPTER Adapter, HANDLE Handle, uint64_t Offset, uint64_t Size,
                                         BOOLEAN ToSource, BOOLEAN *Found)
{
    (void)Adapter; (void)Handle; (void)Offset; (void)Size; (void)ToSource;
    if (Found != NULL) *Found = FALSE;
    return STATUS_SUCCESS;
}
VOID AgxwUatInvalidateGlobalMappings(VOID) {}
BOOLEAN AgxwG17RenderProcessPublishedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, uint32_t *Context)
{
    (void)Adapter;
    if (Context != NULL)
        *Context = 0u;
    if (Process == NULL)
        return FALSE;
    if (!model.g17_published_explicit || Process == model.g17_published_process) {
        if (Context != NULL)
            *Context = model.g17_published_ctx != 0u ? model.g17_published_ctx : 5u;
        return TRUE;
    }
    return FALSE;
}
VOID AgxwG17RenderFlushAsidLocked(PAGXW_ADAPTER Adapter, uint32_t Context)
{
    (void)Adapter;
    model.g17_flush_notes++;
    model.g17_asid_flushes++;
    model.g17_last_flushed_asid = Context;
    if (model.gpu_off) model.after_off++;
}
/* Boot 2 (M3): G17Render.c's (a) and (b), as c7acf5b3 has them: DeviceLock
 * held, non-blocking; a NULL process answers FALSE. */
BOOLEAN AgxwG17RenderProcessWalkedLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    (void)Adapter;
    for (unsigned i = 0; Process != NULL && i < model.walkeds; i++)
        if (model.walked[i] == Process) return TRUE;
    return FALSE;
}
BOOLEAN AgxwG17RenderProcessInflightLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    (void)Adapter;
    for (unsigned i = 0; Process != NULL && i < model.inflights; i++)
        if (model.inflight[i] == Process) return TRUE;
    return FALSE;
}
/* No draw of this model waits for the shader helper page (integration/agx-wddm-g17-helper-page has those cases). */
BOOLEAN AgxwG17RenderProcessHeldLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    (void)Adapter; (void)Process;
    return FALSE;
}
/* Steps 2-4 of the GPU off; on success the adapter is dead until reboot. */
NTSTATUS AgxwG17SessionGpuOffLocked(PAGXW_ADAPTER Adapter, ULONG *Step, ULONG64 *Last)
{
    model.gpu_off_calls++;
    model.gpu_off_time = model.time;
    model.poisoned_at_off = Adapter->PagingPoisoned;
    *Step = 0u;
    *Last = 0u;
    if (model.gpu_off) model.after_off++;                  /* a second off: the session is not touched again */
    if (model.gpu_off_fail_step != 0u) {
        *Step = model.gpu_off_fail_step;
        *Last = model.gpu_off_last;
        return STATUS_INVALID_DEVICE_STATE;
    }
    model.gpu_off = TRUE;
    Adapter->G17GpuOff = 1;
    return STATUS_SUCCESS;
}
VOID AgxwG17RenderNoteDroppedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Where, LONG Status,
                                    ULONGLONG Detail, LONG AdapterCount)
{ (void)Adapter; (void)Process; (void)Status; (void)AdapterCount; model.drop_journal++; model.drop_where = Where; model.drop_detail = Detail; }
NTSTATUS AgxwConfigureUserUatVmLocked(PAGXW_ADAPTER Adapter, uint32_t VmId)
{ (void)Adapter; (void)VmId; return STATUS_SUCCESS; }
static void model_display_step(void);
ULONGLONG KeQueryInterruptTime(void) { return model.time; }
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, LARGE_INTEGER *Interval)
{
    (void)WaitMode; (void)Alertable;
    if (model_lock_depth != 0) model.delay_with_lock++;
    model.time += (ULONGLONG)(Interval->QuadPart < 0 ? -Interval->QuadPart : 0);
    model.delays++;
    if (model.busy_clear_after != 0u && model.delays >= model.busy_clear_after)
        memset(model.busy, 0, sizeof(model.busy));          /* the owner clears, the lock free */
    if (model.inflight_clear_after != 0u && model.delays >= model.inflight_clear_after)
        model.inflights = 0u;                               /* the walked job retires, the lock free */
    if (model.writer_clear_after != 0u && model.delays >= model.writer_clear_after)
        model.shadow_writer = FALSE;                        /* the read-only work completes */
    model_cpu_writer_step();
    model_display_step();
    if (model.on_delay != NULL)
        model.on_delay();
    return STATUS_SUCCESS;
}
/* The display (AppleAgxWddmDisplay.c stand-ins). */
VOID AgxwDisplayRevokeApertureRangeLocked(PAGXW_ADAPTER Adapter, SIZE_T FirstPage, SIZE_T Pages)
{
    model.revoke_first = FirstPage; model.revoke_pages = Pages; model.revoke_active = TRUE;
    Adapter->DisplayRevokeFirstPage = FirstPage; Adapter->DisplayRevokePages = Pages; Adapter->DisplayRevokeActive = 1;
}
VOID AgxwDisplayRequestApertureRemoval(PAGXW_ADAPTER Adapter)
{ (void)Adapter; model.removal_requested = TRUE; model.removal_state = 0; model.removal_waits = 0; }
LONG AgxwDisplayApertureRemovalState(PAGXW_ADAPTER Adapter) { (void)Adapter; return model.removal_state; }
VOID AgxwDisplayEndApertureRevokeLocked(PAGXW_ADAPTER Adapter) { model.revoke_active = FALSE; Adapter->DisplayRevokeActive = 0; }
static BOOLEAN model_dart_names(SIZE_T first, SIZE_T pages)
{
    for (SIZE_T p = first; p < first + pages && p < 262144u; p++)
        if (model.dart[p]) return TRUE;
    return FALSE;
}
/* One step of the display, the lock free: our copy reads the range unless it
 * has dropped out at the mark; scan-out reads whatever the DART names; the
 * flip worker services a removal (waits up to one frame, 42 steps, for the
 * switch, then removes the translation whether or not it came). */
static void model_display_step(void)
{
    if (model.copy_active) {
        if (model.revoke_active && model.copy_honours)
            model.copy_active = FALSE;
        else if (model.unmap_returned)
            model.display_reads_after_return++;
    }
    if (model.unmap_returned && model.revoke_pages != 0u && model_dart_names(model.revoke_first, model.revoke_pages))
        model.display_reads_after_return++;
    if (!model.removal_requested || model.worker_never)
        return;
    model.removal_waits++;
    if (model.ack_after != 0u && model.removal_waits >= model.ack_after)
        model.switched = TRUE;
    if (!model.switched && model.removal_waits < 42u)
        return;
    if (model.pending_present_steps != 0u) {
        model.pending_present_steps--;              /* left for a later pass */
        return;
    }
    if (model.unmap_scanout_fails) {
        model.removal_state = 3;                    /* not confirmed: nothing released */
        model.removal_requested = FALSE;
        return;
    }
    for (SIZE_T p = model.revoke_first; p < model.revoke_first + model.revoke_pages && p < 262144u; p++)
        model.dart[p] = FALSE;
    if (model.display_release != NULL)
        model.display_release(model.revoke_first, model.revoke_pages);
    model.display_lost = !model.switched;
    model.removal_state = model.switched ? 1 : 2;
    model.removal_requested = FALSE;
}
static uint64_t model_saturate(uint64_t v, unsigned bits)
{ uint64_t m = (UINT64_C(1) << bits) - 1u; return v > m ? m : v; }
uint32_t agxw_g17_ddi_drop_where(uint32_t operation, uint32_t level, uint32_t flags, uint32_t detail,
                                 uint32_t process_count)
{
    return (uint32_t)(model_saturate(operation, 8) | (model_saturate(level, 2) << 8) |
                      ((uint64_t)(flags & 0xfu) << 10) | (model_saturate(detail, 8) << 14) |
                      (model_saturate(process_count, 10) << 22));
}
uint64_t agxw_g17_ddi_drop_detail(uint64_t va, uint32_t count, uint64_t driver_protection, int has_allocation,
                                  int hardware_skipped, int single_page)
{
    return (va & UINT64_C(0x3ffffffffff)) | (model_saturate(count, 14) << 42) |
           ((driver_protection & 0xfu) << 56) | ((uint64_t)(has_allocation != 0) << 60) |
           ((uint64_t)(hardware_skipped != 0) << 61) | ((uint64_t)(single_page != 0) << 62);
}
static void model_tlbi_asid(void *Context, uint32_t Asid) { (void)Context; (void)Asid; model.tlbi++; if (model.gpu_off) model.after_off++; }

/* What the real UPDATE_PAGE_TABLE path calls in other files (ruling 8). The
 * allocation-plan leaf transaction (Memory.c) encodes direct leaves from the
 * source groups, as for a fully native allocation; shadow leaves, direct
 * bindings, the G17 journal and the user UAT notes are not modelled. */
struct _AGXW_ALLOCATION_LEAF_TRANSACTION { uint32_t valid; };
static struct _AGXW_ALLOCATION_LEAF_TRANSACTION model_leaf_tx;
NTSTATUS AgxwPrepareAllocationLeafTransactionLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle,
    uint64_t AllocationOffset, const struct agxw_dxgk_pte *SourceGroups, uint32_t GroupCount,
    uint64_t DriverProtection, uint64_t *EncodedPtes, PAGXW_ALLOCATION_LEAF_TRANSACTION *TransactionOut)
{
    (void)AllocationHandle; (void)AllocationOffset;
    /* Phase 2's writer check (AgxwLeafTransactionValidateOldBindingLocked):
     * the old binding's allocation has GPU work, unless the adapter is dead
     * (the GPU off: no GPU work can exist). */
    if (model.shadow_writer && Adapter->G17GpuOff == 0) {
        Adapter->PagingFailureDetail = AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE;
        return STATUS_DEVICE_BUSY;
    }
    if (model.leaf_shared_refusal) {
        Adapter->PagingFailureDetail = AGXW_PAGING_DETAIL_SHARED_REQUIRES_DIRECT;
        return STATUS_NOT_SUPPORTED;
    }
    if (model.shadow_writer)
        model.applies_dead++;
    model_leaf_tx.valid = 0u;
    for (uint32_t i = 0; i < GroupCount; i++) {
        if (agxw_pte_group_coalesce(&SourceGroups[i * AGXW_PTE_GROUP_COALESCE_4K], AGXW_PTE_GROUP_COALESCE_4K,
                                    DriverProtection, &EncodedPtes[i]) != 0)
            return STATUS_DATATYPE_MISALIGNMENT;
        if ((EncodedPtes[i] & 1u) != 0u) model_leaf_tx.valid++;
    }
    *TransactionOut = &model_leaf_tx;
    return STATUS_SUCCESS;
}
uint32_t agxw_g17_ddi_single_page_where(uint32_t start_index, uint32_t count, uint32_t verdict, uint32_t flags)
{ (void)start_index; (void)count; (void)verdict; (void)flags; return 0u; }
uint64_t agxw_g17_ddi_single_page_detail(uint64_t first_pa, uint64_t leaf_base_va, uint64_t allocation_offset)
{ (void)first_pa; (void)leaf_base_va; (void)allocation_offset; return 0u; }
VOID AgxwCommitAllocationLeafTransactionLocked(PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction) { (void)Transaction; }
VOID AgxwAbortAllocationLeafTransactionLocked(PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction) { (void)Transaction; }
uint32_t AgxwAllocationLeafTransactionDirectValidCount(PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction)
{ return Transaction ? Transaction->valid : 0u; }
VOID AgxwAllocationLeafTransactionShadowCounts(PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction, uint32_t *Direct,
                                               uint32_t *Shadowed, uint32_t *FirstShadowIndex)
{ *Direct = Transaction ? Transaction->valid : 0u; *Shadowed = 0u; *FirstShadowIndex = UINT32_MAX; }
VOID AgxwAllocationLeafTransactionRangeDisposition(PAGXW_ALLOCATION_LEAF_TRANSACTION Transaction,
    const struct agxw_dxgk_pte *SourceGroups, uint32_t GroupCount, uint64_t PhysicalBase, uint64_t PhysicalSize,
    uint32_t *DirectNativePages, uint32_t *UnexpectedShadowPages, uint32_t *MixedNativePages)
{
    (void)Transaction; (void)SourceGroups; (void)GroupCount; (void)PhysicalBase; (void)PhysicalSize;
    *DirectNativePages = *UnexpectedShadowPages = *MixedNativePages = 0u;
}
VOID AgxwDirectBindingRemoveRangeLocked(PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, uint64_t DeviceAddress, SIZE_T PageCount)
{
    (void)Adapter;
    for (unsigned i = 0; i < model.bindings;) {
        if (model.binding[i].process == ProcessHandle && model.binding[i].va >= DeviceAddress &&
            model.binding[i].va - DeviceAddress < (uint64_t)PageCount * 16384u)
            model.binding[i] = model.binding[--model.bindings];
        else
            i++;
    }
}
/* A valid leaf records (process, VA, allocation); any other entry drops the
 * VA's record, as the real registry does for shadow and invalid leaves. */
VOID AgxwDirectBindingApplyPageTableUpdateLocked(PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, HANDLE AllocationHandle,
    uint64_t FirstGpuVa, const uint64_t *EncodedPtes, uint32_t PageCount)
{
    for (uint32_t i = 0; i < PageCount; i++) {
        uint64_t va = FirstGpuVa + (uint64_t)i * 16384u;
        AgxwDirectBindingRemoveRangeLocked(Adapter, ProcessHandle, va, 1u);
        if ((EncodedPtes[i] & 1u) != 0u && model.bindings < 64u) {
            model.binding[model.bindings].process = ProcessHandle;
            model.binding[model.bindings].va = va;
            model.binding[model.bindings++].allocation = AllocationHandle;
        }
    }
}
VOID AgxwG17RenderJournal(PAGXW_ADAPTER Adapter, USHORT Ddi, USHORT Reason, LONG Status, ULONG Where, ULONGLONG Detail)
{ (void)Adapter; (void)Ddi; (void)Reason; (void)Status; model.journal++; model.journal_where = Where; model.journal_detail = Detail; }
VOID AgxwG17RenderNoteLeafSkip(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Skipped, ULONG ValidSkipped, ULONGLONG FirstVa)
{
    (void)Adapter; (void)Process; (void)FirstVa;
    model.leaf_skip_notes++;
    model.leaf_skipped += Skipped;
    model.leaf_skipped_valid += ValidSkipped;
}
VOID AgxwG17RenderNotePartialLeaf(PAGXW_ADAPTER Adapter, ULONG StartIndex, ULONG Count, ULONG Valid, ULONGLONG FirstVa)
{ (void)Adapter; (void)StartIndex; (void)Count; (void)Valid; (void)FirstVa; }
VOID AgxwG17RenderPageTableChangedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, UINT Level)
{ (void)Adapter; (void)Process; model.pt_changed++; model.pt_changed_level = Level; }
BOOLEAN AgxwGetAllocationBindingIdentityLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle, uintptr_t *AllocationCookie,
    uint64_t *AllocationGeneration, enum agxw_direct_cache_class *CacheClass)
{ (void)Adapter; (void)AllocationHandle; *AllocationCookie = 0u; *AllocationGeneration = 0u; (void)CacheClass; return FALSE; }
const struct agxw_hardware_profile *AgxwHardwareProfile(PAGXW_ADAPTER Adapter)
{ (void)Adapter; return agxw_profile_lookup(AGXW_PROFILE_J813); }
VOID AgxwNoteUserUatProcessPageTableMutationLocked(PAGXW_ADAPTER Adapter, HANDLE KmdProcess, uint64_t MutationVa,
                                                   uint64_t MutationLength)
{
    (void)Adapter;
    model.mutations++;
    model.mutation_process = KmdProcess;
    model.mutation_va = MutationVa;
    model.mutation_length = MutationLength;
}
/* Process.c's: the process found by value in the list, then its ordinal (its
 * DirectBindingGeneration, never reused); 1 for a process the case left at
 * 0, as the stand-in always answered; 0 for a handle no live process has. */
ULONG64 AgxwProcessOrdinalLocked(PAGXW_ADAPTER Adapter, HANDLE ProcessHandle)
{
    for (PAGXW_PROCESS p = Adapter->ProcessList; p != NULL; p = p->Next)
        if ((HANDLE)p == ProcessHandle)
            return p->DirectBindingGeneration != 0u ? p->DirectBindingGeneration : 1u;
    return 0u;
}
VOID AgxwG17RenderJournalTwinExhausted(PAGXW_ADAPTER Adapter, ULONG ProcessTwins, ULONG ReserveInUse, ULONG64 ProcessId)
{
    (void)Adapter;
    model.twin_journal++;
    model.twin_journal_twins = ProcessTwins;
    model.twin_journal_in_use = ReserveInUse;
    model.twin_journal_pid = ProcessId;
}
BOOLEAN AgxwProcessPagingDmaTwinLocked(PAGXW_ADAPTER Adapter, HANDLE ProcessHandle, uint64_t *PhysicalAddress)
{ (void)Adapter; (void)ProcessHandle; *PhysicalAddress = 0u; return FALSE; }
