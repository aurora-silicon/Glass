#!/bin/sh
# SPDX-License-Identifier: MIT
# Fail-closed cross-repo TPM check for Glass, m1n1 and Mu.
#
# Runs run-host-tests.sh with both cross-repo inputs set and fails if either
# check is skipped, so a parity gap can never pass silently.
#
# Required environment:
#   M1N1_TPM_SOURCE  path to <m1n1>/src/hv_tpm.c
#   MU_ROOT          path to the Mu checkout
#
# Optional environment passed through to run-host-tests.sh: CC, PYTHON.
# Exits 2 on missing or unreadable inputs, 1 on test failure or skip.
set -eu

fail_input() {
    echo "TPM cross-repo: ERROR: $*" >&2
    exit 2
}

fail_check() {
    echo "TPM cross-repo: FAIL: $*" >&2
    exit 1
}

[ -n "${M1N1_TPM_SOURCE:-}" ] \
    || fail_input "M1N1_TPM_SOURCE is not set (point it to <m1n1>/src/hv_tpm.c)"
[ -r "$M1N1_TPM_SOURCE" ] \
    || fail_input "M1N1_TPM_SOURCE is not readable: $M1N1_TPM_SOURCE"
[ -n "${MU_ROOT:-}" ] \
    || fail_input "MU_ROOT is not set (point it to the Mu checkout)"
mu_header="$MU_ROOT/Silicon/Apple/AppleSiliconPkg/Include/IndustryStandard/AuraTpmCrbAcpi.h"
[ -r "$mu_header" ] || fail_input "Mu TPM header is not readable: $mu_header"

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
runner="$root/tests/run-host-tests.sh"
[ -x "$runner" ] \
    || fail_input "host test runner is missing or not executable: $runner"

log=$(mktemp "${TMPDIR:-/tmp}/tpm-cross-repo-check.XXXXXX")
trap 'rm -f "$log"' EXIT HUP INT TERM

if ! "$runner" >"$log" 2>&1; then
    cat "$log"
    fail_check "run-host-tests.sh failed"
fi
cat "$log"

if grep -Fq 'AppleTpmCrb: SKIP' "$log"; then
    grep -F 'AppleTpmCrb: SKIP' "$log" >&2
    fail_check "a required check was skipped"
fi
for marker in \
    'AppleTpmCrb: parity source:' \
    'AppleTpmCrb: cross-repo source:' \
    'AppleTpmCrb: host tests passed'; do
    grep -Fq "$marker" "$log" || fail_check "output lacks: $marker"
done

echo "TPM cross-repo: PASS (host tests + m1n1 parity + Mu/Glass/m1n1 constants)"
