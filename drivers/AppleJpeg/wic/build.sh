#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Cross-build AuroraJpegWic.dll, wic-decode-test.exe, and wic-bench.exe (ARM64) with llvm-mingw.
# Usage: AURORA_LLVM_MINGW_BIN=/path/to/llvm-mingw/bin build.sh [OUT_DIR]
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out=${1:-${OUT_DIR:?usage: build.sh OUT_DIR}}
bin=${AURORA_LLVM_MINGW_BIN:+$AURORA_LLVM_MINGW_BIN/}aarch64-w64-mingw32
if ! command -v "$bin-clang++" >/dev/null 2>&1; then
    echo "ERROR: Set AURORA_LLVM_MINGW_BIN or put aarch64-w64-mingw32-clang++ on PATH" >&2
    exit 1
fi
flags=(-O3 -Wall -Wextra -Werror -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DUNICODE -D_UNICODE)
ldflags=(-Wl,--no-insert-timestamp)
mkdir -p "$out/obj"
for c in "$here/../AppleJpegClient.c" "$here/../AppleJpegCore.c" "$here/JpegPixels.c"; do
    "$bin-clang" -std=c11 "${flags[@]}" -c "$c" -o "$out/obj/$(basename "${c%.c}").o"
done
libraries=(-static -lole32 -luuid -ladvapi32 -luser32 -lwindowscodecs)
"$bin-clang++" -std=c++17 "${flags[@]}" -shared "$here/AuroraJpegWic.cpp" "$here/AuroraJpegWic.def" "$out"/obj/*.o \
    -o "$out/AuroraJpegWic.dll" "${ldflags[@]}" "${libraries[@]}"
"$bin-clang++" -std=c++17 "${flags[@]}" "$here/wic-decode-test.cpp" -o "$out/wic-decode-test.exe" \
    "$out/obj/AppleJpegClient.o" "$out/obj/AppleJpegCore.o" -municode "${ldflags[@]}" "${libraries[@]}"
"$bin-clang++" -std=c++17 "${flags[@]}" "$here/wic-bench.cpp" -o "$out/wic-bench.exe" \
    "$out/obj/AppleJpegClient.o" "$out/obj/AppleJpegCore.o" "$out/obj/JpegPixels.o" -municode "${ldflags[@]}" "${libraries[@]}"
