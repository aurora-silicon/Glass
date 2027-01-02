# Honeykrisp runtime-device bridge (increment 3)

Make Honeykrisp render on the **D3D runtime's** D3DKMT device instead of
creating its own — one VM, one ASID, the allocation the runtime scans out.
This is the fix for the measured black desktop: DXVK "Failed to open shared
D3DKMT handle" and Triton `ShareObjects 0xC000000D` are the two-device wall,
and consolidation removes it rather than papering over it with adoption.

Deliberately **not** in `gpu/honeykrisp-port/patches/` (per the user's
directive that the patch-series workflow is painful). These files overlay onto
a local, already-patched Honeykrisp Mesa checkout.

## What is here

| File | Role |
|------|------|
| `agxw_bridge_ddi.h` | Vendored WDDM DDI **callback** ABI subset (D3DDDICB_*, the device-callback table). Reuses `agx_d3dkmt.h`'s already-conformance-tested `agx_kmt_*` for the shared `D3DDDI_*` structs. |
| `agxw_bridge_core.c/.h` | Portable, WDK-free multi-device state: the per-device provider registry and the per-provider context token↔HANDLE table. Host-tested. |
| `agx_d3dkmt_bridge.c/.h` | The Windows half: the Aurora-UMD bridge consumer, SRW locking, the per-slot **thunk pool**, and callback-backed implementations of every **device-scope** `agx_d3dkmt_fns` member. |
| `agxw_bridge_escape.c/.h` | Escape dispatch helper: routes device-scoped escapes (such as `AGXW_ESC_QUERY_ALLOCATION`) through the runtime callback `pfnEscapeCb` while keeping adapter-only escapes (`GET_PARAMS`, `GET_TIME`, `GET_POOL`) on the raw KMT adapter handle. |
| `agx_bridge_vma.c/.h` | **Shared GPU-VA arena** per process/adapter root: one `main_heap`/`usc_heap` for every runtime device sharing the WDDM TTBR0. Exact fixed claims and bootstrap aliases fail closed on collision. Plus `agx_bridge_valog` — a console-free breadcrumb to `C:\ProgramData\AuroraSilicon\honeykrisp-va.log`. |
| `agx_bridge_vma_core.c/.h` / `agx_bridge_vma_core_tests.c` | Portable, sanitizer-tested physical-identity ownership model for the three bootstrap aliases. It proves a second BO cannot adopt or partly overlap a live fixed mapping and that teardown releases only the owner. |
| `agx_va.bridge.diff` / `agx_device.bridge.diff` | Delegate `agx_va.c`'s allocator to the shared arena, and join/leave it at device open/close. Self-gated by `__has_include`, so inert in the AGXKMD build. |
| `agx_adopt_hardening.bridge.diff` | Bridge-mode export-degrade tolerance in `agx_device_d3dkmt.c`: accepts resourceless fallback allocations when no Triton resource handoff is pending instead of failing compositor allocates. |
| `hk_device_memory.bridge.diff` | Console-free `vkAllocateMemory` failure breadcrumbs via `agx_bridge_valog` (gated by `HK_HAVE_BRIDGE_HOOKS`). |
| `hk_runtime_resource.bridge.diff` | Consumes Triton runtime-owned resource handoffs in `hk_device_memory.c` (gated by `HK_HAVE_BRIDGE_HOOKS`). |
| `hk_win32_export_suppress.bridge.diff` | Suppresses unsatisfiable Win32 handle exports in `hk_image.c` / `hk_device_memory.c` when running in callback bridge mode. |
| `agxw_bridge_core_tests.c` | Native host test: many concurrent providers, per-provider tokens, independent teardown, graceful exhaustion. |
| `agx_device_d3dkmt.bridge.diff` | The open/close-device hook: branch `agx_d3dkmt_open_device` onto the bridge instead of `D3DKMTCreateDevice` when enabled. |
| `agxw_bridge_conformance.cpp` | Host `static_assert` gate: every vendored callback struct offset/size and every device-callback table slot vs the real WDK 26100.6584. |
| `apply-bridge.sh` / `run-conformance.sh` / `run-vma-tests.sh` | Overlay, ABI-gate, and VMA host-test runners. |

## Design in one paragraph

