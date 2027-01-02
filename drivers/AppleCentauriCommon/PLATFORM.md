# N1 Control and DART integration

This component implements the Apple N1 Control boot sequence and the shared
SID-0 DMA domain owner across N1-capable Apple Silicon SoCs (`T8142`
`j813`/`j815`, `T6050`/`T6051` `j714s`+, `T8152` `j804`, and future M6+ N1
chips). The accompanying `AppleCentauriBus.sys` (`DriverVer = 0.2.14.1`) links
this library and supplies the exclusive `ACPI\AURA8130` Windows backend,
including live-ADT resource validation, firmware SHA-256 authentication, MSI/IRQ
setup, Gen3 DART EL2 TLBI, and the measured PCIe bridge transition. Missing host
callbacks are errors; there is no physical-address DMA fallback, and radio
drivers strictly require their platform provider.

On Gen2 DART v2.2+, startup checks bounded exception bitmap words (`0x4000+4*i`),
acknowledges only stale SID0 faults with ordered readback, checks v2.3+ block
errors (`0x704`), and conditionally issues diagnostic unlock (`0x400`, distinct
from v2 SID0 flush `0x8100`). Foreign or persistent faults stop admission
without table publication. Every reported stream must have zero TCR/TTBR before
startup writes and again before controller-global unlock; the driver never
clears inherited translations, and interrupt masking remains unchanged. See
[the DART v2 failure model and production replay](../../docs/j813-n1-dart-v2.md)
*(note: that bring-up note predates Gen3 DART `0x300..0x3ff` support documented
below)*.

## Reference and scope

Reference: Linux `78828af3d92757f15a2fae3eeac3ed1e31d17970` (Aurora Linux tree):
`drivers/net/wireless/apple/centauri/{centauri_pci,centauri_ipc,centauri_port}.c`,
`arch/arm64/boot/dts/apple/t8142-j813-wifi.dts`, and
`drivers/iommu/{apple-dart,io-pgtable-dart}.c`.

### Multi-SoC chip, board, and Gen2/Gen3 DART admission (`CentauriPlatformCore.c`)

- **Supported chips (`AppleCentauriIsN1CapableChipId`):** `0x8142` (`T8142`),
  `0x6050..0x6fff` (`T6050`/`T6051` and future Pro/Max/Ultra), and
  `0x8152..0x8fff` (`T8152` and future base SoCs). M1–M4 Broadcom SoCs
  (`0x8103`, `0x8112`, `0x8122`, `0x8132`, `0x6000..0x6041`) are rejected.
