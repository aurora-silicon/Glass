#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleAve.sys (KMDF 1.33, ARM64) + AppleAve.inf.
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

aurora_kmdf_build_driver AppleAve "$driver/AppleAve.inx" \
    "$project_dir/common/pmgr/ApplePmgrCore.c" \
    "$driver/../AppleDart/AppleDartCore.c" \
    "$driver/AppleAve.c"
