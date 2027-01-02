# J414s app-local D3D11 bundle (DXVK)

> [!NOTE]
> **Legacy bring-up packager status.** `AppleAgxGpu.sys` referenced in the
> historical 2026-08-08 run below was retired in PR #305 and replaced by the
> unified WDDM miniport `AppleAgxWddm.sys`. Glass now ships native Mesa
> `AuroraD3D11.dll` and ARM64X `AuroraD3D12.dll` by default inside the
> `AppleAgxWddm` driver package (`drivers/AppleAgxWddm/README.md`).
> `gpu/dxvk-port/build-d3d11-windows.sh arm64 umd` remains active for the
> optional Triton+DXVK UMD fallback (`AGX_WDDM_D3D11_BACKEND=triton`, `umd/`),
> while `package-runtime.sh` is a legacy app-local bundle script.

This bundle contains the Windows binaries needed to run D3D11 applications on
the Apple GPU through DXVK and the Asahi-derived Vulkan stack:

- DXVK's `d3d11.dll` **and** `dxgi.dll` — an app-local replacement for the
  Microsoft D3D11 *runtime*;
- Khronos `vulkan-1.dll`;
- Mesa Honeykrisp `vulkan_asahi.dll` and its ICD manifest;
- `d3d11probe`, `icdprobe` and `vkprobe`; and
- `run-headless-d3d11.cmd` / `run-d3d11-smoke.ps1`, a bounded, fail-closed
  ICD → Vulkan loader → D3D11 ladder.

It **installs nothing**. Copy `bin/` next to an executable and Windows'
app-local DLL search finds these before System32's. No registry write, no
signed driver, no elevation.

## This bundle is app-local ONLY

The DLLs here are named `d3d11.dll` and `dxgi.dll` on purpose: the colliding
names *are* the mechanism, because Windows resolves a DLL next to the
executable before System32's. That also means **these must never be loaded
inside a D3D process** — e.g. from a user-mode display driver. There,
`d3d11.dll` already resolves to the runtime that loaded you, so
`D3D11CreateDevice` re-enters the runtime, it re-selects the UMD, and the
factory is called again: unbounded recursion on the first device create.

`build-d3d11-windows.sh arm64 umd` builds the UMD shape —
`dxvk_d3d11.dll` + `dxvk_dxgi.dll`, with d3d11 bound to DXVK's own DXGI rather
than the system one — by applying the **29** patches in
`gpu/dxvk-port/patches/` (`0001..0029`, with `0024-rgb10-scanout-primaries.patch`
gated on `ASI_J416S_PANEL`). See `patches/0001-umd-safe-module-names.patch`.

## The pairing rule

`d3d11.dll` and `dxgi.dll` ship together, always. DXVK's `d3d11.dll`
statically imports `dxgi.dll` and then queries DXVK-private interfaces
(`IDXGIVkInteropFactory`, `IDXGIVkMonitorInfo`) on the DXGI objects it is
handed, so pairing it with Microsoft's DXGI fails at device creation.
`validate-runtime-bundle.py` reads `d3d11.dll`'s real import table and refuses
to seal a bundle where the two are separated.

## What this bundle is not

It does **not** make DWM, or the desktop, GPU-accelerated, and it cannot be
made to. DXVK replaces the D3D11 *runtime*; the system's driver plug-in point
is the D3D11 *UMD DDI*, a different interface one layer down, and DXVK exports
no `OpenAdapter10_2` for `UserModeDriverName` to name. The full argument and the
machine measurements behind it are in the historical assessment
[`docs/gpu/dwm-and-wddm-assessment.md`](../../docs/gpu/dwm-and-wddm-assessment.md),
copied into this bundle. `dwm-evidence.cmd` re-collects those measurements read-only.

## Current proof level

Every binary is built from a pinned clean source archive and has passed PE
architecture, required-export and import audits on the macOS host. DXVK 3.0.2
at `1a5919b7edd111887648d1e8bf0c32733e2e00d3` cross-builds for aarch64 with
**zero patches in the `applocal` variant**, while the **`umd` variant**
(`build-d3d11-windows.sh arm64 umd`) applies the **29** patches in
`patches/0001..0029` (28 when `ASI_J416S_PANEL=0`, which omits
`0024-rgb10-scanout-primaries.patch`).

