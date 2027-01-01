#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the Control/DART implementation against the offline DMA endpoint model."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

REPO = Path(__file__).resolve().parents[2]
CASES = ("success", "identity", "t8152-board-any", "t8152-board-zero-reject", "t8152-board-over-reject",
         "locked", "busy-pre", "busy-after", "allocation",
         "authentication", "duplicate", "sparse-overlap", "overlap", "rom", "cycle",
         "os-stage", "cchi", "radio", "quiet-one", "quiet-one-abandon", "crash-region", "quiet-all", "unmap-busy",
         "alignment", "va-alignment", "va-4k", "pa-width", "inherited", "page-size", "rom-timeout", "ipc-timeout", "cchi-timeout",
         "dart-v24-clean", "dart-v24-unlock", "dart-v22-unlock", "dart-v21-legacy", "dart-max-streams",
         "dart-no-pending-unlock", "dart-no-lock", "dart-foreign", "dart-invalid-bitmap", "dart-foreign-last-word",
         "dart-block-error", "dart-bitmap-read-fail", "dart-status-read-fail", "dart-address-low-fail",
         "dart-address-high-fail", "dart-ack-write-fail", "dart-ack-barrier-fail", "dart-ack-read-fail",
         "dart-sticky", "dart-new-foreign", "dart-block-read-fail", "dart-diagnostic-read-fail",
         "dart-unlock-write-fail", "dart-unlock-pre-busy", "dart-unlock-post-busy", "dart-zero-streams",
         "dart-too-many-streams", "dart-old-version", "dart-new-version", "dart-inherited", "dart-protected",
         "dart-foreign-tcr", "dart-foreign-ttbr", "dart-foreign-last-tcr", "dart-stream-read-fail",
         "dart-changed-foreign", "dart-changed-sid0", "dart-pre-unlock-stream-read-fail")


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    fixture = out / "source"
    relative_files = ("drivers/AppleCentauriCommon/CentauriPlatformCore.c",
                      "drivers/AppleCentauriCommon/CentauriPlatformCore.h",
                      "tests/e2e/centauri-platform.c", "tests/e2e/centauri-platform.py",
                      "docs/j813-n1-dart-v2.md")
    for name in relative_files:
        target = fixture / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / name, target)
    core = fixture / relative_files[0]
    test = fixture / relative_files[2]
    binary = out / "platform-e2e"
    compiler = os.environ.get("CC", "clang")
    command = [compiler, "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic",
               "-fsanitize=address,undefined", "-g", "-I" + str(core.parent),
               str(core), str(test), "-o", str(binary)]
    process = subprocess.run(command, capture_output=True, text=True)
    (out / "compile.log").write_text(json.dumps(command) + "\n" + process.stdout + process.stderr)
    process.check_returncode()
    results = []
    for case in CASES:
        process = subprocess.run([str(binary), case], capture_output=True, text=True)
        log = out / (case + ".jsonl")
        log.write_text(process.stdout)
        (out / (case + ".stderr")).write_text(process.stderr)
        try:
            result = json.loads(process.stdout.splitlines()[-1])
        except (IndexError, json.JSONDecodeError):
            result = {}
        if process.returncode or process.stderr or result.get("result") != "passed" or result.get("case") != case:
            result = {"case": case, "result": "failed", "returncode": process.returncode}
        result["transcript_sha256"] = sha(log)
        result["stderr_sha256"] = sha(out / (case + ".stderr"))
        results.append(result)
    passed = all(result["result"] == "passed" for result in results)
    report = {"result": "passed" if passed else "failed", "hardware_accessed": False, "hardware_qualified": False,
              "scope": "Control/DART core and independent DMA endpoint model, ASan/UBSan",
              "source": str(fixture),
              "sources": {name: sha(fixture / name) for name in relative_files},
              "binary_sha256": sha(binary), "cases": results}
    (out / "platform-result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"{'PASS' if passed else 'FAIL'}: {len(results)} Control/DART scenarios; {out / 'platform-result.json'}")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
