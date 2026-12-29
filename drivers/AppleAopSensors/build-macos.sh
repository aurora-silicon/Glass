#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleAopSensors.sys (KMDF + VHF) for ARM64 Windows.
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-aop-sensors
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=optional
KMDF_SIGN_NAME="Aurora AppleAopSensors Driver"
KMDF_DRIVERVER_PREFIX="1.0"
KMDF_EXTRA_REQUIRED=("$sdk_include/shared/vhf.h" "$wdk_lib/vhfkm.lib")
KMDF_EXTRA_INCLUDES=("$project_dir/common/adt")
KMDF_EXTRA_LIBS=("$wdk_lib/vhfkm.lib")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleAopSensors "$driver/AppleAopSensors.inx" \
    "$driver/AppleAopSensorsHid.c" \
    "$driver/AppleAopSensors.c"

grep -q 'VHFK' "$out/AppleAopSensors.sys" || {
    print -u2 "AppleAopSensors missing vhfkm.lib"
    exit 3
}
aurora_kmdf_finish AppleAopSensors "$out/AppleAopSensors.sys" "$out/AppleAopSensors.pdb" "$out/AppleAopSensors.inf"
