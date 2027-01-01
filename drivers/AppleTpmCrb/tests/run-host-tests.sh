#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-tpm-crb-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/AppleTpmCrbCore.c" "$root/tests/AppleTpmCrbCoreTests.c" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" tpm-crb-core

if command -v clang >/dev/null 2>&1; then
    build_and_run clang tpm-crb-core-sanitize -fsanitize=address,undefined
fi

python=${PYTHON:-python3}
have_python=0
if command -v "$python" >/dev/null 2>&1; then
    have_python=1
    "$python" -B "$root/tests/test_tpm_host.py"
else
    echo "AppleTpmCrb: SKIP python host transport tests (no $python)"
fi

# Cross-check the C core and the host transport against the m1n1 side. The
# source is explicit: set M1N1_TPM_SOURCE to <m1n1>/src/hv_tpm.c; otherwise
# the sibling checkout at ../../../m1n1 is used when it is present. The file
# read, its git HEAD and branch are printed. An explicit M1N1_TPM_SOURCE
# that is missing or unreadable is an error. With M1N1_TPM_SOURCE unset and
# no sibling checkout (standalone CI checkout of this repository) the parity
# check is skipped and the host tests still pass.
# The source must carry INTF_ID bit 17 (m1n1 PR #76); m1n1 j873 has bit 16
# until that PR lands.
m1n1_hv_tpm=
if [ -n "${M1N1_TPM_SOURCE:-}" ]; then
    m1n1_hv_tpm=$M1N1_TPM_SOURCE
    if [ ! -r "$m1n1_hv_tpm" ]; then
        echo "AppleTpmCrb: ERROR: M1N1_TPM_SOURCE is set but not readable: $m1n1_hv_tpm" >&2
        echo "AppleTpmCrb: point M1N1_TPM_SOURCE to <m1n1>/src/hv_tpm.c (checkout with m1n1 PR #76, INTF_ID bit 17)" >&2
        exit 1
    fi
else
    sibling=$root/../../../m1n1/src/hv_tpm.c
    if [ -r "$sibling" ]; then
        m1n1_hv_tpm=$sibling
    else
        echo "AppleTpmCrb: SKIP m1n1 hv_tpm.c parity check (M1N1_TPM_SOURCE unset and no sibling m1n1 checkout at $sibling)"
    fi
fi
if [ -n "$m1n1_hv_tpm" ]; then
    echo "AppleTpmCrb: parity source: $m1n1_hv_tpm"
    m1n1_dir=$(CDPATH= cd -- "$(dirname -- "$m1n1_hv_tpm")/.." 2>/dev/null && pwd) || m1n1_dir=
    if [ -n "$m1n1_dir" ] && command -v git >/dev/null 2>&1 \
            && git -C "$m1n1_dir" rev-parse --git-dir >/dev/null 2>&1; then
        m1n1_branch=$(git -C "$m1n1_dir" symbolic-ref -q --short HEAD || echo detached)
        echo "AppleTpmCrb: parity source git HEAD $(git -C "$m1n1_dir" rev-parse HEAD) branch $m1n1_branch"
    else
        echo "AppleTpmCrb: parity source is not inside a git worktree (no HEAD or branch to report)"
    fi
    if [ "$have_python" -eq 1 ]; then
        "$python" -B "$root/tests/check_hv_tpm_parity.py" "$m1n1_hv_tpm"
    else
        echo "AppleTpmCrb: SKIP m1n1 hv_tpm.c parity check (no $python)"
    fi
fi

# Cross-check Mu's AuraTpmCrbAcpi.h, a copy of the Glass header in a separate
# repository and build, and m1n1's /chosen/aura,tpm-base handoff. Set MU_ROOT
# to the Mu checkout; otherwise the sibling checkout at ../../../mu is used
# when it is present. An explicit MU_ROOT without the header is an error;
# MU_ROOT unset with no sibling checkout skips the check.
mu_tpm_header=
if [ -n "${MU_ROOT:-}" ]; then
    mu_tpm_header=$MU_ROOT/Silicon/Apple/AppleSiliconPkg/Include/IndustryStandard/AuraTpmCrbAcpi.h
    if [ ! -r "$mu_tpm_header" ]; then
        echo "AppleTpmCrb: ERROR: MU_ROOT is set but the Mu TPM header is not readable: $mu_tpm_header" >&2
        echo "AppleTpmCrb: point MU_ROOT at a Mu checkout containing Silicon/Apple/AppleSiliconPkg/Include/IndustryStandard/AuraTpmCrbAcpi.h" >&2
        exit 1
    fi
else
    mu_sibling=$root/../../../mu/Silicon/Apple/AppleSiliconPkg/Include/IndustryStandard/AuraTpmCrbAcpi.h
    if [ -r "$mu_sibling" ]; then
        mu_tpm_header=$mu_sibling
    else
        echo "AppleTpmCrb: SKIP Mu TPM constants check (MU_ROOT unset and no sibling Mu checkout at $mu_sibling)"
    fi
fi
if [ -n "$mu_tpm_header" ]; then
    echo "AppleTpmCrb: cross-repo source: $mu_tpm_header"
    if [ "$have_python" -eq 1 ]; then
        if [ -n "$m1n1_hv_tpm" ]; then
            "$python" -B "$root/tests/check_tpm_constants.py" "$mu_tpm_header" "$m1n1_hv_tpm"
        else
            "$python" -B "$root/tests/check_tpm_constants.py" "$mu_tpm_header"
        fi
    else
        echo "AppleTpmCrb: SKIP Mu TPM constants check (no $python)"
    fi
fi

echo "AppleTpmCrb: host tests passed"
