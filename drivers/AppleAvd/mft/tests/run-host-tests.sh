#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build and run the AppleAvd MFT C11 codec core host tests (plain + Clang ASan/UBSan).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MFT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="$(mktemp -d "${TMPDIR:-/tmp}/avd-mft-host-tests.XXXXXX")"
trap 'rm -rf "${OUT_DIR}"' EXIT

SRCS=(
    "${MFT_DIR}/AvdBitReader.c"
    "${MFT_DIR}/AvdH264Core.c"
    "${MFT_DIR}/AvdHevcCore.c"
    "${SCRIPT_DIR}/AvdMftHostTests.c"
)

CC="${CC:-clang}"
COMMON_FLAGS=(-std=c11 -O2 -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion)

echo "Building plain host test binary..."
"${CC}" "${COMMON_FLAGS[@]}" "${SRCS[@]}" -o "${OUT_DIR}/avd-mft-host-tests"
"${OUT_DIR}/avd-mft-host-tests"

echo "Building ASan + UBSan host test binary..."
"${CC}" "${COMMON_FLAGS[@]}" -g -fno-omit-frame-pointer \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    "${SRCS[@]}" -o "${OUT_DIR}/avd-mft-host-tests-san"
ASAN_OPTIONS="detect_leaks=0:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${OUT_DIR}/avd-mft-host-tests-san"

echo "AppleAvd MFT host tests (plain + ASan/UBSan): PASS"
