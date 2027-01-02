# SINGLE_PAGE fills and never-fail paging: failure modes

Written before the code (repo AGENTS.md). Scope: level-0 `UPDATE_PAGE_TABLE` in
`km/AppleAgxWddmPaging.c` on the J813 G17 render adapter, after boot 105's
0x10E/0xB (cause: `j813-4a-0x10e-cause-hunt.md`). Two changes:

- **A. SINGLE_PAGE.** CONTRACT.md §3.5/§4.7 define `AGXW_VAPROT_SINGLE_PAGE` as
  "repeat one physical page across the range". Honeykrisp binds its 64 KiB
  zero BO over 32 MiB that way (`hk_descriptor_table.c:136`). The KMD never
  implemented it: the linear allocation-range test (detail 11) refused the
  first leaf piece and dxgmms2 bugchecked.
- **B. Never fail a client process.** A level-0 update the KMD will not apply,
  in a guarded (non-system) process on a G17 adapter, is dropped: invalid AGX
  entries for every touched group, first-failure record, journal line,
  dropped-update counter, the process marked so its G17 submits are refused,
  and `STATUS_SUCCESS` to VidMm.

Each row: what goes wrong, what prevents it, and the E2E case that proves it
(`integration/agx-wddm-g17-paging`). "Not provable offline" rows say so.

## Where the fill's pages come from

The fill names Mesa's own zero BO, `dev->zero_bo`
(mesa `agx_device.c:1416-1425`, `agx_create_fixed_bo` → `agx_bo_create` →
`d3dkmt_bo_alloc`, `agx_device_d3dkmt.c:514-531`). It is a private
`D3DKMTCreateAllocation2` allocation: external type NONE, so no shared
handle (`agx_device_d3dkmt.c:378-450`). It is 64 KiB-rounded (383-389) and made
resident at 447. The G17 adapter reports exactly one segment, the
system-memory aperture (`AppleAgxWddmCaps.c:482-485`, 520). So the PFNs VidMm
puts into the fill's `UPDATE_PAGE_TABLE` are those of VidMm's residency
backing for that allocation, which `hAllocation` names.

The KMD cannot prove, from code, that those PFNs are not shared. On G17, VidMm
never calls MAP_APERTURE_SEGMENT (boot 105: `AgxwVaOpMap = 0`), so the KMD has
no ledger of the allocation's pages to compare against. What the KMD does
check:

- `DXGK_PTE.Zero` is clear. Zero=1 would be VidMm's own zero page, and the KMD
  reports `ZeroInPteSupported=0`.
- The segment normalises to 0.
- The PFNs are 4 KiB aligned and below 2^48.
- The four PFNs of a group are contiguous and 16 KiB aligned.

Read-only is forced (row W1), so even a hypothetical shared VidMm page could
only be read.

## A. The SINGLE_PAGE apply path

