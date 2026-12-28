#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-serial
KMDF_EXTRA_REQUIRED=("$sdk_include/shared/ntddser.h")
KMDF_EXTRA_CFLAGS=(/DDBG=1)

aurora_kmdf_build_driver AppleSerial "$driver/AppleSerial.inx" \
    "$driver/AppleSerialCore.c" \
    "$driver/AppleHvXferCore.c" \
    "$driver/AppleHvXfer.c" \
    "$driver/AppleSerial.c"
