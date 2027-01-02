# Zero-copy UMA memory backing — implementation plan (AppleAgxWddm)

> [!NOTE]
> **Historical design record (superseded on unified adapters).** On
> `unified-windows` HEAD (`DriverVer 0.1.999.0`, WDDM 2.4 `0x9006` / opt-in
> 2.5 `0xA00B`, unified display+render PR #310/#311, `AgxwStartMode=2`),
> **Pure Dynamic UMA** (dynamic VidMm backing in Segment 1 with zero static
> firmware VRAM carveout) is the default on unified M1–M6 adapters. The legacy
> AGBP v1 resource-15 pool described in the note below remains on legacy
> `NTAS0024` G13/G14 configurations; see [`README.md`](README.md) and
> [`CONTRACT.md`](CONTRACT.md).

STATUS (2026-08-14 legacy AGBP note): the direct-only design below was
disproven by live WDDM 2.0 paging
evidence. Direct native leaves remain zero-copy, but Microsoft permits VidMm to
return fragmented 4-KiB PTEs. The production fallback now maps the authenticated
AGBP v1 resource-15 reservation at StartDevice. Its data extent is divided
into fixed, disjoint cached and noncached physical halves, each mapped once
with its matching CPU attribute; no PFN exists in both aliases. Every VidMm,
firmware, RTKit and context/queue backing request keeps its original cache
class and takes one native-16K bitmap range lease from the matching half.
Records retain PFN/MDL identity only; two adapter scratch windows are mapped
and unmapped under DeviceLock for individual VidMm-source copies. Stop retains
the pool, and Remove refuses to unmap until allocations, internal GPU objects,
submissions, display owners, leases and scratch slots are all drained. Runtime
paging and queue creation perform no physical-page or mapping-address
allocation.

Original design context: the compute-execution hang was the
working set not reaching the GPU-visible shadow (0.1.157 narrowed the sync);
the full-coverage sync (0.1.167) proved it (submits complete) but copies the
GLOBAL allocation list every submit (~55-75k pages/run) — unusable. The right
fix is zero-copy: no shadow at all.

## Headline
The driver ALREADY requires 64K-aligned, physically-contiguous VidMm pages for
every allocation: `info->Alignment = AGXW_WDDM_LARGE_PAGE_SIZE`, segment
`Flags.Use64KBPages=1` (AppleAgxWddmCaps.c:374-378), sizes 64K-rounded
(core/agxw_memory.c:92-94). So every 16K UAT leaf already sits inside a
contiguous 64K run of the SOURCE pages. The shadow solves a 4x4K-discontiguity
problem the 64K contract already eliminated. Encode UAT leaves from the SOURCE
physical addresses and delete the shadow. No new WDDM mechanism needed. Cache
coherency needs NOTHING — the firmware/ring path already does this (CPU MmCached
+ GPU shared attridx=2, coherent, only KeMemoryBarrier; no KeFlushIoBuffers in
the submit path). AGX shared mappings are IO-coherent with CPU caches (Asahi
PROT_GPU_SHARED). The core encoders already exist and are already used in the
`!HasPlan` branch:
- agxw_pte_expand_64k (`core/agxw_paging.c`): 64K source -> four 16K UAT
  PTEs at pa+i*16K; enforces 64K alignment.
- agxw_pte_group_coalesce (`core/agxw_paging.c`): 4x4K path; enforces 4x4K
  contiguity + attribute uniformity; all-invalid -> 0 (unmap).

## The change (leaf encoding)
- AgxwPrepareLeafEntries64K (Paging.c:1866-1879): the HasPlan branch calls
  AgxwPrepareAllocationLeafShadow64KLocked. Replace with source encode:
  validate + `agxw_pte_expand_64k(&pte, Update->DriverProtection, &Staged[i*4])`.
  (`pte` is already normalized to the source PA by AgxwNormalizeDxgkPteLocked.)
- AgxwPrepareLeafEntries (4K path, Paging.c:1934-1944): HasPlan branch calls
  AgxwPrepareAllocationLeafShadowLocked. Replace with
  `agxw_pte_group_coalesce(group, 4, Update->DriverProtection, &Staged[i])`.
  A valid-but-discontiguous group => contract violation: refuse
  STATUS_DATATYPE_MISALIGNMENT (fail fast; NEVER silently copy).
- KEEP the per-allocation range/protection validation currently in
  AgxwPrepareOneAllocationShadowPageLocked (Memory.c:573-627: zero/segment/
  large_page, AGXW_VAPROT_WRITE_ONLY vs read_only, AGXW_VAPROT_USC vs
  no_execute, attribute uniformity) — extract into AgxwValidateAllocationLeafLocked
  that touches no shadow state.

## Remove the shadow coherency bracket
- Submit (AppleAgxWddmSubmit.c): delete AgxwSyncAllocationsToShadowLocked call
  (~2402), AgxwSubmitSyncPlanForGpuLocked, AgxwSubmitSyncComputeExecutablesLocked,
  AgxwSubmitApplyShadowRangeLocked, the attachment-set walker (~1090-1175), and
  the AgxwAcquire/ReleaseAllocationShadowSubmission gate. Keep the KeMemoryBarrier
  before ring publication.
- Completion (AppleAgxWddmCompletion.c:618-643): delete AgxwSyncAllocationsForCpuLocked
  call + its cancel-on-failure dance.
- Display (AppleAgxWddmDisplay.c:190-198): delete shadow-preferred copy; the
  aperture-mapping fallback below reads identical bytes.

## Delete (Memory.c unless noted)
Shadow machinery: AGXW_ALLOCATION_SOURCE_ALIAS + Source alias helpers (259-340);
AgxwMemoryShadowBackingAllocate/Release (139-232); Copy source<->shadow (342,393);
AgxwPrepareOneAllocationShadowPageLocked (444, minus moved validation);
Find/Sync/Mark shadow-physical (736,787,809); AgxwSyncAllocationsForCpuLocked (837);
AgxwSyncAllocationsToShadowLocked (891); Acquire/Release shadow submission (947,989);
CopyAllocationShadowToBuffer (1003); allocation fields ShadowBacking/ShadowPages/
SourceAliases/ShadowPageCount (58-61) + create/destroy (1353-1406,1718-1752);
adapter fields AllocationShadowStaging (AppleAgxWddm.h:601), submission event/owned/
timeout trio, shadow counters + diag blob fields (Caps.c:452-459, bump
AGXW_PAGING_DIAGNOSTICS_VERSION). Rewrite AgxwPrepareAllocationLeafShadow{,64K}Locked
-> AgxwPrepareAllocationLeaf{,64K}Locked (validate + core encoder).

## Keep
MapApertureSegment ledger (resolves aperture PTEs; display read source). Page-table
hardware twins (Paging.c:817-946, 796): control-plane metadata, no 64K contract,
stays under CPU_VIRTUAL. tlbi_asid on FLUSH_TLB (Paging.c:2465-2548) is now
SAFETY-CRITICAL (prevents use-after-free of recycled PFNs) — already implemented.

## Also
Set seg->Flags.CpuVisible=1 in AgxwQuerySegment4 (CONTRACT.md:828 requires it;
currently unset).

## Order (each step bootable)
1. Telemetry: count valid 4K-vs-64K allocation leaf updates (expect 4K==0). One
   boot confirms the 64K contract before deleting shadow. + set CpuVisible.
2. Extract AgxwValidateAllocationLeafLocked + host tests (tests/AgxwPagingTests.c):
   64K expansion to source PA; refuse discontiguous valid 4K group.
3. Atomic switch: rewire Paging.c:1868/1935 to direct encode; remove submit
   bracket + completion sync + display shadow-read; delete Memory.c machinery;
   bump diag version.
4. HW: vkcompute round-trip (CPU-write->dispatch->CPU-read, no sync counters),
   render smoke, DWM; re-measure post-render copy TIMEOUT (shadow serialization
   was a confounder).

## Fallback (only if HW shows VidMm violating 64K min — do NOT resurrect shadow)
Driver-carved CPU-visible MEMORY segment: MmAllocateContiguousMemorySpecifyCache
at start; advertise DXGK_SEGMENTDESCRIPTOR4 Flags.CpuVisible=1, Aperture=0,
BaseAddress/CpuTranslatedAddress = range base; VidMm suballocates; CPU maps via
CpuTranslatedAddress, UAT maps base+offset — same pages, still zero-copy.
