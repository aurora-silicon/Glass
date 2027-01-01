# J813 G17 two-processor startup: failure model

Written before the startup implementation, as the workspace rules require for
code tested in isolation. Baseline: AuroraSilicon `6650209` (G17 graph and
42-bit kernel UAT). The reference is public Linux
`e50ba38b24140fc0751b811ea093c8f843bcec76`, `drivers/gpu/drm/asahi/m5/live_boot.rs`
plus the mailbox, RTKit, register and MMU code it calls. The startup is
render-first: no display ownership, no interrupt, no dxgkrnl device creation.

Each item is a way the Windows port could go wrong. The offline replay must
show that each one fails closed, or that it cannot happen by construction.

## Ordering

1. Start GFX before GFX1. Linux starts GFX1 (role 1) first, then GFX (role 0).
2. Publish either initdata root before both RTKit boots finished, before the
   firmware roots were adopted, before the graph was mapped, before the
   secondary root was mirrored, or before G17 gating was enabled.
3. Publish initdata to GFX before GFX1 has acknowledged its own initdata.
4. Send the power-transition-end note (0x89) before both initdata ACKs, or in
   the wrong order (Linux: GFX, then GFX1), or more than once per role.
5. Send the idle-policy note (0x84...0x11) before both control openings
   retired (counters `[[1;3];2]`).
6. Start either ASC before both crash-log views (DATA + 0xa0000, 0x8000 bytes,
   GPU VA truncated to 40 bits) are mapped in the lower kernel VM.
7. Run any part of the G14 sequence on G17: the single-ASC start, the SGX
   start poke, the G14 handoff magic, or the G14 initdata publication.

## Identity and resources

8. Treat the registry profile request as hardware identity. Startup needs the
   Aura/Mu-produced identity (chip 0x8142, board 0x24, Mac17,3, firmware
   RTKit-3255.160.4) bound to the current boot, not a driver-key DWORD.
9. Use an ASC wrapper or IOP VBAR whose base or size differs from GFX
   `0x582600000/0x88000`, `0x582050000/8` or GFX1 `0x582e00000/0x88000`,
   `0x582850000/8`, or swap the two roles.
10. Accept firmware DATA regions whose size differs from GFX `0x134000` or
    GFX1 `0x130000`, or that are not 16 KiB aligned.
11. Map MMIO or touch hardware before all resources are admitted.
12. Assume guest physical equals host physical without proof. The GPU sees
    host physical addresses; a non-identity stage-2 mapping would point the
    firmware at the wrong memory.

## Transport

13. Treat a send that times out on a full FIFO as delivered, or retry it.
14. Accept an ACK on the wrong endpoint, from the wrong role, or with a
    payload other than `0x0009000000000000`.
15. Loop forever. Every wait is bounded: Linux uses 200 x 10 ms for each
    initdata ACK and 1000 x 1 ms for the control openings and idle policy.
16. Ignore a firmware crash report or a nonzero drained report while waiting.
17. Drop or reorder RTKit system-endpoint traffic (crash log, syslog,
    ioreport, oslog buffer requests) for one role while servicing the other.
18. Hand the firmware a buffer address in the wrong form (DVA vs physical,
    the 40-bit mask) or a buffer that is not mapped for the firmware.

## UAT

19. Overwrite the firmware-published roots instead of adopting them, or
    adopt roots that changed between adopt and confirm.
20. Forget to mirror the secondary root (0x40000 into the page-table area),
    or mirror it before the graph is mapped.
21. Publish a PTE without the cache-visibility step, or leave a stale TLB.

## Lifetime

22. Free, unmap or reuse anything the firmware may still read after either
    CPU started. A stop request, RUN clearing, an ACK or a timeout does not
    prove DMA quiescence: on any failure after the first CPU start, retain
    every allocation, mapping and transport until reboot.
23. Let the driver image unload while firmware can still write retained
    memory, or report success after a partial startup.
24. Restart the startup in the same boot. A second attempt needs a reboot.
25. Record success without the full evidence trail: every stage, both roles,
    the counters, and the first failure if any, persisted before return.

## Out of scope for this slice

