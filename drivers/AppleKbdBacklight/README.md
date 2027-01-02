# Apple Keyboard Backlight (FPWM) Driver

ARM64 KMDF/VHF driver (`AppleKbdBacklight.sys`, `ACPI\NTAS0051`, `DriverVer
12/27/2026,0.2.2.5`) and host-tested FPWM brightness and Windows Dynamic
Lighting (LampArray) cores for Apple Silicon internal keyboard backlights
across M1–M6 laptops.

The backlight is driven by channel 0 of the board's fixed PWM block (`fpwm1` on
base chips, `fpwm0` on Pro/Max chips) — not an SMC key and not an MTP/SPI HID
report. It is independent of keyboard input and requires no interrupt, DART,
firmware, or coprocessor.

## Hardware ID and ACPI `_CRS` Contract

`AppleKbdBacklight.inx` binds `\_SB.KBL0` via `ACPI\NTAS0051` and installs
`vhf` as a lower filter. `_CRS` supplies two or three memory resources in order
and no interrupt or connection resources:

1. Keyboard FPWM register block (`CTRL` `+0x00`, `OFF_CYCLES` `+0x18`,
   `ON_CYCLES` `+0x1c`).
2. The exact 4-byte FPWM leaf PMGR power-state register.
3. Optional: the exact 4-byte parent PMGR power-state register when the leaf has
   a software-controlled parent.

Publishing exact 4-byte PS registers keeps the driver chip-independent (avoiding
same-page offset ambiguity such as `T8103` vs `T8112`). On J313 (`T8103` M1),
shared PMGR ranges are declared via `include/AppleJ313SharedResources.h`. Legacy
two-resource page contracts remain recognized by exact address pair for J414s
(`0x39b030000`/`0x290280000`, offsets `0x1c0`/`0x1e8`) and J614s/J616s M4
Pro/Max (`0x429040000`/`0x502280000`, offsets `0x120`/`0x138`). Unknown page
pairs or unexpected interrupt/connection resources fail device start without
touching MMIO.

## Driver Behavior

- **PMGR power sequencing (`common/pmgr`):** D0 entry raises the optional
  parent and FPWM leaf to `ACTIVE` using the shared host-tested
  `common/pmgr/ApplePmgrCore.{c,h}` read-modify-write-poll helpers (bounded at
  10,000 polls). Any failure (`DEV_DISABLE`, `PARENT_OFF`, timeout) fails D0
  entry before the first FPWM access. D0 exit stops the PWM and restores the
  FPWM leaf to its pre-driver state while leaving shared parents (such as
  `ps_sio`) untouched.
- **PWM arithmetic:** Brightness `N / 255` follows Linux `leds-pwm` +
  `pwm-apple` math at 24 MHz over a 40,000 ns period (960 cycles total), written
  in shadowed order `ON_CYCLES`, `OFF_CYCLES`, `CTRL`. Brightness `0` writes
  `CTRL = 0` (constant-low output).
- **IOCTL interface (`AppleKbdBacklightIoctl.h`):** Exposes
  `GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT` (`APPLE_KBL_DEVICE_TYPE = 0x8a31`,
  power-managed sequential queue):
  - `IOCTL_APPLE_KBL_GET_BRIGHTNESS` (`0x800`): returns current driver-owned
    `Brightness` (`0..255`) and `MaxBrightness` (`255`).
  - `IOCTL_APPLE_KBL_SET_BRIGHTNESS` (`0x801`): sets `AutonomousBrightness`,
    **reclaims LampArray autonomous ownership** (`LampArray.Autonomous = true`,
    so explicit manual changes from F5/F6 or `AuroraControl` are never silently
    swallowed by Windows Dynamic Lighting), clears idle-off, updates hardware
    immediately, and restarts the idle timer.
  - `IOCTL_APPLE_KBL_ACTIVITY` (`0x802`, no buffers): ends idle-off and restarts
    the idle timer; sent at most ~1/s on key/trackpad input.
