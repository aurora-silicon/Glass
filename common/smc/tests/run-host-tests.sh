#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/common-smc-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    src=$3
    shift 3

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$src" -pthread \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" smc-diag-proto "$root/tests/AppleSmcDiagProtocolTests.c"
build_and_run "$compiler" smc-client "$root/tests/AppleSmcClientTests.c"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang smc-diag-proto-sanitize "$root/tests/AppleSmcDiagProtocolTests.c" \
        -fsanitize=address,undefined
    build_and_run clang smc-client-sanitize "$root/tests/AppleSmcClientTests.c" \
        -fsanitize=address,undefined
fi