Interrupt routing, scheduling, job submission, completion, display, UMD,
dxgkrnl device creation and TDR recovery. The adapter stays inert toward
dxgkrnl apart from the startup result.

## No-boost performance policy (2026-11-09, after boot 63)

On J813 under Windows, GFX1's utilization controller boosts around the job
(0x3000209 state 4-25, 0x300021d logging its 74 % target) and the fragment
pass then never reaches end-of-render; Linux never boosted. Laid against
Asahi's named G13 HwDataA fields, shared +0x5d68 is perf_tgt_utilization
(74), +0x5d70 perf_boost_min_util (90), +0x5dcc perf_tgt_utilization_2
(74). An opt-in policy raises all three to 100 so the controller has no
reason to leave the base state. Written before the code.

P1. Patch any other word (performance tables, thermal or power limits), or
    these words unless they hold exactly the generated 74, 90 and 74
    (refuse the startup otherwise).
P2. Patch after the firmware may have read them: only between the graph
    build and the first initdata doorbell, as the trace flags are.
P3. Accept a policy value other than native (0) or no-boost (1), or lose
    which one was applied.

## Submission trace classes (2026-11-09, after boot 65)

Boot 65 held the CLPC DCS 7 / fabric 4 floor (honoured by the PMC; before
it, no agent was enabled on any rail), and GFX1 did not boost, yet the
fragment stage again drew every pixel and never reached end-of-render. The
boost was a consequence of the stall. Linux traced its first correct
triangle with m5_fw_trace=515 (0x203): queue setup 0x40, per stage 0x47
start, 0x43 dispatch, 0x2a/0x2b hardware event, 0x10a, 0x48 return. The
same classes on J813 show where the fragment stops.

T1. Accept trace bits other than power (0x1), submission (0x2) and
    recovery (0x200), or the power/submission classes outside an armed job
    probe (they need continuous draining, which only the probe does).
T2. Lose the sequence to the periodic records: 0x105 / 0x106 (processing
    loop) and 0x3000247 (GFX1 tick) are counted, not kept, so the channel-1
    ring (now 256) holds one job's flow; every record is still counted.

## Stage B (2026-11-17): waits measured in time

Design and rulings: the waits design note (1a-1j, failures 1-31). Every wait
of the startup core reads ops.counter (24 MHz, CNTFRQ checked at admission)
from its own origin: outbound FIFO 12 s booting / 1.5 s running, EPMAP, IOP
and AP ACKs 25 s each, initdata ACK 5 s, control counters 25 s, PMGR power
5 ms (1 us stalls), handoff spin 20 ms (pure spin), retained-stop and fault
readback 2.5 s. Failure modes the replay covers:

W1. A wait still counts iterations: with every iteration fifty times
    cheaper it gives up before its deadline (T cases, x1/50, x1, x3).
W2. The deadline fires early or late (expiry within two steps of it), or
    with another status or detail than the counted wait gave (F cases;
    details pinned from the pre-stage-B code).
