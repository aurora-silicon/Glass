#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-smc

aurora_kmdf_build_driver AppleSmc "$driver/AppleSmc.inx" \
    "$driver/AppleSmcCore.c" \
    "$driver/AppleSmcSessionCore.c" \
    "$driver/AppleSmcHw.c" \
    "$driver/AppleSmc.c" \
    "$driver/../AppleRtkit/AppleAscCore.c" \
    "$driver/../AppleRtkit/AppleRtkitCore.c"
