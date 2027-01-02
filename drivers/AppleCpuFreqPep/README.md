# AppleCpuFreqPep

Unified multi-SoC Apple Silicon (`M1`–`M6`) boot-start Windows Power Engine
Plug-in (`AppleCpuFreqPep.sys`, registered via `PoFxRegisterPlugin`) providing
CPU cluster DVFS, live Task Manager frequency reporting, C1/C2 Deep WFI idle
states, SMC/PMP thermal throttling, Low Power Mode, DCS/fabric Memory Floor
control, package/adapter Power Budgets, and Modern Standby SoC Sleep Gate
coordination.

## Overview & Subsystems

- **CPU Cluster DVFS & Thermal Throttling (`AppleCpuFreqPep.c`, `AppleCpuFreqCore.{c,h}`):**
  Detects the active SoC from Aura EL2's live ADT at `DriverEntry`, binds the
  matching `APPLE_CPUFREQ_SOC_PROFILE`, parses per-cluster OPP tables
  (`voltage-states*-sram`), drives cluster P-state registers, advertises C1 WFI
  and C2 Deep WFI idle states, and enforces both SMC thermal steps
  (`common/smc/AppleSmcClient.h`) and PMP fast-die limits (`ApplePmpIoctl.h`).
- **Low Power Mode (`AppleLowPowerSwitch.{c,h}`):** Combines Windows Battery
  Saver, Energy Saver, Power Saver plan, and Windows 11 24H2 effective power
  mode (`Best power efficiency`, resolved dynamically for pre-24H2 safety) into
  a single Low Power Mode signal (`LS-1`–`LS-7`).
- **Memory & Fabric Speed Floor (`AppleMemoryFloor.{c,h}`, `AppleMemoryFloorCore.{c,h}`):**
  Coordinates DCS and fabric floor votes across CPU, GPU (`AppleAgxWddm`), ANE
  (`AppleAne`), PMP, and CLPC (`MemFloorMode`: `0` off, `1` voters, `2` follow).
- **Power Budgets (`ApplePowerBudget.{c,h}`, `ApplePowerBudgetCore.{c,h}`):**
  Enforces Low Power Mode package/CPU/GPU ceilings, weak-adapter limits, ANE
  CPU clock floors, and SMC mode notifications using SMC power keys and CPU
  energy counters.
- **SoC Sleep Gate (`AppleSocSleepGateCore.{c,h}`, `include/AppleSocSleepGate.h`):**
  Coordinates Modern Standby deep SoC sleep votes across participating platform
  drivers (`AppleCentauriBus`, `AppleDisplayExt`, `AppleMesaBio`, `AppleNvme`,
  `AppleTso`, etc.) and Aura EL2 `AURASTBY` / `AURASLP` hypercalls.

## Primitive INF, Installation & Supported SoCs

`AppleCpuFreqPep` has **no PnP device node** and loads during early boot
(`StartType = 0`, `LoadOrderGroup = Base`). From `AppleCpuFreqPep.inx`:

- **INF Type:** Architecture-decorated **Primitive INF** (`[DefaultInstall.NT$ARCH$]`, no `[Manufacturer]` section)
- **DriverVer:** `01/01/2027,1.0.0.1` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / Destination:** `System` / `%12%\AppleCpuFreqPep.sys` (`%SystemRoot%\System32\drivers\AppleCpuFreqPep.sys`)
- **Service:** `AppleCpuFreqPep` (`ServiceType = 1`, `StartType = 0`, `ErrorControl = 1`, `LoadOrderGroup = Base`)
- **Installer (`Install-AppleCpuFreqPep.ps1`):** Idempotently stages the signed
  INF/CAT via `pnputil` (respecting `PnpLockdown = 1`), migrates operator DWORD
  overrides (`StandbyWakeDisable`, `FastDieEnable`, `VerboseTrace`,
  `MemFloorMode`, `MemFloorRest`) from legacy per-board `AppleCpuFreq*Pep`
  service keys, and disables legacy keys only after verifying the unified
  boot-start service.

Supported SoC profiles in `AppleCpuFreqCore.c`:

- **M1:** `T8103` (M1), `T6000` (M1 Pro), `T6001` (M1 Max), `T6002` (M1 Ultra)
- **M2:** `T8112` (M2), `T6020` (M2 Pro), `T6021` (M2 Max), `T6022` (M2 Ultra)
- **M3:** `T8122` (M3), `T6030` (M3 Pro), `T6031` (M3 Max), `T6032` (M3 Ultra)
- **M4:** `T8132` (M4), `T6040` (M4 Pro), `T6041` (M4 Max)
- **M5:** `T8142` (M5), `T6050` (M5 Pro), `T6051` (M5 Max)
- **M6:** `T8152` (M6)

## Telemetry Surface & Layout

- **Device surface (`include/AppleCpuFreqPepIoctl.h`):** `\\.\AuroraCpuFreq` (`APPLE_CPUFREQ_DEVICE_TYPE = 0x8A31`)
  - `IOCTL_APPLE_CPUFREQ_PEP_STATUS` (`0x800`): Per-cluster clocks, P-states, idle counts, SMC thermal state, and PMP fast-die telemetry.
  - `IOCTL_APPLE_CPUFREQ_MEMORY_FLOOR_STATUS` (`0x801`): DCS/fabric floor mode, voter/counted words, rail residency, and GPU/ANE attachment.
  - `IOCTL_APPLE_CPUFREQ_POWER_BUDGET_STATUS` (`0x802`): Low Power Mode switches, package/system power, cluster caps, GPU cap, and adapter state.
- **CLI tool:** `tools/cpufreq-status.cpp` queries all three IOCTLs on Windows.
- **Tests:** `tests/AppleCpuFreqCoreTests.c`, `tests/ApplePowerBudgetCoreTests.c`,
  `tests/AppleSocSleepGateCoreTests.c`, `tests/AppleSocSleepMemberTests.c`.

## Build & Test

```sh
# Cross-build AppleCpuFreqPep.sys, AppleCpuFreqPep.inf, and copy Install-AppleCpuFreqPep.ps1:
tools/driver build cpufreq-pep
# or: drivers/AppleCpuFreqPep/build-macos.sh

# Run host tests (plain + Clang ASan/UBSan across all 4 core suites):
tools/driver test cpufreq-pep
# or: drivers/AppleCpuFreqPep/tests/run-host-tests.sh
```

## Related Docs

- [`common/README.md`](../../common/README.md) — Shared `common/adt` and `common/smc` libraries
- [`apps/AuroraControl/README.md`](../../apps/AuroraControl/README.md) — Companion UI consuming `\\.\AuroraCpuFreq`
