#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-dpaudio-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I"$root/../../common/dcp" "$@" "$root/AppleDpAdmacCore.c" "$root/tests/AppleDpAdmacCoreTests.c" \
        -o "$out/$name"
    "$out/$name"
}

build_and_run "${CC:-cc}" dpadmac
if command -v clang >/dev/null 2>&1; then
    build_and_run clang dpadmac-sanitize -fsanitize=address,undefined
fi
