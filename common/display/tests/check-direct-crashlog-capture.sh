#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Failure model items 80-86 against boot 109's real DCP crashlog bytes.
#
#   check-direct-crashlog-capture.sh CAPTURE [OUT_DIR]
#   J813_CRASHLOG_CAPTURE=CAPTURE check-direct-crashlog-capture.sh [OUT_DIR]
#
# CAPTURE is the 0x20000-byte region the hypervisor read after the boot-109
# crash (n1-109-host-crashlog/out-01/crashlog-copy1.bin). It is evidence and
# is never copied into the repository. A missing file or a different SHA-256
# FAILS this check; it never skips.
#
# It then runs the AppleDisplay host suite with J813_CRASHLOG_CAPTURE set, so
# the J813 session harness walks the real container with the driver's own
# parse and record code, builds every corrupt case of items 80-84 in memory
# from those bytes, and the decoder must agree with each record and with the
# raw region. OUT_DIR (default: a new directory under $TMPDIR) keeps the
# records, their expectations, the decoder's text and JSON for the real bytes,
# and SUMMARY.txt: the repeatable artifact.

set -eu

expected=a882b058ab62643ccb40d15bdadd234edc7457b4fa1f347dd51e9ffa863547fc
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
decoder=$root/../../tools/decode-apple-display-direct-crashlog.py

capture=${1:-${J813_CRASHLOG_CAPTURE:-}}
[ -n "$capture" ] || {
    echo "FAIL: no capture given (argument or J813_CRASHLOG_CAPTURE)" >&2
    exit 1
}
[ -f "$capture" ] || {
    echo "FAIL: capture missing: $capture" >&2
    exit 1
}
actual=$(shasum -a 256 "$capture" | cut -d' ' -f1)
[ "$actual" = "$expected" ] || {
    echo "FAIL: capture sha256 $actual, expected $expected" >&2
    exit 1
}
capture=$(CDPATH= cd -- "$(dirname -- "$capture")" && pwd)/$(basename -- "$capture")

out=${2:-}
if [ -z "$out" ]; then
    out=$(mktemp -d "${TMPDIR:-/tmp}/j813-crashlog-capture.XXXXXX")
fi
mkdir -p "$out/replay"

J813_CRASHLOG_CAPTURE=$capture J813_SESSION_REPLAY_DIR=$out/replay \
    sh "$root/tests/run-host-tests.sh" >"$out/host-tests.log" 2>&1 || {
    tail -20 "$out/host-tests.log" >&2
    echo "FAIL: host suite (log: $out/host-tests.log)" >&2
    exit 1
}
grep -q 'boot-109 capture (sha256 a882b058...) walked' "$out/host-tests.log" || {
    echo "FAIL: the boot-109 cases did not run" >&2
    exit 1
}
grep -q 'crashlog-b109-raw.expect.json' "$out/host-tests.log" || {
    echo "FAIL: the raw region was not decoded" >&2
    exit 1
}
python3 -I "$decoder" "$capture" --text >"$out/b109-decoded.txt"
python3 -I "$decoder" "$capture" >"$out/b109-decoded.json"
python3 -I "$decoder" "$out/replay/j813-crashlog-b109-real.crashlog.bin" \
    --text >"$out/b109-record-decoded.txt"

records=$(ls "$out/replay"/j813-crashlog-*.crashlog.bin | wc -l | tr -d ' ')
matched=$(grep -c 'crashlog.bin: matches' "$out/host-tests.log" || true)
{
    echo "capture $capture"
    echo "capture sha256 $actual"
    echo "crashlog records $records; decoder matches $matched"
    echo "raw region: decoder matches j813-crashlog-b109-raw.expect.json"
    (cd "$out/replay" && shasum -a 256 j813-crashlog-*.crashlog.bin)
} >"$out/SUMMARY.txt"
cat "$out/SUMMARY.txt"
echo "PASS: artifact in $out"
