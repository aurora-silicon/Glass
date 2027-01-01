#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleAve.sys (KMDF 1.33, ARM64) + AppleAve.inf, with the encoder plug-in that the INF installs.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-ave
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=required
KMDF_SIGN_NAME="Aurora AppleAve Driver"
KMDF_EXTRA_REQUIRED=("$wdk_lib/wdmsec.lib")
KMDF_EXTRA_INCLUDES=("$project_dir/common/adt" "$project_dir/common/pmgr" "$driver/../AppleDart")
KMDF_EXTRA_LIBS=("$wdk_lib/wdmsec.lib")

# The INF names AuroraVideoEncMft.dll, so a package without it cannot be installed.
if [[ -z ${AURORA_LLVM_MINGW_BIN:-} ]]; then
    mingw_sysroot=${MINGW_SYSROOT:-$asahi_root/deps/llvm-mingw-20261104/opt/aarch64-w64-mingw32}
    typeset -a mingw_cands=("${mingw_sysroot:h}/bin/aarch64-w64-mingw32-g++")
    [[ -n $asahi_root ]] && mingw_cands+=("$asahi_root"/build/toolchains/llvm-mingw*/bin/aarch64-w64-mingw32-g++(N))
    for cxx_cand in "${mingw_cands[@]}"; do
        if [[ -x $cxx_cand ]]; then
            export AURORA_LLVM_MINGW_BIN=${cxx_cand:h}
            break
        fi
    done
fi
OUT_DIR=$out "$driver/mft/build-macos.sh"
KMDF_EXTRA_HASH_FILES=("$out/AuroraVideoEncMft.dll")

aurora_kmdf_build_driver AppleAve "$driver/AppleAve.inx" \
    "$project_dir/common/pmgr/ApplePmgrCore.c" \
    "$driver/../AppleDart/AppleDartCore.c" \
    "$driver/AppleAve.c"