The winsys already funnels every kernel call through `ws->fns`. In bridge mode
`agx_d3dkmt_open_device` retrieves the runtime callback table + runtime device
handle from `AuroraD3D11Triton.dll` (the `AuroraGpuBridgeAcquire*` exports,
increment 2), reserves a **per-device provider slot**, and overrides only the
**device-scope** `fns` members with that slot's thunks, which translate the
vendored D3DKMT *thunk* argument struct into the *callback* struct and invoke
the runtime callback on **that device's** runtime device handle. Because an
`agx_d3dkmt_fns` member is a context-free function pointer, per-device state
reaches it through a **trampoline pool**: slot N has its own distinct set of
forwarding functions that bind the constant N, so eight concurrent DWM devices
each route to their own provider with their own context-token table and tear
down independently. `AuroraGpuBridgeAcquireCurrentThread` binds each
`vkCreateDevice` to the D3D device creating it on that thread.
**Adapter-scope** members (`EnumAdapters2`, `QueryAdapterInfo`, and adapter-only
`Escape` ops `GET_PARAMS`/`GET_TIME`/`GET_POOL`) keep using the gdi32 thunks on
Honeykrisp's own adapter handle, while **device-scope** escapes (such as
`AGXW_ESC_QUERY_ALLOCATION`) route through the runtime callback `pfnEscapeCb`
via `agxw_bridge_escape.c` (forwarding the bridge device sentinel to raw gdi32
is invalid). Two translations are load-bearing:

- **Context handle width.** Every callback names a context as pointer-width
  `HANDLE`, but the winsys stores contexts as 32-bit `agx_kmt_handle`. The
  provider keeps a token↔HANDLE table so a 64-bit context handle never reaches
  a 32-bit field.
- **`E_PENDING`.** Same-device `MakeResident` returns `E_PENDING` (0x8000000A)
  on the WDDM2 async path with a valid `PagingFenceValue` — VERIFIED on
  hardware by the KIF probe (PagingFenceValue=7001, wait then satisfied). The
  shim maps it to success-class `STATUS_PENDING` so the winsys waits the fence,
  exactly as the gdi32 thunk path does. A genuine cross-device refusal is
  `E_INVALIDARG` and still fails.

External resource sharing (`QueryResourceInfo`/`OpenResource`/`ShareObjects`)
has **no** device-callback equivalent and is unsupported in bridge mode. In
particular, the sentinel in `ws->device` is not a valid `hDevice` for the thunk
open calls. A bridge bootstrap design must therefore supply a real per-runtime-
device open transport; it cannot call the existing thunk external-memory path
or borrow a donor allocation from another callback device.

## Shared-root VA layout

WDDM gives every process/adapter one GPU-VA root. Several runtime devices may
have distinct KMD device handles and ASIDs, but they adopt the same TTBR0.
Honeykrisp's per-device VA allocator instead assumes it privately owns the
address space: every device hands out the same addresses and bakes them into
the command stream, and `agx_device.c` power-of-two-rounds the heap base so a
per-device offset cannot disjoin them. The fix is **one process root ⇒ one VA
allocator**: all bridge devices on an adapter share one `main_heap`/`usc_heap`
(`agx_bridge_vma`), keyed by adapter LUID inside the process-local DLL, so
dynamic allocations are globally disjoint. The fixed absolute regions
Honeykrisp bakes into shaders need separate treatment. Registration now fails
device open on registry exhaustion or heap-bound mismatch; falling back to
private heaps would reintroduce collisions.

There are two different fixed-address paths:

- `AGX_VA_FIXED` in `agx_va.c` is Vulkan capture-replay/sparse VA reservation.
  A collision now fails; address equality says nothing about physical backing.
- `agx_open_device()` separately creates zero, scratch, and printf BOs and
  explicitly aliases them at 2^32, 2^32+64 KiB, and 2^36. Each bridge device
  currently receives a different callback-owned allocation. The bridge records
  owner runtime device plus allocation identity, refuses a later conflicting
  bind before it can replace a live process-root PTE, and explicitly unbinds
  the aliases before BO teardown.

