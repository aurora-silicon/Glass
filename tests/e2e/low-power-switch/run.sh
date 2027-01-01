#!/bin/sh
# SPDX-License-Identifier: MIT
# Low Power Mode's switches against a model of Windows' reports. Usage: run.sh [OUT_DIR]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${1:-$(mktemp -d)}
mkdir -p "$out"
${CC:-clang} -std=gnu11 -g -Wall -Wextra -Werror -pthread \
    -fsanitize=${SANITIZE:-address,undefined} -fno-sanitize-recover=all \
    -I"$here" -I"$root/drivers/AppleCpuFreqPep" -I"$root/include" "$here/main.c" -o "$out/low-power-switch"
for s in $("$out/low-power-switch"); do
    "$out/low-power-switch" "$s" || echo "FAILED $s"
done | tee "$out/report.txt"
! grep -q FAILED "$out/report.txt"
