# J414s display stack — architecture

> [!NOTE]
> **Historical architecture & protocol reference (post-Wave-7 status):**
> The standalone display-only KMDOD package (`drivers/AppleDisplay/AppleDisplay.inx`,
> `AppleDisplay.sys`, `ACPI\NTAS0070`) was retired in Glass `#310`/`#311` and Mu
> Wave 6D (`mu#149`). The display and DCP cores documented here now live under
> [`common/display/`](../common/display/) and [`common/dcp/`](../common/dcp/) and
> link directly into the unified [`drivers/AppleAgxWddm/`](../drivers/AppleAgxWddm/)
> miniport (`ACPI\AURAAGX0` / `AURA*`, plus legacy `ACPI\NTAS0024` compatibility on
> J414s/J416s and J316s). Sections §1–§4 are preserved as the J414s (`T6020`)
> hardware, DART, IRQ, and DCP v13.5 protocol reference cited by `common/display/`
> source comments; **sections §5–§9 (staged rungs, effort estimates, interrupt
> gating status, hardware run plans, and gap tables) are frozen August 2026
> historical status snapshots** superseded by the unified WDDM/DCP stack. See
> [`docs/driver-unification.md`](driver-unification.md) for current display/GPU
> status.

Target: **J414s = MacBook Pro 14" (Mac14,9), M2 Pro, T6020**, internal panel
3024×1964 at 120 Hz. This is the historical architecture document for the
display cores now in [`common/display/`](../common/display/) (formerly
`drivers/AppleDisplay/`) and the J414s parts of [`common/dcp/`](../common/dcp/)
(formerly `drivers/AppleDcp/`), and the place addresses and protocol facts are
cited.

## 1. Scope, and how to read the evidence labels

Both driver READMEs referred to this document before it existed. It was
written from the sources listed below and deliberately contains **only** what
can be cited or was checked on the build host; where a fact is missing or two
sources disagree, that is stated rather than filled in.

| Label | Means |
|---|---|
| **MEASURED** | Observed on J414s hardware by this project, or checked directly on the build host (e.g. reading the pinned WDK headers). |
| **UPSTREAM** | Read from Asahi/m1n1 source. A working Linux driver is strong evidence, but it is not a measurement of *this* machine under Windows. |
| **UPSTREAM-MEASURED** | A number the Asahi developers state they measured, quoted with its source. |
| **DERIVED** | Arithmetic or inference from the above, with the inputs shown. |
| **UNKNOWN** | Not established. Named so it stays named. |

Sources, all read at the paths below on the build host:

- Asahi Linux kernel: `/path/to/linux`,
  chiefly `drivers/gpu/drm/apple/` and
  `arch/arm64/boot/dts/apple/t602x-die0.dtsi`.
- m1n1: `/path/to/aurora-silicon/m1n1`, chiefly
  `proxyclient/m1n1/fw/dcp/` and `src/dcp/`.
- The pinned WDK/SDK 10.0.26100.6584 used by `build-macos.sh`.

## 2. The machine

### 2.1 MMIO

Six apertures, all on die 0. UPSTREAM (`t602x-die0.dtsi`, the `dcp@389c00000`
node and its two neighbouring DART nodes); pinned in
`drivers/AppleDisplay/AppleDisplayDcpResourceCore.h:11-31` and validated
exactly at StartDevice.

| Role | Base | Length | DT name |
|---|---|---|---|
| Display controller registers | `0x3_8800_0000` | `0x61_C000` | `disp-0` |
| DCP DART | `0x3_8930_C000` | `0x4000` | `dcp_dart` |
| DISP0 DART | `0x3_8930_4000` | `0x4000` | `disp0_dart` |
| Display registers 1 | `0x3_8932_0000` | `0x4000` | `disp-1` |
| Display registers 2 | `0x3_8934_4000` | `0x4000` | `disp-2` |
| Display registers 3 | `0x3_8980_0000` | `0x80_0000` | `disp-3` |

Two sub-ranges inside `disp-3` matter and are addressed by offset:
the ASC CPU block at `0x3_89C0_0000` (`0x4000`) and the ASC mailbox at
`0x3_89C0_8000` (`0x4000`) — the `dcp_mbox` node.

The AP never programs the display controller. DCP firmware owns it; m1n1 talks
to DCP exclusively over the mailbox (`m1n1/src/display.c`), and so does Asahi.

