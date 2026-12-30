#!/bin/bash
# SPDX-License-Identifier: MIT
# Build the Windows ARM64 Gallium target from unified-windows Mesa. Keep its
# build directory separate from Vulkan, D3D12 and the diagnostic DDI shim.
set -euo pipefail
driver=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$driver/../.." && pwd)
mesa=${AURORA_MESA_ROOT:?Set AURORA_MESA_ROOT to the Aurora Mesa checkout}
cross=${AURORA_MESA_CROSS_FILE:?Point AURORA_MESA_CROSS_FILE at the ARM64 Windows cross file}
native=${AURORA_MESA_NATIVE_FILE:?Point AURORA_MESA_NATIVE_FILE at the Mesa generator configuration}
ddk=${AURORA_D3D11_WINDDK_DIR:?Set AURORA_D3D11_WINDDK_DIR to the prepared DDI headers}
dx=${AURORA_DIRECTX_HEADERS:?Set AURORA_DIRECTX_HEADERS to the Windows ARM64 DirectX-Headers prefix}
threads=${AURORA_WINPTHREAD_LIB:?Point AURORA_WINPTHREAD_LIB at ARM64 libwinpthread.a}
diag=${AGX_GPU_DIAG:-0}
case "$diag" in 0|1|2) ;; *) echo 'AGX_GPU_DIAG must be 0, 1 or 2' >&2; exit 2;; esac
for file in "$cross" "$native" "$ddk/d3d10umddi.h" "$threads" "$mesa/src/gallium/targets/aurora_d3d11/meson.build"; do
    [[ -f $file ]] || { echo "Missing build input $file" >&2; exit 2; }
done
build=${AURORA_D3D11_MESA_BUILD:-$repo/build/mesa-aurora-d3d11}
out=${AURORA_D3D11_BUILD_DIR:-$repo/build/aurora-d3d11}
overlay="$repo/gpu/honeykrisp-port/overlay"
mkdir -p "$build" "$out"
# Override the legacy cross-file's contract directory with this checkout.
python3 - "$driver/core" "$build/glass.ini" <<'PY'
from pathlib import Path
import sys
Path(sys.argv[2]).write_text("[properties]\nntagx_wddm_contract_core = '" + sys.argv[1] + "'\n")
PY
flags="-mno-ms-bitfields -DAGX_GPU_DIAG=$diag -DHK_WIN32_COMPLETION_TRACKING=1 -iquote '$overlay' -include '$overlay/ntagx_drm_compat.h' -I'$driver/core' -I'$dx/include' -mcpu=apple-m1"
link="-L'$dx/lib' '$threads'"
options=()
[[ ! -f "$build/build.ninja" ]] || options+=(--reconfigure)
meson setup "${options[@]}" "$build" "$mesa" --cross-file "$cross" \
    --cross-file "$build/glass.ini" --native-file "$native" --wrap-mode=nodownload \
    --buildtype=release -Db_ndebug=true -Dzlib:default_library=static \
    -Dplatforms=windows -Dgallium-drivers=aurora -Dvulkan-drivers= \
    -Daurora-d3d11-winddk-dir="$ddk" -Dshader-cache=enabled \
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled \
    -Dgles2=disabled -Dshared-glapi=disabled -Dllvm=disabled -Dshared-llvm=disabled \
    -Dzstd=disabled -Dvalgrind=disabled -Dbuild-tests=false -Dtools= \
    -Dmesa-clc=system -Dprecomp-compiler=system \
    -Dc_args="$flags" -Dcpp_args="$flags" -Dc_link_args="$link" -Dcpp_link_args="$link"
target=src/gallium/targets/aurora_d3d11/AuroraD3D11.dll
ninja -C "$build" "$target"
"${LLVM_STRIP:-llvm-strip}" --strip-unneeded -o "$out/AuroraD3D11.dll" "$build/$target"
(cd "$out" && shasum -a 256 AuroraD3D11.dll > SHA256SUMS.txt)
printf 'GPU diagnostics: %s\n' "$diag" > "$out/BUILD-MANIFEST.txt"
