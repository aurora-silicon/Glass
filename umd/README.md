# Optional Triton D3D11 backend

Glass defaults to the [native Mesa D3D11 driver](../integration/agx-native-d3d11/).
This directory builds the optional `AuroraD3D11Triton.dll` path through DXVK and
Borealis. To reproduce that path, use `AGX_WDDM_D3D11_BACKEND=triton` for
the package, signing and verification steps. The diagnostic `AuroraD3D11.dll`
built here has the same filename as the native driver. Keep their output
directories separate.

## Status

The current build:

- links the vendored Triton DDI translation units and Aurora seams into
  `AuroraD3D11Triton.dll`;
- exports `OpenAdapter10_2`;
- bundles ARM64 `dxvk_d3d11.dll` and `dxvk_dxgi.dll`;
- has no static import of system `d3d11.dll`, `dxgi.dll`, or `d3d10.dll`;
- makes the renamed D3D11 backend import the renamed DXGI backend;
- audits exports, imports, architecture, unresolved symbols, and hashes; and
- passes the portable host and registration tests.

Offscreen compute and raster are live on AppleAgxWddm. Present-bound resources
first attempt a zero-copy runtime-owned D3DKMT allocation: Triton asks dxgkrnl
to allocate it, DXVK imports the process-local handle through Aurora's private
interop extension as a Vulkan linear image, and Borealis borrows it without
taking destroy ownership. Direct scanout is admitted only when Vulkan reports
offset zero and a row pitch equal to `width * 4`; Triton then waits for a real
GPU fence before handing that allocation to `pfnPresentCb`.
Some runtime allocations are scoped to the outer D3D device and cannot be
rebound by DXVK's nested device. That case uses a functional fallback: render
on Borealis, read back through a staging texture, Lock2 the runtime-owned
writeback allocation, copy exact rows, then submit that allocation through
`pfnPresentCb`. Shared/opened resources still require a real external-memory
alias and fail closed for unsupported shapes.

## Architecture

```text
system d3d11.dll
  -> AuroraD3D11Triton.dll      D3D11 DDI / DXGI callbacks
  -> dxvk_d3d11.dll             D3D11 implementation
  -> dxvk_dxgi.dll              Vulkan adapter/device selection
  -> Borealis                 Vulkan on AGX
  -> D3DKMT / dxgkrnl
  -> AppleAgxWddm               WDDM allocation and submission owner
```

Triton supplies the reusable DDI-to-D3D11 bridge. DXVK supplies the D3D11 and
DXGI implementation. Borealis supplies the AGX Vulkan backend. Aurora owns
the Windows resource, present, registration, packaging, and security seams.

The older Mesa `d3d10umd` investigation established that Windows ARM64 still
accepts D3D10-family DDI versions, but Triton makes a D3D11-direct path both
smaller and more capable. That investigation is historical; it is not the
current implementation plan.

## Load and naming rules

A stock DXVK Windows build cannot be loaded inside a UMD under its normal
`d3d11.dll`/`dxgi.dll` names. Those names collide with the system runtime and
can recurse back into the UMD or select the wrong adapter.

The backend artifacts therefore have private names, and DXVK D3D11 links to
the private DXGI. `compat/aurora_d3d11_factory.c` resolves the UMD's own directory
and loads the backend by absolute path. Never replace this with a bare
`LoadLibrary` search: application directories are attacker-controlled.

## Allocation ownership

There must be one allocation model for one GPU:

- the D3D runtime allocates through D3DKMT/dxgkrnl;
- AppleAgxWddm owns the WDDM allocation;
- Borealis imports/exports shared allocations through Win32 external-memory
  handles and attempts to borrow the runtime's process-local present storage;
- the UMD retains a measured, tightly packed linear alias when available and
  gates its present on GPU completion; otherwise it copies GPU-complete pixels
  into the CPU-visible runtime allocation immediately before present.

Creating a separate Vulkan allocation and a separate `pfnAllocateCb`
allocation without an explicit synchronization-and-copy transaction produces
a black or stale frame. The direct route and the fallback are deliberately
bounded to presentable linear 32-bit textures; unsupported pitch, import, or
fence contracts fail closed rather than scanning out tiled or unfinished data.

The present bridge deliberately does not call `D3DKMTShareObjects`: a swapchain
backbuffer allocation is not necessarily created with `NtSecuritySharing`, so
sharing the bare allocation can fail even within one process. Instead, the
private DXVK interop method carries the validated process-local D3DKMT
allocation handle into Borealis using a tagged KMT import. Borealis creates
only the Vulkan/GPU-VA wrapper and never destroys the borrowed allocation.
If dxgkrnl refuses that cross-device binding, DXVK fails closed instead of
dereferencing a null image allocation, and Triton selects the staging-copy
path. In both cases Triton releases the wrapper/staging texture before
`pfnDeallocateCb` releases the runtime owner.

## KMD contract

AppleAgxWddm must provide the WDDM 2.x services used by the runtime and UMD:

- adapter/device/context creation;
- allocation create/open/destroy and GPU virtual-address management;
- paging queues and synchronization objects;
- command submission, completion, and fault reporting; and
- present-compatible primary/shared allocation semantics.

The UMD must not open a private AGX allocator that bypasses dxgkrnl for a
runtime-owned resource.

## Directory layout

- `compat/` — Triton integration and Aurora D3D11/DXGI/resource/bridge/gate seams
- `core/` — portable, WDK-free UMD DDI, format, object-size, and registration logic
- `ddi/` — adapter and device DDI implementation
- `dlist/` — legacy `AuroraDList.dll` hybrid-preference helper
- `inf/` — shared INF registration snippet (`aurora-umd-registration.inc`)
- `probe/` — runtime/KMT diagnostics
- `tests/` — host and packaging contract tests
- `tools/` — PE/import/registration verification
- `vendor/triton/` — pinned vendored bridge and provenance
- `build-macos.sh` — ARM64 cross-build and bundle assembly

## Build and test

```sh
./umd/build-macos.sh
./umd/tests/run-host-tests.sh
```

The build expects the repository's pinned WDK/SDK and ARM64 toolchain. It
emits the UMD and both renamed backend DLLs, then records their SHA-256 hashes.

Useful focused checks:

```sh
./umd/tools/build-vendor-check.sh
python3 ./umd/tools/validate-umd-registration.py --help
```

Build success proves PE shape and static contracts. A real acceptance run must
also prove adapter open, device creation, resource aliasing, submission,
completion, and present on the target.

## Role relative to native Mesa D3D11

The Triton + DXVK present bridge, direct-scanout primary path, and
GPU-composited DWM milestones are complete. Glass now ships the
[native Mesa D3D11 driver](../integration/agx-native-d3d11/) (`AuroraD3D11.dll`)
as the default production D3D11 UMD; this `umd/` Triton + DXVK stack is
retained as the optional fallback/A/B backend selected via
`AGX_WDDM_D3D11_BACKEND=triton`.
