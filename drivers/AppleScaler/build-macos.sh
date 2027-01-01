#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleScaler.sys (KMDF 1.33, ARM64) + AppleScaler.inf.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-scaler
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=required
KMDF_SIGN_NAME="Aurora AppleScaler Driver"
KMDF_EXTRA_REQUIRED=("$wdk_lib/wdmsec.lib")
KMDF_EXTRA_INCLUDES=(
    "$project_dir/common/adt"
    "$project_dir/common/dart"
    "$project_dir/common/pmgr"
    "$driver/../AppleCodecCommon"
)
KMDF_EXTRA_LIBS=("$wdk_lib/wdmsec.lib")

aurora_kmdf_build_driver AppleScaler "$driver/AppleScaler.inx" \
    "$project_dir/common/pmgr/ApplePmgrCore.c" \
    "$project_dir/common/dart/AppleDartCommon.c" \
    "$driver/../AppleCodecCommon/AppleCodec.c" \
    "$driver/../AppleCodecCommon/AppleCodecPlane.c" \
    "$driver/../AppleCodecCommon/AppleCodecTree.c" \
    "$driver/AppleScalerCore.c" \
    "$driver/AppleScaler.c"
