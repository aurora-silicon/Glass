#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleJpeg.sys (KMDF 1.33, ARM64) + AppleJpeg.inf.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-jpeg
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=required
KMDF_SIGN_NAME="Aurora AppleJpeg Driver"
KMDF_EXTRA_REQUIRED=("$wdk_lib/wdmsec.lib")
KMDF_EXTRA_INCLUDES=(
    "$project_dir/common/adt"
    "$project_dir/common/dart"
    "$project_dir/common/pmgr"
    "$driver/../AppleCodecCommon"
)
KMDF_EXTRA_LIBS=("$wdk_lib/wdmsec.lib")

aurora_kmdf_build_driver AppleJpeg "$driver/AppleJpeg.inx" \
    "$project_dir/common/pmgr/ApplePmgrCore.c" \
    "$project_dir/common/dart/AppleDartCommon.c" \
    "$driver/../AppleCodecCommon/AppleCodec.c" \
    "$driver/../AppleCodecCommon/AppleCodecPlane.c" \
    "$driver/../AppleCodecCommon/AppleCodecTree.c" \
    "$driver/AppleJpegCore.c" \
    "$driver/AppleJpeg.c"
