#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleSmcSensors.sys (KMDF + VHF + ACPI OpRegion).
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-smc-sensors
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=optional
KMDF_SIGN_NAME="Aurora AppleSmcSensors Driver"
KMDF_EXTRA_REQUIRED=("$sdk_include/shared/vhf.h" "$wdk_lib/vhfkm.lib" "$wdk_lib/oprghdlr.lib")
KMDF_EXTRA_LIBS=("$wdk_lib/vhfkm.lib" "$wdk_lib/oprghdlr.lib")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleSmcSensors "$driver/AppleSmcSensors.inx" \
    "$driver/AppleSmcSensorsHid.c" \
    "$driver/AppleSmcSensors.c"

grep -q 'VHFK' "$out/AppleSmcSensors.sys" || {
    print -u2 "AppleSmcSensors missing vhfkm.lib"
    exit 3
}
aurora_kmdf_finish AppleSmcSensors "$out/AppleSmcSensors.sys" "$out/AppleSmcSensors.pdb" "$out/AppleSmcSensors.inf"
