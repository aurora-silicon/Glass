# AppleSmcSensors

KMDF 1.33 + Virtual HID Framework (VHF) + ACPI OperationRegion driver
(`AppleSmcSensors.sys`) exposing Apple Silicon SMC thermal and electrical/power
telemetry to Windows 11.

## Overview

`AppleSmcSensors.sys` polls live SMC telemetry via
[`AppleSmcGpio`](../AppleSmcGpio/README.md)'s `GUID_DEVINTERFACE_APPLE_SMC`
diagnostic interface (using `common/smc/AppleSmcClient.h` so live updates of
`AppleSmcGpio` release handles cleanly) and decodes IEEE-754 sensor values with
pure integer arithmetic (zero floating-point instructions in kernel mode).

It exposes telemetry through three Windows surfaces:

1. **VHF HID Sensor Collection V2 (`USAGE_PAGE 0x20`, `USAGE 0x0001`):** Bound
   by Windows' inbox `SensorsHid.dll` to publish **8 live thermal sensors** plus
   **1 custom electrical/power/voltage/current sensor** to Device Manager ->
   Sensors and the Windows Sensor API.
2. **ACPI OEM OperationRegion (`0x80`):** Registers `SmcsAcpiOpRegionHandler`
   via `RegisterOpRegionHandler` strictly on genuine ACPI-enumerated PDOs
   (skipped on `ROOT\` devnodes) to back native ACPI ThermalZones `TZ00`–`TZ07`
   (offsets `0x00`–`0x1C`, tenths of Kelvin -> WMI `MSAcpi_ThermalZoneTemperature`)
   along with read-only mirrored values at `0x20` (lid open), `0x24` (system
   power in mW), and `0x28` (thermal pressure `mTPL`).
3. **Diagnostic IOCTL (`AppleSmcSensorsIoctl.h`):** Exposes
   `IOCTL_APPLE_SMC_SENSORS_GET_SNAPSHOT` on `GUID_DEVINTERFACE_APPLE_SMC_SENSORS`.

> **Lid switch ownership note:** Although `AppleSmcSensors` mirrors `MSLD` into
> its diagnostic snapshot and ACPI OpRegion offset `0x20` (and its INF display
> string mentions Lid), the native Windows Lid Switch device
> (`GUID_DEVICE_LID` / `IOCTL_GET_SYS_BUTTON_EVENT` used by the Windows power
> manager for lid-close sleep and wake) lives in
> [`AppleSmcButtons`](../AppleSmcButtons/README.md) (`ACPI\NTAS0054`).

## Hardware / ACPI IDs & Supported SoCs

From `AppleSmcSensors.inx`:

- **DriverVer:** `01/01/2027,1.0.7.0` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `System` / `StartType = 3` (demand start, KMDF 1.33, `LowerFilters = vhf`)
- **Hardware IDs:** `ACPI\AURA8155`, `ROOT\APPLESMCSENSORS`

`AppleSmcSensorsCore.h` provides canonical multi-SoC (`M1`–`M6`) temperature
and electrical SMC key fallback tables (excluding boot-latched peak-hold keys
`Tf06`/`Tf16`/`Tf36`/`Tf46`) and a per-SMC-session-epoch 3-state key cache
(`UNKNOWN` / `RESOLVED` / `ABSENT`) so desktops/iMacs without laptop-only keys
skip absent keys cleanly without poisoning keys on transient transport errors.

## Architecture / Layout

- **IOCTL surface (`AppleSmcSensorsIoctl.h`):**
  - `GUID_DEVINTERFACE_APPLE_SMC_SENSORS` (`{7B8E4C1A-9F2D-4E53-A1C6-881550000001}`)
  - `IOCTL_APPLE_SMC_SENSORS_GET_SNAPSHOT` (`FILE_DEVICE_APPLE_SMC_SENSORS = 0x8155`, function `0x800`)
- `AppleSmcSensors.c`: KMDF lifecycle, 1 Hz poll worker, ACPI OpRegion `0x80` registration/handler, and VHF integration.
- `AppleSmcSensorsHid.{c,h}`: HID Sensor Collection V2 report descriptor and feature/input report formatting.
- `AppleSmcSensorsCore.h`: Pure-C11 key catalog, session-epoch cache, and `mTPL` decoder.
- `tests/AppleSmcSensorsCoreTests.c`: Host test suite for `AppleSmcSensorsCore.h`.

## Build & Test

Cross-build `AppleSmcSensors.sys` and `AppleSmcSensors.inf` on macOS (links
`vhfkm.lib` and `oprghdlr.lib`):

```sh
tools/driver build smc-sensors
# or directly:
drivers/AppleSmcSensors/build-macos.sh
```

Run host tests (plain + Clang ASan/UBSan):

```sh
tools/driver test smc-sensors
# or directly:
drivers/AppleSmcSensors/tests/run-host-tests.sh
```

## Related Docs

- [`drivers/AppleSmcGpio/README.md`](../AppleSmcGpio/README.md) — Underlying SMC transport (`ACPI\NTAS0052`)
- [`drivers/AppleSmcButtons/README.md`](../AppleSmcButtons/README.md) — Windows Lid Switch (`GUID_DEVICE_LID`) and power button driver (`ACPI\NTAS0054`)
- [`common/README.md`](../../common/README.md) — Shared `common/smc` client library