### 2.2 DARTs

Both DARTs are `apple,t8110-dart`. Each declares
`apple,dma-range = <0x100 0x0 0x10 0x0>`
(`t602x-die0.dtsi:588` and `:598`) — DERIVED: a device-virtual window at base
`0x100_0000_0000`, size `0x10_0000_0000`, i.e. 42-bit DMA. Page size is 16 KiB.

The scanout surface must be mapped at the **same DVA** in DCP-DART stream 5
and DISP0-DART stream 0. m1n1 enforces exactly that and refuses to continue if
the two cannot be reconciled (`m1n1/src/display.c:203-242`, which prints
`IOVA mismatch for fb between dcp (…) and disp0 (…)`). That constraint is why
`AppleDisplayScanoutMapCore` maps in pairs and rolls back as a unit.

MEASURED, from the 0.3.8 hardware run: the live retained DARTs report
DCP SID5 `TCR = 0x601` and DISP SID0 `TCR = 0x205`. Version 0.3.8 gated on an
exact `TCR == 1` and therefore rejected both; 0.3.9 accepts these two
translation-safe modes and still rejects DART bypass, four-level mode, active
remap, and unknown bits.

### 2.3 Interrupts

UPSTREAM, from the same DT nodes. **This is the complete list of display
interrupt lines the AP has.**

| AIC GSIV | Source | Meaning |
|---|---|---|
| 911 | `dcp_dart` and `disp0_dart` (shared line) | DART translation fault |
| 932 | `dcp_mbox` | `send-empty` |
| 933 | `dcp_mbox` | `send-not-empty` |
| 934 | `dcp_mbox` | `recv-empty` |
| 935 | `dcp_mbox` | `recv-not-empty` |

**The `dcp` node itself declares no `interrupts` property at all.** It has
`mboxes = <&dcp_mbox>` and nothing else. There is no vblank line, no scanout
line, no display-controller line of any kind. Section 4 is the consequence.

### 2.4 Coprocessor endpoints

DCP is an RTKit coprocessor. Application endpoints relevant here, UPSTREAM
(`drivers/gpu/drm/apple/dcp-internal.h:37-46`, m1n1
`proxyclient/m1n1/fw/dcp/client.py`):

| Endpoint | Name | Framing | Used by this project for |
|---|---|---|---|
| `0x23` | `iboot` (`disp0-service`) | AFK/EPIC | Minimal "get pixels on screen": power, timing, `SET_SURFACE` |
| `0x28`/`0x29` | `dpavserv` / `av` | AFK/EPIC | Not used |
| `0x2a` | `dptx-port` | AFK/EPIC | External DP/HDMI over Type-C; codec only, not on the J414s panel path |
| `0x37` | `dcpep` | Shared-memory RPC | Modesetting, brightness, swaps, **and present completion** |

Codecs for `0x23`, `0x2a` and `0x37` live in `drivers/AppleDcp` and are
host-tested; the RTKit mailbox and AFK/EPIC ring transports underneath them
live in `drivers/AppleRtkit`.

## 3. Rung (a): taking over the inherited framebuffer

m1n1 leaves a live scanout running before Windows starts: 3024×1964 BGRA32,
stride 12096. Rung (a) does **not** light the panel — it takes over the
*Windows-side representation* of a panel that is already lit, replacing
`ROOT\BasicDisplay` with a driver that reports real EDID, honest VidPN modes,
dirty-rect presents, bugcheck display, and a clean release path.

The absolute rule: **every failure path in `StartDevice` fails closed**, so
BasicDisplay keeps the panel. A partially-initialised takeover that leaves the
user with a black screen is worse than not taking over. Success additionally
requires that no `ROOT\BasicDisplay` device is present.

Monitor identity is preserved deliberately. Windows sees `DISPLAY\APP1414`
from the EDID Mu's SimpleFbDxe synthesises;
`AppleDisplayEdidCore` reproduces those 128 bytes exactly, quirks included, so
replacing BasicDisplay does not change monitor identity or DPI. That
compatibility EDID is 60 Hz because EDID 1.4's 16-bit 10 kHz pixel-clock field
cannot encode the J414s 120 Hz timing (~740 MHz); the native timing is
advertised separately through WDDM.

The framebuffer address is never guessed.
`DxgkCbAcquirePostDisplayOwnership` is tried first; failing that, exactly one
native-sized, physically contiguous low-DVA run mapped to the same pages by
*both* retained DART roots is accepted. Zero or multiple candidates fail
closed.

