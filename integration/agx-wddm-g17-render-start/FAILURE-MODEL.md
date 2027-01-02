# G17 render start through dxgkrnl: failure model

Written before the km glue (checkpoint 2b/2c). Scope: `AgxwStartMode = 'G17R'` on J813
(`AGXW_START_MODE_G17_RENDER`). Every G14 path must keep its behaviour. Nothing here
has run on hardware.

How to read each item:
- **Failure**: what breaks.
- **False pass**: how it could look as if it worked.
- **Evidence**: what the persisted state shows on the first boot.

Unless an item says otherwise, the evidence lives in the driver key:
- `AgxwG17DdiJournal`. Decode it with `decode-ddi-journal.py`.
- The existing `AgxwG17Boot*` and `AgxwG17Job*` values.

Journal reason names below are in `SMALL_CAPS`.

## S. Render-only start (dxgkrnl finishing StartAdapter)

**S1. QueryAdapterInfo answers the wrong segment model.**
- Failure: SEGMENT4 still counts two segments, or still requires a backing pool, so StartAdapter fails (Code 43).
- False pass: none. A start failure is visible.
- Evidence:
  - No `START` entry, and `AgxwG17BootOutcome` = RUNNING. The firmware came up but dxgkrnl rejected the adapter.
  - `QUERY_SEGMENT` entry shows `detail` = segment count (must be 1).

**S2. System process, device or paging context refused by a G14 readiness gate.**
- Failure: the gate still reads `HardwareState.started`, `UserUat.kernel_root_configured` or `BackingPoolReady`.
- False pass: none. StartAdapter fails, or the first paging operation does.
- Evidence:
  - G14 traces (`AgxwAdmission*`, CreateContext trace) report `DEVICE_NOT_READY`.
  - The journal has `START` but no `QUERY_SEGMENT`.

**S3. Root entry count disagrees with the level descriptor.**
- Failure: VidMm sizes the root for 64 entries (6 index bits, from the profile) while UPDATE_PAGE_TABLE / SetRootPageTable still validate 8. Every root update is refused.
- False pass: if the setter fires on a G14 boot, a G14 root would accept 64 entries. A G14 trace would still look normal until a high VA is mapped.
- Evidence:
  - `START` entry `detail` = root index bits. Must be 6 on J813; G14 never writes the journal.
  - SetRoot trace stage `ARGUMENT` / `ENTRY_COUNT`.

**S4. Walkers still use the 39-bit G14 geometry.**
- Failure: a 42-bit VA (USC window `0x100_0000_0000`) translates through the wrong root index, so VIRTUAL_FILL/TRANSFER resolve the wrong page or fail.
- False pass: low VAs below 2^39 walk identically in both geometries, so a test that only touches `0x10_0001_8000` passes.
- Evidence:
  - `AgxwPagingSide*` refusals with STEP_WALK.
  - The client's read-back of a USC-window allocation (helper's client).

**S5. Callback plumbing without an interrupt resource.**
- Failure: `DxgkCbSynchronizeExecution` fails (no interrupt object), so no DMA_COMPLETED ever reaches the scheduler. The fence never signals and dxgkrnl TDRs after 2 s.
- False pass: the job retires in the firmware, so the job trace says success, while Windows never sees it.
- Evidence: journal header `sync_first` / `sync_last` / `sync_ok` / `sync_fail` and `dpc_true` / `dpc_false`, persisted at every notify. **This is unverified on this platform; the first run measures it.**

**S6. dxgkrnl tries to use the render-only adapter for display, or DWM creates devices on it.**
- Failure: allocation shapes this path refuses (primary, shareable).
- False pass: none.
- Evidence: `CREATE_ALLOCATION` / `PLAN_REFUSED` entries with the plan flags in `detail`.

**S7. The firmware goes unserviced between StartDevice and the first submit.**
- Failure: with no generation in flight, nothing drains the mailboxes or the report rings. The firmware's periodic reports keep arriving, so the rings could fill or a recovery report could go unseen.
- Behaviour: the 2 ms poll stays armed for the life of the G17 adapter. With nothing in flight it calls `agxw_g17_boot_poll` every `AgxwG17IdleServiceMs` (default 16, 0 = off; the value is in the `START` entry).
- A poll failure is terminal: `SERVICE` / `JOB_FAULTED`, `detail` high word `'IDLE'`.
- Cost: one work item every 2 ms, forever, on this adapter.

**S8. The scheduler DPC routine runs G14 display or mailbox bookkeeping on an adapter that has neither.**
- Failure: a fault inside AgxwDpcRoutine after the first notify.
- Evidence: a bugcheck right after the first `NOTIFY` entry. Unverified.

## M. Memory path (aperture only, no AGBP)

**M1. CreateAllocation still requires the backing pool.**
- Failure: every allocation fails INVALID_PARAMETER with CreateAllocation entry reason NO_POOL.
- Evidence:
  - `CreateAllocationEntryReason` NO_POOL (G14 counter).
  - No `CREATE_ALLOCATION` refusal in the journal.

**M2. An allocation lands in a local segment that does not exist.**
- Failure: the plan still prefers LOCAL (segment 2), and VidMm rejects the segment set.
- False pass: none.
- Evidence: CreateAllocation fails at plan time. The G17 plan restriction forces APERTURE only and journals `PLAN_REFUSED` for shapes it does not admit.

**M3. VidMm hands 4 KiB PFNs that cannot form a 16 KiB UAT page.**
- Failure: the G14 path then leases a shadow page from AGBP. The pool is absent, so UPDATE_PAGE_TABLE fails and VidMm may bugcheck (0x10e).
- Mitigation: G17 leases come from a contiguous 16 KiB source (`MmAllocateContiguousNodeMemory`, cached, never freed). Each lease is journaled as `SHADOW_LEASE`.
- False pass (the dangerous one): a shadowed page means the GPU sees the shadow while the client writes and reads its own PFNs. The G17 submit path does no shadow sync, so the render would read stale input and write output the client never sees, or sees as zeros.
- Mitigation: SubmitCommandVirtual refuses while any G17 shadow binding is live (`SHADOW_PRESENT`, `detail` = live count). It never renders through a shadow.
- Evidence: `SHADOW_LEASE` and `SHADOW_PRESENT` entries. Zero of both on a good run.

**M4. User VA cannot reach the bundle's addresses.**
- Failure: the J813 private range starting at `0x10_0000_0000` makes `0x10_0001_8000` (VDM) a driver address. The DMA fetch and the job's admission refuse it.
- Evidence: `SUBMIT` / `DMA_FETCH` with `detail` = failing VA.
- Fix: the private range now starts at `0x10_0040_0000`; `[0x10_0040_0000, 0x18_0000_0000)` stays driver-only.

