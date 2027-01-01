#!/bin/sh
# SPDX-License-Identifier: MIT
#
# File check and colour conversion of the JPEG plug-in (wic/). With libjpeg and
# WITH_LIBJPEG=1 the colours are also compared with libjpeg's own.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-jpeg-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror \
    ${WITH_LIBJPEG:+-DWITH_LIBJPEG} "$root/tests/jpeg-pixels-test.c" "$root/wic/JpegPixels.c" "$root/AppleJpegCore.c" \
    ${WITH_LIBJPEG:+-ljpeg} -o "$out/pixels-plain"
"$out/pixels-plain"

"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    ${WITH_LIBJPEG:+-DWITH_LIBJPEG} "$root/tests/jpeg-pixels-test.c" "$root/wic/JpegPixels.c" "$root/AppleJpegCore.c" \
    ${WITH_LIBJPEG:+-ljpeg} -o "$out/pixels"
"$out/pixels"
