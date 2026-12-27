#!/bin/zsh
# SPDX-License-Identifier: GPL-2.0-only OR MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-kbd-backlight
KMDF_EXTRA_REQUIRED=("$sdk_include/shared/vhf.h" "$wdk_lib/vhfkm.lib")
KMDF_EXTRA_INCLUDES=("$project_dir/common/pmgr")
KMDF_EXTRA_LIBS=("$wdk_lib/vhfkm.lib")

aurora_kmdf_build_driver AppleKbdBacklight "$driver/AppleKbdBacklight.inx" \
    "$driver/AppleKbdBacklightCore.c" \
    "$driver/AppleKbdBacklightLampArray.c" \
    "$project_dir/common/pmgr/ApplePmgrCore.c" \
    "$driver/AppleKbdBacklight.c"
