#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the verbatim production D3 and D0 callbacks of the N1 bus."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

REPO = Path(__file__).resolve().parents[2]
BUS = "drivers/AppleCentauriBus/AppleCentauriBus.c"


def extract(source):
    """The four whole definitions, never rewritten."""
    start = source.index("static BOOLEAN BusHardwarePowerLost(BUS_CONTEXT *b) {")
    look = source[start:source.index("\n}\n", start) + 3]
    start = source.index("static VOID BusResumeRestart(WDFWORKITEM Item) {")
    end = source.index("\nNTSTATUS BusAdd(", start)
    text = source[start:end]
    if text.count("\nNTSTATUS Bus") != 2 or not text.endswith("}"):
        raise ValueError("production D3/D0 boundary changed; inspect extraction")
    return look + text + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    out = parser.parse_args().out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    (out / "bus-sleep-production.inc").write_text(extract((REPO / BUS).read_text()))
    compiler = shutil.which(os.environ.get("CC", "clang"))
    if not compiler:
        raise SystemExit("clang is required")
    binary = out / "bus-sleep-run"
    subprocess.run([compiler, "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-I" + str(out),
                    "-I" + str(REPO / "drivers/AppleCentauriCommon"),
                    str(REPO / "tests/e2e/centauri-bus-sleep.c"), "-o", str(binary)], check=True, timeout=60)
    process = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
    (out / "trace.jsonl").write_text(process.stdout)
    events = [json.loads(line) for line in process.stdout.splitlines()]
    for event in events:
        if event["event"] == "fail":
            print(f"FAIL: {event['case']}: {event['check']}")
    summary = events[-1] if events else {}
    passed = process.returncode == 0 and not process.stderr and summary.get("result") == "passed"
    print(process.stderr, end="")
    print(f"{'PASSED' if passed else 'FAILED'}: {summary.get('checks', 0)} checks, {out / 'trace.jsonl'}")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
