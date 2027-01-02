# Vendored Triton — build status

> [!NOTE]
> Glass now defaults to the native Mesa D3D11 UMD (`AuroraD3D11.dll`, see
> [`umd/README.md`](../../README.md)). This vendored Triton bridge builds the
> optional `AGX_WDDM_D3D11_BACKEND=triton` fallback (`AuroraD3D11Triton.dll`).

MEASURED on this host. Reproduce with `umd/tools/build-vendor-check.sh`.

## All seven portable translation units compile for Windows ARM64

Toolchain `aarch64-w64-mingw32-clang` (llvm-mingw 20260616), against the pinned
WDK 26100.6584 / SDK 26100.6584 headers staged by `umd/build-macos.sh`, with
Aurora's substitutions for the transport seam in `umd/compat/`.

| translation unit | lines | result |
| --- | ---: | --- |
| `tritonDDI.c` | 1,443 | compiles |
| `tritonState.c` | 850 | compiles |
| `tritonView.c` | 1,575 | compiles |
| `tritonQuery.c` | 735 | compiles |
| `tritonShader.c` | 848 | compiles |
| `tritonDxbc.c` | 1,585 | compiles |
| `tritonVideo.c` | 450 | compiles |

**This is the empirical form of the portability claim in [`umd/README.md`](../../README.md).**
It was previously an argument from reading `#include` lines; it is now a build
result. 7,486 vendored lines across 7 translation units compile in this tree.

## The seam turned out to be one symbol

The vendored DDI layer reaches the virtio-specific present path through
**exactly one** symbol — `tritonPresentEnsureKernelContext` — and contains
**zero** `VIOGPU` references. The substitution is therefore:

| Aurora file | replaces | why |
| --- | --- | --- |
| `compat/npt_common.h` | Neptune's | upstream is a C11-threads-on-Win32 shim; only its tail (virtio capset, Wine unixlib) is transport-specific |
| `compat/npt_workaround.h` | Neptune's | host-backend quirk bits; values preserved, all read clear for AGX |
| `compat/npt_log.c` | Neptune's logger | `OutputDebugStringA`: a UMD runs inside the application's process and has no console |
| `compat/tritonPresent.[ch]` | upstream's | upstream includes `virtio/virtio-gpu/wddm_hw.h` directly and types a `VIOGPU_ESCAPE` into its API — the one part that cannot be re-pointed |

## Original implementation surface — 55 symbols, from the linker

Not from reading the source: computed as *undefined minus defined* across the
six objects, so it is exactly what must exist for this to link.

- **`npt_d3d11_create_device_internal`** — the D3D11 factory. **This is the
  DXVK attachment point**, and there is only one of it. Everything above it is
  an ordinary `ID3D11Device`.
- **`IID_ID3D11Device1..3`, `IID_ID3D11DeviceContext1..3`** — COM GUIDs; link
  `-ldxguid`/`-luuid`.
- **`tritonInstallDXGIFuncs`** — the DXGI DDI table installer, i.e. the
  presentation path to be written against `OPAQUE_WIN32_KMT`.
- **~40 `tritonResource*` / `tritonCalcPrivate*Size` / tiled-resource entries** —
  the resource layer, the other half of the reimplementation.
- **`AuroraUmdLogImpl`** — provided by `compat/npt_log.c`; listed because the
  check is run per-object.

That list is the work item, and it is short because the bridge really is
separable.

## Current result — link closed and ARM64 bundle emitted

Aurora now supplies the missing resource and DXGI surfaces in
`umd/compat/tritonResource.c` and `umd/compat/tritonDxgi.c`, alongside the
existing present/factory/logging seams. `build-vendor-check.sh` compiles both
halves and reports **0 unresolved project symbols**; system CRT calls and the
six D3D11 COM IIDs resolve from the final link libraries.

`umd/build-macos.sh` emits and audits:

- `AuroraD3D11Triton.dll` — ARM64, exports only `OpenAdapter10_2`, contains
  the vendored Triton implementation and Aurora seams;
- `dxvk_d3d11.dll` + `dxvk_dxgi.dll` — the UMD-safe renamed backend pair;
- `TRITON-BUILD-MANIFEST.txt` and SHA-256 sums for all three.

Ordinary resources are real DXVK objects; Honeykrisp's Windows winsys backs
them through D3DKMT/dxgkrnl. `VK_KHR_external_memory_win32` (`OPAQUE_WIN32`
and `OPAQUE_WIN32_KMT`), the runtime-device bridge (`umd/compat/tritonBridge.c`),
and the one-allocation direct-scanout primary path (`AGXW_ALLOC_DIRECT_SCANOUT`
/ standard shared primaries) are all implemented and hardware-verified (see
[`umd/README.md`](../../README.md) and
[`gpu/honeykrisp-port/README.md`](../../../gpu/honeykrisp-port/README.md)).
Unsupported resource shapes continue to fail closed rather than allocating a
second unaliased WDDM surface.