**M5. A client maps into the driver range anyway.**
- Failure: VidMm, not the KMD, picks VAs from the client's reservation. A client page at `0x10_0040_0000+` collides with a driver object.
- False pass: none.
- Evidence: the job core refuses MAPPING before install (item 78). Journal `JOB_OPEN` with the job status (-5) and `detail` = VA.

**M6. VidMm rewrites a page table that also holds driver PTEs.**
- Why it can happen: the private range shares root entry 1, its L1 table and the first 32 MiB leaf with the client's VDM page. A VidMm InitialUpdate of that leaf, or a table relocation, would erase driver PTEs.
- False pass: the job keeps submitting while the firmware walks a missing PTE, and faults later. That looks like a firmware problem.
- Evidence: before every submit the driver re-translates the job's first private object. A mismatch is refused as `PRIVATE_MAPPING_LOST`, `detail` = VA.

**M7. G17 memory freed or rolled back.**
- Failure: a root, empty upper root, job object or shadow lease returned to Windows while TTBAT or a firmware queue can still reach it gives silent corruption.
- Evidence: none at run time. This is a code-review property:
  - G17 allocations go through the never-free allocator.
  - `AgxwG17VmDestroy` keeps a slot that a job owns.

## P. Publish (SetRootPageTable → TTBAT)

**P1. A VmId does not fit TTBAT 5..62.**
- The context is chosen per VM from the free pool, skipping slots a retained job owns. CreateDevice fails NO_MEMORY when none is free.
- Evidence: `CREATE_DEVICE` / `CONTEXT_RANGE`, `detail` = busy mask.

**P2. Publish refused because the slot is non-empty (stale from an earlier device).**
- Failure: the boot publish refuses a non-empty slot.
- Behaviour: a slot this VM owns is replaced under the handoff lock. A slot owned by a retained job is never handed out (P1).
- Evidence: `SET_ROOT` / `PUBLISH_FAILED` with the boot status.

**P3. Handoff lock timeout.**
- Failure: the firmware holds the lock, publish fails ERR_UAT, and the boot session records a failure.
- Evidence:
  - `SET_ROOT` / `PUBLISH_FAILED`.
  - `AgxwG17BootTrace` failure detail `0x10CC` / `0x10CD`.

**P4. Wrong ttb encoding.**
- Failure: the ttb lacks the valid bit or carries the VmId instead of the G17 context in bits 48+. The GPU walks the wrong ASID, or the TTBAT entry is invalid, and the first job faults with a translation fault.
- False pass: none.
- Evidence:
  - `SET_ROOT` entry `detail` = ttb0.
  - Job trace `ttbat[]` against the published value.
  - Job open item 82 refuses a mismatched tag before allocating.

**P5. Root replaced while a job session is bound to the old root.**
- Failure: the job's driver objects live under the old root's tables.
- Behaviour: the replace is allowed, because TTBAT must follow VidMm. The job is marked stale and every later submit is refused (`ROOT_STALE`).
- False pass: none.

**P6. TLB not invalidated after publish, replace or FLUSH_TLB.**
- Failure: a stale translation.
- False pass: this is the most likely silent failure. A renamed root may keep working until a VA is reused.
- Evidence: there is no direct evidence. Every G17 publish, replace and FLUSH_TLB issues the boot's TLBI-all (`vmalle1os`), and the journal counts FLUSH_TLB calls in the `BUILD_PAGING` entries' `detail`.

## U. Submit

**U1. Context resolution.**
- Failure: the G14 resolver needs the queue backend. G17 contexts have their own backend cookie.
- Evidence: `SUBMIT` / `NOT_READY` or `CONTEXT`.

**U2. DMA fetch.**
- Failure: the walk misreads TTBAT[ctx] (TTBS is the G17 region, not the G14 aperture) or the J813 geometry.
- Evidence: `SUBMIT` / `DMA_FETCH`, `detail` = failure VA, `status` = core result.

**U3. Malformed or unsupported command.**
- Failure: compute or attachment commands, more than one command, or a barrier other than NONE or 0. All are refused cleanly with INVALID_PARAMETER, which puts the context in error.
- Barriers: with one command per submit (GET_PARAMS max_commands_per_submission = 1) Linux admits NONE or 0 for each of vdm/cdm (nothing earlier in the submit to wait on); Mesa turns NONE into 0 on the last slice of a split batch. The KMD admits the same pair (`agxw_g17_single_command_barriers`, checked against the Rust parser in integration/agx-wddm-g17-translate). Failure if 0 is refused (every split batch dies on its last slice) or 1 is accepted (a wait on a command that is not in the submit).
- Evidence: `SUBMIT` / `CMD_TYPE` or `CMD_HEADER`, `detail` = type/size.

**U4. Job open fails.**
- Failure: before any allocation (ERR_ARGUMENT/BUSY/TRANSLATE/MAPPING), or after publication (the session faults).
- Evidence:
  - `JOB_OPEN`, `status` = job result, `detail` = job trace stage.
  - On a fault: `AgxwG17JobTrace` / `AgxwG17StoppedRegs`.

**U5. Open takes too long under DeviceLock.**
- Failure: it is bounded at 1 s by the core, but dxgkrnl's paging thread waits on the lock meanwhile.
- Evidence: the `JOB_OPEN` entry `detail` carries the elapsed microseconds.

**U6. A second context on the same VM.**
- Failure: one job session per slot per boot.
- Behaviour: refused `SECOND_CONTEXT`.

**U7. Submit accepted but nothing published (doorbell not rung).**
- False pass: the DDI returns success, the fence never completes, and a TDR follows.
- Evidence:
  - `JOB_SUBMIT` entry with the generation.
  - The job trace's doorbell count.
  - A `RESET` entry ~2 s later with `inflight` = 1.

**U8. The context table cannot hold the J813 USC base.**
- Cause: `agxw_context_description_valid` (core/agxw_context.c, not owned here) admits only a 39-bit user page.
- Behaviour:
  - G17 validates the real base against the profile (whole 4 GiB window in user VA).
  - The context table stores `AGXW_VM_USER_START` as a placeholder.
  - The real base goes to the `CREATE_CONTEXT` entry's `detail`.
  - The job takes USC addresses from each command, so nothing reads the table value.
- False pass: a client whose `usc_exec_base` differs from the window the command assumes is not caught at context creation.

**U9. The scheduler runs ahead of the GPU.**
- Behaviour: one generation is in flight per job. Later packets are queued per VM, at most 8, payloads copied, and published at retirement in submission order. A full queue is refused `QUEUE_FULL`.
- Evidence: `QUEUE_FULL` entries.

