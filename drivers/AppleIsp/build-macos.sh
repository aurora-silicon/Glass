#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build AppleIsp.sys (AVStream minidriver) + isp-capture.exe.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-isp
KMDF_MODEL=wdm
KMDF_INTEGRITY_CHECK=1
# The ISP development build may run without a key. With a key, require signing.
KMDF_SIGN=optional
if [[ -f "$certs/OEM_Test_Cert_2017.pfx" ]]; then
    KMDF_SIGN=required
fi
KMDF_SIGN_NAME="Aurora AppleIsp Driver"
KMDF_EXTRA_REQUIRED=(
    "$wdk_lib/ks.lib" "$wdk_lib/ksguid.lib"
    "$sdk_include/shared/ks.h" "$sdk_include/shared/ksmedia.h"
)
KMDF_EXTRA_INCLUDES=("$project_dir/common/adt" "$project_dir/common/ane")
KMDF_EXTRA_CFLAGS=(/clang:-Wno-missing-braces /clang:-Wno-missing-field-initializers)
KMDF_EXTRA_LIBS=("$wdk_lib/ks.lib" "$wdk_lib/ksguid.lib")
KMDF_REQUIRE_IMPORTS=("Name: ks.sys")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleIsp "$driver/AppleIsp.inx" \
    "$driver/AppleIspCore.c" \
    "$driver/AppleIspIpcCore.c" \
    "$driver/AppleIspCmdCore.c" \
    "$driver/AppleIspBootCore.c" \
    "$driver/AppleIspIovaCore.c" \
    "$driver/../AppleDart/AppleDartCore.c" \
    "$driver/AppleIspDart.c" \
    "$driver/AppleIspStreamCore.c" \
    "$driver/AppleIspHw.c" \
    "$driver/AppleIspStream.c" \
    "$driver/AppleIspDirect.c" \
    "$driver/AppleIspAne.c" \
    "$driver/AppleIspT6031.c" \
    "$driver/AppleIspT6050.c" \
    "$driver/AppleIspT8142.c" \
    "$driver/AppleIspT8152.c" \
    "$driver/AppleIsp.c"

if [[ -f "$driver/tools/isp-capture.c" ]]; then
    aurora_kmdf_build_cli isp-capture.exe "$driver/tools/isp-capture.c" \
        "kernel32:CreateFileA,CreateFileW,DeviceIoControl,CloseHandle,GetLastError,GetStdHandle,WriteFile,GetProcessHeap,HeapAlloc,HeapFree,GetCommandLineA,LoadLibraryA,GetProcAddress,QueryPerformanceFrequency,QueryPerformanceCounter,ExitProcess"
fi

# The camera plug-in is part of the package when its compiler is there.
# AURORA_CAMERA_EFFECTS=0 leaves it out, 1 insists on it.
effects=${AURORA_CAMERA_EFFECTS:-}
if [[ -z $effects ]]; then
    effects=0
    command -v "${AURORA_LLVM_MINGW_BIN:+$AURORA_LLVM_MINGW_BIN/}aarch64-w64-mingw32-clang" >/dev/null && effects=1
fi
plugin=()
stamped=$(<"$out/AppleIsp.inf")
if [[ $effects == 1 ]]; then
    zsh "$driver/effects/build-macos.sh" "$out"
    plugin=("$out/AuroraCameraMft.dll")
    sed '/;plain$/d; s/ *;effects$//' <<< "$stamped" > "$out/AppleIsp.inf"
else
    print "without the camera plug-in (noise filter, automatic framing)"
    sed '/;effects$/d; s/ *;plain$//' <<< "$stamped" > "$out/AppleIsp.inf"
fi

aurora_kmdf_finish AppleIsp "$out/AppleIsp.sys" "$out/AppleIsp.pdb" "$out/AppleIsp.inf" $plugin
