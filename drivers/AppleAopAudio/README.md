# Apple AOP audio driver

Multi-SoC ARM64 KMDF/ACX driver for the Apple Always-On Processor (AOP) audio
and sensor-broker complex, binding **`ACPI\NTAS0081`** and **`ACPI\AURA8157`**.

Depending on the SoC generation, `AppleAopAudio` publishes internal PDM
microphones, 3.5mm headphone output and headset microphone capture,
`speakerguardd`-v2-gated internal speaker render, and the non-ACX sensor broker
device (`\Device\AppleAopBroker`) used by `AppleAopSensors.sys`.

## Multi-SoC backends & ACX circuits

`AppleAopPlatformCore.{c,h}` selects the backend from **live ADT identity first**
(`chip-id`, `/arm-io/aop` compatible, translated ASC PA, and I2C codec
inventory), using verified legacy `_CRS` physical-address matching only when
live ADT is absent, and failing closed on unrecognized or conflicting silicon:

| Backend | SoCs | Transport & DART | Published ACX 1.1 Circuits & Broker |
| :--- | :--- | :--- | :--- |
| **T8142 / T6050 / T8152 full audio** (`AppleAopT8152Hw.c`, `AppleAopT8152Acx.c`, `AppleAopT8142Core.c`) | `T8142` (`j813`), `T6050` (`j714s`), `T8152` (`j804`) | Locked-DART Aura handoff (`T8142`: ASC v4 + 13 `_CRS` windows; `T6050`: ASC v4 + 14 `_CRS` windows + 3-bus I2C; `T8152`: counted-FIFO mailbox + 12 `_CRS` windows + paged ADMAC) | Up to **4 ACX 1.1 circuits** on the single device:<br>1. `Apple Internal Microphones` (Capture, `hpai`, 48 kHz 2ch/3ch PCM & Float)<br>2. `Apple 3.5mm Headphones` (Render, `cout`, 48 kHz 2ch 16/24/32 PCM + `ACXJACK`)<br>3. `Apple 3.5mm Headset Microphone` (Capture, `cin`, 48 kHz 1ch 16/24/32 PCM + `ACXJACK`)<br>4. `Apple Internal Speakers` (Render, `spkr`, 48 kHz PCM -> 4× SN012776 on `j813`, 6× SN012776 on `j714s`/`j804`, gated by `speakerguardd` v2)<br>+ `\Device\AppleAopBroker` for `AppleAopSensors.sys` |
| **T6030 / T6031 / M4 capture + broker** (`AppleAopT6030Hw.c`, `AppleAopT6030Acx.c`) | `T6030` (`j514s`), `T6031` (`j516c`), `T6032`/`T6034`, `T8122`, `T8132`, `T6040`/`T6041` | `ascwrap-v6` + unlocked 4-level `dart,t8110` | 1 capture circuit (`Apple Internal Microphones`, 48 kHz 2ch/3ch PCM & Float) + `\Device\AppleAopBroker` for `AppleAopSensors.sys` (speakers/jack on M3 Pro/Max are owned by `AppleMcaAudio`) |
| **Legacy bypass capture** (`AppleAopHw.c`, `AppleAopAcx.c`) | `T6000`/`T6001`/`T6002` (`j316s`/`j316c`), `T8112`/`T6020`/`T6021`/`T6022` (`j414s`/`j416s`) | `ascwrap-v4` + bypassed `dart,t6000` (streams 0/7) or `dart,t8110` | 1 capture-only circuit (`Apple Internal Microphone Array`, 48 kHz 3ch float32) |

### Hardware verification status

- **`j813` (`T8142`, M5 MacBook Air):** Live hardware-verified — internal mics,
  3.5mm jack, protected speakers (`speakerguardd` v2 supervised DVC),
  `AppleAopSensors` brokering, Modern Standby SoC sleep, and zero-reboot live
  driver updates (`#366`).
- **`j714s` (`T6050`, M5 Pro):** Live hardware-verified — 3-bus I2C audio,
  speaker-ID, and AOP audio stack (`#330`).
- **`j516c` (`T6031`, M3 Max) & `j514s` (`T6030`, M3 Pro):** Live
  hardware-verified — 3-mic internal capture, `\Device\AppleAopBroker` for
  `AppleAopSensors`, and S4 ADT reload / capture stream resume (`#407`).
- **`j804` (`T8152`), M4 family (`T8132`/`T6040`/`T6041`), `j316s` (`T6000`),
  & `j414s`/`j416s` (`T6020`):** Host-tested and cross-built; pending full
  hardware sign-off.

## Speaker safety & `speakerguardd` v2 interlock

Internal speaker amplifiers stay **muted and fail-closed by default** across
every AOP Mac:

- **Board-identity fail-closed gate (`AppleAopPlatformCore.c`):** Speaker
  amplifier bring-up is unlocked only when live ADT matches a hardware-verified
  speaker board (`j813` `0x8142` 4× SN012776, `j714s` `0x6050` 6× SN012776, or
  `j804` `0x8152` 6× SN012776) with no `board-id` or I2C amp-count conflicts.
  Unverified boards (`j815`, `j704`, `j873g`, `j833ct`, etc.) or missing live
  ADT fail closed for internal speakers while keeping microphones, headphone
  jack, and the sensor broker working safely.
- **INF defaults (`AppleAopAudio.inx`):** Writes `Parameters\SpeakerAudible = 0`
  (`REG_DWORD_NOCLOBBER`, preserving explicit operator opt-in across upgrades)
  and `Parameters\SpeakerguardRequired = 1`.