**U10. The winsys's submit record is refused.**
- Failure: the D3DKMT winsys (Mesa 6688bd96dc5) tags its record v3 (base + read ranges); the G17 validator admitted only v1 and v5, so every Honeykrisp submit would fail with `PRIVATE_DATA`.
- Behaviour: v3 is admitted with the generic v3 rules (struct size 32, reserved 0, READ_SET_COMPLETE set, CLEAN_SET_COMPLETE clear, at most 256 sorted, non-overlapping ranges) and the J813 user window in place of the G14 one. v2 and v4 (fence dependencies) stay refused; syncs and a result allocation stay refused for every version.
- False pass: a v3 record whose ranges overlap the driver range, are unsorted, or run past the blob. Check: replay test_submit_private.

### VA1. Linux's client window (integration/agx-wddm-g17-va has the differential)

- Failure: the profile keeps `user_start` at `0x10_0000_0000`, so Honeykrisp's zero and scratch pages at 4 GiB are refused as read ranges and DMA buffers. Check: the profile's window is `[0x4000, 2^42 - 0x8000)`, the 4 GiB pages are user, page 0 and the top pages are not.
- Failure: the USC window widens with the user window (a base at 4 GiB, or off 4 GiB alignment). Check: both refused, as `QueueUscWindow::validate`; the first aligned window above the driver range admitted.
- Failure: the paging guard keeps the 4 GiB pages from the hardware twin. Check: a leaf write at 4 GiB skips nothing and passes the 42-bit VA check.

## C. Completion

**C1. The poll timer never arms.** No interrupt object, and the G17 work is not counted as outstanding.
- Evidence:
  - `inflight` stays 1 in the journal header.
  - HardwareCompletionPollArmCount unchanged.
  - TDR `RESET` entry.

**C2. RETIRED reported for the wrong fence, or twice.**
- Failure: dxgmms2 bugchecks 0x119/1.
- Behaviour: a fence is notified once, and only the fence recorded at submit.
- Evidence: `NOTIFY` entries carry the fence.

**C3. The job fails in service.**
- The failure is terminal: the firmware is stopped and everything is retained. It is reported as a DMA page fault with ADAPTER_RESET_REQUIRED. Reset and Restart do no G17 recovery (they wedge and report success). Every later submit is refused `LOST`.
- False pass: a page-fault report could be mistaken for an ordinary TDR.
- Evidence:
  - `SERVICE` / `SERVICE_FAILED` with the job status.
  - `AgxwG17JobTrace` and the postmortem.
  - Journal `lost` = 1.

**C4. Notify fails transiently (SynchronizeExecution try-lock busy).**
- Behaviour: the fence stays pending and is retried on the next poll. It must not be dropped.
- Evidence: `NOTIFY` / `NOTIFY_FAILED` followed by a later success for the same fence.

**C5. Reset is called synchronously from inside DxgkCbNotifyInterrupt.**
- Failure: a deadlock if DeviceLock is held.
- Behaviour: notifications are sent with no driver lock held.
- Evidence: the machine hangs (no evidence) versus a `RESET` entry.

**C6. A Reset/Restart that wedges.**
- False pass: dxgkrnl may consider the adapter usable after a no-op reset and resubmit. Every G17 submit after `lost` is refused, so the context errors instead of hanging.
- Evidence: `RESET` / `RESTART` entries and `lost`.

**C7. Fence order against CPU-completed packets.**
- Cause: paging packets on the same node complete through the G14 legacy notification queue, independently of G17 render fences. A newer paging fence reported while a G17 render is still running tells dxgkrnl the render finished.
- Effect: the G17 notify of the older fence is then suppressed as stale (LastCompletedFence). It is not fatal, but the client could read its target before the GPU wrote it.
- Since 0.19.9.0 (A8) a CPU-completed fence newer than an outstanding G17 fence is held until that fence is reported, so the stale-suppression case no longer arises from this order. The client should still wait on the render's own monitored fence and read back after `NOTIFY` for that fence.
- Evidence: a `NOTIFY` entry succeeds while `sync_ok` does not grow. Compare with `CompletionNotify*` counters.

## D. Diagnostics

**D1. The journal is lost because it was written at the wrong IRQL or under a lock.**
- Behaviour: entries are recorded under a spin lock at any IRQL. They are persisted:
  - directly at PASSIVE with APCs enabled;
  - otherwise through a work item.
- False pass: an empty journal could mean "no refusal" or "never persisted".
- Evidence: the header `total` and the `START` entry, written at StartDevice, prove persistence worked at least once.

**D2. The journal ring wraps.** Only the last 64 entries are kept; `total` counts all of them.

## E. Offline coverage

`run.py` covers the WDK-free pieces: S3, M2, M4, P1-P6 on the boot primitive, the client's validators, and D1/D2 with the decoder. The km glue (`km/AppleAgxWddmUnifiedRender.c`, formerly `AppleAgxWddmG17Render.c`, and the DDI hooks) has passed the WDK build and its stack gates, and nothing else. No item above has been observed on hardware.

## F. Security review of 7d9d212 (fixes in the following pass)

**F1. Driver objects share VidMm's page-table tree with client pages.**
The driver range `[0x10_0040_0000, 0x18_0000_0000)` hangs off root entry 1. Its first 28 MiB share a leaf with the client's VDM page at `0x10_0001_8000`. VidMm can re-initialise, move or re-parent those tables, and before this fix only one probe VA was checked.
- **F1a. dxgkrnl could hand the range to a client mapping.**
  - Fix: on a G17 adapter, every non-system process reserves `[0x10_0200_0000, 0x18_0000_0000)` (leaf-aligned) with `DxgkCbReserveGpuVirtualAddressRange`, `AllowUserModeMapping = 0`. This happens in CreateProcess.
  - The G14 backend has no such reservation; its carve-out is its own VA validator.
  - Job open requires the reservation unless `AgxwG17ReserveVa = 0`.
  - Evidence: `CREATE_PROCESS` / `RESERVATION` entries. A PENDING entry with no result after it means the call hung inside dxgkrnl.
- **F1b. A VidMm leaf write lands in the driver range.**
  - Fix: in a guarded (non-system) process, the hardware twin never receives those entries; VidMm's canonical copy still does.
  - Why this is safe: VidMm maps nothing of the client's there, so what it writes is only the invalid entry of a table (re)initialisation. A valid entry would mean VidMm placed a client page there: that access then faults instead of overwriting driver memory.
  - Evidence: `BUILD_PAGING` / `DRIVER_RANGE_SKIP` entries, with a `valid_skipped` count. The first 8 benign ones are journaled, and every valid one.
- **F1c. VidMm replaces a PDE above driver leaves.**
  - Fix: after every non-leaf UPDATE_PAGE_TABLE of a guarded process, every object of that process's jobs is re-checked and re-asserted with `agxw_kernel_uat_reconcile_pages` while the address space is idle.
  - If a mapping cannot be restored, the job breaks. If work is pending, the adapter is lost.
  - Evidence: `REASSERTED` and `PRIVATE_MAPPING_LOST` entries.
