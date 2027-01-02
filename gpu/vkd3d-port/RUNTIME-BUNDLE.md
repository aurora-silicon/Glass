# J414s Vulkan + vkd3d-proton bring-up bundle

> [!NOTE]
> **Historical bring-up packager (superseded on `unified-windows`).**
> `AppleAgxGpu.sys` (`ACPI\NTAS0023`) was retired in PR #305 and replaced by
> the unified display+render WDDM miniport `AppleAgxWddm.sys`
> (`drivers/AppleAgxWddm/`), which ships native Mesa `AuroraD3D11.dll`, ARM64X
> `AuroraD3D12.dll` (`AuroraD3D12_arm64.dll` + `AuroraD3D12_ec.dll`), and
> `vulkan_asahi.dll` — all hardware-verified on Windows ARM64 across M1–M6.
> `gpu/vkd3d-port/package-runtime.sh` remains a legacy app-local vkd3d-proton
> packager still wired to the retired `AppleAgxGpu` layout; retain this doc as
> bring-up provenance rather than the active shipping D3D12 deployment path.

This bundle contains the ARM64 Windows binaries originally assembled for the
early Asahi-derived graphics bring-up stack:

- `driver/AppleAgxGpu.sys` and its test-signed catalog, INF, and PDB;
- Khronos `vulkan-1.dll`;
- Mesa Borealis `vulkan_asahi.dll` and its ICD manifest;
- DXVK's `dxgi.dll` provider;
- vkd3d-proton's `d3d12.dll` and `d3d12core.dll`; and
- minimal ARM64 Vulkan/ICD/D3D12 probes;
- the exact Microsoft-signed DXIL corpus used by the compute probes; and
- a deterministic, headless ICD → Vulkan → D3D12 → compute execution ladder.

## Historical proof level (at original bring-up)

Every binary was built from a pinned clean source archive and passed PE
architecture, required-export, and runtime-import audits. At the time this
legacy bundle doc was written, the ARM64 stack had not yet executed on
Windows or J414s hardware *(subsequently superseded by hardware-verified
Vulkan, D3D11, and native ARM64X `AuroraD3D12.dll` runs on `AppleAgxWddm.sys`)*.
The KMD catalog is signed only by the pinned lab OEM test certificate; it is
not WHQL/production signed.

## First hardware run order

1. Use a recoverable test-signing environment and install the KMD only after
   completing the J414s ACPI/ADT resource capture described in the handoff.
2. Prove measured `GET_PARAMS`, BO allocate/map/readback, empty submit, and a
   timeline-fence signal before loading the ICD.
3. From a non-elevated console, point `VK_DRIVER_FILES` at
   `icd/asahi_icd.json`. Elevated Vulkan Loader sessions ignore this variable;
   use the documented system ICD registration path when elevation is required.
4. Run `bin/icdprobe-arm64.exe bin/vulkan_asahi.dll`, then
   `bin/vkprobe-arm64.exe`.
5. Only after Vulkan enumeration and an offscreen submit pass, run
   `bin/d3dprobe-arm64.exe --d3d12-only`.
6. Run `run-headless-d3d12.cmd`. It stops at the first failed rung and writes
   one log per rung beneath `%NTASI_GPU_EVIDENCE_DIR%` (or the default
   `%TEMP%\j414s-gpu-evidence`). A complete run ends with the unambiguous marker
   `J414S_D3D12_SMOKE_PASS`; it includes real signed-DXIL dispatch, fence wait,
   readback, and exact `Out[i] == 3i` validation.

The direct ICD probe intentionally bypasses only loader discovery. It still
calls the real ICD entry points and cannot fabricate a physical device. The
runner sets `VK_DRIVER_FILES` to this bundle's manifest and every executable
loads its graphics DLLs from the bundle, so a successful marker cannot silently
come from Microsoft's D3D12 implementation or another installed Vulkan ICD.

## Layout

The ICD manifest uses `..\bin\vulkan_asahi.dll` — **Windows separators, not
POSIX ones**. This is load-bearing, and was measured the hard way on J414s on
2026-08-05: with `../bin/vulkan_asahi.dll` every `vkCreateInstance` failed with
`LoadLibrary` error 87. Vulkan-Loader's
`combine_manifest_directory_and_library_path()` only prepends the manifest's
own directory when `library_path` contains the platform `DIRECTORY_SYMBOL`
(`'\'` on Windows), so a `/` path is treated as a bare filename, passed through
unmodified, and handed to `LoadLibrary` as a relative POSIX path. Keep `bin/`
and `icd/` together, or replace the value with an absolute Windows path.
`validate-runtime-bundle.py` rejects both regressions.

vkd3d-proton and DXVK also expect their DLLs to remain side by side.
`shaders/` contains the exact hash-pinned DXIL containers; `golden/` documents
the reference oracle classes. The `symbols/` directory is for debugging and
should not be placed on an application DLL search path.

`SHA256SUMS.txt` covers every deployable binary, probe, manifest, driver file,
shader, golden reference, runner, and license copied into the bundle.
`manifests/` records the exact source pins. The packager runs
`validate-runtime-bundle.py` after assembly; it checks complete checksum
coverage, PE architecture, the ICD's relative DLL path, exact approved DXIL
hashes, DXBC structure/signature field, and the runner's mandatory stages.

## Licensing

The bundle keeps the components dynamically separated and includes their
license texts. Before distributing outside the development team, satisfy the
LGPL corresponding-source requirement for vkd3d-proton and the repository's
`LICENSES.md` binary-distribution gate.
