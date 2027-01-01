#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
repo=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
source "$script_dir/kmdf-build-common.sh"
aurora_kmdf_init "$repo/drivers/AppleBcmBluetooth" apple-bcm-bluetooth
KMDF_MODEL=acx
KMDF_EXTRA_REQUIRED=(
    "$wdk_include/km/bthxddi.h" "$wdk_include/km/bthhfpddi.h"
    "$wdf_include/wdf.h" "$sdk_include/shared/ntdef.h"
)
KMDF_EXTRA_CFLAGS=(/DDBG=1)
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleBcmBluetooth "$driver/AppleBcmBluetooth.inx" \
    "$driver/AppleBcmBluetooth.c" \
    "$driver/AppleBcmBluetoothCore.c" \
    "$driver/AppleBcmBtHfpCore.c" \
    "$driver/AppleBcmBtHfpAcx.c" \
    "$driver/AppleBcmBluetoothOtp.c" \
    "$driver/AppleBcmBluetoothManifest.c" \
    "$driver/AppleBcmBluetoothTelemetry.c" \
    "$driver/../AppleBcmCommon/AppleBcmRing.c" \
    "$driver/../AppleBcmCommon/AppleDartClientAbi.c" \
    "$driver/../AppleBcmCommon/AppleBcmMsiDiag.c" \
    "$driver/../AppleBcmCommon/AppleBcmInterruptDiag.c" \
    "$driver/../AppleBcmCommon/AppleBcmDartClient.c"

aurora_kmdf_stamp_inf "$driver/AppleBcmBtHfpAudio.inx" "$out/AppleBcmBtHfpAudio.inf"
aurora_kmdf_finish AppleBcmBluetooth "$out/AppleBcmBluetooth.sys" \
    "$out/AppleBcmBluetooth.pdb" "$out/AppleBcmBluetooth.inf" "$out/AppleBcmBtHfpAudio.inf"
