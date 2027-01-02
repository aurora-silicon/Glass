# J813 DCP session gates 5b/5c (kernel side): failure model

> [!NOTE]
> **Unification & file-name note:** Written during standalone `AppleDisplay.sys`
> (`ACPI\AURA8180`) bring-up. Standalone `AppleDisplay.sys` was retired in PR
> #310/#311; these session modules now live under `common/display/`
> (`AppleDisplayDirectCore.{c,h}`, `AppleDisplayDirectSessionCore.{c,h}`,
> `AppleDisplayDirectSessionPlatform.{c,h}`, tested by
> `tests/AppleDisplayDirectCoreTests.c` and
> `tests/AppleDisplayDirectSessionCoreTests.c`) and are compiled directly into
> `AppleAgxWddm.sys` with `/DAPPLE_DISPLAY_DIRECT_SESSION=1` in
> `drivers/AppleAgxWddm/build-macos.sh`. Items 15 and 53 below describe the
> pre-merge compile split.

Written before AppleDisplayDirectSessionPlatform. The kernel side hands the
portable session core (AppleDisplayDirectSessionCore) its registers, the three
inherited DART root tables, physically contiguous memory, TLB flushes, a clock
and a polling loop, runs one armed gate inside StartDevice of ACPI\AURA8180,
records what happened, and fails StartDevice so BasicDisplay keeps the panel.

Gate levels (one-shot arm, REG_DWORD Parameters\DcpSessionArm):
- 'D13B' (0x44313342), 5b: RTKit WAKE, endpoint map, system buffers, IOP and
  AP power. No application endpoint, no IOMFB traffic.
- 'D13C' (0x44313343), 5c: the whole start, through A412. No swap.

## Ways it can fail

1. Arm misread, repeated or ambiguous. The value must be one of the two
   magics; it is deleted and the key flushed before any MMIO, so a reboot or
   PnP restart cannot run it twice. A probe arm and a session arm in the same
   start: only the session gate runs, and it includes the probe.
2. Preconditions not re-checked on this boot. The read-only probe runs first
   (same code as boot 56). Adoption only if: probe status OK, DCP CPU running
   (CPU_CONTROL RUN), mailbox empty both ways, all three streams attached and
   walked, no mapped page and no table in OS RAM.
3. A root table in OS RAM mapped read-write with a different cache type (can
   bugcheck): checked against MmGetPhysicalMemoryRanges before the mapping.
4. The TTBR moved between the probe and the session: the session's own
   T8110 attach must report the same root as the probe for each stream.
5. Memory the DCP cannot use: buffers and DART tables physically contiguous,
   16-KiB aligned, below the DART PA width, zeroed, non-cached (as on J414s).
6. A TLB flush on the wrong DART: sid 23 on the DCP DART, sids 0 and 16 on
   the disp0 DART, each through its own register window; a flush failure keeps
   the pages (core rule) and stops the gate.
7. A write to the ASC CPU registers: the ASC page is mapped read-only and the
   ops have no CPU write; the record carries the core's refused-write count.
8. StartDevice blocked for too long: spin pump with a fixed stall, every wait
   bounded by poll count and wall clock (RTKit steps ~1 s, InitComplete 1 s,
   IOMFB start 3 s), a 2 s observation window after the start.
9. Memory the DCP may still use freed on the failure or unload path: once the
   first buffer is offered, the gate frees nothing it allocated (buffers, DART
   tables, root slots); they stay for the boot and the record counts them.
10. The DCP left adopted with nobody answering after StartDevice fails. Not
    avoidable in a one-shot gate (teardown is unsafe on H17G); the run plan
    fetches the record and reboots. The record holds the last traffic so a
    stall after the gate can be told apart from one during it.
11. Wrong IRQL: the gate runs only at PASSIVE_LEVEL.
12. A record that does not fit: fixed maximum size, the serializer refuses
    rather than truncates, the syslog snapshot is bounded.
13. BasicDisplay losing the panel: the gate always fails StartDevice before
    DxgkCbAcquirePostDisplayOwnership, like the probe.
14. Clocks: now_us from KeQueryInterruptTimePrecise; D209 gets Unix epoch
    milliseconds from KeQuerySystemTime.
15. *(Historical pre-merge note)* Originally `AppleAgxWddm` compiled
    `AppleDisplayDirectPlatform.c` without the session files. Following PR
    #310/#311, `drivers/AppleAgxWddm/build-macos.sh` defines
    `/DAPPLE_DISPLAY_DIRECT_SESSION=1` and compiles the direct session directly
    into `AppleAgxWddm.sys`.

## Tests

Offline, the portable parts run in the simulated-DCP replay
(tests/AppleDisplayDirectSessionCoreTests.c): the 5b level stops before any
application endpoint and keeps answering system traffic; the gate record is
serialized from real runs and decoded by
tools/decode-apple-display-direct-session.py, which must reproduce the run's
step, status and counts. The kernel glue is compiled for ARM64 and checked
by review against this list; it runs only at gate 5b/5c on hardware.

## Gate 5d: screen sleep (blank, hold, restore)

