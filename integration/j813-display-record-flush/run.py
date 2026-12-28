#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""J813 owner record writes (AppleDisplayDirectSessionPlatform.c): which writes flush the key.

Harness entry H-U3 of the 0.20.3.0 design (A0). j813-unified-power stubs ZwFlushKey and takes only two SP
functions (AppleDisplayDirectOwnerActive, AppleDisplayDirectOwnerSetPanelPower), so no workflow reached the record
writes. This one extracts, from SP's text and never rewritten:
- J813sWriteRecord, J813sWriteRecords, J813sClampUs, the macros J813S_RECORD_PERIOD_US and J813S_OWNER_ARM;
- the service thread's record block (J813sServiceThread: from the line with the Dirty exchange through
  "LastRecord = Now;"), closed by one brace and wrapped as record_service_pass();
- each other caller's record-write call expression, from its own function: J813sCaptureCrashlog,
  AppleDisplayDirectSessionGateRun, AppleDisplayDirectOwnerStart, AppleDisplayDirectOwnerCollect,
  AppleDisplayDirectOwnerBurst, AppleDisplayDirectOwnerStop.
It compiles them with e2e.c (a counting registry model) by the host clang, with ASan and UBSan, and runs it.

usage: run.py --out O [--tree T] [--mutants]
Writes O/record-flush.inc, O/build.log, O/console.log and O/result.json (sha256 of every input, the commands, the
cases, the failures, the mutants). Exits non-zero unless every case passed (and, with --mutants, every mutant was
killed). Offline: compiles and runs a host binary; touches nothing outside O.
"""
import argparse
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SP_REL = "common/display/AppleDisplayDirectSessionPlatform.c"
CORE_REL = "common/display/AppleDisplayDirectSessionCore.h"
CC = Path("/opt/homebrew/opt/llvm/bin/clang")

# The callers whose record-write call is extracted: (wrapper, the function that holds it, the call's name,
# the wrapper's parameters, which are the names the call expression uses there).
CALLERS = (
    ("record_call_crashlog", "J813sCaptureCrashlog", "J813sWriteRecord",
     "PDEVICE_OBJECT Pdo, const UCHAR *Record, SIZE_T RecordSize"),
    ("record_call_gate", "AppleDisplayDirectSessionGateRun", "J813sWriteRecords", "PDIRECT_SESSION_RUN Run"),
    ("record_call_start", "AppleDisplayDirectOwnerStart", "J813sWriteRecords", "PDIRECT_SESSION_RUN Run"),
    ("record_call_collect", "AppleDisplayDirectOwnerCollect", "J813sWriteRecord", "PDIRECT_SESSION_RUN Run"),
    ("record_call_burst", "AppleDisplayDirectOwnerBurst", "J813sWriteRecord", "PDIRECT_SESSION_RUN Run"),
    ("record_call_stop", "AppleDisplayDirectOwnerStop", "J813sWriteRecords", "PDIRECT_SESSION_RUN Run, SIZE_T Size"),
)

# Mutants (--mutants): one exact edit of SP's text before extraction. Killed only when it BUILDS, every witness
# line in must_fail is printed and none is printed by the unmutated run, its cases fail, and every other case keeps
# its verdict and failure lines (the 0.20.3.0 kill rule, as in the paging workflow).
MUTANTS = (
    # H-U3 (A0), the harness entry shown able to fail: the owner record no longer written.
    {"name": "h-u3-owner-write-gone",
     "what": "J813sWriteRecords no longer writes AppleDisplayDirectOwnerV1",
     "old": "    if (J813S_OWNER_ARM(Run->Arm))\n        (VOID)J813sWriteRecord(Run->Pdo, L\"AppleDisplayDirectOwnerV1\",",
     "new": "    if (0)\n        (VOID)J813sWriteRecord(Run->Pdo, L\"AppleDisplayDirectOwnerV1\",",
     "cases": ["record_harness_reach", "c3_periodic", "c3_dirty", "c3_stop", "c3_other_callers"],
     "must_fail": ["FAIL record_harness_reach: a dirty pass writes the session record once and the owner record "
                   "once"]},
    # U3 (design A4).
    {"name": "m3-flush-always",
     "what": "J813sWriteRecord ignores Flush: every write flushed, the period-only one too",
     "old": "    if (NT_SUCCESS(Status) && Flush)\n        Status = ZwFlushKey(Key);\n",
     "new": "    if (NT_SUCCESS(Status) && (Flush || 1))\n        Status = ZwFlushKey(Key);\n",
     "cases": ["c3_periodic"],
     "must_fail": ["FAIL c3_periodic: a period-only write: ZwFlushKey x0"]},
    {"name": "m3-flush-never",
     "what": "J813sWriteRecord never flushes",
     "old": "    if (NT_SUCCESS(Status) && Flush)\n        Status = ZwFlushKey(Key);\n",
     "new": "    if (NT_SUCCESS(Status) && Flush && 0)\n        Status = ZwFlushKey(Key);\n",
     "cases": ["c3_dirty", "c3_stop", "c3_other_callers"],
     "must_fail": ["FAIL c3_dirty: a dirty write: ZwFlushKey x2",
                   "FAIL c3_stop: the stop write: ZwFlushKey x2"]},
    {"name": "m3-collect-unflushed",
     "what": "the collect escape (AppleDisplayDirectOwnerCollect) passes FALSE",
     "old": "                Run->BurstRecord, sizeof(Run->BurstRecord), TRUE)))",
     "new": "                Run->BurstRecord, sizeof(Run->BurstRecord), FALSE)))",
     "cases": ["c3_other_callers"],
     "must_fail": ["FAIL c3_other_callers: the collect escape's write: ZwFlushKey x1"]},
)


def sha(p):
    p = Path(p)
    return hashlib.sha256(p.read_bytes()).hexdigest() if p.exists() else "absent"


def fn(text, name):
    """The definition of `name`: starts at column 0, '{' before any ';' (as j813-unified-power's run.py)."""
    for m in re.finditer(r"(?m)^(?:static )?[A-Za-z_][^\n;#(]*\b" + name + r"\(", text):
        brace, semi = text.find("{", m.end()), text.find(";", m.end())
        if brace != -1 and (semi == -1 or brace < semi):
            return text[m.start():text.index("\n}\n", m.start()) + 3]
    raise AssertionError("no definition of " + name)


def mac(text, name):
    """A #define with its continuation lines."""
    m = re.search(r"(?m)^#define " + name + r"\b(?:.*\\\n)*.*$", text)
    assert m, name
    return m.group(0)


def call_expr(body, call):
    """The one call `call(...)` in body (not a longer name), with balanced parentheses."""
    starts = [m.start() for m in re.finditer(r"(?<![A-Za-z0-9_])" + call + r"\(", body)]
    assert len(starts) == 1, "%s: %d calls" % (call, len(starts))
    i, depth = starts[0] + len(call), 0
    for j in range(i, len(body)):
        depth += {"(": 1, ")": -1}.get(body[j], 0)
        if depth == 0:
            return body[starts[0]:j + 1]
    raise AssertionError("unbalanced " + call)


def record_block(thread):
    """J813sServiceThread's record block: the Dirty exchange's line through "LastRecord = Now;"."""
    lines = thread.split("\n")
    first = [i for i, l in enumerate(lines) if "InterlockedExchange(&Run->Dirty, 0)" in l]
    last = [i for i, l in enumerate(lines) if l.strip() == "LastRecord = Now;"]
    assert len(first) == 1 and len(last) == 1 and first[0] < last[0], (first, last)
    block = "\n".join(lines[first[0]:last[0] + 1])
    assert "J813sWriteRecords(Run, Size" in block
    assert block.count("{") - block.count("}") == 1, "the block is expected to end inside the if (Write) brace"
    return block + "\n        }\n"


def extract(sp, core):
    parts = ["/* Extracted by run.py from %s and %s. Do not edit. */" % (SP_REL, CORE_REL)]
    parts += [mac(core, n) for n in ("ASI_DIRECT_GATE_ARM_G", "ASI_DIRECT_GATE_ARM_H", "ASI_DIRECT_GATE_ARM_I")]
    parts += [mac(sp, "J813S_OWNER_ARM"), mac(sp, "J813S_RECORD_PERIOD_US")]
    parts += [fn(sp, n) for n in ("J813sClampUs", "J813sWriteRecord", "J813sWriteRecords")]
    parts += ["static BOOLEAN record_service_pass(PDIRECT_SESSION_RUN Run, uint64_t Now, uint64_t *LastRecordInOut)\n{\n"
              "    uint64_t LastRecord = *LastRecordInOut, Wrote = 0;\n"
              "    uint32_t PriorServiceUs = 0, PriorRecordUs = 0;\n"
              "    SIZE_T Size = 0;\n"
              "    BOOLEAN Write = FALSE, Dirty = FALSE;\n"
              + record_block(fn(sp, "J813sServiceThread")) +
              "    (void)Wrote, (void)PriorServiceUs, (void)PriorRecordUs, (void)Dirty;\n"
              "    *LastRecordInOut = LastRecord;\n"
              "    return Write;\n}\n"]
    for wrapper, holder, call, params in CALLERS:
        parts += ["static NTSTATUS %s(%s)\n{\n    return %s;\n}\n" % (wrapper, params, call_expr(fn(sp, holder), call))]
    return "\n\n".join(parts) + "\n"


def build_and_run(sp_text, core_text, out, report):
    out.mkdir(parents=True, exist_ok=False)
    (out / "record-flush.inc").write_text(extract(sp_text, core_text))
    exe = out / "e2e"
    cmd = [str(CC), "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-fsanitize=address,undefined", "-g",
           "-I" + str(out), str(HERE / "e2e.c"), "-o", str(exe)]
    report["commands"].append(cmd)
    b = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    (out / "build.log").write_text(b.stdout + b.stderr)
    if b.returncode != 0:
        return None
    report["commands"].append([str(exe)])
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=600)
    console = r.stdout + r.stderr
    (out / "console.log").write_text(console)
    cases = []
    for line in console.splitlines():
        m = re.match(r"CASE (PASS|FAIL) (\S+) \| (.*)$", line)
        if m:
            cases.append({"case": m.group(2), "verdict": m.group(1), "row": m.group(3).strip()})
    m = re.search(r"checks=(\d+) failures=(\d+)", console)
    return {"returncode": r.returncode, "cases": cases, "checks": int(m.group(1)) if m else 0,
            "failures": [l for l in console.splitlines() if l.startswith("FAIL ")],
            "passed": r.returncode == 0 and "RESULT PASS" in console}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--tree", type=Path, default=ROOT)
    ap.add_argument("--mutants", action="store_true", help="also build and run MUTANTS and judge each")
    args = ap.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    tree = args.tree.resolve()
    sp, core = tree / SP_REL, tree / CORE_REL
    report = {"result": "incomplete", "tree": str(tree), "commands": [],
              "scope": "offline: SP's record writes extracted and run on a host model; no kernel, no registry",
              "inputs": {str(p): sha(p) for p in (sp, core, HERE / "e2e.c", HERE / "run.py", HERE / "README.md",
                                                  CC.resolve())},
              "tools": {"clang": subprocess.run([str(CC), "--version"], capture_output=True,
                                                text=True).stdout.splitlines()[0]}}
    try:
        sp_text, core_text = sp.read_text(), core.read_text()
        base = build_and_run(sp_text, core_text, out / "base", report)
        if base is None:
            raise RuntimeError("build failed; see base/build.log")
        report.update(cases=base["cases"], checks=base["checks"], failures=base["failures"],
                      returncode=base["returncode"])
        ok = base["passed"] and len(base["cases"]) >= 1 and all(c["verdict"] == "PASS" for c in base["cases"])
        if args.mutants:
            base_cases = {c["case"]: c["verdict"] for c in base["cases"]}
            report["mutants"] = []
            for m in MUTANTS:
                rec = {k: m[k] for k in ("name", "what", "old", "new", "cases", "must_fail")}
                rec["occurrences"] = sp_text.count(m["old"])
                if rec["occurrences"] != 1:
                    rec.update(built=False, killed=False, error="the edit does not apply exactly once")
                    report["mutants"].append(rec)
                    continue
                r = build_and_run(sp_text.replace(m["old"], m["new"]), core_text, out / ("mutant-" + m["name"]),
                                  report)
                rec["built"] = r is not None
                if r is None:
                    rec.update(killed=False, error="not built")
                    report["mutants"].append(rec)
                    continue
                cases = {c["case"]: c["verdict"] for c in r["cases"]}
                mine = lambda f: any(f.startswith("FAIL %s:" % c) for c in m["cases"])  # noqa: E731
                rec["cases_changed"] = sorted(c for c in set(cases) | set(base_cases)
                                              if cases.get(c) != base_cases.get(c))
                rec["failing_checks"] = [f for f in r["failures"] if mine(f)]
                rec["must_fail_missing"] = [f for f in m["must_fail"] if f not in r["failures"]]
                rec["must_fail_in_base"] = [f for f in m["must_fail"] if f in base["failures"]]
                others = [c for c in set(cases) | set(base_cases) if c not in m["cases"]]
                rec["other_cases_unchanged"] = (
                    all(cases.get(c) == base_cases.get(c) for c in others) and
                    sorted(f for f in r["failures"] if not mine(f)) ==
                    sorted(f for f in base["failures"] if not mine(f)))
                rec["killed"] = (not rec["must_fail_missing"] and not rec["must_fail_in_base"] and
                                 all(cases.get(c) == "FAIL" for c in m["cases"]) and rec["other_cases_unchanged"])
                report["mutants"].append(rec)
            report["mutants_killed"] = all(r["killed"] for r in report["mutants"])
            ok = ok and report["mutants_killed"]
        report["result"] = "PASS" if ok else "FAIL"
        report["outputs"] = {n: sha(out / "base" / n) for n in ("record-flush.inc", "console.log", "e2e")}
    except Exception as e:  # noqa: BLE001 - recorded in the receipt
        report["result"] = "FAIL"
        report["error"] = str(e)
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({"result": report["result"], "cases": len(report.get("cases", [])),
                      "checks": report.get("checks"), "error": report.get("error"),
                      "failed_cases": [c["case"] for c in report.get("cases", []) if c["verdict"] != "PASS"],
                      "failures": report.get("failures", [])[:20]} |
                     ({"mutants": [{k: r.get(k) for k in ("name", "built", "killed", "cases_changed",
                                                         "must_fail_missing", "must_fail_in_base")}
                                   for r in report["mutants"]]} if "mutants" in report else {})))
    return 0 if report["result"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
