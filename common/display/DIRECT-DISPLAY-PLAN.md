# J813 display through WDDM: plan

> [!NOTE]
> **Historical J813 bring-up plan (superseded by PR #310 / PR #311).** The
> standalone `AppleDisplay.sys` KMDOD (`ACPI\AURA8180`) described in this
> bring-up log has been retired and merged into unified `AppleAgxWddm.sys`
> (`ACPI\AURAAGX0` / `ACPI\AURA8171`), which links `common/display/` and
> `common/dcp/` directly (formerly `drivers/AppleDisplay/` and
> `drivers/AppleDcp/`). Furthermore:
> - DCP mailbox reception is now **IRQ-driven** via
>   `AppleDisplayDirectInterruptRoutine` in
>   `common/display/AppleDisplayDirectSessionPlatform.c` (no longer polled-only).
> - Hardware brightness keys (F1/F2 Consumer Control usages `0x70`/`0x6F`) are
>   **shipped** in `drivers/AppleMtpHid/AppleKeyboardFn.c` (superseding the
>   "UNFINISHED" section below).
> - Multi-SoC dynamic display board synthesis now supports M1–M6; see
>   [`common/display/README.md`](README.md) and
>   [`common/dcp/README.md`](../dcp/README.md).

Goal: the J813 internal panel is driven by our own WDDM display path (the
AppleDisplay library, embedded in AppleAgxWddm as on J414s) instead of
Microsoft Basic Display, so that Windows' "turn off my screen" really turns the
panel dark (backlight 0) and input brings it back, with brightness control.
Chosen by the user on 2026-11-09 over a standalone sleep driver.

## Facts this plan rests on

- J813 DCP is H17P firmware with the H17G method profile (Linux
  apple_dcp_hw_t8142). iBoot leaves it running; Linux adopts the live session
  with RTKit INIT/HELLO and never stops or restarts the ASC.
- Display off on H17G = a black, surface-free swap with backlight 0 nits; the
  pipe keeps running. set_power_state(0) freezes the panel until reboot.
  Display on = brightness update, then the next present.
- H17 rejects set_digital_out_mode for the boot display: keep the boot mode
  (2560x1664, panel native).
- Primary plane scans out on IOMFB slot 2. Panel ceiling 500 nits.
- Under Aura, Windows receives no DCP interrupts (only MTP, ANS and USB lines
  are aliased). Device MMIO is passed through; guest IPA == PA.
- No firmware-facing code in Glass matched H17G before this branch.
  The v27 codec (64dbe33) is 26A428/27.0 only; the x1n1 DART reader talks to a
  different hypervisor's ABI.

## Stages

0. Done (branch codex/j813-dcp-h17g): `AppleDcp/AppleDcpIomfbV26Core` swap
   codec: A406/A408 records, the H17G blank, the H17P nits encoding, a linear
   BGRA8 present on any slot, replies and the D590 completion. Checked byte for
   byte against Linux's own fill steps on the Linux structures (15 injected
   faults all caught), ASan/UBSan clean, linked into AppleDisplay.sys (ARM64).

