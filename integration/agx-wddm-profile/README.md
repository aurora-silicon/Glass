# J813 profile and UAT boundary replay

> [!NOTE]
> **Historical Nov 2026 bring-up record (superseded on `unified-windows`).**
> This document describes the initial inert `CAPS_PROBE`-only J813 profile
> slice when J813 FULL mode was still refused. On `unified-windows` HEAD,
> `AppleAgxWddm.sys` (`DriverVer 0.1.999.0`, `AgxwStartMode=2`) ships unified
> FULL display+render across M1–M6 (`ACPI\AURAAGX0` + SoC `_CID`s including
> `ACPI\AURA8171` for J813) with full G17 firmware boot, render/compute, DCP
> scanout, and native Mesa UMDs. See
> [`drivers/AppleAgxWddm/README.md`](../../drivers/AppleAgxWddm/README.md).

This slice adds an explicit, inert J813/G17 diagnostic profile to the existing
WDDM driver. It carries 42-bit input/output address limits through the native
capability, VM creation and command-copy interfaces. It does not enable J813
GPU execution, install a driver, or establish hardware identity.

`AgxwDiagnosticHardwareProfile` is a driver-key DWORD: absent/0 preserves the
existing G14 profile; 1 requests J813 only when `AgxwStartMode` is CAPS_PROBE.
Other values, malformed data, access errors and J813 FULL are refused. Selection
happens before retained-resource cleanup or hardware callbacks. A selected
profile cannot change during an adapter lifetime. Same-profile G14 restart
keeps the existing lifecycle. No INF sets the new value.

The J813 adapter identity hardware fields are unverified/zero and GPUVERSION
explicitly says `Requested J813 G17 (unverified)`. GET_PARAMS retains its existing
requirement for valid measured parameters; this profile does not synthesize them.
A registry request must not become proof
that a T8142 or its firmware is present. The adapter field is appended after
existing diagnostics so previously pinned crash-field offsets remain stable.

## Geometry and ownership

| Property | Existing G14 | Requested J813 |
| --- | --- | --- |
| UAT input bits | 39 | 42 |
| Enforced output limit in command reader | Existing behavior | 42 bits |
| Hardware page / levels | 16 KiB / 3 | 16 KiB / 3 |
| Hardware root entries | 8 | 64 |
| WDDM logical index bits, leaf to root | 13 / 11 / 3 | 13 / 11 / 6 |
| Fixed private VM range | Existing top-of-VA reservation | `[0x1000400000, 0x1800000000)` (G17 driver objects; client pages may sit below it) |
| J813 runtime admission | N/A | CAPS_PROBE only |

WDDM counts leaf indices in 4 KiB units. Both page-table segment fields remain
aperture segment 1, and table allocation size/alignment remain 16 KiB. See
Microsoft's [GPU virtual address description](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-virtual-address)
and [page-table descriptor contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_page_table_level_desc).
J813 does not claim unverified NX or cache-coherent support and requires an idle
address space for page-table updates in the diagnostic
[MMU capabilities](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_gpummucaps).

