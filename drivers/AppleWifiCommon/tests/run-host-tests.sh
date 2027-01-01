#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-wifi-tests.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
"${CC:-clang}" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror -O2 -g \
    -fsanitize=address,undefined "$here/../WifiCountry.c" "$here/WifiCountryTests.c" \
    -o "$out/wifi-country-tests"
"$out/wifi-country-tests"
"${CC:-clang}" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror -O2 -g \
    -fsanitize=address,undefined "$here/WifiMacAdtTests.c" \
    -o "$out/wifi-mac-adt-tests"
"$out/wifi-mac-adt-tests"
