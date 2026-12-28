#!/bin/sh
# SPDX-License-Identifier: MIT
# The power budgets against a model of the machine. Usage: run.sh [OUT_DIR]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${1:-$(mktemp -d)}
mkdir -p "$out"
${CC:-clang} -std=c11 -g -Wall -Wextra -Werror -Wno-unused-function \
    -fsanitize=address,undefined -fno-sanitize-recover=all -DPOWER_BUDGET_HOST_TEST \
    -I"$here" -I"$root/drivers/AppleCpuFreqPep" -I"$root/include" -I"$root/common/smc" -I"$root/common/adt" \
    "$here/main.c" "$root/drivers/AppleCpuFreqPep/ApplePowerBudgetCore.c" \
    "$root/drivers/AppleCpuFreqPep/AppleCpuFreqCore.c" "$root/drivers/AppleCpuFreqPep/AppleMemoryFloorCore.c" \
    -lm -o "$out/power-budget"
bad=0
for s in $("$out/power-budget"); do
    "$out/power-budget" "$s" || { echo "FAILED $s"; bad=1; }
done | tee "$out/report.txt"
! grep -q FAILED "$out/report.txt"
