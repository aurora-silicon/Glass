# AppleDisplayExt

KMDF 1.33 kernel driver (`AppleDisplayExt.sys`) and CLI diagnostic helper
(`dispext_ctl.exe`) for Apple Silicon external DisplayPort / HDMI coprocessors
(`dcpext0`–`dcpext3`).

## Overview

`AppleDisplayExt.sys` drives Apple's external Display Coprocessor (`dcpext`)
engines over RTKit and AFK/EPIC (`common/dcp/`, `drivers/AppleRtkit/`) to
provide external monitor output across USB-C DisplayPort Alt Mode, USB4/TB
DisplayPort tunneling, and HDMI:

- **Cross-driver coordination:** Communicates with `\Device\AppleTypeC` (and
  `AppleUsb4` for tunneled DP) to coordinate DP Alt Mode PHY/AUX/AUSPLL/DPXBAR
  routing and hotplug notifications, signals external display audio state and
  tunables to [`AppleDpAudio`](../AppleDpAudio/README.md) via
  `common/dcp/AppleDcpExtBridge.h`, and participates in Modern Standby
  coordination via `include/AppleSocSleepGate.h`.
- **Indirect display backend:** Exposes per-port device handles
  (`\\.\AppleDisplayExt\<port>`, up to 4 ports) with status, mode-setting,
  SDR/HDR10 color configuration, `METHOD_IN_DIRECT` frame presentation, and
  overlapped hotplug event waiting for
  [`AppleDisplayExtIdd`](../AppleDisplayExtIdd/README.md) (granted `LS` /
  `LocalService` read/write access in `AppleDisplayExt.inx`).
- **Live-update handover:** Preserves active `dcpext` sessions across zero-reboot
  driver updates (`AppleDisplayExtHandoverCore.{c,h}`).

## Hardware / ACPI IDs & Supported SoCs

From `AppleDisplayExt.inx`:

- **DriverVer:** `01/02/2027,0.1.37.1` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `System` / `StartType = 3` (demand start, KMDF 1.33)
- **Hardware IDs:** `ACPI\AURA8181`, `ROOT\AURA8181`
- **Device Security:** `D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;LS)`

Hardware discovery (`AppleDisplayExtAdtCore.{c,h}`) is strictly live-ADT driven
and fail-closed across Apple Silicon SoCs:

- Zero hardcoded per-SoC physical-address or SID fallbacks.
- Classifies `dart-dcpext` and `dart-dispext` explicitly
  (`DispExtDartT8020`, `DispExtDartT6000`, `DispExtDartT8110`, `DispExtDartGen3`)
  and requires explicit SID resolution for both DARTs.

## Architecture / Layout

- **Device surface (`AppleDisplayExtIoctl.h`):** `\\.\AppleDisplayExt` (and `\\.\AppleDisplayExt\<port>`)
  - `IOCTL_APPLE_DISPEXT_GET_STATUS` (`0x801`), `SET_MODE` (`0x802`),
    `PRESENT_FRAME` (`0x803`, `METHOD_IN_DIRECT`), `TEST_PATTERN` (`0x804`),
    `RECONNECT` (`0x805`), `GET_COLOR_INFO` (`0x806`), `SET_COLOR_CFG` (`0x807`),
    `GET_HW_DIAG` (`0x808`), `SELECT_PORT` (`0x809`), `WAIT_EVENT` (`0x80A`).
- **Kernel & portable cores:** `AppleDisplayExt.c`, `AppleDisplayExtAdtCore.{c,h}`,
  `AppleDisplayExtSleepCore.{c,h}`, `AppleDisplayExtHandoverCore.{c,h}`,
  `AppleDisplayExtIoctl.h`.
- **CLI utility:** `dispext_ctl.c` (`dispext_ctl.exe`: `status`, `pattern`, `reconnect`, `typec`, `install-root`).
- **Tests:** `tests/AppleDisplayExt{Adt,Handover,Sleep}CoreTests.c`.

## Build, Package & Test

```sh
# Cross-build AppleDisplayExt.sys, AppleDisplayExt.inf, and dispext_ctl.exe:
tools/driver build display-ext
# or: drivers/AppleDisplayExt/build-macos.sh

# Build & stage package:
tools/driver package display-ext

# Run host tests (plain + ASan/UBSan for sleep, ADT, and handover cores):
tools/driver test display-ext
# or: drivers/AppleDisplayExt/tests/run-host-tests.sh
```

## Related Docs

- [`drivers/AppleDisplayExtIdd/README.md`](../AppleDisplayExtIdd/README.md) — UMDF / IddCx 1.10 indirect display frontend
- [`drivers/AppleDpAudio/README.md`](../AppleDpAudio/README.md) — External DisplayPort / HDMI audio driver
- [`common/dcp/README.md`](../../common/dcp/README.md) — Shared DCP RTKit/AFK/iBoot/DPTX/AV-audio cores
