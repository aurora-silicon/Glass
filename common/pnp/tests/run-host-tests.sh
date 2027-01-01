#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host test of AppleDeviceHandle.h against a simulated PnP manager.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-pnp-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2
    "$compiler" -std=c11 -Wall -Wextra -Werror -pthread "$@" \
        "$root/tests/AppleDeviceHandleTests.c" -o "$out/$name"
    "$out/$name"
}

build_and_run "${CC:-cc}" device-handle
if command -v clang >/dev/null 2>&1; then
    build_and_run clang device-handle-sanitize -O1 -fsanitize=address,undefined \
        -fno-sanitize-recover=undefined
    build_and_run clang device-handle-threads -O1 -fsanitize=thread
fi
