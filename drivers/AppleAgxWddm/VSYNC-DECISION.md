<!-- SPDX-License-Identifier: MIT -->
# VSync and present completion — architecture decision

> [!NOTE]
> **Historical architecture decision (superseded by PR #310 / PR #311).** The
> standalone `AppleDisplay.sys` KMDOD split defended below was later
> overturned: `AppleDisplay.sys` (`ACPI\NTAS0070`) is retired, and its display
> and DCP libraries (`common/display/` and `common/dcp/`) are linked directly
> into `AppleAgxWddm.sys` (`DriverVer 0.1.999.0`, WDDM 2.4 `0x9006` / opt-in
> 2.5 `0xA00B`, `AgxwStartMode=2`), which owns VidPN, flips, MPO3, and VSync
> directly. **§6 (no hardware VBlank IRQ on DCP — AP has no scanline counter
> or display VBlank IRQ line) remains accurate**; DCP mailbox reception is now
> IRQ-driven (`AppleDisplayDirectInterruptRoutine` in
> `common/display/AppleDisplayDirectSessionPlatform.c`). See
> [`README.md`](README.md) and [`common/display/README.md`](../../common/display/README.md).

**Owner:** task #10 (AppleAgxWddm). **Downstream:** task #12 (AppleDisplay/AppleDcp), task #9 (D3D11 UMD), task #11 (Honeykrisp winsys).

**Status: DECIDED, both halves.** The WDDM half is MEASURED against the pinned
WDK; the hardware half is MEASURED against the Asahi DCP driver and our own
`AppleDcp`/`AppleDisplay` trees.

---

## 0. The decision

> **The split stands. No reversal.**
>
> `AppleDisplay` (display-only, owns the VidPN) delivers VSync and present
> completion. `AppleAgxWddm` (render-only, zero video-present sources) delivers
> neither and does not need to.

Two findings, and the second is the one that actually settles it.

**1. A KMDOD can do hardware VSync.** Not a workaround — an explicitly supported
WDDM configuration with dedicated interrupt types (`DXGK_INTERRUPT_DISPLAYONLY_VSYNC`,
`DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS`) and a `DxgkDdiControlInterrupt`
slot in `KMDDOD_INITIALIZATION_DATA` whose header comment reads *"New DDI for HW
VSync."* §1.

**2. There is no VBlank interrupt on this hardware — for anyone.** The AP has no
display scanout engine, no scanline counter, and no display IRQ line. The entire
display complex has five interrupts: one DART fault and four ASC mailbox. Asahi
does not have vblank either; it never calls `drm_vblank_init()` and fakes the
whole DRM contract on top of a firmware swap-complete callback. §6.

> **So the VSync limitation is a hardware and firmware property, not a WDDM
> architecture property. A full display+render miniport would hit exactly the
> same wall. No restructuring fixes it, so none should be undertaken for it.**

That is a cleaner answer than either option that was on the table, and it means
the reversal I was asked to consider would have cost two drivers' worth of
disruption and bought nothing.

**What does *not* follow**, and is the part worth reading: VSync *notification*,
tear-free *presentation*, and *present completion* are three different problems
with three different answers. Present completion is genuinely available and
should be built first (§6.4a). Tear-free is reachable without reversal (§3).
Free-running VSync must be synthesized and labelled as such (§6.4b).

---

## 1. Can a display-only + render-only pair deliver VSync at all? — **Yes**

Three MEASURED facts from WDK 26100.6584, and they settle it.

**(a) `KMDDOD_INITIALIZATION_DATA` carries the VSync DDI, and the header says so
in as many words.** `km/dispmprt.h`:

```c
    //
    // New DDI for HW VSync.
    //
    PDXGKDDI_CONTROLINTERRUPT               DxgkDdiControlInterrupt;
```

That comment is Microsoft's, in the display-only initialization structure. The
same struct also carries `PDXGKDDI_GETSCANLINE DxgkDdiGetScanLine`.

**(b) There are interrupt types that exist *only* for display-only drivers.**
`shared/d3dkmddi.h`, `DXGK_INTERRUPT_TYPE`:

```c
    DXGK_INTERRUPT_CRTC_VSYNC                   = 3,
    ...
    DXGK_INTERRUPT_DISPLAYONLY_VSYNC            = 5,
    DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS = 6,
```

Both added at `DXGKDDI_INTERFACE_VERSION_WIN8` — the version that introduced
KMDOD. They were designed together. A display-only driver was never expected to
be VSync-less.

**(c) The payloads are trivial.** `DXGKARGCB_NOTIFY_INTERRUPT_DATA`:

```c
        struct {
            D3DDDI_VIDEO_PRESENT_TARGET_ID VidPnTargetId;  // in: VidPnTarget id (where vsync occurs).
        } DisplayOnlyVsync;

typedef struct _DXGKARGCB_PRESENT_DISPLAYONLY_PROGRESS {
    D3DDDI_VIDEO_PRESENT_SOURCE_ID        VidPnSourceId;
    DXGK_PRESENT_DISPLAY_ONLY_PROGRESS_ID ProgressId;
} DXGKARGCB_PRESENT_DISPLAYONLY_PROGRESS;
```

A VSync notification is **one target id**. Nothing about it requires render
capability, a GPU VA space, or a command queue.

### Why the render adapter needs nothing

The consumer APIs are all output-scoped, and outputs belong to the adapter that
owns the VidPN:

- `IDXGIOutput::WaitForVBlank` — an output method. Our only output is
  `AppleDisplay`'s.
- `D3DKMTWaitForVerticalBlankEvent` — takes `{hAdapter, VidPnSourceId}`. An
  application obtains both from the output it is presenting to.
- `IDXGISwapChain::Present(1, 0)` — the runtime resolves this to the output's
  adapter.

A render-only adapter reporting zero sources is never asked for VBlank, and
answering would be wrong if it were. **This is the same shape as every hybrid
laptop**, where the iGPU owns the panel and the dGPU renders — with one real
difference, §3.

---

## 2. So no reversal — but be precise about what was actually at risk

The concern was that I had chosen the split "when nobody needed VBlank". Worth
saying plainly: the split is not *neutral* on VSync, it is **better** than the
alternative, for a reason that has nothing to do with VSync.

The VBlank edge on this hardware comes from the display controller, which
`AppleDisplay` already owns and talks to. Putting VSync in `AppleAgxWddm` would
mean the *render* driver reaching into the *display* driver's RTKit endpoint to
learn about the panel — inverting the dependency that
`AppleDisplayGpuInterface.h:28-34` deliberately established. The split puts the
VSync source and the VSync notifier in the same driver. That is the correct
factoring independent of WDDM's rules.

**What I got wrong in the original write-up** is narrower and worth correcting:
`CONTRACT.md §12` and `README.md §4` said the v2 interface's lack of VSync was a
Stage 4 problem. It is not a *problem*; it is an **unimplemented feature in a
driver that has the DDI slot for it**. The header comment on
`apple_display_gpu_interface_v2` — *"Version 2 deliberately exposes neither a
display-complete fence nor VSync"* — describes a private interface, not a WDDM
limitation. Those are different ceilings and I conflated them.

---

## 3. The real ceiling: a KMDOD cannot flip

This is the finding that matters, and it is not the one the question anticipated.

MEASURED: `KMDDOD_INITIALIZATION_DATA` has **no `DxgkDdiSetVidPnSourceAddress`**.
Its entire present surface is:

```c
    PDXGKDDI_PRESENTDISPLAYONLY             DxgkDdiPresentDisplayOnly;
```

`DxgkDdiPresentDisplayOnly` is a **CPU blit into the primary**. A KMDOD has no
DDI by which the OS can hand it a new scanout address. So:

| Capability | Split (KMDOD + render) | Full display+render miniport |
| --- | --- | --- |
| VBlank notification to apps/DWM | **Yes** | Yes |
| Present-progress completion | **Yes** | Yes |
| `WaitForVBlank`, `Present(1,0)` pacing | **Yes** | Yes |
| OS-visible flip (`SetVidPnSourceAddress`) | **No** | Yes |
| Zero-copy scanout of a rendered surface | **No** (one full-frame copy) | Yes |
| Multi-plane overlay / hardware cursor plane | **No** | Yes |

The per-frame cost of the copy, on this panel: 3024 × 1964 × 4 B ≈ **23.8 MB**,
so ≈ **1.4 GB/s at 60 Hz**. That is a small fraction of M2 Pro memory bandwidth
but it is a real core's worth of memcpy and it adds a frame of latency.

### But tear-free is still reachable without reversing anything

The important nuance: **`AppleDisplay` can flip privately even though WDDM
cannot ask it to.** `AppleDisplayGpuInterface.h:96-129` already specifies
`map_scanout` / `present_scanout` / `unmap_scanout`, where `present_scanout`
submits a DCP `SET_SURFACE`. So:

```
DWM composes  ->  DxgkDdiPresentDisplayOnly copies into AppleDisplay's BACK buffer
              ->  AppleDisplay calls its own present_scanout (DCP SET_SURFACE) to flip
              ->  swap-complete  ->  DxgkCbNotifyInterrupt(DISPLAYONLY_PRESENT_PROGRESS)
              ->  vblank edge    ->  DxgkCbNotifyInterrupt(DISPLAYONLY_VSYNC)
```

That is **tear-free, vblank-paced presentation with one copy, inside the
existing architecture**. The copy is the only thing a full miniport would
remove. Internal double-buffering is invisible to dxgkrnl, which is precisely
why it is available to a KMDOD.

**Recommendation: build that, and treat the copy as a known, measured cost
rather than a reason to restructure two drivers.** Revisit only if the copy is
measured to be the actual bottleneck — which cannot be known until something
renders.

---

## 4. If we ever *do* need flips — which reversal, and what it costs

Recording this now so the decision is pre-argued rather than made under pressure.

**If flips become necessary, `AppleDisplay` becomes a full miniport. Not
`AppleAgxWddm` absorbing the panel.**

- **Cost of converting `AppleDisplay`:** entry point changes from
  `DxgkInitializeDisplayOnlyDriver` to `DxgkInitialize`; every DDI signature
  changes; it must then answer the render half of `DXGK_DRIVERCAPS`. Its
  existing VidPN, EDID, DCP and DART logic — the hard, hardware-specific part —
  ports across essentially unchanged, because those DDIs are shared between the
  two initialization structures. **The panel logic survives the conversion.**
- **Cost of `AppleAgxWddm` absorbing the panel:** it would have to acquire POST
  display ownership, implement the whole VidPN surface, and take over DCP and
  the display DART — i.e. reimplement `AppleDisplay` inside the render driver,
  while `AppleDisplay`'s fail-closed fallback to BasicDisplay
  (`AppleDisplay/README.md:33-35`) is lost. Every render bug then lands in front
  of the only working display.

The asymmetry is decisive: **converting the display driver preserves the
hardware work and the fail-closed property; absorbing the panel destroys both.**
That remains true regardless of how the VSync question resolves.

---

## 5. What present completion actually requires, end to end

The panel today is an **inherited framebuffer** — m1n1 programmed it, DCP is
scanning out one fixed buffer, and nothing flips. So "present completion" needs
four things, of which only the first two are WDDM's business:

1. **A vblank edge.** Source is hardware; see §6. Delivered as
   `DXGK_INTERRUPT_DISPLAYONLY_VSYNC`. Must be gated by
   `DxgkDdiControlInterrupt` so it is not free-running when nobody is waiting.
2. **A present-progress signal.** `DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS`
   with the `ProgressId` of the completed present. Requires `PresentDisplayOnly`
   to become **asynchronous** — today's synchronous blit has no progress to
   report.
3. **A second buffer.** There is exactly one framebuffer now. Tear-free anything
   requires at least two, allocated and DART-mapped by `AppleDisplay`, which the
   v2 `map_scanout` contract already describes (linear, `stride = width*4`,
   16 KiB-aligned pages).
4. **A swap-complete callback from DCP.** `present_scanout` today returns when
   DCP *accepts* `SET_SURFACE`, which the header is explicit is **not**
   completion. Without a real completion callback, item 2 has nothing truthful
   to signal, and faking it would produce exactly the class of bug — a wait that
   returns early — that is worst to find late.

**Item 4 is the critical path, and it is task #12's.** Items 1–3 are
straightforward once it exists.

---

## 6. Where the VBlank edge comes from — **ANSWERED, and it is not what anyone hoped**

> **There is no VBlank interrupt on this hardware. Not for a KMDOD, not for a
> full miniport, not for anyone. The AP has no display scanout engine, no
> scanline counter, and no display IRQ line.**

This is now MEASURED on both sides, and it is the single most important fact in
this document.

### 6.1 The interrupt inventory is exhaustive and short

MEASURED, `common/display/AppleDisplayDcpResourceCore.h` *(moved from retired
`drivers/AppleDisplay/AppleDisplayDcpResourceCore.h` in PR #310)* — the
*entire* display complex has five interrupts:

```c
#define ASI_DISP_DCP_INTERRUPT_COUNT 5u
#define ASI_DISP_DCP_DART_IRQ      911u
#define ASI_DISP_DCP_MAILBOX_IRQ0  932u
#define ASI_DISP_DCP_MAILBOX_IRQ1  933u
#define ASI_DISP_DCP_MAILBOX_IRQ2  934u
#define ASI_DISP_DCP_MAILBOX_IRQ3  935u
```

One DART fault line and four ASC mailbox lines. There is no sixth. Corroborated
on the Linux side: the only `request_irq` in the whole Asahi apple DRM driver is
an HDMI hot-plug-detect GPIO (`dcp.c:1207-1224`).

### 6.2 Asahi does not have vblank either — it fakes the entire contract

MEASURED across `linux-asahi/drivers/gpu/drm/apple/`:

- `enable_vblank`, `disable_vblank`, `drm_crtc_handle_vblank`,
  `drm_vblank_init`, `get_scanout_position`, `drm_calc_vbltimestamp` —
  **zero hits, all of them.** `apple_crtc_funcs` (`apple_drv.c:213-224`) has no
  `.enable_vblank`. DRM's vblank subsystem is never initialised, so
  `DRM_IOCTL_WAIT_VBLANK` cannot work on Linux either.
- The only per-frame edge is **IOMFB endpoint `0x37`, callback ID `589`**,
  `swap_complete` (`dcp-internal.h:36-47`, `iomfb_v13_3.c:38-100`), delivered
  asynchronously over the RTKit mailbox.
- The reported flip timestamp is a **heuristic guess**. `dcp.c:91-127`:
  `seq = 0` is hardcoded — there is no frame counter — and the timestamp is
  `now` minus an ad-hoc 0–1000 µs fudge, under a comment admitting *"unknown
  slack between page flip and arrival of the swap_complete callback. Minimal
  observed duration on DCP with HDMI output was around 2.3 ms."*
- Because a completion **never arrives if no swap was submitted**, Asahi carries
  a workqueue that manufactures a fake vblank after a fixed `mdelay(5)`
  (`dcp.c:208-220`), fired from four separate sites, with the comment *"HACK:
  issue a delayed vblank event to avoid timeouts in
  `drm_atomic_helper_wait_for_vblanks()`."*

### 6.3 What this does — and does not — change

**It does not change the architecture decision. It strengthens it.**

The reasoning is short: a full display+render miniport would source VSync from
`DXGK_INTERRUPT_CRTC_VSYNC` instead of `DXGK_INTERRUPT_DISPLAYONLY_VSYNC`, and
it would have **exactly the same problem**, because the missing thing is a
hardware signal that does not exist on the AP at all. §4's conversion buys flips
and overlays; it buys **nothing whatsoever** for VSync.

> **The VSync limitation on this platform is a hardware and firmware property,
> not a WDDM-architecture property. No restructuring of our drivers can fix it,
> so no restructuring should be undertaken for it.**

That is the answer to the question I was asked, and it is a cleaner answer than
either option on the table.

### 6.4 What can honestly be built

Two signals, and they are of very different quality. Keeping them distinct is
the whole game:

**(a) Present completion — REAL.** Callback 589 is a genuine firmware
completion for a submitted swap. `DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS`
can be signalled truthfully from it. This is worth building and it is worth
building first: it is what makes a present pipeline correct, and it needs no
approximation.

**(b) VSync — SYNTHESIZED, and it must be labelled as such.** A free-running
refresh edge does not exist. The only honest construction is a timer at the
exact rational refresh rate — which `AppleDisplay.c:1029-1030` already computes
as `VSyncFreq = PixelHz / (Htotal * Vtotal)`, an exact rational, not a
guess — **phase-disciplined by each callback-589 arrival**, free-running in
between.

Its error characteristics, stated rather than hidden:
- Phase error bounded by the swap-complete slack, which Asahi measured at
  ≈2.3 ms and could not account for.
- Frequency is exact (derived from the mode timing), so drift between
  disciplining events is bounded by clock accuracy, not by the fudge.
- On a fully static screen it is pure open-loop timer.

**Do not derive the VSync count from `swap_id`.** It is monotonic per *submitted
swap*, not per *elapsed refresh*; the two diverge precisely when nothing is
being presented, which is exactly when `WaitForVBlank` matters most.

**(c) `DxgkDdiGetScanLine` stays NULL.** There is no scanline counter on the AP
and Asahi has none either. `AppleDisplay.c:2975-2976` already NULLs it
deliberately, with a comment saying so. That was correct and should not change:
fabricating a scanout position would be inventing data.

### 6.5 The prerequisite nobody has built yet

**`AppleDcp` cannot currently receive callback 589 at all**, and this is the
real work item.

MEASURED: `AppleDcpDcpepRuntimeCore.c:135-147` is a **synchronous polling** loop
that treats any non-ACK message as `ERR_PROTOCOL` and bails. There is no ISR, no
DPC, no async dispatch. Only four dcpep methods are pinned
(`AppleDcpDcpepCore.c:620-625`: `A000`, `D000`, `A407`, `A408`) and **`D589` is
not among them**.

The decode half already exists — `asi_dcpep_cb_parse()`
(`AppleDcpDcpepCore.c:343`) and the `ASI_DCPEP_RX_CB` / `RX_OOBCB` routes are
implemented and host-tested. What is missing is the delivery half:

> mailbox IRQ (932–935) → ISR → DPC → CB-channel parse → dispatch 589 → ack

That path is the gate on everything in §6.4, and it is **task #12's**. Note the
wrinkle already documented in `AppleDcp/README.md:44-54`: an unsolicited
`OOBCMD` callback is read from the **`OOBCB`** buffer, not the one `OOBCMD`'s
own `channel_base` implies. That is exactly the kind of detail that costs a day
if rediscovered.

### 6.6 The failure modes to design for up front

Asahi papers over "no swap submitted → no completion → hang" in **seven**
distinct places (four `schedule_work(&dcp->vblank_wq)` sites plus three direct
failure paths at `iomfb_template.c:737,1143,1179`). Every one of them will
recur here, because they are properties of the firmware protocol, not of Linux.

Enumerate them from that list and handle them deliberately. A WDDM present that
never completes does not merely drop a frame — it stalls the DWM present queue
and then TDRs.

---

## 6.7 Task #12's two questions, answered

### Q1: Can a KMDOD report VSync at all, or must the VidPN owner be a full display miniport?

> **A KMDOD can. A full miniport is not required, and converting for this reason
> would buy nothing.**

MEASURED, three links in the chain, all in WDK 26100.6584:

1. **The DDI slot exists in the display-only struct.** `km/dispmprt.h`,
   `KMDDOD_INITIALIZATION_DATA`, with Microsoft's own comment:
   ```c
       //
       // New DDI for HW VSync.
       //
       PDXGKDDI_CONTROLINTERRUPT               DxgkDdiControlInterrupt;
   ```
   The same struct also carries `PDXGKDDI_INTERRUPT_ROUTINE DxgkDdiInterruptRoutine`
   and `PDXGKDDI_DPC_ROUTINE DxgkDdiDpcRoutine`.

2. **The callback is reachable.** `DXGKCB_NOTIFY_INTERRUPT DxgkCbNotifyInterrupt`
   and `DXGKCB_NOTIFY_DPC DxgkCbNotifyDpc` are members of `DXGKRNL_INTERFACE`
   (`dispmprt.h:2076-2077`), which is delivered as a parameter to
   `DXGKDDI_START_DEVICE` (`dispmprt.h:2228-2234`). `KMDDOD_INITIALIZATION_DATA`
   uses that **same `PDXGKDDI_START_DEVICE` typedef**, so a display-only driver
   receives the identical interface. Nothing is withheld.

3. **There are interrupt types made for exactly this.**
   `DXGK_INTERRUPT_DISPLAYONLY_VSYNC = 5` and
   `DXGK_INTERRUPT_DISPLAYONLY_PRESENT_PROGRESS = 6`, both introduced at
   `DXGKDDI_INTERFACE_VERSION_WIN8` — the version that introduced KMDOD. They
   were designed together.

**One correction to the framing, and it matters.** Task #12's note reasons about
`DXGK_INTERRUPT_CRTC_VSYNC`. A KMDOD should **not** use that one — it carries
`PhysicalAddress` and `PhysicalAdapterMask` fields that presuppose a scanout
address the OS handed us, which for a display-only driver is not the case.
`DXGK_INTERRUPT_DISPLAYONLY_VSYNC` takes **only** a `VidPnTargetId`:

```c
        struct {
            D3DDDI_VIDEO_PRESENT_TARGET_ID VidPnTargetId;
        } DisplayOnlyVsync;
```

That is a strictly easier contract, and it is the one to implement.

The "manufacture periodicity" conclusion is correct and unchanged — but it is
forced by the *hardware* (§6.2), not by the KMDOD choice. A full miniport would
manufacture exactly the same timer.

### Q2: What should the render engine do about a flip timestamp with 6–30% frame jitter?

> **Nothing. The render engine must not consume the flip timestamp for
> scheduling, and must not block on present completion.**

This is a deliberate refusal, not an omission. Three reasons:

1. **Importing display jitter into GPU scheduling would be a category error.**
   My monitored fences signal when *rendering* completes — a GPU event with its
   own timing. Flip completion is a *display* event arriving over a firmware
   mailbox with 0.5–2.5 ms of unaccountable slack. Correlating them would make
   GPU work appear to have variable latency it does not have, and would corrupt
   any future scheduling or frame-pacing heuristic that trusted the numbers.
2. **Nothing above me wants it.** DWM and DXGI do frame pacing, and they get
   their timing from the *display* adapter's VSync — not from the render
   adapter. There is no consumer on my side for a flip timestamp.
3. **A monitored fence carries no timing promise anyway.** Jitter in *when* a
   completion fence signals is not a correctness problem; it is what fences are
   for. The engine tolerates it by construction.

**What the render engine does need is not timing — it is buffer retirement.**
That is the one thing it genuinely cannot proceed without, and §6.8 specifies
it.

So my answer to "6–30% of a frame of jitter" is: **that is fine, because I will
treat completion as an ordering signal rather than a timing signal.** Use the
timestamp for telemetry and for disciplining the display-side timer (§6.4b),
where it is the best available input. Do not plumb it into the render path.

---

## 6.8 What I need in `AppleDisplayGpuInterface.h` v3

Answering the orchestrator's "you are the other party to that contract".

**Endorsing the v3-under-a-new-GUID approach.** v2 correctly advertises
`supports_present_completion = 0` and `supports_vsync = 0`
(`AppleDisplay.c:2452-2456`); extending it in place would violate Windows
interface versioning and, worse, would make a currently-honest interface lie.

**The single most valuable thing v3 can give me is retirement, not timing.**

Today, v2 item 4 says an active surface cannot be unmapped, and that *"restore
alone also cannot prove the old surface is retired: UnmapScanout remains busy
until a successful adapter D3 panel-power-off + RTKit quiesce barrier"*
(`AppleDisplayGpuInterface.h:113-118`). That is a direct consequence of having
no completion signal — and it makes double buffering impossible, because I can
never safely reuse the buffer that just left the screen without power-cycling
the panel. **Present completion is what unblocks §3's tear-free path.**

Requirements, in priority order:

1. **A retirement guarantee, stated explicitly.** When the callback fires for
   swap *N*, the surface that swap *N* replaced is no longer being scanned out,
   and its pages may be unmapped and reused. If the firmware cannot guarantee
   that, say so and I will keep an extra buffer of slack rather than discover it
   as corruption.
2. **`swap_id` correlation.** The `swap_id` from `A407 swap_start` /
   `dc_swap_complete_resp`, so I can match a completion to my submission.
   Monotonic per swap is fine — I will not use it as a frame counter (§6.4b).
3. **A registered callback, and its IRQL contract in writing.** I need to know
   whether it is invoked at `DISPATCH_LEVEL` (from your DPC) or `PASSIVE_LEVEL`,
   and whether it can reenter. I will signal a monitored fence from it, so
   `DISPATCH_LEVEL` is fine and preferable — but it must be stated, not
   inferred.
4. **A failure/abort notification.** §6.6: Asahi papers over "no completion will
   ever arrive" in seven places. I need an explicit *"swap N will never
   complete"* edge so I can fail the corresponding fence rather than hang. **A
   present that silently never completes stalls the DWM queue and then TDRs** —
   this is the requirement most likely to be omitted and most expensive to omit.
5. **The flip timestamp (QPC), marked advisory.** Useful for telemetry. Not
   load-bearing for me.
6. **A "no swap in flight" query or a documented timeout.** So I can distinguish
   "still pending" from "lost".

Explicitly **not** needed from v3: any VSync/periodic signal, any scanline
position, any frame counter. Those belong to the display side's WDDM reporting
(§6.4), not to the render/display private interface.

---

## 7. What this means for each downstream task

- **Task #12 (`AppleDisplay`/`AppleDcp`):** you own VSync. Concretely: implement
  `DxgkDdiControlInterrupt` (the slot exists in `KMDDOD_INITIALIZATION_DATA`;
  it is currently unpopulated), make `PresentDisplayOnly` asynchronous with a
  second buffer, flip via the existing v2 `present_scanout`, and notify
  `DISPLAYONLY_VSYNC` + `DISPLAYONLY_PRESENT_PROGRESS`. **You do not need to
  become a full miniport**, and §4 argues you should not until a measurement
  says otherwise.
- **Task #9 (UMD):** present goes through DXGI to the *display* adapter's
  output via cross-adapter resources. Do not build anything on the assumption
  that the render adapter has an output — it has none, permanently.
- **Task #11 (winsys):** unaffected. `VK_KHR_present_wait` and FIFO present mode
  will resolve through DXGI to the display adapter. No contract change.
- **Me (task #10):** unaffected. `AppleAgxWddm` reports zero video-present
  sources and implements no VidPN or interrupt-control DDI. That was the right
  call and it stays.

---

## 8. What would overturn this

1. **DWM or DXGI refuses to pace presents against a display-only adapter's
   VSync when the rendering happened on a different adapter.** This is the one
   real risk and it is not testable offline. It would force §4's conversion.
2. **DCP provides no periodic signal on a static screen and no scanline
   counter.** Then `WaitForVBlank` on an idle desktop can only be approximated
   by a timer, and how honestly that can be reported is a judgement we should
   make explicitly rather than paper over.
3. **The full-frame copy is measured to dominate.** Then §4, on evidence.

None of these are known today, and none of them change what to build next.
