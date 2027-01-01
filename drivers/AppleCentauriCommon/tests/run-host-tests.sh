#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-centauri-common-tests.XXXXXXXX")
trap 'rm -rf -- "$out"' EXIT
"${CC:-clang}" -std=c17 -Wall -Wextra -Wpedantic -Werror -O2 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    "$here/../CentauriPlatformCore.c" \
    "$here/../CentauriPcieCore.c" \
    "$here/CentauriUnificationTests.c" \
    -o "$out/centauri-unification-tests"
"$out/centauri-unification-tests"
