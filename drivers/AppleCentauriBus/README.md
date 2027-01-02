# AppleCentauriBus

KMDF exclusive ACPI bus owner (`AppleCentauriBus.sys`) for Apple's N1
("Centauri") Wi-Fi 6/7 + Bluetooth wireless silicon on M5 and M6 Macs.

## Overview

Project Mu grants `AppleCentauriBus` exclusive ownership of the N1 PCIe
host-controller resources (excluding it from `pci.sys` / MCFG enumeration) so
the driver owns PCIe link bring-up, DART IOMMU SID 0, FTAB firmware loading and
SHA-256 authentication, power transitions, and Wi-Fi interrupt routing. Once
initialized, it enumerates two normal PnP child PDOs that expose read-only PCI
identity (`BUS_INTERFACE_STANDARD`), platform DMA/lifecycle
(`CEN_PLATFORM_INTERFACE`), and interrupt (`CEN_INTERRUPT_INTERFACE`)
interfaces:

- **Function 0 (instance `1`):** `AURORA\N1ALPHA` — bound by [`AppleCentauriWifi`](../AppleCentauriWifi/README.md)
- **Function 1 (instance `2`):** `AURORA\N1BETA` — bound by [`AppleCentauriBluetooth`](../AppleCentauriBluetooth/README.md)

## Hardware / ACPI IDs & Supported SoCs

From `AppleCentauriBus.inx`:

- **DriverVer:** `01/01/2027,0.2.14.1` (`PnpLockdown = 1`)
- **Class / StartType:** `System` / `StartType = 3` (demand start, KMDF)
- **Hardware ID:** `ACPI\AURA8130`
- **Device Security:** `D:P(A;;GA;;;SY)(A;;GA;;;BA)` (`DeviceCharacteristics = 0x100`)

### Live-ADT 6-Window Validation (`AppleCentauriBusAdt.h`)

`AppleCentauriBus` validates all 6 ACPI `_CRS` MMIO windows against the live
Aura EL2 Apple Device Tree (`/arm-io/apcie`, `/arm-io/dart-apcie0`, and
`pci-bridge0/function-perst` GPIO phandle) via `AppleCentauriAdtDiscoverWindows`
and `AppleCentauriValidateCrsWindows` across N1-capable SoCs:

| Slot | Window | Size | ADT Source |
| --- | --- | --- | --- |
| `0` | ECAM | `0x200000` | `/arm-io/apcie` `reg[0]` |
| `1` | DART | `0x20000` | `/arm-io/dart-apcie0` `reg[0]` (`>= 128 KiB`; 16 KiB Broadcom DARTs fail closed) |
| `2` | PORT | `0x4000` | `/arm-io/apcie` `reg[8]` (Gen2) / `reg[10]` (Gen3) |
| `3` | PHY | `0x1000` | `/arm-io/apcie` `reg[10]` (Gen2) / `reg[12]` (Gen3) |
| `4` | PAD | `0x4` | `function-perst` GPIO phandle + `pin * 4` |
| `5` | BAR | `0x600000` | `/arm-io/apcie` PCIe `ranges` (`flags = 0x02000000`, `pci = 0x80000000`) |

Supported N1 SoC baselines:

- **M5 (`T8142`):** `j813`, `j815`, `j704` (Gen2 APCIE/DART)
- **M5 Pro / Max (`T6050` / `T6051`):** `j714s`, `j716s`, `j714c`, `j716c`, `k114s`, `k116s`, `k114c`, `k116c` (Gen2 APCIE/DART)
- **M6 (`T8152`):** `j804` (Gen3 APCIE/DART, `CEN_CORE_PROFILE_GEN3`)

Broadcom Macs (`M1`–`M4`) and mismatched/spoofed `_CRS` layouts fail closed.

## Firmware & Power Management

- **Firmware loading (`<board>-ftab.bin`):** Loads
  `\SystemRoot\System32\drivers\aurora-firmware\apple\centauri\<board>-ftab.bin`
  (staged from user-extracted vendorfw by `tools/stage-aurora-vendorfw.ps1`,
  with legacy `\SystemRoot\System32\drivers\AppleN1-25G76.ftab` fallback on
  J813) and checks its SHA-256 against the provisioned `FirmwareSha256`
  (`32`-byte `REG_BINARY`) device parameter via CNG (`bcrypt`). No proprietary
  firmware or default hash is bundled in this repository.
- **S0ix / Modern Standby:**
  - Light S0ix (`WarmSuspended`) keeps the N1 alive across display-off and
    verifies hardware liveness on `BusD0Entry`.
  - Deep Modern Standby SoC sleep (`StandbyClamped`) coordinates with
    [`AppleCpuFreqPep`](../AppleCpuFreqPep/README.md) via
    `include/AppleSocSleepGate.h` and child `StandbyQuiet` callbacks to quiesce
    radios, disable DART SID 0, and clamp the link before SoC sleep.
  - Optional idle link power-saving is gated behind `AppleCentauriBusLinkPower = 1`
    on the device registry key.
- **Hibernate (S4):** `BusD0Exit` clamps the N1 and drains DMA before the
  hibernation image is written; `BusD0Entry` reloads the chip cleanly on resume
  (while `BusRelease` preserves live Aura cold handoff when verified).

## Build, Verify & Test

`AppleCentauriBus` has no standalone `build-macos.sh`; it is built, verified,
and tested as part of the Centauri stack via `tools/driver`:

```sh
# Cross-build AppleCentauriBus.sys, AppleCentauriWifi.sys, and AppleCentauriBluetooth.sys:
tools/driver build centauri-wireless
# or: tools/driver build centauri-platform

# Static/package verification:
tools/driver verify centauri-wireless

# Host E2E tests:
tools/driver test centauri-platform
tools/driver test centauri-wireless
```

Decode persisted start telemetry with:

```sh
python3 tools/decode-centauri-bus-start.py <start.bin>
```

## Related Docs

- [`../AppleCentauriCommon/BUS.md`](../AppleCentauriCommon/BUS.md) — Exclusive N1 bus ownership, failure model, and interrupt/link power design
- [`../AppleCentauriWifi/README.md`](../AppleCentauriWifi/README.md) — Child Wi-Fi function driver (`AURORA\N1ALPHA`)
- [`../AppleCentauriBluetooth/README.md`](../AppleCentauriBluetooth/README.md) — Child Bluetooth function driver (`AURORA\N1BETA`)
