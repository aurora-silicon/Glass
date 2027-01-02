# AppleAvd

KMDF 1.33 Apple Video Decoder (AVD) kernel driver (`AppleAvd.sys`) and bundled
ARM64 Media Foundation Hardware Decoder MFT (`mft/AuroraVideoDecMft.dll`) for
H.264, HEVC, VP9, and AV1 hardware video decoding on Apple Silicon.

## Overview

`AppleAvd` consists of two cooperating components packaged together by
`AppleAvd.inx`:

1. **Kernel driver (`AppleAvd.sys`):** Manages AVD power domains, DART IOMMU
   mappings, firmware boot (open-source MIT CM3 queue firmware `AVQ1`/`AVM2` or
   Kopsia direct host on M6), idle power-gating, and zero-copy per-handle DMA
   buffers over `\\.\AppleAvd` and `GUID_DEVINTERFACE_APPLE_AVD`
   (`{a8b4f310-6e2d-4c89-9f41-72b3e5d0c194}`).
2. **Media Foundation Decoder MFT (`AuroraVideoDecMft.dll`):** Asynchronous
   hardware decoder MFT registered directly from DriverStore (`%13%`) for four
   codecs, supporting both D3D11/DXGI tracked texture pools and CPU `IMFMediaBuffer`
   output plus WDDM Node 1 (`Video Decode`) utilization bracketing (`tools/AvdWddmUtil.h`):
   - **H.264** (`H264`, `H264_ES`, `AVC1` -> `NV12`)
   - **HEVC** (`HEVC`, `HEVC_ES`, `HVC1` -> `NV12`, 10-bit `P010`)
   - **VP9** (`VP90`, Profile 0/2 -> `NV12`, 10-bit `P010`)
   - **AV1** (`AV01`, Main Profile 8/10-bit -> `NV12`, 10-bit `P010`, including
     scalar and ARM64 NEON AV1 film grain synthesis in `mft/AvdAv1Grain.c` without
     mutating DPB reference buffers)

### Sandbox, Multi-Client, and 4 GiB DART Hardening

- **Sandbox / LPAC access:** Protected DACL on FDO and PDO grants `SY`/`BA` full
  access and `AU`/`AC`/`LPAC` (`S-1-15-2-2`) read/write access for Edge/Chromium
  LPAC GPU processes and UWP Media Player. `IOCTL_AVD_RESET` is restricted to
  administrators in caller context (`AvdEvtIoInCallerContext`) and returns
  `STATUS_DEVICE_BUSY` if another open handle owns active DMA buffers.
- **Multi-client isolation & quotas:** Caps open handles (`256`, with lazy
  per-handle buffer arrays), per-handle DMA (`1 GiB`), global DMA (`2 GiB`,
  `1024` buffers), and IOVA free spans (`2048`). Buffer teardown synchronizes
  with `HwLock -> DartLock` and tracks monotonic `HwGen` across PnP live updates.
- **4 GiB DART arena & fast large DMA:** Sizes the active IOVA arena to at least
  `4094 MiB` (`AVD_MIN_IOVA_ARENA_SIZE = 0xFFE00000`, dynamically allocating L2
  tables; selects `t8110` 44-bit vs `gen3` 42-bit PTE encoding and PA bounds).
  Buffers `>= 1 MiB` allocate zeroed 16 KiB-aligned DART pages in one call via
  `MmAllocatePagesForMdlEx(..., MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS | MM_ALLOCATE_FULLY_REQUIRED)`
  to avoid multi-frame startup stalls, with contiguous/chunked fallback and
  HVCI-safe `MdlMappingNoExecute` / `MmAllocateContiguousNodeMemory`.

## Hardware / ACPI IDs & Supported SoCs

From `AppleAvd.inx`:

- **DriverVer:** `01/02/2027,0.2.3.0` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `System` / `StartType = 3` (demand start, KMDF 1.33)
- **Hardware IDs:** `ACPI\AURAAVD0`, `ROOT\AURAAVD0`
- **Bundled payload:** `AppleAvd.sys` and `AuroraVideoDecMft.dll` (both hashed in `AppleAvd.cat`; 37 HKLM COM/MFT registry entries verified by `tests/test_avd_mft_inf.py`)

Live-ADT discovery (`AppleAvdAdtCore.h`) resolves `/arm-io/avd*`, `/arm-io/dart-avd*`,
and `/arm-io/pmgr` (including multi-bank `pmgr[46]` on `T6050`):

