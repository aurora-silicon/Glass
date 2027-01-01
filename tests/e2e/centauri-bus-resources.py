#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Replay verbatim production BusPrepare at its PnP/firmware admission boundary."""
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
    "drivers/AppleCentauriCommon/CentauriPcieCore.h",
    "drivers/AppleCentauriCommon/CentauriPlatformCore.h",
    "tests/e2e/centauri-bus-resources.c",
    "tests/e2e/centauri-bus-resources.py",
    "docs/j813-n1-resource-admission.md",
)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def extract(source):
    """Keep the whole definition, never rewrite the gate into a test model."""
    start = source.index("NTSTATUS BusPrepare(WDFDEVICE Device,")
    end = source.index("\nNTSTATUS BusRelease(", start)
    definition = source[start:end]
    constants = []
    for name in ("Sizes",):
        matches = re.findall(r"^static const [^\n]+\b" + name + r"\[\]=[^\n]+$", source, re.M)
        if len(matches) != 1:
            raise ValueError("production resource constant is ambiguous: " + name)
        constants.extend(matches)
    if not definition.endswith("}") or definition.count("NTSTATUS BusPrepare(") != 1:
        raise ValueError("production BusPrepare boundary changed; inspect extraction")
    return "\n".join(constants) + "\n" + definition + "\n"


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
    extracted = fixture / "tests/e2e/bus-prepare-production.inc"
    extracted.write_text(extract(production.read_text()))
    binary = out / "bus-resource-replay"
    compiler = shutil.which(os.environ.get("CC", "clang"))
    if not compiler:
        raise SystemExit("clang is required")
    command = [compiler, "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
               str(fixture / "tests/e2e/centauri-bus-resources.c"), "-o", str(binary)]
    receipt = {"schema": 1, "result": "failed", "hardware_accessed": False,
               "hardware_qualified": False, "scope": "verbatim production BusPrepare; simulated PnP and unavailable firmware",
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
        result = out / "resource-result.json"
        result.write_text(json.dumps(receipt, indent=2) + "\n")
        print(f"{receipt['result'].upper()}: {result}")
    return 0 if receipt["result"] == "passed" else 1


if __name__ == "__main__":
    raise SystemExit(main())
