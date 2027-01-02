# Apple MTP HID Driver (DockChannel & T8152 SCM-over-RTKit)

ARM64 KMDF/VHF driver (`AppleMtpHid.sys`, `ACPI\NTAS0050`, `DriverVer
01/01/2027,0.2.24.1`) for built-in Apple Silicon keyboard, Force Touch
multitouch trackpad, and Taptic Engine actuator transported by Apple's MTP
coprocessor across M2–M6 laptops.

## Transports and Platform Contract

`AppleMtpHid.inx` binds `ACPI\NTAS0050` with `vhf` as a lower filter.
`AppleMtpEvtPrepareHardware` selects the transport automatically from ACPI
`_CRS`:

- **DockChannel transport (M2–M5, 3 or 4 memory windows + 1 IRQ + up to 2
  `GpioIo` connections):** Maps DockChannel IRQ/config/data windows and
  optional firmware staging memory, resolving exact firmware GPIO names
  `afe-reset` and `stm-reset` (supporting both 4-byte method-1 and 9-byte
  method-2 power/reset sequences).
- **T8152 / M6 SCM-over-RTKit transport (`AppleMtpScmTransport.{c,h}`, 5 memory
  windows + ≥ 1 IRQ):** On T8152/J804, MTP exchanges DockChannel-HID frames
  over an ASCWrap-v8 RTKit coprocessor (endpoint `0x20`, doorbells `0x01`
  IOP→AP and `0x02` AP→IOP) through 2 MiB TX/RX shared-memory rings mapped on
  `dart-sbr` SID 4:
  - `_CRS` memory `[0]`: ASCWrap-v8 mailbox (registers at `+0x10080` or `+0x80`)
  - `_CRS` memory `[1]`: 2 MiB TX shared-memory ring
  - `_CRS` memory `[2]`: 2 MiB RX shared-memory ring
  - `_CRS` memory `[3]`: firmware staging window
  - `_CRS` memory `[4]`: 16 KiB wake ring (`APPLE_MTP_SCM_WAKE_RING_BYTES`)
  `AppleMtpScmRingAttach` adopts prebooted ring producer/consumer indices
  without resetting the rings.

Before Windows starts the device, firmware/Aura must leave MTP/DART and the ASC
running, release transport ownership, preserve pending INIT messages (or write
the preboot handoff record), and retain the firmware-staging mapping.

Keyboard, multitouch, and actuator children remain independent: if multitouch
firmware, dimensions, or translation fails, the keyboard and actuator stay up.

No Apple firmware is committed. Installers stage the machine-specific
Multitouch CBOR (`HIDF` v1) image on the Windows volume and configure
`Parameters\FirmwarePath` (default `\SystemRoot\System32\drivers\tpmtfw.bin`,
preserved across driver upgrades via `0x00000002` `FLG_ADDREG_NOCLOBBER`).

In WinPE (where `hidvhf.inf` does not run), the driver seeds the minimal
`mshidkmdf` service/class binding on unconfigured VHF children once without
modifying already-bound children, and falls back to relative mouse reporting
(`../AppleSpiHid/AppleTrackpadMouse.c`).

## Features

- **Windows Precision Touchpad & Force Touch Haptics
  (`AppleTrackpadHaptics.{c,h}`, `../AppleSpiHid/AppleTrackpadPrecision.{c,h}`):**
  Translates Apple contact frames into a 5-contact Windows Precision Touchpad
  collection with tap-to-click, palm rejection, and disable-while-typing.
  Captures factory actuator press/release waveforms (`GET_FEATURE` `0x22`/`0x23`),
  switches the actuator to host mode (`0x21 = 1`), runs Force Touch click
  physics (Stage 1 click, Stage 2 deep click detent, motion/gesture threshold
  elevation, Quiet Clicking / `SilentClick`), and plays shaped waveforms
  (`OUTPUT` `0x53`). Supports Windows 11 `SimpleHapticsController` HID reports
  (`0x41` intensity, `0x06` click level, `0x42` waveforms, `0x43` manual
  trigger) and exposes `GUID_DEVINTERFACE_APPLE_MTP_HID`
  (`include/AppleMtpHidIoctl.h`: `IOCTL_APPLE_MTP_GET_SETTINGS`,
  `IOCTL_APPLE_MTP_SET_SETTINGS`, `IOCTL_APPLE_MTP_TEST_HAPTIC`) for
  `AuroraControl`.
- **Fn-Row, Media Keys, & Keyboard Backlight (`AppleKeyboardFn.{c,h}`):**
  Appends Windows Consumer Control (Report ID `0x53`) and Globe/Fn (Report ID
  `0x54`) top-level collections to the keyboard HID descriptor with per-key
  press latching (`Parameters\FnMode`: `0` = raw F-keys, `1` = media-first
  [default], `2` = F-keys-first). Maps F5/F6 (including key-repeat while held)
  to [`AppleKbdBacklight`](../AppleKbdBacklight/README.md)
  (`IOCTL_APPLE_KBL_GET/SET_BRIGHTNESS`) and emits `IOCTL_APPLE_KBL_ACTIVITY`
  at most ~1/s on key/trackpad input via `common/pnp/AppleDeviceHandle.h`.
