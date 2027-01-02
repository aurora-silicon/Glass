# AppleCodecCommon

Shared kernel runtime and pure-C11 live-ADT discovery library compiled directly
into the small Apple Silicon picture-engine drivers (`AppleJpeg`, `AppleProRes`,
and `AppleScaler`).

This directory is **not** a standalone installable Windows driver: it has no
`DriverEntry`, `.inx` file, or ACPI binding, and is compiled into its consumer
drivers by their `build-macos.sh` scripts.

## Architecture / Layout

- **`AppleCodecTree.{c,h}`:** Pure-C11 (zero WDK dependencies) live-ADT walker
  resolving `/arm-io/<engine>` and `/arm-io/<dart>` MMIO windows, `hardware-version`,
  `compatible` strings, DART generation (`enum apple_dart_gen`), and multi-bank /
  multi-die PMGR1 power switches plus ordered parent chains (`ps-regs`,
  `ps-groups`, u8/u16 IDs, virtual wrappers). PMGR2 (`M6` / `T8152`) peripheral
  gates fail closed (`0`) until native PSD service resolution is implemented.
- **`AppleCodec.{c,h}`:** KMDF/WDM kernel helper layer shared by all three
  picture-engine drivers:
  - Multi-bank and split-page PMGR power-domain control (`CodecPowerSet`,
    `CodecPowerSetSecond`, `CodecPowerReset`) ensuring ancestor domains are
    powered before target domains and never powered off by the driver.
  - Multi-generation DART IOMMU wrapper backed by
    [`common/dart/AppleDartCommon.{c,h}`](../../common/dart/AppleDartCommon.h)
    (`dart,t8020`, `dart,t6000`, `dart,t8110` v1 and v2.2+/v2.4; fails closed on
    `dart,gen3`), supporting 2/3-level (`256 MiB` window) and 4-level (`1 TiB`
    window) mappings.
  - Driver-owned DMA buffers (`CODEC_MAX_BYTES = 256 MiB` per buffer) with
    explicit CPU cache synchronization (`CodecMemorySync`) and safe caller-context
    user-buffer copies (`CodecFromProgram`, `CodecToProgram`).
  - High-resolution wait clock (`CODEC_CLOCK`) and protected LPAC DACL helper
    (`CodecApplyLpacDeviceDacl`, granting `SY`/`BA` full access and
    `AU`/`AC`/`LPAC` `S-1-15-2-2` RW access).
- **`AppleCodecPlane.{c,h}`:** Pure-C plane stride, offset, and bounds helpers.
- **`tools/codec-test.h`:** Shared Windows test harness helpers used by
  `AppleJpeg`, `AppleProRes`, and `AppleScaler` CLI tools.
- **`tests/AppleCodecTreeTests.c`:** Host test suite exercising ADT PMGR/DART
  resolution and multi-gen DART handling.

## Consumers

- [`drivers/AppleJpeg/`](../AppleJpeg/README.md)
- [`drivers/AppleProRes/`](../AppleProRes/README.md)
- [`drivers/AppleScaler/`](../AppleScaler/README.md)

## Test

`AppleCodecCommon` is exposed in `tools/driver` as test-only (`codec-common`):

```sh
tools/driver test codec-common
# or directly (runs plain + Clang ASan/UBSan):
drivers/AppleCodecCommon/tests/run-host-tests.sh
python3 -m unittest tests/test_codec_pnp_multi_soc.py
```
