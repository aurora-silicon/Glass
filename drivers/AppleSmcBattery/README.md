# Apple SMC Battery Driver

ARM64 `battc.sys` miniport (`AppleSmcBattery.sys`, `DriverVer
01/01/2027,0.5.6.0`) for battery telemetry read from the Apple SMC across
M1–M6 MacBooks. The driver binds `ACPI\NTAS0053` (`\_SB.BAT0`, empty `_CRS`)
and consumes the `GUID_DEVINTERFACE_APPLE_SMC` interface published by
[`AppleSmcGpio`](../AppleSmcGpio/README.md) (`ACPI\NTAS0052`) through
[`common/smc/AppleSmcClient.h`](../../common/smc/AppleSmcClient.h); it owns no
mailbox or SRAM resources itself.

## Status and Behavior

- **Hardware-verified across M1–M6 MacBooks:** Publishes live charge percentage,
  AC/charging state, voltage, current, and temperature to Windows via
  `AppleSmcGpio` and `battc.sys`.
- **Transport routing:** Early bring-up hit a `msgpioclx` limitation where
  `IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION` (`0x00480008`) was rejected with
  `STATUS_INVALID_DEVICE_REQUEST` on device-interface handles. Since
  `AppleSmcGpio 0.3.0.0`, `AppleSmcGpio` serves the diagnostic IOCTL directly
  via a WDM `IRP_MJ_DEVICE_CONTROL` preprocess ahead of GpioClx on
  `GUID_DEVINTERFACE_APPLE_SMC` handles. `AppleSmcBatteryLink.c` still
  classifies `STATUS_INVALID_DEVICE_REQUEST` as `TRANSPORT_UNROUTABLE`
  (`0x2000`) if paired with a pre-`0.3.0.0` `AppleSmcGpio`.
- **Live-update handle release (`0.5.6.0`):** Uses `common/smc/AppleSmcClient.h`
  (`AppleDeviceHandle.h`) so the driver releases its SMC handle when Windows
  updates `AppleSmcGpio` live and reopens the new instance on the next poll
  (re-verifying cached key widths via `SessionEpoch`).
- **Power, responsiveness, and PnP safety:**
  - Battery IOCTLs reach `battc.sys` as raw IRPs via WDM preprocess (`0.5.2.0`)
    so query-remove / live driver updates never hang PnP; the default KMDF
    queue stays parallel and non-power-managed.
  - Display-on polling includes a 500 ms fast probe of AC/charge keys
    (`0.5.5.1`) for prompt MagSafe/USB-C plug notification, while display-off
    polling backs off to 5 minutes above 20% charge without registry writes so
    Modern Standby / Aura SoC sleep is not blocked (`0.5.3.0`).
  - `B0RM` byte order is derived from firmware `BCF0` (`0.5.1.0`), and a
    battery withdrawn after deep-sleep staleness is re-published on the next
    valid poll (`0.5.5.0`).
- SMC decoding, report publication, stale-report policy, link-failure
  classification, and concurrent query planning are host-tested.
- The driver withdraws the battery whenever required keys are missing, the SMC
  link closes, or a report ages past `NTASI_SMC_BATTERY_STALE_LIMIT_MS`.

## Data and Safety Policy

The driver opens `AppleSmcGpio` with `FILE_READ_DATA` only and reads SMC keys
strictly via `GET_STATUS` / `GET_KEY_INFO` / `READ_KEY`. It exposes no SMC
write route and does not change charge limits or platform power policy.
Capacity, voltage, current, temperature, AC, and charging state are published
only after passing width, unit, and consistency checks.

## Layout

- `AppleSmcBattery.c`, `.h`, `.inx`: `battc`/KMDF integration, WDM preprocess,
  callbacks, and poll thread.
- `AppleSmcBatteryLink.c`, `.h`: `AppleSmcClient` wrapper, `SessionEpoch`
  tracking, and bounded SMC queries.
- `AppleSmcBatteryCore.c`, `.h`: key decoding and battery report construction.
- `AppleSmcBatteryPlan.c`, `.h`: polling cadence and publication/staleness
  policy.
- `AppleSmcBatteryTelemetry.h`, `.layout.json`: versioned diagnostics on the
  driver software key.
- `build-macos.sh`, `AppleSmcBattery.vcxproj`, `verify-windows-abi.sh`: ARM64
  cross-build and ABI check.
- `tests/`: decode, publication, concurrency, telemetry, ABI, and source
  freshness contracts (`run-host-tests.sh`).

Telemetry distinguishes an unopened link, missing keys, a blocked poll, a
stopped scheduler, stale refusals, `TRANSPORT_UNROUTABLE`, and notification
failures. Read all matching driver-class instances and compare `DriverVersion`;
old install keys are not automatically removed.

## Build and Test

```sh
sh drivers/AppleSmcBattery/tests/run-host-tests.sh
drivers/AppleSmcBattery/build-macos.sh
tools/driver package smc-battery
tools/driver verify smc-battery
```

Key meanings follow Asahi's `macsmc-power` implementation and the Windows
battery class contracts. Code is MIT.
