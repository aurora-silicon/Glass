# Apple AGX WDDM miniport

WDDM 2.1 display+render miniport for Apple AGX GPUs (`ACPI\NTAS0024`). It compiles the
portable AGX cores from `AppleAgxGpu` directly and adds dxgkrnl/VidMm/scheduler
policy, Windows resource bindings, and D3DKMT integration.

## Status

- The ARM64 `/W4 /WX` package builds, signs, installs, and has been admitted by
  dxgkrnl on J414s/G14S hardware.
- The nine-stage hardware transaction completes and dxgkrnl creates the system
  paging process.
- The latest live blocker was `VIDEO_MEMORY_MANAGEMENT_INTERNAL 0x10e/0xb`
  after a repeated-invalid initial leaf update. The partial 4 KiB-to-16 KiB
  coalescing case now has a focused source fix and host regression test; the
  fix still needs the next signed hardware run.
- Nothing here yet demonstrates rendered desktop output.

## Ownership model

`AppleAgxWddm` is the sole production owner of AGX power, firmware, UAT/ASIDs,
allocations, queues, and render/compute submission. `AppleDisplay` owns the
separate DCP/scanout engine. They meet through dxgkrnl allocation/scanout
contracts rather than sharing AGX internals.

The legacy `AppleAgxGpu` render node is a portable-core producer and diagnostic
reference. Production firmware must not publish both AGX hardware IDs or start
two allocators against the same GPU.

## DDI contract

The miniport pins the WDDM 2.1 interface layout (`AGXW_DDI_INTERFACE_VERSION`
0x6003) and implements device/context, allocation, paging, GPUVA submission,
bounded render translation, queue, completion, and capability paths. 2.1 rather
than 2.0 because MPO3 -- the multi-plane-overlay revision modern dxgkrnl calls,
and the one DWM needs before it will build a flip-model composition target --
has no member in `DRIVER_INITIALIZATION_DATA` below 2.1. The memory model is
still WDDM 2.0 GpuMmu; that is a separate axis from the DDI revision. Present fails closed until a rendered shared
allocation can be handed to `AppleDisplay`; returning success with stale pixels
would be incorrect.

User contexts use final GPU virtual addresses. Paging retains the legacy no-op
patch callback required by the observed dxgkrnl sequence. Unsupported recovery
features are reported as unsupported capabilities rather than success stubs.

## Layout

- `CONTRACT.md`: kernel/userspace ABI.
- `core/`: WDK-free contracts, memory, VM/UAT, paging, queue, render, scanout,
  firmware, and submission logic.
- `km/`: WDDM lifecycle and DDI bindings.
- `tests/`: host suites and source/package contract checks.
- `AppleAgxWddm.inx`, `.cdf`, `build-macos.sh`: package definition and build.

## Build and test

```sh
drivers/AppleAgxWddm/tests/run-host-tests.sh
drivers/AppleAgxWddm/build-macos.sh
tools/driver package agx-wddm
tools/driver verify agx-wddm
```

The UMD/ICD payload must remain a catalogued package member. HVCI compatibility
is not established.

## Primary surface diagnostics

Build the ARM64 probe with `drivers/AppleAgxWddm/tools/build-memory-probe-macos.sh`.
On Windows, run `agxw-memory-probe.exe --primary-diagnostics` before creating a
flip swap chain, while the surface is held, and again after the process exits.
Save each result with the driver revision and the board ID.

- `PRIMARY_POOL` reports the pool used for display surfaces. Check the page
  size, leased pages, largest free run, snapshot reservations and failed
  lease count. On a machine with `ready=0`, also inspect `BACKING_POOL`.
- `PRIMARY_ALLOC` counts live allocations and open references separately.
  `PRIMARY_PINS` identifies display, submission and read references.
  `pending_retire` counts allocations awaiting destruction.
- `PRIMARY_LIFECYCLE` and `ALLOC_DDI_ERRORS` record cumulative activity.
  Compare idle samples across repeated process exits. The compositor can
  keep its own buffers open, so an idle pool can still have leases.

The short report requires diagnostics v143. Older v142 probes can still
request the original 14,496-byte record. Use `--paging-diagnostics` with the
new probe to read either version. A v142 report omits primary counters.
