# Wireless DART handoff ABI v2: discovery contract

## Status and scope

This document is the authoritative, implementable contract between:

- **the producer**, m1n1's preboot BCM4388 SID-1 deny-all handoff
  (`src/wireless_handoff.c`, `src/wireless_handoff_abi.{c,h}` on
  `feature/j414s-windows-unified`, HEAD `3994baa8` at the time of writing --
  `m1n1` is owned and concurrently edited by another agent; re-read the
  cited files before assuming this description is still current), and
- **the consumer**, `AppleDart.sys`
  (`drivers/AppleDart/AppleDartWirelessHandoffCore.{c,h}`, this repository).

It exists because `AppleDart.sys` used to hardcode the persistent J414s
BCM4388 page-table carveout at a fixed physical address
(`0x10022000000`/`+0x10000`), while the current unified m1n1 allocates that
64-KiB carveout **dynamically** from the top of memory
(`top_of_memory_alloc()`) and never lands at that fixed address on a real
boot. That mismatch -- not merely an unset feature flag -- is why wireless
could never come up. A legacy fixed-layout installer
(`bcm4388_legacy_dormant_handoff_install` in
`src/bcm4388_handoff.c`) exists in the unified m1n1 binary with zero call
sites; it is retained for reference only, is explicitly documented as
fixed-layout/legacy/incompatible with the current ABI, and **must not** be
revived to "fix" this mismatch. The fix is discovery, not re-pinning a new
constant.

**As of the commits cited above, the producer side already implements this
exact contract.** This document formalizes what it does so `AppleDart.sys`
(and any reimplementation) can be built or reviewed against a single written
spec instead of by re-reading `wireless_handoff.c` from scratch, and so a
future change to either side has something concrete to diff against.

## Why a self-describing descriptor, not just an ACPI resource

Four discovery mechanisms were considered:

1. **A fixed reserved-memory descriptor at a well-known address.** Rejected:
   this is exactly the bug being fixed -- there is no address that is valid
   for every boot, since the reservation is allocated dynamically from a
   monotonic top-of-memory allocator whose result depends on installed RAM
   and `boot_args` layout.
2. **An ACPI `_DSD` property naming the base/size directly, with no
   self-validation.** Rejected as the *sole* mechanism: a `_DSD` package is
   static, build-time data (see below); it can describe what the firmware
   *intended* to publish, but it cannot itself prove the region actually
   contains a live, complete, uncorrupted m1n1 handoff. A `_DSD`-only design
   would silently read garbage if the pinned build-time value and the actual
   runtime capture ever drifted -- exactly the ABI-drift failure class this
   project has already been bitten by more than once.
3. **A coarse "where to look" channel on the Mu `DRT0` ACPI device.** This
   is real and necessary -- it is how the driver discovers *where* to look
   at all -- but such a channel only proves an address and a length were
   published; it proves nothing about what is actually stored there.
4. **A well-known signature-tagged, checksummed header inside the reserved
   region itself.** This is the chosen mechanism, used *together* with (3).

**Decision: combine (3) and (4).** The ACPI channel is the *coarse*
discovery step -- it hands the driver a physical base and length without the
driver ever comparing that base to a hardcoded constant. The self-describing
descriptor at a fixed *offset* within that region is the *fine* validation
step -- it proves the region actually holds a complete, uncorrupted,
version-matched m1n1 handoff before the driver trusts a single byte of it.
This is strictly stronger than either alone: an ACPI-only design trusts
firmware; a descriptor-only design has nothing to point the driver at the
right physical address in the first place.

### What form channel (3) takes, and why it is not `_CRS` (2026-07-30)

`DRT0` originally implemented (3) as a `_CRS` with two `QWordMemory`
consumer descriptors. **That form is dead and must not be revived for the
reservation.** PEI publishes the reservation as an
`EFI_RESOURCE_SYSTEM_MEMORY` resource HOB *and* an `EfiReservedMemoryType`
allocation HOB, and Windows' root memory arbiter builds its assignable
range list by subtracting exactly that class of range. A device asking for
it is refused, and because a refused descriptor fails the whole devnode --
there is no partial grant and no fallback -- `ACPI\NTAS0011` reached
`CM_PROB_NORMAL_CONFLICT` with nothing assigned, starving all three PCIe
endpoints of their DART provider.

Channel (3) is therefore a set of integer methods on `DRT0`, evaluated by
`AppleDart.sys` with `IOCTL_ACPI_EVAL_METHOD` against its own PDO and mapped
with `MmMapIoSpaceEx`. The values are TRUE physical addresses, so every
physical-equality check in this document is unchanged:

