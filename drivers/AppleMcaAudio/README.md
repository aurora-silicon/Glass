# Apple MCA audio driver

Multi-SoC ARM64 KMDF/ACX driver (`0.4.10.0`) for the Apple MCA audio complex
(`ACPI\NTAS0080`), supporting M1–M3/M4 Macs via fail-closed SoC resolution
(`AppleMcaSocCore`), fixed-point 6-speaker crossover/voicing DSP
(`AppleMcaSpeakerDspCore`), in-kernel thermal protection
(`AppleSpeakerSafetyCore` / `AppleAtspCore`), and the **`speakerguardd` v2**
Windows kernel lease interlock (`AppleMcaSgv2Core`).

## Supported SoCs & hardware verification status

`AppleMcaSocCore` resolves hardware descriptors from live ADT + ACPI `_DSD` and
fails closed (`STATUS_NOT_SUPPORTED`) on any unrecognized or conflicting SoC
before writing MMIO:

- **Verified static SoC descriptors:** `T8103` (M1), `T6000` / `T6001` (M1 Pro /
  Max via `j316s` contract + live-ADT shared GPIO/PMGR bases & amp count
  verification), `T6020` / `T6021` / `T6022` (M2 Pro / Max / Ultra), `T6030`
  (M3 Pro), `T6031` / `T6034` (M3 Max).
- **Explicit ACPI `_DSD` descriptors:** Supported fail-closed for additional
  MCA SoCs defined in `AppleMcaSocCore.h` (`T8112`, `T8122`, `T8132`, `T6002`,
  `T6032`, `T6040`, `T6041`) when firmware supplies a complete validated `_DSD`
  descriptor.
