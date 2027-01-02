# DWM acceleration and the WDDM gap — architectural assessment

> [!NOTE]
> **Historical / archival architectural record (2026-08-05):**
> This document is preserved verbatim as the decision record explaining why
> app-local DXVK cannot replace the system WDDM D3D11 UMD DDI for DWM. Its
> current-state statements ("display-only KMDOD only", "WARP-only DWM", "no
> WDDM render miniport", "no D3D11/D3D12 UMD") have since been **superseded**:
> Glass now ships the unified display+render WDDM miniport
> [`drivers/AppleAgxWddm/`](../../drivers/AppleAgxWddm/) (`0.1.999.0`, linking
> `common/display/` and `common/dcp/`) alongside native Mesa
> `AuroraD3D11.dll`, ARM64X `AuroraD3D12.dll`, and `vulkan_asahi.dll`, and has
> retired the standalone `drivers/AppleDisplay/` (`#310`/`#311`) and
> `drivers/AppleAgxGpu/` (`#305`) drivers cited below. See
> [`docs/driver-unification.md`](../driver-unification.md) for current GPU and
> display architecture.

**Verdict, up front: DXVK cannot become "the system D3D11 driver DWM uses."**
Not by any supported or unsupported mechanism. DXVK replaces the D3D11
*runtime*; the system's driver plug-in point is the D3D11 *UMD DDI*, a
different interface at a different layer. What actually blocks DWM
acceleration is the absence of a **WDDM render miniport** (this project has a
display-only KMDOD) plus the absence of a **DDI-conformant D3D11 UMD**. DXVK is
not on that critical path and cannot shorten it, except by donating its
DXBC→SPIR-V compiler.

This is a durable architectural decision, and it is the reason the roadmap is
D3D10 → D3D11 → D3D12 through `umd/` + `drivers/AppleAgxWddm` rather than
through a runtime replacement.

**Provenance.** Section 3 of task #9's DXVK report, 2026-08-05, moved here
verbatim so the verdict does not live only in a scratchpad. The measurements in
§3.1a were taken on J414s on that date with
[`gpu/dxvk-port/dwm-evidence.cmd`](../../gpu/dxvk-port/dwm-evidence.cmd)
(checked in under `gpu/dxvk-port/`). Line and file references are to the trees
as they stood on 2026-08-05.

---

## 3. Deliverable 2 — the DWM question

### 3.1 The layering, stated precisely

The Windows D3D11 stack has three separable pieces. Getting the DWM question
right depends entirely on not conflating them.

```
  application
      │  D3D11 public COM API (ID3D11Device, ID3D11DeviceContext, IDXGISwapChain)
      ▼
  ┌───────────────────────────────────────────────┐
  │  d3d11.dll + dxgi.dll   ← the RUNTIME         │  ← DXVK replaces THIS
  │  (Microsoft-owned, System32)                  │
  └───────────────────────────────────────────────┘
      │  D3D11 UMD DDI  (OpenAdapter10_2 → D3D11DDI_ADAPTERFUNCS
      │                  → D3D11DDI_DEVICEFUNCS, ~200 pfn's;
      │                  DXGI_DDI_BASE_FUNCTIONS for pfnPresent/pfnBlt)
      ▼
  ┌───────────────────────────────────────────────┐
  │  <vendor>_umd.dll   ← the USER-MODE DRIVER    │  ← we have NOTHING here
  │  named by the adapter's UserModeDriverName    │
  └───────────────────────────────────────────────┘
      │  D3DKMT* (gdi32 thunks) → dxgkrnl
      ▼
  ┌───────────────────────────────────────────────┐
  │  WDDM miniport (DxgkDdi*)                     │  ← we have a KMDOD only
  └───────────────────────────────────────────────┘
```

**Your reading is correct on all three points.** Evidence:

- **DXVK implements the runtime layer, not the UMD layer.** Its entire export
  surface is the runtime's public API: `dxvk/src/d3d11/d3d11.def` exports only
  `D3D11CoreCreateDevice @18`, `D3D11CreateDevice @22`,
  `D3D11CreateDeviceAndSwapChain @23`, `D3D11On12CreateDevice @24`. A grep for
  `OpenAdapter10_2`, `D3D11DDI_DEVICEFUNCS`, `D3D10DDIARG_OPENADAPTER` and
  `UserModeDriverName` across the whole of `dxvk/src/` and `dxvk/include/`
  returns **nothing**. There is no UMD entry point to point a registry value at.
- **Therefore `UserModeDriverName` cannot name it.** The system runtime
  `LoadLibrary`s the UMD and resolves `OpenAdapter10_2`; against DXVK's
  d3d11.dll that `GetProcAddress` returns NULL and device creation fails. This
  is a category error, not a configuration gap. *(Windows-internals reasoning —
  I did not run this experiment, and deliberately did not, per the task's hard
  rules. What I did measure is that the value does not exist on this machine at
  all: §3.1a-ii.)*
- **DXVK does not go through dxgkrnl to find adapters.** `DxgiFactory::EnumAdapters1`
  (`dxvk/src/dxgi/dxgi_factory.cpp:316-331`) returns
  `m_instance->enumAdapters(Adapter)` — i.e. **Vulkan physical devices**. There
  is no `D3DKMTEnumAdapters` in the path. This is *why* app-local DXVK can work
  at all on a machine whose only WDDM adapter is display-only.
- **DXVK's only D3DKMT use on Windows is best-effort interop**, and it degrades
  cleanly when there is no matching WDDM adapter:
  - `dxvk/src/dxvk/dxvk_adapter.cpp:31-40` — opens a D3DKMT adapter from the
    Vulkan `deviceLUID`, *only if* `properties.vk11.deviceLUIDValid`; on failure
    it logs `"Failed to open D3DKMT adapter"` and leaves `m_kmtLocal = 0`.
  - `dxvk/src/dxvk/dxvk_device.cpp:30-37` — `D3DKMTCreateDevice`, guarded by
    `if (adapter->kmtLocal())`; warns and continues.
  - `dxvk/src/d3d11/d3d11_device.cpp:1439-1490` — `OpenSharedResource` uses
    `D3DKMTQueryResourceInfo`/`D3DKMTOpenResource2`; this is the **only**
    functional dependency, and it is confined to legacy shared handles.

  Consequence for us: DXVK device creation is expected to succeed with a
  warning, and **shared-surface interop is expected to be dead**.

- **DWM.** `dwm.exe` lives in `%SystemRoot%\System32`, so "the application
  directory" *is* System32 — app-local redirection has no meaning for it short
  of replacing a system binary. And its composition path needs a
  render-capable WDDM adapter through dxgkrnl: flip-model presentation,
  cross-process shared surfaces, and a GPU scheduler. On a KMDOD-only system
  the runtime reports no render support and composition falls back to WARP
  (CPU) — **measured on this machine, §3.1a-iii: `dwm.exe` has `d3d10warp.dll`
  and `Microsoft.Internal.WarpPal.dll` loaded right now** — which then reaches
  the panel through our display-only driver's
  `DxgkDdiPresentDisplayOnly` — `drivers/AppleDisplay/AppleDisplay.c:1968`,
  registered at `AppleDisplay.c:2978`, with the driver entering the OS via
  `DxgkInitializeDisplayOnlyDriver` at `AppleDisplay.c:2984`. That call is the
  single-line statement of the whole limitation: it is the KMDOD entry point,
  not `DxgkInitialize`, so dxgkrnl never asks this driver for a render DDI and
  DXVK is irrelevant to what DWM does.

### 3.1a Measured on the machine, 2026-08-05

I ran a read-only evidence script (`gpu/dxvk-port/dwm-evidence.cmd`) on the
guest. Four results settle most of §3 empirically rather than by argument.

**(i) `d3d11` and `dxgi` are NOT KnownDLLs.** The full
`HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\KnownDLLs` value list on
this machine is `*kernel32, _wow64cpu, _wowarmhw, _xtajit, advapi32, clbcatq,
combase, COMDLG32, coml2, DifxApi, gdi32, gdiplus, IMAGEHLP, IMM32, MSCTF,
MSVCRT, NORMALIZ, NSI, ole32, OLEAUT32, PSAPI, rpcrt4, sechost, Setupapi,
SHCORE, SHELL32, SHLWAPI, user32, WLDAP32, wow64, wow64base, wow64con,
wow64win, WS2_32, xtajit64, _xtajitf, _xtajitse, xtajit64se`. Neither `d3d11`
nor `dxgi` appears. **This is precisely why app-local DXVK is possible** — and
why adding them would break it (§3.3c).

**(ii) No adapter on this system publishes a D3D user-mode driver.** Searching
the entire display class key for the UMD registry values:

```
reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}" /s /f UserModeDriverName
End of search: 0 match(es) found.
```

The plug-in point that a real D3D11 driver would occupy is **empty**. There is
nothing for DXVK to be "installed as", and nothing to compare against.

**(iii) DWM is compositing on WARP — the CPU rasteriser.** Module list of the
live `dwm.exe` (PID 1316), abridged to the relevant entries:

```
dwm.exe  1316  ... dwmredir.dll, udwm.dll, dxgi.dll, dwmcore.dll, dcomp.dll,
                   d3d11.dll, D3DCOMPILER_47.dll, d2d1.dll,
                   Microsoft.Internal.WarpPal.dll, dxcore.dll,
                   ... d3d10warp.dll, ...
```

`d3d10warp.dll` is Microsoft's WARP software rasteriser, and
`Microsoft.Internal.WarpPal.dll` is its platform abstraction layer. This is
direct, on-machine confirmation of the claim in the task brief: **on this
KMDOD-only system DWM composites in software.** Note also that DWM's D3D stack
is `udwm/dwmcore → dcomp → d3d11.dll + dxgi.dll` loaded from System32 — the
exact layer DXVK replaces, and the exact layer that is *not* the problem.

**(iv) The two Display-class devices, and their asymmetry.**

```
Instance ID:          ACPI\NTAS0070\0
Device Description:   Apple internal display (display-only)
Class Name:           Display
Status:               Started
Driver Name:          oem8.inf

Instance ID:          ACPI\NTAS0023\0
Device Description:   Apple AGX GPU (AppleAgxGpu render node, lab build)
Class Name:           Display
Status:               Problem
Problem Code:         10 (0x0A) [CM_PROB_FAILED_START]
```

`ACPI\NTAS0070` is the KMDOD — started, owning the panel, and (per §3.1) the
thing WARP's output is presented through. `ACPI\NTAS0023` is the AGX render
node; it is *Display*-class by INF convention
(`drivers/AppleAgxGpu/AppleAgxGpu.inx:175`) but it is **not a WDDM adapter** —
dxgkrnl does not know it exists, and DXGI does not enumerate it. Confirmed from
the other side by the control run in §2.3: Microsoft's DXGI reports exactly one
adapter on this machine, *"Microsoft Basic Render Driver"*.

### 3.2 What app-local DXVK can deliver today, and its limits

**Can deliver.** Any process that (a) loads `d3d11.dll`/`dxgi.dll` by base name
through the default search order and (b) has our DLLs in its own executable
directory, gets DXVK, and its D3D11 rendering runs on the AGX GPU through
Honeykrisp. That covers the overwhelming majority of games and desktop D3D11
apps, which is the normal DXVK deployment model.

**Which processes will *not* pick it up:**

1. Anything launched from System32 (`dwm.exe`, `explorer.exe`), because their
   app directory is System32.
2. Any process that hardens its search path: `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)`,
   `/DEPENDENTLOADFLAG:0x800` at link time, or an activation-context/manifest
   pin. Chromium's GPU process and most modern browsers do exactly this.
3. Packaged/UWP/MSIX apps — their DLL resolution is package-scoped and the
   app-local copy is not honoured for inbox OS DLLs.
4. Protected processes and anything with WDAC/CI policy that forbids
   unsigned/unattested images. Our DLLs are unsigned MinGW output.
5. Anything whose parent already loaded a `d3d11.dll` by that base name into
   the process (the loader keys on base name, so first-loader wins).
6. **If `d3d11.dll` or `dxgi.dll` were ever KnownDLLs**, nothing would pick it
   up — see §3.3(c). The probe's rung 1 dumps the KnownDLLs key so this is
   recorded from the machine rather than assumed.

**What DXGI needs from a WDDM adapter that we don't have.** Less than you might
expect, and this is the good news:

| DXGI surface | Status without a render WDDM adapter |
|---|---|
| `IDXGIFactory::EnumAdapters1` | **Works** — sourced from Vulkan, `dxgi_factory.cpp:316-331` |
| `IDXGIAdapter::GetDesc1` (name, VRAM, LUID) | **Works** — synthesised from Vulkan properties |
| `IDXGIOutput` enumeration / mode lists | **Works** — DXVK sources these from Win32 monitor/GDI APIs, and our KMDOD does publish a monitor with a real EDID and VidPN mode list (`drivers/AppleDisplay/AppleDisplayEdidCore.c`, `AppleDisplayModeCore.c`) |
| `IDXGISwapChain::Present` | **Works but slow** — see below |
| `IDXGISwapChain` flip model (`DXGI_SWAP_EFFECT_FLIP_*`) | **Emulated**, not a real flip chain; no MPO, no independent flip, no true tear-free vsync |
| `IDXGIResource::GetSharedHandle` / `ID3D11Device::OpenSharedResource` | **Dead** — needs real D3DKMT allocations (`d3d11_device.cpp:1439-1490`); no D3D11↔D3D12 texture sharing, no Media Foundation DXGI device manager sharing, no accelerated Desktop Duplication |
| `IDXGIAdapter3::QueryVideoMemoryInfo`, `SetGPUThreadPriority`, content-protection teardown | Stubbed/degraded |
| `IDXGIOutput::SetDisplayMode` / exclusive fullscreen | Only as far as our KMDOD's VidPN mode set allows |

**Presentation, specifically.** DXVK's Win32 WSI creates a genuine
`VkSurfaceKHR` from the HWND: `wsi_platform_win32.cpp:8` requests
`VK_KHR_WIN32_SURFACE_EXTENSION_NAME`, and `wsi_window_win32.cpp:349-350`
resolves and calls `vkCreateWin32SurfaceKHR`. **Measured (§2.2): DXVK did
successfully enable `VK_KHR_win32_surface` (and `VK_KHR_surface`,
`VK_KHR_get_surface_capabilities2`, `VK_EXT_surface_maintenance1`) on this
stack**, so the surface extension is not a blocker. On Honeykrisp that lands in
Mesa's `wsi_win32` **software/GDI copy-present** backend, because
`gpu/honeykrisp-port/patches/0013-win-gdi-wsi.patch` sets
`struct wsi_device_options wsi_options = {.sw_device = true}` in
`hk_init_wsi()`, with the stated reason: *"Honeykrisp does not provide Mesa
WSI's D3D12 resource and command-queue interop"*. So the per-frame path is:

```
render on AGX → vkQueuePresentKHR → WSI copies the swapchain image
  into host memory → GDI blit into the window DC
  → DWM composites (WARP, CPU) → PresentDisplayOnly → AppleDisplay scanout
```

That is one GPU→CPU readback, one CPU blit, and a CPU composite per frame. It
is expected to be *correct* and *slow*, and it will not honour vsync or
tearing control meaningfully. **Off-screen rendering and compute are unaffected
by any of this** — which is why the execution proof in §2 is deliberately
headless: it isolates "does D3D11 execute on the GPU" from "is presentation
fast".

### 3.3 System-wide redirection short of a WDDM driver — verdicts

| Mechanism | Verdict | Why |
|---|---|---|
| **(a) App-local `d3d11.dll` + `dxgi.dll`** | **SUPPORTED. The only viable option.** | This is DXVK's intended and only supported deployment model. Per-app, opt-in, reversible by deleting two files. It is what §2 proves. |
| **(b) `.local` / DotLocal redirection, SxS activation contexts** | **Useless here; not harmful.** | DotLocal redirects to the app directory — which is where our DLLs already are, so it adds nothing over (a). It cannot redirect *out* of System32 for a System32-resident process, is ignored for SxS-managed and protected images, and `DevOverrideEnable` needs developer mode plus elevation. No path to DWM. |
| **(c) `KnownDLLs`** | **ACTIVELY HARMFUL, and it cannot do what you'd want.** | `HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\KnownDLLs` is a *pre-mapping* table: `smss.exe` creates section objects at boot **from `%SystemRoot%\System32` only**, and the loader then binds that base name to the pre-made section in every process, skipping the search path entirely. It cannot point at another directory. Adding `d3d11.dll` to it would therefore not install DXVK — it would permanently **break** app-local DXVK for every process on the machine. **Measured (§3.1a-i): neither `d3d11` nor `dxgi` is currently a KnownDLL on this guest**, which is exactly what makes (a) work. Do not touch this key. |
| **(d) `App Paths`** | **Does nothing.** | `HKLM\…\CurrentVersion\App Paths\<exe>` only prepends a directory to the process `PATH` (and only for `ShellExecute` launches). `PATH` is searched *after* System32 in the default search order, so it can never override an inbox DLL. |
| **(e) Replacing the System32 binaries** | **UNSUPPORTABLE. Do not do this.** | `%SystemRoot%\System32\d3d11.dll` is under Windows Resource Protection: owned by `TrustedInstaller` with a WRP ACL, backed by the component store, and restored by CBS servicing and `sfc /scannow`. Loads of System32 images are subject to code integrity, and our MinGW output is unsigned. Beyond policy: `d3d11.dll` is loaded by `dwm.exe`, and a d3d11.dll that cannot service DWM's composition requirements — which DXVK's cannot, because it has no shared-surface or flip-model support here (§3.2) — produces a black screen or a session-restart loop with no console. On this machine that means **losing the guest**. This is exactly the failure mode the task's hard rule #2 exists to prevent, and I did not attempt it. |
| **(f) Detours-style injection** (`AppInit_DLLs`, `SetWindowsHookEx`, IFEO `Debugger`, CLR/ETW profiler injection, IAT patching) | **UNSUPPORTABLE *and* pointless.** | `AppInit_DLLs` is ignored entirely when Secure Boot is enabled. IFEO/hook injection into arbitrary user processes is at best a fragile per-app hack that (a) already loses to the simpler option (a) and (b) trips EAC/BattlEye-class anti-cheat and WDAC. Injecting into `dwm.exe` is worse than unsupported: it is *futile*, because swapping DWM's runtime does not give DWM what it actually needs — a render-capable WDDM adapter with shared surfaces and a GPU scheduler. You would be replacing the one layer that is not the problem. |

**The one-sentence version:** Windows has exactly one supported plug-in point
for "a third party supplies the D3D11 implementation for this adapter", and it
is `UserModeDriverName` → a UMD DDI DLL. DXVK does not implement that
interface and structurally is not that kind of component. There is no
configuration, registry key, or redirection trick that changes this.

### 3.4 The real path to DWM acceleration

Two independent components are required. **Both.** Neither alone is useful.

#### (A) A WDDM **render** miniport for AGX

Today `drivers/AppleDisplay` enters via `DxgkInitializeDisplayOnlyDriver`
(`AppleDisplay.c:2984`) and `drivers/AppleAgxGpu` is not a WDDM driver at all —
it is an ordinary device with a bespoke ioctl surface on `\\.\AGXKMD`
(`GUID_DEVINTERFACE_AGXKMD`, enumerated from `ACPI\NTAS0023`;
`drivers/AppleAgxGpu/AppleAgxGpu.inx:175`, `drivers/AppleAgxGpu/README.md:5`).
dxgkrnl has no idea it exists.

*The following DDI inventory is Windows-internals knowledge, not something I
read in this repo; the WDK is not currently unpacked in this workspace
(`build/deps/` is absent) so I could not cite header line numbers.*

- **Version target.** `DxgkInitialize` with a `DXGKDDI_INTERFACE_VERSION` of at
  least `DXGKDDI_INTERFACE_VERSION_WDDM2_0`. WDDM 1.x's physical-addressing /
  `DxgkDdiPatch` model is legacy and not accepted for new ARM64 client drivers;
  in practice target WDDM 2.7/3.0 to be HLK-plausible and to get flip-model and
  multiplane overlay.
- **GPU VA and paging.** `DxgkDdiCreateAllocation` / `DxgkDdiDescribeAllocation`
  / `DxgkDdiDestroyAllocation`, `DxgkDdiGetStandardAllocationDriverData`,
  `DxgkDdiBuildPagingBuffer`, `DxgkDdiAcquireSwizzlingRange`, plus the GpuMmu
  set (`DxgkDdiGetRootPageTableSize`, `DxgkDdiMapCpuHostAperture`) and segment
  descriptors advertised through `DXGK_DRIVERCAPS`/`DXGK_SEGMENTDESCRIPTOR3`.
  **This is the hard architectural break.** AGX has a UAT/page-table model and
  the Aurora KMD already has BO allocate/map code, but WDDM inverts ownership:
  *dxgkrnl* owns GPU virtual address space, decides residency, and builds
  paging (eviction/transfer) buffers that the driver must execute. That is a
  fundamentally different allocator contract from the Asahi-style ioctl
  allocator the Vulkan ICD uses today.
- **Contexts, submission, fences.** `DxgkDdiCreateDevice`,
  `DxgkDdiCreateContext`, `DxgkDdiPresent`, `DxgkDdiSubmitCommand` /
  `DxgkDdiSubmitCommandVirtual` (or `DxgkDdiSubmitCommandToHwQueue` for
  hardware scheduling), `DxgkDdiPreemptCommand`, `DxgkDdiQueryCurrentFence`,
  `DxgkDdiRender`/`DxgkDdiRenderKm`, and an
  `DxgkDdiInterruptRoutine`/`DxgkDdiDpcRoutine` pair that reports
  `DXGK_INTERRUPT_DMA_COMPLETED` through `DXGKARGCB_NOTIFY_INTERRUPT_DATA`.
  **Note a project-specific hazard:** dxgkrnl's fence model is interrupt-driven;
  a polled completion drain (the pattern this project already relies on for
  Bluetooth, per the `HciPollIntervalMs` memory note) is not an acceptable
  substitute here. AGX completion interrupts must work properly first.
- **TDR.** `DxgkDdiResetEngine`, `DxgkDdiResetFromTimeout`,
  `DxgkDdiRestartFromTimeout`, `DxgkDdiCollectDbgInfo`. Mandatory, and a real
  burden on a GPU whose reset sequence we do not fully control. `RUNTIME-BUNDLE.md:24-29`
  already lists "timeout/reset" as unfinished.
- **VidPN interaction with the existing KMDOD.** Two adapters cannot both own
  the panel. Two shapes are possible:
  1. **Fold render into AppleDisplay** — switch it from
     `DxgkInitializeDisplayOnlyDriver` to `DxgkInitialize`, keep the existing
     VidPN/present/EDID work (`DxgkDdiIsSupportedVidPn`,
     `DxgkDdiEnumVidPnCofuncModality`, `DxgkDdiCommitVidPn`,
     `DxgkDdiSetVidPnSourceAddress`, `DxgkDdiSystemDisplayEnable/Write` for the
     bugcheck path), and add the render DDIs. One adapter, one LUID, no
     cross-adapter surfaces.
  2. **A separate render-only WDDM adapter** plus cross-adapter shared
     resources (`DXGK_DRIVERCAPS` cross-adapter support, linear cross-adapter
     allocations) so DWM can composite hybrid-graphics style.
  **Option 1 is the right target.** Option 2 is *more* work, not less, and adds
  a per-frame cross-adapter copy — which is the thing we are trying to remove.

#### (B) A D3D11 **UMD** on the DDI

- Export `OpenAdapter10_2(D3D10DDIARG_OPENADAPTER*)`; fill
  `D3D11DDI_ADAPTERFUNCS` (`pfnCalcPrivateDeviceSize`, `pfnCreateDevice`,
  `pfnCloseAdapter`). `pfnCreateDevice` fills `D3D11DDI_DEVICEFUNCS` — roughly
  200+ function pointers (`pfnDrawIndexed`, `pfnDispatch`, `pfnResourceMap`,
  `pfnCreateResource`, `pfnCreateVertexShader`, `pfnVsSetShaderResources`,
  `pfnCheckFormatSupport`, `pfnFlush`, `pfnCreateQuery`, …), plus
  `pfnRelocateDeviceFuncs`.
- The UMD does **not** own the swapchain. Presentation is the DXGI DDI:
  `DXGI_DDI_BASE_FUNCTIONS` (`pfnPresent`/`pfnPresent1`, `pfnBlt`,
  `pfnRotateResourceIdentities`, `pfnResolveSharedResource`,
  `pfnSetDisplayMode`), obtained through `D3D10DDIARG_CREATEDEVICE::DXGIBaseDDI`.
- **Every allocation must be a dxgkrnl allocation** made through
  `D3DDDI_DEVICECALLBACKS` (`pfnAllocateCb`, `pfnDeallocateCb`, `pfnLockCb`,
  `pfnRenderCb`, `pfnPresentCb`, `pfnCreateContextCb`), and every submission a
  dxgkrnl DMA-buffer submission — so the video memory manager can page, evict
  and share it, and the GPU scheduler and TDR own it.

**Can DXVK's translation core be reused inside such a UMD?** *Partly — and it
is the most valuable part.*

- **Reusable (roughly the front half):** `dxvk/src/dxbc/` +
  `subprojects/dxbc-spirv` (DXBC→SPIR-V), `src/d3d11/d3d11_util.cpp` and
  `d3d11_enums.cpp` (D3D11 state/enum → Vulkan), `src/dxgi/dxgi_format.cpp`
  (`DXGI_FORMAT` → `VkFormat`), and much of the pipeline/state-object modelling
  in `src/dxvk/dxvk_graphics*`/`dxvk_pipemanager*`. This is the part that took
  DXVK a decade and is the genuine prize.
- **Not reusable:** all of `src/d3d11/d3d11_device.cpp` and
  `d3d11_context*.cpp` — they implement the *public COM API*
  (`ID3D11Device`, `ID3D11DeviceContext`) with COM lifetimes and refcounting.
  The UMD DDI is a flat C pfn table where **the runtime owns the object memory**
  (`pfnCalcPrivate*Size` + placement construction into a runtime-supplied
  buffer), there is no refcounting, deferred contexts arrive as a different
  DDI shape entirely, and errors are reported via `pfnSetErrorCb` rather than
  HRESULT returns.
- **Also not reusable:** `src/dxvk/dxvk_memory*`, `dxvk_cmdlist*`,
  `dxvk_device*` submission — these call `vkAllocateMemory`/`vkQueueSubmit`
  and would have to be re-hosted on dxgkrnl allocations and DMA buffers.
- Honest split: **~30–40% of DXVK by volume survives; the rest is rewritten.**
- **A cheaper intermediate exists and is worth naming:** port *Honeykrisp's*
  winsys from `\\.\AGXKMD` ioctls to D3DKMT (`D3DKMTCreateAllocation`,
  `D3DKMTSubmitCommand`, `D3DKMTCreateSynchronizationObject2`) once (A) exists —
  the way Windows-native Vulkan ICDs and Mesa's Windows backends do. Then there
  is one allocator and one scheduler for the whole stack, and a
  UMD-on-Vulkan becomes coherent rather than a two-allocator hybrid. It also
  independently makes app-local DXVK much better (real flip-model swapchains,
  working shared surfaces) *without* any UMD work.

#### Scale of effort (engineering judgement, stated as such)

| Work item | Estimate | Gated on |
|---|---|---|
| Polish app-local DXVK (packaging, `dxvk.conf`, presentation measurement, per-app deployment) | **days–weeks** | nothing |
| Honeykrisp winsys → D3DKMT | 2–4 months | (A) |
| **(A) WDDM render miniport for AGX**, first correct-but-slow version | **12–30 engineer-months** | a fully working AGX submission/interrupt/reset path, which `gpu/vkd3d-port/RUNTIME-BUNDLE.md:24-29` still lists as hardware-gated |
| **(B) D3D11 UMD DDI on Vulkan/AGX**, reusing DXVK's shader compiler | **6–18 engineer-months** | (A) — a UMD without a render miniport is unloadable |
| D3D12 UMD (modern Windows composition increasingly prefers it) | further, similar order | (A) |

DWM acceleration = (A) + (B). It is on the far side of the single largest
remaining piece of work in this project, and **DXVK does not shorten that path**
— it can only donate `dxbc-spirv` to it.

### 3.5 Recommended staged plan

- **Stage 0 — mostly done today, one rung outstanding.** DXVK 3.0.2
  `d3d11.dll` + `dxgi.dll` cross-built clean for aarch64-windows, deployed,
  and proven to run as native ARM64 code that binds the Vulkan loader and
  creates a Vulkan instance. The headless compute + rasterisation probe is
  written, deployed, and **validated against WARP**; it is waiting only on the
  AGX kernel driver starting. Finish this the moment `ACPI\NTAS0023\0` reaches
  `Started`.

- **★ Stage 1 — THE FIRST GENUINELY USEFUL MILESTONE: a shipped app-local
  D3D11 runtime bundle that runs a real windowed D3D11 application end to end,
  presentation included.** Concretely: promote the build script and probe into
  `gpu/dxvk-port/`, add a `package-runtime.sh`/`validate-runtime-bundle.py`
  pair mirroring `gpu/vkd3d-port/`, and drive
  `gpu/dxvk-port/samples/d3d11-triangle.cpp` to a visible window. Everything
  needed already exists; the only open risk is the GDI copy-present path
  (§3.2). *This is the milestone worth aiming at, because it converts "the GPU
  can execute D3D11" into "you can run D3D11 software on this machine".*

- **Stage 2 — make presentation less bad, without WDDM.** Measure the
  copy-present cost; reduce copies in Mesa's `wsi_win32` path where possible.
  Bounded, modest wins. Accept that real flip-model presentation is a Stage 4
  item.

- **Stage 3 — D3D12 via vkd3d-proton on the same base.** Already built in this
  repo; same app-local model, same DXVK `dxgi.dll` provider
  (`gpu/vkd3d-port/build-windows.sh:159-163` already asserts `d3d12core.dll`
  imports it). No new architectural blockers.

- **Stage 4 — the fork in the road: WDDM.**
  - 4a. Make AGX submission/interrupt/reset genuinely solid. Prerequisite for
    everything else; nothing here is DXVK-related.
  - 4b. Convert `AppleDisplay` from KMDOD to a full WDDM 2.x miniport, adding
    the render DDIs and the GpuMmu/paging model, keeping its existing VidPN and
    bugcheck-display work.
  - 4c. Port Honeykrisp's winsys to D3DKMT. **Second big payoff:** app-local
    DXVK and vkd3d-proton immediately gain real swapchains and shared surfaces.
    Still does *not* accelerate DWM.
  - 4d. Only if system-wide/DWM acceleration is still wanted: implement the
    D3D11 UMD DDI, reusing `dxbc-spirv`. **This is the step, and only this
    step, that makes DWM GPU-accelerated.**

The ordering matters: 4c delivers most of the *user-visible* graphics benefit
of the WDDM work at a fraction of 4d's cost. DWM acceleration should be treated
as the last item, not the goal that justifies the programme.

---

