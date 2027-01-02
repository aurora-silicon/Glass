#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Cross-build AuroraVideoDecMft.dll (ARM64 Windows Media Foundation Hardware
# Decoder MFT) and mft-decode-test.exe (live Windows ARM64 E2E test).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
OUT_DIR="${OUT_DIR:-${REPO_ROOT}/build/apple-avd}"
mkdir -p "${OUT_DIR}"

if [[ -n "${AURORA_LLVM_MINGW_BIN:-}" ]]; then
    CC_ARM64="${AURORA_LLVM_MINGW_BIN}/aarch64-w64-mingw32-gcc"
    CXX_ARM64="${AURORA_LLVM_MINGW_BIN}/aarch64-w64-mingw32-g++"
else
    CC_ARM64="$(command -v aarch64-w64-mingw32-gcc || true)"
    CXX_ARM64="$(command -v aarch64-w64-mingw32-g++ || true)"
fi
if [[ -z "${CC_ARM64}" || ! -x "${CC_ARM64}" || -z "${CXX_ARM64}" || ! -x "${CXX_ARM64}" ]]; then
    echo "ERROR: Set AURORA_LLVM_MINGW_BIN or put aarch64-w64-mingw32-{gcc,g++} on PATH" >&2
    exit 1
fi

OBJ_DIR="$(mktemp -d "${TMPDIR:-/tmp}/avd-mft-obj.XXXXXX")"
trap 'rm -rf "${OBJ_DIR}"' EXIT

C_FLAGS=(-O2 -std=c11 -Wall -Wextra -Werror -Wshadow -mguard=cf -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00)

"${CC_ARM64}" "${C_FLAGS[@]}" -c "${SCRIPT_DIR}/AvdBitReader.c" -o "${OBJ_DIR}/AvdBitReader.o"
"${CC_ARM64}" "${C_FLAGS[@]}" -c "${SCRIPT_DIR}/AvdH264Core.c"  -o "${OBJ_DIR}/AvdH264Core.o"
"${CC_ARM64}" "${C_FLAGS[@]}" -c "${SCRIPT_DIR}/AvdHevcCore.c"  -o "${OBJ_DIR}/AvdHevcCore.o"
"${CC_ARM64}" "${C_FLAGS[@]}" -c "${SCRIPT_DIR}/AvdVp9Core.c"   -o "${OBJ_DIR}/AvdVp9Core.o"
"${CC_ARM64}" "${C_FLAGS[@]}" -c "${SCRIPT_DIR}/AvdAv1Core.c"   -o "${OBJ_DIR}/AvdAv1Core.o"
"${CC_ARM64}" "${C_FLAGS[@]}" -c "${SCRIPT_DIR}/AvdAv1Grain.c"  -o "${OBJ_DIR}/AvdAv1Grain.o"
"${CC_ARM64}" "${C_FLAGS[@]}" -c "${SCRIPT_DIR}/AvdAv1Parse.c"  -o "${OBJ_DIR}/AvdAv1Parse.o"

"${CXX_ARM64}" -O2 -std=c++17 -Wall -Wextra -Werror -Wno-unused-function -mguard=cf -shared \
    -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
    "${SCRIPT_DIR}/AuroraVideoDecMft.cpp" \
    "${OBJ_DIR}/AvdBitReader.o" \
    "${OBJ_DIR}/AvdH264Core.o" \
    "${OBJ_DIR}/AvdHevcCore.o" \
    "${OBJ_DIR}/AvdVp9Core.o" \
    "${OBJ_DIR}/AvdAv1Core.o" \
    "${OBJ_DIR}/AvdAv1Grain.o" \
    "${OBJ_DIR}/AvdAv1Parse.o" \
    "${SCRIPT_DIR}/AuroraVideoDecMft.def" \
    -o "${OUT_DIR}/AuroraVideoDecMft.dll" \
    -Wl,--enable-stdcall-fixup -Wl,--no-insert-timestamp \
    -Wl,--dynamicbase -Wl,--high-entropy-va -Wl,--nxcompat \
    -static-libgcc -static-libstdc++ \
    -lmfplat -lmfuuid -ld3d11 -ldxgi -lole32 -loleaut32 -ladvapi32 -luuid

"${CXX_ARM64}" -O2 -std=c++17 -Wall -Wextra -Werror -mguard=cf \
    -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
    "${SCRIPT_DIR}/mft-decode-test.cpp" \
    -o "${OUT_DIR}/mft-decode-test.exe" \
    -Wl,--no-insert-timestamp \
    -Wl,--dynamicbase -Wl,--high-entropy-va -Wl,--nxcompat \
    -static-libgcc -static-libstdc++ \
    -lmfplat -lmfuuid -ld3d11 -ldxgi -lole32 -loleaut32 -luuid

shasum -a 256 "${OUT_DIR}/AuroraVideoDecMft.dll" "${OUT_DIR}/mft-decode-test.exe"
echo "Built: ${OUT_DIR}/AuroraVideoDecMft.dll"
