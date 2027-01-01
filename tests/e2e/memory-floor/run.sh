#!/bin/sh
# SPDX-License-Identifier: MIT
# The memory speed floor against a model of the registers. Usage: run.sh [OUT_DIR]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${1:-$(mktemp -d)}
mkdir -p "$out"
${CC:-clang} -std=c11 -g -Wall -Wextra -Werror -Wno-unused-function -fshort-wchar \
    -fsanitize=address,undefined -fno-sanitize-recover=all -DMEMORY_FLOOR_HOST_TEST \
    -I"$here" -I"$root/drivers/AppleCpuFreqPep" -I"$root/include" \
    "$here/main.c" "$root/drivers/AppleCpuFreqPep/AppleMemoryFloorCore.c" -o "$out/memory-floor"
bad=0
for s in $("$out/memory-floor"); do
    "$out/memory-floor" "$s" || { echo "FAILED $s"; bad=1; }
done | tee "$out/report.txt"
! grep -q FAILED "$out/report.txt"
