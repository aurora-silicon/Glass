# Native D3D11 on Windows ARM64

The shared AppleAgxWddm INF selects `AuroraD3D11.dll` for D3D10 and D3D11 on
both unified and legacy adapters. The Windows runtime calls Mesa's Aurora DDI,
which uses Gallium and the Asahi GPU driver directly. The native D3D11 path
does not need an OpenGL or Vulkan runtime. Vulkan applications keep the
Borealis ICD. The optional D3D12 forwarder still needs both implementation
DLLs. This package supplies an ARM64 D3D11 driver. It does not add x86 or
ARM64EC D3D11 support or enable previously unsupported GPUs.

## Build a matching stack

Use the Aurora `unified-windows` Mesa source containing the deferred-context
fix in `src/gallium/frontends/aurora_d3d11/aurora_adapter.c`. A driver that
advertises `D3D11DDICAPS_COMMANDLISTS_BUILD_2` with an empty context-handle
size table can fail even the first private texture allocation. The fixed
driver reports concurrent creates and lets the Windows runtime record
command lists. The GPU still executes the rendering. A package signature or
a matching filename alone cannot establish this behavior.

Use the Glass ARM64 WDK/SDK environment and an LLVM MinGW toolchain. For the
native UMD, put Meson, Ninja, LLVM, the Mesa host generators and the Mesa
Python dependencies on the build path. Prepare these inputs before running
the build.

| Variable | Input |
| --- | --- |
| `AURORA_MESA_ROOT` | Matching Aurora Mesa checkout with subprojects available locally |
| `AURORA_MESA_CROSS_FILE` | Meson ARM64 Windows cross file |
| `AURORA_MESA_NATIVE_FILE` | Native generator configuration for Mesa CLC and precomp-compiler |
| `AURORA_D3D11_WINDDK_DIR` | Prepared DDI include directory containing `d3d10umddi.h` |
| `AURORA_DIRECTX_HEADERS` | DirectX-Headers prefix with ARM64 libraries and headers |
| `AURORA_WINPTHREAD_LIB` | Absolute path to ARM64 `libwinpthread.a` |

```sh
unset AGX_WDDM_D3D11_BACKEND
bash drivers/AppleAgxWddm/build-native-d3d11.sh
tools/driver build agx-wddm
```

The UMD build writes `build/aurora-d3d11/` by default. Set
`AURORA_D3D11_BUILD_DIR` to move the DLL and its manifest together.
`build/aurora-umd/` contains a same-name diagnostic shim and must stay
separate. A miniport-only build does not produce a deployable package.

For a fresh package, provide a Borealis Windows D3DKMT build with
`HONEYKRISP_D3DKMT_BUILD_DIR` and use matching `AGX_GPU_DIAG` levels.
To include D3D12, point `AURORA_D3D12_BUILD_DIR` at the complete
`AuroraD3D12.dll`, `AuroraD3D12_arm64.dll` and `AuroraD3D12_ec.dll` set.
To use the isolated WinPE catalog builder, configure `QEMU`, `UEFI_CODE`
and `WINDOWS_SETUP_TREE` for ARM64 WinPE, then run the following.

```sh
AGX_WDDM_CATALOG_METHOD=qemu AGX_WDDM_REQUIRE_D3D12=1 tools/driver package agx-wddm
bash tools/gputriage/verify-artifacts.sh build/apple-agx-wddm-stage
python3 integration/agx-wddm-multi-gpu/e2e_verify.py
```

For an iteration that changes only the kernel driver, use
`AGX_WDDM_PINNED_SIGNED_RENDER_DIR` with trusted signed bytes. Supply the
corresponding `AGX_WDDM_PINNED_<member>_SHA256` values from the verified
build record. For native use `NATIVE_D3D11`, `VULKAN` and `ICD`, plus
`D3D12`, `D3D12_ARM64` and `D3D12_EC` if included. The pinned ICD must
match the in-tree D3DKMT manifest. Check the original build record for
diagnostic settings because a pinned bundle does not use local build manifests.

For an explicit [Triton comparison](../../umd/), export
`AGX_WDDM_D3D11_BACKEND=triton` throughout the build, signing and validation.
Use `TRITON`, `DXVK_D3D11` and `DXVK_DXGI` in place of `NATIVE_D3D11`
for a pinned rollback. The historical one-tree recipe only reproduces
Triton and requires this opt-in. Use separate build roots for comparisons.
Never mix the two backends in a package.

## Hardware acceptance

Keep a known-good signed package and an offline recovery path. Use the normal
signed driver installation path for unified adapters. When replacing a running
miniport older than Glass #357, service it offline or stage for the next boot
without forcing a live device restart. The old miniport still handles removal.
A reboot-required result (3010) needs a real boot before measuring the new
driver. The legacy NTAS0024 registry and deployment scripts are unsuitable for
unified adapters.

Build the probes from the Glass root with LLVM MinGW.

```sh
aarch64-w64-mingw32-clang++ -std=c++17 -O2 -Wall -Wextra -Werror -static \
  integration/agx-native-d3d11/readback.cpp -o readback.exe -ld3d11 -Wl,--no-insert-timestamp
aarch64-w64-mingw32-clang++ -std=c++17 -O2 -Wall -Wextra -Werror -static \
  integration/agx-native-d3d11/paging.cpp -o paging.exe -ld3d11 -Wl,--no-insert-timestamp
make -C gpu/vkprobe TOOLCHAIN="$(dirname "$(command -v aarch64-w64-mingw32-clang)")" \
  d3d11probe-arm64.exe vkprobe-arm64.exe
```

Run these in a clean directory in the interactive Windows session with no
application-local graphics DLLs. Retain the logs and check each exit code.

```powershell
.\readback.exe > readback.txt 2>&1
.\paging.exe > paging.txt 2>&1
.\d3d11probe-arm64.exe --system-hardware > d3d11.txt 2>&1
.\vkprobe-arm64.exe > vulkan.txt 2>&1
```

* Check the active display driver version, problem code zero, and loaded
  `AuroraD3D11.dll` paths and hashes in DWM and Explorer against the signed
  DriverStore package. Reject WARP, an app-local runtime or a mixed stack.
* Expect feature level 11.0 or higher and `driver_command_lists=0`.
  The probe checks all 33,153 pixels at each step. Red must survive recording
  a blue clear until command-list execution. Blue must then read back.
* Require two simultaneous hardware clients in `paging.txt`, 192 copies per
  client, 54,777,792 verified bytes each and a positive overlap. Each client
  releases the source textures before mapping the staging copies. This checks
  allocation reuse and row pitch. It does not measure the paging deadline.
* With a matching Mesa build that implements driver command lists, also run
  `./readback.exe --native-lists > native-lists.txt 2>&1`. Require
  `driver_command_lists=1` with the same pixel checks. This requests
  `AURORA_D3D11_NATIVE_COMMAND_LISTS=1` in the probe process only. Repeat
  the plain probe in a fresh process to confirm the default remains zero.
* Verify all 64 compute outputs and eight raster samples. Check Vulkan
  enumeration separately and run the D3D12 gates if packaged.
* Repeat desktop movement and swap-chain presents. Record refresh rate,
  frame intervals, process IDs, render counters, ISR overflows, paging
  failures and display events before and after. Include the board and package
  hashes with the logs. A host profile pass alone cannot qualify hardware.