- **F1d. Only one probe VA was verified.**
  - Fix: before every publication, every page of every driver object is checked: physical address and exact 42/42 leaf, i.e. permission.
  - Any object that fails is re-asserted once. If it still fails, the submit is refused and the job breaks.
- Residual risk: twin content rebuilt from VidMm's canonical copy with no PDE change. That is caught only at the next submit, not before the firmware's own accesses in between.

**F2. Fence starvation on DestroyDevice.**
- Failure: the VM was zeroed while its fences were queued or in flight. The poll never retired them, and every later fence waited behind them in order.
- Fix:
  - A destroyed VM with a job, or with work, moves to a retained slot (64..127) that the poll keeps servicing. Its fences move with it (`agxw_vm_g17_fence_relocate`).
  - On a loss, every pending queue is emptied and its fences dropped. The faulted fence is still reported.
- Evidence: `DESTROY_DEVICE` / `RETAINED` with the destroy action and the slot.

**F3. Stale TTBAT after destroy.**
- Failure: a kept slot still named VidMm's root, which VidMm frees after DestroyDevice.
- Fix: DestroyDevice waits up to 1 s, at PASSIVE and servicing, for the VM to go idle. Then:
  - an idle slot with no job is cleared;
  - a job's slot is redirected to the VM's retained empty root;
  - when work did not go idle, the slot is redirected and the adapter is lost (in-flight fence reported as a fault, firmware stopped).
- Redirection works after a fault too: the slot is written without the handoff lock once both CPUs were asked to stop.
- Evidence: `REDIRECTED`, `DESTROY_BUSY` and `PUBLISH_FAILED` entries.

**F4. Out-of-bounds read into the journal.**
- Failure: the CreateContext refusal read `usc_exec_base` from a blob shorter than the struct, and persisted it.
- Fix: `agxw_profile_context_private_detail` reads the field only when the size covers it, and otherwise journals the size.
- Audit of the other G17 journal and diagnostic sites:
  - submit private data: only its size is journaled, and the validator bounds every range read by the blob size;
  - DMA buffer: the command header is read after `CmdbufSize >= 8`, and the payload copy is bounded by the validated size;
  - allocation private data: only the validated plan is journaled;
  - everything else journals driver-owned values.

## Adapter start under dxgkrnl (learned on hardware, boots 78-86)

Each item failed on hardware with the G17 firmware RUNNING and StartDevice
returning success. dxgkrnl then abandoned the adapter.

- **A1. No UMD registration.** AddAdapter reads InstalledDisplayDrivers and
  UserModeDriverName from the driver key and fails with
  STATUS_OBJECT_NAME_NOT_FOUND (StartAdapter_AddAdapterFailed, boot 78).
  The INF names a placeholder UMD that is not shipped.
- **A2. ACPI display adapter taken as POST.** When no device's resources
  contain the boot framebuffer (J813: the GOP is on a vendor device path and
  Aura's BGRA shadow sits in no device's resources), dxgkrnl's automatic
  ACPI-POST fallback designates ACPI display adapters as POST, in class
  Display or System. A POST device may not be render-only:
  StartAdapter_PostDeviceIsRenderOnly, STATUS_GRAPHICS_INVALID_DRIVER_MODEL,
  after the whole adapter is built (boots 79-88; also with AppleDisplay
  holding POST, and with AURA8170 disabled through boot). dxgkrnl then calls
  DdiStopDeviceAndReleasePostDisplayOwnership on the render adapter. Fix (as
  J414s 0.1.29.0): GraphicsDrivers\DisableAutoAcpiPostDeivce = 1
  (Microsoft's spelling); BasicDisplay keeps its root fallback (boot 89).
- **A3. FlipCaps without FlipOnVSyncMmIo.** For a WDDM >= 2.0 render core,
  ADAPTER_RENDER creation fails with STATUS_INVALID_PARAMETER
  (StartAdapter_AddAdapterFailed). ETW triage text: "Driver reports WDDM
  version 2.0 or higher but does not support FlipOnVSyncMmIo cap" (boots
  84/86, 0.19.3.0-0.19.4.0 zeroed the caps in G17 mode). G17 mode reports
  the G14 caps.
- **A4. Journal throttle hides the start queries.** The once-a-second
  flush window swallowed every adapter-info query made within a millisecond
  of START (boot 86: journal total 1 while ETW showed the caps queried).
  Query entries now flush at once.
- **A5. A failed start removes and unloads the driver while the firmware
  runs.** DdiStopDevice, DdiRemoveDevice and DdiUnload follow within 20 ms.
  The session object (firmware-visible memory) is deliberately never freed,
  and RemoveDevice cancels the completion poll first. Boots 84 and 86
  survived. Never re-create the devnode after an armed start on the same
  boot (devnode-reset.ps1 refuses after 1500 s of uptime and when the arm is
  present).

- **A6. BuildPagingBuffer may not fail.** Any failure status, including
  STATUS_GRAPHICS_ALLOCATION_BUSY, is bugcheck 0x10E arg1 0xB ("a driver
  returned an invalid error code from BuildPagingBuffer"). Boot 89: the first
  client run under WDDM hit a leaf UPDATE_PAGE_TABLE that was not whole
  16 KiB groups (AGXW_UPDATE_DETAIL_SPAN, op 11). In G17 mode such an update
  now invalidates every group it touches (never more access than VidMm
  asked for; journal reason PARTIAL_LEAF 31 with start, count, valid count
  and VA), and every refused update's shape is captured even with
  diagnostics off.

- **A7. JOB_OPEN inside the first submit takes 9.2 s, and dxgkrnl's
  watchdog kills Windows.** Boots 90 and 91: the first SubmitCommandVirtual
  runs `agxw_g17_job_open` under DeviceLock, which made 41 contiguous
  write-combined allocations (~46 MiB, `MmAllocateContiguousNodeMemory`)
  and zeroed them twice. The open took 9.2 s and the TDR/watchdog crashed
  Windows (0x7E inside a Windows module).
  - Fix (0.19.9.0): `agxw_g17_job_memory_plan` lists the exact
    (purpose, bytes) sequence the device-VM open asks for: 41 requests,
    46,809,088 bytes for the triangle client's geometry (256x256, one layer,
    32x32 utiles); only the target and TPC sizes depend on the geometry.
    The job suite checks that the recorded `ops.allocate` sequence equals it
    (item 86). At the end of a successful start an IO work item on the
    driver object makes those blocks at PASSIVE, outside every DDI and
    DeviceLock. The open takes an exact (purpose, bytes) match and allocates
    live only on a miss (prewarm not finished, a block that failed, another
    geometry). It never waits. After an open that used the pool, a pass
    refills the taken slots for the next device's job. Blocks are never
    freed. RemoveDevice stops the prewarm and waits for it (bounded at 10 s)
    before freeing the adapter it journals through.
  - Zeroing: every block is zeroed once, when it is made (prewarm or live).
    Nothing writes it before the job has it, so the WDDM ops set
    `AGXW_G17_JOB_ZEROED` and the open no longer zeroes it a second time.
    The probe path keeps the core's own zeroing.
  - False pass: a geometry other than the client's misses only the target
    and TPC blocks; a prewarm that has not finished still leaves live
    allocations inside the DDI.
  - Evidence: `START` / `JOB_POOL` once per prewarm pass (`detail`: pass,
    blocks, bytes, elapsed_us; `status` its NTSTATUS, STATUS_CANCELLED when
    RemoveDevice stopped it). A second `JOB_OPEN` entry, `JOB_POOL`, after
    the open's own entry: pool hits, live allocations and their
    microseconds, `status` the prewarm's (0x103 = still running). The
    `JOB_OPEN` / `OK` entry's elapsed_us is the open's total.
