#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the verbatim production BusRecover: which restart requests the bus grants."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

REPO = Path(__file__).resolve().parents[2]
INPUTS = (
    "drivers/AppleCentauriBus/AppleCentauriBus.c",
    "drivers/AppleCentauriCommon/Centauri.h",
    "tests/e2e/centauri-bus-recovery.c",
    "tests/e2e/centauri-bus-recovery.py",
    "drivers/AppleCentauriCommon/BUS.md",
)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def extract(source, header):
    """The whole definition and the constants it uses, never rewritten."""
    start = source.index("static VOID BusRecover(PVOID Context,")
    end = source.index("\nstatic VOID BusStandbyRegister(", start)
    limits = re.findall(r"^#define BUS_RECOVERY_[^\n]+$", source, re.M)
    reasons = re.findall(r"^#define CEN_RECOVERY_[^\n]+$", header, re.M)
    if len(limits) != 2 or len(reasons) != 5 or not source[start:end].endswith("}"):
        raise ValueError("production BusRecover boundary changed; inspect extraction")
    return "\n".join(limits + reasons) + "\n" + source[start:end] + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    fixture = out / "source"
    for name in INPUTS:
        target = fixture / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / name, target)
    production = fixture / INPUTS[0]
    extracted = fixture / "tests/e2e/bus-recover-production.inc"
    extracted.write_text(extract(production.read_text(), (fixture / INPUTS[1]).read_text()))
    binary = out / "bus-recovery-run"
    compiler = shutil.which(os.environ.get("CC", "clang"))
    if not compiler:
        raise SystemExit("clang is required")
    command = [compiler, "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
               str(fixture / "tests/e2e/centauri-bus-recovery.c"), "-o", str(binary)]
    receipt = {"schema": 1, "result": "failed", "hardware_accessed": False,
               "hardware_qualified": False, "scope": "verbatim production BusRecover; simulated registry and clock",
               "command": command, "sources": {name: sha(fixture / name) for name in INPUTS},
               "extracted_sha256": sha(extracted)}
    try:
        process = subprocess.run(command, capture_output=True, text=True, timeout=60)
        (out / "compile.log").write_text(process.stdout + process.stderr)
        receipt["compile_returncode"] = process.returncode
        process.check_returncode()
        process = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
        (out / "trace.jsonl").write_text(process.stdout)
        (out / "stderr.log").write_text(process.stderr)
        receipt["run_returncode"] = process.returncode
        events = [json.loads(line) for line in process.stdout.splitlines()]
        receipt["cases"] = [event for event in events if event.get("event") in ("pass", "fail")]
        receipt["summary"] = events[-1] if events else {}
        if process.returncode == 0 and not process.stderr and receipt["summary"].get("result") == "passed":
            receipt["result"] = "passed"
    finally:
        receipt["artifacts"] = {p.name: sha(p) for p in (out / "compile.log", binary, out / "trace.jsonl", out / "stderr.log") if p.is_file()}
        result = out / "recovery-result.json"
        result.write_text(json.dumps(receipt, indent=2) + "\n")
        print(f"{receipt['result'].upper()}: {result}")
    return 0 if receipt["result"] == "passed" else 1


if __name__ == "__main__":
    raise SystemExit(main())
