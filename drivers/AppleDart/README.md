# Apple DART IOMMU driver and portable SART cores

ARM64 KMDF 1.33 driver (`0.8.4.3`) for Apple DART ownership plus portable
DART/SART codecs and runtime planners. The published ACPI device
(`ACPI\NTAS0011`) provides the shared PCIe DART (SID 1) consumed by Broadcom
wireless (`AppleBcmWifi`, RID `0x100`, and `AppleBcmBluetooth`, RID `0x101`).

Multi-generation DART register, PTE/TTBR, and TLBI helpers shared across
drivers (`AppleDart`, `AppleSdHost`, `AppleDpAudio`, `AppleCodecCommon`,
`AppleJpeg`, `AppleProRes`, and `AppleScaler`) live in
[`../../common/dart/`](../../common/dart/) (`AppleDartCommon.{c,h}`).

## Status

- **DART generations:** Portable PTE codecs (`AppleDartCore.{c,h}`) and shared
  hardware helpers (`common/dart/AppleDartCommon.{c,h}`) cover **T8020** (M1),
  **T6000** (M1 Pro/Max/Ultra), **T8110** (v1 M2/M3 and v2.2+/v2.4 M4/M5/N1),
  and **Gen3** (`dart,gen3` / `dart,t8152`, M6).
- **Wireless DART adoption & provider:** `AppleDart.sys` discovers `/arm-io*/dart-*`
  apertures from the live ADT (`AppleDartAdtDiscovery.h`, including dual-die
  Ultra `/arm-io0` and `/arm-io1`), cross-checks `DRT0`'s ACPI method aperture
  (`DRTB`/`DRTH`/`DRTL`) against live ADT, probes hardware `PARAMS1-4`, and
  adopts inherited SID-1 deny-all domains on **T8020**, **T6000**, and **T8110**
  (v1 and v2.2+/v2.4) without replacing live page tables. `Gen3` apertures are
  classified distinctly and fail closed (`STATUS_NOT_SUPPORTED`) on this provider
  rather than issuing legacy `+0x80` `TLB_CMD` writes.
- **S4/D3 resume:** `AppleDartEvtD0Entry` and `AppleDartClientServerRestoreL1`
  leave warm S0ix untouched (zero register writes) and on cold S4/D3 resume
  restore SID-1 DART registers (`ntasi_dart_resume_restore` across T8020,
  T6000, T8110 v1, and T8110 v2), re-install `L1[16]` → `ClientL2`, mark
  pre-S4 handles cold-cleared, and flush SID 1 atomically under `Server->Lock`.
- **Kernel client server:** Routes `IRP_MJ_INTERNAL_DEVICE_CONTROL` for
  `AppleBcmWifi` and `AppleBcmBluetooth`, allocating from guarded,
  ownership-tracked partitions within the client IOVA window.
- **SART cores:** `AppleSartCore.{c,h}` and `AppleSartRuntimeCore.{c,h}`
  support **SART v0, v2, v3, and v4** (including T6050/T6051 and T8152
  `ACPI\NTAS2004`, with widened stride `CONFIG` `+0x00`, `PADDR` `+0x60`,
  `SIZE` `+0xc0`), consumed by `AppleNvme`.
- **Host-tested:** Portable codecs, allocators, ownership transitions, live-ADT
  discovery, ACPI method decode, handoff validation, S4 restore, and rollback
  paths pass strict-warning and Clang ASan/UBSan host tests.

## Safety and discovery

Generation, MMIO base/length, stream IDs, and resource geometry come from the
live ADT, `DRT0` ACPI integer methods (`DRTB`/`DRTH`/`DRTL`/`RSVB`/`RSVH`/`RSVS`),
and hardware `PARAMS1-4`. Generic code never infers them from a product name or
hardcodes a DRAM or silicon base.

Adoption validates live-ADT aperture membership, descriptor signatures, sizes,
CRCs, TTBR/TCR/lock state, table contents, MSI mapping, alignment, and disjoint
ranges before arming the client provider. Unexpected mappings or state fail
closed. Unmapped IOVA is not reused until TLB invalidation completes, and
`ReleaseHardware` retracts client mappings and restores the pristine carveout.

## Layout

- `AppleDart.c`, `.h`, `.inx`: KMDF discovery, live-ADT cross-check, inherited
  domain adoption, S4/D3 restore, and start telemetry.
- `AppleDartAdtDiscovery.h`: live-ADT `/arm-io*/dart-*` inventory walker.
- `AppleDartAcpiDiscoveryCore.{c,h}`: `DRT0` ACPI method decoder and plan
  validator.
- `AppleDartClientServer.{c,h}`, `AppleDartClientTableCore.{c,h}`: kernel
  client ABI, L1/client-L2 management, and S4 recovery.
- `AppleDart*Core.{c,h}`: generation PTE codecs, tables, handoff, T8110/T8020
  domain/resume cores, and wireless partition policy.
- `AppleSartCore.{c,h}`, `AppleSartRuntimeCore.{c,h}`: SART v0/v2/v3/v4 codecs
  and runtime allocator for `AppleNvme`.
- [`DART_HANDOFF.md`](DART_HANDOFF.md): versioned loader-to-Windows wireless
  handoff ABI v2 contract.
- `tests/`: strict-warning and Clang ASan/UBSan suites for all portable cores.

## Build and test

```sh
tools/driver test dart
common/dart/tests/run-host-tests.sh
tools/driver build dart
tools/driver package dart
tools/driver verify dart
```

The DART and SART cores are MIT-derived from Aura (inherited Asahi m1n1);
detailed provenance remains in the source headers and
[`DART_HANDOFF.md`](DART_HANDOFF.md).
