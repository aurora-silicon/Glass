#!/bin/zsh
# SPDX-License-Identifier: MIT
# Cross-build and test-sign AppleCpuFreqPep.sys (unified multi-SoC Windows PEP).
set -euo pipefail

source "${0:A:h:h:h}/tools/internal/driver/kmdf-build-common.sh"
aurora_kmdf_init "${0:A:h}" apple-cpufreq-pep
KMDF_OPT_FLAGS=(/O2 /Z7)
KMDF_MODEL=wdm
KMDF_INTEGRITY_CHECK=1
KMDF_SIGN=optional
KMDF_SIGN_NAME="Aurora AppleCpuFreqPep Driver"
KMDF_EXTRA_REQUIRED=("$wdk_lib/wdmsec.lib")
KMDF_EXTRA_INCLUDES=("$project_dir/common/adt" "$project_dir/common/smc" "$project_dir/include")
KMDF_EXTRA_LIBS=("$wdk_lib/wdmsec.lib")
KMDF_REQUIRE_IMPORTS=("Symbol: PoFxRegisterPlugin")
KMDF_COPY_FILES=("$driver/Install-AppleCpuFreqPep.ps1")

aurora_kmdf_build_driver AppleCpuFreqPep "$driver/AppleCpuFreqPep.inx" \
    "$driver/AppleCpuFreqCore.c" \
    "$driver/AppleCpuFreqPep.c" \
    "$driver/AppleLowPowerSwitch.c" \
    "$driver/AppleSocSleepGateCore.c" \
    "$driver/AppleMemoryFloorCore.c" \
    "$driver/AppleMemoryFloor.c" \
    "$driver/ApplePowerBudgetCore.c" \
    "$driver/ApplePowerBudget.c"