| # | Failure | Prevention | Case |
|---|---|---|---|
| P1 | Wrong PTE: groups are not identical (different PFNs or attributes), so "one page repeated" would actually map several pages and the fill would not be a repeat. | Every 16 KiB group must equal group 0 field by field (PFN of each subpage, valid, zero, cache_coherent, read_only, no_execute, large_page, segment, adapter index, page-size). The first difference drops the whole update. | `drop_sp_nonrepeating` |
| P2 | Wrong PTE: group 0 is not four contiguous 4 KiB PFNs, or is not 16 KiB aligned, so one AGX 16 KiB entry would grant neighbouring physical memory. | `agxw_pte_group_coalesce` on group 0 (contiguity, alignment, attribute equality). Failure drops. VidMm's Repeat flag (one PTE for all entries) gives four copies of one PFN, which is not contiguous, so it drops too. | `drop_sp_discontiguous`, `drop_sp_repeat_flag` |
| P3 | Offsets misread. VidMm's per-piece `AllocationOffsetInBytes` (0, or linear 0xB0000 for the upper piece) and its repeat encoding are inferred, not proven. | Offsets are never used to index anything. PFNs are validated, not offsets. The leaf transaction, which indexes allocation pages by offset + i × 16 KiB and would run past the 64 KiB BO, is never opened. Offset and size are only journaled and recorded. | `replay_lower_piece`, `replay_upper_piece` (offset 0 and 0xB0000) |
| W1 | The fill is writable. A single page aliased writable across 32 MiB lets one GPU write show up everywhere. | The KMD forces read-only: the encoder input has `read_only=1` whatever the client asked. The request is dropped unless every source PTE is ReadOnly, DriverProtection has neither WRITE_ONLY nor TIMESTAMP, and the encoded AGX PTE's permission decodes exactly to the UAT core's own read-only user protection (`ntasi_agx_uat_user_protection(read, !write)`). There is no "proven safe" escape. | `drop_sp_writable`, `drop_sp_write_only` |
| W2 | USC + SINGLE_PAGE gives an executable alias. | Allowed only if read-only (W1). `effective_driver_protection` canonicalisation still applies, and `USC` contradicting `NoExecute` drops. Mesa never sends it. | covered by W1 encode check |
| U1 | Use64KBPages piece (one 64 KiB entry per logical index). A valid 64 KiB entry repeated would repeat 64 KiB, not the 16 KiB unit the UMD asked for. | A valid Use64KB SINGLE_PAGE update is dropped (detail 20, SP_USE64K). An all-invalid one (eviction/unmap) applies as invalid entries. | `drop_sp_use64k`, `sp_use64k_invalid` |
| G1 | Partial 16 KiB groups (StartIndex or count not a multiple of 4) with hAllocation. Writing a whole AGX entry would map a neighbouring 4 KiB range the update does not cover. | The span test (detail 8) refuses, and the update drops to invalid entries for every touched group. This is not the G17 partial-leaf branch, which is only for allocationless updates. | `drop_sp_partial_group` |
| G2 | Interaction with the G17 partial-leaf branch (`hAllocation == NULL`). | SINGLE_PAGE apply needs `hAllocation`, so the branches are disjoint. An allocationless invalidation that carries the SINGLE_PAGE bit (an unmap) takes the ordinary path, where SINGLE_PAGE is irrelevant for invalid PTEs. | `overlap_destroy_unmap` |
| S1 | Shadows. A non-contiguous fill must never create a fallback shadow (2048 shadows; each also makes every G17 submit refuse SHADOW_PRESENT). | The single-page path never calls `AgxwPrepareAllocationLeafTransactionLocked`. A non-contiguous group drops (P2). `ShadowLive` is unchanged by every SINGLE_PAGE case. | all `sp_*` cases check `shadow_live == 0` |
| S2 | Stale provenance. The direct-binding registry keeps a key for the old mapping of a VA the fill now covers, or claims the fill PFN is a direct page of the fill allocation, which it is not linearly. | After commit the run is recorded non-direct. `AgxwDirectBindingApplyPageTableUpdateLocked` is called with no PTE image, so every page of the span loses any key. | `overlap_fill_over_map`, `overlap_chunk_over_fill` |
| S3 | Old per-page allocation bookkeeping under a fill that lands on an ordinary map. | Direct maps keep no per-VA allocation state except provenance (S2). Fallback records belong to allocation pages, not VAs, so an overwrite does not retire them, exactly as for an ordinary allocationless unmap today. They retire when that allocation is re-mapped or destroyed. | `overlap_fill_over_map` (direct map: provenance gone, no record exists) |
| S4 | Driver range. A fill or a drop overlapping `[0x10_0040_0000, 0x18_0000_0000)` overwrites driver objects in the hardware twin. | The same `agxw_leaf_update_driver_span` skip as every leaf write. An unplaceable span skips the whole hardware write. | `drop_driver_range_skip` |
| E1 | Evidence lost: journal ring overflow (64 entries). The fill lines scroll out before collection. | Besides the per-apply line, a persisted single-page summary in the Probe.c record set: applies, invalid applies, entries, lowest VA, highest VA end, first StartIndex/count, first PFN, PFN-cycle verdict bits. It is flushed at PASSIVE after each of the first 64 applies, then at powers of two. | `evidence_summary_persisted` |
| E2 | The summary is persisted inside DeviceLock (APCs disabled; registry writes not allowed there). | The persist runs in `AgxwBuildPagingBuffer` after `AgxwPagingUnlock`, like FailClosed's flush. | harness asserts registry writes happen with the lock free |
| E3 | The verdict misleads: a single-group fill (count 4) shows no repetition and would read as "cycle proven". | Verdict bits are separate: repeated (≥2 identical groups), single group, all invalid, dropped-not-repeating. | `sp_single_group` |
| R1 | Re-entrancy. The SHADOW_WRITER_ACTIVE retry re-runs `AgxwUpdatePageTable`, so the apply journals or counts twice. | The apply journal and summary are written only after commit, and commit happens once per BuildPagingBuffer. The retry path is only taken on `STATUS_DEVICE_BUSY` before any commit. | by construction (no case: single-page never opens a leaf transaction, so it cannot return DEVICE_BUSY) |
| R2 | Two SINGLE_PAGE updates race. | All paging runs under DeviceLock. The summary fields are written under DeviceLock. | by construction |

