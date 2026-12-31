#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host test of AppleHandoverKey.h against a simulated registry.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-handover-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Werror -Wno-multichar "$@" \
        "$root/tests/AppleHandoverKeyTests.c" -o "$out/$name"
    "$out/$name"
}

build_and_run "${CC:-cc}" handover-key
if command -v clang >/dev/null 2>&1; then
    build_and_run clang handover-key-sanitize -O1 -fsanitize=address,undefined \
        -fno-sanitize-recover=undefined
fi