| Method | Meaning |
| --- | --- |
| `DRTB` / `DRTH` | T8110 register aperture base, and its bits 63:32 |
| `DRTL` | aperture length (`0x4000`) |
| `RSVB` / `RSVH` | this boot's reservation base, and its bits 63:32 |
| `RSVS` | reservation size (`0x10000`) |

The `*H` methods exist because both bases exceed 32 bits while
`ACPI_METHOD_ARGUMENT`'s integer union member is a `ULONG` in every layout
`acpiioct.h` defines; a high half always fits in 32 bits and so survives any
truncation. They are optional on the firmware side and repair-only on the
driver side. Independently, a reservation base below 4 GiB is rejected
outright, since Apple silicon DRAM begins at `0x10000000000`.

The register aperture is a different case from the reservation: it is
genuine MMIO outside DRAM with no competing claimant, so publishing it in
`_CRS` would be legitimate. It is not published there today only because the
method channel must exist anyway for the reservation, so a `_CRS` aperture
would add an arbiter dependency with no fallback and no benefit.
`AppleDart.sys` nevertheless accepts an aperture-only `_CRS` and requires it
to agree with `DRTB`/`DRTL`, so restoring one is a firmware-only change.

Producer side: `NtasiInstallWirelessDartTable()` in
`Silicon/Apple/AppleSiliconPkg/Drivers/AcpiPlatformDxe/AcpiPlatform.c`.
Consumer side: `AppleDartAcpiDiscoveryCore.{c,h}` (portable, host-tested
decode and validation) driven from `AppleDartEvtPrepareHardware`.

The superseded static `WDRT.asl` also published an informational `_DSD`
package naming the ABI version/descriptor-offset/descriptor-size
(`ntasi,wireless-handoff-abi` = 2, `ntasi,wireless-handoff-descriptor-offset`
= `0xc000`, `ntasi,wireless-handoff-descriptor-size` = 96); the
runtime-generated SSDT that replaced it does not, and does not need to.
`AppleDart.sys` does **not** need to parse `_DSD` at runtime either: the
values it names are fixed constants of the ABI itself, already compiled into
both `wireless_handoff_abi.h` (m1n1) and `AppleDartWirelessHandoffCore.h`
(this repository). The `_DSD` package is retained as human/tooling-readable
documentation of the contract, not as the driver's source of truth --
the descriptor's own signature and CRC32s are strictly stronger proof than
trusting a static ACPI property, since they also catch a truncated or
corrupted publish that `_DSD` alone could never detect.

## Where the reservation lives

The reservation is a 64 KiB (`0x10000`), 16 KiB-aligned region carved from
the top of physical memory by m1n1 before it starts Mu
(`wireless_handoff_init()`, called from the m1n1 proxy/boot-script layer with
a caller-supplied `reservation_base`/`reservation_size`; m1n1 itself performs
no allocation policy beyond validating the supplied range -- see
`wlan_validate_reservation()`). The range must satisfy, and m1n1 enforces:

- `reservation_size == 0x10000` exactly.
- `reservation_base` is 16 KiB aligned.
- `reservation_base >= boot_args.phys_base + boot_args.mem_size + 0x4000`
  (a 16 KiB guard above the reduced `boot_args` top -- this proves Mu cannot
  ever allocate the same range as ordinary `SystemMemory`).
- `reservation_base + reservation_size <= ALIGN_DOWN(boot_args.phys_base, 4 GiB) + mem_size_actual`
  (the range is real, populated DRAM).

**Mu's role is to reserve and publish this exact range, never to invent
it.** This used to be done by pinning a same-instance
`ntasi.j414s.wireless-handoff.v2` capture manifest into
`PcdAppleWirelessDartPageTableBase/Size/Limit` at build time, and hence into
the static `WDRT.asl`. **Both of those are gone.** `MemoryInitPeiLib.c`'s
`NtasiDeriveWirelessReservation()` now derives the reservation at PEI
runtime from that boot's own `boot_args`, authenticates the ABI v2
descriptor at the derived address, and hands the result to DXE in a GUID
HOB; `AcpiPlatformDxe` re-authenticates the descriptor itself before
publishing anything. So the `wireless` profile takes no manifest, nothing is
baked in at build time, and a boot on which derivation or authentication
fails withholds `DRT0` entirely rather than publishing a stale address.

(The `Pcd*` route was not merely superseded, it was broken: those PCDs are
`[PcdsPatchableInModule]`, i.e. per-module copies, so PEI's `PatchPcdSet64`
wrote PrePi's copy while `AcpiPlatformDxe` read its own never-patched
default of zero -- and `DRT0` was therefore withheld on *every* boot while
the log blamed PEI. Do not reintroduce a patchable-PCD hand-off between
phases.)

