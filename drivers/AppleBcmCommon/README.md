# AppleBcmCommon

Shared portable protocol, DART client, live-ADT policy, and ring/diagnostics
library linked directly by both `AppleBcmWifi.sys` and `AppleBcmBluetooth.sys`.

This directory is **not** a standalone installable Windows driver: it has no
`DriverEntry`, `.inx` file, or ACPI binding. Both Broadcom wireless drivers
compile these files directly so their DART transport, ADT policy, and protocol
primitives cannot drift apart.

## Key Components

- **`AppleDartClientAbi.{c,h}`:** The single reconciled kernel-only
  (`IRP_MJ_INTERNAL_DEVICE_CONTROL`, function `0x9C1`, ABI v1) contract between
  `AppleDart.sys` and Broadcom wireless clients on interface GUID
  `{C6282074-5ECC-496C-A111-FB1E6D0C8D10}`:
  - Fixed 64-byte `ntasi_dart_client_request` and 112-byte
    `ntasi_dart_client_reply` across 6 opcodes (`QUERY_PROVIDER`, `ACQUIRE`,
    `RELEASE`, `MAP`, `UNMAP`, `QUERY_STATS`).
  - Shared `SID = 1` with per-function requester IDs (`WIFI_RID = 0x100`,
    `BLUETOOTH_RID = 0x101`), 16 KiB granule, 42-bit PA ceiling, and
    provider-reported IOVA partitions (clients never hardcode partition bases).
  - Portable request/reply validators (`ntasi_dart_client_validate_request`,
    `ntasi_dart_client_validate_map_reply`) and persistent bring-up step
    telemetry (`enum ntasi_dart_client_step`).
- **`AppleBcmDartAdt.h`:** Pure-C11 live-ADT `/arm-io/dart-apcie0` inspection
  and direct-bypass policy resolver (`AppleBcmDartAdtQueryPcie0`,
  `AppleBcmDartResolvePolicy`) spanning all Broadcom-equipped Macs
  (`BCM4378` / `BCM4387` / `BCM4388`):
  - `dart,t8020` (M1 `T8103`): direct T8020 bypass (Wi-Fi SID 0, BT SID 1) + `PAGE_WRITECOMBINE` BARs.
  - `dart,t6000` (M1 Pro/Max/Ultra `T6000`–`T6002`): direct T6000 bypass (SID 1) + `PAGE_WRITECOMBINE` BARs.
  - `dart,t8110` (M2–M5 `T8112`, `T602x`, `T8122`, `T603x`, `T8132`, `T604x`, `T8142` J704): routed through `AppleDart.sys` + `PAGE_NOCACHE` BARs; forced direct bypass fails closed.
  - Conflicting `compatible` strings or invalid `reg[0]` fail closed.
- **`AppleBcmDartClient.{c,h}`:** Shared WDF client runtime linking both
  `AppleDart.sys` internal-IOCTL transport and direct T8020/T6000 bypass behind
  one allocator/mapper API (allocating 16 KiB-aligned contiguous memory below
  the 42-bit PA ceiling).
- **`AppleBcmRing.{c,h}`:** Externally-serialized host-memory fixed-depth FIFO
  ring (never placed in DMA-visible memory).
- **`AppleBcmMsiDiag.{c,h}` & `AppleBcmInterruptDiag.{c,h}`:** MSI/interrupt
  diagnostic helpers.

## Consumers

- [`drivers/AppleBcmWifi/`](../AppleBcmWifi/README.md)
- [`drivers/AppleBcmBluetooth/`](../AppleBcmBluetooth/README.md)
- [`drivers/AppleDart/`](../AppleDart/README.md) (`AppleDartClientAbi.{c,h}` provider side)

## Test

`AppleBcmCommon` is exposed in `tools/driver` as test-only (`bcm-common`):

```sh
# MSI diag & ring tests (plain + Clang ASan/UBSan):
tools/driver test bcm-common
# or: drivers/AppleBcmCommon/tests/run-host-tests.sh

# Broadcom wireless core & multi-SoC DART unification suites:
tools/driver test bcm-wireless
python3 -m unittest tests/test_wireless_dart_unification.py
```

## Related Docs

- [PROTOCOL.md](PROTOCOL.md) — Broadcom PCIe Wi-Fi/BT hardware ABI baseline and firmware policy
