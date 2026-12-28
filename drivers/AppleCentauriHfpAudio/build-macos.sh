#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-centauri-hfp-audio
KMDF_MODEL=acx
KMDF_EXTRA_INCLUDES=("$driver/../AppleCentauriBluetooth" "$driver/../AppleBcmBluetooth")

aurora_kmdf_build_driver AppleCentauriHfpAudio "$driver/AppleCentauriHfpAudio.inx" \
    "$driver/HfpScoCore.c" \
    "$driver/../AppleBcmBluetooth/AppleBcmBtHfpCore.c" \
    "$driver/AppleCentauriHfpAcx.c" \
    "$driver/AppleCentauriHfpAudio.c"