- **A8. A fence reported that VidSch no longer expects (boot 93,
  0x119/1 on fence 2).** With the TDR off (TdrLevel 0), the 9.2 s open
  completed and the triangle ran; the report of its fence 2 then bugchecked
  VIDEO_SCHEDULER_INTERNAL_ERROR (1, 2, 2, ...): the driver reported an
  invalid fence ID.
  - Cause found in the code: `AgxwPreemptCanAcknowledge` waits only for
    G14 work (`AcceptedSubmissionCount`), which G17 mode never raises. A
    preempt request that arrived while the open held DeviceLock was
    acknowledged as soon as the submit returned, with LastCompletedFenceId
    below 2, while fence 2 was still running. VidSch then treats fence 2 as
    preempted (to be resubmitted), and the job's own DMA_COMPLETED for it is
    invalid. Not proven on hardware: the boot-93 journal is the check.
  - Fix: in G17 mode a preempt is never acknowledged while a G17 fence is
    queued or running (`AgxwG17RenderFencesOutstanding`); admission is
    closed meanwhile, so none can be added. The acknowledgement then
    carries LastCompletedFenceId at or above every G17 fence, and nothing of
    G17 is ever preempted. G14 behaviour is unchanged.
  - Fence order is enforced on the whole G17 path (the core functions are
    exercised by `run.py`, with a mutant per guard):
    - submit: a fence that is not newer than every fence the G17 path
      accepted (a resubmission, or an older ID) is refused before anything
      is opened or published (`SUBMIT` / `FENCE_REFUSED` / `REPEATED`);
    - notify: only the ring's head, the oldest outstanding G17 fence, is
      reported, and only when it is newer than LastCompletedFence; a stale
      head is journaled and popped without calling DxgkCbNotifyInterrupt
      (`NOTIFY` / `FENCE_REFUSED` / `STALE`), and so is one that a legacy
      terminal overtook inside the synchronized boundary (`SUBSUMED`);
    - CPU-completed paging and present fences (the legacy queue) newer than
      an outstanding G17 fence wait for it (`HELD`, journaled once per
      fence), since reporting them first tells VidSch the render finished
      (this closes C7's ordering half).
  - Checked and unchanged: DMA_COMPLETED carries the SubmissionFenceId from
    DXGKARG_SUBMITCOMMANDVIRTUAL with NodeOrdinal 0 / EngineOrdinal 0, the
    only node (AGXW_NODE_3D = 0, AGXW_NODE_COUNT = 1, G17 contexts are
    created on it); the client's monitored fence is signalled by dxgkrnl on
    that DMA completion (no GPU-written monitored fence, so no
    MONITORED_FENCE_SIGNALED). QueryCurrentFence answers LastCompletedFence,
    the last terminal actually reported, which only ever moves through the
    one synchronized notify, so it never runs ahead of a report.
  - Residual risk: CPU-completed paging work itself still runs at
    BuildPagingBuffer time, not after older G17 work; only its completion
    report waits.
- **A9. The job is not retired, or not reported, within TdrDelay (boot 95,
  0x7E).** Boot 95 ran 0.19.9.0 with the default TDR. The journal shows:
  - `START` / `JOB_POOL`: 41 blocks, 46.8 MB, 7.36 s.
  - `JOB_OPEN`: 27.4 ms, pool_hits=41, live=0.
  - `JOB_SUBMIT` / `OK`, fence 2.

  Windows then bugchecked 0x7E inside a Windows module, at the same
  instruction as boots 90 and 91. With TdrLevel 0 (boot 93) it was 0x119
  instead. Nothing follows `JOB_SUBMIT`: no `NOTIFY`, no fault, no `RESET`
  (dxgkrnl never reached ResetFromTimeout). In the header, `notified`,
  `sync_*` and `dpc_*` are 0: the G17 notify never called
  DxgkCbSynchronizeExecution or DxgkCbQueueDpc. Non-urgent records reach the
  registry at most once a second, so the last state could be stale.
  - Theory: generation 1 does not retire within the 2 s TdrDelay, or the
    2 ms poll never retires it, and dxgkrnl's TDR handling faults on this
    platform.
  - The required G17 completion path (the hypervisor drops the GPU IRQs, so
    the poll is the only source), traced in 0.19.10.0 (km/):
    1. SubmitCommandVirtual pushes the fence and sets `*ArmPoll`
       (`AppleAgxWddmUnifiedRender.c`, formerly `AppleAgxWddmG17Render.c:1407/1424`, after AgxwG17rSyncOutstanding
       raised `Outstanding`). The DDI arms the poll under DeviceLock
       (AppleAgxWddmSubmit.c:8303). The arm's only G17 condition is
       `AgxwG17RenderWorkOutstanding` (AppleAgxWddmCompletion.c:101, 829).
       The idle service already keeps the poll armed from the end of
       StartDevice (AppleAgxWddm.c:1448).
    2. The 2 ms timer DPC (AppleAgxWddmCompletion.c:1306) queues the
       CriticalWorkQueue item (1330, 949) and re-arms itself (1340). Its
       gates are Stopping, retained stop, !Started, mailbox quiescing or
       closed: set only by Stop and the G14 TDR boundary.
    3. The worker (1139) runs at PASSIVE: agxw_scheduler_worker_dispatch
       (1167) drains the legacy FIFO, then AgxwSchedulerWorkerService calls
       AgxwG17RenderService (1068) unconditionally in G17 mode.
    4. AgxwG17RenderService (`AppleAgxWddmUnifiedRender.c`, formerly `AppleAgxWddmG17Render.c:1821`) takes DeviceLock
       blocking (not a try-acquire). AgxwG17rServiceLocked (1657) stops only
       on TimeoutPending (set by ResetFromTimeout) or Lost. Otherwise
       agxw_g17_job_service (1557) runs on every slot in flight.
    5. RETIRED marks the ring entry. AgxwG17rNotifyHeads (1718) reports the
       head when agxw_vm_g17_fence_report says SEND (1735): retired and
       newer than LastCompletedFence. Through AgxwCompletionNotifySchedulerEx
       (1761), the try-acquired DxgkInterruptSynchronizeMutex
       (AppleAgxWddmCompletion.c:473; busy = NOTIFY_FAILED and a retry) and
       DxgkCbSynchronizeExecution (481), the callback calls
       DxgkCbNotifyInterrupt (327) with DMA_COMPLETED for the
       SubmissionFenceId, node 0 and engine 0. DxgkCbQueueDpc follows
       (`AppleAgxWddmUnifiedRender.c`, formerly `AppleAgxWddmG17Render.c:1765`, `AppleAgxWddmCompletion.c:669`).

    No step tests an interrupt object or `connect_interrupt`, no G14-only
    counter, and nothing holds the report except the A8 rules. Each A8 rule
    journals urgently (`FENCE_REFUSED`), and boot 95 has none. Every refusal
    on this path is journaled urgently. A clean journal with zero `sync_*`
    therefore means the head never became RETIRED, or the poll never got
    that far.
  - Probe (0.19.10.0). The node is serial, so the packet dxgkrnl times is
    the oldest G17 fence not yet reported: the fence ring's head.
    - Timing: `agxw_g17_stall_follow` runs after every push and pop of the
      ring (AgxwG17rSyncOutstanding). It times the head from the moment it
      became the head. A submit queued behind it does not restart the
      clock.
    - Each service pass hands the probe the job's service result for that
      fence (`agxw_g17_stall_serviced`). After the pass, with or without a
      generation running, `agxw_g17_stall_pass` counts the pass. It reports
      700 ms and 1500 ms once each per head, or both at once when a pass
      came late.
    - Records:
      - `SERVICE` / `OK` with a nonzero status: the first pass after a
        job's journaled `JOB_SUBMIT`. It proves the poll ran after the
        submit and is written at once.
      - `SERVICE` / `STALL` (34): one per threshold. It is urgent: the poll
        is at PASSIVE with no lock when AgxwG17RenderService flushes the
        journal (registry write and ZwFlushKey). Under DeviceLock the
        record queues the journal work item instead. Both happen within
        milliseconds, before a TDR about 0.5 s after the 1500 ms record.
      - A stall also refreshes the job trace's FINAL snapshot and
        completion words (`agxw_g17_job_stall_progress`, job item 88).
        AgxwG17JobTrace, the boot trace and AgxwG17JobResult are persisted
        in the same flush; AgxwG17JobResult holds the last service result,
        1 PENDING or 2 RETIRED. Decode the trace with decode-job-trace:
        stage DRAW_POLL and failed_stage 0 mean it is still running.
      - Encoding (`agxw_g17_ddi_stall_status` and `_detail`):
        - `where` = slot | ctx << 8 | fence[15:0] << 16;
        - status: elapsed_ms [31:16], last service result [15:12]
          (0 IDLE, 1 PENDING, 2 RETIRED, 0xf UNSERVICED), service passes
          since the head [11:0];
        - detail: outer consumers A, B and the producer (low bytes
          [63:40]); inner TA and fragment pointers (nibbles [39:16]);
          stage; phase; faulted; TA stamp (signals STAMPS_A + 10 * 4) ==
          generation * 0x100; fragment stamp (+ 11 * 4) == expected; TA
          end timestamp landed; scheduler completed; linked; signalled
          bits 10/11.
  - Reading the next boot:
    - No first-pass record after `JOB_SUBMIT`: the poll never ran the
      service after the submit.
    - `STALL` with PENDING: the GPU has not retired it. The detail shows
      how far it got:
      - consumers behind the producer: the records were not taken;
      - TA end timestamp 0: the TA pass did not finish (not the TA stamp:
        the firmware writes both stamps only with the pair, A10);
      - TA timed, phase 2, fragment pointers not at the head: the fragment
        pass is stuck;
      - completed < 2 or a signalled bit missing: the firmware scheduler
        did not finish or signal.
    - `STALL` with RETIRED: the GPU retired it and Windows was not told.
      Look for `NOTIFY` / `NOTIFY_FAILED`, `FENCE_REFUSED` and `sync_fail`.
    - `STALL` with UNSERVICED: the head was never serviced.
    - passes well below elapsed_ms / 2: the poll worker is starved.
  - Offline: `run.py` replays the km pass timing against the real fence
    ring and probe and decodes journal-a9.bin:
    - boot 95's shape: STALL at 700 ms (pass 350) and 1500 ms (pass 750),
      never again, unmoved by a queued fence or another fence's result;
    - a pass 1.6 s late: both thresholds in one record;
    - an empty ring: nothing;
    - a retired head whose notify never runs: STALL with RETIRED.
    Four mutants (repeat, restart on the same head, any fence's result,
    `>` for `>=`) must fail it. The job replay checks the progress
    accessor on the device-VM path (item 88).
  - Residual: the poll writes the STALL records itself, so a poll that
    never runs leaves only the missing first-pass record. A TDR before
    700 ms leaves only the first-pass record.
- **A10. The split publish waits for a TA stamp that only comes with the
  pair (boot 97, 0.19.10.0).** The submit went fine: `JOB_OPEN` 4.7 ms with
  41 pool hits, then `JOB_SUBMIT` generation 0 (the last retired), fence 2,
  which publishes generation 1.
  - The A9 probe answered:
    - first pass: phase TA, outer 2,2,3, nothing landed;
    - 710 ms and 1509 ms (66 and 161 polls): outer 3,3,3, TA pointers
      4,4,4, fragment pointers 1,1,1, TA end landed, scheduler completed 1
      and linked 1, both stamps 0, signalled 0. The job trace agrees:
      split_polls 161, split_ta_end 0, progress [2,0,0,0,0] in every
      snapshot.
  - The TA ran; the fragment record was never published. So no fence
    retired, TDR fired at 2 s, and Windows then bugchecked.
  - Cause: `split_ready` (core/agxw_agx3_job.c) also required signals
    STAMPS_A + 10 * 4 == generation * 0x100. Commit 1cfc4c3 added that
    after boot 72, which had proven the split 32/32 without it. The firmware
    writes both stamps only when the pair completes:
    - boots 71 and 72 show [2,0x100,0,0x100,0] only in the final snapshot;
    - boots 66 and 69 (TA retired, fragment stuck) kept them 0;
    - boot 97 kept them 0 for 1.5 s.
    The wait was a deadlock. The WDDM path splits by default (1000 us), so
    the earlier TDRs after `JOB_SUBMIT` (boots 90-95, no probe) fit the same
    cause.
  - Not the cause:
    - The client's payload. The translator refuses client timestamps; the
      job core writes the stamp and timestamp targets and values after
      translation.
    - The first submit's value. It encodes 0x100 for generation 1, which
      is what the rule expected.
    - The prior_vdm/prior_cdm offsets. They are parsed at 0x100/0x108 and
      never used.
    - `split_ta_end`. It is written only when the rule holds, so 0 means
      "never held", from the same word the probe reads (graph TIMESTAMPS +
      8).
  - Fix (0.19.11.0, job item 89): the rule is boot 72's again (TA record
    consumed, TA end landed); completion still requires both stamps. Before
    each TA record goes out the core verifies that the descriptors name
    exactly the stamp words, value and timestamps the checks read (ENCODE
    otherwise).
  - Offline: the job replay's firmware model now stamps only with the pair.
    A device-VM case submits the translated payload twice, and run.py
    mutants (the stamp wait restored, a generation-0 stamp, a moved TA end)
    must fail it.
  - Next boot: `SERVICE` / `OK` and no `STALL` for fence 2; a `NOTIFY` for
    it. If it still stalls, check the TA end bit and the fragment pointers.

