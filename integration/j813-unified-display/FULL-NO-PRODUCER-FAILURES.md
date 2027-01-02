# FULL unified start with no GPU producer (stage E): failure list

Written 2026-11-17 11:55 EST, before any stage E workflow or code. Ruled by the
coordinator: H1 is the FULL start (G17 firmware boot, then the display), the
refusing stub as user-mode driver, no GPU producer admitted. Admission design
(the coordinator's, sent for ruling in parallel): per-blocker admission
recorded in AgxwJ813UnifiedAdmissionV2; unarmed, unknown mode or any blocker
not admitted refuses exactly as today. Each item names the case or check that
must catch it (workflow `full-start-run.py` unless named otherwise).

Binding display rules on every item: no DCP restart, no setPowerState(0), no
whole-stream SID0 flush while live, DART error registers read only, the 40 ms
flip wait unchanged, nothing launched into the user's session, no input.

## A. Admission and refusal

FP1. Preflight opened wholesale: the STATUS_NOT_SUPPORTED return deleted
     instead of admitting per blocker. Check: one decision function per
     blocker; the start runs only when all three report admitted and the mode
     is full-no-producer; a mutant that admits a blocker unconditionally is
     caught by its case.
FP2. A correction to one blocker touches another: decisions share state.
     Check: each blocker's decision is a separate function with its own
     reason code; the V2 record carries one reason per blocker.
FP3. Unarmed / unknown mode / blocker refused does more than today: an arm
     consumed, the marker claimed, MMIO, the primary pool or POST touched.
     Cases: every refusal returns STATUS_NOT_SUPPORTED from the preflight with
     no arm consumed, no marker, no pool, no G17 map/boot, no DCP call.
FP4. V1 record changed for the old decoder. Check: V1 keeps its exact
     layout (magic 'J13U' 0x5533314a, version 1, size); its `blocked` field
     is the mask after admission: 7 when the resource admission failed or
     the refusal came before a mode was chosen (unarmed, unknown arm value,
     DCP session arm absent or not accepted); the mask of the blockers not
     admitted when the mode was chosen but a blocker refused (2 when the
     no-producer gate is missing or reports another version); 0 only when
     the full-no-producer start is admitted. Corrected 2026-11-17: the
     earlier text said 7 for every refusal. V2 is a new value name
     AgxwJ813UnifiedAdmissionV2 with its own magic, version and size and a
     new decoder file name.
FP5. Arms peeked with side effects, or the DCP arm judged by a different
     accept list than the display core's. Check: the preflight only reads;
     the KMD's accepted DCP session-arm values are source-checked equal to
     the display core's SessionArms[] list.
FP6. Mode ambiguity: J13U present together with a display-first 'J13D' or
     another start mode. Case: anything but exactly J13U + an accepted DCP
     session arm is refused (unknown mode).
FP7. Restart in the same boot. Already refused by the retained-owner check
     at the preflight top (J813UnifiedResourcesReady) and the once-per-boot
     marker; case kept.
FP8. Admission state not fixed for the boot: the no-producer state can be
     cleared or changed after the start. Check: it is set once, by the
     admission, before the start, and nothing writes it afterwards (source
     check: one writer).

## B. Primary (blocker 1)

FP9. Admitted without the evidence the coordinator requires: the coherence
     work committed (it is, in 32ec3e8), shim.h and provision-shim.h
     building (stage A, eb2058b), and one E2E taking a CPU-written standard
     primary through Present, the snapshot copy, a v3 Map/flip in the DCP
     model, D590 retire and snapshot reuse, for three or more presents with a
     delayed predecessor D590, plus STANDARD-PRIMARY-FAILURES.md items 5, 9,
     10 and 13 as cases. If that E2E is not written and passing, the primary
     decision must stay "not admitted" with reason "evidence missing", and
     the start keeps refusing. No weaker substitute.
FP10. GPU-direct primaries admitted: in the no-producer state only the
     standard CPU-visible primary path may present. A direct-scanout GPU
     primary needs a GPU writer that the state forbids. Check: the primary
     decision names the standard path only; with the refusing stub no UMD
     can ask for a direct-scanout primary [inferred: those come only through
     UMD private data]; a submit that would write one is refused (FP15).
FP11-13 (existing coverage, kept): zero overwrite (item 5), two held frames
     refuse a third (item 9), stale release cannot decrement a recycled
     owner (item 10), partial copy poisons (item 13) — run-standard.py.

## C. GPU lease (blocker 2): no GPU producer

FP14. State set after work could arrive. Check: the state is set in the
     preflight, before AgxwG17BackendStart, and read by the submit gate.
FP15. A refused kind slips through. Kinds that would queue G17 work after
     the start, all entering through AgxwG17RenderSubmitLocked
     (Submit.c's AgxwSubmitG17Locked is its only caller): a render command,
     a compute command, a submit carrying a v6 primary-write declaration
     (AGXW_SUBMIT_PRIVATE_VERSION_V6), and with them the job open, job
     publish, hand-off rebind and compute check reached only from there.
     Cases: each kind classified and refused with its own recorded reason
     (DDI journal reason AGXW_G17_REASON_NO_PRODUCER, existing journal
     layout), counted per kind.
FP16. Present, CDD copies and paging blocked by mistake. They do not pass
     through AgxwG17RenderSubmitLocked [inferred from Submit.c routing; the
     render path is entered only after the G17 VM walk]. Check: the gate sits
     in AgxwG17RenderSubmitLocked only (source check).
FP17. A job reaches the firmware after the start some other way. Inventory
     of km calls into the job/boot cores (grep, 2026-11-17): job open,
     publish, rebind, compute check and the service of pending/in-flight
     generations (all need a job or a pending submit, which only an accepted
     submit creates); scrub (DestroyDevice, needs a job); TTBAT publish /
     replace / redirect from SetRootPageTable and DestroyDevice (writes the
     context table under the handoff lock, rings no doorbell, queues no
     work: allowed and stated); G17.c's job runs (boot probe mode only, not
     FULL). Check: source check that every km call to agxw_g17_job_open /
     _submit / _run_* / _submit_compute sits in a function reachable only
     from AgxwG17RenderSubmitLocked or the pending service; workflow case
     that a refused submit leaves no job and no pending entry [model].
FP18. Prewarm. What it does [checked: AgxwG17PrewarmWorker/Pass]: a system
     work item allocates contiguous memory blocks (AgxwG17AllocateContiguous)
     for the job memory plan and publishes them into the job pool
     (agxw_g17_job_pool_claim/_publish); it submits nothing to the firmware
     and maps nothing for it. Nothing later in the start depends on it (it is
     the last start step). Ruled default: it does not run in the no-producer
     state, so H1 has the firmware booted and idle. Case: start in the state
     runs no prewarm; stop's prewarm quiesce finds none.
FP19. The 2 ms completion poll or the idle service queues work. They poll
     mailboxes and report rings and service in-flight generations only
     [inferred from AgxwG17RenderService]; with no job nothing is sent.
     Stated; hardware evidence = DDI journal shows no JOB_OPEN/JOB_SUBMIT.

## D. Cadence (blocker 4)

FP20. Cadence called "closed". It is an accepted limit: nominal timer
     cadence, not physical vsync. Check: V2 reason for blocker 4 is
     "accepted limit: nominal cadence"; GetScanLine still refuses for J813.
FP21. Nominal interval differs from the reported mode's refresh. Check at
     AgxwStartDisplayFlip for the unified owner: the period (100 ns) must
     equal 10^10 / refresh_millihz within one 100 ns step, else the start
     fails before publication; workflow cases for equal, off-by-one and
     wrong.
FP22. Late or missing D590: a frame released by time, the displayed cookie
     advanced by the timer, or a held frame overwritten. Required case:
     D590 late and never: frames hold, the cookie does not advance, nothing
     is released by time. Coverage: AppleDisplay session test item 56
     (AppleDisplayDirectSessionCoreTests.c, sim.hold_d590: no D590 in time,
     the owner's flip_begin returns BUSY with the frame still in flight,
     nothing lost; the D590 then lands and the owed region is flipped) and
     the standard-scanout workflow's late (5 s) and never (2 s observed)
     cases (standard-scanout-e2e.c). Corrected 2026-11-17: the "dcp: late"
     line in the session tests is a syslog echo string and the
     swap-never-latched line a synthetic crashlog string; neither tests
     D590. The KMD vsync path (Display.c:523-530 comment: D590 controls
     retirement) is not modeled.

## E. Arms

FP23. An arm left set after a failed start that consumed one. The FULL
     start consumes AgxwJ813UnifiedArm (driver key) first; the display core
     later consumes DcpSessionArm and, if present, DcpProbeArm
     (driver key\Parameters) inside AppleDisplayLibraryStartDevice. A
     failure between the two (pool, G17 map/boot, params, render init) would
     leave both DCP arms set. Check: after the unified arm is consumed, every
     failure path deletes DcpSessionArm and DcpProbeArm before
     returning; cases for each failure stage (profile/arm/marker/pool/boot/
     render-init/display/sources/flip) record which arms remain: none after
     consumption; all three before it (refusals).
FP24. Arm deleted although the start never consumed it (a refusal before
     the unified arm): forbidden, the operator's arm must survive a refusal.
FP25. The display core's arm handling changed. It is not touched; the KMD
     only deletes the two DCP values on failure after its own consumption.

## F. Failure paths after the owner is attached (what the panel shows)

FP26. AppleDisplayLibraryStartDevice fails inside (owner attach, caps,
     mode, POST acquisition): the library fails closed before POST
     acquisition is completed [checked earlier: AppleDisplay.c 1977-2063
     stages]; the panel keeps the firmware framebuffer, BasicDisplay keeps
     POST [inferred]. The GPU firmware stays booted and retained.
FP27. Sources/children not 1/1, or AgxwStartDisplayFlip fails (including
     FP21's cadence refusal): the owner is attached and POST is held by the
     library; the start returns failure with everything retained (no G14
     rollback, SubmitStopping set). No flip has been issued, so the panel
     still shows the boot framebuffer through the DCP [inferred].
     Corrected 2026-11-17: the earlier text said dxgkrnl does not call
     StopDevice for a failed start. PnP does remove a device whose start
     failed, and AgxwRemoveDevice called AgxwStopDevice first, which for the
     unified owner ran AgxwStopUnified: flip quiesce, the G17 firmware
     stop, and the display core's never-proven stop path.
     Now M1 (618962c, 546f371, 70040a1, power branch): once the unified arm
     was consumed and the lifecycle never published, Remove keeps every
     owner, runs no stop stage, pins the driver image and the PDO until
     reboot, and returns STATUS_SUCCESS. POST is not handed back, and
     BasicDisplay cannot be relied on to draw (M7). Cases: the power
     workflow (integration/j813-unified-power).
FP28. Any trap condition (DCP restart, setPowerState(0), whole-stream SID0,
     DART error write) on these paths: model traps in the existing display
     workflows (quiesce-e2e, scanout-verify) stay green.

## F2. Reviewer items M4, M5, M7, M8 (2026-11-17)

M4. A TDR on the unified owner reaches the G14 recovery: ResetFromTimeout
    and RestartFromTimeout falling through to AgxwTryFullGpuRestart, i.e.
    AgxwRestartAscCpuRetained and a second firmware handoff, which hangs
    this machine (AgxwStartDevice comment).
    Facts:
    - Presents and paging complete on the CPU: the CDD blt into the
      standard primary, the snapshot copy, CPU paging.
    - With no GPU producer, no job reaches the firmware (the gate).
    - So a TDR needs a stuck packet: a fence that is never signalled, such
      as a present whose completion is lost.
    Required: both DDIs take the G17 handler for the unified owner in every
    state: live, poisoned after D3, no G17 session, a failed start kept
    until reboot, the owner predicate false with the arm consumed, or only
    the resource admission set. AgxwTdrUsesG17Handler decides; any one
    unified fact is enough, and none depends on a session existing.
    What dxgkrnl gets: STATUS_SUCCESS from both DDIs, software only, no ASC
    access.
    - Without a session the handler does nothing else.
    - With one, it marks the timeout pending; the next service step faults
      the session and later work is refused (a wedge).
    - Why success: a failing DxgkDdiResetFromTimeout escalates to bugcheck
      0x116. The existing route's comment says "instead of a guaranteed
      0x116"; the WDK contract was not re-read here.
    - dxgkrnl then treats the adapter as reset, aborts the timed-out packets
      and resumes; on this owner nothing is on the GPU.
    Case: the transaction workflow's tdr-* cases (six states, plus a
    contrast showing the G14 sentinel is reachable for a non-unified
    adapter). Mutant tdr-guard-removed is killed. Source checks:
    AgxwRestartAscCpuRetained is reachable only through
    AgxwTryFullGpuRestart, which only AgxwRestartFromTimeout calls after the
    guard; the G17 handler calls no ASC or firmware function.
M4b. Ruling 10 (supersedes ruling 9's deferred-step form). For the unified
    owner, AgxwG17RenderTimeout records the timeout and returns success. It
    sets no TimeoutPending, no Lost and no fault, and arms no poll, so the
    deferred step (agxw_g17_boot_fault, cpu_stop_all) is never armed and CPU
    access readiness is unchanged. Readiness gates the CDD blt, the snapshot
    refill, primary paging transfers and the unified stop's stage 0. A
    refused primary paging transfer fails as
    STATUS_GRAPHICS_ALLOCATION_BUSY, which is bugcheck 0x10E on the next
    move of a primary (boot 105).
    Flip slots across a timeout: nothing is touched. A pending present stays
    pending, and the queued flip slots stay queued.
    - If the timeout's cause is a present whose D590 never comes (M5), the
      worker keeps breaking on the pending present. The 8 slots can then
      fill, and the post-restart SetVidPnSourceAddress returns
      STATUS_DEVICE_BUSY (AppleAgxWddmDisplay.c:4472-4476): the flip is not
      queued.
    - What dxgkrnl does next is its own. The likely end is another timeout
      after TdrDelay and the frozen picture (M5); past TdrLimitCount the
      machine crashes.
    Case: the standard-scanout workflow runs the actual AgxwG17RenderTimeout,
    AgxwG17rTakeTimeoutLocked and AgxwG17rServiceLocked: reset, restart,
    five services, then readiness and a CDD present. A render-only contrast
    keeps today's behaviour. Mutant tdr-unified-pending (today's form) is
    killed.
    Named open item for after the arm: a real firmware fault while idle (the
    idle poll's agxw_g17_boot_fault) still makes readiness FALSE and wedges
    the display paths. On the sheet that is the frozen-picture ending.
M5. A late or missing flip completion, or a DCP crash.
    - The cookie never advances, and the vsync timer keeps reporting the
      displayed address.
    - dxgkrnl keeps the flip outstanding, the compositor's presents block,
      and the desktop freezes until reboot.
    - Nothing here recovers it; this is a stated risk of the first armed
      run. The cookie and no-release-by-time behaviour are covered by the
      cadence workflow's FP22 cases and session item 56.
    - Fix (b) holds: a late D590 copies nothing (SNAPSHOT-FLIP-FAILURES.md
      SF4).
M7. BasicDisplay after a failed unified start. Whether dxgkrnl falls back to
    BasicDisplay is a hardware question. Nothing in the driver, the sheet or
    the runner may rely on it.
M8. A device restart or disable on the armed boot after a successful start
    runs the full unified stop: flip quiesce, the G17 firmware stop, and the
    display core's stop path, which has never completed on hardware.
    - The runner's sheet forbids it.
    - The power branch's commit B (the Stop DDI guard) is the code side;
      until it is picked, nothing in this tree prevents it.

Coverage status of items the reviewer listed as without a case:
- FP10: inferred; no case. A direct-scanout primary needs a UMD request,
  and the refusing stub makes none.
- FP16: a source check only. It proves the gate precedes the later calls
  in AgxwG17RenderSubmitLocked, not that it is the only gate site.
- FP17: a source check over `AppleAgxWddmUnifiedRender.c` *(formerly `AppleAgxWddmG17Render.c`)* and `AppleAgxWddm.c` only
  (the gate worker extends it).
- FP19: stated; the hardware evidence is the DDI journal.
- FP22: covered as listed above.
- FP26: inferred; hardware answer.
- FP27: covered by the power workflow for Remove; what the panel shows is
  inferred.
- FP29: V2 and AgxwJ813SnapshotCopyV1 carry no pointer by layout, checked
  through their decoders; no explicit pointer-scan case.

## G. Evidence and regressions

FP29. V2 record or refusal reasons carry a kernel pointer. Durations,
     counts and codes only.
FP30. Adapter crash-snapshot size changes silently. New adapter fields are
     appended only, with the size assertion and its history comment moved
     together.
FP31. Any previously passing workflow regresses; counts compared each step.
FP32. The SYS is rebuilt from a dirty tree. Built from the commit, clean.

## H. Operator values for an armed H1 (runner's sheet), and what remains

To set before the start (device driver key unless noted; REG_DWORD):
- AgxwStartMode = 2 and AgxwDiagnosticHardwareProfile = 1 (the package INF).
- AgxwJ813UnifiedArm = 0x4a313355 ('J13U'), one-shot.
- Parameters\DcpSessionArm = one of the display core's accepted session
  arms ('D13B','D13C','D13D','D13G','D13H','D13I','D13L'; which one is the
  display worker's call), one-shot. Parameters\DcpProbeArm only if the
  display sheet asks for it.
- No other start value is required; every tunable read on the way has a
  default (j813-unified-stage-bd.md, answer 5).

Left behind by the driver (device driver key unless noted), to be checked
against the code once stage E lands:
- After any preflight that reaches the record: AgxwJ813UnifiedAdmissionV1,
  AgxwJ813UnifiedAdmissionV2 (new).
- After a refusal: the arms unchanged; nothing else.
- After the unified arm is consumed: AgxwJ813UnifiedArm gone; the
  volatile marker HKLM\...\Control\AppleAgxWddmStarted; on any later
  failure DcpSessionArm/DcpProbeArm gone (FP23).
- After the G17 boot: AgxwG17BootTrace (v3), AgxwG17BootResources,
  AgxwG17BootOutcome; render init: AgxwG17DdiJournal (worker flush),
  AgxwG17RefusalCount.
- After the display start: AgxwAdmissionTrace (display start stage), the
  display core's AppleDisplayDirectProbeV1 and owner record.
- Refused submits after the start: DDI journal entries with
  AGXW_G17_REASON_NO_PRODUCER and the per-kind counts in V2's live copy
  [to be decided in code: persisted with the journal flush].