Arm 'D13D' (0x44313344): the 5c start, then a 1 s watch, Linux's H17G
display-off blank, a 5 s hold, a restore present, a 2 s watch. Reference:
Linux e50ba38 iomfb_template.c iomfb_blank() / dcp_swap_clear_started() /
dcp_swap_cleared() for the blank, the flush plane loop and plane.c for the
present, iomfb_plane.h for the L10R format. Written before the code.

16. Blanking by power state. set_power_state(0) freezes the H17G panel until
    reboot; A473 is never sent. Display off is the clear swap with 0 nits
    (asi_dcp_h17g_blank_pack, compared byte for byte with Linux).
17. Two swaps in flight. Linux serializes them; the gate submits one, waits
    for its submit reply (status 0) and its D590 completion, then the next.
18. A rejected swap (A406 or A408 status non-zero, or a call that times out)
    retried blindly. It is recorded with the failing call and the gate stops
    issuing swaps.
19. A restore that leaves the panel dark. The restore presents iBoot's own
    scanout, which Aura keeps refreshing with the Windows desktop, so the
    panel shows the live desktop again, not a snapshot. If any swap after the
    blank fails, the panel may stay dark until the reboot that follows every
    gate; the record says which swap failed.
20. A restore surface with the wrong geometry (garbage or a DART fault):
    width and height from the DCP's own DFB state (A445), stride width * 4 on
    a 64-byte boundary (what Aura measured: 2560 x 1664, stride 2560 px),
    IOVA and length from this boot's probe (the run shared by streams 0 and
    23); refused if stride * height exceeds that run. Format L10R
    (X2R10G10B10, Linux XRGB2101010 -> 'r01l').
21. Brightness lost or out of range on restore. The restore carries a
    brightness update with the level the firmware reported before the blank
    (D300), clamped to 1..500; 100 if it never reported one.
22. Unbounded waits: each A406/A408 call has a 500 ms deadline (Linux's blank
    timeout), each completion wait 500 ms, the hold and watches fixed.
23. A swap that refers to memory we could free: the blank has no surface,
    the restore uses iBoot's scanout; no buffer of ours is ever on screen.
24. Callbacks during the swaps (D590 completion, D300 nits, D585 swap info)
    left unanswered: they are served inside every wait, as during the start.
25. Mixing up swaps: each record carries the id A406 returned; a completion
    counts only if it names that id.

5d is tested in the replay: the simulated DCP answers A406/A408, checks the
blank and the restore record fields the firmware reads (swap id, slot masks,
background, clear flag, surface nulls, the L10R surface on slot 2 at the
scanout IOVA, the nits as IEEE 754 values), translates the restore surface
through stream 0, sends D590 and D300, and the decoder must read the result
back.

## Gate 6: AppleDisplay owns the panel (screen sleep for real)

Arm 'D13G' (0x44313347), one-shot like the others, so a bad run ends at the
next reboot. AppleDisplay runs the probe and the 5c start, keeps the session
for the life of the device, and lets StartDevice continue on its existing
POST-only path: POST ownership of the Windows framebuffer (Aura's BGRA
shadow, which Aura keeps copying to the panel), one source, one target, one
mode, dirty-rectangle presents. Windows' monitor power (the internal-panel
child's D3/D0, which "turn off my screen after N minutes" drives) blanks the
panel through the DCP and restores it. Presenting Windows' surfaces through
DCP swaps, which retires Aura's copy, is the gate after this one. Written
before the code.

26. Two display owners. POST ownership is taken only after the DCP session
    is up; if the session does not start, StartDevice fails before it and
    BasicDisplay keeps the panel.
27. A service thread left running in an unloaded driver, or a power call
    racing the stop. Stopped (event, then wait for the thread object) in
    StopDevice, StopDeviceAndReleasePostDisplayOwnership, RemoveDevice (which
    PnP also sends after a failed StartDevice) and Unload. The stop marks the
    owner stopped under its lock and never frees or unmaps it, so a late
    power call finds it intact and does nothing.
28. The service thread and a power transition using the session at once.
    One KMUTEX around every session call.
29. A registry write at APC_LEVEL (SetPowerState holds AppleDisplay's fast
    mutex). Never: records are serialized under the lock and written by the
    service thread at PASSIVE_LEVEL.
30. Redundant D3 or D0 (Windows repeats them). No swap when the panel is
    already in the requested state.
31. Adapter power (system sleep) handled like panel power. Only the monitor
    child's D3/D0 swaps; adapter D3 leaves the DCP alone (H17G has no safe
    quiesce). System sleep is not part of this gate.
32. A failed swap leaving the state wrong. The panel state changes only
    after an accepted swap; a failed restore stays "off" and the next D0
    tries again.
33. The DCP left unanswered while the device lives. Serviced every 2 ms; the
    record keeps the longest gap between service rounds.
34. The wrong brightness on wake. The level is taken from the last report
    before each blank (D300, else powerlog mNits), else 100 nits.
35. The J414s DCP path running on J813. Skipped while the J813 owner is
    active (the resourceless inherited-framebuffer rung): no J414s resource
    parsing, no second RTKit boot.
36. A second adoption after the owner stopped (device restart). The arena is
    still taken, so it is refused, as in the gates: one owner per boot.