- **`speakerguardd` v2 kernel interlock (`AppleAopAudio.c` +
  `AppleMcaSgv2Core`):** Exposes the shared SGV2 IOCTLs
  (`IOCTL_NTASI_MCA_SGV2_GET_INFO` `0x810`, `ACQUIRE` `0x812`, `SET_CROSSOVER`
  `0x813`, `RENEW_LEASE` `0x814`, `RELEASE_LEASE` `0x815`, and
  `PROVISION_PROFILE` `0x816`). Audible speaker output requires BOTH
  `SpeakerAudible = 1` AND an active audible `speakerguardd` v2 lease with a
  verified protection profile (`ParamsCrc != 0`) and live `sgv2_apo.dll`
  processing. Handle close, lease lapse, D3/sleep resume, or hard amp fault
  immediately re-mutes the amplifiers.

## Single AOP owner & `AppleAopSensors` brokering

Only one runtime driver may own the AOP mailbox, SRAM, and AFK endpoints.
Rather than splitting ownership into a separate bus driver (the legacy
`AppleAopBus` concept was retired in `#251`), `AppleAopAudio` owns the AOP
controller on both the T6030/T6031/M4 and T8142/T6050/T8152 backends and
publishes the non-ACX control device **`\Device\AppleAopBroker`** (`AppleAopIoctl.h`):

- `IOCTL_NTASI_AOP_SENSOR_GET_INFO` (`0x804`)
- `IOCTL_NTASI_AOP_SENSOR_EPIC_CALL` (`0x805`)
- `IOCTL_NTASI_AOP_SENSOR_POLL_REPORTS` (`0x806`)

Mu publishes `ACPI\AURA8156` (`AppleAopSensors.sys`) resource-less when AOP
audio is present so all AOP sensors (ALS, lid angle, IMU, SPU) route through
`\Device\AppleAopBroker`.

## PDM coefficients & legacy boot policy

On the legacy `AppleAopHw.c` capture path (`T6000`/`T6020`):

- PDM front-end coefficients are read from the ACPI `APDM` buffer method if
  present, falling back to the compiled-in table verified against J316s and
  J414s device trees (validated against `filterLengths` in either case;
  reported via `IOCTL_NTASI_AOP_GET_PDM_PARAMS`).
- Both AOP DART streams (stream 0 AOP, stream 7 capture ADMAC on T6000) must
  be in bypass for physical DMA addresses; translated/disabled states remain
  readable via V3 start telemetry (`IOCTL_NTASI_AOP_GET_TELEMETRY` /
  `REFRESH_STATE`).
- Legacy J414s defaults `BootPolicy = 3` (`PROBE_ONLY`) in the INF; validated
  J316s defaults to `AUTO` unless `J316sBootPolicy = 3` is set.

## Modern Standby SoC sleep & zero-reboot live updates

- **SoC sleep (`AppleAopSleepCore.{c,h}`):** When Aura advertises standby SoC
  sleep (`#410`, enabled by default), `AppleAopAudio` sleeps the AOP endpoints
  whenever the display is off and streams/clocks/amps are idle. The driver-key
  DWORD `SocSleep` overrides Aura (`0` disables, `1` forces). State and
  counters are written to `AppleAopSleepV1`.
- **Zero-reboot live driver updates (`AppleAopHandoverCore.{c,h}`, `#366`):**
  Because the AOP starts once per hardware reset, on `T8142` `AppleAopAudio`
  pauses the AOP during device stop and records session state in the
  SYSTEM-only volatile service key `Handover`. The newly loaded driver reads
  and deletes the key, wakes the AOP, and resumes without a reboot (reporting
  `HandoverPause`, `HandoverResult`, and `HandoverWakeFailures` under
  `Parameters\Telemetry`). On other profiles or if the AOP does not respond,
  PnP requests a restart; latched speaker faults always propagate.

## Architecture

- `AppleAopAudio.{c,h,inx}`, `AppleAopIoctl.h`: KMDF/ACX entry point,
  diagnostic/broker/SGV2 IOCTL dispatch, and INF packaging (`ACPI\NTAS0081`,
  `ACPI\AURA8157`).
- `AppleAopPlatformCore.{c,h}`: live-ADT multi-SoC backend dispatcher and
  fail-closed speaker-board resolver (`j813`/`j714s`/`j804`).
- `AppleAopT8152{Hw.c,Acx.c,Core.c,Core.h,.h}`, `AppleAopT8142Core.{c,h}`:
  T8142/T6050/T8152 4-circuit ACX runtime, 3-bus I2C, SN012776/CS42L84 codecs,
  `speakerguardd` v2 integration, and `\Device\AppleAopBroker`.
- `AppleAopT6030{Hw.c,Acx.c,Core.c,Core.h,.h}`: T6030/T6031/M4 4-level DART
  capture runtime, S4 resume, and `\Device\AppleAopBroker`.
- `AppleAopHw.c`, `AppleAopAcx.c`, `AppleAopBootCore.{c,h}`,
  `AppleAopAfkCore.{c,h}`, `AppleAopAudioCore.{c,h}`,
  `AppleAopCaptureCore.{c,h}`: legacy bypass-DART capture runtime and portable
  AFK/EPIC codecs.
- `AppleAopSleepCore.{c,h}`, `AppleAopHandoverCore.{c,h}`: Modern Standby SoC
  sleep and zero-reboot handover state machines.
- `tests/`: 10 portable C11 host test suites (`run-host-tests.sh`).

## Build and test

```sh
drivers/AppleAopAudio/tests/run-host-tests.sh
drivers/AppleAopAudio/build-macos.sh
tools/driver package aop-audio
```

No Apple firmware is stored here. Wire formats are clean-room C
reimplementations of documented Asahi/Aura behavior; see source headers and
`LICENSES.md` for provenance.
