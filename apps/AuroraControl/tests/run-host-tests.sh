#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/aurora-kbd-auto-light-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/KbdAutoLightCore.c" \
        "$root/tests/KbdAutoLightCoreTests.c" \
        -lm -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" kbd-auto-light
if command -v clang >/dev/null 2>&1; then
    build_and_run clang kbd-auto-light-sanitize -fsanitize=address,undefined
fi
