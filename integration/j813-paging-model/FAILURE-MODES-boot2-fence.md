# Failure modes: boot 2's fence and completion path (GPU work on)

Boot 2 turns GPU work on for the off-screen test program only: one frame drawn, read back, exit 0.
The coordinator's gate rule: with GPU work on, nothing may let the GPU or the driver touch memory that
Windows has taken back. Every way the first job can fail must end as a safe stop: the GPU confirmed
stopped, or a deliberate system stop.

Items, in the executor's order: the lost-session exits (L), F1 (R), the refused-fence counts (C).
F2 and F3 wait until after boot 2.

Line numbers are at 118ba1ad unless a line says otherwise.

## Item 4: the lost-session exits (L)

A G17 session is "lost" when the driver gives up on it: `AgxwG17rLose` sets `St->Lost`, and
`AgxwG17rDropOutstanding` marks every queued or running fence DROPPED, so it is never reported. Once
Lost is set, every later submit is refused (G17Render.c:2219), and the service returns early
(G17Render.c:2768). A TDR's reset then reports success without stopping anything: AgxwG17RenderTimeout
sets TimeoutPending only while Lost is 0 (G17Render.c:2961). So after the reset, dxgkrnl treats every
dropped fence's packet as finished with the GPU and gives its memory back.

The loss sites at 118ba1ad:

| Site | Where | What it does today |
|---|---|---|
| S1 | AgxwG17rOpenJob, 2075-2079 | an open that published, or faulted the job or the boot: Lose, Drop |
| S2 | AgxwG17RenderSubmitLocked, 2371-2376 (AgxwG17rPublish sets lost at 2146-2149 and 2172-2177) | Lose, Drop |
| S3 | AgxwG17rServiceSlotLocked, 2644-2656 | the job's service failed: its fence FAULTED, Drop, Lose |
| S4 | AgxwG17rServiceSlotLocked, 2687-2696 | a queued generation could not be published: FAULTED, Drop, Lose |
| S5 | AgxwG17rTakeTimeoutLocked, 2749-2759 | a TDR: boot_fault (stop requested), Drop, Lose |
| S6 | AgxwG17rServiceLocked, 2783-2791 | an idle poll's fault: boot_fault, Drop, Lose |
| S7 | AgxwG17rVmDestroy, 1251-1264 | work that did not go idle: FAULTED, Drop, then boot_fault, Lose |
| S8 | AgxwG17rVmDestroy, 1289-1297 | no retained record left: the VM's fences dropped directly, Lose |
| S9 | AgxwG17RenderPageTableChangedLocked, 2414-2425 | a hole under running work: FAULTED, Drop, Lose |
| S10 | AgxwG17RenderNoteDroppedLocked, 2500-2508 | a dropped update under running work: FAULTED, Drop, Lose |

Only S5, S6 and S7 call `agxw_g17_boot_fault`. That is `cpu_stop_all`, a write to each role's
CPU_CONTROL with nothing read back (core/agxw_agx3_boot.c:739, "Not a quiescence proof"). S5 and S6
call it before the drop; S7 calls it after. None of the ten confirms anything.

What "confirmed stopped" means here. This is the GPU off already used for class A users past their
bound (Paging.c:6694-6741, AgxwG17SessionGpuOffLocked at G17.c:1494, core agxw_g17_boot_gpu_off):
- The firmware stopped on both roles, confirmed by the retained stop's readback. On each role,
  CPU_CONTROL (+0x44) must have bits 0x30 clear and CPU_STATUS (+0x48) & 0x23 must equal 0x22. It is
  polled every 1 ms for up to 2.5 s on the counter (core/agxw_agx3_boot.c:1882-1927).
- Then GFX, then GPX, power-gated, each confirmed by PS_ACTUAL. Each is polled in 1 us stalls up to
  its bound (core/agxw_agx3_boot.c:1940-1962).
- The adapter is then dead until reboot (G17GpuOff, p->dead). No register window is touched again.

A stopped firmware alone does not prove the GPU idle, because work already kicked to the hardware can
still run. A power-gated GFX and GPX does prove it.

The failure modes:

- **L1. A drop before the stop (the bug).** A site marks fences DROPPED while the firmware and the
  GPU may still run their packets. The next reset reports success, and Windows reclaims memory the
  GPU may still write. Cases l1-l10, one per site.
- **L2. A fault reported before the stop.** A site sets a fence FAULTED. NotifyHeads then reports
  it (DMA_PAGE_FAULTED), and dxgkrnl's TDR starts and its reset returns at once. The GPU must be off
  before the fault can leave. Cases l3, l4, l7, l9 and l10: when the model's dxgkrnl receives the
  fault, it checks that the GPU is off.
- **L3. Lost visible before the stop.** A reset that reads Lost == 1 sets nothing and returns
  success, so nobody stops the GPU afterwards. Lost must be set only after the GPU off is confirmed.
  Every l case checks, at every drop and every report, that Lost == 1 implies the GPU is off.
- **L4. A stop requested but not confirmed.** `cpu_stop_all` writes and reads nothing back. The
  sites that call `agxw_g17_boot_fault` (S5, S6, S7) must still confirm the stop. Cases l5, l6, l7.
- **L5. The firmware confirmed stopped while the hardware still runs.** A kicked job can outlive its
  firmware. The power-gate confirmation is required, not only the CPU readback. Each l case checks
  that GFX and GPX read OFF.
- **L6. The stop cannot be confirmed.** The firmware never reads stopped, or a domain's PS_ACTUAL
  never follows. Then nothing may be dropped or reported, and no Lost may be set: the system stops,
  deliberately, with the step and the last values read. Cases l11 (firmware stuck) and l12 (GFX
  stuck).
- **L7. A boot the job core already faulted is taken as stopped.** A firmware crash or a job fault
  inside agxw_g17_job_* calls agxw_g17_boot_fault itself (core/agxw_agx3_job.c:1927), but that is a
  request only. The off must still read the stop back; stop_confirm accepts a faulted session for
  the off. Case l3b.
- **L8. A session whose firmware never started.** Nothing can run, so nothing is stopped and the
  system is not stopped either. Case l13.
- **L9. The halt run twice.** Several sites can fire in one pass (S3, then S8 at a later destroy).
  The second halt must not touch a register: the adapter is dead. Case l14.
- **L10. A halt above PASSIVE.** AgxwG17SessionGpuOffLocked refuses above PASSIVE. That must end in
  the system stop, never in a silent drop. Case l15.
- **L11. A drop that bypasses AgxwG17rDropOutstanding.** S8 calls `agxw_vm_g17_fence_drop(VmId)`
  directly. It must halt first. Case l8.
- **L12. A submit-time loss counted as a plain refusal.** At S1 and S2 the DDI then refuses the
  fence (AgxwSubmitVirtualAnswer). If nothing older is in flight, the refused fence counts at once,
  so QueryCurrentFence answers it while a half-published job may still run. The halt runs before the
  submit returns. Cases l1 and l2 check that the GPU is off when AgxwG17RenderSubmitLocked returns.
- **L13. The halt's wait inside DeviceLock.** Up to 2.5 s plus the power bounds, inside DeviceLock.
  The poll, NotifyHeads and DestroyDevice wait behind it, and a reset can arrive meanwhile. A reset
  must not return success before the GPU is off: that is the TDR path in 14b
  (FAILURE-PATHS-FIRST-JOB.md), not this item.
- **L14. Evidence lost.** The halt's outcome must reach the journal before any system stop:
  SERVICE/LOST, with status SUCCESS or the failure and the step in the detail. The first failure's
  record must survive: `fail()` keeps the first only, so the halt's own reason never overwrites the
  job core's. Cases l3 and l11 check the journal line.
- **L15. A GPU touched after the off.** After a loss nothing services a slot (Lost), polls the
  firmware, publishes or invalidates. The model's register file traps every access after the off.
  Every l case runs the poll once more after the loss.
- **L16. A RETIRED fence still unreported at the loss.** RETIRED and FAULTED entries are kept by
  the drop (core/agxw_vm.c:355-370) and reported later by NotifyHeads. Reporting a fence that really
  retired is correct, but only once the GPU is off. NotifyHeads reads the ring under DeviceLock, and
  the halt holds DeviceLock from the loss until the off, so it cannot see the new state before then.
  Case l4 holds one RETIRED fence behind the loss.

