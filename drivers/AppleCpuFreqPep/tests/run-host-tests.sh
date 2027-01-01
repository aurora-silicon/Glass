#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-cpufreq-pep-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    source=$3
    test_source=$4
    shift 4

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/$source" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" soc-sleep-gate AppleSocSleepGateCore.c AppleSocSleepGateCoreTests.c
build_and_run "$compiler" soc-sleep-member AppleSocSleepGateCore.c AppleSocSleepMemberTests.c
build_and_run "$compiler" cpufreq-core AppleCpuFreqCore.c AppleCpuFreqCoreTests.c \
    -I"$root" -I"$root/../../common/adt" "$root/AppleMemoryFloorCore.c"
build_and_run "$compiler" power-budget ApplePowerBudgetCore.c ApplePowerBudgetCoreTests.c \
    -I"$root" -I"$root/../../common/adt" "$root/AppleCpuFreqCore.c" "$root/AppleMemoryFloorCore.c"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang soc-sleep-gate-sanitize AppleSocSleepGateCore.c \
        AppleSocSleepGateCoreTests.c -fsanitize=address,undefined
    build_and_run clang soc-sleep-member-sanitize AppleSocSleepGateCore.c \
        AppleSocSleepMemberTests.c -fsanitize=address,undefined
    build_and_run clang cpufreq-core-sanitize AppleCpuFreqCore.c \
        AppleCpuFreqCoreTests.c -I"$root" -I"$root/../../common/adt" \
        "$root/AppleMemoryFloorCore.c" -fsanitize=address,undefined
    build_and_run clang power-budget-sanitize ApplePowerBudgetCore.c \
        ApplePowerBudgetCoreTests.c -I"$root" -I"$root/../../common/adt" \
        "$root/AppleCpuFreqCore.c" "$root/AppleMemoryFloorCore.c" -fsanitize=address,undefined
fi