The J813 user window is Linux's M5 UAPI VM range, `0x4000` to the exclusive
upper bound `(1 << 42) - 0x8000`; the command reader, read ranges and binds
accept it minus the fixed private range. Command pointers inside a render
command and the USC window start at the public M5 `DRIVER_BASE`
(`0x1000000000`, the profile's `driver_base`), as Linux's
`user_range_contains` and `QueueUscWindow::validate` (integration/agx-wddm-g17-va).
Only its first 4 GiB is the compact aperture. Although Linux supports variable
private reservations, this first slice rejects every J813 reservation other
than the exact fixed default before calling a backend. Supporting variable
ranges requires propagating the actual reservation into every command reader.

The existing UAT walker remains the translator. A profile-aware wrapper checks
the complete 64-slot TTBAT interval before slot arithmetic and checks every
physical table/payload access against OAS. A wrapping base is rejected before
any read callback. Existing G14 wrapper APIs preserve their prior behavior.

## Public provenance

The implementation is original C using the existing MIT UAT core, not copied
firmware or proprietary driver code. These immutable public sources were also
retrieved anonymously to verify availability:

- Linux `e50ba38b24140fc0751b811ea093c8f843bcec76`:
  [M5 geometry and command admission](https://github.com/aurora-silicon/linux/blob/e50ba38b24140fc0751b811ea093c8f843bcec76/drivers/gpu/drm/asahi/m5/drm.rs),
  [M5 private VA contract](https://github.com/aurora-silicon/linux/blob/e50ba38b24140fc0751b811ea093c8f843bcec76/drivers/gpu/drm/asahi/m5/vm_layout.rs), and
  [page-table geometry](https://github.com/aurora-silicon/linux/blob/e50ba38b24140fc0751b811ea093c8f843bcec76/drivers/gpu/drm/asahi/pgtable.rs).
- Mesa `3d7e4883c9f34189a067fab8691b31d11fabc5cd`:
  [M5 VA constants](https://github.com/aurora-silicon/mesa/blob/3d7e4883c9f34189a067fab8691b31d11fabc5cd/src/asahi/lib/agx_m5_va.h), including the 32 GiB default private reservation.

## Repeatable offline validation

Prerequisites are LLVM (`clang-cl`, `lld-link`), `qemu-system-aarch64`, and the
same extracted WDK/SDK 26100.6584 dependencies used by `build-macos.sh`.
`--workspace` points at the directory containing `build/deps`; it can also be
supplied through `AURORA_ASAHI_WORKSPACE`. `CLANG_CL` and `LINKER` override LLVM
paths. The output directory must not exist.

```sh
python3 integration/agx-wddm-profile/run.py \
  --workspace /path/to/asahi-workspace \
  --output build/agx-wddm-profile-check
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  OUT_DIR="$PWD/build/agx-wddm-profile-driver" \
  drivers/AppleAgxWddm/build-macos.sh
```

The replay compiles the actual native registry selector, GPUVERSION query,
capability helper, VM lifecycle and command reader against real WDK headers,
then executes ARM64 code under QEMU TCG. Physical-memory callbacks expose
explicit three-level tables: root slot 63 reaches a known command payload at a
physical address above 1 TiB; slot 7 cannot substitute for it. It checks exact
command bytes, permission/translation failure, private-range admission and
absence of forbidden physical callbacks. Registry and VM ownership callbacks
are the modeled boundaries. The complete driver build checks the native call
sites; the replay does not execute Windows PnP or dxgkrnl.

`result.json` records all source/header hashes, compiler and QEMU commands,
PE/image hashes, assertion count and failures. `build.log` and `console.log`
retain raw output. A result requires at least 43 assertions, explicit PASS,
zero failures and successful QEMU exit. The failure model precedes this slice
in [FAILURE-MODEL.md](FAILURE-MODEL.md).

## Remaining acceleration work

J813 FULL must remain refused. This does not port G17 firmware graph/layouts,
trusted resource/identity handoff, two-processor ASC/RTKit startup, publication
ordering, interrupts, completion, preemption, reset or display presentation.
Other legacy execution paths still contain G14 assumptions and are unreachable
for J813 through this diagnostic selection. It also does not qualify a G17 UMD
package or its private KMD ABI on Windows.

The next substantive slice is the retained G17G/25G76 firmware graph behind the
existing ownership interfaces, with public-layout serialization and rejection
replays. Public Linux's [resource owner](https://github.com/aurora-silicon/linux/blob/e50ba38b24140fc0751b811ea093c8f843bcec76/drivers/gpu/drm/asahi/m5/resources.rs)
requires retaining allocations until both firmware processors stop; its
[session failure path](https://github.com/aurora-silicon/linux/blob/e50ba38b24140fc0751b811ea093c8f843bcec76/drivers/gpu/drm/asahi/m5/live_boot.rs)
explicitly distinguishes a stop request from proven halt and retains failed
owners until reboot. A Windows reset/remove path cannot safely turn that into
successful reclamation without an independently qualified drain/halt contract.
Hardware qualification remains required before this repository's merge gate.
