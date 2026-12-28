#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline E2E of the 0.19.18.0 G17 refusal evidence, with a receipt.

drivers/AppleAgxWddm/FAILURE-MODES-refusal-evidence.md. Three layers, all
production code built on the host (clang, ASan/UBSan):

1. e2e.c: the production job core on the production startup core against the
   job suite's firmware model (a real device-VM job whose generation 1
   retired), the production refusal core, and the miniport's refusal glue
   mirrored call for call. Six "boots" write what the miniport persists:
   journal.bin, registry.txt, record.bin. Five have the payload switch
   (AgxwPersistRefusedPayload) on, boot-f has it off. Every record and
   journal is scanned for the harness's pointers (no kernel pointer, K1).
2. decode-ddi-journal.py --registry on every boot: the REFUSAL lines and the
   persisted record must decode to what the cases asserted.
3. replay-refusal.py on every persisted record, from each input form (the
   replay's registry.txt, `reg query` text, a .reg export, bare hex, base64,
   the raw file): it must reproduce the record byte for byte through the
   production check, refuse a truncated one (exit 3) and one without command
   bytes (exit 4, switch off), and fail on a corrupted (exit 2) or tampered
   (exit 1) one.

Writes --output/result.json: the sha256 of every source, binary and artifact,
every command, the case table and the verdicts.
"""
import argparse
import base64
import hashlib
import json
import os
import re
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
PRIVATE_BUNDLE = Path("/path/to/aurora-silicon/j813/j813-linux/artifacts/gpu/"
                      "m5-25g76-graphics.bin")
CORE_SOURCES = [CORE / f"agxw_g17_{n}.c" for n in ("job", "boot", "graph", "render", "sksm",
                                                    "bundle", "translate", "refusal", "compute")] + \
    [CORE / "agxw_kernel_uat.c", UAT / "agx_uat.c"]
EXPECTED_CASES = ["refused_translator", "state_refusal_no_evidence", "refused_mismatch",
                  "second_refusal", "storm", "accepted_after_refusals", "accepted", "over_cap",
                  "payload_off", "open_refused", "no_kernel_pointer"]
MIN_CHECKS = 50


def sha(p):
    p = Path(p)
    return hashlib.sha256(p.read_bytes()).hexdigest() if p.exists() else "absent"


def reg_export(record):
    """A .reg export line, wrapped as regedit writes it."""
    items = [f"{b:02x}" for b in record]
    lines, line = [], '"AgxwRefusalRecord"=hex:'
    for i, item in enumerate(items):
        piece = item + ("," if i + 1 < len(items) else "")
        if len(line) + len(piece) > 78:
            lines.append(line + "\\")
            line = "  "
        line += piece
    lines.append(line)
    return "Windows Registry Editor Version 5.00\r\n\r\n[HKEY_LOCAL_MACHINE\\x]\r\n" + \
        "\r\n".join(lines) + "\r\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--synthetic", action="store_true",
                    help="use the synthetic bundle even when the private one is present")
    args = ap.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    bundle = None if args.synthetic or not PRIVATE_BUNDLE.is_file() else PRIVATE_BUNDLE
    hashed = [HERE / n for n in ("run.py", "e2e.c", "replay-refusal.c", "replay-refusal.py")] + \
        [JOB_REPLAY, BOOT_REPLAY, DECODER] + CORE_SOURCES + \
        sorted(CORE.glob("agxw_g17_*.h")) + [CORE / "agxw_kernel_uat.h"]
    report = {"result": "incomplete",
              "scope": "offline: production job/translate/refusal cores against the job suite's "
                       "firmware model, the decoder and the replay tool; the km glue is mirrored, "
                       "not linked (FAILURE-MODES-refusal-evidence.md X2)",
              "sources": {str(p.relative_to(ROOT)): sha(p) for p in hashed},
              "bundle": {"kind": "private" if bundle else "synthetic",
                         "sha256": sha(bundle) if bundle else None, "copied": False},
              "commands": [], "cases": [], "decoder": {}, "replays": [], "failures": []}

    def run(cmd, name=None, timeout=1800, stdin=None):
        cmd = [str(c) for c in cmd]
        report["commands"].append(cmd)
        p = subprocess.run(cmd, cwd=ROOT, capture_output=True, timeout=timeout, input=stdin)
        if name:
            (out / name).write_bytes(p.stdout + p.stderr)
        return p

    def fail(what):
        report["failures"].append(what)

    try:
        cc = os.environ.get("CC", "clang")
        flags = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-g",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                 "-fno-omit-frame-pointer", "-I", CORE, "-I", UAT, "-I", KMD]
        p = run(flags + [HERE / "e2e.c"] + CORE_SOURCES + ["-o", out / "e2e"], "build-e2e.log")
        assert p.returncode == 0, "build e2e"
        boots = out / "boots"
        boots.mkdir()
        p = run([out / "e2e", boots] + ([bundle] if bundle else []), "e2e.log")
        console = (out / "e2e.log").read_text()
        report["e2e_returncode"] = p.returncode
        for line in console.splitlines():
            m = re.match(r"CASE (PASS|FAIL) (\S+) \| ([^|]*)\| (.*)$", line)
            if m:
                report["cases"].append({"case": m.group(2), "verdict": m.group(1),
                                        "row": m.group(3).strip(), "expect": m.group(4).strip()})
            if line.startswith("FAIL "):
                fail(f"e2e: {line}")
        m = re.search(r"^RESULT (PASS|FAIL) (\d+)$", console, re.M)
        report["checks"] = int(m.group(2)) if m else 0
        assert p.returncode == 0 and m and m.group(1) == "PASS", "e2e failed"
        assert report["checks"] >= MIN_CHECKS, f"e2e: {report['checks']} checks < {MIN_CHECKS}"
        assert [c["case"] for c in report["cases"]] == EXPECTED_CASES and \
            all(c["verdict"] == "PASS" for c in report["cases"]), "e2e cases"

        # 2. The decoder, on every boot.
        def decode(boot, registry=None):
            reg = registry or boots / boot / "registry.txt"
            p = run([sys.executable, "-I", DECODER, "--json", "--registry", reg,
                     boots / boot / "journal.bin"])
            t = run([sys.executable, "-I", DECODER, "--registry", reg, boots / boot / "journal.bin"],
                    f"decode-{boot}.txt")
            assert p.returncode == 0 and t.returncode == 0, f"decoder {boot}"
            (out / f"decode-{boot}.json").write_bytes(p.stdout)
            return json.loads(p.stdout)

        def lines(d, reason="REFUSAL"):
            return [e for e in d["entries"] if e["reason"] == reason]

        dec = {}
        d = decode("boot-a")
        r = d["refusals"]["record"]
        ok = (d["refusals"]["count"] == 1 and not d["refusals"]["stale"] and
              r["translate"] == "ADDRESS_RANGE" and r["field_name"] == "isp_scissor_base" and
              r["value"] == 0x2000000000 and r["range_size"] == 8 and r["sha256_verified"] is True and
              r["site_name"] == "JOB_SUBMIT" and r["generation"] == 1 and
              [x["refusal"]["persisted"] for x in lines(d)] == [1] and
              lines(d)[0]["refusal"]["field_name"] == "isp_scissor_base" and
              lines(d, "JOB_SUBMIT_REFUSED")[0]["seq"] + 1 == lines(d)[0]["seq"])
        dec["boot-a"] = ok
        d = decode("boot-b")
        r = d["refusals"]["record"]
        rl = lines(d)
        # 5b271c9: a width change is a target rebuild now; 0.47.12.0 admits
        # 2x/4x MSAA at sample_size_B == 8, so boot-b's first refusal is the
        # tib_blocks cap of a single-sample 16 B/sample command (tib_blocks == 8).
        ok = (d["refusals"]["count"] == 42 and r["mismatch_name"] == "tib_blocks" and
              r["retained"]["tib_blocks"] == 0 and r["command"]["tib_blocks"] == 8 and
              r["field"] is None and r["translate"] == "OK" and len(rl) == 10 and
              rl[0]["refusal"]["mismatch"] == "tib_blocks" and rl[0]["refusal"]["retained"] == 0 and
              rl[0]["refusal"]["command"] == 8 and rl[1]["refusal"]["field_name"] == "sampler_heap" and
              [x["refusal"]["boot_count"] for x in rl] == [1, 2, 3, 4, 5, 6, 7, 8, 15, 15] and
              len(lines(d, "JOB_SUBMIT_REFUSED")) == 42)
        dec["boot-b"] = ok
        d = decode("boot-c")
        dec["boot-c"] = d["refusals"] == {"count": 0} and not lines(d)
        d = decode("boot-d")
        r = d["refusals"]["record"]
        dec["boot-d"] = (r["truncated"] and r["sha256_verified"] is None and r["command_bytes"] == 4104 and
                         r["captured_bytes"] == 4096 and r["field"] == 4095 and
                         lines(d)[0]["refusal"]["truncated"] == 1 and
                         lines(d)[0]["refusal"]["field_saturated"])
        d = decode("boot-e")
        r = d["refusals"]["record"]
        d = decode("boot-f")
        r = d["refusals"]["record"]
        dec["boot-f"] = (not r["payload_persisted"] and r["captured_bytes"] == 0 and
                         r["command_bytes"] == 456 and r["bytes_hex"] == "" and
                         r["sha256_verified"] is None and r["field_name"] == "isp_scissor_base" and
                         "refused_payload=on" not in d["entries"][0]["detail_text"] and
                         d["entries"][0]["ddi"] == "START")
        dec["start_line_switch_on"] = all(
            "refused_payload=on" in decode(b)["entries"][0]["detail_text"]
            for b in ("boot-a", "boot-b", "boot-c", "boot-d"))
        d = decode("boot-e")
        r = d["refusals"]["record"]
        dec["boot-e"] = (r["payload_persisted"] and r["site_name"] == "JOB_OPEN" and r["field_name"] == "prior_vdm" and
                         r["value"] == 3 and r["translate"] == "PRIOR_REFUSED" and
                         lines(d)[0]["ddi"] == "JOB_OPEN" and
                         lines(d, "JOB_OPEN_FAILED")[0]["seq"] + 1 == lines(d)[0]["seq"])
        # P5: a record beside a zero count is an earlier boot's.
        stale = out / "stale-registry.txt"
        stale.write_text((boots / "boot-a/registry.txt").read_text().split("\n")[0] +
                         "\nAgxwG17RefusalCount=d:00000000\n")
        d = decode("boot-c", stale)
        dec["stale"] = d["refusals"]["stale"] is True and d["refusals"]["record"]["field"] == 0x30
        # D1: a corrupted record is reported; the journal still decodes.
        bad = bytearray((boots / "boot-a/record.bin").read_bytes())
        bad[0] ^= 0xFF
        corrupt_reg = out / "corrupt-registry.txt"
        corrupt_reg.write_text("AgxwRefusalRecord=b:" + bad.hex() + "\n")
        d = decode("boot-a", corrupt_reg)
        dec["corrupt_record"] = "record_error" in d["refusals"] and len(d["entries"]) == 4
        report["decoder"] = dec
        for name, ok in dec.items():
            if not ok:
                fail(f"decoder: {name}")

        # 3. The replay tool, from every input form.
        work = out / "replay-work"
        forms = out / "replay-inputs"
        forms.mkdir()
        rec_a = (boots / "boot-a/record.bin").read_bytes()
        rec_b = (boots / "boot-b/record.bin").read_bytes()
        rec_e = (boots / "boot-e/record.bin").read_bytes()
        (forms / "boot-a.reg-query.txt").write_text(
            "\r\nHKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Class\\{x}\\0000\r\n"
            f"    AgxwRefusalRecord    REG_BINARY    {rec_a.hex().upper()}\r\n\r\n")
        (forms / "boot-a.reg").write_bytes(reg_export(rec_a).encode("utf-16"))
        (forms / "boot-b.hex").write_text(rec_b.hex() + "\n")
        (forms / "boot-e.b64").write_text(base64.b64encode(rec_e).decode() + "\n")
        corrupt = bytearray(rec_a)
        corrupt[0x110 + 8 + 0x31] ^= 0x01  # a payload byte: the SHA-256 no longer matches
        (forms / "boot-a.corrupt.bin").write_bytes(bytes(corrupt))
        tamper = bytearray(rec_b)
        tamper[0x50:0x54] = (0x94).to_bytes(4, "little")  # field: width_px, not the comparison
        (forms / "boot-b.tamper-field.bin").write_bytes(bytes(tamper))
        tamper2 = bytearray(rec_a)
        tamper2[0x44:0x48] = (14).to_bytes(4, "little")  # translate_status: ALIGNMENT, not RANGE
        (forms / "boot-a.tamper-status.bin").write_bytes(bytes(tamper2))
        plan = [("boot-a", boots / "boot-a/registry.txt", [], 0),
                ("boot-a", forms / "boot-a.reg-query.txt", [], 0),
                ("boot-a", forms / "boot-a.reg", [], 0),
                ("boot-a", boots / "boot-a/record.bin", [], 0),
                ("boot-b", forms / "boot-b.hex", [], 0),
                ("boot-b", boots / "boot-b/registry.txt", [], 0),
                ("boot-d", boots / "boot-d/record.bin", [], 3),
                ("boot-e", forms / "boot-e.b64", ["--base64"], 0),
                ("boot-e", boots / "boot-e/registry.txt", [], 0),
                ("boot-f", boots / "boot-f/registry.txt", [], 4),
                ("corrupt", forms / "boot-a.corrupt.bin", [], 2),
                ("tamper_field", forms / "boot-b.tamper-field.bin", [], 1),
                ("tamper_status", forms / "boot-a.tamper-status.bin", [], 1)]
        for i, (label, path, extra, want) in enumerate(plan):
            p = run([sys.executable, "-I", HERE / "replay-refusal.py", "--work", work] + extra +
                    [path], f"replay-{i:02d}-{label}.log")
            try:
                res = json.loads(p.stdout.decode().strip().splitlines()[-1])
            except (ValueError, IndexError):
                res = {"result": "no_output"}
            entry = {"input": str(path.relative_to(out)), "label": label, "want_exit": want,
                     "exit": p.returncode, "result": res.get("result"),
                     "record_sha256": res.get("record_sha256"),
                     "translate_status": res.get("translate_status"), "field": res.get("field"),
                     "mismatch": res.get("mismatch"), "covers_calls": res.get("covers_calls"),
                     "oracle_calls": res.get("oracle_calls")}
            if label.startswith("boot-") and want == 0:
                entry["matches_persisted"] = res.get("record_sha256") == sha(
                    boots / label / "record.bin")
            entry["ok"] = p.returncode == want and entry.get("matches_persisted", True)
            report["replays"].append(entry)
            if not entry["ok"]:
                fail(f"replay {label} {path.name}: exit {p.returncode}, want {want}")
        tools = sorted(work.glob("replay-refusal-*"))
        report["binaries"] = {"e2e": sha(out / "e2e"),
                              **{t.name: sha(t) for t in tools if t.suffix != ".dSYM"}}
        report["artifacts"] = {str(f.relative_to(out)): sha(f)
                               for f in sorted(boots.rglob("*")) if f.is_file()}
        report["result"] = "passed" if not report["failures"] else "failed"
    except Exception as error:  # noqa: BLE001 - recorded in the receipt
        report["error"] = f"{type(error).__name__}: {error}"
        report["result"] = "failed"
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({"result": report["result"], "checks": report.get("checks"),
                      "cases": [f"{c['case']}={c['verdict']}" for c in report["cases"]],
                      "decoder": report["decoder"],
                      "replays": [f"{r['label']}:{r['exit']}" for r in report["replays"]],
                      "failures": report["failures"][:10], "error": report.get("error"),
                      "receipt": str(out / "result.json"),
                      "receipt_sha256": sha(out / "result.json")}))
    return 0 if report["result"] == "passed" else 1


if __name__ == "__main__":
    sys.exit(main())
