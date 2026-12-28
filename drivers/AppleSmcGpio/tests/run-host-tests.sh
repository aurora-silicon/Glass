#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-smc-gpio-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    test_source=$3
    shift 3

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" smc-gpio-core AppleSmcGpioCoreTests.c \
    "$root/AppleSmcGpioCore.c"
# The telemetry record has no .c of its own: it is a header, and compiling it
# here with no WDK in the include path is itself part of the contract -- an
# offline decoder can only be generated from a header that stands alone.
build_and_run "$compiler" smc-gpio-telemetry AppleSmcGpioTelemetryTests.c
build_and_run "$compiler" smc-gpio-session AppleSmcGpioSessionTests.c \
    "$root/../AppleSmc/AppleSmcSessionCore.c" "$root/../AppleSmc/AppleSmcCore.c" \
    "$root/../AppleRtkit/AppleAscCore.c" "$root/../AppleRtkit/AppleRtkitCore.c"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang smc-gpio-core-sanitize AppleSmcGpioCoreTests.c \
        "$root/AppleSmcGpioCore.c" -fsanitize=address,undefined
    build_and_run clang smc-gpio-telemetry-sanitize \
        AppleSmcGpioTelemetryTests.c -fsanitize=address,undefined
    build_and_run clang smc-gpio-session-sanitize AppleSmcGpioSessionTests.c \
        "$root/../AppleSmc/AppleSmcSessionCore.c" "$root/../AppleSmc/AppleSmcCore.c" \
        "$root/../AppleRtkit/AppleAscCore.c" "$root/../AppleRtkit/AppleRtkitCore.c" \
        -fsanitize=address,undefined
fi