`AppleDart.sys` does not know or care how the published value was arrived
at -- it only discovers whatever ACPI reports and then validates it via the
descriptor below.

## Region layout (all offsets relative to the reservation's physical base)

| Offset | Size | Content |
| ---: | ---: | --- |
| `0x0000` | `0x4000` (16 KiB) | L1 page table (see below) |
| `0x4000` | `0x4000` (16 KiB) | Dedicated MSI L2 page table |
| `0x8000` | `0x4000` (16 KiB) | Reserved for the Windows-owned client L2 table. Aura/m1n1 never writes this page; it must read as all-zero at handoff validation time, before `AppleDart.sys` (`AppleDartClientServer.c` / `AppleDartClientTableCore.c`) installs `L1[16]` and populates client mappings here. |
| `0xc000` | `0x4000` (16 KiB) | The 96-byte descriptor (below), followed by zero padding to the end of the page. |

L1/MSI-L2 content: `L1[127]` points at the MSI L2 table; `MSI_L2[2047]`
identity-maps physical page `0xffffc000` (containing the APCIE MSI doorbell
at `0xfffff000`, offset `0x3000` into that page). Every other L1/MSI-L2 entry
is zero. `AppleDart.sys` validates this exact shape today via
`ntasi_dart_runtime_validate_inherited_deny_all()`
(`AppleDartRuntimeCore.c`), scoped to the first three 16 KiB pages
(`0x0000`-`0xbfff`); the fourth page is validated separately, as it is not
all-zero on a live handoff.

## The descriptor (96 bytes, offset `0xc000`)

Little-endian, no implicit padding (`__attribute__((packed))` on the m1n1
side; the consumer decodes each field explicitly at its fixed byte offset
rather than relying on a matching C struct layout, so this is normative
regardless of compiler/ABI).

| Byte offset | Size | Field | Required value | Notes |
| ---: | ---: | --- | --- | --- |
| 0 | 4 | `signature` | `0x3248574e` (ASCII `"NWH2"`, little-endian) | |
| 4 | 2 | `version` | `2` | |
| 6 | 2 | `structure_size` | `96` | |
| 8 | 4 | `flags` | `0x00000001` (`INSTALLED`) | Exactly this value; no other bit is currently defined |
| 12 | 2 | `sid` | `1` | DART stream ID shared by Wi-Fi (RID `0x100`) and Bluetooth (RID `0x101`) |
| 14 | 2 | `page_shift` | `14` | 16 KiB DART granule |
| 16 | 8 | `reservation_base` | equals the physical base ACPI/PnP assigned to this resource | The load-bearing anti-spoofing/anti-staleness check: the descriptor must claim to be exactly where the consumer already found it |
| 24 | 8 | `reservation_size` | `0x10000` | |
| 32 | 8 | `guest_memory_top` | -- | Informational only. The consumer has no independent value to check this against and must not reject on it. |
| 40 | 8 | `physical_memory_top` | `>= reservation_base + reservation_size` | Internal-consistency bound only (proves the reservation is inside real DRAM); not compared to an external value |
| 48 | 8 | `dart_base` | equals the physical base of the sibling T8110 DART register resource | Ties the two independently ACPI-matched resources together |
| 56 | 8 | `l1_physical` | `reservation_base + 0x0000` | |
| 64 | 8 | `msi_l2_physical` | `reservation_base + 0x4000` | |
| 72 | 8 | `descriptor_physical` | `reservation_base + 0xc000` | |
| 80 | 4 | `l1_crc32` | CRC32 (below) of the 16 KiB L1 page | |
| 84 | 4 | `msi_l2_crc32` | CRC32 of the 16 KiB MSI L2 page | |
| 88 | 4 | `descriptor_crc32` | CRC32 of the 96-byte descriptor with this field itself zeroed during computation | Must be nonzero |
| 92 | 4 | `reserved` | `0` | |

## CRC32 algorithm

Standard bit-reversed CRC-32/ISO-HDLC (the same algorithm zlib/Ethernet/PNG
use), computed byte-at-a-time with no lookup table:

```
crc = 0xffffffff
for each byte b in data:
    crc = crc xor b
    repeat 8 times:
        if crc & 1: crc = (crc >> 1) xor 0xedb88320
        else:       crc = crc >> 1
result = crc xor 0xffffffff
```

Known-answer check: CRC32(`"123456789"`) = `0xcbf43926`.

