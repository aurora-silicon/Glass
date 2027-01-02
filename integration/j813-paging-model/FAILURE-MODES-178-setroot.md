# Failure modes: SetRootPageTable charges one process, not the adapter (REFUSALS-FATAL bug 4, boot 178)

Written 2026-11-21 13:56 EST, before the cases (`setroot-cases.c`) and before the code.

## What is being changed

On boot 178 (GPU work off) dwm and the off-screen test both reach DxgkDdiSetRootPageTable for every context. Any of the poisoning stages of `AgxwSetRootPageTable` (km/AppleAgxWddmProcess.c) latches `PagingPoisoned` through `AgxwSetRootFail`. Poisoned, the adapter refuses user flips (Render.c:489-491), context-switch fences (Submit.c:6510-6518), K4 submits (Submit.c:8396) and new contexts (Context.c:141). One process's root then costs every process its device, and dwm loops through TDRs.

The three stages boot 178 did not exclude:

- desired-empty: a SetRoot before the process's first level-2 publish (`process->RootPhysicalAddress == 0`);
- entry count: `NumEntries` other than the root's own entry count;
- backend: `AgxwG17RenderSetRootLocked` refusing NOT_READY (the VM has no assigned TTBAT slot, context or empty root) or PUBLISH_FAILED (the first publication finds the TTBAT slot taken).

The required shape (the coordinator): a failure about one process's root costs that process its device, not the adapter. Desired-empty binds the empty root twin. An entry count other than ours, a backend NOT_READY and a PUBLISH_FAILED mark the process. Adapter poison stays only where the adapter's own state is broken. Every converted refusal keeps a counter that survives to the end-of-boot read.