- **Board & profile:** Live ADT `/chosen/board-id` must be in `1..0xff`
  (`AppleCentauriResolveLiveBoardId`, fail closed if missing/zero/out-of-range);
  `cfg->profile` must be nonzero (`CEN_CORE_PROFILE = 0x32354776`, optionally
  OR'd with `CEN_CORE_PROFILE_GEN3 = 0x80000000`).
- **RID/SID & domain geometry:** All three functions (RIDs `0x100`, `0x101`,
  `0x102`) map to **shared SID 0** on `dart-apcie0`. The core uses an owned,
  initially disabled/unprotected T8110/Gen3-compatible page-table domain with
  16-KiB pages (`((p1 >> 24) & 15) == 14`), 42-bit physical addresses, a
  bounded 256-MiB IOVA aperture (`CEN_CORE_APERTURE`) below 4 GiB (at
  `0x20000000`), and 96 allocation slots (`CEN_CORE_SLOTS`). It never adopts
  inherited OS tables.
- **Gen2 vs Gen3 DART versions (`cen_core_init`):**
  - **Known Gen2 (`0x8142`, `0x6050`, `0x6051` without `CEN_CORE_PROFILE_GEN3`):**
    admits `dart_ver` in `0x100..0x2ff`. Versions `>= 0x202` add the v2
    invalidation bit (`0x8100`); every command waits for BUSY (`0x80` bit 31)
    before and after.
  - **Gen3 (`CEN_CORE_PROFILE_GEN3` or `chip == 0x8152`):** admits `dart_ver` in
    `0x300..0x3ff`. `idle()` is a no-op; `admit_fault_state()` still verifies
    and clears stale SID0 exception bitmap bits (`0x4000`) without touching
    Gen2-only `block_error`/`diagnostic_lock` registers; and `flush()` writes
    SID `0` to the sentinel offset `CEN_DART_GEN3_TLBI_REG` (`0x20000`), which
    `AppleCentauriBus.c` forwards to Aura EL2 via `N1_TLBI_CALL` on the boot
    CPU (`KAFFINITY 1`).
  - **Future M6+ SoCs:** admit `dart_ver` in `0x100..0x3ff`.

The boot sequence owns the full FTAB, ROM scatter descriptor, MSI mailbox,
expanded secondary `2ftb` buffer (and its optional `cras` crash region exposed
via `cen_core_crash()`), Control context, messages, `mswc`/`mswb`/`msww`
memory-swap images, and CCHI buffers. Radios acquire leases only after
Control/CCHI succeeds and their execution/IPC registers read `2`/`0`. Radio
allocations are owned by the provider independently of the consumer's WDF
object tree, and releasing one radio does not reset the sibling.

## Failure model (before implementation)

- Wrong board/profile, unconfirmed RID/SID mapping, locked/inherited DART,
  unsupported page geometry/version, or out-of-range table PA must fail before
  active DART writes. No broad reset, unprotect, or bypass path is permitted.
- Null callbacks, malformed allocation tokens, physical/virtual overlap,
  unaligned addresses, rounding overflow, exhausted slots/aperture, or a PA
  above 42 bits must not publish a DMA address. **Alignment contract:** only
  the PA/IOVA is DMA-visible and must be 16-KiB aligned; Windows maps
  contiguous memory on 4-KiB pages at an unrelated CPU VA, so `validmem()` and
  `CenDmaValid()` require 8-byte natural alignment on the CPU VA (`AppleCentauriBus`
  allocates DART page tables `MmNonCached` and coherent endpoint DMA buffers
  `MmCached`).
- PTEs must use the T8110 leaf encoding, remain absent outside allocated ranges,
  and become visible before invalidation. BUSY-before, BUSY-after, and failed
  barriers/writes/EL2 TLBI calls must retain memory and stop admission; a failed
  flush must never turn into a successful free.
- Firmware authentication refusal, duplicate/missing FTAB tags, truncated
  tables, overlapping secondary regions, and overflow must be rejected before
  triggering ROM DMA. Synthetic firmware is used only by offline tests.
- ROM response without stage 4, failed bridge transition, missing functions,
  OS stage 3, timeout, wrong IPC state, malformed CCHI response, or a radio not
  at `2`/`0` must never produce an acquirable lease.
- Each lease owns only its allocations. Double acquisition, stale tokens,
  cross-radio frees, free-before-quiesce, and release-with-live-buffers fail.
  Failed consumer preparation must quiesce an acquired lease even if it has
  not yet published an IPC context; otherwise its buffers cannot be freed.
- A failed per-function drain retains that function's memory. A failed global
  drain or DART detach retains all tables and mappings. No destructor silently
  frees buffers still reachable by DMA.

## Implemented component boundary

`CentauriPlatformCore.c` implements the boot sequence, Gen2/Gen3 DART encoding,
mapping lifetime, standby quiescence (`cen_core_standby_quiesce()`), lease
abandonment on owner teardown (`cen_core_abandon_leases()`), crash-region lookup
(`cen_core_crash()`), and exclusive radio leases without OS-specific calls.
`CentauriPlatformWdf.c` adapts those leases to `CEN_PLATFORM_INTERFACE` (128
bytes, version 1: `Acquire`, `Allocate`, `Quiesce`, `Free`, `Release`,
`BarStart`/`BarLength`, `RequestRecovery`, `FirmwareRevision`, `RegisterStandby`)
and `CEN_INTERRUPT_INTERFACE` (`CenPlatformProviderDescribeInterrupt`). It
validates each requesting radio's actual PDO and keeps the owning WDF object
referenced. These files build into `AppleCentauriPlatform.lib`, which
`AppleCentauriBus.sys` links against `ACPI\AURA8130` (see
[the bus backend contract](BUS.md)).

The owner performs these steps at `PASSIVE_LEVEL`:

1. Validate live-ADT 6-window `_CRS` resources, chip ID, live-ADT `board-id`,
   and SHA-256-authenticated `<board>-ftab.bin`; create its wait lock.
2. Provide every `cen_host` operation (authenticated immutable firmware,
   16-KiB-PA-aligned contiguous allocations, ordered MMIO + Gen3 EL2 TLBI,
   MSI/IRQ setup, proven DMA drains, and the measured bridge cycle).
3. Zero its embedded `CEN_PLATFORM_PROVIDER`, call
   `CenPlatformProviderInitialize`, attach `Recover` / `Standby` / `Interrupt`
   hooks, and call `CenPlatformProviderBoot`.
4. Bind both radio PDOs with `CenPlatformProviderBindRadio` and register
   `CenPlatformProviderDescribe` (plus `CenPlatformProviderDescribeInterrupt` on
   Alpha) on each radio child PDO.
5. During Modern Standby SoC deep sleep, quiet both radios and call
   `cen_core_standby_quiesce()` to clamp the N1 and disable DART SID0 while
   retaining memory until the wake reload.
6. On removal, stop publishing interfaces, drain pending queries, and call
   `CenPlatformProviderStop` (which abandons quarantined leases after consumer
   removal and runs whole-chip `cen_core_shutdown()` before freeing DART tables
   and slots) before releasing MMIO or DMA resources. A failed stop retains the
   owner reference and memory.

Each `cen_core` instance is a single boot epoch: a released radio cannot be
reacquired on the same firmware load, and a quarantined epoch cannot be reused.
Lifecycle recovery (radio restart/update, firmware fault reload, S4/Fast Startup
resume, and Modern Standby SoC-sleep wake) reloads a fresh epoch by restarting
`AppleCentauriBus` (`WdfDeviceSetFailed(..., WdfDeviceFailedAttemptRestart)`).

## Repeatable evidence and hardware status

```sh
# Offline Control/DART endpoint model (70 scenarios, ASan/UBSan + JSONL traces)
tools/driver test centauri-platform --out build/platform-model-new

# Portable multi-SoC / Gen3 DART / fail-closed unification host tests (ASan/UBSan)
drivers/AppleCentauriCommon/tests/run-host-tests.sh

# Offline PCIe reset/drain/IRQ/L1SS model (43 scenarios)
python3 tests/e2e/centauri-pcie.py --out build/pcie-model-new

# Real-WDK build, determinism, and PE verification E2E (22 checks)
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/driver test centauri-wireless --out build/platform-build-new
```

`tools/driver build centauri-platform --out <dir>` and
`tools/driver verify centauri-platform --out <dir>` build and verify the
platform library, bus, and radio drivers directly.

On physical hardware, this platform core and bus driver run daily on
`j813`/`j815` (`T8142`, Windows 11 ARM64 26100) and are in active bring-up on
`j714s` (`T6050`); `j804` (`T8152`, Gen3 DART) is host-verified awaiting
physical hardware sign-off.
