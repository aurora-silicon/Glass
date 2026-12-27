#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline E2E of the G17 compute wiring (driver 0.19.20.0), with a receipt.

drivers/AppleAgxWddm/FAILURE-MODES-g17-compute.md section N. All production C
built on the host (clang, ASan/UBSan):

1. e2e.c: the production job core (agxw_agx3_job.c + agxw_agx3_compute.c) on the
   production startup core against the job suite's firmware model, extended
   with queue 12 (integration/agx-wddm-g17-job/replay.c), the production
   refusal core and DDI journal, and the miniport's routing mirrored call for
   call. Eleven "boots" write what the miniport persists (journal.bin,
   registry.txt, record.bin) and the WSI-copy-like output (present.rgba).
2. decode-ddi-journal.py --json --registry on every boot: the compute reasons,
   REFUSAL lines, TIB lines and the persisted compute record must decode to
   what the cases recorded in expect.txt.
3. Mutants: plausible wiring mistakes in agxw_agx3_job.c; each must fail a case.

Writes --output/result.json: the sha256 of every source, binary and artifact,
every command, the case table, the decoder verdicts and the mutants.
"""
import argparse
import hashlib
import json
import os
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
JOB_REPLAY = ROOT / "integration/agx-wddm-g17-job/replay.c"
BOOT_REPLAY = ROOT / "integration/agx-wddm-g17-boot/replay.c"
FAILURE_MODES = ROOT / "drivers/AppleAgxWddm/FAILURE-MODES-g17-compute.md"
PRIVATE = Path("/path/to/aurora-silicon/j813/j813-linux/artifacts/gpu")
DEFAULT_BUNDLE = PRIVATE / "m5-25g76-graphics.bin"
DEFAULT_RGBA = PRIVATE / "m5-drm-application-triangle-20260912.rgba"
RGBA_SHA256 = "ce4e527e102b5e2f3f0585a6c045bc3eca14e5d225da0a8f3dc24b53f8c60a13"
JOB_C = CORE / "agxw_agx3_job.c"
CORE_SOURCES = [CORE / f"agxw_g17_{n}.c" for n in ("job", "boot", "graph", "render", "sksm", "bundle",
                                                    "translate", "compute", "refusal")] + \
    [CORE / "agxw_kernel_uat.c", UAT / "agx_uat.c"]
HEADERS = [CORE / f"agxw_g17_{n}.h" for n in ("job", "boot", "compute", "refusal", "sksm", "translate")]
BOOTS = ["boot-a-render-compute", "boot-b-refusals", "boot-c-gates", "boot-d-dispatch-timeout",
         "boot-e-install-timeout", "boot-f-install-timeout-polls", "boot-g-recovery", "boot-h-stale-bit12",
         # 0.19.21.0 (N6): a TDR while a compute is outstanding.
         "boot-i-tdr-dispatch", "boot-j-tdr-install", "boot-k-tdr-window"]
TDR_BOOTS = {"boot-i-tdr-dispatch": 2, "boot-j-tdr-install": 0, "boot-k-tdr-window": 2}
EXPECTED_CASES = [
    "render_generation_1", "render_then_compute_fill", "render_then_compute_wsi_copy",
    "compute_render_compute_order", "tib_journal_lines", "barrier_zero", "barrier_none", "stream_flush_only_ok",
    "refusals_after_install", "stream_92_refused", "stream_92_refused_while_render_inflight",
    "stream_link_word_refused", "stream_indirect_then_link_refused", "stream_unknown_opcode_refused",
    "stream_no_terminator_refused", "stream_indirect_refused", "stream_in_driver_range_refused",
    "stream_unreadable_refused", "profile_prior_parse_refused", "barrier_refused", "framing_size_refused",
    "type_attachments_refused", "session_continues_after_refusals", "every_refusal_journaled",
    "session_gate_generation_0", "install_registration_busy", "install_allocation_refused_then_ok",
    "compute_busy_while_render_unretired", "compute_inflight_blocks_render", "compute_timeout_device_lost",
    "compute_install_timeout_device_lost", "compute_install_timeout_without_counter",
    "compute_recovery_device_lost", "stale_bit12_does_not_retire", "tdr_during_compute_dispatch",
    "tdr_during_compute_install", "tdr_then_destroy_before_poll"]
MIN_CHECKS = 100


def decoder_reasons():
    """The decoder's own reason names (one source of truth)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("decode_ddi_journal", DECODER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.REASON


