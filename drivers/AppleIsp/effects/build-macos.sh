#!/bin/zsh
# SPDX-License-Identifier: MIT
#
# build-macos.sh OUT: the camera plug-in AuroraCameraMft.dll and its test
# programs, all ARM64. The Windows headers of llvm-mingw have what they need.
# Compiler: aarch64-w64-mingw32-clang(++) from AURORA_LLVM_MINGW_BIN or PATH.
set -euo pipefail

effects=${0:A:h}
out=${1:?usage: build-macos.sh OUT}
bin=${AURORA_LLVM_MINGW_BIN:-}
cc=${bin:+$bin/}aarch64-w64-mingw32-clang
libs=(-lmfplat -lmfuuid -lksuser -lole32 -luuid)
cxxflags=(-O2 -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror
    -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -static -Wl,-s -Wl,--no-insert-timestamp)

command -v "$cc" >/dev/null || { print -u2 "missing compiler: $cc"; exit 2; }
mkdir -p "$out/effects"

objects=()
for part in face-find noise-filter framing desk-view camera-effects; do
    "$cc" -O2 -std=c11 -Wall -Wextra -Werror -c "$effects/$part.c" -o "$out/effects/$part.o"
    objects+=("$out/effects/$part.o")
done
"$cc++" $cxxflags -shared "$effects/AuroraCameraMft.cpp" "$effects/AuroraCameraMft.def" \
    $objects -o "$out/AuroraCameraMft.dll" $libs
for program in camera-mft-test camera-app-test; do
    "$cc++" $cxxflags "${effects:h}/tools/$program.cpp" -o "$out/$program.exe" -lmf -lmfreadwrite $libs
done
