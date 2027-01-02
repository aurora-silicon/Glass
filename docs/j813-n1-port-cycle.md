# J813 N1 port cycle: follow the measured Linux sequence

> [!NOTE]
> **Historical root-cause & failure-model record (landed and hardware-verified):**
> Both the Linux-matched port-cycle sequence (`CentauriPcieCore.c`) and the
> N1-09 link-down recovery path (`AppleCentauriBus.c`) documented below have
> landed and been hardware-verified on J813/J815 (`T8142`) and J714s (`T6050`)
> N1 Wi-Fi/Bluetooth bring-up, and extended for multi-SoC `T8152` (`j804`) in
> `AppleCentauriBus.c`. The notes below are preserved verbatim as the failure
> model and hardware evidence behind those changes.

`AppleCentauriBus` failed to start on J813 hardware (Windows N1-06 and N1-07):
Code 10, `0xC0000483` (`STATUS_DEVICE_HARDWARE_ERROR`). This note records why,
the failure model written before the change, and the offline evidence for it.

## Hardware evidence

- Aura hands off with the link up: native log `j813-n1: link up (0x9a001001),
  endpoint 106b:1900`, root buses `0x10100`, Control BAR `0x8000000c`, PERST
  released.
- N1-06 diagnostic restart stopped in `cen_pcie_init` at the endpoint identity
  read. Root port `0x100c106b`, link status `0x1011`, endpoint function 0 read
  `0xffffffff`, and the GPIO pad low nibble was `2`, so PERST was asserted. Only
  the bus driver's own drain writes that value. The earlier start therefore got
  past `cen_pcie_init`, ran the drain, and left the endpoint in reset.
- After a successful `cen_pcie_init`, the core init's `CEN_QUARANTINED` result
  is the remaining path to `0xC0000483`. The first drain
  (`Quiet(-1)` → `cen_pcie_cycle` → `clamp`) produces that result when a wait
  fails.
- Aura's `n1_hold` performs the same drain as `clamp`. In N1-02 and N1-03 it
  failed about 53 ms after it started ("cannot prove PERST/link drain"). The
  first wait after PERST is `PORT+0x804` bit 2 with a 50 ms timeout. It is the
  only failing condition that fits that time.
- The Linux reference `centauri_j813_port_cycle` (`78828af3`) moved J813 N1 from
  ROM stage 4 to stage 1 on hardware: `PME ack=1 L2=1`, `endpoint=0x1901106b
  LTSSM=0x11`, `post-reset execution stage=0x1`. It ignores the result of ten
  waits: PME ack, L2, `0x804` bit 2, `0x820`, LTSSM `0x14`, `LINKSTS` bit 12,
  both `0xa8` idle waits, the lane-ready wait and `PORT_STATUS` RUN clear. It
  requires only the GPIO readback after asserting PERST, the PHY sleep
  handshakes (bits 2 and 3), `PORT_STATUS` RUN after release, LTSSM L0 and the
  endpoint identity. Before PME_Turn_Off it puts function 0 in D3hot
  (`PM_CTRL=0x103`, 10 ms). After L0 it returns function 0 to D0.
- The Windows core made all ten advisory waits mandatory and omitted both PM
  writes. The offline model reported every indicator settled at once, so it
  never exercised an indicator that does not settle.

## Failure model (written before the change)

1. A measured-advisory indicator never settles on J813 (observed:
   `PORT+0x804` bit 2). The cycle must continue and record which indicator did
   not settle.
2. All advisory indicators fail to settle at once. The cycle must still finish
   within the sum of their timeouts, measured in wall time. Windows rounds a
   100 µs sleep up to a timer tick, so counting iterations turned the 0.5 s PME
   wait into tens of seconds.
3. The PERST write does not read back. Fail closed and keep `clamped` set. The
   next global drain must write PERST again, not only re-check it.
4. The root-port command or bus-number clear does not read back: fail
   (unchanged).
5. A PHY sleep handshake (bit 2 or bit 3) does not complete: fail before PERST
   is released, so reset stays asserted.
6. `PORT_STATUS` RUN does not set after release: fail. Software must not claim
   that reset is still asserted, and a later drain must assert it again.
7. LTSSM does not reach L0 within about 2 s: fail, as in 6.
8. The endpoint identity after L0 is not `0x1900106b`/`0x1901106b`: fail
   during assignment (unchanged).