## 4. VBlank, present completion, and retirement

This section is the one the rest of the display and render work depends on.

### 4.1 There is no vblank interrupt on this hardware

Three independent facts, all UPSTREAM:

1. The T6020 `dcp` DT node carries **no** `interrupts` property — only
   `mboxes` (§2.3). The display controller's registers are owned by DCP
   firmware.
2. Asahi's DRM driver registers **no** `enable_vblank`/`disable_vblank` in
   `apple_crtc_funcs` (`drivers/gpu/drm/apple/apple_drv.c:213-223`) and never
   calls `drm_vblank_init` anywhere in `drivers/gpu/drm/apple/`.
3. Its own comment states the model outright: the driver "waits for vblank (a
   DCP callback)" (`drivers/gpu/drm/apple/iomfb.c:231`).

So "take the display IRQ directly" is not an option that exists. Neither is
reading a vblank counter or a scanline position.

### 4.2 What the signal actually is

Present completion arrives as the **dcpep callback `D589
swap_complete_ap_gated`**, on RTKit endpoint `0x37`.

- Callback slot 589 is bound to the swap-complete handler at
  `drivers/gpu/drm/apple/iomfb_v13_3.c:96` (`[589] = trampoline_swap_complete`).
- The handler takes `ktime_get()`, records the swap id, and raises the DRM
  page-flip event (`iomfb_template.c:119-131`).
- m1n1 names the same tag: `proxyclient/m1n1/fw/dcp/ipc.py:860`.
- Delivery: ASC mailbox → `dcp_recv_msg` (`dcp.c:222-231`) → `iomfb_recv_msg`
  → `dcpep_handle_cb` on the dcpep shared-memory callback channel. The AP must
  acknowledge it (`dcp_ack`, `iomfb.c:218-224`).

The counterpart edge is **`D592 abort_swap_ap_gated`** — "this swap will never
complete" — whose entire argument is one little-endian `u32` swap id
(m1n1 `ipc.py:863`; Asahi `iomfb_template.c:1057-1061`). Asahi only traces it.

Both are decoded in `drivers/AppleDcp/AppleDcpDcpepCore.{c,h}`.

### 4.3 It is one-shot, never periodic

If no swap is in flight, no callback ever arrives. Asahi works around this in
three places, which is the strongest available evidence that no periodic
source exists:

- `dcp.c:213-220` — `dcp_delayed_vblank()`, a workqueue that does `mdelay(5)`
  and fakes the event.
- `iomfb_template.c:1038` and `:1384` — schedule that fake whenever there is
  no surface to swap.
- `iomfb_template.c:1137-1143` — on swap failure, "we'll never get a swap
  complete event so we need to fake a vblank event early to avoid a hang."

**Consequence for Windows:** a KMDOD *may* report hardware VSync — MEASURED on
the build host, against the pinned WDK: `KMDDOD_INITIALIZATION_DATA` carries
`DxgkDdiControlInterrupt` directly under the comment `// New DDI for HW
VSync.` alongside `DxgkDdiGetScanLine`
(`Include/10.0.26100.0/km/dispmprt.h:3078-3105`), and
`DXGK_INTERRUPT_DISPLAYONLY_VSYNC = 5` /
`DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS = 6` exist for the purpose
(`shared/d3dkmddi.h:695-696`). Nothing is withheld from a display-only driver.
**The limitation is the hardware, not WDDM.** A full display+render miniport
would hit the identical wall.

`DxgkDdiControlInterrupt` therefore stays NULL: advertising it without a
source would promise dxgkrnl an edge that never arrives. If a periodic report
is ever manufactured, `DXGK_INTERRUPT_DISPLAYONLY_VSYNC` is the correct
notification — it carries only a `VidPnTargetId`
(`shared/d3dkmddi.h:1036-1039`) — and not the CRTC variant, whose
`PhysicalAddress` presupposes an OS-supplied scanout address an inherited
framebuffer does not have.

### 4.4 Latency and jitter

UPSTREAM-MEASURED. `dcp.c:91-129` exists to compensate for "unknown slack
between page flip and arrival of the `swap_complete` callback", and states:
*"Minimal observed duration on DCP with HDMI output was around 2.3 ms."*
Their correction, given `delta = now − swap_start`:

| `delta` | estimated flip |
|---|---|
| ≤ 500 µs | `now` |
| ≥ 2500 µs | `now − 1000 µs` |
| between | `now − (delta − 500 µs)/2` |

DERIVED, at the J414s 120 Hz frame of 8.33 ms: the completion timestamp
carries roughly 0.5–2.5 ms of variable slack, i.e. **6–30 % of a frame**,
before adding any Windows-side mailbox→ISR→DPC cost. Good enough for ordering
and diagnostics; not a timebase.

Asahi records a second, sharper hazard: a swap submitted close to its expected
completion "gets a penalty of one frame duration", which halves the effective
present rate for KWin-style commit scheduling on HDMI outputs
(`dcp.c:96-104`). They suspect it differs between `dcp` and `dcpext`.

**Completion is an ordering signal, not a timing signal.** The timestamp is
advisory and nothing above the adapter should schedule on it.

### 4.5 Surface retirement

This is what makes double buffering possible, and it is the practical payoff
of having a completion signal at all.

Asahi states both hazard and rule in one comment
(`iomfb_template.c:1335-1354`): a framebuffer displaced by a swap must stay
alive "until after we get a swap complete for the swap unbinding it", because
losing that race means "the display gets IOVA faults and the DCP crashes".
Their mechanism tags the displaced framebuffer with `dcp->last_swap_id` — the
id of the most recently *completed* swap, written only by the swap-complete
handler (`iomfb_template.c:124`) — and frees it once that tag no longer equals
`last_swap_id` (`iomfb_template.c:741-751`, `:1148-1158`).

`drivers/AppleDisplay/AppleDisplaySwapCore.c` keeps the rule and changes the
mechanism: Asahi compares swap ids for *inequality*, which silently fails if an
id ever recurs, and nothing in either source promises the ids DCP hands out
through A407 are monotonic or unique. A monotonic **completion generation**
counter expresses the same intent — "at least one swap has completed since
this surface was displaced" — and cannot alias.

An **abandoned** swap retires nothing: it never reached the panel, so it
displaced nothing.

Where no completion source exists at all (the iboot fallback, or DCP takeover
disabled), the older rule stands: a surface is only provably retired after an
adapter power-off plus RTKit quiesce barrier.

### 4.6 The phase model, and why it is not exported

Any periodic signal has to be manufactured from one-shot completions.
`AppleDisplaySwapCore` implements and host-tests that, with its failure modes
named rather than papered over:

- **Jitter** — corrections are filtered (error ⁄ 8, clamped to ± frame/8) so
  0.5–2.5 ms of callback slack does not become the timebase's jitter.
- **Discontinuity** — cannot be detected from the size of the phase error.
  Rounding to the nearest frame boundary bounds that error at half a frame by
  construction, so a whole-frame slip is arithmetically identical to no slip.
  Only a backwards measurement, a gap longer than the stale window, or an
  explicit caller reset (modeset, resume, power cycle) reveals one.
- **Drift with nothing in flight** — after four frames without a completion
  the phase is reported STALE. Predictions continue, because a caller driving
  a timer needs a number; STALE says the number is extrapolation, not
  evidence. This is the honest form of Asahi's `mdelay(5)`.
- **Double-reporting** — a late completion landing just after a timer expiry
  would report two vblanks in one frame; reports closer than ¾ of a frame are
  coalesced and counted.
- **Submitting too late** — the last quarter of a frame is reported as
  Asahi's penalty window so a caller can defer instead of losing a frame.

None of this is exposed across the driver boundary. The render side asked for
no periodic signal and no scanline, and it is right to: importing display
jitter into GPU scheduling buys nothing.

## 5. Staged plan

