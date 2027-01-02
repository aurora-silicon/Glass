# GPU performance checklist

> [!NOTE]
> **Historical J414s performance log (frozen at `0.1.874`).** Measurements
> below cover the legacy J414s (`T6020`) Triton+DXVK / AGBP bring-up series
> (`0.1.819`–`0.1.874`); `HARDWARE-ITERATIONS.md` referenced below is an
> archived external log not committed in Glass. On `unified-windows` HEAD,
> `AppleAgxWddm.sys` (`DriverVer 0.1.999.0`, WDDM 2.4 `0x9006` / opt-in 2.5
> `0xA00B`, `AgxwStartMode=2`) runs unified display+render (PR #310/#311) with
> Pure Dynamic UMA default and native Mesa `AuroraD3D11.dll` + ARM64X
> `AuroraD3D12.dll` across M1–M6 (`G13`–`G18`). See [`README.md`](README.md).

This is the measured optimization queue for the Apple M2 Pro WDDM stack. A
box is checked only after the implementation has passed its stated gate.
Hardware-negative changes were recorded in an external `HARDWARE-ITERATIONS.md`
log (not in this repository) and do not become performance claims.

## Current measured budget

0.1.874 supplies the freshest complete cost attribution. It is not a stable
package: Windows left source visibility off and the panel blacked out despite
846/846 completed kicks, 690/690 flip presents, zero outstanding fences, and
no TDR, GPU fault, poison, firmware-down transition, paging failure, or submit
failure. Track that display/source-lifecycle defect separately from submission
optimization.

Across those 846 completed submissions, backing and ownership retention cost
**1.799 ms/submit**: read retention 1.097 ms and write retention 0.362 ms were
the named leaders. Final synchronization cost **0.574 ms/submit**, of which the
retained-plan validation walk alone cost **0.508 ms**. Materialization cost
**0.180 ms/submit** while clearing **3.89 MiB** of VM storage every time, and
publication cost **0.119 ms/submit**. Completion processing acquired
`DeviceLock` 11,358 times, or **13.43 lock epochs/submit**. Prioritize retained
permission reuse, no-fail completion-driven backing admission, count-bounded
materialization reuse, dirty-range publication, and completion batching in
that order; re-rank with a matched hardware bracket after each isolated gate.

0.1.873 passes the isolated executable-publication gate. It keeps exact
end-of-record command-uploader publication and also republishes only the
immutable dynamic BG/EOT ranges referenced by each completed command buffer.
A clean boot plus 24 desktop selection drags reached 554 KMD submit calls, 552
successful kicks, and 502/502 scanouts with zero stage-1003 or stage-1104
failure, zero submit-DDI rejection, zero DMA fault or TDR, and zero outstanding
fence. Preserve both Honeykrisp publication fixes.

This is not a full stability or performance claim. 0.1.873 retains the 0.1.872
KMD, whose Explorer-restart trigger exposed a firmware event timeout and a
teardown/recovery `DeviceLock` inversion. The fixed 512-node backing metadata
also remains smaller than legal aggregate multi-queue demand. Test those as
separate KMD iterations before taking another performance bracket.

0.1.872 is a provisional command-publication pass but not a stable package.
Honeykrisp now republishes each reusable main and USC command BO's exact used
range at `EndCommandBuffer`, after stream merge and terminator writes. A clean
baseline, 24 desktop selection drags, and shell/flyout activity reached 1,404
KMD submissions without either stage-1003 or stage-1104 executable rejection.
All 1,404 kicks and 747/747 scanouts completed, with zero outstanding fences
and no firmware, poison, or kick failure.

Two independent KMD failures remain. Backing preparation rejected two submits
at stage 15 with `STATUS_DEVICE_CONFIGURATION_ERROR`, although later work
completed. Restarting Explorer exposed a firmware event timeout; the following
transport/reset fault reports drove recovery, and queue teardown then recorded
88 stage-64 `STATUS_IO_TIMEOUT` failures while holding the lock recovery needed.
Do not claim the package stable or use this run as a performance bracket.

0.1.871 is hardware-negative without a performance claim. Its clean v142
baseline had zero failures, but a bounded desktop drag reproduced the same
Explorer stage-1104 direct-WC all-zero executable after successful exact
publication. A following bounded shell/flyout exercise bugchecked `0x119/2`
because a submit DDI returned `STATUS_INVALID_PARAMETER`; this was a GPU
scheduler bugcheck, not an AIC/IPI stall.

0.1.870 is hardware-negative before its performance bracket. Serializing
Honeykrisp's shared BG/EOT cache and shader-upload pool closes a real legal-
concurrency race, but the clean GPU-on boot still recorded one stage-1003
`STATUS_INVALID_IMAGE_FORMAT` rejection before the first benchmark. During
light interactive use the user felt obvious intermittent hitches while the
count rose to ten stage-1003 rejections plus one stage-1104 rejection. A
desktop selection drag raised stage 1003 to fourteen and left source visibility
off, blacking out the panel. The GPU still had zero outstanding fences and no
TDR, fault, poison, kick, firmware, or scanout corruption. Preserve the cache
lock, split the compute validator's exact failure boundary, and do not
attribute a performance delta to this rejected run.

0.1.869 is hardware-negative. Its matched triangle added 738 KMD submits and
measured **0.951 ms KMD CPU/submit**: backing retention 0.513 ms/full submit,
final synchronization 0.195 ms, materialization 0.080 ms, lock wait 0.069 ms,
publication 0.055 ms, and preflight 0.033 ms. Retained-plan work alone was
0.163 ms/full submit. The app reported 123.41 fps and 2.636 ms per `Present`,
but only 109 physical presents completed in 4.862 seconds, or 22.42/s. The
bracket copied 109.11 MiB into allocation shadows and generated 3,872
scheduler DPCs. These are matched deltas, not since-boot totals.

The bracket itself had no correctness failure, but a fresh Explorer exercise
immediately afterward produced two stage-1003
`STATUS_INVALID_IMAGE_FORMAT` submit rejections and four downstream
`D3DERR_DEVICELOST` reports. The panel blacked out even though the GPU had zero
outstanding fences and no TDR, firmware, kick, poison, or scanout failure.
Stage 1003 is the compute-executable validation pass; instrument each of its
fail-closed exits before changing synchronization. The opt-in BG/EOT producer
records from a separate process were source/mapped-identical and nonzero, but
they do not explain this compute failure.

0.1.868 gives the preceding clean submit profile and the
exact remaining stability boundary. Its matched 600-frame flip bracket added
739 submits at **0.720 ms KMD CPU/submit**: backing retention 0.385 ms, final
synchronization 0.145 ms, materialization 0.064 ms, lock wait 0.053 ms,
publication 0.043 ms, and preflight 0.024 ms. The bracket copied 90.67 MB into
allocation shadows and generated 3,940 scheduler-DPC requests. The subsequent
Explorer submit reproduced stage 1104. v141 proved a live direct-WC code VA
that remained all-zero after exact publication and readback; UAT, ownership,
publication, and physical readback succeeded. Do not weaken synchronization or
the all-zero guard. The next correctness step is matching the exact code VA to
Honeykrisp's opt-in BG/EOT source and mapped-upload fingerprints.

The same boot's earlier 10-second idle delta made only two GPU submits,
synchronized 1.25 MiB total, performed no auxiliary-ring work, and ran four
completion-rescue polls. The 139.8 scheduler DPCs/second are predominantly the
fixed 120-Hz display-vsync path. The large remaining waste is therefore the
active submit path, with a smaller non-vsync work-admission excess; idle no
longer performs the former continuous whole-BO synchronization.

0.1.865 moved the existing v5 direct-publication boundary before KMD indirect
executable readback and included Honeykrisp's 32-slot lazy staging ring. The
former stage-1104 BG failure did not recur, but the hardware gate is negative:
one DWM submit failed at stage 1003 with `STATUS_INVALID_IMAGE_FORMAT` and the
taskbar clock became visibly corrupted. The following submit-heavy process then
failed AGX queue creation at KMD step 8 with `STATUS_INSUFFICIENT_RESOURCES`, so
the 32-slot throughput delta was not measured. Preserve the early-publication
ordering while resolving the remaining compute-readback and queue-reservation
failures; do not claim the staging ceiling until both gates pass.

The clean 0.1.863 performance reference remains **0.962 ms per added submit**
end to end and **0.203 ms KMD CPU per submit**. ETW now attributes **0.980 ms
mean** and 93.8% of the critical submit-start interval to Honeykrisp waiting for
one of only two command-staging slots. A tested 32-slot lazy ring is built in an
isolated Mesa worktree and is the next performance iteration after the
publication-order gate.

0.1.862 is the current hardware-positive package. It makes ambiguous generic
DXVK accesses fail closed while preserving exact ranges at proven read sites.
The 0.1.861 rendering corruption was gone, the GPU stayed `CM_PROB_NONE`, and
the bounded gate accumulated 2,658 GPU completions plus 510/510 completed
scanouts with zero new TDR, poison, paging failure, kick failure, or crash dump.

Its matched 120-frame pair measured **1.016 ms per extra submit**, preserving
most of 0.1.861's unsafe 0.964 ms result and remaining about 10% below 0.1.860's
1.132 ms median. KMD CPU averaged **0.703 ms per `SubmitCommand`** across 2,111
calls. The remaining phase costs are final synchronization 0.362 ms, backing
retention 0.170 ms, lock wait 0.050 ms, publication 0.043 ms, materialization
0.042 ms, and preflight 0.030 ms. Within final synchronization, retained-plan
work is 0.207 ms and render-executable validation is 0.152 ms; these are again
the largest submit-side targets after restoring correctness.

The larger smoothness defect is independent. The no-extra run emitted 121 app
submits for 120 frames and the whole bracket saw 279 KMD submits for 140
physical flips, yet `Present` consumed **44.339 ms/frame**. At approximately one
app submit and two system-wide submits per displayed frame, even eliminating
KMD submit CPU entirely cannot recover the missing 36 ms. Present turnaround is
the first-priority profiling target while submit-side work continues in
parallel.

0.1.861 is hardware-negative despite a real submit-path reduction. Its private
producer protocol measured 0.964 ms per extra submit and 0.519 ms of KMD CPU per
`SubmitCommand`, but it exposed rendering corruption because DXVK's generic
`DxvkAccess::Write` lifetime classification does not prove that the command only
writes the resource. At least the swapchain cursor path samples a CPU-written
image and then tracks it as `Write`, bypassing the new producer declaration.
The next gate must make every ambiguous generic access fail closed while keeping
exact command-read ranges precise. Do not claim or retain 0.1.861 as a default
until that hardware correctness gate passes.

The measured remaining KMD phases in the 2,097-submit heavy bracket are backing
retention 0.237 ms/call, final synchronization 0.116 ms, materialization 0.050
ms, publication 0.049 ms, preflight 0.030 ms, and lock wait 0.026 ms. The
retained-plan pass alone is 0.091 ms. Independently, the no-extra-submit run
still spent 36.717 ms per frame inside `Present`; raw submit optimization cannot
turn that path into 120 Hz by itself.

0.1.860 is the prior hardware-positive package. It removes the CPU wait for a
prior fragment/compute event to retire. The driver now matches Asahi's queue
model: snapshot the live prior event, build the dependent plan, and create the
prepared queue record in one uninterrupted `DeviceLock` epoch. That record
pins the source event slot across the later lock drop, while the firmware
barrier preserves the dependency itself.

Three 300-frame submit-heavy pairs measured 1.092, 1.132, and 1.140 ms per
extra submit, median **1.132 ms**, versus about 1.39 ms on 0.1.859. Across
17,518 SubmitCommand calls, driver CPU averaged **0.791 ms/call**. Preflight
fell from 0.761 ms on 0.1.859 to **0.030 ms**, with zero barrier sleeps. The
remaining phase costs are final synchronization 0.381 ms, backing retention
0.233 ms, publication 0.054 ms, materialization 0.052 ms, lock wait 0.034 ms,
and setup/cleanup 0.008 ms combined. Final sync splits into direct publication
0.133 ms, declared synchronization 0.117 ms, retained-plan work 0.110 ms, and
executable validation 0.020 ms.

The two-minute hardware gate completed 17,499 GPU submissions with zero paging
failure, poison, transport wait, kick timeout, kick failure, or driver/service
failure. The GPU node remained `CM_PROB_NONE` and DWM stayed alive. This is a
hardware-positive default, but it is not the smoothness fix: the zero-extra-
submit frame path still varied from 21 to 27 fps and spent 33-40 ms inside
`Present`, so present/DWM pacing remains independently open.

0.1.838 was the earlier read-retention reference. It keeps a read-retention
snapshot across a committed level-0 page-table update only after proving the
exact changed GPU-VA span is disjoint from every retained read range. The
adapter reached the desktop with `CM_PROB_NONE`; DWM, Explorer, and Settings
remained responsive, with zero system display fault, TDR, firmware-down,
completion fault, or poison event.

A fresh five-second Settings/DWM bracket completed 103 SubmitCommand calls,
100 full submit phases, and 35 exact presents. Submit CPU averaged 2.777
ms/call, down 28.4% from the 0.1.837 Settings bracket. Read retention averaged
0.979 ms/full submit, write retention 0.242 ms, materialization 0.248 ms, and
the retained-plan pass 0.392 ms. Direct publication was 0.148 ms, declared
synchronization 0.057 ms, and executable validation 0.067 ms.

The range proof cut read-retention invalidations from 19 over 76 submits to
three over 100 full submits, an 88% reduction per submit. It also kept the
publication authority live often enough to cut retained-plan time 40.6% from
0.659 ms to 0.392 ms. This is a hardware-positive default.

It did not finish retention. The cache still rebuilt 39 times and walked
276,106 16-KiB pages, about 7,080 pages per miss, despite only three epoch
invalidations. Exact read-vector changes and the single retained snapshot now
dominate misses. Do not repeat the failed 0.1.825 whole-vector cache idea
without first proving key reuse. The architectural target remains explicit
range/allocation shadow mapping state, so direct VidMm pages never enter the
owner census.

The same bracket cleared 443,139,680 bytes of per-VM materialized storage,
4.23 MiB/full submit, and named 477,233,152 bytes through shared publication,
4.55 MiB/full submit. No allocation-shadow copy-in occurred during the
bracket. These are real structure initialization/publication costs, not
physical allocation-shadow copies.

0.1.837 changed process admission, not the 0.1.834 submit pipeline: the system
DXGPROCESS created during StartAdapter finalization is accepted once hardware,
firmware, policy and UAT are ready, while allocation/context/submit admission
remains gated by the terminal `Started` state. The adapter reached the desktop
with `CM_PROB_NONE`, all nine GPU start stages and display stage 11 complete,
and zero compositor fault, TDR, firmware-down or poison event.

A fresh five-second WinUI/DWM bracket on the exact v137 diagnostics contract
completed 76 SubmitCommand calls and 35 exact presents. Submit CPU averaged
3.879 ms/call: backing retention was 2.366 ms, final synchronization 0.935 ms,
materialization 0.323 ms, publication 0.141 ms, and preflight 0.095 ms. Within
backing retention, read retention cost 1.047 ms and write retention 0.367 ms.
Within final sync, retained-plan validation cost 0.659 ms, direct publication
0.160 ms, executable validation 0.083 ms, and the declared clean pass only
0.031 ms.

The read-retention cache hit 54 of 76 lookups, but 19 process page-table
mutations invalidated its global epoch in five seconds. Its 22 misses walked
238,811 16-KiB pages, or 10,855 pages per miss, merely to find allocation
shadows; final synchronization visited only 23,460 direct pages over the same
window. The immediate design target is therefore range/allocation-scoped
shadow lifetime metadata, not a larger exact-vector cache. Asahi's model is
the reference: BO mapping and lifetime are explicit mapping state, not
rediscovered by a whole-VM census at every submit.

No allocation-shadow copy-in occurred during that WinUI bracket, so the
384,368,640 logical declared bytes are not reported as physical copying. The
separate materialization counters did clear 397,478,176 bytes of per-VM
storage, or 4.99 MiB/submit, and shared VM publication named 420,675,584 bytes,
or 5.28 MiB/submit. Those are the next structure-reuse targets after retention
and final-sync plan validation.

The idle DPC count is not a GPU-scheduler polling floor. The bracket recorded
1,466 legacy vsync notifications, 1,468 scheduler notifications and 1,481 DPC
generations. Probe launch overhead was outside the nominal ten-second sleep,
so the printed 148.1/s was inflated; 1,466 notifications at the fixed 120-Hz
mode account for 12.22 seconds and essentially the entire idle DPC stream.
Only two scheduler notifications and 15 generations were not paired with a
vsync. Preserve the required display DPC. Demand gating applies only to the
proven non-vsync excess under active work: the WinUI bracket recorded 1,231
vsync notifications, 1,307 scheduler notifications and 1,762 generations.

The 4,190 submit entries and 4,014 completions quoted in commit `a1550aa` are
not 0.1.837 evidence. The first wrapper run aborted on a stale probe ABI and
left older August 22 `bench-tri120-after` and delta files in place; those
preserved counters were mistakenly read as the new bracket. They are discarded.
The exact v137 idle and WinUI brackets above are the corrected 0.1.837 record.

0.1.828 is the current controlled Steam bracket. Across 256 SubmitCommand
calls, 251 real final synchronizations, and 228 exact presents, total submit
CPU was 1.708 ms/call and final synchronization was 0.828 ms/submit while the
driver classified 2,221.6 direct pages per submit. Declared synchronization
was 0.157 ms, plan validation 0.626 ms, backing retention 0.569 ms,
materialization 0.175 ms, and publication 0.115 ms. The per-page WC topology
certificate replayed 523,256 of 557,634 candidates (93.84%), read-retention
hit 239 of 251 lookups, and all kicks and presents completed exactly. Submit
failures, TDR, GPU fault, firmware-down, poison, kick failure, display
mismatch, outstanding fences, broadcast publication, and certificate
publication failure were zero.

0.1.828 adds an exact caller-owned physical-table alias cache to the retained
0.1.827 WC certificate. Its bracket carried 69.5% more direct pages per submit
than the 0.1.827 cumulative record, so this is not a matched percentage claim.
Even under that heavier census, total submit time fell from 1.875 to 1.708 ms,
declared synchronization from 0.268 to 0.157 ms, and backing retention from
0.736 to 0.569 ms. The remaining dominant submit cost is now the redundant v5
plan pass at 0.626 ms. The same bracket cleared 1,240,720,768 bytes of VM
structure storage (4.71 MiB/submit) and generated 5,648 scheduler DPC epochs
(22.5/submit), preserving the next memory and idle targets.

0.1.824 is the new matched Steam reference. Across 456 SubmitCommand calls,
450 real final synchronizations, and 430 exact presents, total submit CPU was
2.518 ms/call and final synchronization was 0.625 ms/submit. WB cleaning was
only 0.0110 ms across 15.24 pages per submit, versus 1.122 ms and 2,267 pages
in 0.1.822. This is a 99.0% WB-clean CPU reduction and a 99.3% WB-page
reduction. The driver used local WC publication only and recorded zero submit
failure, TDR, GPU fault, poison, kick failure, broadcast publication, or
compositor fault.

The subsequent 6,001-move Steam/hardware-cursor gate remained stable for 2,259
additional submits and 2,197 exact presents. It also identifies the next large
cost without ambiguity: final synchronization visited 4,270 direct pages per
submit and cost 2.400 ms while cleaning only 7.24 WB pages. Repeated physical
census/classification of already-known WC bindings now dominates. Scheduler
admission also remained excessive at 20.24 DPC generations and 2.95 empty
completion drains per submit.

0.1.827 replaced whole-vector reuse with an epoch-qualified per-16-KiB-page
WC topology certificate. Its last valid cumulative record replayed 195,415 of
307,983 direct candidates (63.45%) and hit 171 of 235 lookups (72.77%) despite
60 startup topology invalidations. Total submit CPU averaged 1.875 ms and final
sync 0.849 ms, versus 2.556 ms and 1.749 ms in the preceding loaded 0.1.826
interval. Declared sync fell to 0.268 ms. Publication failures and broadcast
WC flushes remained zero, and all 235 kicks plus 228/228 presents completed.
The after-capture was lost to an independent exact `0xC8 IRQL_UNEXPECTED_VALUE`
bugcheck from a clock interrupt with the GPU and display already drained, so a
stable steady-state delta is still required before checking the item below.

0.1.825 tested an eight-way persistent certificate keyed by the entire v5
clean-range vector. It was correct but produced zero hits in a 343-submit
Steam interval: every sample changed the logical range vector, every lookup
missed by range, and the average vector contained 8.42 ranges. Final sync still
classified 4,368.1 direct pages per submit and cost 3.346 ms. Do not enlarge
the exact-vector cache. Reuse must be per range so stable WC allocations can
hit while transient command ranges remain exact. The subsequent cursor/load
gate ended in the separately root-caused `0x1DB` Fast-IPI transport watchdog,
not a GPU TDR.

The bounded 0.1.821 Steam plus cursor bracket is the older WC-first reference.
Across
1,530 SubmitCommand calls and 1,523 real final synchronizations, total submit
CPU time was 3.122 ms/call and final synchronization was 2.327 ms/submit.
Declared synchronization was 1.696 ms, including 1.202 ms of WB cleaning.
It visited 1,980.5 and cleaned 1,952.5 unique 16-KiB pages per submit, or
30.5 MiB. Plan validation cost 0.435 ms, backing retention 0.508 ms,
materialization 0.136 ms, and publication 0.119 ms.

0.1.822 retained the same correctness contract while replacing the rejected
physical-owner cache with a bounded `DeviceLock`-epoch VA/leaf/class cache. Its
89-second Steam plus cursor bracket completed 2,134 real submits and 2,099
exact presents. Total CPU was 3.106 ms/SubmitCommand. Final sync was 2.429 ms,
but this bracket visited 2,287 direct candidates per submit, 15.5% more than
0.1.821; normalized final cost improved from 1.175 to 1.062 us/candidate.
Retention was 0.427 ms, plan validation 0.406 ms, direct publication 0.128 ms,
materialization 0.099 ms, and WB cleaning 1.122 ms. Translation and class hit
rates were only 6.59% and 0.82%, and cache misses redundantly repeated their
probe chain during publication. Remove that duplicate miss-side probe next.

WC-first and command-staging publication are now both proven. The bracket
recorded 3,053 local WC publications and zero broadcasts. Against the similar
0.1.819 capture, total submit CPU time fell 20.3%, final sync 29.9%, declared
sync 39.7%, cache-clean time 37.2%, and cleaned pages 44.3%.

The short 0.1.820 hardware baseline proves WC-first is the correct next
architecture. Across 24 compositor submits, declared synchronization fell to
0.974 ms, final synchronization to 1.291 ms, and total SubmitCommand CPU time
to 2.975 ms. WB cleaning fell to 1,099.5 pages per submit. The sample is not a
matched Steam A/B and therefore does not replace the 0.1.819 reference below.

0.1.820 also exposed one exact prerequisite before load testing: making the
command staging BO WC causes its early DMA gather to use the legacy broadcast
publisher before the final v5 run attaches the producer-release proof. Every
submit therefore recorded one local and one broadcast publication. 0.1.821
must bind the existing v5 proof to that early gather and restore broadcast
publication to zero without changing legacy or foreign behavior.

The latest healthy pre-failure 0.1.819 Steam/cursor capture recorded 1,580
SubmitCommand calls, 1,571 final synchronizations, and 1,517 exact presents and
scanout completions. Total submit CPU time was 3.915 ms per call; final
synchronization was 3.317 ms per real submit. This is still the frame-rate
limiter.

Declared read synchronization is 2.815 ms per submit. Direct cache cleaning is
1.914 ms of that cost and cleaned 5,505,721 unique 16-KiB pages in the capture,
about 3,504 pages or 54.8 MiB per submit. The entire declared path visited
5,538,153 unique pages. The remaining measured submit phases are backing
retention 0.383 ms, plan validation 0.338 ms, direct publication 0.149 ms,
VM publication 0.103 ms, materialization 0.099 ms, write retention 0.216 ms,
and read retention 0.042 ms.

The negotiated producer-release path removed the per-submit all-processor
rendezvous: 1,562 WC submissions used local publication and zero used the
broadcast fallback. Idle/completion admission is now the other large CPU sink.
The same clean interval created 46,201 scheduler-DPC generations and 4,644
completion drain passes, 4,618 of them empty, for only 1,571 real submissions.

## Landed and retained defaults

- [x] Batch Honeykrisp commands into one WDDM submission.
- [x] Publish GPU input ownership once, after the final possible lock drop.
- [x] Retain unchanged read allocations by allocation generation.
- [x] Use exact CPU-dirty spans for tracked private Honeykrisp mappings.
- [x] Preserve dirty snapshots across failed submission and commit only an
  accepted submission epoch.
- [x] Lazily materialize image mappings and use indexed shadow lookup.
- [x] Batch direct-page MDLs instead of mapping every 16 KiB page separately.
- [x] Keep present/scanout transactions outside the render-submit hot path.
- [x] Cache read-retention snapshots by exact VM, mapping generation, and
  ordered read vector.
- [x] Cache upper UAT walks for one submit epoch and re-read every live leaf.
- [x] Cache the exact live UAT table alias selected by a translated physical
  leaf address. Revalidate table liveness, exact physical base, CPU cookie,
  and span on every hit; collision or stale state falls back to the bounded
  scan. The 0.1.828 hardware bracket retained exact completion while lowering
  declared synchronization and backing retention under a heavier page census.
- [x] Preallocate and reuse bounded submit scratch storage.
- [x] Deduplicate direct physical pages within each final synchronization.
- [x] Negotiate a Honeykrisp v5 producer release and use local WC publication;
  keep the all-processor path only for legacy, foreign, or unproven work.
- [x] Prefer WC for ordinary Windows Vulkan allocations and private staging;
  retain WB for explicit `HOST_CACHED` and shared/external executable memory.
- [x] Apply the v5 producer-release proof to the early WC command-buffer
  gather without changing its accounting or weakening legacy fallbacks.
- [x] Replace the saturated physical-owner hash with a bounded GPU-VA/leaf and
  direct-class cache scoped to one uninterrupted `DeviceLock` epoch.
- [x] Use native IOMFB and the firmware VRR timing contract for fixed 120 Hz.
- [x] Stop DXVK from forcing Honeykrisp's ordinary coherent tiler/upload pools
  to explicit `HOST_CACHED`. Preserve explicit cached/readback allocations and
  all non-Honeykrisp tiler policy. The 0.1.824 Steam gate reduced WB-clean CPU
  99.0% and WB pages 99.3% versus 0.1.822.
- [x] Stop synchronously waiting for the prior fragment/compute event to
  retire. 0.1.860 snapshots the dependency and reserves it under one
  uninterrupted `DeviceLock` epoch, matching Asahi's firmware-barrier model.
  The median submit-heavy cost fell from about 1.39 to 1.132 ms, preflight fell
  from 0.761 to 0.030 ms, and 17,499 hardware submissions completed without a
  queue, barrier, paging, transport, or poison failure.

## Active hardware iteration

- [x] Parse Honeykrisp's legal barrier-first compute command stream before
  validating its launch executable. 0.1.866 did not repeat the stage-1003
  failure across 944 completed submissions.
- [x] Preflight the complete persistent queue heap reservation. 0.1.866 did not
  repeat the queue-create step-8 partial reservation failure.
- [ ] Recover an unscoped firmware TIMEOUT before reporting a terminal queue
  outcome. 0.1.866 received `stamp_index=-1`, classified it as a probe mismatch,
  made zero recovery attempts, and forced DWM device loss despite healthy DCP
  scanout. 0.1.867 implements one bounded Asahi-style recovery and closes the
  illegal submit-DDI status race that caused `0x119/2`, but its bounded hardware
  workloads produced no timeout and therefore did not exercise this branch.
- [ ] Accept Honeykrisp's 32-slot lazy staging ring on hardware. ETW measured
  the old retire wait at 0.980 ms mean and 93.8% of the added-submit critical
  interval. 0.1.866 exercised repeated ring wraps, but the matched throughput
  gate remains blocked by the independent unscoped-timeout recovery defect.

- [x] Publish the WC command-staging gather with the validated v5
  `HOST_WRITES_RELEASED` proof. The 0.1.820 baseline recorded exactly one local
  and one broadcast WC publication per submit; 0.1.821 must retain WC-first
  while returning broadcast publication to zero.
- [ ] Replace the repeated declared direct-page census and whole-page clean
  with allocation dirty epochs and exact dirty ranges. Unchanged WB pages must
  not be visited or cleaned again; unknown foreign writers stay conservative.
- [x] Remove the low-hit shadow-owner hash from the submit hot path. Its 0.1.817
  hardware census recorded 6,935 hits against 2,480,837 misses and cannot repay
  hashing every lookup.
- [x] Return the empty VA-cache slot from a miss lookup and publish the exact
  walk through that stamped token in O(1). Preserve the 16-probe ceiling,
  70% load cap, exact slow path, and all v134 counter equations. The 0.1.823
  boot record saw 1,076,218 misses and 791,939 publishes with zero publication
  probes or publication-probe exhaustions.
- [x] Fix the independent `0x101` clock watchdog preserved first on processor
  8 in `build/gputriage/irqstall-20260823-083135/` and again on processor 1 in
  `build/gputriage/823-hang/`. The per-generation asserted self-heal now
  rescues once after 50 ms, early enough for the measured watchdog, without
  restoring the former 20 Hz repost stream. The 0.1.824 Steam plus 6,001-move
  cursor gate passed.
- [x] Keep the native hardware cursor. Its bounded/coalesced DCP path passed
  6,001 moves under Steam with 2,197 exact presents and no hang.
- [x] Retire Fast-IPI transport wake ownership at interrupt acceptance while
  retaining exact Windows token ownership until EOI. The 0.1.825 loaded-cursor
  stop is `0x1DB`: CPU 1 entered `KeBugCheck2` while every peer froze through
  `KiIpiProcessRequests`. The 0.1.826 Asahi-style accept-time wake
  acknowledgement passed at least 5,641 hardware-cursor moves over 71.6 seconds
  with Steam loaded. SSH, DWM, Explorer, Steam, and all 2,115 GPU kicks stayed
  live; no `0x1DB`, `0x101`, TDR, fault, poison, or display mismatch occurred.

## Remaining bottlenecks, in order

- [ ] Remove the two-slot command-staging retire wait. Its measured ceiling is
  larger than all current KMD submit work combined; expect the added-submit path
  to move from 0.962 ms toward the 0.203 ms KMD floor before later KMD work.
  The 32-slot implementation is deployed in 0.1.865, but remains unchecked
  until stage 1003 and queue-reservation step 8 are both clean.

- [ ] Collapse the remaining 0.381 ms final synchronization. Current shares
  are direct publication 0.133 ms, declared synchronization 0.117 ms,
  retained-plan work 0.110 ms, and executable validation 0.020 ms. Recovering
  all avoidable work here is worth up to 48% of the current 0.791 ms driver
  submit cost.
  A generation-qualified retained-permission proof is built and host-validated
  in `codex/gpu-final-sync-uat-perf-867`; hardware telemetry must prove its hit
  coverage before it becomes the default.
- [ ] Remove the remaining 0.233 ms backing-retention walk by retaining exact
  allocation/range ownership across stable mapping epochs. This is worth up to
  29% of the current driver submit cost.
- [x] Remove the timer-quantized composed-present stall. Clean 0.1.862 ETW split
  32.159 ms into 18.754 ms waiting for DXVK submission publication and 13.207
  ms waiting for fence notification, both caused by unconditional `Sleep(1)`
  polling. 0.1.863 restored native condition wakes with finite lost-wake
  recovery and reduced the same Present to 1.555 ms.
- [ ] Fix the high-rate compositor/device-lifetime failure exposed by 0.1.863.
  DWM can stop submitting and leave source visibility off without a TDR or
  outstanding GPU fence; restarting DWM restores presentation. Preserve the
  native-wake latency improvement while fixing this independent lifecycle path.
  The 0.1.867 bounded gate did not black out, but it recorded one Explorer-
  owned stage-1104 BG all-zero executable rejection before later work recovered;
  full correctness remains blocked on exact publication/readback attribution.
  0.1.870 proved that serializing Honeykrisp's shared BG/EOT cache is necessary
  but insufficient. 0.1.872 then passed 1,404 submits without stage 1003 or
  stage 1104 after adding end-of-record command-upload publication, but normal
  queue teardown still reported three false DMA faults and backing preparation
  rejected two submits. Dynamic BG/EOT programs need their own exact use-time
  publication because they live outside the command uploaders.

- [x] Re-gate the implemented DeviceLock-qualified per-page WC certificate.
  The controlled 0.1.828 bracket replayed 523,256 of 557,634 direct candidates
  (93.84%), completed all 251 kicks and 228 exact presents, and recorded zero
  publish failure, broadcast publication, TDR, fault, poison, kick failure, or
  display mismatch. Preserve conservative handling for imported/shared/raw
  memory and invalidate on every mapping, ownership, or cache-class change.
- [x] Share one mapping-generation-qualified ownership/UAT resolution table
  among declared, plan, executable, read-retention, and write-retention
  consumers. 0.1.822 preserves each consumer's policy, but low hit rates and
  duplicate miss-side publication probing leave more work to remove.
- [x] Collapse the former KMD second broad synchronization into the 0.1.834
  single final pass and retain read/write ownership in bulk. The WinUI 0.1.837
  bracket confirms correctness but not completion of this workstream.
- [x] Preserve read-retention ownership and publication authority across an
  exact disjoint leaf page-table mutation. The 0.1.838 Settings bracket cut
  invalidations per submit by 88%, retained-plan time by 40.6%, and total
  SubmitCommand CPU by 28.4%, with zero TDR, fault, or poison event.
- [ ] Remove the remaining retained-plan census/validation work when the v5
  snapshot authority is current. 0.1.838 reduced it from 0.659 to 0.392
  ms/full submit, but it remains avoidable work.
- [ ] Replace page-by-page read-retention discovery with range/allocation-
  scoped shadow mapping state. 0.1.838 removed most unrelated epoch
  invalidation, yet 39 misses still walked 276,106 pages, about 7,080 pages per
  miss. Direct VidMm pages must bypass this work.
- [ ] Make direct-page publication dirty-epoch/range driven rather than a
  census of every eligible page. Keep map, flush, and unmap telemetry separate
  until persistent aliases are proven worthwhile.
- [ ] Replace the 4-KiB VidMm to 16-KiB AGX shadow architecture with the local
  AGBP memory segment. 0.1.839 reached the new four-PTE handleless leaf but
  rejected source PFNs unless they already coalesced, which WDDM does not
  promise. 0.1.840 removed that false predicate and crossed the former boot
  bugcheck, but VidMm then rejected every native-local-eligible allocation
  after `DxgkDdiCreateAllocation` returned success: 422 `CreateAllocation2`
  calls returned `E_INVALIDARG`, DWM crash-looped before the first GPU submit,
  and local native leaves stayed zero. 0.1.841 tested and rejected the
  deprecated `ApplicationTarget` hypothesis: the adapter failed post-start and
  rendered no frame. Target `dxgmms2` instead rejects the allocation's mixed
  budgeted/non-budgeted supported set. Classify the aperture as
  `NonLocalBudgetGroup`, retain `LocalBudgetGroup` on segment 2, and remove the
  deprecated bit. 0.1.842 crossed that allocation boundary and reached the
  first native-local residency fill. It then bugchecked because operation 9,
  `DXGK_OPERATION_VIRTUAL_FILL`, was unimplemented and returned internal
  `STATUS_NOT_SUPPORTED`. Implement the exact process-qualified local fill,
  then check this item only after local residency and the native-leaf and
  copy-elimination counters pass the hardware gate.
  The current native segment already reduced the 0.1.866 triangle's shadow
  ingress by 82.57% versus 0.1.834, but capacity eviction remains. A conservative
  256-to-352-MiB native-capacity iteration is built in
  `codex/gpu-shadow-copy-perf-867`; accept it only if the identical bracket
  crosses the plan's 90% copy-reduction target with no local rejection or pool
  failure.
- [ ] Batch completion ring prepare/apply under one `DeviceLock`, notify
  dxgkrnl outside the lock, then reacquire once to commit the notified prefix.
  Never mark a terminal notified before `DxgkCbNotifyInterrupt` succeeds.
- [ ] Batch all fallback ASID TLB invalidations between one leading and one
  trailing barrier sequence. Count targeted/fallback reasons, ASIDs and ticks.
- [ ] Demand-gate scheduler DPC, completion-poll, and auxiliary-ring producers
  by exact work generation. Empty completion drains must decay to zero at
  idle; keep a bounded rescue only for measured doorbell-less completions.
  Mailbox WAKE ownership gating is built and host-validated in
  `codex/gpu-idle-dpc-perf-867`. The 0.1.866 trace predicts at least 431 fewer
  requests over 5.175 seconds, or a 10.6% floor; hardware measurement is still
  required.
- [ ] Attribute remaining DPC requests to display, AGX mailbox, terminal,
  preempt, paging, retry, and poll producers before coalescing any source.

## Efficiency and power gates

- [ ] Idle desktop produces no repeated whole-BO clean without a conservative
  foreign/raw owner.
- [ ] Idle polling and DPC rates decay without delaying a real completion.
- [ ] 60 Hz sustains compositor animation with no TDR, GPU fault, mailbox
  poison, missing D589 retirement or frozen flyout.
- [ ] 120 Hz sustains the same stability and leaves measurable submit,
  completion and memory-bandwidth headroom.