- **A11. A second device in the same boot cannot open its job (boot 98,
  0.19.11.0).** The first D3DKMT client run passed end to end on slot 5:
  `JOB_OPEN`, `JOB_SUBMIT`, `NOTIFY`, a Linux-matching image. Its teardown
  journaled `DESTROY_DEVICE` / `REDIRECTED` (ttb 0x5010034424001, its empty
  root) and `RETAINED` (action 0xa, record 64), then prewarm pass 2 (41
  blocks). A second run in the same boot got a new device on slot 6:
  `CREATE_PROCESS`, `CREATE_DEVICE`, `SET_ROOT` ok. Its first submit's
  `JOB_OPEN` failed ERR_MAPPING at JOB_GRAPH, job_detail 0x0, 2 ms, after
  37 pool hits, and the submit failed closed.
  - Cause: each device's first submit opens a new session
    (`AgxwG17rOpenJob`). The job places its graph at fixed kernel VAs.
    `map_kernel` (core/agxw_agx3_job.c, 0.19.11.0 lines 371-373, called
    from `build_job_graph` line 960) refuses a leaf that is already there,
    and the retained first session owns JOB_HIGH until reboot. The
    journal's 24 bits of detail for 0xfffffc20c1000000 read 0. Past the VAs
    the second session would also have met PB slot 0 / UMA slot 1 in use
    (`attach`, refused) and, after publication, queues 10/11 registered
    and the CL_2 ring past 0 (`install`, a fault).
  - Not done: a second graph elsewhere, or releasing the first one. Both
    need firmware behaviour that neither the code nor Linux e50ba38
    establishes: a second graphics queue pair or descriptor slot, or a
    queue uninstall.
  - Fix (0.19.12.0, job item 90): the retired session moves to the next
    device, as Linux e50ba38 hands it to another VM (same context slot,
    graph, queues and PB/USC pools; the pools aliased into the new VM):
    - CreateDevice: a retained job that is handoff-ready gives the new
      device its slot (`CREATE_DEVICE` / `HANDOFF`, detail record << 32 |
      generation). That record is reused when the device goes, so
      successive devices do not use up the 64 records.
    - SetRootPageTable replaces the slot (it names the previous device's
      empty root). A root move before the first submit does not mark the
      job stale, and the VidMm PDE re-check skips a job not yet rebound.
    - First submit: fix 1a, a mapper on the device's root, then
      `agxw_g17_job_rebind`, then the km object check (`JOB_OPEN` /
      `HANDOFF`). The device's command is then generation N+1. A refusal
      breaks only that VM; the job stays retained.
    - A second open while one session holds the graph (two concurrent
      clients) is refused BUSY at JOB_GRAPH, detail 0x900001, before any
      allocation or pool use.
  - Limits: concurrent clients; the first command's target size (others
    get `JOB_SUBMIT_REFUSED` ERR_TRANSLATE); 64 generations per session, as
    before.
  - Offline: the job replay's "handoff" case and its three mutants (job
    FAILURE-MODEL.md item 90). The km glue is only build-verified.
  - Next boot: the second run journals `CREATE_DEVICE` / `HANDOFF` (ctx 5,
    record 64), `SET_ROOT` ok on ctx 5, `JOB_OPEN` / `HANDOFF` OK with the
    first open's object count, `JOB_SUBMIT` generation 1 (the last retired)
    and a `NOTIFY`, with the client's image.