For the descriptor's own `descriptor_crc32`: copy the 96 raw bytes, zero
bytes `[88, 92)` in the copy, then CRC the 96-byte copy. Do not exclude the
crc field from the input length; zero it in place instead, matching
`wireless_handoff_v2_descriptor_validate()` on the producer side exactly.

## Producer requirements (m1n1) -- already implemented; unchanged by this repository

`wireless_handoff_init(reservation_base, reservation_size)`
(`src/wireless_handoff.c`) must, in order, and does today:

1. Confirm exact J414s platform identity (`platform_is_j414s()`).
2. Validate the supplied reservation range (above).
3. Confirm both BCM4388 PCI functions (`01:00.0`/`01:00.1`) are present with
   the expected vendor/device identity and bus-master clear.
4. Confirm the T8110 DART at `0x594000000` is quiescent: correct page size
   (16 KiB) and PA width, SID count covers SID 1, `PROTECT` does not lock
   TCR/TTBR, the TLB command register is idle, SID-1 TCR/TTBR currently read
   zero, and no preexisting fault is latched.
5. Zero the whole 64 KiB reservation, then populate only `L1[127]` and
   `MSI_L2[2047]` as specified above (`wlan_build_tables()`).
6. Enable SID 1, install the L1 TTBR, enable SID-1 translation, and flush the
   SID-1 TLB via the same `0x80` register m1n1's general DART code uses
   (`dart_t8110_tlb_invalidate()`), polling for the busy bit to clear.
7. Configure the port-0 RID-to-SID mapping and MSI routing for both
   functions (`pcie_t602x_bcm4388_setup_port0()`).
8. Compute and write the descriptor last, after every table write is
   already visible (`wlan_publish_descriptor()`), then re-validate what it
   just wrote with the same predicate the consumer uses
   (`wireless_handoff_v2_descriptor_validate()`) before returning success.
9. On any failure after the first hardware write, best-effort roll back
   (disable stream 1, clear TCR/TTBR, flush) and return a nonzero status;
   `wireless_handoff_init()`'s caller must treat any nonzero result as a hard
   stop before starting Mu or Windows.

No part of this producer sequence is something a future implementer needs to
invent: it is fully present in `src/wireless_handoff.c`,
`src/wireless_handoff_abi.c`, and `src/wireless_handoff_abi.h` on the commits
cited above. A reimplementation targeting a different m1n1 tree should treat
those three files as the reference implementation of everything in this
section.

## Consumer requirements (`AppleDart.sys`) -- current implementation

`AppleDartEvtPrepareHardware` (`AppleDart.c`):

1. Evaluates `DRT0`'s ACPI integer methods (`DRTB`/`DRTH`/`DRTL` and
   `RSVB`/`RSVH`/`RSVS`) via `AppleDartDiscoverAcpiPlan()`, validates basic
   alignment/length bounds (`>= 0x4000` for the register aperture, `0x10000`
   for the reservation), and cross-checks `dart_base`/`dart_length` against the
   running SoC's **live ADT** `/arm-io*/dart-*` inventory
   (`AppleDartAdtDiscovery.h` + `ntasi_dart_acpi_plan_validate_adt()`, covering
   dual-die Ultra `/arm-io0` and `/arm-io1`). It accepts any live-ADT-verified
   DART aperture rather than hardcoding `0x594000000`, and records the matched
   ADT compatible generation (`T8020`, `T6000`, `T8110`, or `Gen3`) without
   collapsing `Gen3` into `T8110`.
2. Matches the page-table carveout by **length and 16 KiB alignment only**
   (`0x10000`, physical base `>= 4 GiB`), never by comparing its base to a
   compiled constant.
3. Validates the descriptor (`ntasi_dart_wireless_handoff_validate`,
   `AppleDartWirelessHandoffCore.c`): every field in the table above, in
   order, each with its own distinct status code and a specific `KdPrintEx`
   diagnostic naming the exact rejected field on failure.
4. Probes hardware `PARAMS1-4` via `common/dart/AppleDartCommon`
   (`apple_dart_probe_hw()`). Rejects `Gen3` (`dart,gen3`/`dart,t8152`),
   unknown, or conflicting generations with `STATUS_NOT_SUPPORTED` before
   writing any register.
