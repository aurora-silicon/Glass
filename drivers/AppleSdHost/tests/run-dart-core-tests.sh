#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
driver_dir="$(dirname "$here")"
out="$(mktemp -d "${TMPDIR:-/tmp}/apple-sd-dart-tests.XXXXXX")"
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    local compiler="$1"
    local name="$2"
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I"$driver_dir/../../common/adt" -I"$driver_dir/../../common/dart" \
        "$@" "$driver_dir/../../common/dart/AppleDartCommon.c" \
        "$driver_dir/AppleSdHostDartCore.c" \
        "$here/AppleSdHostDartCoreTests.c" -o "$out/$name"
    "$out/$name"
}

build_and_run "${CC:-cc}" sd-dart-core
if command -v clang >/dev/null 2>&1; then
    build_and_run clang sd-dart-core-sanitize -fsanitize=address,undefined
fi

build_adma_and_run() {
    local compiler="$1"
    local name="$2"
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$driver_dir/AppleSdHostAdmaCore.c" \
        "$here/AppleSdHostAdmaCoreTests.c" -o "$out/$name"
    "$out/$name"
}

build_adma_and_run "${CC:-cc}" sd-adma-core
if command -v clang >/dev/null 2>&1; then
    build_adma_and_run clang sd-adma-core-sanitize -fsanitize=address,undefined
fi

build_gli_and_run() {
    local compiler="$1"
    local name="$2"
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$driver_dir/AppleSdHostGliCore.c" \
        "$here/AppleSdHostGliCoreTests.c" -o "$out/$name"
    "$out/$name"
}

build_gli_and_run "${CC:-cc}" sd-gli-core
if command -v clang >/dev/null 2>&1; then
    build_gli_and_run clang sd-gli-core-sanitize -fsanitize=address,undefined
fi