REASON = decoder_reasons()

# Plausible mistakes in the job core's compute wiring: (name, case that must fail, edits).
MUTANTS = [
    ("outer_head_not_advanced", "compute_render_compute_order",
     [("    j->outer_head = (index + 1u) % OUTER_RECORDS;\n", "")]),
    ("bit12_not_cleared", "stale_bit12_does_not_retire",
     [("    j->boot->signalled[AGXW_G17_COMPUTE_QUEUE_ID / 64u] &=\n"
       "        ~(UINT64_C(1) << (AGXW_G17_COMPUTE_QUEUE_ID % 64u));\n", "")]),
    ("stream_words_unchecked", "stream_link_word_refused",
     [("    else if ((status = stream_words(j, t.control_stream_base, t.control_stream_end, &index,\n",
       "    else if ((status = 0 * stream_words(j, t.control_stream_base, t.control_stream_end, &index,\n")]),
    ("terminator_unchecked", "stream_no_terminator_refused",
     [("        else if (bad < 0 && w[11] != CDM_TERMINATE)", "        else if (0 && w[11] != CDM_TERMINATE)")]),
    ("indirect_mode_admitted", "stream_indirect_then_link_refused",
     [("    if ((w[0] >> 27) != 0u)\n        return 0;", "    if ((w[0] >> 29) != 0u)\n        return 0;")]),
    ("graphics_gate_skipped", "compute_busy_while_render_unretired",
     [("    if (!owner_retired(j))\n        return AGXW_G17_JOB_ERR_BUSY;\n    compute_registration(j, &reg);",
       "    compute_registration(j, &reg);")]),
    ("install_budget_10s", "compute_install_timeout_device_lost",
     [("install ? AGXW_G17_JOB_COMPUTE_INSTALL_MS : AGXW_G17_JOB_COMPUTE_DISPATCH_MS",
       "install ? AGXW_G17_JOB_COMPUTE_DISPATCH_MS : AGXW_G17_JOB_COMPUTE_DISPATCH_MS")]),
    ("allocation_failure_left_in_trace", "install_allocation_refused_then_ok",
     [("    j->trace.failed_stage = saved_stage;\n    j->trace.status = saved_status;\n", "")]),
    ("dispatch_retired_on_outer_alone", "stale_bit12_does_not_retire",
     [("        if (same3(outer, j->outer_head) && done)", "        if (same3(outer, j->outer_head))")]),
    ("admission_as_einval", "stream_92_refused",
     [("        step = AGXW_G17_JOB_COMPUTE_STEP_ADMIT, result = AGXW_G17_JOB_ERR_UNSUPPORTED;",
       "        step = AGXW_G17_JOB_COMPUTE_STEP_ADMIT, result = AGXW_G17_JOB_ERR_TRANSLATE;")]),
    ("install_check_skipped", "install_registration_busy",
     [("        if ((e = agxw_g17_compute_install_check(&t, &reg)) != 0)",
       "        if ((e = 0 * agxw_g17_compute_install_check(&t, &reg)) != 0)")]),
    ("owner_wrong_usc_control", "render_then_compute_fill",
     [("    o->usc_control = JOB_HIGH + USC;", "    o->usc_control = JOB_HIGH + USC_INNER;")]),
    # N6 (F109): the compute service reads the completion on a boot the TDR
    # faulted, so a dispatch the firmware finished after the reset retires.
    ("service_compute_ignores_boot_poll", "tdr_during_compute_dispatch",
     [("    j->compute_polls++;\n    if ((status = agxw_g17_boot_poll(j->boot)) != 0)\n",
       "    j->compute_polls++;\n    if ((status = agxw_g17_boot_poll(j->boot)) != 0 && 0)\n")]),
]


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
    hashed = [HERE / "e2e.c", HERE / "run.py", HERE / "README.md", JOB_REPLAY, BOOT_REPLAY, DECODER,
              FAILURE_MODES] + CORE_SOURCES + HEADERS
    report = {"result": "incomplete",
              "scope": "offline: the production job core's compute wiring against a modelled J813 25G76 firmware "
                       "(queue 12 added), the production refusal core and journal, the miniport's routing "
                       "mirrored; not hardware qualification",
              "failure_modes": str(FAILURE_MODES.relative_to(ROOT)),
              "host": {"platform": platform.platform(), "python": sys.version.split()[0]},
              "sources": {str(p.relative_to(ROOT)): sha(p) for p in hashed},
              "inputs": {"bundle": str(bundle) if bundle else "synthetic",
                         "bundle_sha256": sha(bundle) if bundle else None,
                         "rgba": str(rgba) if bundle and rgba else "synthetic",
                         "rgba_sha256": sha(rgba) if bundle and rgba else None},
              "commands": [], "cases": [], "checks": {}, "decoder": {}, "artifacts": {}, "mutants": [],
              "failures": []}

    def run(command, name, timeout=1800, cwd=None):
        command = [str(c) for c in command]
        report["commands"].append(" ".join(command))
        with open(out / name, "w") as log:
            return subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, timeout=timeout,
                                  cwd=cwd).returncode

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
        cases = []
        for line in lines:
            if line.startswith("CASE "):
                verdict, rest = line[5:].split(" ", 1)
                name, row = rest.split(" | ", 1)
                cases.append({"case": name, "verdict": verdict, "row": row})
        report["cases"] = cases
        checks = [l for l in lines if l.startswith("PASS ") or l.startswith("FAIL ")]
        result_line = [l for l in lines if l.startswith("RESULT ")]
        report["checks"] = {"e2e": len(checks), "failed": [l for l in checks if l.startswith("FAIL ")],
                            "violations": [l for l in lines if l.startswith("VIOLATION")], "exit": rc,
                            "result": result_line[-1] if result_line else None}
        names = [c["case"] for c in cases]
        assert names == EXPECTED_CASES, f"case list differs: {names}"
        assert all(c["verdict"] == "PASS" for c in cases), \
            "cases failed: " + ", ".join(c["case"] for c in cases if c["verdict"] != "PASS")
        assert rc == 0 and len(checks) >= MIN_CHECKS and not report["checks"]["failed"] and \
            not report["checks"]["violations"], "e2e checks"

        # The WSI-copy-like dispatch's output is the rendered image.
        present = out / "boot-a-render-compute" / "present.rgba"
        expected_rgba = sha(rgba) if bundle and rgba else None
        report["present"] = {"sha256": sha(present), "bytes": present.stat().st_size,
                             "equals_linux_j813_output": sha(present) == RGBA_SHA256 if bundle and rgba else None,
                             "equals_input_rgba": sha(present) == expected_rgba if expected_rgba else None}
        if bundle and rgba:
            assert sha(present) == RGBA_SHA256, "present.rgba is not the Linux J813 triangle"

        # 2. The decoder on every boot.
        for boot in BOOTS:
            d = out / boot
            expect = dict(l.split("=", 1) for l in (d / "expect.txt").read_text().splitlines() if "=" in l)
            p = subprocess.run([sys.executable, "-I", DECODER, "--json", "--registry", d / "registry.txt",
                                d / "journal.bin"], capture_output=True)
            report["commands"].append(f"{sys.executable} -I {DECODER} --json --registry {d / 'registry.txt'} "
                                      f"{d / 'journal.bin'}")
            text = subprocess.run([sys.executable, "-I", DECODER, "--registry", d / "registry.txt",
                                   d / "journal.bin"], capture_output=True)
            (d / "journal.txt").write_bytes(text.stdout)
            assert p.returncode == 0 and text.returncode == 0, f"decoder {boot}"
            (d / "journal.json").write_bytes(p.stdout)
            decoded = json.loads(p.stdout)
            entries = decoded["entries"]
            verdict = {"entries": len(entries), "total": decoded["header"]["total"]}
            assert decoded["header"]["total"] == int(expect["journal_total"]), f"{boot}: journal total"
            for key, value in expect.items():
                if key.startswith("reason."):
                    code = int(key.split(".")[1])
                    name = REASON.get(code, str(code))
                    got = sum(1 for e in entries if e["reason"] == name)
                    verdict[name] = got
                    assert got == int(value), f"{boot}: {name} lines {got} != {value}"
            refusals = decoded.get("refusals") or {}
            verdict["refusal_count"] = refusals.get("count")
            assert refusals.get("count", 0) == int(expect["refusals"]), f"{boot}: refusal count"
            record = refusals.get("record")
            assert bool(record) == (expect["record"] == "1"), f"{boot}: record presence"
            if record:
                assert record["job_check"] == 6 and record["step_name"].startswith("compute_") and \
                    set(record["retained"]) == {"render_generation", "compute_generation", "outer_head",
                                                "queue12_owner", "reserved"}, f"{boot}: compute record labels"
                verdict["record"] = {k: record[k] for k in ("job_status_name", "translate", "step_name", "fence",
                                                            "command_bytes")}
            for e in entries:
                if e["reason"] == "REFUSAL":
                    assert e["refusal"]["step"].startswith("compute_"), f"{boot}: REFUSAL step"
                if e["reason"] == "TIB":
                    verdict.setdefault("tib", []).append(e["tib"])
                if e["reason"] in ("COMPUTE_REFUSED", "COMPUTE_NO_RENDER"):
                    assert "compute" in e, f"{boot}: compute fields"
            if boot in TDR_BOOTS:
                # N6: the STALL lines before the reset decode as a compute's; the
                # RESET/RESTART lines name 3 outstanding fences; nothing after.
                stalls = [e for e in entries if e["reason"] == "STALL"]
                assert len(stalls) == TDR_BOOTS[boot] and all(
                    e["stall"]["phase"] == "COMPUTE" and e["stall"]["stage"] == "COMPUTE_POLL" for e in stalls), \
                    f"{boot}: STALL lines {[e.get('stall') for e in stalls]}"
                resets = [e for e in entries if e["ddi"] in ("RESET", "RESTART")]
                assert [(e["ddi"], e["reason"], e["detail_text"]) for e in resets] == \
                    [("RESET", "TIMEOUT", "outstanding=3 lost=0"), ("RESTART", "TIMEOUT", "outstanding=3 lost=0")], \
                    f"{boot}: reset lines {resets}"
                after = [e for e in entries if e["seq"] > resets[-1]["seq"]]
                assert all(e["reason"] == "LOST" for e in after), f"{boot}: lines after the reset {after}"
                verdict["stalls"] = [e["detail_text"] for e in stalls]
                verdict["reset"] = [e["detail_text"] for e in resets]
            verdict["reported"] = expect.get("reported", "")
            report["decoder"][boot] = verdict
            for name in ("journal.bin", "registry.txt", "record.bin", "present.rgba", "fill.bin", "journal.json",
                         "journal.txt", "expect.txt"):
                if (d / name).exists():
                    report["artifacts"][f"{boot}/{name}"] = sha(d / name)
        tib = report["decoder"]["boot-a-render-compute"].get("tib", [])
        assert [(t["previous"], t["tib"]) for t in tib] == [(None, 0), (0, 4), (4, 0), (0, 4)], f"TIB lines {tib}"
        report["artifacts"]["cases.txt"] = sha(out / "cases.txt")
        report["artifacts"]["e2e.log"] = sha(out / "e2e.log")
        report["binaries"] = {"e2e": sha(out / "e2e")}

        # 3. Mutants.
        if not args.no_mutants:
            mutant_flags = [cc, "-std=c11", "-w", "-g", "-O1", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=undefined", "-I", CORE, "-I", UAT, "-I", KMD]
            for name, case, edits in MUTANTS:
                text = JOB_C.read_text()
                for old, new in edits:
                    assert text.count(old) == 1, f"mutant {name}: anchor not unique ({text.count(old)})"
                    text = text.replace(old, new)
                work = out / "mutants" / name
                work.mkdir(parents=True)
                (work / "agxw_agx3_job.c").write_text(text)
                sources = [work / "agxw_agx3_job.c" if p == JOB_C else p for p in CORE_SOURCES]
                built = run(mutant_flags + [HERE / "e2e.c"] + sources + ["-o", work / "e2e"],
                            f"mutant-{name}-build.log") == 0
                mrc = run([work / "e2e", work] + inputs, f"mutant-{name}.log", timeout=900) if built else None
                mlines = (out / f"mutant-{name}.log").read_text().splitlines() if built else []
                failed = [l.split(" ", 3)[2] for l in mlines if l.startswith("CASE FAIL ")]
                report["mutants"].append({"name": name, "case": case, "built": built, "exit": mrc,
                                          "failed_cases": failed,
                                          "killed": bool(built and mrc != 0 and case in failed)})
            assert all(m["killed"] for m in report["mutants"]), \
                "mutants survived: " + ", ".join(m["name"] for m in report["mutants"] if not m["killed"])
        report["result"] = "PASS"
    except (AssertionError, subprocess.TimeoutExpired, OSError, ValueError, KeyError) as e:
        report["failures"].append(str(e))
        report["result"] = "FAIL"
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(report["result"], out / "result.json")
    for f in report["failures"]:
        print("  ", f)
    return 0 if report["result"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
