#!/bin/sh
# SPDX-License-Identifier: MIT
# Build and run the host unit tests for common/audio/ pure-C cores and helpers.
set -eu

dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
root=$(CDPATH= cd -- "$dir/.." && pwd)
cc=${CC:-cc}
out_dir=$(mktemp -d "${TMPDIR:-/tmp}/apple-common-audio-tests.XXXXXX")
trap 'rm -rf "$out_dir"' EXIT

cflags="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"
if "$cc" --version 2>&1 | grep -qi clang; then
    cflags="$cflags -fsanitize=address,undefined -fno-sanitize-recover=undefined"
fi

run_suite() {
    name=$1
    shift
    bin="$out_dir/$name"
    # shellcheck disable=SC2086
    "$cc" $cflags -I"$root" "$@" -lm -o "$bin"
    "$bin"
}

run_suite common-aop-mic-dsp \
    "$root/AppleAopMicDspCore.c" \
    "$dir/AppleAopMicDspCoreTests.c"

run_suite common-audio-regs \
    "$dir/AppleAudioRegsTests.c"
