#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build AppleSdHost.sys (sdport.sys miniport) + AppleSdHostFilter.sys.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-sdhost
KMDF_MODEL=wdm
KMDF_EXTRA_REQUIRED=(
    "$wdk_include/km/ntddk.h" "$wdk_include/km/sdport.h"
    "$sdk_include/shared/ntdef.h" "$wdk_lib/hal.lib" "$wdk_lib/sdport.lib"
)
KMDF_EXTRA_INCLUDES=("$project_dir/common/adt" "$project_dir/common/dart")
KMDF_EXTRA_CFLAGS=(/clang:-Wno-zero-length-array)
KMDF_EXTRA_LIBS=("$wdk_lib/sdport.lib")
KMDF_REQUIRE_IMPORTS=("Name: ntoskrnl.exe" "Name: sdport.sys")
KMDF_FORBID_IMPORTS=("Name: WDFLDR.SYS")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleSdHost "$driver/AppleSdHost.inx" \
    "$project_dir/common/dart/AppleDartCommon.c" \
    "$driver/AppleSdHostAdmaCore.c" \
    "$driver/AppleSdHostCore.c" \
    "$driver/AppleSdHostDartCore.c" \
    "$driver/AppleSdHostGliCore.c" \
    "$driver/AppleSdHost.c"

# Build companion upper filter (must NOT import sdport.sys).
KMDF_EXTRA_LIBS=()
KMDF_REQUIRE_IMPORTS=("Name: ntoskrnl.exe")
KMDF_FORBID_IMPORTS=("Name: sdport.sys")
aurora_kmdf_compile_and_link AppleSdHostFilter "$driver/AppleSdHostFilter.c"
aurora_kmdf_verify_sys "$out/AppleSdHostFilter.sys"

python3 - "$out/AppleSdHost.sys" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
for symbol in (b"SdPortInitialize", b"SdPortReadRegisterUlong",
               b"SdPortCompleteRequest", b"SdPortWait",
               b"SdPortGetPciConfigSpace"):
    if data.find(symbol) < 0:
        raise SystemExit("missing import %s" % symbol.decode())
PY

python3 "$driver/check-access-width.py" "$out/AppleSdHost.sys"

aurora_kmdf_finish AppleSdHost "$out/AppleSdHost.sys" "$out/AppleSdHost.pdb" \
    "$out/AppleSdHostFilter.sys" "$out/AppleSdHostFilter.pdb" "$out/AppleSdHost.inf"