The halt is one function. Every site calls it through `AgxwG17rLose` and `AgxwG17rDropOutstanding`,
and S8 calls it directly before its own drop. The halt:
1. Returns if the adapter is already dead (G17GpuOff).
2. Returns if the firmware never started (no CPU started), because nothing can run.
3. Faults the boot if it is not faulted already (the first failure is kept).
4. Runs AgxwG17SessionGpuOffLocked.
5. If the off is confirmed, journals SERVICE/LOST with status SUCCESS. If not, it journals the failure
   and stops the system with KeBugCheckEx(VIDEO_TDR_FAILURE, adapter, 'G17H', step, last).

KeBugCheckEx is already imported (AppleAgxWddm.c:4357).

### How the program checks it

The program is a new one, `lost`. It is built by run.py from the REAL code of
`km/AppleAgxWddmUnifiedRender.c` *(formerly `km/AppleAgxWddmG17Render.c`)* (the ten sites, the loss helpers, the service, NotifyHeads and the reset)
and of AgxwG17SessionGpuOffLocked (`km/AppleAgxWddmUnifiedGpu.c`, formerly `km/AppleAgxWddmG17.c`), copied unchanged. It is linked with the real
core/agxw_agx3_boot.c (the stop, its readback and the power-off), core/agxw_vm.c (the fence ring) and
their dependencies. The model, in fence-cases-boot2.c, stands in for:
- the register file (both roles' CPU_CONTROL and CPU_STATUS, the GFX and GPX PS words, as in
  gpu-off-cases.c);
- the job core (scripted service, submit and open results);
- dxgkrnl's DxgkCbNotifyInterrupt;
- KeBugCheckEx (a longjmp back to the case).

At every fence drop (the ring's own drop function, wrapped), every report, and every return from a
site, the model checks these:
- a drop or a report happens only with the GPU confirmed off;
- Lost == 1 only with the GPU off;
- nothing touches a register after the off;
- a stop that cannot be confirmed ends in the system stop, with no drop, report or Lost before it.

## 14b, gate item T: the TDR reset returns before the GPU is off

The path at 1a5809ad, on the lift (J813FirstDrawLift):
1. dxgkrnl's DxgkDdiResetFromTimeout calls AgxwResetFromTimeout (AppleAgxWddm.c:4976).
2. That calls AgxwG17RenderTimeout(FALSE), which sets TimeoutPending and returns STATUS_SUCCESS at
   once, with no lock (G17Render.c, "No lock: this can run synchronously inside
   DxgkCbNotifyInterrupt").
3. The GPU is stopped only at the next service step (AgxwG17rTakeTimeoutLocked). That comes from the
   2 ms poll, or from DestroyDevice's wait, and then the halt itself can take up to 2.5 s plus the
   power bounds.

Between the reset's return and the confirmed off, dxgkrnl treats every packet that was outstanding as
finished with the GPU, so VidMm may move or free its memory while the hung job can still run.

- **T1. Reset success over a running GPU (the bug).** At PASSIVE, the reset itself must consume the
  TDR before it returns. It takes DeviceLock and runs AgxwG17rTakeTimeoutLocked: the boot fault, the
  halt (the GPU off, confirmed), the drop and the loss. It returns success only with the GPU off.
  Case t1.
- **T2. The reset waits for DeviceLock.** Another thread may hold DeviceLock: the submit DDI's own
  halt, DestroyDevice's 1 s wait (AgxwG17rWaitIdleLocked consumes a pending TDR first: F110), the
  poll, or BuildPagingBuffer. Each is bounded, and none waits on dxgkrnl while holding it:
  notifications are sent with DeviceLock released (G17Render.c AgxwG17rNotifyHeads,
  Completion.c:2516). Once the lock is free, the reset finds the GPU off (G17GpuOff) or does the off
  itself.
- **T3. A reset nested above PASSIVE.** dxgkrnl may run the reset inside DxgkCbNotifyInterrupt,
  which our code calls inside DxgkCbSynchronizeExecution, at DIRQL. There it can take no push lock
  and wait for nothing. If the GPU is already off, it reports success at once, touching nothing. That
  is every fault report since 1a5809ad: a FAULTED fence leaves only after the halt. Otherwise it is a
  deliberate system stop: KeBugCheckEx(VIDEO_TDR_FAILURE, adapter, 'G17T', the IRQL, 0). Cases t2
  (stop) and t3 (the guard: a fault reported, then a nested reset).
- **T4. A firmware that never started.** Nothing can run, so the reset behaves as before. Case t4,
  a guard.
- **T5. A reset after a loss.** G17GpuOff is set, so the reset reports success at once and touches
  no register. That is case t3.
- **T6. The off cannot be confirmed during the reset.** The halt stops the system
  (VIDEO_TDR_FAILURE, 'G17H') before anything is dropped. Case t5.
- **T7. The restart after the reset.** It records, arms the poll and reports success. It touches no
  register, and the poll then pops the dropped entries with no report. Checked in t1.
- **T8. The lift off.** On the unified owner the reset records and reports success, as before:
  there is no GPU work. Case t6, a guard.

## M3's three calls (W): which processes the GPU walked, and which may still run

The paging worker's M3 design calls these with DeviceLock held. All three are non-blocking and
written in `km/AppleAgxWddmUnifiedRender.c` *(formerly `km/AppleAgxWddmG17Render.c`)*:
- (a) `AgxwG17RenderProcessWalkedLocked(Adapter, Process)`;
- (b) `AgxwG17RenderProcessInflightLocked(Adapter, Process)`;
- (c) the rule that a walked TTBAT context goes to no other VM until reboot.

The executor's ruling on (c), 2026-11-21: as written. A walked context is never handed off. After the
first process that submitted, any later process's first G17 submit is refused (job open BUSY, job
item 90) until reboot. Process is the VM's process as the VM backend records it (vm->Process, the
handle the paging notes already compare).

