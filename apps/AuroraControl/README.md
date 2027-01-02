# AuroraControl

Native ARM64 Win32 system control panel (`AuroraControl.exe`) for Apple Silicon
Macs running Windows 11.

## Overview

`AuroraControl.exe` provides a single-instance desktop and system-tray control
panel (`--tray` / `--minimized` starts minimized; settings persist under
`HKCU\Software\AuroraSilicon\AuroraControl`) covering:

- **Automatic & Manual Keyboard Backlight (`KbdAutoLightCore.{c,h}`):**
  Log-lux ambient curve with asymmetric hysteresis (`on_lux = 60`,
  `off_lux = 120`), 2 s exponential smoothing, smooth fade steps, user-idle
  fade-off via `GetLastInputInfo()`, lid and display-off darkening
  (`GUID_CONSOLE_DISPLAY_STATE`, `GUID_LIDSWITCH_STATE_CHANGE`), and live
  F5/F6 or slider manual overrides (with off-latch and 4× ambient-change hold
  release).
- **SMC Telemetry, Fans & Charge Limit:** Live SoC, P-core, E-core, GPU, skin,
  battery, and SSD temperatures, system power (`PSTR`/`PDTR`), battery status,
  fan presets, and battery charge-limit controls.
- **Live CPU Cluster Frequencies:** Queries `\\.\AuroraCpuFreq`
  (`include/AppleCpuFreqPepIoctl.h`).
- **Force Touch Trackpad, Haptics & Fn-Row:** Configures haptic intensity,
  click weight, quiet/force click, tap-to-click, palm rejection, typing DWT,
  and Fn-row behavior across `AppleMtpHid` (`include/AppleMtpHidIoctl.h`) and
  M6 vendor HID feature reports (`VID 0x1209 / PID 0x0001`, usage page `0xFF00`).

### Live-Update Safe Handle Discipline

Per failure mode `K14` in [FAILURE-MODES-kbd-auto-light.md](FAILURE-MODES-kbd-auto-light.md),
`AuroraControl` **never holds open kernel handles across ticks**. It caches
only device interface path strings and opens/IOCTLs/closes per request, and
reads ambient lux via the Windows Sensor API (`ISensorManager` / `SensrSvc`,
with a short-lived `IOCTL_APPLE_AOP_SENSORS_GET_STATE` fallback), so `pnputil`
live driver updates succeed without requiring a reboot.

## Kernel Interfaces Consumed

- **`AppleKbdBacklight`:** `IOCTL_APPLE_KBL_{GET,SET}_BRIGHTNESS`, `IOCTL_APPLE_KBL_ACTIVITY`
- **`AppleAopSensors` (ALS fallback):** `GUID_DEVINTERFACE_APPLE_AOP_SENSORS` / `IOCTL_APPLE_AOP_SENSORS_GET_STATE`
- **`AppleSmcGpio`:** `GUID_DEVINTERFACE_APPLE_SMC` / `IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION` (`0x480008`)
- **`AppleCpuFreqPep`:** `\\.\AuroraCpuFreq` (`include/AppleCpuFreqPepIoctl.h`)
- **`AppleMtpHid`:** `include/AppleMtpHidIoctl.h`

## Layout

- `AuroraControl.c`: Win32 GUI, tray icon, sensor/driver clients, and registry persistence.
- `KbdAutoLightCore.{c,h}`: Pure-C11 host-testable automatic keyboard backlight state machine.
- `tests/KbdAutoLightCoreTests.c`, `tests/run-host-tests.sh`: Host test suite covering `K1`–`K25`.
- `build-macos.sh`: macOS -> Windows ARM64 cross-build script (`llvm-mingw`).

## Build & Test

Cross-build `AuroraControl.exe` on macOS (requires `llvm-mingw`
`aarch64-w64-mingw32-clang` and `llvm-readobj`):

```sh
TOOLCHAINS=/path/to/toolchains apps/AuroraControl/build-macos.sh
# Outputs build/aurora-control/AuroraControl.exe and SHA256SUMS.txt
```

Run host tests (plain + Clang ASan/UBSan; also run by `tools/driver test all`):

```sh
apps/AuroraControl/tests/run-host-tests.sh
```

## Related Docs

- [FAILURE-MODES-kbd-auto-light.md](FAILURE-MODES-kbd-auto-light.md) — Automatic keyboard backlight failure modes (`K1`–`K25`) and verification proofs
- [`drivers/AppleAopSensors/README.md`](../../drivers/AppleAopSensors/README.md) — Ambient light sensor provider
- [`drivers/AppleCpuFreqPep/README.md`](../../drivers/AppleCpuFreqPep/README.md) — CPU frequency & thermal PEP telemetry provider
