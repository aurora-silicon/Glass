#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for the ApplePmp cores. No hardware is touched.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-pmp-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Werror "$@" \
        "$root/ApplePmpHandover.c" "$root/ApplePmpDart.c" \
        "$root/ApplePmpProtocol.c" "$root/ApplePmpReport.c" \
        "$root/../AppleRtkit/AppleAscCore.c" "$root/../AppleRtkit/AppleRtkitCore.c" \
        "$root/../AppleRtkit/AppleRtkitRuntimeCore.c" \
        "$root/tests/ApplePmpHandoverTests.c" -o "$out/$name"
    "$out/$name"
}

build_and_run "${CC:-cc}" pmp-handover
if command -v clang >/dev/null 2>&1; then
    build_and_run clang pmp-handover-sanitize -O1 -fsanitize=address,undefined \
        -fno-sanitize-recover=undefined
fi