- **Hardware verification status:**
  - **`j514s` (`T6030`, M3 Pro):** Live hardware-verified — 6× SN012776
    speakers with board-calibrated LR4/voicing DSP + CS42L84 3.5mm jack.
  - **`j516c` (`T6031`, M3 Max):** Live hardware-verified — 6× SN012776
    speakers (16" speaker thermal/DSP profile) + CS42L84 3.5mm jack.
  - **`j313` (`T8103`, M1 MacBook Air):** Live hardware-verified — 2× TAS5770L
    stereo speakers with shared GPIO/PMGR resources, in-kernel fixed-point ATSP
    thermal limiter, and `speakerguardd` v2 lease interlock.
  - **`j316c` (`T6001`, M1 Max):** Headphone jack verified on hardware with
    development builds; internal speakers kept off.
  - **`j316s` (`T6000`) & `j414s`/`j416s` (`T6020`):** Driver support and
    live-ADT shared-base/amp-count verification merged; companion bring-up
    ongoing.

### J316s / J316c (`T6000` / `T6001`)

- Publishes stereo 48 kHz headphones and mono headset microphone on CS42L84
  (`i2c2`) once both T6000 SIO DART banks validate (refuses locked or
  preconfigured SIDs).
- Headphone playback uses MCA2 TXA and ADMAC channel 8; CS42L84 DAC starts
  muted at −24 dB and requires plug detection, an active stream, and speaker
  shutdown GPIO readback before unmuting.
- Internal speaker amplifiers remain held in hardware shutdown on the `j316s`
  profile (`GPIO 178`). Shared AP GPIO / NUB GPIO / PMGR bases and amp counts
  are resolved and cross-checked from the live ADT (`AppleMcaSocCore`).

### J313 (`T8103` M1 MacBook Air — TAS5770L + ATSP)

- Drives stereo `TAS5770L` amplifiers (`AppleTas5770Core`: Left `i2c1 @ 0x31`
  slot 0, Right `i2c3 @ 0x34` slot 1) with hard clamps (`AMP_LEVEL <= 10` /
  `+16.0 dBV`, `DVC >= 0x28` / `−20.0 dB`, `DVC_LOCKED = 0xC8` ≈ `−100 dB`,
  hardware 200 Hz HPF).
- Runs in-kernel fixed-point **ATSP** (`AppleAtspCore`, Q31.32 200 Hz / 5 ms
  audio-only thermal limiter ported from `speakerguardd` v2 `atsp.rs`); thermal
  parameters are provisioned at runtime via `IOCTL_NTASI_MCA_SGV2_PROVISION_ATSP`
  (zero tuning constants compiled into Glass).
- Audible pin connect / amp `ACTIVE` is compiled out unless
  `NTASI_J313_ATSP_AUDIBLE` is explicitly defined at build time, and still
  requires `SpeakerAudible = 1`, initialized ATSP, and an active
  `speakerguardd` v2 audible lease.

### 6-amp SN012776 / TAS2764 Macs (`T6020` / `T6030` / `T6031`)

- Runs 12-channel I/V sense capture (`AppleMcaSense.c`) into the Q31.32
  in-kernel thermal supervisor (`AppleSpeakerSafetyCore`, with board-matched
  14" `J314`/`J414`/`J514` and 16" `J316`/`J416`/`J516` thermal models).
- Runs the pure integer fixed-point **6-speaker crossover & voicing DSP**
  (`AppleMcaSpeakerDspCore`) in `AppleMcaRender.c` (Bankstown bass enhancement,
  calibrated 12-stage woofer / 10-stage tweeter Q2.28 biquad cascades fitted to
  MIT `asahi-audio` v4.2, stereo-linked multiband woofer compressor & limiters;
  falls back to flat 80 Hz HPF + 2000 Hz LR4 crossover on uncalibrated boards).
- DMA uses the first ADMAC interrupt resource when published by ACPI (backing
  off to a 10 ms watchdog once interrupts arrive, returning to fast polling if
  periods advance without interrupts); jack detection and amp fault/temp checks
  poll on timers.

## Compile-time & runtime safety gates

Default shipped builds remain **strictly fail-closed for internal speakers**:

1. **Compile-time phase (`NTASI_MCA_RENDER_PHASE`):** Defaults to
   `NTASI_MCA_RENDER_PHASE_DRY_RUN` (`1`) in `AppleMcaRenderCore.h`. In dry-run
   builds, `PORT_ENABLES_TX_DATA` and amplifier `ACTIVE` writes are not compiled
   in. What the render pipeline produced can be inspected with
   `IOCTL_NTASI_MCA_GET_RENDER_SNAPSHOT` and
   `tools/decode-apple-mca-render-snapshot.py`.
2. **Compile-time volume authorisation (`NTASI_SPKSAFE_OUTPUT_AUTHORISED`):**
   Defaults to `0` in `AppleSpeakerSafetyCore.h`, pinning SN012776 resting DVC
   at `0xC8` (≈ −100 dB) regardless of runtime configuration. On `T8103`,
   `NTASI_J313_ATSP_AUDIBLE` is likewise undefined by default.
3. **ACPI & registry opt-ins:** Requires ACPI `_DSD`
   `ntasp,mca-allow-render = 1` plus registry `AllowSpeakerRender = 1` and
   `SpeakerAudible = 1`. `AppleMcaAudio.inx` writes `AllowSpeakerRender = 0`,
   `SpeakerAudible = 0`, and `SpeakerguardRequired = 1`.
4. **In-kernel thermal authorisation token (`ntasi_mca_render_auth`):**
   Minted per period from `AppleSpeakerSafetyCore` with a 100 ms TTL (shorter
   than the 250 ms I/V sense lease); every pin-opening builder requires a live
   token while muting/disconnecting paths require none.
5. **`speakerguardd` v2 kernel lease interlock (`AppleMcaSgv2Core`):**
   When `SpeakerguardRequired = 1` (default), audible hardware output also
   requires an exclusive single-owner `WDFFILEOBJECT` lease (10–500 ms bounded
   monotonic window) from `speakerguardd` with verified parameters/profile
   (`ParamsCrc != 0`). Handle close, lease expiry, D3/sleep resume, or hard amp
   fault immediately mutes amplifiers and disconnects pins.

See [`SPEAKER_SAFETY.md`](SPEAKER_SAFETY.md) for the full safety proof, thermal
equations, and two-phase bring-up procedure.

## Safety invariants

- Amplifiers stay shut down / muted and clamped (`DVC_LOCKED = 0xC8`,
  `DVC >= 0x28` / −20 dB, analog gain within chassis ceiling) unless every
  compile-time and runtime safety gate is open.
- Clamps are emitted first after amplifier reset; every I2C script is audited
  before any byte reaches the bus; readback mismatch drops the shared SDZ/reset
  supply.
- `PORT_ENABLES_TX_DATA` is emitted from a single audited path gated by the
  live authorisation token (or `NTASI_J313_ATSP_AUDIBLE` + SGV2 lease on J313).
- SIO DART translates only the driver's own DMA arena (bypass is not a
  fallback).