## B. The drop path

| # | Failure | Prevention | Case |
|---|---|---|---|
| D1 | Stale GPU access after a dropped unmap: entries left as they were keep access to freed memory. | Drops never "leave as is". Canonical and hardware get zero for every group the update touches. The span is rounded out to whole groups and clamped to the leaf, so even a refused SPAN has a defined write. | every `drop_*` case compares the twin before and after |
| D2 | A drop zeroes driver objects. | Driver-range skip (S4) applies to drops. If the VA cannot be placed (detail 9 with a wild VA), the hardware twin is not written at all. That keeps old entries for this one update, so safety then rests on D4 (submit refusal) and D6. The journal line says so (bit 61 = hardware twin skipped). | `drop_va_unplaceable` |
| D3 | Counter not persisted, or persisted only in memory. | `PagingDroppedUpdates` is in the Probe.c record set and is flushed (ZwFlushKey) at PASSIVE after unlock on the first 16 drops and at every power of two. The harness reads the persisted registry value, not adapter memory. | every `drop_*` case: persisted `AgxwPagingDroppedUpdates` |
| D4 | Submit gate missed: a VM with dropped binds still reaches the GPU. | `AgxwG17RenderSubmitLocked` refuses right after the LOST check, before the header, the job open, the hand-off rebind or the pending queue, when the submitting VM's process (`vm->Process`, or the context's device process if the VM is unassigned) has drops. The mark is per process, so every device of the process and every device created later in it is covered. | every `drop_*` case: next submit `BINDS_DROPPED` |
| D5 | The refusal line does not say why. | `SUBMIT/BINDS_DROPPED`: status = the process's dropped count; detail = first dropped VA [41:0], its detail [49:42], op [55:50], flags [59:56]. | `drop_*`: decoded refusal names the first drop |
| D6 | Work already queued or running when the drop happens. VidMm needs the address space idle for page-table updates (`PageTableUpdateRequireAddressSpaceIdle`, `AppleAgxWddmProfile.c:90`), so this should not happen. | If a VM of the marked process is in flight or has pending generations, the drop treats it like fix 1c's PDE re-assert failure (`km/AppleAgxWddmUnifiedRender.c`, formerly `G17Render.c:1688-1699`): fault the running fence, drop outstanding work, adapter lost. | not reachable offline without a running job; by construction |
| D7 | The first-failure record is overwritten by later updates (diagnostics on: every `AgxwCaptureUpdate(FALSE)` rewrites the shape) or by later drops. | `PagingFailureLatched` freezes the shape at the first drop or failure. Only a fatal kept failure may replace it. The persisted detail comes from `PagingFailureLatchedDetail`. | `drop_record_first_kept` |
| D8 | Journal overflow from a drop storm, or a registry write per drop. | Drop lines: every process's first drop (the one its refusals name), the first 16 per boot, then powers of two of the adapter count. Registry: the whole record once (first drop, flushed); after that one DWORD (`AgxwPagingDroppedUpdates`) per drop, flushed for the first 16 and at powers of two. The persisted counter is exact after every drop. | `drop_storm_rate_limit` |
| D9 | A drop is applied to the system/paging process or an allocationless VidMm-internal update, hiding a real KMD bug. | Drop needs a G17 adapter, level 0, hProcess valid and non-system (`AgxwG17RenderGuardedProcessLocked`), and a droppable detail/status (list below). Everything else keeps today's behaviour. | `kept_system_process` |
| D10 | Dropping where KMD state is not trustworthy. | Statuses that poison (INVALID_DEVICE_STATE, DEVICE_NOT_READY, DEVICE_REMOVED, IO_TIMEOUT, INTERNAL_ERROR) and DEVICE_BUSY (the shadow-writer retry) are never dropped. | `kept_device_busy` (by inspection), see kept list |
| D11 | The drop's own write fails (no hardware twin can be prepared: reserve exhausted, or the twin preflight refuses ≥191). | Then nothing was written and the original failure is returned (kept). This is the only resource-exhaustion case that stays a failure. | `kept_twin_unavailable` |
| D12 | A drop of a leaf write where the canonical copy is VidMm's restore source. | Canonical gets the same zero as hardware, so a table restore cannot resurrect an entry. | every `drop_*` case checks canonical |
| D13 | Wrong process marked. | The mark goes on the `AGXW_PROCESS` named by `Update->hProcess`, after `AgxwProcessHandleValid`. A clean process in the same run keeps 0 and its submit passes the gate. | `clean_process` |
| D14 | The mark never clears. | That is intended: the process's VA space has a hole VidMm does not know about. A new process starts clean. | `clean_process` |
| D15 | The DriverProtection check (detail 5) fires at level 1/2, where VidMm only propagates the leaf's bits into new directory updates. It is client-reachable (UMD bits) and not droppable at level 1/2. | DriverProtection is validated only at level 0. Directory entries are encoded with zero protection (`AgxwPrepareTableEntries`), so the bits were never used there. | `level1_unknown_protection_applies` |
| D16 | `STATUS_GRAPHICS_ALLOCATION_BUSY` is believed legal. | It is not, on dxgmms2 26100.9168 *(archived external log `HARDWARE-ITERATIONS.md:3942-3945`, not in this repository)*. The comment at FailClosed is corrected. Kept failures still return it (no better status exists), and each kept case is listed with whether a client can reach it. | n/a |