Tests: the owner's power state machine (blank/restore per request,
redundant requests, a rejected blank, a retried restore, two full cycles
with increasing swap ids, report sampling between them) runs in the replay
against the simulated DCP. The kernel thread, locking and AppleDisplay.c
hooks compile for ARM64 and are reviewed against this list; they run on
hardware only.

## Gate 7: Windows' frames through the DCP, brightness, wake

Arm 'D13H' (0x44313348), one-shot: gate 6, plus three things. (a) Once
AppleDisplay has the POST framebuffer (Windows' BGRA buffer, which Aura
copies into iBoot's 30-bit scanout), the owner maps it into the scanout
stream (sid 0) and swaps it onto the primary slot, so the panel shows the
buffer Windows draws into and Aura's copy is no longer what is displayed.
(b) Windows' brightness interface (v1/v2/v3, already in AppleDisplay) is
turned on and a level becomes a brightness swap. (c) The wake is a person's:
a real key press or trackpad touch at the J813 after the blank. Written
before the code; the remote wake planned first (items 43-44 as written for
session-05) was removed before any hardware run.

37. The wrong buffer on screen (garbage, black, a DART fault): the surface
    is exactly the POST framebuffer dxgkrnl handed over (address, width,
    height, pitch), 16-KiB aligned, mapped page for page into sid 0 at a
    free arena DVA and checked against the DCP's DFB size; BGRA8 ('ARGB',
    Linux XRGB8888). A failed map or swap keeps iBoot's scanout, so the
    panel goes on showing Aura's copy.
38. Lighting a panel Windows turned off: a surface attached or a brightness
    set while the panel is off is only remembered; the next D0 presents it.
39. A brightness level out of range: nits clamped to 1..500, 0 never sent
    on a present (Linux rule: 0 is the blank only).
40. Brightness and power racing: every swap under the owner's lock; the
    level saved for the next restore is the last accepted one.
41. Freeing or reusing the mapped framebuffer: it belongs to Aura and stays
    mapped for the boot; after AppleDisplay stops, BasicDisplay draws into
    the same buffer, so the panel keeps showing Windows.
42. The brightness interface promised where it cannot work: enabled only
    while the J813 owner is active; every setter goes through the owner.
43. Waking the panel without a person: nothing does. The wake step only
    watches the owner record for a D0 after a real key press or trackpad
    touch at the J813. No process is started in the console session or on
    the secure desktop, no other process's token is used, and no input is
    injected. With no press in the window the record says "wake not
    exercised" and the panel stays dark until input or the next reboot.
44. A D0 credited to the wrong cause: the script sends nothing, so a D0 in
    the window came from input at the J813 or from Windows itself; the
    owner's D0 count and time before the window are recorded with it, and a
    panel that was never blanked is recorded as not exercised.
45. The idle timeout left at 1 minute: unchanged rule from gate 6 (finally
    plus a fallback script, with readback).
46. (Did not occur on boot 76: Windows' desktop showed through the DCP swap of its framebuffer.)
    Windows' unused alpha byte read as transparency: the H17G wire has no
    is_premultiplied byte (Linux dcp_h17p_prepare_swap drops it) and Linux
    sends XRGB8888 as the same 'ARGB'. Over the black background a
    premultiplied blend shows the colour whatever the alpha; a straight
    blend with alpha 0 would show black with the backlight on. No record can
    see that, so the runbook asks whoever is near the J813 to glance at it
    after arming; the swaps' own results are still recorded. Forcing the
    byte opaque would mean changing the J414s present copy, so it waits for
    evidence that it is needed.

47. Windows never drawing into the buffer the DCP shows. Seen on boot 73:
    dxgkrnl never committed a VidPN (the J813 target mode was rejected with
    STATUS_GRAPHICS_INVALID_FREQUENCY). So there was no source visibility
    and no PresentDisplayOnly, and the panel showed the opaque black that
    StartDevice paints. The swap results and the powerlog look healthy in
    this case. AppleDisplay's runtime telemetry (AppleDisplayRuntimeTelemetryV1,
    read by session-06 telemetry.ps1) shows it. Every later gate reads that
    telemetry right after arming, and treats a missing commit or zero
    presents as a failure before anyone judges the picture.


## J813 DMM commit (0.7.1.0), written before the code

What boot 73 showed and the evidence on this Windows build:
- AppleAgxWddm is a full WDDM2 driver. On it, dxgkrnl accepted explicit
  target timings at pfnAddMode, both the contradictory 148.5 MHz synthetic
  and the DTD raster, and rejected NOTSPECIFIED with
  STATUS_GRAPHICS_INVALID_FREQUENCY.
- Display-only (KMDOD) drivers show the opposite:
  - standalone AppleDisplay got INVALID_FREQUENCY for an explicit target on
    the J414s (0.5.1.0) and on the J813 (0.7.0.0, boot 73);
  - BasicDisplay, a KMDOD that uses Microsoft's KMDOD sample shape (TotalSize
    = ActiveSize = the POST size, every frequency and the pixel rate
    NOTSPECIFIED), commits on this J813 every boot.

