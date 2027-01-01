#!/bin/sh
# SPDX-License-Identifier: MIT
# Host E2E tests for AppleAveAdtCore.h / AppleAveAdt.h (plain + ASan/UBSan).
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-ave-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wconversion -Werror"
INCLUDES="-I$root/../../common/adt -I$root"
compiler=${CC:-cc}

# shellcheck disable=SC2086
"$compiler" $CFLAGS $INCLUDES \
    "$root/tests/AppleAveAdtCoreTests.c" -o "$out/ave-adt-tests"
"$out/ave-adt-tests"

if command -v clang >/dev/null 2>&1; then
    # shellcheck disable=SC2086
    clang $CFLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        $INCLUDES "$root/tests/AppleAveAdtCoreTests.c" -o "$out/ave-adt-tests-san"
    "$out/ave-adt-tests-san"
fi

printf 'apple-ave: all host tests passed\n'
