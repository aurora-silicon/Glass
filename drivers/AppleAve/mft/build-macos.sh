#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Cross-build AuroraVideoEncMft.dll (ARM64 Windows Media Foundation Hardware Encoder MFT)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
OUT_DIR="${OUT_DIR:-${REPO_ROOT}/build/apple-ave}"
mkdir -p "${OUT_DIR}"

if [[ -n "${AURORA_LLVM_MINGW_BIN:-}" ]]; then
    CXX_ARM64="${AURORA_LLVM_MINGW_BIN}/aarch64-w64-mingw32-g++"
else
    CXX_ARM64="$(command -v aarch64-w64-mingw32-g++ || true)"
fi
if [[ -z "${CXX_ARM64}" || ! -x "${CXX_ARM64}" ]]; then
    echo "ERROR: Set AURORA_LLVM_MINGW_BIN or put aarch64-w64-mingw32-g++ on PATH" >&2
    exit 1
fi

"${CXX_ARM64}" -O2 -std=c++17 -Wall -Wextra -shared \
    -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
    "${SCRIPT_DIR}/AuroraVideoEncMft.cpp" \
    "${SCRIPT_DIR}/AuroraVideoEncMft.def" \
    -o "${OUT_DIR}/AuroraVideoEncMft.dll" \
    -Wl,--enable-stdcall-fixup -Wl,--no-insert-timestamp \
    -static-libgcc -static-libstdc++ \
    -lmfplat -lmfuuid -lstrmiids -lole32 -loleaut32 -ladvapi32 -luuid

"${CXX_ARM64}" -O2 -std=c++17 -Wall -Wextra \
    -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
    "${SCRIPT_DIR}/mft-probe.cpp" \
    -o "${OUT_DIR}/mft-probe.exe" \
    -Wl,--no-insert-timestamp \
    -static-libgcc -static-libstdc++ \
    -lmfplat -lmfuuid -lole32 -luuid

"${CXX_ARM64}" -O2 -std=c++17 -Wall -Wextra \
    -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
    "${SCRIPT_DIR}/mft-client-test.cpp" \
    -o "${OUT_DIR}/mft-client-test.exe" \
    -Wl,--no-insert-timestamp \
    -static-libgcc -static-libstdc++ \
    -lmfplat -lmfuuid -lstrmiids -lole32 -loleaut32 -luuid -ldxgi

shasum -a 256 "${OUT_DIR}/AuroraVideoEncMft.dll" "${OUT_DIR}/mft-probe.exe" "${OUT_DIR}/mft-client-test.exe"
echo "Built: ${OUT_DIR}/AuroraVideoEncMft.dll"
