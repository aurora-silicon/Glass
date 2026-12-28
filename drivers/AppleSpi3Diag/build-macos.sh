#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-spi3-diag
KMDF_OPT_FLAGS=(/O2)
KMDF_EXTRA_REQUIRED=("$sdk_include/shared/vhf.h" "$wdk_lib/vhfkm.lib")
KMDF_EXTRA_INCLUDES=("$project_dir/drivers/AppleSpiHid" "$project_dir/drivers/AppleMtpHid")
KMDF_EXTRA_CFLAGS=(/DAPPLE_SPI3_ENABLE_DIAGNOSTICS=0)
KMDF_EXTRA_LIBS=("$wdk_lib/vhfkm.lib")

aurora_kmdf_build_driver AppleSpi3Diag "$driver/AppleSpi3Diag.inx" \
    "$driver/AppleSpi3Diag.c" \
    "$project_dir/drivers/AppleMtpHid/AppleKeyboardFn.c" \
    "$project_dir/drivers/AppleSpiHid/AppleGpio.c" \
    "$project_dir/drivers/AppleSpiHid/AppleHidReport.c" \
    "$project_dir/drivers/AppleSpiHid/AppleTrackpadMouse.c" \
    "$project_dir/drivers/AppleSpiHid/AppleTrackpadPrecision.c" \
    "$project_dir/drivers/AppleSpiHid/AppleSpiController.c" \
    "$project_dir/drivers/AppleSpiHid/AppleSpiProtocol.c" \
    "$project_dir/drivers/AppleSpiHid/AppleSpiTransport.c"
