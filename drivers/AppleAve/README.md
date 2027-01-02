# AppleAve

KMDF 1.33 Apple Video Encoder (AVE) kernel driver (`AppleAve.sys`), bundled
ARM64 Media Foundation Hardware Encoder MFT (`mft/AuroraVideoEncMft.dll`), and
native ARM64 OBS Studio 33.x hardware encoder plugin (`obs/obs-aurora-ave.dll`)
for H.264 and HEVC encoding on Apple Silicon.

## Overview

- **Kernel driver (`AppleAve.sys`):** Boots Apple's AVE coprocessor firmware
  from iBoot-preloaded live-ADT segments, manages PMGR domains and DART IOMMUs
  (up to 2 engines `ave0`/`ave1` on Max SKUs), powers down when unused, and
  exposes zero-copy session buffers over `\\.\AppleAve` (plus `AppleAve0`/`AppleAve1`)
  with an LPAC (`S-1-15-2-2`) DACL.
- **Media Foundation Encoder MFT (`mft/AuroraVideoEncMft.dll`):** Asynchronous
  hardware encoder MFT (`IMFTransform`, `IMFMediaEventGenerator`, `IMFShutdown`,
  `ICodecAPI`) bundled in `AppleAve.inx` and registered from `%13%` for H.264
  (`{A5E81420-4832-4634-8001-4155524F5241}`) and HEVC
  (`{A5E81420-4845-5643-8002-4155524F5241}`), accepting `NV12`/`IYUV` inputs and
  reporting WDDM video-encode utilization via `AveWddmUtil.h`.
- **OBS Studio plugin (`obs/obs-aurora-ave.c`):** Standalone native ARM64 OBS
  Studio 33.x plugin (`obs-aurora-ave.dll`) directly targeting `\\.\AppleAve`
  and registering `aurora_ave_h264` ("Apple Silicon Hardware H.264 Encoder") and
  `aurora_ave_hevc` ("Apple Silicon Hardware HEVC Encoder") with dynamic bitrate
  support.

## Hardware / ACPI IDs & Supported SoCs

From `AppleAve.inx`:

- **DriverVer:** `01/01/2027,0.2.2.1` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `System` / `StartType = 3` (demand start, KMDF 1.33)
- **Hardware IDs:** `ACPI\AURAAVE0`, `ROOT\AURAAVE0`
- **Bundled payload:** `AppleAve.sys` and `AuroraVideoEncMft.dll` (both hashed in `AppleAve.cat`; `EnableEncoders = 1` and COM/MFT entries checked by `tests/test_ave_mft_inf.py`)

Live-ADT discovery (`AppleAveAdtCore.h`) resolves `/arm-io/ave*`, `/arm-io/dart-ave*`,
and `/arm-io/pmgr` (including multi-bank `pmgr[46]` on `T6050`):

| SoC | Chip ID | Engines | Coproc / DART | Firmware Layout Policy |
| --- | --- | --- | --- | --- |
| M3 | `0x8122` | `ave` (1) | `6070` / dual `dart,t8110` | `26B123` |
| M3 Pro | `0x6030` | `ave` (1) | `6070` / dual `dart,t8110` | `26B123` |
| M3 Max | `0x6031` / `0x6034` | `ave0`, `ave1` (2) | `6070` / dual `dart,t8110` | `26B123` |
| M4 Pro | `0x6040` | `ave0` (1) | `v40` / dual `dart,t8110` | Strict `9003.78.0` (`MboxIdleOff = 0`) |
| M4 Max | `0x6041` | `ave0` (1; `ave1` unverified) | `v40` / dual `dart,t8110` | Strict `9003.78.0` (`MboxIdleOff = 0`) |
| M5 | `0x8142` | `ave` (1) | `v40` / dual `dart,t8110` | Strict `26A428` / `26B123` CRC |
| M5 Pro / Max | `0x6050` | `ave0`, optional `ave1` | `v40` / dual `dart,t8110` | Strict `26A428` CRC, `pmgr[46]` |
| M6 | `0x8152` | `ave` (1) | `v40` / single `dart,gen3` | Stage-2 denied `__TEXT` -> `26B123`, PMGR2 PSD #51 |

M1, M2, M3 Ultra (`0x6032`), M4 (`0x8132`), A18 Pro (`0x8140`), `0x6051`/`0x6052`,
and unknown silicon fail closed (`STATUS_NOT_SUPPORTED`).

## Architecture / Layout

- **Device surface (`AppleAveIoctl.h`):** `\\.\AppleAve` (`FILE_DEVICE_APPLE_AVE = 0x8361`)
  - `IOCTL_AVE_GET_CAPS` (`0x800`), `IOCTL_AVE_OPEN_SESSION` (`0x801`),
    `IOCTL_AVE_ENCODE_FRAME` (`0x802`), `IOCTL_AVE_CLOSE_SESSION` (`0x803`),
    `IOCTL_AVE_RESET` (`0x804`).
  - Supports H.264 (Baseline/Main/High) and HEVC (Main), CBR/CQ/VBR rate control,
    dynamic bitrate changes, and on-demand keyframes (`APPLE_AVE_ENC_FORCE_KEY`).
- **Kernel & ADT:** `AppleAve.c`, `AppleAveAdtCore.h`, `AppleAveAdt.h`, `AppleAveImage.h`, `AveWddmUtil.h`.
- **MFT (`mft/`):** `AuroraVideoEncMft.cpp`, `AuroraVideoEncMft.def`, `build-macos.sh`, `mft-probe.cpp`, `mft-client-test.cpp`, `mft-encode-test.cpp`.
- **OBS plugin (`obs/`):** `obs-aurora-ave.c`, `libobs.def`, `build-macos.sh`.
- **Tools & Tests:** `tools/ave-test.c`, `tests/AppleAveAdtCoreTests.c`.

## Build & Test

Cross-build `AppleAve.sys`, `AuroraVideoEncMft.dll`, `mft-probe.exe`,
`mft-client-test.exe`, and `AppleAve.inf` on macOS (requires `llvm-mingw`
`aarch64-w64-mingw32-g++`):

```sh
tools/driver build ave
# or directly:
drivers/AppleAve/build-macos.sh
```

Build the standalone OBS Studio 33.x plugin (`build/apple-ave/obs-aurora-ave.dll`):

```sh
drivers/AppleAve/obs/build-macos.sh
```

Run host tests:

```sh
tools/driver test ave
# or directly:
drivers/AppleAve/tests/run-host-tests.sh
python3 -m unittest tests/test_ave_mft_inf.py tests/test_media_npu_adt_unification.py
```

## Related Docs

- [FAILURE-MODES-ave-adt.md](FAILURE-MODES-ave-adt.md) — Multi-SoC ADT discovery, CRC policy, and fail-closed matrix
