# AppleProRes

KMDF 1.33 Apple Silicon Hardware ProRes Engine driver (`AppleProRes.sys`) and
standalone ARM64 Media Foundation synchronous ProRes decoder MFT
(`mft/AuroraProResDec.dll`).

> **Packaging note:** `mft/AuroraProResDec.dll` is built standalone via
> `drivers/AppleProRes/mft/build.sh` and is **not yet bundled or registered in
> `AppleProRes.inx`** (or `drivers/AppleProRes/build-macos.sh`). Currently
> `AppleProRes.inx` installs only `AppleProRes.sys`.

## Overview

- **Kernel driver (`AppleProRes.sys`):** Built on
  [`AppleCodecCommon`](../AppleCodecCommon/README.md), powers the ProRes engine
  from cold state per job over driver-owned DART-mapped buffers (`256 MiB` max),
  copies whole frames in caller context, and applies an LPAC (`S-1-15-2-2`) DACL
  to FDO and PDO.
- **Chip tunable table:** At start, `AppleProRes.sys` loads
  `\SystemRoot\System32\drivers\apple-prores-t<chip>.bin` (packed on macOS via
  `tools/pack-tunables.py`). If the optional tunable file is absent, the device
  still starts cleanly (`Ready = 0` in `IOCTL_PRORES_INFO`) and decode/encode
  jobs fail closed until the tunable file is installed.
- **Standalone Media Foundation decoder (`mft/AuroraProResDec.dll`):**
  Synchronous MFT (`CLSID {5B0C2F0E-6E0B-4F0A-9C5E-6B1E0D8A5C31}`) that submits
  whole progressive ProRes frames to `\\.\AppleProRes` and converts 4:2:2/4:4:4
  hardware output into `P010` or `NV12` (alpha from 4444 is omitted by hardware).

## Hardware / ACPI IDs & Supported SoCs

From `AppleProRes.inx`:

- **DriverVer:** `01/01/2027,0.3.0.0` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `System` / `StartType = 3` (demand start, KMDF 1.33)
- **Hardware IDs:** `ACPI\AURAPRS0`, `ROOT\AURAPRS0`

Live-ADT discovery (`AppleProRes.c`) resolves `/arm-io/apr*` + `/arm-io/dart-apr*`
and matches verified v1 descriptor-ring generations by ADT `compatible` string:

| ADT Compatible | SoC | Register Blocks | DART Stream |
| --- | --- | --- | --- |
| `apr,l0` | M5 (`T8142`) | 4 blocks | `1` |
| `apr,n0` | M5 Pro / Max (`T6050` / `T6051`) | 4 blocks | `1` |
| `apr,j0` | M4 Pro / Max (`T6040` / `T6041`) | 3 blocks | `1` |
| `apr,k0` | A18 Pro (`T8140`) | 2 blocks | `0` |

Unsupported generations and `dart,gen3` / PMGR2 (`M6` `T8152`) fail closed.

## Architecture / Layout

- **Device surface (`AppleProResIoctl.h`):** `\\.\AppleProRes` (`FILE_DEVICE_APPLE_PRORES = 0x8372`)
  - `IOCTL_PRORES_INFO` (`0x800`), `IOCTL_PRORES_DECODE` (`0x801`), `IOCTL_PRORES_ENCODE` (`0x802`).
  - Layouts: `ProResNv16` (4:2:2 8-bit), `ProResP216` (4:2:2 16-bit), `ProResNv24`
    (4:4:4 8-bit), `ProResP416` (4:4:4 16-bit).
  - Encode profiles: `Proxy`, `LT`, `Standard`, `HQ`, `4444`, `4444 XQ` with
    ITU-T H.273 color codes.
- **Kernel & shared core:** `AppleProRes.c`, `AppleProResCore.{c,h}`, `AppleProResClient.{c,h}`, `AppleProResIoctl.h`.
- **Standalone MFT (`mft/`):** `AuroraProResDec.{cpp,h,def}`, `ProResMedia.{c,h}`, `build.sh`, `mft-decode-test.cpp`, `host-test.c`, `make-clips.py`.
- **Tools (`tools/`):** `pack-tunables.py`, `prores-test.c`.

## Build & Test

Cross-build `AppleProRes.sys` + `AppleProRes.inf` on macOS:

```sh
tools/driver build prores
# or directly:
drivers/AppleProRes/build-macos.sh
```

Cross-build standalone `AuroraProResDec.dll` and `mft-decode-test.exe` with `llvm-mingw`:

```sh
AURORA_LLVM_MINGW_BIN=/path/to/llvm-mingw/bin \
  drivers/AppleProRes/mft/build.sh build/apple-prores-mft
```

Host verification (`AppleProRes` has no `tests/run-host-tests.sh` entry in `tools/driver`):

```sh
# Shared codec ADT/DART/PnP suite:
tools/driver test codec-common
python3 -m unittest tests/test_codec_pnp_multi_soc.py

# MFT ProResMedia host test (ASan/UBSan):
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
  drivers/AppleProRes/mft/host-test.c drivers/AppleProRes/mft/ProResMedia.c \
  -o /tmp/prores-mft-host-test && /tmp/prores-mft-host-test
```

## Related Docs

- [mft/FAILURE-MODES.md](mft/FAILURE-MODES.md) — ProRes Media Foundation decoder failure modes (`P1`–`P18`)
- [`drivers/AppleCodecCommon/README.md`](../AppleCodecCommon/README.md) — Shared PMGR/DART/DMA codec runtime
