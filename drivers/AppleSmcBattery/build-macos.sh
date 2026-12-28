#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-smc-battery
KMDF_EXTRA_REQUIRED=("$wdk_lib/battc.lib")
KMDF_EXTRA_LIBS=("$wdk_lib/battc.lib")
KMDF_REQUIRE_IMPORTS=("Name: BATTC.SYS")

aurora_kmdf_build_driver AppleSmcBattery "$driver/AppleSmcBattery.inx" \
    "$driver/AppleSmcBatteryCore.c" \
    "$driver/AppleSmcBatteryPlan.c" \
    "$driver/AppleSmcBatteryLink.c" \
    "$driver/AppleSmcBattery.c"
