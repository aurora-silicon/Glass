# AppleJpeg

KMDF 1.33 Apple Silicon Hardware JPEG Engine driver (`AppleJpeg.sys`), bundled
ARM64 Windows Imaging Component (WIC) decoder plugin (`wic/AuroraJpegWic.dll`),
and verification/benchmark tools (`wic-bench.exe`, `wic-decode-test.exe`).

## Overview

- **Kernel driver (`AppleJpeg.sys`):** Built on
  [`AppleCodecCommon`](../AppleCodecCommon/README.md), drives one or two hardware
  JPEG engines (`jpeg0`, optional `jpeg1`) over driver-owned DART-mapped pages
  (up to `256 MiB` per buffer). User buffers are copied in caller context
  (`EvtIoInCallerContext`), engines are powered on only while a job runs, and
  FDO/PDO devices receive an LPAC (`S-1-15-2-2`) DACL.
- **WIC decoder plugin (`wic/AuroraJpegWic.dll`):** Registered from DriverStore
  (`%13%`) under `CLSID {8C1F6A52-3D0B-4E57-9F16-2A7C4B90D3E8}` ("Aurora JPEG
  Decoder"). Wraps Windows' inbox `CLSID_WICJpegDecoder` for metadata,
  thumbnails, scaling, progressive/CMYK/RGB/truncated files, and images smaller
  than `1M` pixels; accelerates full-resolution baseline JPEGs (`>= 1M px`) on
  hardware and closes `\\.\AppleJpeg` before `CopyPixels` returns so DMA buffers
  and live updates are never blocked.
- **Benchmark & E2E verifier (`wic/wic-bench.cpp`):** Builds `wic-bench.exe`, a
  self-contained synthetic ARM64 harness verifying cold/warm decode throughput,
  pixel accuracy (PSNR/MAE/max-diff vs inbox WIC across 640×480, 1080p, 4K and
  4:2:0/4:4:4/grayscale), 4-thread concurrency, corrupt/progressive fallbacks,
  and post-burst zero-handle cleanup.

## Hardware / ACPI IDs & Supported SoCs

From `AppleJpeg.inx`:

- **DriverVer:** `01/01/2027,0.3.1.0` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `System` / `StartType = 3` (demand start, KMDF 1.33)
- **Hardware IDs:** `ACPI\AURAJPG0`, `ROOT\AURAJPG0`
- **Bundled payload:** `AppleJpeg.sys` and `AuroraJpegWic.dll` (both hashed in `AppleJpeg.cat`; INF/COM registration parity checked by `tests/test_jpeg_wic_inf.py`)

Live-ADT discovery (`AppleJpeg.c`) resolves `/arm-io/jpeg0*` (and optional
`/arm-io/jpeg1*` when sharing the same DART and power domain) plus
`/arm-io/dart-jpeg*`, matching verified register revision `JPEG_REV_M5`
(`M5` `T8142` and `M5 Pro/Max` `T6050`/`T6051`). Unsupported revisions and
`dart,gen3` / PMGR2 (`M6` `T8152`) fail closed.

## Architecture / Layout

- **Device surface (`AppleJpegIoctl.h`):** `\\.\AppleJpeg` (`FILE_DEVICE_APPLE_JPEG = 0x8371`)
  - `IOCTL_JPEG_INFO` (`0x800`), `IOCTL_JPEG_DECODE` (`0x801`), `IOCTL_JPEG_ENCODE` (`0x802`).
  - Supports 4:2:0 (`NV12`), 4:2:2 (`NV16`), 4:4:4 (`NV24`), and grayscale (encode).
- **Kernel & shared core:** `AppleJpeg.c`, `AppleJpegCore.{c,h}`, `AppleJpegClient.{c,h}`, `AppleJpegIoctl.h`.
- **WIC plugin (`wic/`):** `AuroraJpegWic.{cpp,h,def}`, `JpegPixels.{c,h}`, `build.sh`, `wic-decode-test.cpp`, `wic-bench.cpp`.
- **Tools & Tests:** `tools/jpeg-test.c`, `tests/jpeg-pixels-test.c`.

## Build & Test

Cross-build `AppleJpeg.sys`, `AuroraJpegWic.dll`, `wic-decode-test.exe`,
`wic-bench.exe`, and `AppleJpeg.inf` on macOS (requires `llvm-mingw`
`aarch64-w64-mingw32-clang++`):

```sh
tools/driver build jpeg
# or directly:
drivers/AppleJpeg/build-macos.sh
# WIC plugin & bench standalone:
AURORA_LLVM_MINGW_BIN=/path/to/llvm-mingw/bin drivers/AppleJpeg/wic/build.sh build/apple-jpeg
```

Run host tests (optionally set `WITH_LIBJPEG=1` to compare colors against `libjpeg`):

```sh
tools/driver test jpeg
# or directly:
drivers/AppleJpeg/tests/run-host-tests.sh
python3 -m unittest tests/test_jpeg_wic_inf.py tests/test_codec_pnp_multi_soc.py
```

## Related Docs

- [wic/FAILURE-MODES.md](wic/FAILURE-MODES.md) — WIC decoder plugin failure modes (`J1`–`J24`) and verification matrix
- [`drivers/AppleCodecCommon/README.md`](../AppleCodecCommon/README.md) — Shared PMGR/DART/DMA codec runtime