W3. A frozen counter hangs the wait: the iteration backstop (100 x the
    deadline's iterations at the nominal step; 100 x 1,000,000 for the spin)
    ends it with AGXW_G17_WAIT_BACKSTOP(class, detail).
W4. The early-arrival path changes: in count mode the transcript and every
    version 1 trace byte equal the pre-stage-B receipt; in time mode only
    the counter timestamp differs (run.py).
W5. Elapsed time lost or misplaced: trace version 2 appends the wait record
    (max on success, elapsed at the last expiry, counts); decoded by
    decode-trace-v2.c, which also reads version 1 traces.
W6. CNTFRQ other than 24 MHz is admitted: refused at ADMIT before any MMIO
    write, detail 0xC0F0... | frequency.
W7. (group 3) The KMD's stop/teardown drains lost from the evidence:
    trace version 3 appends kmd_waits (struct agxw_kmd_wait_record), filled
    by the driver at every unified stop attempt; decode-trace-v3.c reads
    versions 1-3 (run.py decodes v3, a v2-shaped and a v1-shaped prefix).

## Cold restart after a power loss

`agxw_g17_boot_power_lost()` and `agxw_g17_boot_run_cold()` bring the GPU back
after hibernation: the driver's own memory is restored, the hardware and the
boot loader's pages are those of a new boot. Failure modes the replay covers:

R1. Firmware that still runs is started a second time: a kept session answers
    KEPT and the cold start is refused before any MMIO write.
R2. The loss is missed because only part of the state changed: each sign on
    its own (handoff page, either TTBAT root).
R3. The probe itself does harm: it touches no register, so it cannot stall the
    bus on a gated block or race the firmware.
R4. The second start depends on what the first left in the boot record: from
    the same cold hardware it ends in RUNNING with the same messages.
R5. A cold start that fails, or a faulted session, is taken for running or
    tried again: it stays closed.
R6. An idle GPU is taken for a lost one. The GFX domain gates itself between
    frames: J815 reads actual 0 with the boot's own word (0x0f002300), or 4
    (0x244). Neither says the firmware is gone, so no register state on its
    own is a loss, and starting the GPU again there is refused.

## SoC sleep hold (T8142)

Written before the code. In a SoC sleep DRAM stays and the GPU's domain goes
off. The hypervisor stops both coprocessors and lowers the domain at the
sleep's commit, with every core parked, and leaves the domain down: the only
way out of that step is the reset, which changes the sleep generation. So the
driver stops nothing. `agxw_g17_boot_soc_hold()` closes the idle session
before the GPU's sleep vote, and `agxw_g17_boot_soc_release()` opens it again:
as it was when no sleep came, or, after a real one, with the domain raised and
both coprocessors restarted warm (Linux g17/sleep.rs `up()`). The firmware
keeps its rings and state in DRAM, so it gets no initdata again.

S1. The hold does harm: it reads a coprocessor register (an idle GPU gates
    itself, and such a read stalls the bus) or writes anything. It may read
    the two power words only.
S2. A session that cannot sleep is held: not running, faulted, with reports
    or received messages waiting, with a performance floor set, held already,
    or of another chip. Each is refused, the session untouched.
S3. Something reaches the GPU while it is held: a doorbell, a poll, a key
    slot write, a stop, the GPU off. After a sleep the domain is down and
    such an access stalls the bus. Each is refused and counted; a TLB
    invalidation, which is no GPU register, is still carried out, so a
    mapping torn down meanwhile does not stay live.
S4. The release touches a GPU register before both domains read ACTIVE, or
    waits without bound, or goes on after a raise that failed.
S5. Firmware that never stopped is started again: without a sleep the release
    writes nothing and reads nothing.
S6. The restart departs from Linux: GPX, GFX; boot control; auto-enable;
    gating; GFX1, then GFX; the power-on note to GFX, then GFX1, last. The
    receive side of each mailbox is enabled before its CPU runs.
S7. The firmware is initialised again: endpoints started, an initdata
    doorbell, the idle policy, a log buffer, or an endpoint-map reply of the
    cold form instead of the map echoed with bit 1.
S8. Something from before the sleep is taken for an answer after it: a message
    left in a ring, a hello, endpoint-map or power flag.
S9. A coprocessor is not as the hypervisor leaves it (RUN or bit 5 still set
    after the sleep), and it is started over: refused, the session closed.
S10. A restart that fails leaves the session open, or is tried again, or waits
    for the cold start's minutes: closed, both coprocessors asked to stop,
    each handshake wait bounded to about a second.
S11. A fault while held touches the hardware, or is forgotten at the release.
S12. The memory is gone as well (hibernation on top of the hold): the release
    touches nothing and hands over to the cold start.
S13. The second sleep differs from the first: bits of the power words the
    hypervisor and firmware rely on (AUTO, MIN, AUTO_ENABLE) are lost, or the
    record of one sleep decides the next.
S14. The interrupt handler reads a mailbox of a domain that is down. It is
    told HELD before the hold returns, RESTART (nothing armed) before the
    domain is raised, ON before the first coprocessor starts, OFF when the
    domain could not be raised.
S15. An idle word read at the hold (domain gated, actual 0 or 4) is put back
    as the target, so that the domain stays off after the release.

## Hand-over to an updated driver (T8142)

Written before the code; the whole list is
`drivers/AppleAgxWddm/FAILURE-MODES-live-update.md`. A driver update without a
restart leaves the firmware running: the last driver holds the session as for a
SoC sleep and lets go of it (`agxw_g17_boot_handover_detach()`), the updated one
binds its own callbacks to the same structure
(`agxw_g17_boot_handover_adopt()`) and releases the hold.

H1. A session that cannot go on is handed over: not running, faulted, off,
    suspended, in a warm start or a stop, of another chip, with a page table
    change under way, or not held. Refused, the session untouched.
H2. A pointer into the last driver stays: its image is gone, and the first use
    is a jump into nothing. Every aligned word of the session is compared with
    the executable's own range.
H3. The hand-over itself touches the GPU: no register is read or written until
    the updated driver uses the session, and no interrupt handler is told.
H4. The updated driver takes a session that still has a driver, takes it twice,
    or brings no callback for something the session will need later.
H5. The conversation is broken: a report written between the two drivers is
    lost, the control counters start over, or something still goes through the
    last driver's callbacks.
H6. A SoC sleep or a second update after the first one fails.
H7. The memory was lost between the two (a hibernation): seen from memory,
    before the adoption.

## SoC sleep in the miniport (T8142, `GpuSocSleep`)

Written before the code. The miniport holds the session (above) during a
standby epoch, votes the GPU's role down with the SoC sleep gate, and releases
it at the first use. The hypervisor sleeps the SoC only with every core parked
inside an epoch and only while every role is down, and changes the gate's
generation before any core runs again. Everything below DeviceLock unless said.

W1. The GPU is used while held. Every path that reaches the session takes one
    way back, before its first access: a submit, a wake of the adapter, a
    message from the firmware, the GPU off, the retained stop. A context table
    edit and its TLB invalidation are memory and no GPU register, so a VM may
    be made, changed or destroyed while held.
W2. The vote stays down while the GPU is started again: the way back takes the
    vote away (and the allowance with it) before anything else.
W3. A real sleep is taken for none, or none for one: only the generation kept
    at the vote decides, compared once, after the vote is gone.
W4. The vote goes down before the session is held, or with a message still in
    an interrupt ring, which the restart would throw away: the rings are
    drained by the service's own poll first and looked at again after the
    hold; one that came in between opens the session again, no vote made.
W5. The interrupt routine reads a mailbox whose domain is down: the display's
    interrupt shares the routine, so it runs before anything restarted the
    GPU. While held it compares the generation itself: the same one means the
    domain is as it was (no sleep can begin while the routine runs), another
    one means no GPU register is read.
W6. A held GPU still counts as work: the watchdog timer, the idle service, the
    thermal poll keep cores awake, or poll the firmware and so open the
    session at once. None of them runs or is armed for a held session; a
    reset, a fault record and an urgent journal write still are.
W7. The hold is tried too early or too often: with work queued, running, or
    not yet reported; right after work (the desktop draws at its own pace);
    with a performance floor. Those are asked again four times a second, only
    during an epoch; a session that can never be held (lost, faulted, another
    chip) is not asked again before the next epoch.
W8. The memory is gone as well (hibernation): the way back ends in the cold
    start, as a wake does without the hold.
W9. The restart fails: the session is lost as after any other GPU loss, work
    that comes later is refused, nothing else is. The GPU is confirmed off
    before that is said.
W10. The floor votes of the memory controller went with the power, and are
    put back as if they were still the ones from before: forgotten, then
    raised anew.
W11. A stop, a remove, or a start that failed leaves the thread or the gate's
    callback behind, or stays down for good: the callback is taken back, the
    thread joined, the session opened, then the role left; in that order, and
    without DeviceLock while waiting.
W12. The knob is off (0, or absent where Aura does not sleep the SoC), there
    is no hypervisor, no power plug-in, or one of another gate version:
    nothing is held and the role never votes, so the SoC does not sleep. With
    the knob off nothing of this is started.
W13. The journal is written to the disk for every hold: holds are counted,
    only a restart or a loss is journalled.
W14. A shutdown or a fatal stop of the GPU while held stops coprocessors of a
    domain that is down: the GPU off opens the session first; when that shows
    the GPU has nothing left to stop, it is off.
