#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for the AppleDisplayExt pure cores. No hardware is touched.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-display-ext-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"
compiler=${CC:-cc}

# run_suite NAME CORE [OTHER SOURCES]
run_suite() {
    name=$1
    core=$2
    shift 2

    "$compiler" $CFLAGS "$root/$core" "$root/tests/${core%.c}Tests.c" "$@" -o "$out/$name"
    "$out/$name"
    if command -v clang >/dev/null 2>&1; then
        # -fno-sanitize-recover=undefined: UBSan otherwise prints and returns 0.
        clang $CFLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined \
            "$root/$core" "$root/tests/${core%.c}Tests.c" "$@" -o "$out/$name-sanitize"
        "$out/$name-sanitize"
    fi
}

run_suite dext-sleep AppleDisplayExtSleepCore.c
run_suite dext-handover AppleDisplayExtHandoverCore.c \
    "$root/../../common/dcp/AppleDcpAfkTransportCore.c" \
    "$root/../../common/dcp/AppleDcpRtkitTransportCore.c" \
    "$root/../AppleDart/AppleDartCore.c" "$root/../AppleDart/AppleDartHandoffCore.c" \
    "$root/../AppleRtkit/AppleAscCore.c" "$root/../AppleRtkit/AppleRtkitCore.c" \
    "$root/../AppleRtkit/AppleRtkitRuntimeCore.c" "$root/../AppleRtkit/AppleAfkCore.c" \
    "$root/../AppleRtkit/AppleAfkRuntimeCore.c"

printf 'apple-display-ext: all host tests passed\n'