9. Function 0 is absent or has no PM capability: skip the D3hot/D0 writes, as
   Linux does. Never write endpoint config while the link is down.
10. An endpoint config access while the link is down or the root secondary bus
    is cleared: the model rejects it. Routing is modelled, not only a down
    flag.
11. The PORT/PHY/GPIO write order diverges from the measured Linux sequence:
    the trace-equivalence case fails.
12. A start failure on hardware stays unexplained. Every start, successful or
    not, records phase, status, the last PCIe step, the last value a wait read,
    the advisory mask, the GPIO pad, lanes and the core phase/error in
    `AppleCentauriBusStartV1`.

Unchanged: a start that quarantines the controller still leaves PERST asserted.
A restart on the same boot then fails at the endpoint identity read and needs a
new Aura handoff.

The drain certificate is now: PERST asserted with GPIO readback, plus the root
port's command register and secondary bus cleared with readback. The endpoint
can then neither issue nor receive TLPs. Link indicators are recorded as
evidence, not used as the certificate.

## Change

- `CentauriPcieCore.c`: the ten Linux-advisory waits record a bit in
  `cen_pcie.advisory` instead of failing. Function 0 goes to D3hot before
  PME_Turn_Off, an advisory L2 wait follows, and function 0 returns to D0 after
  assignment. Linux's two posting PHY reads are included. A repeat drain
  rewrites PERST. Waits are bounded in wall time through the optional
  `cen_pcie_io.now_us`. A transport error stays fatal; only a timeout on an
  advisory wait is tolerated.
- `AppleCentauriBus.c`: supplies `now_us` from interrupt time and writes the
  `AppleCentauriBusStartV1` record (12 ULONGs, magic `CBS1`) on every start.

## Offline evidence

- `tests/e2e/centauri-pcie.py`: the model now routes endpoint config through the
  root secondary bus, keeps Aura's handoff state, and has cases for the observed
  `0x804` bit 2, all advisory indicators stuck (with a wall-time bound), LTSSM
  failure and PERST readback failure. It also builds the shipped `dfeede0` core
  against the same model and requires that core to fail the observed case. That
  shows the model reproduces the hardware failure.
- `tests/e2e/centauri-port-trace.py`: builds the pinned Linux
  `centauri_port.c` against a small kernel shim. It runs that code and the
  Windows core on identical models and requires identical ordered PORT, PHY and
  GPIO writes, plus the root `0x8bc`/`0x80` and function 0 `PM_CTRL` writes. This
  is checked both with all indicators settled and with the observed `0x804`
  bit 2 stuck.

None of this is hardware proof. The next J813 boot should read
`AppleCentauriBusStartV1` whether or not the device starts.

## Windows N1-09: the endpoint is gone before the driver starts

The port-cycle build's first fresh start (N1-09) recorded phase 1, step 4.
Endpoint function 0 read `0xffffffff` with PERST released (pad `0x00070a03`).
The root port still identified, and link status reported a valid width. Aura
had read `106b:1900` with the link up about two minutes earlier. ECAM is
stage-2 passthrough, and the AURA8130 ASL has no power methods. So the driver
cannot assume that Aura's link survives until it starts.

Failure model for recovery (written before the change):

13. The endpoint does not answer at init while the root port does. Snapshot
    the root and port state before touching anything (root command/status,
    bus numbers, memory window, link control/status, LTSSM, port LTSSMCTL,
    LINKSTS, STATUS, APPCLK, PERST control, PIPE, port 0x820/0x13c, PHY, GPIO).
    Store it in `AppleCentauriBusSnapV1`, so the cause is known even if
    recovery fails.
14. Recovery must never touch endpoint config while the link is down. Run the
    measured cycle with `link_up` clear: the clamp skips endpoint BME and
    D3hot, and assignment happens only after LTSSM L0 and the bridge restore.
15. Link width is invalid while the link is down. Use one lane, as Linux does,
    instead of failing init.
16. Recovery fails (no RUN, no L0, or no identity after L0): fail init at the
    cycle step that failed. PERST stays claimed or released exactly as in
    failure modes 5 to 7. Record it, and do not loop.
17. Recovery succeeds: continue the normal admission (capabilities, BAR, MSI)
    from the reassigned endpoint, and mark the record (flags bit 4 attempted,
    bit 5 recovered). The core's first drain then cycles again from L0.