0.7.1.0 therefore publishes the sample shape as the J813 target mode, and as
a driver-origin preferred monitor mode, only while the J813 owner is active.
The J414s standalone path and AppleAgxWddm keep the explicit signal; the
selection is a macro that AppleAgxWddm never sees.

48. dxgkrnl rejects the sample shape too (the rule above is wrong). The
    runtime telemetry shows TARGET_ADD_MODE failing. The panel is black
    until reboot: the StartDevice fill, shown through Aura's copy. The arm
    is one-shot.
49. The target is accepted but BML pairs it with no monitor mode (the EDID
    DTD is explicit and preferred), so the cofunctional pivots repeat with
    no commit. Mitigation: the byte-identical sample-shaped monitor mode is
    added as driver-origin and preferred, as in the sample.
50. DMM hands the sample-shaped target back in a constraining set and the
    driver rebuilds it every pivot. Mitigation: TargetModeMatches accepts the
    display-only shape, so a compatible set is kept.
51. A commit happens, but presents are dropped (not started, not committed,
    not visible, no framebuffer, wrong source, bpp). The runtime telemetry
    names the drop.
52. Presents reach the framebuffer, but the panel doesn't show them. On the
    step-2 arm (gate 6, 'D13G') Windows' buffer is not attached, so Aura's
    copy into iBoot's scanout carries it; a person confirms the picture.
53. The change leaks into the J414s or AppleAgxWddm. Mitigation: runtime gate
    on the J813 owner, compile-time gate on APPLE_DISPLAY_DIRECT_SESSION. The
    AppleAgxWddm code sections are compared with the 0.7.0.0 build's.
54. The target and source sizes disagree. Both come from the J813 POST
    geometry (2560x1664), which StartDevice already checks for the owner.

Boot 75 result: items 48-51 did not occur. The sample shape was accepted,
DMM committed, and presents reached the blit. Item 52 was checked by the
user: the picture showed through Aura's copy.


## Gate 8: vsync-paced, tear-free flips (arm 'D13I'), written before the code

Gate 7 scans the one buffer Windows' presents are copied into, so a copy can
race the scanout and tear. Gate 8 adds a second, driver-allocated scanout
buffer:
- DWM's presents are copied into whichever buffer the DCP is not showing,
  which is then flipped in with a swap;
- the next present waits for that swap's D590 (swap_complete), which the DCP
  sends once the new buffer is latched, as Linux's page-flip event;
- the flip queue lives in the session core (owner), so AppleAgxWddm can
  later flip GPU allocations through the same calls.

55. Tearing. A buffer the DCP scans, or one submitted and not yet completed,
    is never written. Presents write only the back buffer, after the
    previous flip's D590.
56. A lost or late D590 blocks presents forever. The wait is bounded (40 ms).
    On timeout the present is skipped and counted, and the next successful
    present redraws the whole screen from DWM's full source surface.
