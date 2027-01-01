#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleAne.sys (WDDM 2.6 MCDM NPU) + ane-test.exe.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-ane
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_MODEL=wdm
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=required
KMDF_SIGN_NAME="Aurora AppleAne MCDM NPU Driver"
KMDF_EXTRA_REQUIRED=("$wdk_lib/displib.lib")
KMDF_EXTRA_INCLUDES=("$project_dir/include" "$project_dir/common/adt" "$project_dir/common/ane" "$driver/../AppleDart")
KMDF_EXTRA_CFLAGS=(/DAPPLE_ANE_MCDM=1)
KMDF_EXTRA_LIBS=("$wdk_lib/displib.lib")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleAne "$driver/AppleAne.inx" \
    "$driver/../AppleDart/AppleDartCore.c" \
    "$driver/AppleAne.c" \
    "$driver/AppleAneMcdm.c"

python3 - "$out/AppleAne.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
for needle in ("\\Device\\DxgKrnl", "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\DXGKrnl"):
    if data.find(needle.encode("utf-16-le")) < 0:
        sys.exit(f"error: displib.lib did not link (missing {needle})")
PY

KMDF_CLI_EXTRA_INCLUDES=("$driver/tools")
aurora_kmdf_build_cli ane-test.exe "$driver/tools/ane-test.c" \
    "kernel32:CreateFileA,DeviceIoControl,CloseHandle,GetFileSizeEx,GetLastError,GetStdHandle,ReadFile,WriteFile,GetProcessHeap,HeapAlloc,HeapFree,GetCommandLineA,LoadLibraryA,GetProcAddress,QueryPerformanceFrequency,QueryPerformanceCounter,Sleep,ExitProcess"

aurora_kmdf_finish AppleAne "$out/AppleAne.sys" "$out/AppleAne.inf" "$out/ane-test.exe"
