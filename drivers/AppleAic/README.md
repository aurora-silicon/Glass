# Apple Interrupt Controller contract cores

Portable AIC, dynamic `ntoskrnl` resolution, and vGIC contract code consumed by
the loadable Windows HAL extension under [`../AicHal`](../AicHal). This
directory is a shared C11 library, not a KMDF driver, and intentionally
contains no `.inx` or `.vcxproj`.

## Supported models

- **AIC1:** `T8103` (M1) register, target, event, Fast-IPI, EOI, and CSRT/MSI
  (`[704, 736)`) model (`aic1_*`).
- **AIC2:** `T6000`/`T6001` (M1 Pro/Max), `T6002` (M1 Ultra, dual-die, 20c),
  `T8112` (M2), `T6020`/`T6021` (M2 Pro/Max), and `T6022` (M2 Ultra, dual-die)
  layout, CSRT, `ALI2` alias tables, MSI bank, event, and Fast-IPI models
  (`aic2_*`, including `aic2_ipi.{c,h}` preserving `Aff1` cluster+die bits
  across dual-die Ultra topologies).
- **AIC3:** Multi-die layout, CSRT, `ALI2` alias tables, event, mask, and EOI
  models (`aic3_*`), with platform fixtures for `T8122` (M3), `T6030` (M3 Pro),
  `T6031`/`T6034` (M3 Max), `T6032` (M3 Ultra, dual-die), `T8132` (M4),
  `T6040`/`T6041` (M4 Pro/Max), `T8142` (M5), `T6050`/`T6051` (M5 Pro/Max), and
  `T8152` (M6).
- **Native normalization & routing:** One validated generation-neutral
  interface over AIC1/AIC2/AIC3 CSRT payloads, `ALI2` published-GSIV ↔
  physical-IRQ translation, line-state admission, forward-queue arbitration,
  transport, and doorbell contracts (`aic_native*`, `aic_target*`,
  `aic_csrt_common*`).
- **Dynamic `ntoskrnl` resolution:** Image-byte PE/instruction resolver
  (`nt_kernel_resolve.{c,h}`) and host corpus checker (`nt_resolve_check.c`,
  checking `26200.8037`, `26200.9168`, `26100.10248`, and any additional ARM64
  kernel supplied via `AURORA_NT_KERNEL_CORPUS`).
- **vGIC:** Aura EL2 list-register, distributor/redistributor, SGI, MADT, and
  GTDT models for the emulated-GIC boot path (`vgic_*`).

Platform files are host fixtures and reference profiles for named machines, not
generic defaults. Real firmware (Aura + Mu) derives controller bases, geometry,
CPU topology, and board data from the active target's live ADT and publishes a
matching versioned CSRT payload.

## Status

All layouts, runtime state machines, table codecs, dynamic kernel matchers, and
emitters are host-tested without WDK or MMIO. The loadable HAL-extension
adapter and its Windows registration gates live in [`../AicHal`](../AicHal),
which is the authority for native Windows deployment status.

## Layout

- `aic{1,2,3}_*.c`, `.h`: generation-specific CSRT, layout, platform fixture,
  IPI, and runtime components.
- `aic_csrt_common.{c,h}`, `aic_native*.{c,h}`, `aic_target.{c,h}`: shared
  CSRT, validation, alias-translation, target, transport, and doorbell
  contracts.
- `nt_kernel_resolve.{c,h}`, `nt_resolve_check.c`: dynamic ARM64 `ntoskrnl`
  symbol resolver and corpus checker.
- `vgic_*.c`, `.h`: Aura emulated-GIC models and ACPI tables.
- `emit_*.c`: offline CSRT/MADT/GTDT emitters.
- `J414S_AIC2_TARGET_CODES.md`, `J414S_FAST_IPI_TRANSPORT.md`: measured J414s
  AIC2 target-code and Fast-IPI hardware notes.
- `tests/`: strict-warning and Clang ASan/UBSan acceptance suites (18 test
  binaries plus optional kernel-corpus and ADT GSIV-allocation gates).

## Test

```sh
tools/driver test aic-hal
# or directly:
drivers/AppleAic/tests/run-host-tests.sh
```

Source files carry detailed provenance and MIT SPDX headers.