1. Offline: the rest of the H17G IOMFB client. Callback table with exact
   sizes (iomfb_h17p.c callback_sizes and handlers), the client-open sequence
   (A445 A411 A445 A415 A450 A031x9 A414 A478 A457 A474 A478 A476 A478 A412),
   the boot-time DFB block, check dcpep framing differences on H17, and the
   powerlog-service mNits report (the firmware's own view of the backlight).
   Tested with an offline replay of the Linux J813 sequence.

2. Offline: J813 platform. RTKit adoption of the running DCP (no CPU start or
   stop). RTKit buffer requests mapped through the DCP DART (sid 23) and
   scanout surfaces through disp0 DART: a T8110-style provider that adopts the
   inherited tables under Aura. Polled mailbox service, since no DCP IRQ
   reaches Windows (or Aura owns lines 776-779 for the guest: an Aura change).

3. Firmware: publish the DCP resources. On J414s FULL mode the GPU device's
   _CRS carries the six DCP windows and the POST framebuffer after the GPU
   ranges. For J813 that means extending AURA8170 in Mu (coproc, mailbox,
   disp-0..4, iop-vbar, both DARTs, pmgr bandwidth regs, framebuffer) plus a
   J813 resource validator next to the J414s one.

4. AppleDisplay J813 target: inherited mode, presents on slot 2, monitor D3 ->
   blank, D0 -> brightness update + next present, brightness DDIs mapped to
   nits with the 500-nit ceiling.

5. Hardware, each step one-shot and armed like the G17 probe, on time agreed
   with the GPU session:
   a. read-only probe (DCP CPU_CONTROL run bit, mailbox state, DART tables,
      framebuffer IOVA);
   b. adopt the session, blank, restore, read nits back;
   c. full display start.
   End-to-end artifact: with "turn off screen after 1 minute", a receipt JSON
   recording the blank swap's completion and the firmware's 0-nit report,
   then after a key press the restored level and resumed presents.

## End goal (user, relayed by the GPU session, 2026-11-09)

"I also want a smooth DWM": the DCP work ends as the display half of one
AppleAgxWddm adapter, with real DCP page flips, DCP-driven vsync and a
GPU-composited DWM, not only screen sleep. This matches the J414s evidence
below, so the route is: standalone AppleDisplay brings the DCP up on J813
while AGX cannot render yet; the same library is then embedded in
AppleAgxWddm FULL once the G17 render path runs.

What that changes in priority:
- After the probe, the H17G present path (adopted session, one swap per
  present on slot 2, BGRA8 surfaces mapped through disp0 DART, swap-complete
  tracking) matters as much as blank/unblank.
- Vsync and flip completion need DCP events. Under Aura no DCP interrupt
  reaches Windows today; J414s ran a timer-driven vsync with polled DCP
  service. Smooth DWM most likely needs Aura to own AIC lines 776-779 for the
  guest (below 1020, so identity GSIVs are legal). That is an Aura change to
  plan with whoever owns the hypervisor branch.
- Aura's bgra-shadow repack can retire once DCP scans out Windows' surfaces.
- Hardware time is always agreed with the GPU session first.

## Stage 5a status (offline, 2026-11-09)

- AppleDisplay 0.5.7.0 binds ACPI\AURA8180. On J813 StartDevice runs only
  the one-shot read-only probe (AppleDisplayDirectCore / AppleDisplayDirectPlatform,
  armed by Parameters\DcpProbeArm = 0x44313350), writes
  AppleDisplayDirectProbeV1 to the device key and fails before
  AcquirePostDisplayOwnership, so BasicDisplay keeps the panel.
- Failure model: tests/DIRECT-PROBE-FAILURE-MODEL.md. Replay test:
  tests/AppleDisplayDirectCoreTests.c (all injected faults caught).
- Decoder: tools/decode-apple-display-direct-probe.py (JSON + verdict).
- Mu: branch codex/j813-dcp-device (worktree /path/to/worktree/mu,
  from the booted e0e848d): DISP.asl AURA818D/AURA8180, admission
  AuraJ813DisplayDevice.c, PCD PcdAppleJ813DisplayDevice, profile
  internal-storage-windows-n1-gpu-disp (= GPU probe image + AURA8180), check
  Tools/j813-display-device-e2e/run.py --contract <AppleDisplayDirectCore.h>.
- Not done: Mu image build, signed package with install/arm/fetch scripts,
  hardware run (needs time agreed with the GPU session).
- Context found on the way: live J813 boots use Aura's bgra-shadow mode
  (Windows draws BGRA into an Aura buffer that Aura repacks into the 30-bit
  scanout on a timer). Once AppleDisplay presents its own BGRA surfaces through
  DCP swaps, that repack becomes unnecessary. PMP on J813 is DRAM/fabric DVFS,
  not a DCP dependency. m1n1's iBoot-endpoint display path hangs on T8142.

## Stage 5a hardware result (boot windows-n1-56, 2026-11-09 ~01:15-01:25 EST)

Receipt: aura-windows-boot/aura-internal/build/windows-hardware/display-j813-probe-01/hardware-result.json.
- Mu f60538a published ACPI\AURA8180; AppleDisplay 0.5.7.0 installed as oem20.inf; one armed run.
- DCP left running by iBoot under Aura (CPU_CONTROL 0x10, STATUS 0xec); mailbox idle both ways.
- disp0 DART streams 0 and 16 and DCP DART stream 23: TCR 0x1, PA width 42, walked read-only
  (2 + 1 + 8 runs). No mapped page and no page table in Windows RAM.
- Boot framebuffer PA 0x103e1e40000 at IOVA 0x10001f34000, 0x3f70000 bytes, shared by DCP and
  scanout. DCP-private runs include 0x7dc000 bytes at PA 0x100002cc000 (below Windows RAM).
- AppleDisplay failed start as designed (Code 43); BasicDisplay kept the panel; Windows stable.
So the preconditions for adopting the live DCP session hold. Next is stage 1/2 offline work
(H17G IOMFB client, RTKit adoption with buffer service through stream 23, polled mailbox).

## Stage 1 status (offline, 2026-11-09)

- Linux start-up spec extracted (side-session notes linux-j813-dcp-startup-spec.md)
  and folded into DIRECT-DCP-ADOPTION.md.
- AppleDcp/AppleDcpIomfbV26ClientCore: the H17G IOMFB client. A401, A427,
  the 21-step client open and A412 with H17G wire tags; the 14-step D121 boot
  chain; D582 default surface (A472); answers for all 70 callbacks Linux
  handles (physical D411/D003 addresses, D451/D201/D202/D452/D454 buffers,
  D127-D129 properties, D114 'd', D006 identity scale); observations for
  D590 completions, D300 nits, D594, D575. Never sends A413/A471/A473 or a
  second A411. Replay test with a scripted callback storm inside A401; tags,
  H17G aliases and the callback set are checked against tables generated
  from Linux (tools/gen-h17g-linux-tables.py); 16 injected faults caught.
- Next (stage 2, offline): the J813 platform around it. RTKit WAKE boot with
  the system-endpoint STARTEPs, the syslog/ioreport echoes and no OSLog type-2
  ack; firmware-placed RTKit buffers resolved through the inherited stream-23
  tables (no reply); the 0x20 AFK rings with the H17G EPIC header; STARTEP
  0x2d before 0x37; DART runtimes for streams 23, 16 and 0 on the arena;
  a polled service worker; then the 5b/5c hardware gates.

## Stage 2 status (offline, 2026-11-09)

- RTKit runtime: opt-in Linux t8142 behaviour (NTASI_RTKIT_COMPAT_*): placed
  buffers recorded with no reply, OSLog silent, unknown system types
  tolerated, ascending STARTEP. Off by default; layout unchanged.
- AFK runtime: ring stride taken from the firmware (0x40 or 0x80, as Linux),
  in existing padding; 0x40 rings unchanged.
- AppleDisplayDirectSessionCore: the whole adoption and IOMFB start (RTKit WAKE,
  0x20 rings drained, 0x2d never answered, 0x37 + 1 MiB SET_SHMEM,
  InitComplete, H17G client A401..A412) over DART runtimes for streams 23, 16
  and 0 on the arena; D451/D452/D201/D202/D454 served through the real
  tables; CPU writes refused by construction; nothing freed on failure.
  Polled service entry for after the start. Builds into AppleDisplay.sys.
- Replay: tests/AppleDisplayDirectSessionCoreTests.c against a simulated DCP
  written from the Linux notes (failure model and the 20 injected faults in
  tests/DIRECT-SESSION-FAILURE-MODEL.md). Placed RTKit buffers are recorded,
  not read: resolving them through stream 23 is only needed for crash logs.
- Kernel side done (AppleDisplay 0.5.8.0, commits 543cedf and 5712ac3):
  AppleDisplayDirectSessionPlatform runs one armed gate inside StartDevice
  (Parameters\DcpSessionArm = 'D13B' for 5b, 'D13C' for 5c). The probe
  runs first and must be clean; each TTBR root must be unchanged; roots and
  DARTs are mapped read-write, the ASC page read-only; memory is contiguous,
  non-cached and 16-KiB aligned; FLUSH_SID goes to the DART that owns the
  sid; spin polling with bounded waits; a 2 s watch; then
  AppleDisplayDirectSessionV1 and a failed StartDevice (BasicDisplay keeps the
  panel). Failure model: tests/DIRECT-GATE-FAILURE-MODEL.md. Decoder:
  tools/decode-apple-display-direct-session.py (checked against every replay
  record by run-host-tests.sh).
- The gate is compiled only into AppleDisplay.sys (APPLE_DISPLAY_DIRECT_SESSION),
  so AppleAgxWddm's build list needs no change for the gates; it needs the
  session, H17G core and H17G client files only when the session is embedded
  there.
- Package: aura-internal build/windows-hardware/display-j813-session-01
  (signed 0.5.8.0, guest scripts, arm-5b/arm-5c, decode-state.py, runbook).
  Proposed first run: 5c, then reboot. Needs a boot with an AURA8180 Mu image
  and time from the GPU session.
- Next offline: gate 5d, the screen-sleep path itself: H17G swaps through the
  session (A406/A408, D590 completion), the 0-nit blank and a restore.

## Gate 5c hardware result (boot windows-n1-61, 2026-11-09 ~03:35 EST)

Receipt: aura-internal build/windows-hardware/display-j813-session-01/hardware-result.json.
- Passed: Windows adopted the running DCP and finished the IOMFB start
  through A412 in 98 ms (InitComplete 0.9 ms after SET_SHMEM), 375 callbacks,
  none declined or unknown, DFB 2560x1664, main display, boot chain OK.
  BasicDisplay kept the panel; no HV fault, Windows healthy afterwards.
- RTKit: HELLO 12. Advertised system endpoints 2, 3, 4, 8 only (no crashlog
  endpoint 1, no tracekit 0xa); syslog and ioreport buffers asked of the AP
  (16 KiB each, mapped in the arena), OSLog placed by the firmware at
  0x100070e4000 (0x5ff8 bytes, inside iBoot's slots).
- AFK system endpoint: ring stride 0x80 (the runtime change in 6ca051f was
  needed), INIT_ACK sent, 6 entries drained, no errors. Remote allocator
  0x2d sent nothing.
- Firmware reported 140 nits (D300 stream during the 2 s watch), one hotplug.
- DART: 7 FLUSH_SID on sid 23, 3 on sid 16, 0 on sid 0; no failures.
- DCP syslog worth following up for 5d: "IOMFB: Could not find Backlight
  service", "set_PMU_service: failed to read PMU temperature property", the
  updateFrequencies EDT error, and "set_run_mode_safe: deferring: 2 -> 4".
- Not observed: what the panel showed after the gate (seen only from the
  host). The DCP stays adopted and unanswered until the next boot.

## Gate 5d (offline, 2026-11-09)

- Commits 7b44ce0 (L10R in the swap codec, checked against Linux's fill),
  8528038 (swaps and the screen-sleep sequence in the session core, replay,
  decoder) and 80e4ce5 (kernel arm 'D13D', AppleDisplay 0.5.9.0).
- Sequence inside StartDevice: the 5c start, 1 s watch (D300 level), Linux's
  H17G blank (A406 + clear swap with 0 nits + A408), D590, 5 s hold, restore
  of iBoot's own X2R10G10B10 scanout as L10R on slot 2 (first present after a
  clear) with the earlier brightness, D590, 2 s watch. The restore shows the
  live desktop because Aura keeps refreshing that scanout.
- Failure model items 16-25 in tests/DIRECT-GATE-FAILURE-MODEL.md; 13 injected
  faults in the swap path caught, the 20 earlier ones still caught.
- Package: aura-internal build/windows-hardware/display-j813-session-02
  (runbook, ~15 min of J813 time).
- After 5d: gate 6, AppleDisplay owning the panel (POST ownership, presents
  of Windows' own BGRA surfaces, D3 -> blank, D0 -> restore), which also
  retires Aura's bgra-shadow.

## Gate 5d hardware result (boot windows-n1-64, 2026-11-09 ~04:15 EST)

Receipt: aura-internal build/windows-hardware/display-j813-session-02/hardware-result.json.
- Passed: the start as on boot 61 (89 ms, 743 callbacks), then the blank swap
  (firmware swap id 5) and the restore swap of iBoot's scanout as L10R on
  slot 2 (id 7) were both accepted with status 0 and both completed (D590
  9 ms and 16 ms after A408). Windows healthy afterwards, BasicDisplay OK,
  no HV fault. Whole gate 8.1 s.
- Not confirmed: the panel picture (not visible from the host) and the
  backlight level. The firmware sent D300 reports only during the start
  (140 nits) and none after either swap. Linux takes the H17G level from
  the AFK powerlog-service reports (systemep.c, mNits); the session drained
  10 AFK entries this time (6 on boot 61) without parsing them.
- Next: parse the powerlog reports on the 0x20 endpoint (EPIC report,
  subtype 0xc0, mNits) so the firmware's own backlight level is recorded,
  and get a look at the panel during the next run.

## Powerlog and gate 6 (offline, 2026-11-09)

- 5fae6db: AppleDcpSystemV26Core parses the H17P EPIC messages on 0x20
  (announces, the powerlog mNits report); the session records the
  firmware's own backlight level and gate 5d samples it into its windows.
- b951d85, caf5034: gate 6, AppleDisplay 0.6.0.0, arm 'D13G'. The DCP
  session stays up with a 2 ms service thread; AppleDisplay starts on its
  POST-only path and owns the panel for the boot; the panel's monitor D3/D0
  blanks and restores it through the DCP. Failure model items 26-36.
- Package: aura-internal build/windows-hardware/display-j813-session-03
  (~20 min of J813 time, idle timeout set to 1 minute for the test).
- Deliberately not in gate 6: presents through DCP swaps (Windows' BGRA
  surfaces mapped in stream 0, one swap per present, completion pacing),
  which retires Aura's bgra-shadow; brightness DDIs mapped to nits. Those
  are the next gate.

## Gate 6 hardware results (boots 67 and 68, 2026-11-09)

- Boot 67 (0.6.0.0): the owner and the DCP session came up and dxgkrnl gave
  AppleDisplay the POST framebuffer (2560x1664, pitch 10240), but the start
  stopped at FRAMEBUFFER_MAP on a J414s-only geometry check. Fixed in
  64fe58f (0.6.1.0).
- Boot 68 (0.6.1.0): AppleDisplay started (stage COMPLETE) and owns the
  panel, AURA8180 OK. Windows had already turned the display off for
  inactivity (AC 300 s, no input since boot), so it sent the panel's D3
  286 ms after the start; the owner blanked through the DCP, the firmware
  accepted and completed the swap and its powerlog reported 0 mNits (140 nits
  before). The service thread ran (2109 rounds in ~30 s, longest gap 46 ms).
- Not exercised: the wake. Nobody was at the J813, and a display-required
  execution state from session 0 produced no D0. The idle timeout was never
  changed. Receipt: display-j813-session-04/hardware-result.json.
- Next: a key press at the J813 (D0 -> restore) with the user present, then
  the present-through-swaps gate.

## Gate 7 (offline, 2026-11-09)

- d67efe9 + 4c339d5, AppleDisplay 0.7.0.0, arm 'D13H' (0x44313348): the
  gate 6 owner plus two things. At the end of StartDevice the POST
  framebuffer dxgkrnl handed over (Aura's BGRA buffer) is mapped into sid 0
  and presented as BGRA8 in place of iBoot's scanout; restores present it
  from then on. Windows' brightness interface goes to the owner: a present
  at the new nits, or saved for the next restore while the panel is off.
  Failure model items 37-46; item 46, the alpha byte, is the one failure no
  record can see.
- Wake is a person's only: after the blank, the wake step waits for a real
  key press or trackpad touch at the J813 and records the D0 that follows.
  The remote wake drafted for session-05 (a helper started in the console
  session under its LogonUI/winlogon token that nudged the mouse) was
  removed before any hardware run; nothing replaces it. Without a press the
  record says "wake not exercised".
- Aura's copy into iBoot's scanout still runs but is no longer displayed;
  stopping it is an Aura follow-up.
- Package display-j813-session-06 (session-05 without the remote wake),
  with a host dry run of the wake and brightness scripts in dryrun/.

## Gate 7 hardware result (boot 73, 2026-11-09): black but lit

Package display-j813-session-06. Receipt
display-j813-session-06/hardware-result.json.

What worked:
- The DCP path. arm-7 mapped Windows' POST framebuffer (physical
  0x1000a3f0000) at DVA 0x10008000000 and presented it as BGRA8 on slot 2.
  Swap 0x5 completed and the firmware powerlog reported 249 nits.
- Windows brightness through WMI. It went 75 -> 30 -> 75, which the owner
  turned into 249 -> 37 -> 249 nits, and the powerlog followed each step.

What failed: the user saw the panel black but lit. The cause is not the
alpha byte (item 46). AppleDisplay's runtime telemetry shows dxgkrnl never
committed a VidPN. EnumCofuncModality failed 6 times at TARGET_ADD_MODE:
the J813 target signal (2560x1664 active, 2640x1688 total, 267.37 MHz, vsync
3342125/55704) got STATUS_GRAPHICS_INVALID_FREQUENCY, and the fallback got
NOT_SUPPORTED. As a result, SetVidPnSourceVisibility and PresentDisplayOnly
were never called, and the buffer kept the opaque black AppleDisplay paints
at StartDevice. The panel showed exactly that. See item 47.

The same black was almost certainly there in gate 6 (boot 68), where the
panel showed Aura's copy of this buffer, but nobody looked.

Not exercised:
- The wake. Windows never turned the display off on this boot (owner d3 0,
  d0 0), so the user's key presses had nothing to wake.
- monitor-off and wake, which were stopped after the black screen.
- Changing the idle timeout, which stayed at AC 300 s and DC 180 s.

0.7.0.0 cannot go back to iBoot's scanout within a boot, so the screen comes
back with a reboot.

Next: get a VidPN committed on the J813 POST-only adapter before any more DCP
work. Check the J813 target signal against dxgkrnl's frequency checks
offline, in the DMM host tests, with the 2560x1664 geometry. Then run a
hardware gate where AppleDisplay owns the adapter but the owner does not
attach Windows' buffer. Aura's copy keeps the picture visible, and
telemetry.ps1 must show the commit, visibility on, and presents reaching
the blit. Only then retry gate 7, which also tests item 46 for real.

## J813 DMM commit fix (0.7.1.0, offline, 2026-11-09)

The cause of boot 73's INVALID_FREQUENCY: dxgkrnl's target-mode rule on this
Windows build depends on the driver kind.
- AppleAgxWddm (full WDDM2): explicit timings accepted, NOTSPECIFIED rejected.
- Display-only (KMDOD): explicit rejected (AppleDisplay 0.5.1.0 on the J414s,
  0.7.0.0 on the J813). BasicDisplay, a KMDOD, uses Microsoft's KMDOD sample
  shape (TotalSize = ActiveSize = the POST size, every frequency
  NOTSPECIFIED) and commits on the J813 every boot.

Boot 74 (read-only query) showed BasicDisplay's J813 monitor carries the
EDID AppleDisplay builds, byte for byte (APP1414 "Apple Panel").

So 0.7.1.0, while the J813 owner is active, publishes the sample's target
mode and, from RecommendMonitorModes, the sample's driver-origin preferred
monitor mode, byte-identical to the target. It keeps the EDID. This is
BasicDisplay's configuration on this machine.

The change sits behind a macro that AppleAgxWddm never sees. AppleAgxWddm's
sections are byte-identical to the 0.7.0.0-era build, and the J414s
standalone path keeps the explicit signal. Host test: AppleDisplayDirectDmmTests
(failure model items 48-54), whose evidence table reproduces boot 73's
rejection.

Step 2 is a hardware gate with arm 'D13G' (gate 6: owner, no attach, so
Aura's copy shows Windows). The runtime telemetry must show CommitVidPn,
visibility on and presents reaching the blit, and a person confirms the
picture. Then retry gate 7.

## Step 2 hardware result (boot 75, 2026-11-09): VidPN committed, picture, sleep and wake

Package display-j813-session-07. Receipt
display-j813-session-07/hardware-result.json.

AppleDisplay 0.7.1.0 was installed as oem36.inf, with arm 'D13G' (owner, no
attach).

The commit worked. Runtime telemetry right after arming showed CommitVidPn
once with success, the source turned visible, and 129 presents blitted with
no drops. 385 presents had been blitted by about 25 s after arming, and 710
by the end. The J813 display-only target and monitor modes were accepted.

The user at the J813 confirmed it: "display is fine ... it follows my mouse
and typing is fine", and AURA8180 shows in Device Manager without the
warning.

Screen sleep and wake through the DCP (first real wake):
- Windows' 1-minute idle display-off sent D3 31 s into monitor-off. Blank
  swap 0x5 completed in 5.9 ms, and the powerlog went 140 -> 0 nits.
- The user's input 4.08 s later sent D0. Restore swap 0x7 (iBoot's scanout,
  L10R) completed in 6.1 ms, and the powerlog was back at 140 nits.
- The user confirmed it: "display went off and mouse turn it back on".
- The idle timeout was restored and read back (AC 300 s, DC 180 s).
- One present was dropped as not visible during the off transition, which is
  expected.

Next: retry gate 7 ('D13H', already in 0.7.1.0), with Windows' real pixels
through DCP swaps plus brightness.

## Gate 7 hardware result (boot 76, 2026-11-09): PASS

Package display-j813-session-08. Receipt
display-j813-session-08/hardware-result.json.

AppleDisplay 0.7.1.0 (oem36.inf), arm 'D13H'.

Windows' own desktop now reaches the panel through DCP swaps. The owner
attached Windows' framebuffer (physical 0x1000922c000, DVA 0x10008000000),
and swap 0x5 completed, so iBoot's scanout is off the panel. DMM committed
and presents reached the buffer: 769 by the end, with no drops. The user
confirmed it: "yes it works". Failure model item 46 (the alpha byte) did not
occur.

Brightness works through Windows. Windows applied its saved level at arming
(249 nits). The scripted test and the user's own slider ("slider works") gave
19 owner brightness swaps with 0 failures, and the powerlog followed (212
and 249 nits). The script's restore overrode the user's 70% with the
pre-test 75%; that level is still in effect.

Sleep and wake were skipped at the user's request; they passed on boot 75.
The idle timeout was never changed.

One thing to watch: the owner service thread's longest gap reached 359 ms
(70 ms on boot 75). That matters for vsync-timed flips.

## Gate 8: vsync-paced, tear-free flips (0.8.0.0, offline, 2026-11-09)

Arm 'D13I' (0x44313349) is gate 7 plus a second, driver-allocated scanout
buffer: write-combined, 16-KiB aligned, mapped into sid 0, kept for the boot.

How a present works:
- It records its damage with the owner, then waits (bounded at 40 ms,
  servicing the mailbox itself) for the previous flip's D590.
- It copies what the free buffer lacks from DWM's full source surface.
- It drains the write-combined stores (DSB) and flips the buffer in with a
  swap.

The panel never shows a buffer being written, and presents are paced to the
DCP's swap completions. Brightness, panel power and stop settle an in-flight
flip first. While the panel is off, frames go to the front with no swap.
Stop flips back to the POST buffer.

The flip queue is in the session core (owner), so AppleAgxWddm can flip GPU
allocations through the same calls. Failure model items 55-68 (68 is the
bugcheck screen drawing into buffer 0).

Host replay: the simulated DCP now delays D590 by a "vblank" and tracks
which buffer is shown and which is queued. run_owner_flips checks:
- frames never touch either buffer;
- damage carry, including the first two full redraws;
- the clip;
- brightness and panel off/on around flips;
- a lost D590 (skipped frame, damage kept);
- a failed copy;
- flip-back at stop;
- the v3 owner record.

AppleAgxWddm's sections are unchanged.

## Gate 8 on boot 77 (0.8.0.0): black but lit; fix 0.8.1.0 (offline)

Receipt display-j813-session-09/hardware-result.json.

What happened on boot 77:
- Flips were enabled: the back buffer was mapped after the attach swap,
  while the DCP was scanning buffer 0 through our sid-0 table. The new
  buffer filled window 0 and spilled into a new window-1 table.
- The next swap, Windows' brightness (249 nits), got no DCP reply in
  500 ms and was abandoned. The dcpep channel went dirty, and every later
  swap was refused.
- Presents went to a back buffer that never flipped in, so the panel kept
  buffer 0's black fill until the reboot.

Gate 7 (map, then swap) never changed sid 0 while the DCP scanned our
tables.

0.8.1.0 (failure model items 69-71):
- Both buffers are mapped, each at its own 32-MiB DART window, before the
  first BGRA swap. The simulated DCP counts sid-0 invalidations after it and
  must see none.
- A failed flip, wait, or dirty channel degrades to drawing the buffer on
  the panel, so there's no black-for-the-boot.
- Owner record v4 keeps the back IOVA and the first failed swap (kind, id,
  call status, A406/A408 replies, time).

The exact firmware reason is still unknown. It matters for AppleAgxWddm
later, which must map new allocations while scanning (Linux does), so the
same hazard needs root-causing before the merge.

## Brightness keys (historical investigation — now shipped)

*(Superseded: brightness key translation into HID Consumer Control usages
`0x006F`/`0x0070` is now implemented and shipped in
`drivers/AppleMtpHid/AppleKeyboardFn.c`.)*

Nothing is implemented *(as of 2026-11-09)*. Findings so far:

- Windows 8 and later handle the HID Consumer page usages Display
  Brightness Increment (0x006F) and Decrement (0x0070) on battery-powered
  systems, when they come in a Consumer Control top-level collection. They
  end in the same place as the slider: monitor.sys, then AppleDisplay's
  brightness interface, then the J813 owner, then nits. That path was
  proven on boot 76.
  Source: learn.microsoft.com windows-hardware/drivers/hid/display-brightness-control.
  The alternative is ACPI video hotkey notifications on the panel's output
  device, which needs firmware-routed keys. The J813 keyboard is
  OS-driven over MTP.
- The J813 internal keyboard reaches Windows through AppleMtpHid as a VHF
  child. It passes the MTP firmware's own HID descriptor and reports
  through unchanged (AppleMtpHidDriver.c: VHF_CONFIG_INIT with
  endpoint->Descriptor), so there is no translation. The top-row keys
  presumably arrive as F1/F2 plus Apple's Fn bit; that is not yet captured.
- Next steps:
  1. Capture the J813 keyboard descriptor and the F1/F2/Fn reports
     (read-only).
  2. Check that Windows treats the J813 as a mobile system (FADT PM
     profile and battery).
  3. In AppleMtpHid, translate the top-row brightness keys into a separate
     Consumer Control VHF collection (0x70/0x6F), honouring Fn as macOS and
     Linux hid-apple do, with F1/F2 removed from the keyboard report.
  AppleMtpHid is a separate driver: agree ownership before changing it.

## Decision (user, 2026-11-09)

The J813 display runs as the standalone AppleDisplay KMDOD on its own Mu
device, replacing BasicDisplay; it does not wait for AppleAgxWddm. The code
stays in drivers/AppleDisplay + drivers/AppleDcp, so it can still be embedded.

Whether to merge it into AppleAgxWddm is decided only once AGX renders on
J813. Evidence to weigh then: on J414s a render-only AGX adapter next to a
separate KMDOD was measured unusable (LogonUI chose AGX while DWM stayed on
WARP), which is why J414s FULL became one adapter
(AppleAgxWddm.c, comment before AppleDisplayLibrarySetResourceInventory).

## File ownership *(historical branch note)*

At the time of this bring-up log, work lived under `drivers/AppleDcp` and
`drivers/AppleDisplay`; both directories were subsequently consolidated into
`common/dcp/` and `common/display/` (PR #310 / PR #311) and linked directly
into `drivers/AppleAgxWddm/`.
