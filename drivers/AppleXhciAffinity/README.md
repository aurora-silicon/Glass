# AppleXhciAffinity

Unified `M1`–`M6` **INF-only** Windows Extension driver package
(`Class = Extension`) that configures interrupt affinity for Microsoft's inbox
`USBXHCI` driver on `ACPI\PNP0D15` USB host controllers.

## Overview

`AppleXhciAffinity` installs no `.sys` binary and registers no service. Instead,
its hardware `AddReg` section writes `Interrupt Management\Affinity Policy`
values onto `ACPI\PNP0D15` devnodes to steer xHCI interrupts onto Cluster 0
efficiency/mid cores (CPUs `0..1`, `KAFFINITY = 0x03`), keeping USB interrupt
handling off performance cores across all 8-to-24-core Apple Silicon topologies
(from 2-E-core M1 Pro/Max/Ultra through M6).

## Hardware / ACPI IDs & INF Contract

From `AppleXhciAffinity.inx` and `AppleXhciAffinity.cdf`:

- **DriverVer:** `12/26/2026,0.2.0.0` (`PnpLockdown = 1`)
- **Class / ClassGuid:** `Extension` / `{E2F84CE7-8EFA-411C-AA69-97454CA4CB57}`
- **ExtensionId:** `{1D3A6136-BDEB-452D-BDA5-8880F7EC869A}`
- **Hardware ID:** `ACPI\PNP0D15` (target `NTARM64.10.0...26100`)
- **Interrupt Policy (`HKR,"Interrupt Management\Affinity Policy"`):**
  - `DevicePolicy = 4` (`IrqPolicySpecifiedProcessors`)
  - `DevicePriority = 2` (`IrqPriorityNormal`)
  - `AssignmentSetOverride = 03,00,00,00,00,00,00,00` (CPUs `0..1`)

## Layout

- `AppleXhciAffinity.inx`: Extension INF template (`$ARCH$` stamped to `ARM64` during packaging).
- `AppleXhciAffinity.cdf`: SHA-256 catalog definition file targeting `10.0_ARM64`.
- `validate-package.py`: Fail-closed static validator checking extension class, GUIDs, HWID, policy values, and absence of unexpected files.
- `tests/test_package.py`: Python `unittest` suite exercising `validate-package.py`.

## Package & Test

`AppleXhciAffinity` has a `package` entry in `tools/driver` (no `build` or
`test` subcommand):

```sh
# Stamp INF, stage CDF, and run fail-closed static validation:
tools/driver package xhci-affinity
# (outputs build/apple-xhci-affinity-package/ with PACKAGE-STATIC-VALIDATION.json;
#  generate/sign AppleXhciAffinity.cat via `tools/driver sign` before deployment)

# Run validator unit tests:
python3 -m unittest drivers/AppleXhciAffinity/tests/test_package.py
```