- **Service parameters (`Parameters\` in `AppleKbdBacklight.inx`):**
  - `DefaultBrightness` (DWORD, default `128`): initial boot brightness (`0..255`).
  - `IdleOffSeconds` (DWORD, default `30`, preserved across upgrades; `0` =
    never): seconds without `IOCTL_APPLE_KBL_ACTIVITY` before the PWM goes dark
    without overwriting the stored brightness.
- **Windows Dynamic Lighting (HID LampArray):** Publishes a VHF HID LampArray
  collection (usage page `0x59`, `LampArrayKind` Keyboard, 4 programmable RGB
  zone lamps across a 275 × 110 mm field, 10 ms `MinUpdateInterval`, implemented
  in host-tested `AppleKbdBacklightLampArray.{c,h}`). The single white PWM
  channel shows the brightest committed lamp (`max(R, G, B)`), applied on
  `LampUpdateComplete`. While autonomous, the driver-owned level is shown; any
  explicit `IOCTL_APPLE_KBL_SET_BRIGHTNESS` reclaims autonomous mode until
  Windows commits a subsequent Dynamic Lighting update. VHF creation is
  best-effort so the backlight still works without it.

## Consumers

- [`AppleMtpHid`](../AppleMtpHid/README.md) (DockChannel & T8152 SCM keyboards)
  and [`AppleSpi3Diag`](../AppleSpi3Diag/README.md) (M1 / M1 Pro / M1 Max SPI
  keyboards) both map top-row F5/F6 (in media mode) to
  `IOCTL_APPLE_KBL_GET_BRIGHTNESS` / `IOCTL_APPLE_KBL_SET_BRIGHTNESS` in steps
  of `16` and send `IOCTL_APPLE_KBL_ACTIVITY` on keyboard/trackpad input.
- `apps/AuroraControl` uses the same IOCTL interface for manual slider control
  and ambient-light auto-brightness keepalive.

## Layout

- `AppleKbdBacklight.c`, `.h`, `.inx`: KMDF driver, VHF LampArray source, idle
  timer, and IOCTL queue (links `../../common/pmgr/ApplePmgrCore.c`).
- `AppleKbdBacklightCore.c`, `.h`: portable FPWM register contract, resource
  layout validation, and brightness/cycle conversion.
- `AppleKbdBacklightLampArray.c`, `.h`: portable HID LampArray descriptor,
  report parsing, and autonomous/host-controlled brightness state machine.
- `AppleKbdBacklightIoctl.h`: `GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT` and
  `GET_BRIGHTNESS` / `SET_BRIGHTNESS` / `ACTIVITY` definitions.
- `build-macos.sh`, `AppleKbdBacklight.vcxproj`: ARM64 cross-build and
  WDK/MSBuild project.
- `tests/`: `AppleKbdBacklightCoreTests.c`,
  `AppleKbdBacklightLampArrayTests.c`, and `run-host-tests.sh`.

## Build and Tests

Run host tests for the backlight cores and the shared PMGR core (strict C11
warnings + Clang ASan/UBSan):

```sh
sh drivers/AppleKbdBacklight/tests/run-host-tests.sh
sh common/pmgr/tests/run-host-tests.sh
```

Cross-build, package, and verify the ARM64 KMDF package on macOS:

```sh
drivers/AppleKbdBacklight/build-macos.sh
tools/driver package kbd-backlight
tools/driver verify kbd-backlight
```

## Provenance

- Register model & scaling: mainline Linux `drivers/pwm/pwm-apple.c` and
  `drivers/leds/leds-pwm.c` (`led_pwm_set()`).
- Platform data: Asahi Linux DTS files (`T8103`–`T8132`, `T600x`–`T603x`) and
  live macOS ADTs (`J614s`/`J616s` `T6040`/`T6041`, M5/M6 `fpwm,s5l8920x`).
- Dual-licensed `GPL-2.0-only OR MIT`.
