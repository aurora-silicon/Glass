#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-pmp

aurora_kmdf_build_driver ApplePmp "$driver/ApplePmp.inx" \
    "$driver/ApplePmpBootargs.c" \
    "$driver/ApplePmpDart.c" \
    "$driver/ApplePmpHandover.c" \
    "$driver/ApplePmpProtocol.c" \
    "$driver/ApplePmpReport.c" \
    "$driver/ApplePmpTemps.c" \
    "$driver/ApplePmp.c" \
    "$driver/../AppleRtkit/AppleAscCore.c" \
    "$driver/../AppleRtkit/AppleRtkitCore.c" \
    "$driver/../AppleRtkit/AppleRtkitRuntimeCore.c"