- **W1. A walked process reads FALSE.** Each of a VM's accepted submits must mark its process,
  whether queued behind a running generation or published at once (AgxwG17RenderSubmitLocked's two
  success returns). Cases w1 (published) and w2 (queued).
- **W2. A refused submit marks the process.** Nothing reached the GPU, so the answer stays FALSE.
  This holds even when the job was opened first: a submit refused after the open is not accepted.
  Case w3.
- **W3. Walked not sticky.** After DestroyDevice zeroes the VM record, after a retained record, and
  after the session is lost, the answer stays TRUE until reboot. Case w4.
- **W4. The walked table full.** With more walked processes than the table holds, every process
  reads TRUE (the safe answer), and the overflow is sticky. Case w5.
- **W5. No session, or a NULL process.** FALSE, because nothing can walk. Case w6.
- **W6. Inflight missed for a retained slot.** A destroyed device's job that still runs belongs to
  its process. Case i1.
- **W7. Inflight missed for a queued generation or an unproven retirement.** PendingCount alone
  counts. So does a job whose last retirement agxw_g17_job_retirement_proven cannot prove. Cases i2
  and i3.
- **W8. Inflight after a loss or a fault.** A lost session, a faulted job or a broken VM answers TRUE
  for every process with a job or a broken VM. Case i4.
- **W9. Another process's work counted.** Only the VMs of Process count. Case i5.
- **W10. A call that waits or takes a lock.** Both calls read DeviceLock-protected state and loop
  over the slots once. No case: by reading.
- **W11. A walked context reassigned.** There are two ways this could happen:
  - fresh allocation. The allocator's busy mask must include every walked context. Today ContextsBusy
    and ContextsRetained both keep a job-owning VM's context out after its device goes, because
    neither bit is ever cleared for it. A walked mask makes that independent of them. Case c1 clears
    both.
  - the A11 hand-off. A retained job whose context is walked is not handed over. The refusal is
    journalled (CREATE_DEVICE / HANDOFF, status STATUS_ACCESS_DENIED, detail the context) and
    counted; case c2, its own.
