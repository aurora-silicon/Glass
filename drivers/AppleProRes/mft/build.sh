#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Cross-build AuroraProResDec.dll and its test (ARM64) with llvm-mingw.
# Usage: AURORA_LLVM_MINGW_BIN=/path/to/llvm-mingw/bin build.sh OUT_DIR
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out=${1:?usage: build.sh OUT_DIR}
bin=${AURORA_LLVM_MINGW_BIN:+$AURORA_LLVM_MINGW_BIN/}aarch64-w64-mingw32
flags=(-O2 -Wall -Wextra -Werror -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DUNICODE -D_UNICODE)
mkdir -p "$out/obj"
for c in "$here/../AppleProResClient.c" "$here/../AppleProResCore.c" "$here/ProResMedia.c"; do
    "$bin-clang" -std=c11 "${flags[@]}" -c "$c" -o "$out/obj/$(basename "${c%.c}").o"
done
libraries=(-static -lmfplat -lmfuuid -lole32 -luuid -ladvapi32 -luser32)
"$bin-clang++" -std=c++17 "${flags[@]}" -shared "$here/AuroraProResDec.cpp" "$here/AuroraProResDec.def" "$out"/obj/*.o \
    -o "$out/AuroraProResDec.dll" "${libraries[@]}"
if [[ -f $here/mft-decode-test.cpp ]]; then
    "$bin-clang++" -std=c++17 "${flags[@]}" "$here/mft-decode-test.cpp" -o "$out/mft-decode-test.exe" \
        -municode -static -lmfplat -lmfreadwrite -lmfuuid -lole32 -lpropsys -luuid
fi
