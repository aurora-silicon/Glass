#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-pmgr-tests.XXXXXX")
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
build_and_run "$compiler" pmgr ApplePmgrCore.c ApplePmgrCoreTests.c

if command -v clang >/dev/null 2>&1; then
    build_and_run clang pmgr-sanitize ApplePmgrCore.c ApplePmgrCoreTests.c \
        -fsanitize=address,undefined
fi
