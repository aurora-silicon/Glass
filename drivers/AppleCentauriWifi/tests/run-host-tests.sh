#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host tests for CentauriWifiPowerSave, which decides when the N1 may save power.
# More random runs: PS_RUNS=8000 tests/run-host-tests.sh

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-centauri-wifi-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror"

build_and_run() {
    compiler=$1
    name=$2
    shift 2

    # shellcheck disable=SC2086
    "$compiler" $CFLAGS "$@" "$root/CentauriWifiPowerSave.c" \
        "$root/tests/CentauriWifiPowerSaveTests.c" -o "$out/$name"
    "$out/$name" "${PS_RUNS:-200}"
}

build_and_run "${CC:-cc}" power-save -O2

if command -v clang >/dev/null 2>&1 && [ "${PS_NO_SANITIZE:-0}" = 0 ]; then
    # Without -fno-sanitize-recover UBSan prints and carries on, and the run
    # still exits 0.
    build_and_run clang power-save-sanitize -O1 \
        -fsanitize=address,undefined -fno-sanitize-recover=undefined
fi

printf 'apple-centauri-wifi: all host tests passed\n'
