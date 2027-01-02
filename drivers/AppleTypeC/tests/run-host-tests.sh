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
        "$@" ${source:+"$root/$source"} "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" tps6598x AppleTypeCCore.c AppleTypeCCoreTests.c
build_and_run "$compiler" link-loss "" AppleTypeCLinkLossTests.c
build_and_run "$compiler" usb2 "" AppleTypeCUsb2Tests.c
build_and_run "$compiler" profile "" AppleTypeCProfileTests.c
build_and_run "$compiler" t6050-dp "" AppleTypeCT6050DpTests.c

if command -v clang >/dev/null 2>&1; then
    build_and_run clang tps6598x-sanitize AppleTypeCCore.c AppleTypeCCoreTests.c \
        -fsanitize=address,undefined
    build_and_run clang link-loss-sanitize "" AppleTypeCLinkLossTests.c \
        -fsanitize=address,undefined
    build_and_run clang usb2-sanitize "" AppleTypeCUsb2Tests.c \
        -fsanitize=address,undefined
    build_and_run clang profile-sanitize "" AppleTypeCProfileTests.c \
        -fsanitize=address,undefined
    build_and_run clang t6050-dp-sanitize "" AppleTypeCT6050DpTests.c \
        -fsanitize=address,undefined
fi
