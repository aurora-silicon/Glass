#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-dpaudio-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run_admac() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I"$root/../../common/dcp" "$@" "$root/AppleDpAdmacCore.c" "$root/tests/AppleDpAdmacCoreTests.c" \
        -o "$out/$name"
    "$out/$name"
}

build_and_run_sio_dart() {
    compiler=$1
    name=$2
    shift 2

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -I"$root" -I"$root/../../common/adt" -I"$root/../../common/dart" "$@" \
        "$root/../../common/dart/AppleDartCommon.c" \
        "$root/AppleDpSioDartCore.c" \
        "$root/tests/AppleDpSioDartCoreTests.c" \
        -o "$out/$name"
    "$out/$name"
}

build_and_run_admac "${CC:-cc}" dpadmac
build_and_run_sio_dart "${CC:-cc}" dpsiodart
if command -v clang >/dev/null 2>&1; then
    build_and_run_admac clang dpadmac-sanitize -fsanitize=address,undefined
    build_and_run_sio_dart clang dpsiodart-sanitize -fsanitize=address,undefined
fi

python3 - "$root" <<'PY'
import pathlib, re, sys

root = pathlib.Path(sys.argv[1])
sio = (root / "AppleDpSio.c").read_text()

# P1-4: AppleDpSio.c must dispatch DART operations via AppleDpSioDartCore + common/dart,
# never hardcoding T8110 offsets or calling legacy MmMapIoSpace(.
forbidden = [
    (r"\bDART_T8110_TLB_OP\b", "hardcoded T8110 TLB_OP offset in AppleDpSio.c"),
    (r"\bDART_T8110_TCR\b", "hardcoded T8110 TCR offset in AppleDpSio.c"),
    (r"\bDART_T8110_TTBR\b", "hardcoded T8110 TTBR offset in AppleDpSio.c"),
    (r"\bDART_T8110_STREAM_ENABLE\b", "hardcoded T8110 STREAM_ENABLE offset in AppleDpSio.c"),
    (r"\bDART_T8110_STREAM_DISABLE\b", "hardcoded T8110 STREAM_DISABLE offset in AppleDpSio.c"),
    (r"\bDART_T8110_ERROR\b", "hardcoded T8110 ERROR offset in AppleDpSio.c"),
    (r"\bMmMapIoSpace\s*\(", "forbidden MmMapIoSpace( call in AppleDpSio.c"),
]
for pat, msg in forbidden:
    if re.search(pat, sio):
        raise SystemExit(f"FAIL: {msg}")

required = [
    "dp_sio_dart_discover_from_adt",
    "dp_sio_dart_init",
    "dp_sio_dart_map_range",
    "dp_sio_dart_install",
    "dp_sio_dart_flush",
    "dp_sio_dart_read_error",
    "dp_sio_dart_destroy",
]
for sym in required:
    if sym not in sio:
        raise SystemExit(f"FAIL: AppleDpSio.c missing {sym}")

print("AppleDpAudio: multi-gen SIO DART dispatch contract verified (P1-4)")
PY