- **W12. The count.** AgxwG17WalkedSlotsRetired is the number of walked contexts whose VM went
  (DestroyDevice), each counted once. AgxwG17WalkedHandOffsRefused counts the refused hand-offs.
  Both are driver-key REG_DWORDs, written by the journal's flush writer
  (AgxwG17RenderFlushJournal), at PASSIVE, at every journal write. Case c3 reads them from the
  model's registry.

## F1 (R): a refused fence counted before an older fence that entered after it

The design at 118ba1ad (178-fence):
- A refused fence R waits for its predecessor: the newest fence that entered either submit DDI before
  it (AgxwCompletionNoteSubmitFence, Completion.c:822-843).
- The newest never moves back.
- So a fence A with P < A < R that enters after R is nobody's predecessor. When P completes, R counts
  and the notion moves to R while A still runs. QueryCurrentFence then answers R, and Windows may
  retire A's memory.

What Microsoft's pages say (from the pages as known, not re-read today):
- The refused fence "will be treated as completed after all previous packets on the hardware have
  been finished".
- DMA_COMPLETED, QueryCurrentFence and DmaPreempted.LastCompletedFenceId are single values. Both of
  these only make sense if one node's fences enter in increasing order.
- No page I know says that the submit DDIs of one node are serialized.
- Resubmissions after DMA_PREEMPTED re-enter with their old IDs (Flags.Resubmission).

The rule: a fence on DxgkDdiSubmitCommandVirtual is accepted only if it is not older than the newest
fence that entered either submit DDI before it, or it is a flagged resubmission. An older one is
refused before anything runs.

Why that is enough: AgxwCompletionNoteSubmitFence's compare-exchange orders the entries.
- Every accepted fence A was the newest when it entered.
- So for any refused R, every accepted A older than R entered before R, and so is at or below R's
  predecessor P.
- R counts only once the notion reaches P, which is at or above A.

- **R1. A first-time entry after a newer fence (the bug).** Sequence: 11 accepted; 13 refused
  (predecessor 11); 12 enters. 12 must be refused, with nothing queued, so 13 can never count while
  12 runs. Case r1.