**Rung (a) — inherited framebuffer takeover.** §3. Code complete; 0.3.8 was
hardware-run and failed with problem 43, 0.3.9 addresses the measured cause.
On 2026-08-06 the 0.4.0.0 package (0.3.9's gate plus present completion)
installed on the live guest and `ACPI\NTAS0070\0` reported `Started`,
problem-free, before being rolled back — a concurrent panel blackout was
measured to be an `AppleBcmWifi.sys+0x11e30` guest exception on a
wireless-enabled boot, not this driver (see the driver README's deployment
record). `Started` without the telemetry record read is not proof of
takeover, so rung (a) remains **not hardware-proven**; the pending step is a
redeploy plus `tools/decode-apple-display-start-telemetry.py`.

**Rung (b) — DCP-driven modesetting and swaps.** Opt-in, gated on the
per-device software key DWORD `Parameters\EnableDcpTakeover=1`; the packaged
default sends no DCP messages at all. The bounded sequence is: map the ASC
mailbox → wake RTKit → start AFK endpoint `0x23` → discover `disp0-service` →
power the panel → select the 120 Hz timing → start dcpep endpoint `0x37` →
`A407 swap_start` → `A408 swap_submit_dcp` → publish the retained surface. If
dcpep is unavailable it falls back to the legacy 60 Hz iBoot surface path
rather than failing the whole takeover.

The 120 Hz workaround is not an iBoot timing flag: DCP accepts the 120 Hz
timing only when the three timestamp fields in the A408 record are non-zero,
and Asahi notes the actual value does not matter
(`iomfb_template.c:1394-1401`, "Fake timstamps to get 120hz refresh rate").

**Rung (c) — present completion.** Requires the dcpep runtime to service
DCP-initiated callbacks, which it now does, plus the D589/D592 decoders and
the retirement model of §4.5. Compiles and is host-tested; not hardware-proven.

**Rung (d) — interrupt-driven delivery.** §7. Blocked on resources, not code.

### 5.1 A prerequisite that was missing until now

Until this revision the dcpep runtime treated *any* inbound dcpep message that
was not its own ACK as a protocol error. DCP interleaves its own callbacks
with the AP's outstanding calls on endpoint `0x37` — Asahi dispatches both
from the same RTKit thread (`iomfb.c:330-344`) — so any A407/A408 that
provoked a callback would have failed, and D589 *is* one of those callbacks.
The runtime now services them inline: locate the frame, zero the reply region,
offer it to the consumer, acknowledge on the context it arrived on.

One deliberate divergence from Asahi: an unrecognised callback is still
acknowledged, with a zeroed reply. Asahi warns and returns without
acknowledging (`iomfb.c:271-274`), which a bounded synchronous caller cannot
survive — the outstanding call would simply time out. Zero is the
conservative answer (it reads as false/0, so DCP abandons whatever it asked
for rather than proceeding on a value this driver never supplied) and every
decline is counted with the first declined tag recorded.

## 6. Effort estimates

Honest, and deliberately not optimistic.

| Work | State | What is left |
|---|---|---|
| Rung (a) | Code complete, 0.3.9 unproven | One hardware run; the failure signatures are in §8 |
| dcpep callback dispatch | Host-tested | Nothing offline |
| D589/D592 decode | Host-tested for the fields both sources agree on | The payload conflict in §9.2 needs one live trace |
| Retirement/phase policy | Host-tested | Wiring into the v3 interface, which needs task #10's agreement |
| v3 interface | Drafted | Agreement, then implementation in `AppleDisplay.c` |
| Interrupt delivery | Designed | ACPI must grant the IRQs (§7); then an ISR/DPC and a real hardware run |
| External displays (`dptx-port`) | Codec only | Everything above the codec |

The single largest unknown is not effort but evidence: nearly everything in
rung (b) is UPSTREAM rather than MEASURED, and the one hardware run so far
ended at a DART TCR gate before any DCP message was sent.

## 7. The mailbox interrupt path

Everything today is **polling**: `AppleDisplayRtkitPlatform` drains the
mailbox in bounded loops at PASSIVE_LEVEL, and
`AppleDisplayDcpResourceCore` reports `polling_only` whenever the adapter is
handed zero interrupts.

To deliver D589 at interrupt latency:

1. The ACPI adapter must be granted the exact set `{911, 932, 933, 934, 935}`.
   The resource core already validates that set all-or-none and sets
   `interrupts_ready`; partial or unexpected routing is rejected rather than
   half-used.
2. `DxgkDdiInterruptRoutine` claims the `recv-not-empty` line (**935**) and
   queues a DPC. 932/933/934 are the send-side and empty-side lines; a driver
   that only consumes inbound messages does not need them, but they are
   validated so that a partial grant is visibly a partial grant.
3. The DPC drains the mailbox, decodes the 64-bit dcpep Msg word, builds the
   callback plan (`asi_dcpep_cb_plan_build`), dispatches tag `D589`/`D592`,
   and acknowledges.
4. Completion is then delivered to the render side at DISPATCH_LEVEL. The v3
   interface contract is written for DISPATCH_LEVEL from the start precisely
   so this change needs no interface version bump.

**What gates it.** The SSDT publishes the five lines, but behind
`NTASI_ENABLE_DISPLAY_INTERRUPTS`, which is **off by default**. Off means
preprocessor-excluded: the emitted AML is byte-identical to the firmware
shipping today (verified — both compile to the same 649-byte AML; with the
gate on it is 674 bytes and carries the five vectors).

The gate is off because publishing a resource is a promise PnP must keep. If
any one of the five lines cannot be routed, `NTAS0070` does not start **at
all** — and that would cost the working rung-(a) path, whose entire design
rule is that every failure leaves BasicDisplay owning the panel. Without
interrupts the driver selects bounded polling and still works. `MCA.asl`
documents the same hazard for its own five lines.

`DxgkDdiInterruptRoutine` therefore returns FALSE today — it claims nothing —
and `interrupts_ready` is only reachable on a boot built with the gate on.

**Cannot be proven offline:** that GSIV 935 is the line the AIC actually
raises for an inbound DCP message; that a level-triggered AIC line routed to a
display-only miniport is delivered at all under this HAL; that draining the
mailbox at DISPATCH_LEVEL is safe against the RTKit runtime's current
assumption of PASSIVE_LEVEL. All three need hardware.

## 8. Hardware run plan, and success/failure signatures

Preconditions: no `ROOT\BasicDisplay` device present; package installed and
started; `Parameters\EnableDcpTakeover` **absent or 0** for a rung-(a) run.

**How to read the evidence, given the diagnostics tool is missing (§9.1).**
Two paths survive without it:

- **Durable, and the one to rely on.** `StartDevice` writes a fixed-width
  `REG_BINARY` record named `AppleDisplayStartTelemetryV1` under the PnP
  device key (`AppleDisplayStartTelemetry.h`). It survives a failed start and
  a reboot, which matters because a failing display driver is exactly the case
  where nothing interactive is available. Every stage, status, and
  retained-discovery result needed for §8.1 is in it, and it can be read with
  `reg query` or offline from the hive.
- **Live.** The versioned `JDSP` snapshot carries the rung-(b) and
  present-completion counters §8.2 needs, but it is reachable only through the
  `D3DKMT_ESCAPE_DRIVERPRIVATE` operation or a kernel debugger until a reader
  exists. Anyone building that reader should target
  `struct apple_display_debug_snapshot` version 3.

### 8.1 Rung (a)

| Outcome | Signature |
|---|---|
| Success | Device starts; monitor remains `DISPLAY\APP1414`; desktop stays at 3024×1964; the start telemetry record reports stage `COMPLETE` and a non-zero scanout DVA |
| POST ownership refused | Start telemetry records the `DxgkCbAcquirePostDisplayOwnership` stage with a failure status; driver fails closed, BasicDisplay keeps the panel |
| Retained-DART rejection | Telemetry records the TCR values seen. `0x601`/`0x205` are now accepted; any *other* value is the new evidence |
| Ambiguous framebuffer | Telemetry records zero or multiple candidate runs; fails closed. This is the case to distinguish from a genuine mapping bug |
| Problem 43 | The 0.3.8 signature. If it recurs with the TCR gate passing, the cause is elsewhere and the telemetry stage says where |

### 8.2 Rung (b), with `EnableDcpTakeover=1`

Read the boot stage from the telemetry snapshot; it is a monotonic enum
(`APPLE_DISPLAY_DCP_BOOT_*`) and the value it stops at names the failure:

| Stops at | Meaning |
|---|---|
| `RTKIT` | Mailbox wake/HELLO/EPMAP failed — the coprocessor is not talking |
| `AFK_START`/`AFK_HANDSHAKE` | Endpoint `0x23` ring setup failed |
| `SERVICE` | `disp0-service` not announced — eclass/sub-type assumptions wrong |
| `POWER` | Panel power failed, or the host rejected the successful
  write-only EPIC reply.  `SET_POWER` canonically returns `retcode=0` with
  `rxlen=0`; no iBoot response header is required. |
| `HPD` | Hotplug poll failed.  The iBoot rx header's `len` is the total
  message length (header plus body), and must equal the EPIC `rxlen`. |
| `TIMING`/`COLOR`/`SET_MODE` | Mode enumeration or selection failed; compare the reported timing count against the J414s expectation |
| `SET_SURFACE` | Modeset succeeded, publishing the surface did not |
| `READY` | Bring-up complete |

For rung (c) the additional evidence to capture is in the dcpep runtime
counters: `callbacks_seen`, `callbacks_declined`, and `last_declined_tag`. A
run where `callbacks_seen` is zero means DCP never called back and the
completion path is untested regardless of what else succeeded. A run where
`callbacks_declined` climbs names the first tag this driver does not model —
that tag is the next piece of work.

**The single most valuable datum a hardware run can produce for this document**
is the observed `in_len` of a D589 callback. It resolves §9.2 outright.

### 8.3 The interrupt experiment: one boot, designed to answer cleanly

Parked until there is a window. Written down now so the boot is spent once.

#### The hazard, which is the opposite way round from the obvious one

**Failing to route the lines is safe. Succeeding is what can kill the machine.**

If PnP cannot satisfy the five descriptors, `NTAS0070` simply does not start
and BasicDisplay keeps the desktop — exactly what the 0.3.8 run showed when
the driver failed for an unrelated reason. Nothing is lost but the experiment.

The dangerous case is a *successful* route into an ISR that does not drain.
The `recv-not-empty` line is **level triggered** and is silenced only by
emptying the I2A FIFO — there is no write-one-to-clear status bit
(`AppleAscCore.c`, `ntasi_asc_receive`). The previous
`DxgkDdiInterruptRoutine` returned FALSE unconditionally, so one inbound DCP
message would have asserted the line forever and the HAL would have re-entered
the ISR at DIRQL until the machine was power-cycled.

That is now fixed and is a **precondition for running the experiment at all**:
`AppleDisplayIsrCore` enforces that the ISR never claims the interrupt without
having taken at least one message off the FIFO, drains at most
`ASI_DISP_ISR_DRAIN_BUDGET` per invocation so it cannot sit at DIRQL, and
hands messages to the DPC through a single-producer/single-consumer ring that
drops-newest and counts rather than blocking or overwriting. **Do not run this
experiment against a driver older than that change.**

#### Preconditions

1. Firmware built with `NTASI_ENABLE_DISPLAY_INTERRUPTS=1`.
2. `AppleDisplay` at or after the safe-ISR revision.
3. `Parameters\EnableDcpTakeover=1` — without DCP traffic the mailbox is
   silent and the boot proves nothing.
4. `ROOT\BasicDisplay` present. It is the safety net, and it is what makes a
   routing failure survivable.

#### What to read afterwards

All from the `JDSP` snapshot (version 4) unless noted.

| Field | Reading |
|---|---|
| device did not start | One or more of the five lines is unroutable. The experiment ends here, and that is a complete answer. Read the start telemetry, which survives the failure |
| `isr_entries == 0` | The lines were accepted but never fired. Either AIC is not routing them to a display-only miniport, or DCP sent nothing — disambiguate with `swaps_submitted` |
| `isr_entries > 0` | **The headline result.** These AIC lines do reach a display-only miniport. No amount of offline work can establish this |
| `isr_messages > 0` | Inbound DCP data arrived *by interrupt*. This is the specific claim that GSIV 935 carries inbound mailbox traffic |
| `isr_entries_not_ours > 0` alone | Lines fire, but never with data pending — consistent with 932/933/934 (the send-side and empty-side lines) firing while 935 does not, or with the polling path winning the race |
| `isr_dropped > 0` | The DPC fell behind the ISR. Not a correctness failure, but it means the ring is undersized for real traffic |

#### The one thing this design cannot yet isolate

`DxgkDdiInterruptRoutine`'s `MessageNumber` identifies an MSI, not a line, so
with all five routed to one ISR **the hardware does not tell us which line
fired**. Attribution is by correlation: an entry that finds data pending is
consistent with 935; an entry that finds the FIFO empty is one of the other
four.

That correlation is weakened by a race worth stating plainly: the takeover
path still *polls* at PASSIVE_LEVEL, and a poll that drains the FIFO first
leaves the ISR finding it empty. So `isr_messages == 0` **does not by itself
disprove** that 935 is the inbound line — it may only mean polling won.

Turning that into a clean proof needs one more piece of driver work: a bounded
window in which the ISR is the *sole* consumer, with polling suspended. That
is not built yet, and pretending the current build answers the question
cleanly would waste the boot. What the current build answers cleanly is the
tier-1 question — *do these lines reach this driver at all* — which is the
larger unknown and the prerequisite for everything else.

## 9. Gaps

### 9.1 Artifacts cited by the READMEs that do not exist in this tree

Checked with `git log --all --diff-filter=A`: none of these has ever been
committed. Both READMEs have been corrected to stop citing them, but they are
listed here because several genuinely *should* exist and their absence is
itself a finding.

**CORRECTION.** An earlier revision of this document claimed the SSDT did not
exist and that "nothing grants the adapter its resources". That was wrong, and
the error is worth recording because of how it was made: the check was run
against *this* repository only, and the conclusion was stated as though it
covered the firmware. `DISP.asl` has existed in the Mu tree at
`Platform/MacBookProEarly2023Pkg/AcpiTables/DISP.asl` since 2026-07-29, is
listed in `DeviceAcpiTables.inf`, and is therefore built into the firmware.

The evidence was also already in hand and was not read correctly: the 0.3.8
run **failed with problem 43**, and a device that ACPI never publishes cannot
reach problem 43 — the code means Windows started a driver on an existing
devnode and the driver reported failure. Problem 43 was itself proof that
`NTAS0070` was published and bound at that time. Both Mu's `NTAS0070` publisher
(`mu#149`) and Glass's standalone `AppleDisplay.sys` (`#310`/`#311`) and
provenance `DISP.asl` copy have since been retired in favor of unified
`AppleAgxWddm.sys` linking `common/display/` and `common/dcp/`.

| Path | Cited for | Status |
|---|---|---|
| `integration/hardware/m2-pro/project-mu/DISP.asl` | The legacy SSDT binding `ACPI\NTAS0070` | **Retired.** Standalone `ACPI\NTAS0070` was retired in Glass `#310`/`#311` and Mu `#149`, and the unreferenced provenance copy `integration/hardware/m2-pro/display/DISP.asl` was subsequently removed. |
| `integration/hardware/m2-pro/display/0001-mu-simplefbdxe-synthesized-edid.patch` | Provenance of the 128 EDID bytes `AppleDisplayEdidCore` reproduces | **Missing.** The EDID bytes are pinned by a host test, so the driver is not at risk, but the provenance claim currently rests on nothing in-tree |
| `tools/prepare-j414s-display-mu.py` | Installing the SSDT into a Mu tree | Missing; follows from the SSDT |
| `tools/build-apple-display-diagnostics-macos.sh` | Building `AppleDisplayDump.exe` | Missing. The telemetry snapshot the run plan in §8 depends on has no reader |

### 9.2 The D589 payload layout is genuinely unresolved

m1n1 and Asahi disagree, and neither is a capture of J414s V13.5 firmware.

- m1n1, applying the `V13_5` gate (`ipc.py:426-430`, `:860`):
  `swap_id` u32 · `unkBool` u8 · `swap_data` `InPtr(Bytes(0x12))` · `swap_info`
  `0x6c4 + 0x10` · `unkUint` u32 · one pointer null marker = **0x6F0 bytes**.
- Asahi, on its `>= 13.2` branch (`iomfb_template.h:117-127`):
  `u32 swap_id` · `u8 unkbool` · `u64 swap_data` · `u8 swap_info[0x6c5]` ·
  `u32 unkint` · `u8 swap_info_null` = **0x6D7 bytes**.

They agree on exactly two things, and those two are all the present-completion
path needs: `swap_id` is a little-endian u32 at offset 0, and `unk_bool` is a
byte at offset 4. The codec decodes those unconditionally, classifies the
observed length against both candidates, and leaves the rest opaque. Both
totals are `_Static_assert`ed from their component sizes so a correction to
any component fails the build rather than silently accepting a stale total.

D592, by contrast, has no conflict: both sources agree the whole argument is
one little-endian u32.

### 9.3 Other UNKNOWNs

- Whether dxgkrnl grants `DxgkCbAcquirePostDisplayOwnership` to an
  ACPI-enumerated adapter that is not `ROOT\BasicDisplay` on this kernel. The
  0.3.8 run did not get far enough to answer it.
- Whether the A408 record this project packs is accepted by J414s firmware at
  all. It is host-tested against m1n1's V13.5 field order and has never been
  sent to hardware.
- Everything in `drivers/AppleDcp`'s README under "UNKNOWN" for T6050, which
  is a different machine and not this target.
