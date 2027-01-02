# AuroraFanControl

Cross-platform `.NET 10` / Avalonia 11 (`v0.2.0`) desktop utility for Apple
Silicon fan control, battery charge limiting, and live thermal, power, battery,
and throttle monitoring.

## Overview

`AuroraFanControl` provides a rich GUI (plus a headless `--smcdump` probe) with
pluggable OS SMC backends selected automatically by `Services/SmcFactory.cs`:

- **Windows (`Services/SmcClient.cs` — `WindowsSmc`):** Connects to
  [`AppleSmcGpio`](../../drivers/AppleSmcGpio/README.md) (`ACPI\NTAS0052`) on
  `GUID_DEVINTERFACE_APPLE_SMC` (`7f3ea6f2-96a4-4c0f-b6a8-2a8a55e0be26`) via
  `IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION` (`0x480008`, v3 diagnostic struct:
  `GET_STATUS`, `READ_KEY`, `GET_KEY_INFO`, `SET_FAN_TARGET`, `SET_FAN_AUTO`,
  `GET_KEY_BY_INDEX`, `SET_CHARGE_LIMIT`). Writes are clamped by the kernel
  driver to firmware safety bounds.
- **macOS (`Services/MacSmc.cs` — `MacSmc`):** Connects directly to Apple's
  `AppleSMC` IOKit user client (`SMCKeyData_t`, `KERNEL_INDEX_SMC = 2`) for
  native macOS UI development and telemetry cross-checks (reads work as a normal
  user; writes require root).
- **Other OS (`NullSmc`):** Opens cleanly and reports SMC unavailable.

## Layout

- `AuroraFanControl.csproj`: `.NET 10` (`net10.0`), `Avalonia 11.3.17`, `CommunityToolkit.Mvvm 8.3.2`; configures single-file self-contained publishing when targeting `win-arm64` or `win-x64`.
- `Program.cs`: Entry point and `--smcdump` headless SMC directory/sensor/fan probe.
- `Services/`: `ISmc.cs`, `SmcFactory.cs`, `SmcClient.cs`, `MacSmc.cs`, `FanPreset.cs`, `SensorCatalog.cs`, `PowerCatalog.cs`.
- `ViewModels/`: `MainViewModel.cs`, `FanViewModel.cs`, `SensorViewModel.cs`, `CategoryTempViewModel.cs`, `PowerViewModel.cs`, `BatteryViewModel.cs`, `ThrottleViewModel.cs`.
- `Views/`: `MainWindow.axaml`, `MainWindow.axaml.cs`.
- `app.manifest`, `App.axaml*`, `Converters.cs`.

## Build & Run

Requires the `.NET 10 SDK`.

Publish a self-contained single-file Windows ARM64 executable:

```sh
dotnet publish apps/AuroraFanControl/AuroraFanControl.csproj \
  -c Release -r win-arm64
```

Run natively on macOS for UI work or run the headless SMC probe:

```sh
dotnet run --project apps/AuroraFanControl/AuroraFanControl.csproj
dotnet run --project apps/AuroraFanControl/AuroraFanControl.csproj -- --smcdump
```

## Related Docs

- [`drivers/AppleSmcGpio/README.md`](../../drivers/AppleSmcGpio/README.md) — Windows SMC transport driver (`ACPI\NTAS0052`)
- [`common/README.md`](../../common/README.md) — Shared `common/smc` diagnostic protocol