- **A12. The next device's process can read the previous one's driver
  scratch (security review of 0.19.12.0, HIGH).** A11's hand-off maps every
  driver object into the new device's VM at the same VA and backing, RW,
  unzeroed. A different process's shaders can then read whatever the first
  client's renders left: tiled vertex data in the PB blocks, tile maps,
  statuses, metrics, 38 MiB of USC private memory, the compute storage.
  The first client could also have left its own bytes in the allocator
  state (USC directory and free list, PB page list), which is mapped RW in
  its VM as well.
  - Fix (0.19.13.0, job item 91): `agxw_g17_job_scrub` returns the retained
    session to a fresh open's contents. It zeroes all 35 objects (46,088,192
    bytes for the 256x256 geometry) and re-runs the open's encoders
    (directory, free list, page list, deflake page, USC owner). It zeroes
    the previous command's descriptors, the USC statistics and the
    timestamps, keeps everything else the firmware holds, and ends with the
    DSB barrier. `agxw_g17_job_rebind` refuses an unscrubbed session
    (`JOB_OPEN` / `HANDOFF`, handoff_detail 0x910000 | scrubs), and every
    rebind consumes the scrub.
  - Where it runs: `DestroyDevice`, when the job moves to its retained
    record (after the slot is redirected, so the old VM can no longer
    reach the objects), at PASSIVE under DeviceLock. If that scrub was
    refused, `CreateDevice` scrubs before handing the job over; a job it
    cannot scrub is not handed over. Both run before the next device's
    `SetRootPageTable`, so the bytes are final before its TTBAT exists. The
    submit only maps (wait-free; A7's 9.2 s open killed Windows).
  - Not outside DeviceLock: a work item racing the next device's
    CreateDevice, SetRootPageTable and first submit would need either a
    wait in those DDIs or a submit that cannot rebind (the device then
    breaks, as in boot 98). DestroyDevice already holds the lock for up to
    1 s waiting for idle (F3).
  - Cost: one memset of 46,088,192 bytes of write-combined memory; boot 101
    measured 5,122 us and 4,121 us.
  - Boot 101 drew a wrong image on the second device's sixth generation
    (A13): 0.19.13.0 reset the lists but not the rings' counters.
  - Bring-up opt-out (fail-closed): a build compiled with
    AGXW_G17_BRINGUP_UNSAFE_HANDOFF (AGXW_EXTRA_DEFINES in build-macos.sh)
    reads the admin-only driver-key DWORD AgxwG17HandoffUnsafeNoScrub; 1
    gives 0.19.12.0's hand-off (no scrub, the rebind does not require one).
    Any other build never reads it and the job core ignores the flag. Absent
    or 0: the scrub is enforced.
  - `JOB_OPEN` / `BINDING` when a device opens the job or takes it over, and
    `DESTROY_DEVICE` / `BINDING` when it goes: the device's ordinal (1 = the
    one that opened the job, + 1 per hand-off), the effective mode
    (scrub_enforced or unsafe_no_scrub), the generations it retired and the
    job's last retired generation (decode-ddi-journal.py reason 37). The
    per-device generation count is in the journal only:
    AgxwG17JobGenerations is written when job evidence is persisted (a
    failure), not after a successful run.
  - Evidence: `DESTROY_DEVICE` / `SCRUB` (or `CREATE_DEVICE` / `SCRUB`),
    status the job result, detail pages << 32 | elapsed_us, or
    job->scrub_detail when refused (decode-ddi-journal.py reason 36).
  - Offline: the job replay's "handoff" case and its three new mutants
    (job FAILURE-MODEL.md item 91). The km glue is only build-verified.
  - Next boot: the first client's teardown journals `DESTROY_DEVICE` /
    `SCRUB` OK, pages 2813, and its elapsed_us. The second run then journals
    A11's sequence and draws its image.

