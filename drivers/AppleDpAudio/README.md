# AppleDpAudio

KMDF 1.33 / ACX 1.1 kernel audio driver (`AppleDpAudio.sys`) providing
DisplayPort and HDMI audio playback across up to 4 external display outputs
(`dcpext0`–`dcpext3` / `dp-audio1`–`dp-audio4`) on Apple Silicon Macs.

## Overview

`AppleDpAudio.sys` exposes per-port ACX 1.1 render endpoints (`AppleDpAcx.c`)
with dynamic jack-presence tracking and coordinates sink hotplug, audio link
prepare/start/stop, and tunables with
[`AppleDisplayExt.sys`](../AppleDisplayExt/README.md) through the shared kernel
callback contract in `common/dcp/AppleDcpExtBridge.h`.

To cover Apple Silicon generations uniformly, the driver implements two DMA
backends (`AppleDpAudio.h`):

1. **Evolved Display ADMAC (`DP_AUDIO_BACKEND_ADMAC`):** Used on `T8142` (M5)
   and newer SoCs with self-actuated `admac-dispext*` engines, isochronous
   DART (SID 30), and CED/SSW tunables (`AppleDpAdmacCore.{c,h}`).
2. **SIO-DMA Coprocessor (`DP_AUDIO_BACKEND_SIO`):** Used on M1–M3 (`T8103`,
   `T6000`–`T6002`, `T8112`, `T602x`, `T8122`, `T603x`) and M4 systems where
   DP/HDMI audio streams through the Apple SIO RTKit coprocessor (`common/sio/`,
   `drivers/AppleRtkit/`). Multi-generation `dart-sio` dispatch runs through
   `AppleDpSioDartCore.{c,h}` and
   [`common/dart/AppleDartCommon.{c,h}`](../../common/dart/AppleDartCommon.h)
   (`dart,t8020` 4/16 KiB, `dart,t6000` dual-bank, and `dart,t8110` 3/4-level;
   fails closed on `dart,gen3` or unknown/locked DARTs).

## Hardware / ACPI IDs & INF Contract

From `AppleDpAudio.inx`:

- **DriverVer:** `12/27/2026,0.2.0.9` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `MEDIA` (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) / `StartType = 3` (demand start, KMDF 1.33, ACX 1.1)
- **Hardware IDs:** `ACPI\AURA8183`, `ROOT\AURA8183`

## Architecture / Layout

- `AppleDpAudio.{c,h}`: PnP/power lifecycle, AV-audio callback bridge with `AppleDisplayExt`, contiguous DMA ring management, and per-port telemetry.
- `AppleDpAcx.c`: ACX 1.1 circuit, host/bridge pins, jack-state notifications, and stream render-period pacing.
- `AppleDpAdmacCore.{c,h}`: Pure-C11 evolved display ADMAC + CED/SSW tunable core.
- `AppleDpSio.c`: SIO RTKit/DMA runtime and cyclic ring submission.
- `AppleDpSioDartCore.{c,h}`: Pure-C11 multi-generation `dart-sio` discovery and mapping core.
- `tests/`: Host tests for ADMAC (`AppleDpAdmacCoreTests.c`) and SIO DART (`AppleDpSioDartCoreTests.c`), plus a static contract gate forbidding hardcoded T8110 offsets or `MmMapIoSpace(` in `AppleDpSio.c`.

## Build & Test

```sh
# Cross-build AppleDpAudio.sys and AppleDpAudio.inf:
tools/driver build dp-audio
# or: drivers/AppleDpAudio/build-macos.sh

# Run host tests (plain + ASan/UBSan + SIO DART contract check):
tools/driver test dp-audio
# or: drivers/AppleDpAudio/tests/run-host-tests.sh
```

## Related Docs

- [`drivers/AppleDisplayExt/README.md`](../AppleDisplayExt/README.md) — External display coprocessor driver (`AppleDcpExtBridge.h` peer)
- [`common/README.md`](../../common/README.md) — Shared `common/dart`, `common/dcp`, and `common/sio` libraries