### Droppable (level 0, client process, G17)

Details 3 FLAGS, 5 PROTECTION, 6 PARTIAL_CLEAR, 8 SPAN, 9 VA, 10 ALLOCATION,
11 ALLOCATION_RANGE, 16 LEAF_64K, 17 LEAF_4K, 19 PARTIAL_LIVE, the leaf
semantics 161-179 and 183, and the new single-page details 20 SP_USE64K,
21 SP_MIXED, 22 SP_NOT_REPEATING, 23 SP_NOT_CONTIGUOUS and 24 SP_WRITABLE.
Detail 183 cannot be reached for a leaf entry, because the address
normalization refuses a PFN at or above 2^48 first (detail 17). Statuses:
INVALID_PARAMETER, INVALID_HANDLE, NOT_SUPPORTED, DATATYPE_MISALIGNMENT,
CONFLICTING_ADDRESSES, DATA_ERROR, INSUFFICIENT_RESOURCES and
OBJECT_NAME_COLLISION. Each is a refusal of the input or a failure to obtain
a fallback shadow. In every case the leaf transaction was aborted before
anything was published.

### Kept (failure returned to VidMm)

No status VidMm tolerates exists for these. Each still returns
`STATUS_GRAPHICS_ALLOCATION_BUSY`, which bugchecks.

