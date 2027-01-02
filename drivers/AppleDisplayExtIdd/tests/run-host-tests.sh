#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host test for the port link of AppleDisplayExtIdd. No hardware is touched.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-display-ext-idd-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Werror"

"${CC:-cc}" $CFLAGS "$root/tests/AppleDisplayPortLinkTests.c" -o "$out/link"
"$out/link"
if command -v clang >/dev/null 2>&1; then
    # -fno-sanitize-recover=undefined: UBSan otherwise prints and returns 0.
    clang $CFLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        "$root/tests/AppleDisplayPortLinkTests.c" -o "$out/link-sanitize"
    "$out/link-sanitize"
fi