That bootstrap rule is deliberately diagnostic/fail-closed, not the final
multi-device transport. The final architecture needs one process-root backing
for each of the three semantic pages, with a valid locally opened allocation
handle in every `hRTDevice`. The lifetime owner must be the process-root object,
not whichever `agx_device` happened to open first; the backing is released only
after the last local open and fixed alias are gone. This requires either (1) an
explicit UMD/runtime bridge operation that opens a bootstrap resource into each
runtime device, or (2) a KMD process-root bootstrap allocation class that gives
each device a local handle to the same backing. The existing outer-resource TLS
handoff and scanout donor/adopter path are not valid substitutes. Relocatable
per-device zero/scratch/printf addresses are another complete solution, but
would require changing the compiler ABI and every precompiled libagx consumer,
not merely the VA allocator.

`agx_va.c` delegates to the shared arena only for devices that joined it, so the
non-bridge and AGXKMD paths are unchanged.

Diagnostic: `agx_bridge_valog` appends every arena create, device join, and VA
allocation failure (naming the exact address/size/heap) to
`C:\ProgramData\AuroraSilicon\honeykrisp-va.log`, readable from GUI processes
that have no stderr.

## Build & land

1. Have a local patched Honeykrisp tree (0004–0094 applied), e.g. the one
   `build-windows.sh` leaves under `/tmp/honeykrisp-mesa.*` when
   `KEEP_SCRATCH=1`, or a checkout of the pin at `/tmp/mesa-pin`.

2. Overlay the bridge:
   ```
   gpu/honeykrisp-port/bridge/apply-bridge.sh /path/to/patched-mesa-tree
   ```
   (idempotent: copies the bridge sources, applies the open/close diff,
   adds the sources to `src/asahi/lib/meson.build`).

3. Build the ICD from that tree with the same cross-file and `-Dc_args` that
   `build-windows.sh` uses (the bridge needs no extra include path — its files
   sit in `src/asahi/lib`). The result is a normal `vulkan_asahi.dll`.

4. **Verify the ABI before booting** (no hardware needed):
   ```
   WINDDK=build/aurora-umd/winddk \
   MESALIB=/path/to/patched-mesa-tree/src/asahi/lib \
   gpu/honeykrisp-port/bridge/run-conformance.sh
   ```

5. On the guest, select the bridge at open time:
   ```
   HONEYKRISP_RT_DEVICE=1
   ```
   Unset (the default) keeps the unchanged `D3DKMTCreateDevice` path, so the
   shipping build is unaffected and this is a clean A/B on one boot.

## Status

- **Builds:** the multi-device bridge compiles and links into
  `vulkan_asahi.dll` (aarch64-w64-mingw32, 64 distinct per-slot thunk sets); the
  open/close diff applies cleanly to a pristine patched tree; the ABI
  conformance gate passes against real WDK 26100.6584; the `bridge-core` host
  suite (native + ASan/UBSan) covers concurrent providers and independent
  teardown. `run-vma-tests.sh` similarly covers fail-closed fixed-alias
  ownership and bounded teardown.
- **Hardware, single device:** the acquire+install mechanism is PROVEN on
  J414s (0.1.329) -- "installed on runtime device ... (callbacks ...)". The
  transport shapes are the exact ones the KIF probe passed (paging queue,
  UMD-private allocate, MakeResident+E_PENDING wait, Lock2/Invalidate,
  monitored fence, VA_INTERLOCK context, pinned reserve, UpdateGpuVA
  map/unmap).
- **Hardware, multi-device install:** PROVEN on 0.1.331 — `slot=0 live=1`,
  `slot=1 live=2`, `vkDevFail=0` everywhere, shared-handle failures 0, KMD
  `vms=1`. The single-device-per-process refusal is gone.
- **Hardware-verified & shipped:** the runtime-device bridge, shared dynamic
  VA arena, `pfnEscapeCb` routing, and bootstrap ownership model are shipped
  and hardware-verified across G13–G18 (`AppleAgxWddm.inx` enables
  `AgxwRuntimeDeviceBridge = 0x4631334A` by default). For the shipped D3D11
  default, Glass has since moved to the native Mesa `AuroraD3D11.dll` UMD,
  while retaining this bridge for the optional Triton+DXVK fallback
  (`AGX_WDDM_D3D11_BACKEND=triton`) and G13/G14 runtime-bridge paths.
- **Scope:** up to 64 concurrent Honeykrisp devices per process (DWM creates 8
  and each may open more than one winsys; the bound is generous and a 65th open
  fails gracefully rather than aliasing another device). Keyed per runtime
  device via the current-thread handoff, not per process.
