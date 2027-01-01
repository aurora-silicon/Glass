#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-dp-audio
KMDF_OPT_FLAGS=(/O2)
KMDF_MODEL=acx
KMDF_INTEGRITY_CHECK=1
KMDF_EXTRA_INCLUDES=(
    "$project_dir/common/adt"
    "$project_dir/common/dart"
    "$project_dir/common/dcp"
    "$project_dir/drivers/AppleRtkit"
    "$project_dir/common/sio"
)

aurora_kmdf_build_driver AppleDpAudio "$driver/AppleDpAudio.inx" \
    "$project_dir/common/dart/AppleDartCommon.c" \
    "$driver/AppleDpAdmacCore.c" \
    "$driver/AppleDpSioDartCore.c" \
    "$driver/AppleDpAcx.c" \
    "$driver/AppleDpSio.c" \
    "$driver/AppleDpAudio.c" \
    "$project_dir/drivers/AppleRtkit/AppleAscCore.c" \
    "$project_dir/drivers/AppleRtkit/AppleRtkitCore.c" \
    "$project_dir/drivers/AppleRtkit/AppleRtkitRuntimeCore.c" \
    "$project_dir/common/sio/AppleSioCore.c" \
    "$project_dir/common/sio/AppleSioDmaCore.c"
