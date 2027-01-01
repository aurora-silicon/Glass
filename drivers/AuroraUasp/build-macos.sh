#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" aurora-uasp
KMDF_OPT_FLAGS=(/O2)
KMDF_MODEL=wdm
KMDF_ENTRY=GsDriverEntry
KMDF_EXTRA_REQUIRED=(
    "$wdk_include/km/storport.h" "$wdk_include/km/usbdlib.h"
    "$wdk_lib/storport.lib" "$wdk_lib/usbdex.lib"
)
KMDF_EXTRA_LIBS=("$wdk_lib/storport.lib" "$wdk_lib/usbdex.lib" "$wdk_lib/usbd.lib")
KMDF_REQUIRE_IMPORTS=("Name: storport.sys")
KMDF_COPY_FILES=("$driver/AuroraUasp.cdf")

aurora_kmdf_build_driver AuroraUasp "$driver/AuroraUasp.inx" \
    "$driver/AuroraUaspCore.c" \
    "$driver/AuroraUasp.c"