5. Uses the *discovered* carveout physical base (not a macro) as the expected
   L1 physical address to validate the live inherited SID-1 domain and
   three-page deny-all table shape: `AppleDartValidateInheritedT8020Domain()`
   for **T8020**/**T6000** or `ntasi_dart_t8110_domain_validate_inherited()`
   for **T8110** (v1 and v2.2+/v2.4), paired with
   `ntasi_dart_runtime_validate_inherited_deny_all_for_params()` using the
   detected generation's `ntasi_dart_params`.
6. Any failure at any step fails closed (`STATUS_DEVICE_CONFIGURATION_ERROR` or
   `STATUS_NOT_SUPPORTED`, resources unmapped, no state retained) -- this
   discovery mechanism narrows *what* the driver trusts, it does not relax
   *when* the driver refuses to proceed.

`AppleDart.sys` performs no MMIO write anywhere in this *discovery and
validation* path; every check above reads only already-mapped memory.

### Writable mappings, normal runtime, and S4/D3 restore

Because `AppleDart.sys` is the active DART **provider** for `AppleBcmWifi` and
`AppleBcmBluetooth`, both resources are mapped `PAGE_READWRITE | PAGE_NOCACHE`
and writes are constrained in code by host-tested predicates:

- **Page tables.** Only the client L2 page (`+0x8000`) and the single L1 entry
  that points at it (`L1[16]`, covering the client IOVA window
  `0x20000000..0x21ffffff`) are written. `L1[127]`, the MSI L2 page, and the
  descriptor page are never modified.
- **Normal runtime register writes.** `AppleDartClientServer.c` gates every
  runtime MMIO write through `apple_dart_client_write_is_permitted()`
  (`common/dart/AppleDartCommon.c`), which permits only generation-appropriate
  SID-1 TLB invalidation (`T8020`/`T6000` `STREAM_SELECT` `0x34` +
  `STREAM_COMMAND` `0x20`; `T8110` v1 `TLB_CMD` `0x80` = `0x101`; `T8110`
  v2.2+/v2.4 `TLB_CMD` `0x80` = `0x8101`) plus T8110 v2.2+/v2.4 `FLUSH_UNLOCK`
  (`0x400`) and bound-SID W1C exception-ack writes. `TCR`, `TTBR`, `PROTECT`,
  and stream enable/disable aliases are never written during normal operation,
  and `Gen3` is always rejected.
- **Cold S4 / D3 resume register and L1 restore.** On warm S0ix resume,
  `TRANSLATE_ENABLE` and `L1[16]` remain intact and `AppleDartEvtD0Entry` /
  `AppleDartClientServerRestoreL1` perform zero writes. On cold S4/D3 resume
  (where DART hardware registers reset to zero and firmware re-initializes the
  reserved carveout back to deny-all), `AppleDartClientServerRestoreL1Locked()`
  serializes recovery under `Server->Lock`: `AppleDartEnsureHardwareRestored()`
  calls `ntasi_dart_resume_restore()` across `T8020`, `T6000`, `T8110` v1, and
  `T8110` v2 to restore SID-1 `STREAM_ENABLE`/`ENABLED_STREAMS`, `TTBR`, `TCR`,
  and TLB flush (gated by `AppleDartResume{T8110,T8110V2,T8020}WriteIsPermitted`
  and never writing `PROTECT`/`CONFIG.LOCK`), then clears `ClientL2`, marks
  pre-S4 client handles cold-cleared, restores `L1[16]`, and flushes SID 1.
- **Reversibility.** `EvtDeviceReleaseHardware` retracts every client mapping,
  clears `L1[16]`, flushes, and then *proves* the carveout is byte-for-byte
  pristine again. This matters because the descriptor's `l1_crc32` covers the
  whole L1 page and `ntasi_dart_runtime_validate_inherited_deny_all_for_params()`
  requires the client L2 page to read as all-zero: a provider that left its
  entries behind would fail its own validation on the next start, and that
  failure would look like a corrupted Aura/m1n1 handoff rather than a
  self-inflicted one.

Consequently the descriptor and deny-all validation above is a strict **one-shot
gate**: it runs against a still-pristine carveout, and only once it has passed
does the provider become usable. See
[`AppleDartClientServer.h`](AppleDartClientServer.h) for the full ordering
contract and [`../AppleBcmCommon/AppleDartClientAbi.h`](../AppleBcmCommon/AppleDartClientAbi.h)
for the client interface this enables. (Note: the sibling portable SART cores
in `drivers/AppleDart/AppleSart*.{c,h}` are independent of this wireless DART
handoff and support SART v0/v2/v3/v4 for `AppleNvme`.)

## What would need to change if the ABI itself changes

If a future m1n1 change bumps `WIRELESS_HANDOFF_V2_VERSION`, adds fields, or
moves the descriptor offset, this is a breaking ABI change and must ship as
a new version constant, not a silent reinterpretation of the existing
`version = 2` layout. `AppleDart.sys` will reject an unrecognized version
with `NTASI_DART_WIRELESS_HANDOFF_ERR_VERSION` and a specific log line,
rather than attempting to interpret bytes it does not understand.
