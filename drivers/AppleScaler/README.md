# AppleScaler

KMDF 1.33 Apple Silicon Hardware Image Scaler (MSR) kernel driver
(`AppleScaler.sys`) for single-pass hardware image resizing, pixel-format
conversion, quarter-turn rotation, and mirroring.

## Overview

Built on [`AppleCodecCommon`](../AppleCodecCommon/README.md), `AppleScaler.sys`
drives Apple's Media Scaler & Rotator (MSR) coprocessor using driver-owned
DART-mapped work, source, and target buffers inside a `1 TiB`-based 4-level
DART window (`CODEC_WINDOW`). Both PMGR power domains (`MSR` and `MSR_ASE_CORE`)
are managed through `AppleCodecCommon`'s multi-bank/split-page PMGR layer, user
pictures are copied in caller context, and FDO/PDO devices enforce an LPAC
(`S-1-15-2-2`) DACL.

## Hardware / ACPI IDs & Supported SoCs

From `AppleScaler.inx`:

- **DriverVer:** `01/01/2027,0.3.0.0` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `System` / `StartType = 3` (demand start, KMDF 1.33)
- **Hardware IDs:** `ACPI\AURASCL0`, `ROOT\AURASCL0`

Live-ADT discovery (`AppleScaler.c`) resolves `/arm-io/scaler0` (or `scaler`)
and `/arm-io/dart-scaler0` (or `dart-scaler`), matching:

- **ADT `hardware-version == 23`** (MSR v23 firmware/descriptor engine,
  `EngineId = 0x10F0183`) with two PMGR power gates (`MSR` + `MSR_ASE_CORE`)
  and a 4-level DART (`va_width >= 41`, non-Gen3).
- Earlier direct-MMIO MSR revisions, unverified v24/v26 revisions, 2/3-level
  DARTs, and `dart,gen3` / PMGR2 (`M6` `T8152`) fail closed (`STATUS_NOT_SUPPORTED`).

## Architecture / Layout

- **Device surface (`AppleScalerIoctl.h`):** `\\.\AppleScaler` (`FILE_DEVICE_APPLE_SCALER = 0x8373`)
  - `IOCTL_SCALER_INFO` (`0x800`), `IOCTL_SCALER_RUN` (`0x801`).
  - Pixel formats: `ScalerBgra`, `ScalerNv12`, `ScalerNv16`, `ScalerNv24`,
    `ScalerP010`, `ScalerGrey` (greyscale-to-greyscale).
  - Color matrices: `ScalerBt601`, `ScalerBt709`, `ScalerBt2020`.
  - Transforms: clockwise quarter turns (`0..3`), `SCALER_FLAG_MIRROR_X`,
    `SCALER_FLAG_MIRROR_Y`, and `SCALER_FLAG_FULL_RANGE`.
- **Kernel & shared core:** `AppleScaler.c`, `AppleScalerCore.{c,h}`,
  `AppleScalerClient.{c,h}`, `AppleScalerFilters.h`, `AppleScalerIoctl.h`.
- **Tools (`tools/`):** `scaler-test.c`, `scaler-filters.py`, `scaler-cases.h`, `scaler-sums.h`.

## Build & Test

Cross-build `AppleScaler.sys` + `AppleScaler.inf` on macOS:

```sh
tools/driver build scaler
# or directly:
drivers/AppleScaler/build-macos.sh
```

`AppleScaler` has no standalone `tests/run-host-tests.sh`; shared ADT/DART/PnP
contracts are tested via:

```sh
tools/driver test codec-common
python3 -m unittest tests/test_codec_pnp_multi_soc.py
```

## Related Docs

- [`drivers/AppleCodecCommon/README.md`](../AppleCodecCommon/README.md) — Shared PMGR/DART/DMA codec runtime
