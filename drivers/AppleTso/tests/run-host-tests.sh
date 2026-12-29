#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-tso-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

compiler=${CC:-cc}
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Werror -O2 \
    "$root/tests/test_state.c" -o "$out/test_state"
"$out/test_state"

if command -v clang >/dev/null 2>&1; then
    clang -std=c11 -Wall -Wextra -Wpedantic -Werror -O1 \
        -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        "$root/tests/test_state.c" -o "$out/test_state_san"
    "$out/test_state_san"
fi
