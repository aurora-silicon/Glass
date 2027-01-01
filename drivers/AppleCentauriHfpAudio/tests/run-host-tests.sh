#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for HfpScoCore, the portable half of AppleCentauriHfpAudio.

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-centauri-hfp-audio-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

codec=$root/../AppleBcmBluetooth
CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"

build_and_run() {
    compiler=$1
    name=$2
    shift 2

    # The mSBC codec has tests of its own, and warning flags of its own.
    "$compiler" -std=c11 -Wall -Wextra "$@" -I"$codec" -c "$codec/AppleBcmBtHfpCore.c" \
        -o "$out/$name-codec.o"
    # shellcheck disable=SC2086
    "$compiler" $CFLAGS "$@" -I"$codec" "$root/HfpScoCore.c" \
        "$root/tests/HfpScoCoreTests.c" "$out/$name-codec.o" -lm -o "$out/$name"
    "$out/$name"
}

build_and_run "${CC:-cc}" hfpsco

if command -v clang >/dev/null 2>&1 && [ "${HFP_NO_SANITIZE:-0}" = 0 ]; then
    # Without -fno-sanitize-recover UBSan prints and carries on, and the run
    # still exits 0.
    build_and_run clang hfpsco-sanitize \
        -fsanitize=address,undefined -fno-sanitize-recover=undefined
fi

printf 'apple-centauri-hfp-audio: all host tests passed\n'
