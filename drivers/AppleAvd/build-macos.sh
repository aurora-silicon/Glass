#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleAvd.sys (KMDF 1.33, ARM64) + AppleAvd.inf.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-avd
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=required
KMDF_SIGN_NAME="Aurora AppleAvd Driver"
KMDF_EXTRA_REQUIRED=("$wdk_lib/wdmsec.lib")
KMDF_EXTRA_INCLUDES=("$project_dir/common/adt" "$project_dir/common/pmgr" "$driver/../AppleDart")
KMDF_EXTRA_LIBS=("$wdk_lib/wdmsec.lib")

aurora_kmdf_build_driver AppleAvd "$driver/AppleAvd.inx" \
    "$project_dir/common/pmgr/ApplePmgrCore.c" \
    "$driver/../AppleDart/AppleDartCore.c" \
    "$driver/AppleAvd.c"