57. A stale back buffer (missing the previous frame's changes). The core
    tracks what the back buffer lacks: the previous frame's damage, or the
    whole screen after a miss or at the start. The present copies that plus
    its own damage from the source surface.
58. Scroll moves. They are treated as damage at the destination and copied
    from the source surface, which already holds the moved pixels. The
    scanout buffers are never read (they are write-combined).
59. A flip lighting a panel Windows turned off. While the panel is off,
    presents draw into the front buffer with no swap and the damage is
    carried; the next restore presents the front.
60. Brightness, blank, restore or stop racing a flip. Everything runs under
    the owner lock, and each first waits for the in-flight flip, then
    presents the current front.
61. The back buffer cannot be allocated or mapped. The driver stays on the
    single-buffer gate 7 path, recorded in the owner record.
62. The service thread runs only about every 30 ms (Windows' timer
    granularity: boot 76 did 16,975 rounds in about 510 s). A present
    therefore services the mailbox itself while it waits for D590, instead of
    waiting for the thread.
63. Swap ids mixed up between flips and brightness swaps. Swaps are
    serialized under the owner lock, and a flip completes only on its own
    swap id.
64. A present blocked longer than a frame or two. The wait is bounded (item
    56), it runs at PASSIVE outside AppleDisplay's fast mutex, and the
    longest wait is recorded.
65. Freeing the back buffer while the DCP may scan it. It stays allocated and
    mapped for the boot, like the POST framebuffer (item 41).
66. AppleDisplay stops while the DCP shows the back buffer. BasicDisplay
    would draw into the POST buffer and the panel would freeze. The owner's
    stop flips back to the POST buffer first.
67. The flip queue tied to WDDM or to display-only presents. The core knows
    only surfaces, swaps and damage rectangles. Pixel copies stay in
    AppleDisplay.c.
68. A bugcheck screen drawn where the panel isn't looking. dxgkrnl's
    bugcheck path writes the POST framebuffer (buffer 0) while the DCP may
    show buffer 1. Accepted for the gate: the records and serial still
    capture a bugcheck. A fix would flip to buffer 0 in SystemDisplayEnable,
    which can't wait on swaps.

Boot 77 (0.8.0.0) result: black with the backlight on. Flips were enabled,
then the first swap after mapping the back buffer got no DCP reply within
500 ms. The dcpep channel went dirty, every later swap was refused, and
presents kept going to a back buffer that never flipped in.

The mapping itself completed: 34 sid-0 invalidations, a 4th DART table.
What was new against gate 7 is that the back buffer was mapped into sid 0
while the DCP was already scanning our first buffer through the same
table. The back buffer filled window 0 up to page 2047 and spilled into a
new window-1 table. The exact firmware cause is not visible from the AP.
0.8.1.0 therefore keeps gate 8's DCP-visible sequence identical to gate 7's
proven one:

69. DART changes while the DCP scans our tables. Every scanout buffer is
    mapped before the first BGRA swap (attach maps both, then presents
    buffer 0). No sid-0 PTE or root write, and no invalidate, happens after
    the DCP starts scanning a buffer we mapped. The simulated DCP counts
    sid-0 invalidations after the first BGRA swap and must see none.
70. A buffer straddling DART windows or sharing a live table. Each scanout
    buffer starts at its own 32-MiB window boundary (one new L2 table per
    buffer, as gate 7's attach), so no buffer spans two tables or shares one
    with another buffer.
71. One timeout leaving the panel black for the boot. After any failed flip
    swap, a failed wait, or a dirty dcpep channel, the owner degrades: no
    more swaps, and presents draw into the buffer on the panel (gate 7
    behaviour, tearing but a live picture). The record keeps the first
    failure: kind (flip, brightness, power, attach), swap id, call status,
    A406/A408 replies, time. It also keeps the back buffer's IOVA (record
    v4).

Tests: the replay drives the owner with a surface in a simulated "Aura
buffer" outside the arena: the BGRA swap must carry the mapped DVA, which
the simulated DCP translates through sid 0 back to the buffer, page by page;
brightness swaps carry the nits; an attach or a brightness while off sends
nothing and the next restore presents the Windows surface at the last level.
The wake needs a person at the J813 and runs only on hardware.

## Item 72: the DCP firmware crashes (boots 77, 83, 85; 0.8.2.0)

72. The DCP crashes mid-session. On boots 77, 83 and 85 the last RTKit
    message was a crashlog-endpoint notice (0x116100070c4000: type 1,
    0x16 pages, the firmware's own buffer at 0x100070c4000). After it came
    silence: no ACK, no D590, and 0 or 2 service messages where clean boots
    have one per round. Clean boots 76, 80, 81 and 84 never got that notice.
    The J813 firmware announces no crashlog buffer at boot (EPMAP has no
    endpoint 1), so the RTKit runtime filed the notice as a placed buffer,
    not a crash.

    The ways this went wrong:
    - each later call waited out 500 ms holding the owner lock, which is the
      517/508/527 ms "service gap";
    - the channel went dirty;
    - with a flip in flight, gate 8 waited 40 ms and skipped every frame
      from then on, so the picture froze;
    - the record never said "crashed".

    Required:
    - a crashlog notice after RTKit is up, on a firmware that announced
      none at boot, marks the session and the runtime crashed;
    - every wait ends at once;
    - later swaps fail with ERR_CRASHED, send nothing and leave the channel
      clean;
    - gate 8 degrades to the front buffer even with a flip in flight;
    - the record keeps the crash time (gate record 0x31c, ms).

    Firmware that does announce a crashlog at boot keeps the runtime's
    second-notice rule.

    Not covered: the restart. The DCP ASC is never restarted, so the panel
    keeps the last surface the hardware latched, and presents draw into the
    last confirmed front buffer.

Tests (run_owner_crash):
- A: crash after the attach. Brightness fails fast and the channel stays
  clean.
- B: crash before the attach's A406 is answered.
- C: crash with a flip in flight. The next frame degrades and draws the
  front.

All three are checked in sim time well under the 500 ms deadline. With the
crash rule disabled, A fails.

## Items 74-76: reading the DCP crashlog (0.8.3.0)

The crashlog is the firmware's own account of a crash, and we need it to
find the cause of the boot 77/83/85/109 crashes. It sits in the firmware's
carveout at IOVA 0x100070c4000 (0x16000 bytes). Boot 109's probe found it
mapped in sid 23 to PA 0x103e1390000 (run 0x20000, not OS RAM). It lasts
until reboot.

74. Dump-only arm 'D13L' (0x4431334c). It adopts nothing: no RTKit, no DCP
    call, no swap and no mailbox write. It runs the read-only probe and copies
    the crashlog into REG_BINARY AppleDisplayDirectCrashlogV1, then fails start
    as the probe stage always does.

    The ways this could go wrong, and how each is handled:
    - **The range is outside one sid-23 run, or in another stream.** Mapping
      a guessed PA could hit MMIO (an SError) or another owner's memory.
      Only a range wholly inside one walked sid-23 run is read; anything
      else is recorded as not_found and nothing is mapped.
    - **The run is OS RAM.** Kernel memory must never be mapped as
      device memory. The probe's flag and MmGetPhysicalMemoryRanges are
      both checked, and if either says RAM, nothing is mapped.
    - **A size of 0, over 0x40000, overflowing, or not 4-KiB aligned.**
      Refused.
    - **Unaligned or wide loads on Device memory fault on ARM64.** The copy
      uses aligned 32-bit READ_REGISTER_ULONG loads only. The mapping is
      PAGE_READONLY | PAGE_NOCACHE and is unmapped before returning.
    - **The record is too big for the PSL read.** If the buffer starts
      with a 'CLHE' header, only header.size bytes are kept, clamped to
      0x20..0x16000; otherwise all of it. The read script gzips the value.
    - **The arm repeats on a restart.** It is consumed like every other arm.
    - **A boot without a crash.** The memory is the firmware's idle
      crashlog area, so the dump reads it and the decoder says "no CLHE
      header".

75. Capture on crash, in the owner (gates 6-8). When item 72 sees the crash
    notice, the service thread (at PASSIVE level, never under the owner lock
    while mapping) runs the same capture at the notice's IOVA and size. It
    checks against the probe this run kept, writes the value once, and
    records the source (crash) and the crash time.

76. The decoder reads Linux's rtkit-crashlog.c layout:
    - a CLHE header (fourcc, version, size, flags, 16 bytes);
    - sections of {fourcc, 8 bytes, size including the 16-byte header}:
      Cstr {u32 id, text}, Cver {16-byte uuid, text}, Ctim {u64},
      Crg8 {regs[31], sp, pc, psr, cpacr, fpsr, fpcr, ..., far, ..., esr},
      Cmbx {type @16, index @24, entries of 24 bytes from 28};
    - it stops at a second CLHE or the end.

    A section that overruns is reported, not trusted. Tests: a synthetic
    crashlog in that layout goes through the record builder to the decoder
    (panic string, version, time, pc, esr, far, mailbox).

## Items 73, 77-79 (0.8.4.0): late replies, crash guards, timeline, service measurements

73. **A swap call is abandoned with its packet un-ACKed**, at the 500 ms
    deadline or by the quiet-poll watchdog. Before this, the channel stayed
    dirty for the boot. Linux keeps the call on its channel stack and
    completes it whenever the ACK comes.

    The ways this can go wrong:
    - another CMD call is sent while the packet is out (desync);
    - the late ACK completes the wrong call;
    - a late A406 leaves a started swap open in the firmware;
    - a late-accepted A408 changes the panel behind the owner (a blank it
      thinks failed; a flip it degraded away from).

    Required:
    - The channel is held: dirty, with nothing sent, while the call is owed.
    - A final drain right after abandonment catches a reply already queued
      (a thread descheduled across the deadline).
    - Only a CMD ACK, with no call or push outstanding, matches the owed
      packet. Its reply is read from the owed packet's own region.
    - The channel then returns clean.
    - A late A406 with ret 0 leaves open_swap_id: the next swap submits that
      swap instead of starting another (the firmware has one open swap).
    - A late A408 with status 0 counts late_submits_accepted. Then:
      - panel power requests are carried out, not skipped as redundant;
      - a degraded gate 8 presents its front buffer once (a resync) before
        drawing into it.

    Tests (run_owner_late_reply):
    - an A406 reply 700 ms late (Windows' brightness at start): matched,
      clean, the open swap reused, no "A406 while open";
    - a 600 ms deschedule with the reply queued: caught by the final drain,
      and the call succeeds;
    - a 600 ms service stall with callbacks pending: all served, nothing
      abandoned.

    With the matching disabled, the replay fails.

    The evidence says this would not have saved boots 77, 83, 85 or 109:
    they were crashes, and item 72 handles those.
77. **After a crash.** No DART write (attach) and no flip enable. Every entry
    point returns at once.
78. **The owner record v5 timeline.** The last 64 post-start events, at
    10 µs resolution: a swap call's send (A408 with its swap id), the reply
    (A406's swap id, A408's status), a failure (dcpep status), every
    callback (with the last D590 swap id), the crash notice, and a late
    reply. Tested: the crash replay orders attach A406/A408 → D590 →
    brightness A406 → crash → A406 failure.
79. **Service-thread measurements.** The service gap includes waiting for
    the owner lock, so it is split into:
    - scheduling lateness after the 2 ms period;
    - the owner-lock wait;
    - the registry write and flush time.

    These are in owner record v5 (kernel-only; not host-provable).

## Items 80-87: the 'CLGH' crashlog container and the DART error registers (written before the code)

Boot 109's crashlog, read from the hypervisor after a real crash, is not a
bare 'CLHE' log. At offset 0 sits a 'CLGH' container (u32 0x434c4748, the
bytes "HGLC"): {tag, version 0x202, size, name fourcc, entry count}, then
24-byte entries {tag, 3 words, offset, length} from +20, offsets relative to
the container's own start. The top container ('CL4U', size 0x16000) holds
'CL4U' (+0x44, a second container 'RTAL' with 'root' at +0x88 and 'RTAL' at
+0x1000) and 'CL4K' (+0x11000). Each leaf is an RTKit log: a 0x20-byte
'CLHE' header (last word the owner fourcc), sections, and a footer equal to
the header at exactly size - 0x20. 0.8.4.0 kept those bytes but reported
no_clhe_header (-306), and the decoder printed nothing from them.

80. **The container is walked, not refused.** At offset 0 the capture is a
    bare 'CLHE' (the older layout: unchanged rules), a 'CLGH' container, or
    neither (-306, kept as read, as before). The record says which (layout).
81. **Container bounds.** Each case has one result; the first error ends the
    walk and the counts gathered before it stay in the record:
    - fewer bytes than a container header, a size below the header and
      entry table, or a size past the bytes read: -311 (size); the whole
      read is kept;
    - more than 16 entries in one container, or more than 64 in the tree:
      -301 (count);
    - an entry offset inside the header or table, past the container, a
      zero length, or offset + length past the container: -311;
    - two entries of one container overlapping: -309 (ambiguous);
    - containers nested more than 3 deep (top included; boot 109 has 2):
      -307 (unsupported). An entry cannot point back at its own container
      (offsets start past the table), so there is no cycle;
    - an entry that is neither 'CLGH' nor 'CLHE': skipped and counted
      ("other"), not an error.
82. **A nested log is checked harder than a bare one.** Size below 0x20 or
    past its entry, or a section overrunning it: -311. A footer that is not
    at size - 0x20 (the size field is wrong): -311. No footer, or a footer
    that differs from the header (a torn write): -310 (incomplete). A
    container whose logs have no Cstr and no Crg8: -310.
83. **What is kept.** The container's own size (0x16000 on boot 109), never
    more than was read. Read sizes are bounded by locate (0x40000), so the
    record is at most 0x100 + 0x40000 bytes and the record buffer is that
    size; a smaller capacity writes nothing, as before.
84. **The log changing between two reads.** The capture reads the range
    twice, in two full passes; the first copy is kept. The record holds the
    bytes compared, the 32-bit words that differed and the first differing
    offset. "Captured" needs zero differences.
85. **Record v2.** "J8CL" version 2, header 0x100: v1's fields, then the
    layout, the number of logs, the top version, the entries visited, the
    depth, the re-read result and the DART block (item 86). The value name
    stays AppleDisplayDirectCrashlogV1, so crashlog-read.ps1 reads it as
    before. The decoder reads v1 and v2, a raw region, base64, and the
    crashlog-read.ps1 JSON.
86. **The display DARTs' error registers, read-only, at capture time.**
    disp0's DART (0x286300000: sid 0 scanout, sid 16 piodma) and the DCP's
    (0x286340000: sid 23) are T8110-style (t8142-j813-display.dtsi). The
    capture maps the first page of each read-only, reads ERROR (+0x100),
    ERROR_MASK (+0x104), ERROR_ADDR_LO/HI (+0x170/+0x174) and the first
    ERROR_STREAMS word (+0x1c0, sids 0-31), and unmaps; it never writes
    (ERROR is write-one-to-clear in Linux). Failure cases:
    - the map fails: that DART's status is -305 and its values are 0;
    - no fault latched (bit 31 clear): the decoder says so;
    - the error was latched before this run (iBoot, or an earlier fault):
      the register keeps the first fault and sets bit 19 (secondary) for
      later ones. The capture cannot tell when it latched; the decoder says
      that too;
    - errors masked (+0x104 bits set): reported, so "no fault" can be read
      correctly.
    Aura maps /arm-io as hardware passthrough and hooks neither DART, so the
    reads reach the hardware (as the probe's and attach's reads already do).
87. **Nothing else changes.** No new allocation (the capture's two pool
    buffers are reused), PASSIVE_LEVEL as before, no kernel pointer stored:
    the record holds the firmware's bytes, the carveout's IOVA/PA (as v1)
    and the DART register values.

Tests:
- run_crashlog: the synthetic bare log as v2 (old layout still captured),
  with a DART block that the decoder must name (sid, code, address).
- run_crashlog_capture, when J813_CRASHLOG_CAPTURE is set (it fails, not
  skips, if that file is missing or its SHA-256 differs): boot 109's real
  bytes through locate-free parse, used and record (3 logs at +0x88,
  +0x1000, +0x11000, sizes 0xe10/0x2e70/0x4e4, both panic strings, 128 + 8
  mailbox entries), and every case of items 80-84 generated in memory from
  those bytes. The decoder checks each record and the raw region.
  tests/check-direct-crashlog-capture.sh runs it and leaves the artifact.

## Items 88-95: the last syslog lines and ep 0x20 records, kept on crash (written before the code)

On boot 109 the DCP wrote syslog lines 0x31 and 0x32 and ep 0x20 traffic
within 6 ms of the panic. Both live in our own shared buffers. Today the
RTKit runtime acks SYSLOG_LOG without reading the line and ignores
SYSLOG_INIT; the only copy of the text is the session record's snapshot of
the syslog buffer's first 0x2000 bytes. The owner's crash capture now adds a
fixed-size tail to the crashlog record (header +0xc0: tail bytes, 0 for none).

88. **What the session notes as it runs.** The ASC receive wrapper (which
    already sees RECV0, then RECV1) notes, for endpoint 2: SYSLOG_INIT's
    entry count and message size (DCP's values) and each SYSLOG_LOG index,
    in arrival order (the last 8). The AFK drain notes each ep 0x20 record's
    offset in our RX ring and its size, channel and type (the last 8).
    Nothing else changes: no register access, reply or state.
89. **Lengths are ours.** Each copy is a fixed window clipped to our own
    buffer: a syslog line 0x120 bytes (0x20 + the largest 8-bit message
    size) at idx * (0x20 + msg_size) (Linux rtkit.c), clipped to the syslog
    buffer we allocated; a drained ring record 0x100 bytes at its noted
    offset; 0x200 bytes of unread ring at our rptr, and at 0 when DCP's wptr
    is below it. The ring bound is the RX ring size latched at INIT_RX
    inside our GETBUF allocation. DCP's msg_size only positions a line;
    DCP's sizes, rptr and wptr are saved as values, never used as lengths.
90. **No read outside our buffers.** A window starting past the end saves 0
    bytes ("outside"); one running past it is cut.
91. **Text is bytes.** Windows are saved whole, NULs included; nothing is
    decoded or terminated in the driver.
92. **Syslog cases.** No SYSLOG_INIT seen: -306, indexes only. A
    firmware-placed buffer (no CPU view): -307, indexes only. A line acked at
    least DCP's entry count of LOGs before the newest: "reused" (the ring
    wrapped; the bytes are what is there now). An index below the previous
    one, other than a step to 0 (the wrap): counted as backwards, arrival
    order kept. An index past DCP's entry count: "past entries", still
    bounded by our buffer.
93. **Ring cases.** No session or the RX ring not started: -310, nothing
    saved. A drained record overwritten since: the decoder compares the
    queue header in the window with the values noted at drain. Unread
    records: the decoder walks the unread windows and REFUSES any record
    whose DCP-written size runs past the ring bound (its bytes are not
    shown) and stops there. An rptr outside the ring: no unread window.
94. **A capture that runs twice.** The owner captures once per run. A later
    'D13L' dump has no session: tail size 0, and it overwrites the value as
    dumps always did (the runbook says no dump is needed after an owner
    crash). The tail keeps the LOG and drain counts, so captures differ.
95. **Locking.** The tail is built under the owner lock from normal
    non-cached memory (memcpy, as the session record's syslog snapshot),
    into a buffer inside the run (no new allocation), before the crashlog
    mapping and the registry write, which stay outside the lock.

Tests:
- run_owner_crash A: the simulated DCP writes lines 0x31 and 0x32 in our
  syslog buffer and logs them before it crashes; the driver acks them; the
  tail holds index 0 (from start), 0x31, 0x32 with their bytes and the ep
  0x20 records the session drained; the decoder shows them.
- run_crashlog_tail: a hand-built session: a backwards index, a wrap to 0,
  a line outside our buffer, an index past the entry count, a drained record
  and an unread record whose DCP-written size runs past the ring bound,
  which the decoder refuses; no INIT and a firmware-placed buffer.

## Item 86 corrected, item 96: v2.4 DART fault records; the hypervisor line

86 (corrected). Both display DARTs are T8110-class **v2.4** (PARAMS3
0x2a2a0204, 32 sids; probe records). Linux e50ba38 apple-dart.c handles a
v2.2+ fault through the exception bitmap (+0x4000, one bit per sid,
write-1-to-clear) and the sid's record (+0x8000 + 0x40 * sid: status with
code 3:0, level 13:12, write bit 8; address +0x8/+0xc), and BLOCK_ERROR
(+0x704, v2.3+); +0x170/+0x174 are the pre-v2.2 address (:148-180,
:3794-3954). 1bc038d read only the legacy set. The capture now reads
PARAMS3, then for v2.2+ the bitmap word 0, BLOCK_ERROR and the records of
sids 0 and 16 (disp0) and 23 (DCP); below v2.2 the legacy address. ERROR,
ERROR_MASK and ERROR_STREAMS are kept as context. Mapped read-only, never
written. Record v3: header 0x180, the DART block 0x90..0x11f.
- A bit set with an old address: the fault may predate the run (nobody
  clears these under Windows); the decoder says so.
- A pending sid other than ours: the decoder lists it (its record is not
  read).

96. **The hypervisor learns where the crashlog is.** Nothing AppleDisplay
    prints reached the hypervisor (DbgPrintEx only; boot 109's launcher log
    has no "AppleDisplay" line), and J813 registers no crashlog buffer before
    the crash (item 72). The capture now writes one line to Aura's VUART
    (uart0's UTXH, the page Aura hooks for a Windows guest; "HVLOG: " lines
    are printed or recorded by src/hv/hv_vuart.c), once per capture, after
    locate and before mapping the region:
    `HVLOG: AppleDisplay J813 DCP crashlog src=crash status=0 iova=0x00000100070c4000 pa=0x00000103e1390000 len=0x00016000`
    The failure cases:
    - locate failed: status is the code, pa is 0;
    - the map of the UART page fails: no line, the capture goes on;
    - Aura not hooking uart0: the bytes reach the real UART, unread;
    - an interleaved writer on uart0: none of ours; a garbled line fails
      the hypervisor's parse, not the capture.
    Tested: the exact line for a located and a lost region, and a short
    buffer (no line).
