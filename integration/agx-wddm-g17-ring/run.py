#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline E2E of the G17 generation ring (driver 0.19.21.0), with a receipt.

drivers/AppleAgxWddm/FAILURE-MODES-g17-compute.md section O. All production C
built on the host (clang, ASan/UBSan):

1. e2e.c: the production job core (agxw_agx3_job.c, agxw_agx3_compute.c,
   agxw_agx3_sksm.c) on the production startup core against the job suite's
   firmware model (integration/agx-wddm-g17-job/replay.c), with the miniport
   mirrored as in integration/agx-wddm-g17-compute-km (that e2e.c is
   included). Five boots, each past generation 64: 700 renders with 467
   computes and two refusals; a fault at 131; a TDR at 129; a hand-off after
   70; the 24-bit limit by a fast-forward.
2. decode-ddi-journal.py --json --registry on every boot: the persisted
   AgxwJobGenerations window (ordered by generation, the slot rule, the
   unfinished and failed records), the TIB lines against it, the refusals,
   the TDR lines.
3. Mutants: ring mistakes in agxw_agx3_job.c, agxw_agx3_sksm.c and
   agxw_agx3_compute.c, each failing its case; and the 0.19.20.0 job core
   (865ba7d), whose 64-generation cap must fail the long case.

Writes --output/result.json (the sha256 of every source, binary and
artifact, every command, the cases, the decoder verdicts and the mutants)
and prints its sha256.
"""
import argparse
import hashlib
import json
import platform
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CORE = ROOT / "drivers/AppleAgxWddm/core"
UAT = ROOT / "drivers/AppleAgxWddm/core"
KMD = ROOT / "drivers/AppleAgxWddm/core"
DECODER = ROOT / "integration/agx-wddm-g17-render-start/decode-ddi-journal.py"
KM_E2E = ROOT / "integration/agx-wddm-g17-compute-km/e2e.c"
JOB_REPLAY = ROOT / "integration/agx-wddm-g17-job/replay.c"
BOOT_REPLAY = ROOT / "integration/agx-wddm-g17-boot/replay.c"
FAILURE_MODES = ROOT / "drivers/AppleAgxWddm/FAILURE-MODES-g17-compute.md"
PRIVATE = Path("/path/to/aurora-silicon/j813/j813-linux/artifacts/gpu")
DEFAULT_BUNDLE = PRIVATE / "m5-25g76-graphics.bin"
DEFAULT_RGBA = PRIVATE / "m5-drm-application-triangle-20260912.rgba"
JOB_C, SKSM_C, COMPUTE_C = CORE / "agxw_agx3_job.c", CORE / "agxw_agx3_sksm.c", CORE / "agxw_agx3_compute.c"
CORE_SOURCES = [CORE / f"agxw_g17_{n}.c" for n in ("job", "boot", "graph", "render", "sksm", "bundle",
                                                    "translate", "compute", "refusal")] + \
    [CORE / "agxw_kernel_uat.c", UAT / "agx_uat.c"]
HEADERS = [CORE / f"agxw_g17_{n}.h" for n in ("job", "boot", "compute", "refusal", "sksm", "translate")]
BOOTS = ["boot-a-ring-long", "boot-b-ring-fault", "boot-c-ring-tdr", "boot-d-ring-handoff", "boot-e-ring-cap"]
EXPECTED_CASES = ["ring_long_mixed", "ring_fault_after_wrap", "ring_tdr_across_wrap", "ring_handoff_after_wrap",
                  "ring_generation_cap"]
MIN_CHECKS = 1500
# The 0.19.20.0 job core: the record cap refuses generation 65.
REGRESSION = ("0.19.20.0", "865ba7d", "ring_long_mixed")
REGRESSION_SHIM = """
/* run.py: the 0.19.21.0 reader, so the 0.19.20.0 core links (lookup only). */
const struct agxw_g17_job_generation *agxw_g17_job_generation_record(const struct agxw_g17_job *j,
                                                                     uint32_t generation)
{
    const struct agxw_g17_job_generation *g;
    if (j == NULL || generation == 0u)
        return NULL;
    g = &j->generations[(generation - 1u) % AGXW_G17_JOB_GENERATIONS];
    return g->generation == generation ? g : NULL;
}
"""

SUBMIT_GATE = "        j->boot->faulted || j->generation >= GENERATION_MAX || j->inflight_generation != 0u)\n"
# (name, file, case that must fail, edits): the failure modes of section O.
MUTANTS = [
    ("record_cap_kept", JOB_C, "ring_long_mixed",  # F113: the 0.19.20.0 cap left in submit
     [(SUBMIT_GATE, "        j->boot->faulted || j->generation >= GENERATION_MAX || j->inflight_generation != 0u ||\n"
                    "        j->generation_count >= AGXW_G17_JOB_GENERATIONS)\n")]),
    ("inflight_slot_from_count", JOB_C, "ring_long_mixed",  # F116
     [("    return &j->generations[generation_slot(j->inflight_generation)];\n",
       "    return &j->generations[j->generation_count - 1u];\n")]),
    ("slot_not_cleared", JOB_C, "ring_tdr_across_wrap",  # F117
     [("        j->generation_count++;\n    memset(g, 0, sizeof(*g));\n", "        j->generation_count++;\n")]),
    ("record_lookup_unchecked", JOB_C, "ring_long_mixed",  # F118: a reader trusting the slot alone
     [("    return g->generation == generation ? g : NULL;\n", "    return g;\n")]),
    ("count_not_capped", JOB_C, "ring_long_mixed",  # F124
     [("    if (j->generation_count < AGXW_G17_JOB_GENERATIONS)\n        j->generation_count++;\n",
       "    j->generation_count++;\n")]),
    ("generation_limit_removed", JOB_C, "ring_generation_cap",  # F123
     [(SUBMIT_GATE, "        j->boot->faulted || j->inflight_generation != 0u)\n")]),
    ("handoff_cap_kept", JOB_C, "ring_handoff_after_wrap",  # F127
     [("        j->generation >= GENERATION_MAX || /* 0.19.21.0: no record cap (F127) */\n",
       "        j->generation >= GENERATION_MAX || j->generation_count >= AGXW_G17_JOB_GENERATIONS ||\n")]),
    ("render_sksm_first_use_always", JOB_C, "ring_long_mixed",  # F114: slot 1 reused at generation 257
     [("            (generation < 256u &&\n", "            (1 &&\n")]),
    ("compute_sksm_first_use_always", COMPUTE_C, "ring_long_mixed",  # F114, queue 12
     [("    if (generation < 256u && !all_zero(objects->entry + prepared.offset, sizeof(prepared.bytes)))\n",
       "    if (!all_zero(objects->entry + prepared.offset, sizeof(prepared.bytes)))\n")]),
    ("pointer_head_unwrapped", SKSM_C, "ring_long_mixed",  # F114, F115: no modulo 0x500
     [("    return (1u + generation * 3u) % AGXW_G17_GRAPHICS_POINTER_COUNT;\n",
       "    return 1u + generation * 3u;\n")]),
]


def decoder_reasons():
    """The decoder's own reason names (one source of truth)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("decode_ddi_journal", DECODER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.REASON


