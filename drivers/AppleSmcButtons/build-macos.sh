#!/bin/zsh
# SPDX-License-Identifier: GPL-2.0-only OR MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-smc-buttons
KMDF_EXTRA_REQUIRED=("$sdk_include/shared/vhf.h" "$wdk_lib/vhfkm.lib")
KMDF_EXTRA_LIBS=("$wdk_lib/vhfkm.lib")
KMDF_DEFER_FINISH=1

aurora_kmdf_build_driver AppleSmcButtons "$driver/AppleSmcButtons.inx" \
    "$driver/AppleSmcButtonsCore.c" \
    "$driver/AppleSmcButtonsHidCore.c" \
    "$driver/AppleSmcButtonsLink.c" \
    "$driver/AppleSmcButtonsHw.c" \
    "$driver/AppleSmcButtons.c"

grep -q 'VHFK' "$out/AppleSmcButtons.sys" || {
    print -u2 "AppleSmcButtons contains no vhfkm code; the HID child would never appear"
    exit 3
}
aurora_kmdf_finish AppleSmcButtons "$out/AppleSmcButtons.sys" "$out/AppleSmcButtons.pdb" "$out/AppleSmcButtons.inf"