| SoC | Chip ID | Backend / Firmware | DART | Notes |
| --- | --- | --- | --- | --- |
| M3 | `0x8122` | CM3 `avd_fw_v4_t0` | `dart,t8110` | `pmgr[0] + 0x1F0` |
| M3 Pro | `0x6030` | CM3 `avd_fw_v4_t0` | `dart,t8110` | `pmgr[0] + 0x490` |
| M3 Max | `0x6031` / `0x6034` | CM3 `avd_fw_v4_t0` | `dart,t8110` | `pmgr[0] + 0x410` + 4 fabric parents |
| M4 Pro | `0x6040` | CM3 `avd_fw_v5_t2` | `dart,t8110` | `HEVC_V5_HEADER` |
| M4 Max | `0x6041` | CM3 `avd_fw_v5_t2` | `dart,t8110` | `HEVC_V5_HEADER \| NO_RECOVERY_RESET` |
| M5 | `0x8142` | CM3 `avd_fw_v5_t2` | `dart,t8110` | `HEVC_V5_HEADER \| H264_MV_128` |
| M5 Pro / Max | `0x6050` | CM3 `avd_fw_v5_t2` | `dart,t8110` | `pmgr[46] + 0x1D8` (`ps_fab1_soc`) |
| M6 | `0x8152` | Kopsia direct host | `dart,gen3` | PMGR2 PSD #50, EL2 TLBI HVC (`AVDTLB\0\1`) |

M1, M2, M3 Ultra (`0x6032`), M4 (`0x8132`), A18 Pro (`0x8140`), `0x6051`/`0x6052`,
and unknown silicon fail closed (`STATUS_NOT_SUPPORTED`).

## Architecture / Layout

- **Device surface (`AppleAvdIoctl.h`):** `\\.\AppleAvd` (`FILE_DEVICE_APPLE_AVD = 0x8360`)
  - `IOCTL_AVD_GET_CAPS` (`0x800`), `IOCTL_AVD_ALLOC_BUF` (`0x801`),
    `IOCTL_AVD_FREE_BUF` (`0x802`), `IOCTL_AVD_SUBMIT` (`0x803`),
    `IOCTL_AVD_RESET` (`0x804`).
- **Kernel & ADT:** `AppleAvd.c`, `AppleAvdAdtCore.h`, `AppleAvdAdt.h`,
  `AppleAvdTunable.h`, `avd_fw_v4_t0.h`, `avd_fw_v5_t2.h`.
- **MFT (`mft/`):** `AuroraVideoDecMft.cpp`, `AvdBitReader.{c,h}`,
  `AvdH264Core.{c,h}`, `AvdHevcCore.{c,h}`, `AvdVp9Core.{c,h}`,
  `AvdAv1Parse.{c,h}`, `AvdAv1Core.{c,h}`, `AvdAv1Grain.{c,h}`,
  `mft-decode-test.cpp`, and `mft/tests/`.
- **Tools (`tools/`):** `avd-test.c`, `AvdWddmUtil.h`, `pack-tunables.py`.

## Build & Test

Cross-build `AppleAvd.sys`, `AuroraVideoDecMft.dll`, `mft-decode-test.exe`, and
`AppleAvd.inf` on macOS (requires `llvm-mingw` `aarch64-w64-mingw32-{gcc,g++}`):

```sh
tools/driver build avd
# or directly:
drivers/AppleAvd/build-macos.sh
# MFT standalone build:
drivers/AppleAvd/mft/build-macos.sh
```

Run host tests (note that the MFT codec host suite runs separately from the
kernel/ADT suite and is not invoked by `tools/driver test avd`):

```sh
# 1. Kernel interop & live-ADT tests (plain + ASan/UBSan):
tools/driver test avd
# or: drivers/AppleAvd/tests/run-host-tests.sh

# 2. MFT codec core tests — BitReader, H.264, HEVC, VP9, AV1, film grain (plain + ASan/UBSan):
drivers/AppleAvd/mft/tests/run-host-tests.sh

# 3. INF/COM registration parity & multi-SoC ADT tests:
python3 -m unittest tests/test_avd_mft_inf.py tests/test_media_npu_adt_unification.py
```

## Related Docs

- [FAILURE-MODES-avd-adt.md](FAILURE-MODES-avd-adt.md) — Multi-SoC ADT discovery & fail-closed matrix
- [FAILURE-MODES-avd-sandbox-multi.md](FAILURE-MODES-avd-sandbox-multi.md) — Sandbox DACL, multi-client, HVCI, and 4 GiB DART hardening
- [mft/FAILURE-MODES-avd-mft.md](mft/FAILURE-MODES-avd-mft.md) — H.264, HEVC, VP9, AV1, and MFT failure modes
