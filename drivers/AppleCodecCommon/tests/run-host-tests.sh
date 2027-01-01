#!/bin/sh
# SPDX-License-Identifier: MIT
# Host E2E tests for AppleCodecCommon (ADT PMGR/DART resolution + multi-gen DART).
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$here/../../.." && pwd)
cc=${CC:-clang}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/apple-codec-tests.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

# Plain optimized build
"$cc" -std=c11 -Wall -Wextra -Werror -O2 \
    -I"$repo/common/adt" \
    -I"$repo/common/dart" \
    -I"$repo/drivers/AppleCodecCommon" \
    "$here/AppleCodecTreeTests.c" \
    "$repo/drivers/AppleCodecCommon/AppleCodecTree.c" \
    "$repo/common/dart/AppleDartCommon.c" \
    -o "$tmp/tree-tests-plain"

"$tmp/tree-tests-plain"

# ASan + UBSan build
"$cc" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -g -O1 \
    -I"$repo/common/adt" \
    -I"$repo/common/dart" \
    -I"$repo/drivers/AppleCodecCommon" \
    "$here/AppleCodecTreeTests.c" \
    "$repo/drivers/AppleCodecCommon/AppleCodecTree.c" \
    "$repo/common/dart/AppleDartCommon.c" \
    -o "$tmp/tree-tests-san"

"$tmp/tree-tests-san"