The probe itself is validated: `d3d11probe --control-warp` passes end to end
against Microsoft's System32 D3D11 on WARP, reproducing every expected value,
so a failure here is a statement about the GPU stack and not about the probe.

The pinned J414s ARM64 bundle whose Honeykrisp ICD SHA-256 is
`e7912cc70edf787ac11262f27ac849732c2e55be3a74c6662c50597d47e55924`
also passed the complete hardware ladder on 2026-08-08 with AppleAgxGpu
0.13.0.83: direct ICD, bundled loader, DXVK D3D11 feature level 11.0,
`IDXGIVkInteropDevice`, compute 64/64, and raster/readback 8/8 exact. The guest
evidence is `C:\NTASI\evidence\d3d11-83d` and ends with
`J414S_D3D11_SMOKE_PASS`.

This proves app-local D3D11 rendering for those exact binaries. It does not
prove the D3D11 UMD DDI, WDDM presentation, or DWM acceleration. The bundle
manifest records whether a sealed bundle has received a hardware run; never
carry that claim to a rebuilt binary without rerunning the ladder.

## Run order

1. From SSH or a console, run `run-headless-d3d11.cmd -TimeoutSeconds 45`.
   This is an offscreen compute/raster/readback test and does not require
   WinSta0. It sets `VK_DRIVER_FILES` to this bundle's manifest, gives each
   process a hard timeout, kills its process tree on timeout, and stops at the
   first failed rung. Set `%NTASI_DXVK_EVIDENCE_DIR%` to a new or empty exact
   directory when automation needs a predictable path; otherwise a timestamped
   directory is created under `%TEMP%\j414s-dxvk-evidence`. A complete run
   writes `SUMMARY.txt` and ends with `J414S_D3D11_SMOKE_PASS`.
2. If a console-token comparison is needed, launch that same command through
   the already-staged Sysinternals ARM64 PsExec, e.g.
   `PsExec64a.exe -accepteula -nobanner -s -i 1 -x -d powershell.exe
   -NoProfile -ExecutionPolicy Bypass -File C:\path\run-d3d11-smoke.ps1
   -EvidenceDir C:\NTASI\evidence\d3d11-console`. The gate itself remains
   headless; WinSta0 is not a prerequisite.
3. `bin\d3d11probe-arm64.exe --control-warp` in a directory with **no** DXVK
   DLLs is the control: it proves the probe and its oracle, not the driver.
4. `dwm-evidence.cmd` is read-only and re-confirms the assessment's facts after
   any display or driver change.

The direct-ICD rung intentionally bypasses only loader discovery. The second
rung uses the bundled Vulkan loader and the final rung positively identifies
DXVK, verifies the exact bundled `vulkan_asahi.dll` module path, dispatches
compute, rasterises offscreen, and checks CPU readback. Elevated Vulkan Loader
sessions ignore `VK_DRIVER_FILES`; such a session needs the intended ICD in the
standard HKLM Vulkan driver registration or it correctly fails at the loader
rung. The runner never writes that registration.

## Layout

The ICD manifest uses `..\bin\vulkan_asahi.dll` — **Windows separators, not
POSIX ones**. Measured on J414s 2026-08-05: with `../bin/vulkan_asahi.dll`
every `vkCreateInstance` failed with `LoadLibrary` error 87. Vulkan-Loader's
`combine_manifest_directory_and_library_path()` only prepends the manifest's
directory when `library_path` contains the platform `DIRECTORY_SYMBOL` (`'\'`
on Windows), so a `/` path is passed through as if it were a bare filename.
Keep `bin/` and `icd/` together, or replace the value with an absolute Windows
path; the validator rejects both regressions.

`symbols/` is for debugging and must not be placed on an application DLL search
path. `SHA256SUMS.txt` covers every file in the bundle; `manifests/` records the
exact source pins.

## Licensing

The bundle keeps the components dynamically separated and includes their
license texts. Before distributing outside the development team, satisfy DXVK's
zlib/libpng terms and the repository's `LICENSES.md` binary-distribution gate.