- **Preboot Handoff & Live-Update Handover (`AppleMtpPrebootHandoff.h`,
  `common/handover/AppleHandoverKey.h`):**
  Reads UEFI `AuroraBios.efi`'s CRC32-verified `'MTPH'` preboot handoff record
  at offset `0xF8000` inside `FirmwareStaging` to replay consumed one-shot
  `0xF0` INIT packets and `TxSeq` counters. When the driver is reloaded or
  live-updated during the same Windows boot (`ReleaseHardware`, unless exiting
  to hibernation), it saves an updated `'MTPH'` record to the volatile
  delete-on-read registry key
  `\Registry\Machine\SYSTEM\CurrentControlSet\Services\AppleMtpHid\Handover`
  so the replacement driver resumes keyboard and trackpad seamlessly without a
  cold boot.
- **SoC Sleep (`AppleMtpSleepCore.{c,h}`):** On DockChannel machines whose Aura
  advertises SoC sleep, participates in `include/AppleSocSleepGate.h` (AP idle
  notice, `HOST_STATE`, and wake recovery) when the display is off, all other
  roles are down, and there has been no input for 5 seconds. A key/touch or a
  30-second timeout wakes MTP. Driver-key DWORD `SocSleep` overrides Aura (`0`
  off, `1` on); counters are published as `AppleMtpSleepV1`.

### Method 2 Without an MTP GPIO Connection (`SmcAfeReset`)

On boards such as J704 where Mu publishes the AFE reset pin in `SMCG._DSD` but
omits an MTP `GpioIo` connection, the trackpad can stall at `WaitReady` after
firmware upload. With a working [`AppleSmcGpio`](../AppleSmcGpio/README.md)
driver, set DWORD `SmcAfeReset = 1` under
`HKLM\SYSTEM\CurrentControlSet\Services\AppleMtpHid\Parameters` and cold boot
to route method-2 AFE resets through `APPLE_SMCGPIO_DIAG_SET_MTP_RESET`.
`AppleSmcGpio` rejects the request unless the board `_DSD` supplies a valid AFE
pin, and this setting never overrides a working `GpioIo` connection. Check
`Parameters\MtDiag` for `GpioSmcWrites`, `ReadyObserved`, and `VhfCreated`.

## Directory Layout

- `AppleMtpHidDriver.c`, `.h`, `.inx`: KMDF driver, DockChannel + T8152 SCM
  resource/ISR/DPC plumbing, VHF children, haptics/backlight/handover/SoC sleep,
  and Universal DCH INF (`DriverVer 01/01/2027,0.2.24.1`).
- `AppleDockChannel.c`, `.h`: DockChannel MMIO FIFO helpers.
- `AppleMtpScmTransport.c`, `.h`: portable T8152/M6 SCM-over-RTKit TX/RX ring
  framing and doorbell codec.
- `AppleMtpStream.c`, `.h`: stream packet reassembly and checksum validation.
- `AppleMtpProtocol.c`, `.h`: MTP framing, command lanes, endpoints, and GPIO
  request handling.
- `AppleMtpBootstrap.c`, `.h`: CBOR `HIDF` v1 parser and multitouch firmware
  upload/bootstrap state machine.
- `AppleMtpHid.c`, `.h`: HID descriptor extraction and report classification.
- `AppleKeyboardFn.c`, `.h`: shared Fn-row/Consumer/Globe translator (also
  linked by [`AppleSpi3Diag`](../AppleSpi3Diag/README.md)).
- `AppleTrackpadHaptics.c`, `.h`: Force Touch click physics and Taptic Engine
  waveform shaping core.
- `AppleMtpPrebootHandoff.h`: `'MTPH'` UEFI-to-Windows and live-update handover
  ABI and CRC32 validator.
- `AppleMtpSleepCore.c`, `.h`: host-tested SoC sleep state machine (`M1`–`M17`).
- Shared trackpad translators linked from [`../AppleSpiHid`](../AppleSpiHid/README.md):
  `AppleTrackpadPrecision.c` and `AppleTrackpadMouse.c`.
- `build-macos.sh`, `AppleMtpHid.vcxproj`: ARM64 cross-build and WDK/MSBuild
  project.
- `tests/`: `AppleMtpHidTests.c` (covers DockChannel, Fn, Stream, SCM, Protocol,
  Bootstrap, HID, Haptics), `AppleMtpSleepCoreTests.c`, and `run-host-tests.sh`.

## Build and Test

```sh
sh drivers/AppleMtpHid/tests/run-host-tests.sh
drivers/AppleMtpHid/build-macos.sh
tools/driver package mtp-hid
tools/driver verify mtp-hid
```

Transport formats follow Aura and Asahi; the Windows Precision Touchpad and
SimpleHapticsController collections follow Microsoft's public HID contracts.
Dual-licensed `GPL-2.0-only OR MIT`.