def sha(path):
    path = Path(path)
    return hashlib.sha256(path.read_bytes()).hexdigest() if path.exists() else "absent"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--bundle", type=Path, default=DEFAULT_BUNDLE)
    parser.add_argument("--rgba", type=Path, default=DEFAULT_RGBA)
    parser.add_argument("--synthetic", action="store_true", help="ignore the private bundle and Linux output")
    parser.add_argument("--no-mutants", action="store_true")
    args = parser.parse_args()
    out = args.output.resolve()
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    cc = shutil.which("clang") or "cc"
    bundle = None if args.synthetic or not args.bundle.is_file() else args.bundle
    rgba = None if args.synthetic or not args.rgba.is_file() else args.rgba
    hashed = [HERE / "e2e.c", HERE / "run.py", HERE / "README.md", KM_E2E, JOB_REPLAY, BOOT_REPLAY, DECODER,
              FAILURE_MODES] + CORE_SOURCES + HEADERS
    report = {"result": "incomplete",
              "scope": "offline: the production job core's generation ring and the firmware rings past "
                       "generation 64 against a modelled J813 25G76 firmware, the miniport mirrored; not "
                       "hardware qualification",
              "failure_modes": str(FAILURE_MODES.relative_to(ROOT)) + " section O",
              "host": {"platform": platform.platform(), "python": sys.version.split()[0]},
              "sources": {str(p.relative_to(ROOT)): sha(p) for p in hashed},
              "inputs": {"bundle": str(bundle) if bundle else "synthetic",
                         "bundle_sha256": sha(bundle) if bundle else None,
                         "rgba": str(rgba) if bundle and rgba else "synthetic",
                         "rgba_sha256": sha(rgba) if bundle and rgba else None},
              "commands": [], "cases": [], "checks": {}, "decoder": {}, "artifacts": {}, "mutants": [],
              "regression": None, "failures": []}

    def run(command, name, timeout=1800, cwd=None):
        command = [str(c) for c in command]
        report["commands"].append(" ".join(command))
        with open(out / name, "w") as log:
            return subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, timeout=timeout,
                                  cwd=cwd).returncode

    def case_lines(path):
        cases = []
        for line in Path(path).read_text().splitlines():
            if line.startswith("CASE "):
                verdict, rest = line[5:].split(" ", 1)
                name, row = rest.split(" | ", 1)
                cases.append({"case": name, "verdict": verdict, "row": row})
        return cases

    try:
        version = subprocess.run([cc, "--version"], capture_output=True, text=True).stdout.splitlines()[0]
        report["host"]["cc"] = version
        flags = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-g", "-O1",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-fno-omit-frame-pointer",
                 "-I", CORE, "-I", UAT, "-I", KMD]
        report["flags"] = [str(f) for f in flags[1:]]
        assert run(flags + [HERE / "e2e.c"] + CORE_SOURCES + ["-o", out / "e2e"], "build-e2e.log") == 0, \
            "build e2e"
        inputs = ([bundle] if bundle else []) + ([rgba] if bundle and rgba else [])
        rc = run([out / "e2e", out] + inputs, "e2e.log")
        lines = (out / "e2e.log").read_text().splitlines()
        cases = case_lines(out / "e2e.log")
        report["cases"] = cases
        checks = [l for l in lines if l.startswith("PASS ") or l.startswith("FAIL ")]
        result_line = [l for l in lines if l.startswith("RESULT ")]
        report["checks"] = {"e2e": len(checks), "failed": [l for l in checks if l.startswith("FAIL ")],
                            "violations": [l for l in lines if l.startswith("VIOLATION")], "exit": rc,
                            "result": result_line[-1] if result_line else None,
                            "summary": [l for l in lines if l.startswith("PASS ring-")]}
        names = [c["case"] for c in cases]
        assert names == EXPECTED_CASES, f"case list differs: {names}"
        assert all(c["verdict"] == "PASS" for c in cases), \
            "cases failed: " + ", ".join(c["case"] for c in cases if c["verdict"] != "PASS")
        assert rc == 0 and len(checks) >= MIN_CHECKS and not report["checks"]["failed"] and \
            not report["checks"]["violations"], "e2e checks"

        # 2. The decoder on every boot.
        for boot in BOOTS:
            d = out / boot
            expect = dict(l.split("=", 1) for l in (d / "expect.txt").read_text().splitlines() if "=" in l)
            command = [sys.executable, "-I", DECODER, "--json", "--registry", d / "registry.txt", d / "journal.bin"]
            p = subprocess.run([str(c) for c in command], capture_output=True)
            report["commands"].append(" ".join(str(c) for c in command))
            text = subprocess.run([sys.executable, "-I", DECODER, "--registry", d / "registry.txt",
                                   d / "journal.bin"], capture_output=True)
            assert p.returncode == 0 and text.returncode == 0, f"decoder {boot}"
            (d / "journal.json").write_bytes(p.stdout)
            (d / "journal.txt").write_bytes(text.stdout)
            decoded = json.loads(p.stdout)
            entries = decoded["entries"]
            verdict = {"entries": len(entries), "total": decoded["header"]["total"]}
            assert decoded["header"]["total"] == int(expect["journal_total"]), f"{boot}: journal total"
            refusals = decoded.get("refusals") or {}
            assert refusals.get("count", 0) == int(expect["refusals"]), f"{boot}: refusal count"
            verdict["refusal_count"] = refusals.get("count")
            gw = decoded.get("generations")
            if "window" in expect:
                # F118: the window, ordered by generation, the slot rule held by every record.
                oldest, newest = (int(x) for x in expect["window"].split("-"))
                assert gw and "error" not in gw, f"{boot}: AgxwJobGenerations not decoded: {gw}"
                assert (gw["oldest"], gw["newest"], gw["slots"]) == (oldest, newest, 64), \
                    f"{boot}: window {gw['oldest']}..{gw['newest']} ({gw['slots']} slots), expected {oldest}..{newest}"
                assert gw["consistent"] and gw["wrapped"], f"{boot}: window not consistent"
                want_unfinished = [] if expect["unfinished"] == "none" else [int(x) for x in expect["unfinished"].split(",")]
                want_failed = [] if expect["failed"] == "none" else [int(x) for x in expect["failed"].split(",")]
                assert gw["unfinished"] == want_unfinished, f"{boot}: unfinished {gw['unfinished']}"
                assert [f["generation"] for f in gw["failed"]] == want_failed, f"{boot}: failed {gw['failed']}"
                # F119: every TIB line still in the window agrees with its record.
                assert all(x["match"] for x in gw.get("tib_lines", []) if x["match"] is not None), \
                    f"{boot}: TIB lines {gw.get('tib_lines')}"
                verdict["window"] = {"oldest": gw["oldest"], "newest": gw["newest"], "unfinished": gw["unfinished"],
                                     "failed": gw["failed"], "consistent": gw["consistent"],
                                     "tib_lines_in_window": sum(1 for x in gw.get("tib_lines", [])
                                                                if x["match"] is not None)}
            else:
                assert gw is None, f"{boot}: no window expected"
            tib = [e["tib"] for e in entries if e["reason"] == "TIB"]
            verdict["tib"] = [(t["generation"], t["previous"], t["tib"]) for t in tib]
            if "tib_lines" in expect:
                assert len(tib) == int(expect["tib_lines"]), f"{boot}: {len(tib)} TIB lines"
            if boot == "boot-a-ring-long":
                record = refusals.get("record") or {}
                assert record.get("generation") == 199 and record.get("mismatch_name") == "tib_blocks" and \
                    record.get("command", {}).get("tib_blocks") == 8, f"{boot}: refusal record {record}"
                verdict["refusal_record"] = {k: record.get(k) for k in ("generation", "mismatch_name", "fence")}
            if boot == "boot-c-ring-tdr":
                stalls = [e for e in entries if e["reason"] == "STALL"]
                resets = [(e["ddi"], e["detail_text"]) for e in entries if e["ddi"] in ("RESET", "RESTART")]
                assert len(stalls) == 2 and all(e["stall"]["phase"] == "DRAW" for e in stalls), f"{boot}: stalls"
                assert resets == [("RESET", "outstanding=1 lost=0"), ("RESTART", "outstanding=1 lost=0")], \
                    f"{boot}: reset lines {resets}"
                verdict["stalls"] = [e["detail_text"] for e in stalls]
                verdict["reset"] = resets
            if boot == "boot-e-ring-cap":
                assert [t["generation"] for t in tib][-2:] == [0xFFFFFD, 0xFFFFFE], f"{boot}: TIB lines {tib}"
                refused = [e for e in entries if e["reason"] == "JOB_SUBMIT_REFUSED"]
                assert len(refused) == 1 and refused[0]["status_text"] == "ERR_STATE" and \
                    refused[0]["detail_text"].startswith(f"generation={0xFFFFFF} "), f"{boot}: refusal {refused}"
            assert decoded["header"]["total"] <= 64, f"{boot}: journal ring overflowed"
            reason_names = {code: name for code, name in decoder_reasons().items()}
            for key, value in expect.items():
                if key.startswith("reason."):
                    name = reason_names.get(int(key.split(".")[1]), key)
                    got = sum(1 for e in entries if e["reason"] == name)
                    assert got == int(value), f"{boot}: {name} lines {got} != {value}"
                    verdict[name] = got
            report["decoder"][boot] = verdict
            for name in ("journal.bin", "registry.txt", "record.bin", "generations.bin", "journal.json",
                         "journal.txt", "expect.txt"):
                if (d / name).exists():
                    report["artifacts"][f"{boot}/{name}"] = sha(d / name)
        report["artifacts"]["cases.txt"] = sha(out / "cases.txt")
        report["artifacts"]["e2e.log"] = sha(out / "e2e.log")
        report["binaries"] = {"e2e": sha(out / "e2e")}

        # 3. Mutants, and the 0.19.20.0 core.
        if not args.no_mutants:
            mutant_flags = [cc, "-std=c11", "-w", "-g", "-O1", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=undefined", "-I", CORE, "-I", UAT, "-I", KMD]
            for name, target, case, edits in MUTANTS:
                text = target.read_text()
                for old, new in edits:
                    assert text.count(old) == 1, f"mutant {name}: anchor not unique ({text.count(old)})"
                    text = text.replace(old, new)
                work = out / "mutants" / name
                work.mkdir(parents=True)
                (work / target.name).write_text(text)
                sources = [work / target.name if p == target else p for p in CORE_SOURCES]
                built = run(mutant_flags + [HERE / "e2e.c"] + sources + ["-o", work / "e2e"],
                            f"mutant-{name}-build.log") == 0
                mrc = run([work / "e2e", work] + inputs, f"mutant-{name}.log", timeout=900) if built else None
                failed = [c["case"] for c in case_lines(out / f"mutant-{name}.log") if c["verdict"] == "FAIL"] \
                    if built else []
                report["mutants"].append({"name": name, "file": target.name, "case": case, "built": built,
                                          "exit": mrc, "failed_cases": failed,
                                          "killed": bool(built and mrc != 0 and case in failed)})
            assert all(m["killed"] for m in report["mutants"]), \
                "mutants survived: " + ", ".join(m["name"] for m in report["mutants"] if not m["killed"])
            label, revision, case = REGRESSION
            text = subprocess.run(["git", "show", f"{revision}:drivers/AppleAgxWddm/core/agxw_agx3_job.c"],
                                  cwd=ROOT, capture_output=True, text=True, check=True).stdout
            text += REGRESSION_SHIM
            work = out / "regression" / label
            work.mkdir(parents=True)
            (work / "agxw_agx3_job.c").write_text(text)
            sources = [work / "agxw_agx3_job.c" if p == JOB_C else p for p in CORE_SOURCES]
            built = run(mutant_flags + ["-DAGXW_G17_LEGACY_RENDER_FIRST=1", HERE / "e2e.c"] + sources + ["-o", work / "e2e"],
                        "regression-build.log") == 0
            rrc = run([work / "e2e", work] + inputs, "regression.log", timeout=900) if built else None
            rlines = (out / "regression.log").read_text().splitlines() if built else []
            failed = [c["case"] for c in case_lines(out / "regression.log") if c["verdict"] == "FAIL"]
            first = next((l for l in rlines if l.startswith("FAIL ")), None)
            report["regression"] = {"name": label, "revision": revision, "case": case, "built": built,
                                    "exit": rrc, "failed_cases": failed, "first_failure": first,
                                    "source_sha256": hashlib.sha256(text.encode()).hexdigest(),
                                    "reproduced": bool(built and rrc != 0 and case in failed and first and
                                                       "generation 65" in first)}
            assert report["regression"]["reproduced"], f"0.19.20.0 core: {report['regression']}"
        report["result"] = "PASS"
    except (AssertionError, subprocess.TimeoutExpired, OSError, ValueError, KeyError) as e:
        report["failures"].append(str(e))
        report["result"] = "FAIL"
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(report["result"], out / "result.json", "sha256", sha(out / "result.json"))
    for f in report["failures"]:
        print("  ", f)
    return 0 if report["result"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