| Kept failure | Why dropping is unsafe | Client-reachable? |
|---|---|---|
| Page-table twin reserve exhausted (4096 adapter-wide, `AGXW_PAGE_TABLE_TWIN_RESERVE_CAPACITY`) at level 1 (new leaf) or level 0 (detail 12) | No twin exists to write an invalidation into. Level 1 would also need a subtree drop. | **Yes** (pre-existing). Twins are freed only at DestroyProcess, so mapping a small BO every 32 MiB about 4100 times exhausts them. |
| Drop write cannot get its twin (D11) | Same reason. | Yes, through the same exhaustion. |
| Level 1/2 refusals: FLAGS, 64K_LEVEL, SPAN, STAGING, TABLE 181-190, SHADOW | An invalid PDE drops a whole subtree, driver leaves included. Fix 1c's re-assert covers only VMs with an open job. | No. These are VidMm-formed. The one client-controlled input, DriverProtection, is now ignored above level 0 (D15). |
| Level-2 root preflight (poisons the adapter) | The process's root identity, which the TTBAT publish relies on, is inconsistent. A per-process version would also need SetRootPageTable to honour the mark, so it is not a local change. Left as is. | No. It needs KMD root state to disagree with VidMm. |
| HEADER (1) and PROCESS (2) | There is no table to write, or no process to mark. | No (VidMm-formed). |
| INITIAL_PTE (7), CHILD_SHADOW (14), INITIAL_ENCODE (15) | The paging process's own table mapping. | No (system process). |
| Poison statuses (INVALID_DEVICE_STATE, DEVICE_NOT_READY, DEVICE_REMOVED, IO_TIMEOUT, INTERNAL_ERROR) | KMD state is not trustworthy. | No. |
| DEVICE_BUSY (shadow writer or display active) | This is the retry contract, not a refusal. | No on G17: every submit is refused while a shadow is live, and there is no display. |
| Any refusal for the system process, or with hProcess NULL | This is not a client, and a drop would hide a KMD bug. | No. |
| Any refusal on a non-G17 (G14) adapter | Unchanged by this fix: there is no G17 submit gate there. | Yes, on G14 (pre-existing, out of scope). |
| Entry-level checks: NULL arguments, IRQL, pDmaBuffer NULL for a non-CPU update, adapter not ready | dxgkrnl or VidMm contract violations. | No. |
| MAP/UNMAP_APERTURE_SEGMENT, FLUSH_TLB(NULL), unknown operations | VidMm-formed. Unused on G17. | No. |
| TRANSFER, VIRTUAL_TRANSFER, VIRTUAL_FILL internal failures | Residency operations. Their internals were not analysed here. | **Unknown.** They follow residency the client drives (memory pressure, allocation lifetime). |

## Telemetry (0.19.17.0; persisted with the record, decoded by decode-ddi-journal.py)

| # | Failure | Prevention | Case |
|---|---|---|---|
| T1 | A shadow made just before a crash is lost: the counters only live in memory. | The first shadowed group's VA, hAllocation and process, plus the cumulative leases, live shadows and shadowed groups, are persisted after unlock with ZwFlushKey. Later shadows persist for the first 64 groups, then at powers of two. | `telemetry_shadow_first` |
| T2 | The group counters misattribute cache class. | The class is the one the direct-binding registry resolves per update: `AgxwGetAllocationBindingIdentityLocked`, from `AGXW_ALLOCATION.Plan.cached`. Allocationless updates count as "no class". | `telemetry_groups_split` |
| T3 | Telemetry changes behaviour. | Counters and writes only. No shadow decision reads them. | every case |

## Overlap cases (Mesa create and destroy, hk_descriptor_table.c:79-121, 195-215)

| Case | Expected hardware table |
|---|---|
| `overlap_chunk_over_fill`: fill (8016+176, then 0+8016), then an ordinary RW 256 KiB map at StartIndex 8016, 64 entries | 8016-8079 (groups 2004-2019) hold the chunk's RW PTEs. 8080-8191 and the whole upper leaf keep the RO fill PTE. No drop, counter 0, submit passes the gate. Provenance for 2004-2019 is the chunk's. |
| `overlap_chunk_unmap`: allocationless invalid 8016+64 | Groups 2004-2019 invalid, rest of the fill unchanged, no chunk provenance. |
| `overlap_fill_over_map`: a fill over entries holding an ordinary map | Every covered entry is the RO fill PTE. The old map's provenance is gone. |
| `overlap_destroy_unmap`: allocationless invalidations of both pieces | Every entry in both leaves invalid. No provenance. Counter 0. |

None of these four may drop. A drop there means Mesa's create or destroy path
would trip the submit refusal by design.