DxgkDdiSetRootPageTable returns nothing (Microsoft's DDI page lists no return value), and the targeted context is idle while its root is updated. A failure the driver cannot report has to show later, on that context's own work: its submits are refused with the per-device error. That is the existing process mark (`AgxwProcessNoteDroppedUpdateLocked`), which `AgxwG17RenderBindsDroppedLocked` reads at every G17 submit.

The order of badness (R0): 1. GPU, display or CPU access to memory Windows took back or gave to someone else; 2. a system stop; 3. one process losing its device; 4. an unnecessary refusal.

## S. Ways the change can fail

### Desired-empty (S1-S7)

- S1. The SetRoot still poisons the adapter (today's behaviour), or it is ignored: nothing published, the process not marked, and the GPU later walks whatever TTBAT held. Wanted: the empty root twin bound and published, success, the adapter not poisoned.
- S2. VidMm's raw root page is published instead of a twin. The GPU then walks a page Windows may reuse for anything (R0 1). Wanted: what is published is a driver-owned twin from the reserve, zeroed, owned by and recorded as the root of exactly this process.
- S3. The empty twin is taken twice for the same root: a second SetRoot (another context of the process, or the same one again) takes a second reserve record, and a later level-2 UPDATE fills only one of them. Wanted: the second SetRoot publishes the same twin, the reserve's use unchanged.
- S4. The empty root names a page that already has a twin of another process (that process's root, or a recycled page). The other process's twin is published for this one, rebound or claimed (R0 1, and the other process's root touched). Wanted (corrected 2026-11-21 14:05 EST to rule B's established answer, cases.c o1, which the first version of this line contradicted): what this process gets is its own fresh empty twin, never the other's; the other twin unchanged; the adapter not poisoned; this process not marked.
- S5. No empty twin can be had (the reserve exhausted): the adapter is poisoned, or something is published anyway. Wanted: nothing published, the process marked (rule B's existing outcome), the adapter not poisoned.
- S6. The geometry check (`process->RootEntries != root_entries`, alignment of the desired root) runs on the empty desired root and poisons it, since a process before its first level-2 publish has `RootEntries == 0` as well.
- S7. The bound is not counted, or counted where the end-of-boot read cannot find it.

### Entry count (S8-S12)

- S8. A NumEntries other than ours still poisons the adapter.
- S9. The process is not marked: its later submits run against a root whose size VidMm and the driver disagree on. Microsoft's description of NumEntries (DXGKARG_SETROOTPAGETABLE) has the GPU fault on any top-level index at or above it; the J813 root decodes a fixed count, so a smaller count cannot be honoured and a larger one names entries it cannot decode.
- S10. Something is published before the mark (a partial publication), or the root of the process's other VM is changed.
- S11. The wrong process is marked: the check runs before the context's VM and process are known, so no process can be named; or it marks by a stale or guessed VM.
- S12. The mark is not counted, or the counter or its journal line is lost before the end-of-boot read.

### Backend NOT_READY and PUBLISH_FAILED (S13-S19)

- S13. Process.c cannot tell NOT_READY or a taken slot from the adapter-wide failures: today `AgxwG17RenderSetRootLocked` returns STATUS_INVALID_DEVICE_STATE for "no G17 state" and for NOT_READY alike, and STATUS_DEVICE_HARDWARE_ERROR for "session lost" and for PUBLISH_FAILED alike. Either everything is charged to the process (a lost session then looks like one process's problem while every other process keeps submitting into a dead session), or everything poisons (today).
- S14. NOT_READY or a taken slot still poisons the adapter.
- S15. The process is not marked, so its later submits run with TTBAT naming nothing, an old root, or a slot that is not its own.
- S16. A taken slot is overwritten (the first publication replaces what is there). The slot may name another live VM's root or a destroyed device's empty root that a retained job still walks (R0 1). Wanted: the slot unchanged.
- S17. PUBLISH_FAILED is taken as one reason. `agxw_g17_boot_publish_context` and `agxw_g17_boot_replace_context` fail for three causes: the slot taken (ERR_BUSY: one VM's slot), the session not usable (not running, faulted, a CPU crashed: the adapter's own state) and the firmware not releasing the handoff lock (the adapter's own state; the boot session is faulted by it). Charging the last two to the process leaves the adapter running GPU work into a dead session.
- S18. The status that separates the classes collides with another return of the backend, so a lost session is classified as one process's.
- S19. The two marks are not counted separately, or their counters or lines are lost before the end-of-boot read.

### A marked process, and every other process (S20-S25)

- S20. The marked process's next submit is not refused, or is refused with an adapter-wide status, or the refusal path can bugcheck. Wanted: `AgxwG17RenderBindsDroppedLocked` refuses it with STATUS_INVALID_DEVICE_STATE (the per-device error the dropped-update mark already uses).
- S21. Another process's submit is refused (the mark lands on the wrong process, or on the adapter).
- S22. Another process's root changes: its TTBAT slot written, its root twin rebound, released or published for the marked process (R0 1).
- S23. A marked process's in-flight work is faulted or the session lost (an unnecessary refusal of other work, R0 4). The context is idle by the DDI's contract, and a refused SetRoot leaves TTBAT as it was.
- S24. A converted path leaves the device lock held, or returns without its trace terminal (SetRootLastStage stays ENTRY).
- S25. The success counter `SetRootSuccesses` counts a mark, or `SetRootFailures` does not count it.

### What must still poison (S26-S28)

- S26. A broken adapter state stops poisoning: the G17 session lost, the session unusable at a first publication, the context's VM not in the VM table, the VM's process not in the process list. Each is the adapter's own bookkeeping or hardware, not one process's root; with no poison every process keeps submitting into it.
- S27. The kept poison stages are reported without the reason they are the adapter's (each needs one line in the report).
- S28. A kept stage is reachable on the boot-178 path after the change (the report says which are excluded and why).

### Counters and the end-of-boot read (S29-S31)

- S29. The counters live in the adapter structure, whose size is pinned (`_Static_assert(sizeof(AGXW_ADAPTER) == ...)`) and which another worker is changing: the build breaks or two branches collide. Wanted: the counters in the G17 render state, which has no pinned layout.
- S30. The counters are written only to the 64-entry journal ring, and a long boot pushes the lines out before the end-of-boot read. Wanted: the counts written as driver-key values by the journal's own writer (`AgxwG17RenderFlushJournal`), and the marks also journalled at counts 1, 2, 4, ... (desk for the registry write; the harness reads the counters and the journal lines).
- S31. A journal line is written with the device lock held in a way that does registry I/O under the lock. `AgxwG17rRecord` defers the write to a worker when APCs are disabled (desk).

Lines marked (desk) cannot be driven by the harness; they are read.

## Cases (setroot-cases.c, the seventh program `setroot` since the rebase onto 6a843137)

The program compiles the paging program's code (the real Paging.c and Process.c functions) with the real `AgxwG17RenderSetRootLocked`, `AgxwG17RenderBindsDroppedLocked` and `AgxwG17rState` of `km/AppleAgxWddmUnifiedRender.c` *(formerly `km/AppleAgxWddmG17Render.c`)*, copied by name. The G17 render state and the boot session's TTBAT are stand-ins carrying the members those functions read; model.c's stand-ins of the two G17 functions are renamed away for this program only.

- s1 desired-empty, a system-memory root page with no twin: S1, S2, S6, S7, S24, S25.
- s2 desired-empty, a second SetRoot of the same root: S3.
- s3 desired-empty on another process's root page: S4, S22.
- s4 desired-empty with the reserve exhausted: S5.
- s5 entry count one more and one fewer than ours: S8-S12, S20-S22, S24, S25.
- s6 backend NOT_READY: S13-S15, S19-S22.
- s7 PUBLISH_FAILED, the slot taken: S13, S14, S16, S19-S22.
- s8 the adapter's own state broken: the session lost, the session unusable at a first publication, the VM not in the table: S17, S18, S26.

## V. AgxwG17ReserveVa=0 refused on the G17 unified adapter

Written 2026-11-21 15:00 EST, before the cases v1-v4 and the code. The coordinator's ruling: the rule the model rests on, "the GPU walks no system process's tables", must not hang on an operator's registry value. Today it rests on the job open's reservation check (G17Render.c, `RequireReservation`: a job opens only for a process whose driver-range reservation succeeded; system processes never get one, Process.c), and `AgxwG17ReserveVa=0` turns that check off. On the J813 unified adapter the start refuses a present 0, closed and journalled. Absent or nonzero is unchanged, and so are the render-only G17 start mode and the legacy backend.

- V1. A present 0 on a unified adapter still starts with the check off (today), so a system process's job can open and the GPU walk its tables.
- V2. The refusal is not closed: a line is journalled but the start goes on, or the start returns success.
- V3. The refusal is not distinguishable at the end-of-boot read: there is no journal line, or the status is shared with another start failure. STATUS_DEVICE_CONFIGURATION_ERROR, for example, is already the root-bits failure of the same function.
- V4. The journal line is lost: it is recorded before the journal is initialized or before the render state is published, so the flush finds no state, or it is recorded where the flush is deferred and never written.
- V5. An absent value or a nonzero value is refused: an adapter that does not start for no reason.
- V6. The value read is stale. The existing block reuses one variable across its reads (AgxwG17IdleServiceMs is read first), so an absent AgxwG17ReserveVa could be taken as present, or a failed read as 0.
- V7. The legacy backend refuses a 0 or changes its meaning. The ruling keeps it as it is; it never reads the value (desk: the value has one reader, the G17 start).
- V7b (the coordinator, 2026-11-21 15:05 EST, after cf381aa7: "every J813 G17 start that can open a job refuses a present 0, render-only included"). The render-only G17 start on the J813 still honours a present 0, so its jobs open with the check off; or it refuses an absent or nonzero value.
- V8. The guard is weakened on the refusal path: `RequireReservation` is left FALSE in the render state, which is retained until reboot.
- V9. The refusal comes after hardware the start cannot leave safely. `AgxwG17RenderInitialize` runs after the firmware boot (AppleAgxWddm.c:1489), so the refusal takes the same failure path as its other failures (AgxwUnifiedStartFailedAfterArm, firmware retained). Refusing before the boot would need AppleAgxWddm.c, which is not this worker's file (desk).
- V10. A value that is not a DWORD: the reader answers FALSE, which means absent, so the check stays on (desk).

Cases (the setroot program, rule V). The start's check is copied by name from G17Render.c and run against stand-ins of the driver-key reader and of the unified-owner predicate:

- v1 unified, present 0: refused with AGXW_G17_RESERVE_VA_OFF_REFUSED, a START RESERVATION line carrying that status, the check left on, the value read by its name (V1-V4, V8).
- v2 unified, absent: starts, the check on, no line. The stand-in reader writes 0 into its output even when it answers absent, so a check that reads the output without the answer refuses (V5, V6).
- v3 unified, present 1 and 7: start, the check on, no line (V5).
- v4 the render-only J813 start, present 0: refused like v1 (V7b; until cf381aa7 this case wanted the switch kept). v4c the same start, present 1: starts with the check on (V7b).
- v4b the legacy flag set (AgxwUsesAgx3Backend false), present 0: goes on with the check off, as before, no line (V7).

## N. A NumEntries below ours is honoured (the coordinator's ruling on open point 3)

Written 2026-11-21 15:12 EST, before the cases s5b-s5e and the code, on codex/j813-one-tree 6a843137 with Paging.c's helper `AgxwRootTwinInvalidateFromLocked`. This supersedes S9 for a count below ours.

The ruling: force the root twin's entries at or above NumEntries invalid, destructive included. A root that grows again is a new table from VidMm, with its own first UPDATE. NumEntries 0 publishes an empty root, counted, not a mark. More than ours stays a mark, with the count journalled. Neither Microsoft page treats 0 specially: the DXGKARG_SETROOTPAGETABLE page has the GPU fault on a top-level index "greater or equal this value", and the DxgkDdiSetRootPageTable page says nothing about the count.

- N1. A smaller count is still marked (today, since bug 4's first fix): the process loses its device for a legal shrink.
- N2. The count is taken but the entries at or above it stay valid in the published twin. The GPU then walks tables VidMm has dropped from the root, possibly pages Windows has reused (R0 1).
- N3. The entries below the count are changed, or the wrong twin is written: another process's root, a twin that is not the one published, or VidMm's page.
- N4. The forcing comes after the publication, so TTBAT names the twin while it still holds the dropped entries. Wanted: forced before the backend publishes. (Whether the GPU's translation cache keeps them is boot 2's, beside M3.)
- N5. NumEntries 0 is marked, or poisons, or publishes a root with any valid entry. Wanted: every entry invalid, published, counted as honoured.
- N6. The helper refuses (the twin is not this process's root, or a page-table transaction is open), and the root is published with its entries anyway. Wanted: not published, and the process marked with the entry-count mark, since the count cannot be honoured. (desk: by the time SetRoot publishes, the twin is always a root of this process (resolved as ROOT, recorded, bound empty, or the desired root), and no transaction is open.)
- N7. A count above ours is honoured or ignored. Wanted: the mark, counted and journalled (s5 as before).
- N8. What Windows passed cannot be read at the end of boot. Wanted: three driver-key DWORDs beside the four, written by the journal's writer: AgxwSetRootEntryCountHonoured (honoured shrinks), AgxwSetRootLastNumEntries (the last NumEntries a SetRoot carried, the SetRoot trace's own value) and AgxwSetRootEntriesValidWhenForced (entries valid when forced invalid, summed). A nonzero valid-when-forced is a finding: the shrink is made urgent, so the write is flushed.
- N9. The valid-when-forced count is wrong: it counts entries below NumEntries, or invalid entries, or loses a shrink whose publication then fails (the entries are destroyed either way, so they are counted when forced).

Cases:
- s5 NumEntries 9: the mark, as before (N7).
- s5b NumEntries 7: honoured. Published, entry 7 invalid, not marked, not poisoned, counted, B's submit allowed (N1, N2, N4).
- s5c NumEntries 1: honoured. Entries 1 to 7 invalid, entry 0 kept (N2, N3).
- s5d NumEntries 0: an empty root published, counted, not a mark (N5).
- s5e entries 0 to 7 valid before a shrink to 3: entries 0 to 2 kept, 3 to 7 invalid, valid-when-forced equal to 5 (N2, N3, N9).
