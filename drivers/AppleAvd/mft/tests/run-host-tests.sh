#!/bin/sh
# SPDX-License-Identifier: MIT
# Build and run the AppleAvd MFT C11 codec core host tests (plain + Clang ASan/UBSan).
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
MFT_DIR=$(CDPATH= cd -- "${SCRIPT_DIR}/.." && pwd)
OUT_DIR=$(mktemp -d "${TMPDIR:-/tmp}/avd-mft-host-tests.XXXXXX")
trap 'rm -rf "${OUT_DIR}"' EXIT

CC="${CC:-clang}"
SAN_CC="${SAN_CC:-clang}"
if ! command -v "${SAN_CC}" >/dev/null 2>&1; then
    SAN_CC="${CC}"
fi

COMMON_FLAGS="-std=c11 -O2 -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion"

echo "Building plain host test binary..."
# shellcheck disable=SC2086
"${CC}" ${COMMON_FLAGS} \
    "${MFT_DIR}/AvdBitReader.c" \
    "${MFT_DIR}/AvdH264Core.c" \
    "${MFT_DIR}/AvdHevcCore.c" \
    "${MFT_DIR}/AvdVp9Core.c" \
    "${MFT_DIR}/AvdAv1Core.c" \
    "${MFT_DIR}/AvdAv1Grain.c" \
    "${MFT_DIR}/AvdAv1Parse.c" \
    "${SCRIPT_DIR}/AvdMftHostTests.c" \
    -o "${OUT_DIR}/avd-mft-host-tests"
"${OUT_DIR}/avd-mft-host-tests"

echo "Building ASan + UBSan host test binary..."
# shellcheck disable=SC2086
"${SAN_CC}" ${COMMON_FLAGS} -g -fno-omit-frame-pointer \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    "${MFT_DIR}/AvdBitReader.c" \
    "${MFT_DIR}/AvdH264Core.c" \
    "${MFT_DIR}/AvdHevcCore.c" \
    "${MFT_DIR}/AvdVp9Core.c" \
    "${MFT_DIR}/AvdAv1Core.c" \
    "${MFT_DIR}/AvdAv1Grain.c" \
    "${MFT_DIR}/AvdAv1Parse.c" \
    "${SCRIPT_DIR}/AvdMftHostTests.c" \
    -o "${OUT_DIR}/avd-mft-host-tests-san"
ASAN_OPTIONS="detect_leaks=0:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${OUT_DIR}/avd-mft-host-tests-san"

echo "AppleAvd MFT host tests (plain + ASan/UBSan): PASS"
