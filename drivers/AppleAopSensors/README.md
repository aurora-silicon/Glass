# AppleAopSensors

KMDF 1.33 + Virtual HID Framework (VHF) Always-On Processor (AOP) sensors hub
driver (`AppleAopSensors.sys`) exposing Apple Silicon laptop/desktop AOP
sensors natively to Windows 11.

## Overview

`AppleAopSensors.sys` publishes a single VHF HID Sensor Collection V2
(`USAGE_PAGE 0x20`, `USAGE 0x0001`), which Windows' inbox `SensorsHid.dll`
binds automatically to expose up to six sensors through the Windows Sensor API:

1. **Lid / Hinge Angle (`las`):** `Windows.Devices.Sensors.HingeAngleSensor`
2. **3D Accelerometer (`accel`):** `Windows.Devices.Sensors.Accelerometer`
3. **3D Gyrometer (`gyro`):** `Windows.Devices.Sensors.Gyrometer`
4. **Device Orientation (`devmotion6`):** `Windows.Devices.Sensors.OrientationSensor`
5. **Ambient Light + CCT (`als`):** `Windows.Devices.Sensors.LightSensor`
   (Redbird, CT817, and FireFish2 models; also consumed by
   [`AuroraControl`](../../apps/AuroraControl/README.md) for auto keyboard backlight)
6. **AOP Board Temperature (`als-temp`):** Environmental Temperature Sensor

### Direct MMIO vs. Brokered Transport

- **Direct MMIO mode:** When `_CRS` supplies 4 MMIO windows (AOP ASC + Mailbox,
  AOP SRAM, DART-AOP, and AOP Setup Mailbox), `AppleAopSensors.sys` maps DMA
  buffers into DART-AOP SID 0/1 and drives RTKit/AFK/EPIC endpoints directly.
- **Brokered mode (`T8152` / `J804` and shared-AOP configs):** When `_CRS` has
  0 MMIO windows (because `AppleAopAudio` owns the AOP coprocessor), the driver
  routes EPIC sensor requests through `\Device\AppleAopBroker` with a
  PnP-removal-safe fallback on `GUID_DEVINTERFACE_APPLE_AOP_AUDIO`
  (`common/pnp/AppleDeviceHandle.h`).
- **Calibration:** Reads per-machine accelerometer/gyrometer factory
  calibration from live Aura EL2 ADT (`common/adt/AppleAdtWin.h`) and loads
  optional ALS calibration from
  `\SystemRoot\System32\drivers\aurora-firmware\apple\<board>-aop-als-cal.bin`
  (or `aop-als-cal.bin`).

## Hardware / ACPI IDs & INF Contract

From `AppleAopSensors.inx`:

- **DriverVer:** `$DRIVERVER$` (stamped with prefix `1.0` during `build-macos.sh`, `PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `System` / `StartType = 3` (demand start, KMDF 1.33, `LowerFilters = vhf`)
- **Hardware ID:** `ACPI\AURA8156` (`\_SB.AOPS`)

## Architecture / Layout

- **Diagnostic IOCTL (`AppleAopSensorsIoctl.h`):**
  - Device interface: `GUID_DEVINTERFACE_APPLE_AOP_SENSORS` (`{A8156F20-7C4E-4B19-9D21-6E8F4A12C301}`)
  - `IOCTL_APPLE_AOP_SENSORS_GET_STATE` (`FILE_DEVICE_APPLE_AOP_SENSORS = 0x8156`, function `0x800`) returning `APPLE_AOP_SENSORS_STATE` (boot stage, discovered/valid service bitmasks, calibration flags, ALS model, live readings, and sample counters).
- `AppleAopSensors.c`: PnP/power lifecycle, direct RTKit/AFK/EPIC vs brokered transport, live-ADT calibration discovery, and sensor polling.
- `AppleAopSensorsHid.{c,h}`: HID Sensor Collection V2 report descriptor and VHF feature/input report handlers.

## Build

Cross-build `AppleAopSensors.sys` and `AppleAopSensors.inf` on macOS (links
`vhfkm.lib`):

```sh
tools/driver build aop-sensors
# or directly:
drivers/AppleAopSensors/build-macos.sh
```

`AppleAopSensors` does not currently have a standalone `tests/` host suite.

## Related Docs

- [`drivers/AppleAopAudio/README.md`](../AppleAopAudio/README.md) — Shared AOP audio driver and sensor broker
- [`apps/AuroraControl/README.md`](../../apps/AuroraControl/README.md) — Consumes ALS lux for automatic keyboard backlight
