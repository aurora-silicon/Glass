#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host test of AppleUsb4NetBinding.h against the simulated PnP manager of common/pnp.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-usb4net-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2
    # The stand-in for ntddk.h comes from SimulatedPnp.h; device names are 16-bit strings.
    "$compiler" -std=c11 -Wall -Wextra -Werror -pthread -fshort-wchar -I"$out" "$@" \
        "$root/tests/AppleUsb4NetBindingTests.c" -o "$out/$name"
    "$out/$name"
}

: > "$out/ntddk.h"
build_and_run "${CC:-cc}" binding
if command -v clang >/dev/null 2>&1; then
    build_and_run clang binding-sanitize -O1 -fsanitize=address,undefined \
        -fno-sanitize-recover=undefined
    build_and_run clang binding-threads -O1 -fsanitize=thread
fi