- **R2. Two submit DDIs of one node at once (the executor's case (b)).** Y's DDI for 13 enters (its
  noting) before X's DDI for 12 enters. X runs to its answer while Y is still inside its DDI, and
  then Y refuses 13. X must be refused: it entered after a newer fence. Case r2 interleaves the
  real functions: the noting, X's whole DDI, then Y's answer.
- **R2b. The same race across the two DDIs.** The legacy DxgkDdiSubmitCommand (a paging fence 13)
  enters before the virtual DDI's 12. 12 must be refused. Case r3.
- **R3. A flagged resubmission of an older fence is still admitted.** That is the preempt path. Case
  r4, a guard.
- **R4. A repeat of the newest fence (F == predecessor) is unchanged.** That is F2's case, deferred.
  Existing case f7 covers it.
- **R5. The refused out-of-order fence counts only as covered.** A newer completion covers it, never
  early. f17 covers the case of a newer fence accepted first, and r1 checks the counters.
- **R6. A legacy out-of-order entry cannot be refused.** DxgkDdiSubmitCommand never refuses. It is
  counted and journalled. Its packet is CPU-completed: the paging work runs in BuildPagingBuffer, so
  no GPU memory access waits on it. Case r5.
- **R7. The first fence, with no predecessor, and a fence after the wrap.** UINT_MAX then 0 is
  newer, so both are admitted. Case r6, a guard.
- **R8. Evidence.**
  - Every out-of-order entry is counted in SubmitOutOfOrder: a new adapter LONG, appended, which
    takes the tail padding.
  - It is journalled as SUBMIT / FENCE_REFUSED, status AGXW_REFUSED_FENCE_JOURNAL_OUT_OF_ORDER
    (0x15), detail the newest << 32 | the fence: the first 16, then powers of two.
  - Cases r1 and r5 check both.

## Item 17 (C): counts in their own REG_DWORDs

On boot 178 the DDI journal's ring of 64 wrapped: 3,131 entries, mostly CREATE/DESTROY_DEVICE from
dwm's restart loop. The refused fence's entries were gone before the read.

The counts below are now written as driver-key REG_DWORDs. AgxwG17RenderFlushJournal writes them right
after AgxwG17rWriteSetRootCounts, at every journal write, at PASSIVE, as the flush owner:
- AgxwRefusedFenceSeen, AgxwRefusedFenceCompleted, AgxwRefusedFenceCovered,
  AgxwRefusedFenceLateSilenced and AgxwRefusedFenceOverflow;
- AgxwSubmitOutOfOrder (F1);
- AgxwJ813NoProducerRefused: the total over the kinds;
- AgxwG17BindsDroppedRefused: a new count of the submits AgxwG17RenderBindsDroppedLocked refused.
  It settles whether a refusal was a dropped-update mark (reason 40) or the lift (45).

- **C1. A count written only inside WriteSetRootCounts.** That function returns early until a
  SetRoot has been seen. The counts are written by their own function. Case k1 has no SetRoot.
- **C2. A count read from the wrong field, or summed wrong.** Case k1 sets every source to a
  distinct value.
- **C3. The binds-dropped count incremented on a path that does not refuse.** It is incremented
  only on the refusing return. Case k1 drives the real AgxwG17RenderBindsDroppedLocked.
- **C4. A name the sheet does not know.** The names are fixed here and in the case.
- **C5. A count written once and then stale.** It must be written at every journal write. Case k2.

When they are written, and what survives:
- Refusals and failures set JournalUrgent, so their write comes at once and is followed by
  ZwFlushKey. Other writes happen at most once a second.
- The adapter's counters are not reset by a TDR. The driver key outlives the TDR, so the values
  survive it.
- At shutdown, an urgent write has already been flushed to the hive. A later non-urgent write reaches
  disk at the hive's lazy flush or at a clean shutdown; a crash can lose it.
- The next boot's driver overwrites the values at its first journal write, so the read must come
  before the next boot's driver starts.

## Item 18 (J): device and process churn no longer fills the journal's ring

On boot 178 the DDI journal's 64-entry ring wrapped 3,131 times over, mostly with CREATE_DEVICE and
DESTROY_DEVICE from dwm's restart loop, so it showed nothing rare. The fix is sampling inside the
journal writer, AgxwG17rRecord in G17Render.c, keyed by DDI, so Process.c is not touched.

Each routine churn record kind is journalled for its first 16 and then at powers of two. There are
four kinds, each with its own running count:
- CREATE_PROCESS / RESERVATION / STATUS_PENDING, the entry written before the reservation call;
- CREATE_PROCESS / OK;
- CREATE_DEVICE / OK;
- DESTROY_DEVICE / OK.

The kind's running total goes into the entry, in where bits 16-31, saturating at 0xffff. That is the
cid field: these DDIs always pass it as 0 (AGXW_G17R_WHERE(vm, ctx, 0)), and CREATE_PROCESS passes
where = 0. So nothing a caller wrote is overwritten. The decoder prints the total as the entry's cid;
decode-ddi-journal.py is not mine and is unchanged.

- **J1. Churn floods the ring (the bug).** Case j1 runs 100 device create/destroy cycles and 100
  process creations around one rare record. The rare record is still in the ring, and the churn
  kinds hold 18 entries each: the first 16, then 32 and 64.
- **J2. A rare record of these DDIs sampled away.** Only the four routine kinds are sampled. Every
  other record of these DDIs is always journalled: failures, refusals, LOST, CONTEXT_RANGE,
  ALLOCATION, HANDOFF and its walked refusal, SCRUB, REDIRECTED, RETAINED, PUBLISH_FAILED,
  DESTROY_BUSY, BINDING, and a failed RESERVATION. Case j2 records a CONTEXT_RANGE failure after
  the 40th device.
- **J3. The total lost or wrong.** The journalled entry's where >> 16 is the kind's running count.
  Case j3 reads the 32nd CREATE_DEVICE.
- **J4. A sampled-away record still marks the journal dirty or urgent, or triggers a flush.** It
  must not: nothing new would be written. A sampled-away PENDING does not flush.
- **J5. Another DDI's records sampled.** SUBMIT, NOTIFY, SERVICE and the rest are unchanged.
  Case j4 records 40 SUBMIT / OK entries and finds them all.
- **J6. The hang evidence of CREATE_PROCESS's PENDING entry.** After the 16th process, a hang
  inside DxgkCbReserveGpuVirtualAddressRange is journalled only at the sampled counts. That is the
  trade the ruling makes: rare records survive, routine ones are sampled. No case.

## H1: no spin lock above DISPATCH_LEVEL in the TDR handler (the fresh reader's H1, ruled for boot 2)

At 0e449f47, AgxwG17RenderTimeout (G17Render.c:3201-3268) is written for a call nested above PASSIVE.
Every one of its branches calls AgxwG17rRecord, which takes KeAcquireSpinLock(&St->JournalLock)
(G17Render.c:372). The branches:
- the 'G17T' stop: the record at 3248, then KeBugCheckEx at 3251;
- the success over a GPU already off: the record at 3262, then AgxwCompletionArmPoll at 3266, whose
  KeSetTimer is itself limited to DISPATCH_LEVEL;
- the unified owner without the lift: the record at 3219.

Microsoft's pages, via the coordinator: DxgkDdiResetFromTimeout, DxgkDdiRestartFromTimeout and
DxgkDdiResetEngine are each called at PASSIVE_LEVEL. The DxgkCbNotifyInterrupt page says nothing about
a reset called from inside it.

Our own call sites: none can reach the handler above PASSIVE. AgxwG17RenderTimeout is called only by
AgxwResetFromTimeout (AppleAgxWddm.c:4984) and AgxwRestartFromTimeout (AppleAgxWddm.c:5139). Those
two are registered as the DDIs (AppleAgxWddm.c:5575-5576). No code of ours calls them, or the handler,
from an interrupt, DPC or synchronized routine.

So the above-PASSIVE branches run only if dxgkrnl ever nests the reset, which its pages do not
describe. The fix is made anyway.

- **H1-1. A spin lock on the 'G17T' stop above DISPATCH.** The bugcheck comes with no journal record
  and no lock. At or below DISPATCH, the record is still written before the stop. Case t7, at DIRQL
  and at DISPATCH.
- **H1-2. A spin lock, or a timer arm, on the already-off success above DISPATCH.** No record, and
  no AgxwCompletionArmPoll (KeSetTimer is limited to DISPATCH): it reports success touching nothing.
  Case t8.
- **H1-3. A spin lock on the unified-owner success above DISPATCH.** No record. Case t9.
- **H1-4. The records lost below the line.** At PASSIVE every branch records as before. Cases t1 and
  t6 already check this; t7 does at DISPATCH.

The model's KeAcquireSpinLock counts every acquisition above DISPATCH_LEVEL, and its
AgxwCompletionArmPoll counts every arm above DISPATCH_LEVEL.

## L8: a refused open never replaces an accepted job's persisted trace (the fresh reader's L8)

At 0e449f47 the order is:
1. AgxwG17rOpenJob's refusal (G17R:2275) calls AgxwG17rSchedulePersist(St, job, result) for a job
   that was never published.
2. The flush then hands it to AgxwG17SessionPersistJob (G17.c:1681).
3. That sets p->job = job and writes AgxwG17JobTrace and AgxwG17JobResult.
A second process's open, refused BUSY because the first one holds the boot's job graph (job item 90),
therefore replaces the accepted job's trace. Boot 2's diagnosis needs that trace.

- **L8-1. The accepted job's trace already scheduled or written, then a refused open.** The refused
  job is not scheduled, and the trace written stays the accepted job's. Case o1.
- **L8-2. An accepted job whose trace is not yet written, then a refused open.** The refused job is
  not scheduled either. Otherwise every later persist with no job named would write the refused
  job's trace, because p->job sticks. Case o2.
- **L8-3. The refused open's evidence.** It is not lost. It stays in the DDI journal (JOB_OPEN /
  JOB_OPEN_FAILED, with the failed stage and detail) and in the refusal record. The skipped schedules
  are counted (PersistRefusedKept). Cases o1 and o2.
- **L8-4. A refused open with no published job in the session.** Its trace is still persisted, as
  before, because it is the only evidence there is. Case o3, a guard.
