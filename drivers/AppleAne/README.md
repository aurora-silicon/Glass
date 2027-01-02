# AppleAne

WDDM 2.6 MCDM (`ComputeOnly`) Neural Processing Unit (NPU) miniport driver
(`AppleAne.sys`) and CLI test tool (`ane-test.exe`) for the Apple Neural Engine
(ANE).

## Overview

`AppleAne.sys` registers with `dxgkrnl.sys` as a Compute-Only MCDM adapter so
Windows 11 DXCore and Task Manager expose the Apple Neural Engine natively as
`NPU 0`, while driving real ANE silicon through RTKit/IPC and tracking actual
hardware inference time on WDDM Node 0 fences.

- **Custom device class (`ComputeAcceleratorA`):** `AppleAne.inx` uses
  `Class = ComputeAcceleratorA` (`{a7c4e812-3ff6-48d2-9f97-c8a7004be10c}`) with
  `DXCoreAttributes = {D46140C4-ADD7-451B-9E56-06FE8C3B58ED}`
  (`DXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU`). `dxgkrnl.sys` recognizes MCDM devices
  by the 18-character `"ComputeAccelerator"` class-name prefix while the
  distinct `ClassGuid` avoids HWiNFO ARM64 v8.60 null-pointer crashes on
  non-Qualcomm devices under `GUID_DEVCLASS_COMPUTEACCELERATOR`.
- **ISP peer interface (`\Callback\AuroraAnePeerV1`):** Exposes the kernel peer
  contract in [`common/ane/AppleAnePeer.h`](../../common/ane/AppleAnePeer.h) so
  `AppleIsp` firmware can execute ML noise reduction (MLVNR) networks directly
  on the ANE.
- **Memory floor coordination:** Reports ANE activity to `AppleCpuFreqPep` via
  `include/AppleMemoryFloorInterface.h`.

## Hardware / ACPI IDs & Supported SoCs

From `AppleAne.inx`:

- **DriverVer:** `01/01/2027,0.2.19.1` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `ComputeAcceleratorA` / `StartType = 3` (demand start, WDM + `displib.lib`)
- **Hardware IDs:** `ACPI\AURAANE0`, `ACPI\AURA8145`, `ACPI\AURA6035`, `ACPI\AURA815A`, `ROOT\APPLEANE`

Live-ADT discovery (`AppleAneAdt.h`) resolves `/arm-io/ane*`, `/arm-io/dart-ane*`,
`/arm-io/pmgr` (and PMGR2 PSD/post-office windows on `T8152`), failing closed on
unsupported or unknown silicon (`AneLookupProfileBySoc`):

| SoC | Chip ID | Generation | ANE Type |
| --- | --- | --- | --- |
| M3 Pro | `0x6030` | H15 | `0x0C0` |
| M3 Max | `0x6031` / `0x6034` | H15 | `0x0E0` |
| M5 | `0x8142` | H17 | `0x210` |
| M5 Pro / Max | `0x6050` / `0x6051` | H17 | `0x220` |
| M6 | `0x8152` | H18 | `0x310` |

## Device Surface & Architecture

- **Device path:** `\\.\AppleAne` (`FILE_DEVICE_APPLE_ANE = 0x8145`, defined in `AppleAneIoctl.h`)
- **IOCTLs:** `IOCTL_ANE_GET_CAPS` (`0x800`), `IOCTL_ANE_LOAD_PROGRAM` (`0x801`),
  `IOCTL_ANE_EXECUTE` (`0x802`), `IOCTL_ANE_UNLOAD_PROGRAM` (`0x803`),
  `IOCTL_ANE_POWER_CYCLE` (`0x804`), `IOCTL_ANE_INIT` (`0x805`),
  `IOCTL_ANE_READ_FWLOG` (`0x806`).
- **WDDM MCDM paths:** `D3DKMTEscape` private envelope (`ANE_ESCAPE_MAGIC = 'ANE1'`)
  forwards `IOCTL_ANE_*` through DXCore; Node 0 DMA submit private data
  (`ANE_SUBMIT_MAGIC = 'ANES'`) executes loaded programs under tracked WDDM
  fences for Task Manager utilization.

### Layout

- `AppleAneMcdm.c`: WDDM 2.6 ComputeOnly miniport shell, DXCore/fence worker, and SMC reporting.
- `AppleAne.c`, `AppleAneHw.h`: ANE hardware lifecycle, PMGR/CE/DAPF/DART SID 0 setup, iBoot `__TEXT`/`__DATA` snapshots, 8-channel ring IPC, idle power-off, and ISP peer server.
- `AppleAneAdt.h`: Pure-C11 live-ADT MMIO/DART/PMGR discovery and fail-closed SoC classification.
- `AppleAneIoctl.h`: Shared kernel/user IOCTL and WDDM escape/submit ABI.
- `tools/ane-test.c`: Windows ARM64 CLI test/diagnostic utility (`ane-test.exe`).
- `tests/`: Host tests for idle power-off (`AppleAneIdleTests.c`), MCDM fence state machine (`AppleAneFenceTests.c`), and ADT profile classification (`AppleAneProfileTests.c`).

## Build & Test

Cross-build `AppleAne.sys`, `AppleAne.inf`, and `ane-test.exe` on macOS:

```sh
tools/driver build ane
# or directly:
drivers/AppleAne/build-macos.sh
```

Run host tests:

```sh
tools/driver test ane
# or directly:
drivers/AppleAne/tests/run-host-tests.sh
python3 -m unittest tests/test_media_npu_adt_unification.py
```

## Related Docs

- [`common/ane/AppleAnePeer.h`](../../common/ane/AppleAnePeer.h) — ANE/ISP peer MLVNR interface contract
- [`common/README.md`](../../common/README.md) — Shared libraries (`common/adt`, `common/ane`, `common/smc`)
