#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-typec-tests.XXXXXX")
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
build_and_run "$compiler" tps6598x AppleTypeCCore.c AppleTypeCCoreTests.c
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/tests/AppleTypeCT6050DpTests.c" -o "$out/t6050-dp"
"$out/t6050-dp"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang tps6598x-sanitize AppleTypeCCore.c AppleTypeCCoreTests.c \
        -fsanitize=address,undefined
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/tests/AppleTypeCT6050DpTests.c" -o "$out/t6050-dp-sanitize"
    "$out/t6050-dp-sanitize"
fi
