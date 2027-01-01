#!/bin/sh
# SPDX-License-Identifier: MIT
# Host E2E tests for AppleAvdAdtCore.h / AppleAvdAdt.h (plain + ASan/UBSan).
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-avd-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wconversion -Werror"
INCLUDES="-I$root/../../common/adt -I$root"
compiler=${CC:-cc}

# shellcheck disable=SC2086
"$compiler" $CFLAGS $INCLUDES \
    "$root/tests/AppleAvdAdtCoreTests.c" -o "$out/avd-adt-tests"
"$out/avd-adt-tests"

if command -v clang >/dev/null 2>&1; then
    # shellcheck disable=SC2086
    clang $CFLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        $INCLUDES "$root/tests/AppleAvdAdtCoreTests.c" -o "$out/avd-adt-tests-san"
    "$out/avd-adt-tests-san"
fi

printf 'apple-avd: all host tests passed\n'