- **A13. The second device's sixth generation draws a wrong image after the
  scrub (boot 101, 0.19.13.0, run 33).** Device 1: 8/8 Linux SHA. Teardown:
  `REDIRECTED`, `SCRUB` (2813 pages, 5,122 us), `RETAINED`. Device 2:
  `CREATE_DEVICE` / `HANDOFF` generation 8, `JOB_OPEN` / `HANDOFF` OK;
  generations 1-5 match the Linux SHA, generation 6 retires normally (121 ms,
  no fault) with 864 pixels (0,0,0,0): 27 aligned 8x4 groups, all background,
  the triangle intact. 0.19.12.0 (no scrub) drew 16/16 on devices 2 and 3 in
  boot 100.
  - Cause (job item 92, a reading: the receipts hold no allocator state):
    the scrub rebuilt the USC directory, free list and owner and the PB page
    list but kept PB slot 0 and UMA slot 1, which carry the rings' counters
    (Linux g18/fw/submission.rs halLoadPBDesc/halLoadUMADesc;
    g17/fw/buffer.rs reload_descriptor). The firmware went on from device
    1's positions over lists holding only the open's prefix. Thread-group
    sized losses of background pixels point at the USC ring.
  - Fix (0.19.14.0): the scrub is a fresh open by the open's encoders,
    descriptor slots and PB manager records included (job item 92). The km
    side is unchanged: DestroyDevice (and CreateDevice as a fallback) at
    PASSIVE under DeviceLock, never a submit.
  - Not proven offline: the replay reproduces the sixth-generation failure
    with the 0.19.13.0 core only because its USC rate per render is fitted
    to boot 101. If the M5 firmware keeps the counters in a private cache
    instead of the slots, 0.19.14.0 fails the same way.
  - Baseline (boot 102, 278017c with the bring-up opt-out): 3 processes x 8
    passed 24/24; `BINDING` ordinals 1-3, unsafe_no_scrub, job generations
    8/16/24, two hand-offs, lost 0. Its `JOB_OPEN` / `HANDOFF` elapsed_us read
    16856 and 0: the interrupt-time clock moves in timer ticks. `JOB_OPEN`
    OK, `HANDOFF` and `SCRUB` now time on KeQueryPerformanceCounter, scaled
    by its frequency.
  - Next boot: the second client's 8 generations all match the Linux SHA;
    teardowns journal `SCRUB` OK with 2813 pages.

How to read a start failure: Microsoft-Windows-DxgKrnl-Admin event 549
gives the stage and NTSTATUS. A DxgKrnl ETW session around the restart
(`etw-start.ps1` / `etw-stop.ps1` / `etw-window.ps1` in the hardware package)
gives the dxgkrnl triage text (AzureTriage events) and the DDI order.

## First hardware run must measure

1. The `START` entry, then `QUERY_SEGMENT` with `detail` = 1 (S1, S3).
2. Whether CreateProcess, CreateDevice, the paging context and BuildPagingBuffer pass. Check G14 admission traces plus `CREATE_DEVICE` with the assigned context (S2, P1).
3. `SET_ROOT` with ttb0/ttb1 and the context, and TTBAT read back in the job trace (P4).
4. `SHADOW_LEASE` / `SHADOW_PRESENT` counts. Both must be 0 for a valid render (M3).
5. Job open elapsed time, and the job trace stage on failure (U4, U5).
6. The header fields `sync_*` and `dpc_*`: whether DxgkCbSynchronizeExecution and DxgkCbQueueDpc succeed with no interrupt resource (S5). The first result is persisted at once.
6a. The idle service (S7): no `SERVICE` / `IDLE` fault while the adapter waits for the client; the boot trace's report counters still advance.
7. The `NOTIFY` fence equals the client's monitored-fence value; the client reads back the image (C2).
8. On any failure: `lost`, the stopped registers, and the postmortem (C3).
9. Whether `DxgkCbReserveGpuVirtualAddressRange` succeeds from CreateProcess, and at which address (F1a). Also any `DRIVER_RANGE_SKIP` with `valid_skipped` > 0, and any `REASSERTED` entry (F1b/F1c).
10. On client exit: `DESTROY_DEVICE` with `REDIRECTED` (the job's slot) and no `DESTROY_BUSY` (F3).
11. After `JOB_SUBMIT`: the first-pass `SERVICE` / `OK` record, and any `SERVICE` / `STALL` with its last service result and progress (A9).
12. A second client run: `CREATE_DEVICE` / `HANDOFF` on the first device's slot, `JOB_OPEN` / `HANDOFF` OK, and its `NOTIFY` (A11).
13. The first client's teardown: `DESTROY_DEVICE` / `SCRUB` OK with 2813 pages and its elapsed_us, before the second client's `CREATE_DEVICE` (A12).
14. Every generation of the second client after the scrub matches the Linux SHA, past the sixth (A13).
