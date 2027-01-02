#!/bin/sh
# SPDX-License-Identifier: MIT
# Host E2E tests for AppleAvdAdtCore.h + AppleAvd.c kernel interop (plain + ASan/UBSan).
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-avd-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wconversion -Werror"
INCLUDES="-I$root/../../common/adt -I$root"
KCFLAGS="-std=gnu11 -Wall -Wextra -Werror -Wno-multichar -Wno-unused-function"
KINCLUDES="-I$root/tests/shim -I$root/../../common/adt -I$root/../../common/pmgr -I$root/../AppleDart -I$root"
KSRCS="$root/tests/AppleAvdKernelInteropTests.c $root/../../common/pmgr/ApplePmgrCore.c $root/../AppleDart/AppleDartCore.c"
compiler=${CC:-cc}

# shellcheck disable=SC2086
"$compiler" $CFLAGS $INCLUDES \
    "$root/tests/AppleAvdAdtCoreTests.c" -o "$out/avd-adt-tests"
"$out/avd-adt-tests"

# shellcheck disable=SC2086
"$compiler" $KCFLAGS $KINCLUDES $KSRCS -o "$out/avd-kernel-tests"
"$out/avd-kernel-tests"

if command -v clang >/dev/null 2>&1; then
    # shellcheck disable=SC2086
    clang $CFLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        $INCLUDES "$root/tests/AppleAvdAdtCoreTests.c" -o "$out/avd-adt-tests-san"
    "$out/avd-adt-tests-san"

    # shellcheck disable=SC2086
    clang $KCFLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        $KINCLUDES $KSRCS -o "$out/avd-kernel-tests-san"
    "$out/avd-kernel-tests-san"
fi

printf 'apple-avd: all host tests passed\n'
