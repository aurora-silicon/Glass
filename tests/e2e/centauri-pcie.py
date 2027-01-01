#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Retain an offline PCIe reset/drain E2E binary, source snapshot and traces.

The same J813 model also builds the shipped dfeede0 core. That core must fail
the observed PORT+0x804 case and leave PERST asserted, as it did on hardware,
and must fail to start with the endpoint already silent, as in N1-09. A clone
without that commit runs everything else and says so in the result.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
REPO = Path(__file__).resolve().parents[2]
CASES = ("success", "identity", "cap-loop", "gpio", "phy", "link", "io", "pending",
         "bar-high-mask", "window-readback", "msi-readback", "bar-readback",
         "hw-observed", "advisory-stuck", "ltssm", "pad-readback",
         "endpoint-lost", "buses-cleared", "held-reset", "owner-reset", "owner-error", "owner-live", "endpoint-dead",
         "relink-ok", "relink-fail", "relink-unsupported",
         "irq", "irq-no-address", "irq-no-map", "irq-no-enable", "irq-io",
         "power", "power-no-substates", "power-no-ltr", "power-scale", "power-no-clock",
         "power-absent", "power-no-l1", "power-latency", "power-loop", "power-readback",
         "power-io", "power-stuck")
LEGACY_COMMIT = "dfeede0"
LEGACY_EXPECT = {"success": lambda r: r["cycle"] == 0 and r["down"] == 0,
                 "hw-observed": lambda r: r["cycle"] != 0 and r["down"] == 1 and r["clamped"] == 1,
                 # N1-09: the shipped core cannot start when the endpoint is already silent.
                 "endpoint-lost": lambda r: r["cycle"] != 0 and r["down"] == 0}
CORE = ("drivers/AppleCentauriCommon/CentauriPcieCore.c", "drivers/AppleCentauriCommon/CentauriPcieCore.h")
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
def compile_harness(out, name, source, core_dir):
    binary = out / name
    command = [os.environ.get("CC", "clang"), "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic",
               "-fsanitize=address,undefined", "-g", "-I" + str(core_dir), "-I" + str(source / "tests/e2e"),
               str(core_dir / "CentauriPcieCore.c"), str(source / "tests/e2e/centauri-pcie.c"), "-o", str(binary)]
    process = subprocess.run(command, capture_output=True, text=True)
    (out / (name + "-compile.log")).write_text(json.dumps(command) + "\n" + process.stdout + process.stderr)
    process.check_returncode()
    return binary
def run(binary, case, out, prefix=""):
    process = subprocess.run([str(binary), case], capture_output=True, text=True)
    trace = out / (prefix + case + ".jsonl")
    trace.write_text(process.stdout)
    (out / (prefix + case + ".stderr")).write_text(process.stderr)
    process.check_returncode()
    if process.stderr:
        raise RuntimeError(process.stderr)
    result = json.loads(process.stdout.splitlines()[-1])
    if result.get("case") != case:
        raise RuntimeError("invalid result for " + case)
    result["trace_sha256"] = sha(trace)
    return result
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    out = parser.parse_args().out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    files = CORE + ("tests/e2e/centauri-pcie.c", "tests/e2e/centauri-pcie-model.h", "tests/e2e/centauri-pcie.py")
    source = out / "source"
    for name in files:
        target = source / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / name, target)
    legacy = out / "legacy" / LEGACY_COMMIT
    have_legacy = not subprocess.run(["git", "-C", str(REPO), "cat-file", "-e", LEGACY_COMMIT + "^{commit}"],
                                     capture_output=True).returncode
    binary = compile_harness(out, "pcie-e2e", source, source / "drivers/AppleCentauriCommon")
    results = []
    for case in CASES:
        result = run(binary, case, out)
        if result.get("result") != "passed":
            raise RuntimeError("invalid result for " + case)
        results.append(result)
    controls = []
    control = {"commit": LEGACY_COMMIT, "result": "not run: this clone does not have the commit"}
    if have_legacy:
        legacy.mkdir(parents=True)
        for name in CORE:
            blob = subprocess.run(["git", "-C", str(REPO), "show", f"{LEGACY_COMMIT}:{name}"],
                                  capture_output=True, check=True).stdout
            (legacy / Path(name).name).write_bytes(blob)
        legacy_binary = compile_harness(out, "pcie-e2e-legacy", source, legacy)
        control = {"commit": LEGACY_COMMIT, "result": "passed",
                   "sources": {p.name: sha(p) for p in sorted(legacy.iterdir())},
                   "binary_sha256": sha(legacy_binary), "cases": controls}
    for case, expect in LEGACY_EXPECT.items() if have_legacy else ():
        result = run(legacy_binary, case, out, "legacy-")
        if result.get("result") != "legacy" or not expect(result):
            raise RuntimeError(f"legacy {LEGACY_COMMIT} core did not behave as on hardware for {case}: {result}")
        controls.append(result)
    report = {"result": "passed", "hardware_accessed": False, "hardware_qualified": False,
              "scope": "PCIe reset/drain engine with J813 endpoint/link model; WDF not executed",
              "source": str(source), "sources": {name: sha(source / name) for name in files},
              "binary_sha256": sha(binary), "cases": results,
              "legacy_negative_control": control}
    (out / "pcie-result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"PASS: {len(results)} PCIe scenarios; {LEGACY_COMMIT} core "
          f"{'reproduces the J813 drain failure' if have_legacy else control['result']}; {out / 'pcie-result.json'}")
if __name__ == "__main__":
    main()
