# Shared Portable & Kernel Libraries (`common/`)

Shared C libraries compiled directly into Glass kernel drivers, user-mode
utilities, and host test suites. None of the directories under `common/` is a
standalone installable Windows driver; each provides a single source of truth
for cross-driver protocols, hardware register models, live-ADT parsing, or
Windows PnP/live-update primitives.

## Library Index (13 Libraries)

| Library | Key Files | Purpose | Primary Consumers | Host Test Command |
| --- | --- | --- | --- | --- |
| **`acpi/`** | `agx_dsd.{c,h}` | Portable ACPI `_DSD` package parser and bounds/value validator | `AppleAgxWddm`, `AppleMcaAudio`, `AppleSmcGpio` | Exercised via consumer suites |
| **`adt/`** | `AppleAdtCore.h`, `AppleAdtWin.h` | Zero-allocation live Aura EL2 Apple Device Tree (ADT) walker (`36`/`42`-bit PARange-aware `PAGE_READONLY` mapping, `/arm-io/ranges`, chip ID, PMGR1/2, firmware segments, factory cal/MAC) | `AppleAgxWddm`, `AppleAne`, `AppleAop{Audio,Sensors}`, `AppleAvd`, `AppleAve`, `AppleBcm{Common,Wifi,Bluetooth}`, `AppleCentauriBus`, `AppleCodecCommon`, `AppleCpuFreqPep`, `AppleDart`, `AppleDisplayExt`, `AppleDpAudio`, `AppleIsp`, `AppleJpeg`, `AppleMcaAudio`, `AppleNvme`, `AppleProRes`, `AppleScaler`, `AppleSdHost`, `AppleSmcGpio`, `AppleTypeC`, `AppleUsb4`, `AppleUsb4Net`, `AppleWifiCommon` | `cc -std=c11 -Wall -Wextra -Werror tests/AppleAdtCoreTests.c -o /tmp/adt-tests && /tmp/adt-tests` |
| **`ane/`** | `AppleAnePeer.h` | Kernel callback contract (`\Callback\AuroraAnePeerV1`) for coprocessor drivers running networks on ANE (ISP MLVNR) | `AppleAne`, `AppleIsp` | Exercised via consumer builds |
| **`audio/`** | `AppleAopMicDspCore.{c,h}`, `AppleCs42l84Regs.h`, `AppleTas2764Regs.h`, `AppleKsCompat.h` | Pure-integer AOP studio mic DSP, Cirrus CS42L84 jack-codec and TI TAS2764/SN012776 amp register maps & DVC safety helpers, and KS/ACX SDK header shim | `AppleAopAudio`, `AppleMcaAudio` | `common/audio/tests/run-host-tests.sh` |
| **`dart/`** | `AppleDartCommon.{c,h}` | Multi-generation Apple DART IOMMU core (`t8020`, `t6000`, `t8110` v1 & v2.2+/v2.4, `gen3` fail-closed hook) | `AppleCodecCommon` (`AppleJpeg`, `AppleProRes`, `AppleScaler`), `AppleDart`, `AppleDpAudio`, `AppleSdHost` | `common/dart/tests/run-host-tests.sh` |
| **[`dcp/`](dcp/README.md)** | `AppleDcp*Core.{c,h}`, `AppleDcpExtBridge.h`, `AppleDcpV13Color.h` | Portable DCP RTKit/AFK, iBoot, `dcpep`, IOMFB v26/v27, v13.5 color/HDR, `dptx-port`, and external AV-audio bridge cores | `common/display`, `AppleAgxWddm`, `AppleDisplayExt`, `AppleDpAudio`, `AppleRtkit` | `tools/driver test dcp` or `common/dcp/tests/run-host-tests.sh` |
| **[`display/`](display/README.md)** | `AppleDisplay*.{c,h}` | Embedded internal-panel DCP takeover, live-ADT multi-SoC display synthesis, VidPN/EDID, MPO3/scanout, and live-update session handover | `AppleAgxWddm`, `AppleDisplayExt` (`AppleDisplayDartPlatform.c`) | `tools/driver test display` or `common/display/tests/run-host-tests.sh` |
| **`handover/`** | `AppleHandoverKey.h` | SYSTEM-only volatile registry handover key helper (`K1`–`K6`) for zero-reboot live driver updates | `AppleAgxWddm`, `AppleAopAudio`, `AppleMtpHid`, `ApplePmp` | `common/handover/tests/run-host-tests.sh` |
| **`i2c/`** | `AppleI2cCore.{c,h}` | Portable Apple/PASemi FIFO I2C controller command-word and status contract | `AppleAopAudio`, `AppleMcaAudio` | `tools/driver test i2c` or `common/i2c/tests/run-host-tests.sh` |
| **`pmgr/`** | `ApplePmgrCore.{c,h}` | Portable Apple PMGR power-state register (`PS_TARGET` / `PS_ACTUAL`) transition and settle contract | `AppleAvd`, `AppleAve`, `AppleCodecCommon` (`AppleJpeg`, `AppleProRes`, `AppleScaler`), `AppleKbdBacklight` | `tools/driver test pmgr` or `common/pmgr/tests/run-host-tests.sh` |
| **`pnp/`** | `AppleDeviceHandle.h` | PnP-removal-safe kernel device-handle wrapper (`H1`–`H12`) releasing sibling driver handles on `DEVICEQUERYREMOVE` for rebootless live updates | `common/smc`, `AppleAgxWddm`, `AppleAopSensors`, `AppleMtpHid`, `ApplePmp`, `AppleSpi3Diag`, `AppleUsb4Net` | `tools/driver test pnp` or `common/pnp/tests/run-host-tests.sh` |
| **`sio/`** | `AppleSioCore.{c,h}`, `AppleSioDmaCore.{c,h}` | Apple SIO firmware-parameter ADT staging and RTKit EP `0x20` DMA wire protocol helpers | `AppleDpAudio` | `tools/driver test sio` or `common/sio/tests/run-host-tests.sh` |
| **`smc/`** | `AppleSmcClient.h`, `AppleSmcDiagProtocol.h` | Shared SMC diagnostic IOCTL contract and PnP-safe kernel client transport for `AppleSmcGpio` (`GUID_DEVINTERFACE_APPLE_SMC`) | `AppleAgxWddm`, `AppleAne`, `AppleCentauriBus`, `AppleCpuFreqPep`, `AppleMtpHid`, `AppleSmcBattery`, `AppleSmcButtons`, `AppleSmcGpio`, `AppleSmcSensors`, `AppleTypeC` | `common/smc/tests/run-host-tests.sh` |

## Running All Common Host Tests

All 10 `common/*/tests/run-host-tests.sh` suites (`audio`, `dart`, `dcp`,
`display`, `handover`, `i2c`, `pmgr`, `pnp`, `sio`, `smc`) run automatically
as part of the platform host test sweep:

```sh
tools/driver test all
# or directly:
tests/run-platform-host-tests.sh
```