- Live ADT serial numbers are SHA-256 hashed (`"aurora-speaker-unit-v1\0"`) in
  kernel mode; raw serials never cross the IOCTL boundary.

## IOCTL surface (`AppleMcaIoctl.h`)

The IOCTL surface is split cleanly into read-only diagnostics and the
`speakerguardd` v2 kernel interlock:

- **Read-only diagnostic IOCTLs (`FILE_READ_ACCESS`, `0x800..0x805`):**
  `IOCTL_NTASI_MCA_GET_TELEMETRY`, `REFRESH_AMP_STATE`, `GET_SAFETY_POSTURE`,
  `GET_CAPTURE_STATE`, `ARM_RENDER_SNAPSHOT`, `GET_RENDER_SNAPSHOT`.
- **Read-only SGV2 status (`FILE_READ_ACCESS`, `0x810`):**
  `IOCTL_NTASI_MCA_SGV2_GET_INFO` (board/unit-id hash, amp readbacks, stream
  demand, lease state).
- **Mutating `speakerguardd` v2 interlock IOCTLs (`FILE_WRITE_ACCESS`,
  `0x811..0x816`):** `IOCTL_NTASI_MCA_SGV2_PROVISION_ATSP` (`0x811`),
  `ACQUIRE` (`0x812`), `SET_CROSSOVER` (`0x813`), `RENEW_LEASE` (`0x814`),
  `RELEASE_LEASE` (`0x815`), and `PROVISION_PROFILE` (`0x816`). None of these
  IOCTLs can bypass compile-time safety defaults (`NTASI_MCA_RENDER_PHASE`,
  `NTASI_SPKSAFE_OUTPUT_AUTHORISED`, `NTASI_J313_ATSP_AUDIBLE`) or
  `SpeakerAudible = 0`.

## Architecture

- `AppleMcaAudio.{c,h,inx}`, `AppleMcaIoctl.h`: KMDF/ACX device lifecycle,
  ACPI/ADT resource validation, diagnostic & SGV2 IOCTL dispatch.
- `AppleMcaSocCore.{c,h}`: fail-closed multi-SoC (`T8103`..`T6041`) descriptor
  resolver and live-ADT shared GPIO/PMGR & amp-count verifier.
- `AppleMcaHw.c`, `AppleMcaMca.c`, `AppleMcaCore.{c,h}`: power, pinctrl,
  clocks, I2C, and MCA register setup.
- `AppleMcaDma.c`, `AppleMcaDmaCore.{c,h}`, `AppleAdmacCore.{c,h}`,
  `AppleNcoCore.{c,h}`: SIO DART domain, ADMAC DMA rings, and NCO clocking.
- `AppleMcaAmp.c`, `AppleTas2764Core.{c,h}`, `AppleTas5770Core.{c,h}`:
  SN012776/TAS2764 and J313 TAS5770L sequencing and register clamps.
- `AppleMcaSense.c`, `AppleMcaSpeakerSafety.{c,h}`,
  `AppleSpeakerSafetyCore.{c,h}`, `AppleAtspCore.{c,h}`: I/V sense capture,
  Q31.32 thermal supervisors (SN012776 & J313 ATSP), and I2C watchdog.
- `AppleMcaSgv2Core.{c,h}`: `speakerguardd` v2 exclusive-owner lease state
  machine and ADT `unit_id` hashing.
- `AppleMcaSpeakerDspCore.{c,h}`: Q37.26 / Q2.28 fixed-point 6-speaker
  crossover, voicing, Bankstown bass, and multiband dynamics DSP.
- `AppleMcaRender.c`, `AppleMcaRenderCore.{c,h}`, `AppleMcaAcxRender.c`:
  render orchestration, authorisation tokens, and ACX render circuit.
- `AppleMcaJack.c`, `AppleCs42l84Core.{c,h}`, `AppleMcaAcx.c`,
  `AppleMcaCaptureCore.{c,h}`: CS42L84 3.5mm jack & headset capture path.
- `tests/`: 14 portable C11 host test suites (`run-host-tests.sh`).

## Build and test

```sh
drivers/AppleMcaAudio/tests/run-host-tests.sh
drivers/AppleMcaAudio/build-macos.sh
tools/driver package mca-audio
```

Packaging runs the host safety tests before signing or staging the driver.
