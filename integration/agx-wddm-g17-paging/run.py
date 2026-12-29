#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""J813 G17 paging E2E: the production BuildPagingBuffer under QEMU TCG.

Builds the whole AppleAgxWddm miniport (the source list of
drivers/AppleAgxWddm/build-macos.sh, compiled with the same clang-cl target
and WDK headers) except km/AppleAgxWddmUnifiedGpu.c (the firmware session, replaced
by replay.c's hardware-free session), links it with kstubs.c (the kernel
services) and replay.c (the cases), and runs the ARM64 image bare-metal in
qemu-system-aarch64 (TCG, no hardware, no network).

--tree selects the driver sources (default: this checkout). The baseline
replay uses an exported older tree:
    git archive aa53e1c drivers | tar -x -C /tmp/aa53e1c
    run.py --tree /tmp/aa53e1c --baseline --output build/agx-wddm-g17-paging-aa53e1c

Writes, in --output: console.log (every case line), journal.bin and
journal.txt/json (decode-ddi-journal.py), registry.txt (every value the
driver persisted), replay.exe / replay.bin, build.log and result.json (the
receipt: sha256 of every source, header, binary and output; the cases).
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MIN_CASES = {True: 2, False: 40}


def sha(p):
    p = Path(p)
    return hashlib.sha256(p.read_bytes()).hexdigest() if p.exists() else "absent"


def driver_sources(tree):
    text = (tree / "drivers/AppleAgxWddm/build-macos.sh").read_text()
    block = re.search(r"\nsources=\((.*?)\n\)", text, re.S).group(1)
    out = []
    for s in re.findall(r'"([^"]+)"', block):
        s = s.replace("$driver_dir", str(tree / "drivers/AppleAgxWddm"))
        s = s.replace("$project_dir", str(tree))
        if not s.endswith("/AppleAgxWddmUnifiedGpu.c"):
            out.append(Path(s))
    return out


# The trap self-tests: (REPLAY_TRAP_SELFTEST value, console kind, the call reached first).
TRAP_SELFTESTS = ((1, "KERNEL", "ZwDeleteValueKey"), (2, "DRIVER", "AgxwKmdWaitRecord"))

# Mutants (--mutants). The machinery is 486bfc5's (harness part only; C1.14's mutants are S1's and are not here).
# Each is one exact edit, applied to a COPY of the tree's drivers/ (never to the tree itself), built and run whole.
# Kill rule (0.20.3.0 design): a mutant counts as killed only when it BUILDS and its witness case prints the FAIL
# line of its witness check. Stricter here, as in 486bfc5: every line in must_fail is printed, each case in "cases"
# fails, and every other case keeps its verdict and its failure lines. A mutant that does not build is "not built".
MUTANTS = (
    # H-U2 (A0), the harness entry shown able to fail: the undersized-buffer count removed from QueryAdapterInfo.
    {"name": "h-u2-undersized-uncounted",
     "what": "AgxwQueryAdapterInfo no longer counts undersized_output_buffers (AppleAgxWddmCaps.c, after the switch)",
     "file": "drivers/AppleAgxWddm/km/AppleAgxWddmCaps.c",
     "old": "        Adapter->Probe.undersized_output_buffers++;\n",
     "new": "",
     "cases": ["qai_harness_reach"],
     "must_fail": ["FAIL qai_harness_reach: a 2-byte NUMPOWERCOMPONENTS answer counts undersized_output_buffers once"]},
    # U2b (design A1).
    {"name": "m2b-always",
     "what": "the first-occurrence test removed: every adapter query journalled and flushed again",
     "file": "drivers/AppleAgxWddm/km/AppleAgxWddmCaps.c",
     "old": "        if (firstPair) {\n            AgxwG17RenderJournal(",
     "new": "        if (TRUE) {\n            AgxwG17RenderJournal(",
     "cases": ["c2b_storm", "c2b_header_fresh"],
     "must_fail": ["FAIL c2b_storm: journal ZwFlushKey over the 60 s storm <= 2 (the two first pairs, each once)"]},
    {"name": "m2b-one-mask",
     "what": "success and failure share one mask: a success after a failure of the same type is not new",
     "file": "drivers/AppleAgxWddm/km/AppleAgxWddmUnifiedRender.c",
     "old": "        first = (st->QaiSucceeded & bit) == 0u;\n",
     "new": "        first = ((st->QaiSucceeded | st->QaiFailed) & bit) == 0u;\n",
     "cases": ["c2b_new_pair"],
     "must_fail": ["FAIL c2b_new_pair: the new pair (26, OK) after (26, BUFFER_TOO_SMALL): exactly one journal "
                   "write with one ZwFlushKey"]},
    {"name": "m2b-no-flush-call",
     "what": "a repeated pair also skips AgxwG17RenderFlushJournal (the flush call moved inside the first-pair branch)",
     "file": "drivers/AppleAgxWddm/km/AppleAgxWddmCaps.c",
     "old": "            AgxwG17RenderJournalUrgent(Adapter);\n        }\n",
     "new": "            AgxwG17RenderJournalUrgent(Adapter);\n            AgxwG17RenderFlushJournal(Adapter);\n        }\n"
            "        if (0)\n",
     "cases": ["c2b_header_fresh"],
     "must_fail": ["FAIL c2b_header_fresh: within one second of model time the persisted journal holds the context "
                   "create"]},
    # U2c (design A2).
    {"name": "m2c-success-reason",
     "what": "the latch written with AGXW_DIAG_PERSIST_SUCCESS (persisted only at FULL)",
     "file": "drivers/AppleAgxWddm/km/AppleAgxWddmCaps.c",
     "old": "        AgxwWriteProbeResult(Adapter, &Adapter->Probe,\n                             AGXW_DIAG_PERSIST_LIFECYCLE);\n",
     "new": "        AgxwWriteProbeResult(Adapter, &Adapter->Probe,\n                             AGXW_DIAG_PERSIST_SUCCESS);\n",
     "cases": ["c2c_latch", "c2c_levels"],
     "must_fail": ["FAIL c2c_levels: at OFF the first query of a new type writes the probe record once (the latch)"]},
    {"name": "m2c-every-query",
     "what": "the latch writes on every query",
     "file": "drivers/AppleAgxWddm/km/AppleAgxWddmCaps.c",
     "old": "    if (Adapter->Probe.qai_types_requested != requested) {\n",
     "new": "    if (1) {\n",
     "cases": ["qai_harness_reach", "c2b_storm", "c2c_latch", "c2c_failure_bound"],
     "must_fail": ["FAIL c2b_storm: probe writes over the 60 s storm <= 3 (the latch's bits only)"]},
    {"name": "m2c-unbounded-failure",
     "what": "the once-a-second bound on a failing query's probe write removed",
     "file": "drivers/AppleAgxWddm/km/AppleAgxWddmUnifiedRender.c",
     "old": "    if (!FirstPair && last != 0u && now - last < 10000000u)\n        return FALSE;\n",
     "new": "    if (0)\n        return FALSE;\n",
     "cases": ["c2c_failure_bound"],
     "must_fail": ["FAIL c2c_failure_bound: 100 failing queries over 10 s write the probe record <= 11 times"]},
    # U2a (design A3).
    {"name": "m2a-sizeof",
     "what": "the released size test: the whole 56-byte wire struct required",
     "file": "drivers/AppleAgxWddm/km/AppleAgxWddmCaps.c",
     "old": "    if (Query->OutputDataSize <\n"
            "        FIELD_OFFSET(struct agxw_adapter_perfdata_wire, PowerStateOverride) +\n"
            "            sizeof(data->PowerStateOverride)) {\n",
     "new": "    if (Query->OutputDataSize < sizeof(*data)) {\n",
     "cases": ["c2b_storm", "c2a_53_bytes"],
     "must_fail": ["FAIL c2a_53_bytes: type 25 at 53 bytes: STATUS_SUCCESS"]},
    {"name": "m2a-zero-sizeof",
     "what": "sizeof(*data) bytes zeroed instead of OutputDataSize: 56 bytes into dxgkrnl's 53",
     "file": "drivers/AppleAgxWddm/km/AppleAgxWddmCaps.c",
     "old": "    data = (struct agxw_adapter_perfdata_wire *)Query->pOutputData;\n"
            "    RtlZeroMemory(data, Query->OutputDataSize);\n",
     "new": "    data = (struct agxw_adapter_perfdata_wire *)Query->pOutputData;\n"
            "    RtlZeroMemory(data, sizeof(*data));\n",
     "cases": ["c2a_53_bytes"],
     "must_fail": ["FAIL c2a_53_bytes: the canary past 53 bytes intact"]},
    # Batch-1 review fix (part 36, S1): the atomic bit-set, pinned by source.
    {"name": "mfix-plain-or",
     "what": "agxw_probe_note_query's atomic fetch-or replaced by the plain |= (core/agxw_startmode.c)",
     "file": "drivers/AppleAgxWddm/core/agxw_startmode.c",
     "old": "    (void)__atomic_fetch_or(&result->qai_types_requested, bit, __ATOMIC_SEQ_CST);\n",
     "new": "    result->qai_types_requested |= bit;\n",
     "cases": ["c2c_atomic_note_query"],
     "must_fail": ["FAIL c2c_atomic_note_query: the type bit is set by one atomic fetch-or on qai_types_requested"]},
)


def note_query_pin(tree):
    """Batch-1 review fix (part 36, S1), a SOURCE PIN, not a replay case: the replay runs one CPU, so two
    racing QueryAdapterInfo calls cannot be staged. agxw_probe_note_query must set the type bit with one
    atomic fetch-or (a plain |= can drop a racing query's bit, and the U2c latch hangs on that mask), and its
    unused int return is removed (the latch compares the masks, AppleAgxWddmCaps.c)."""
    name = "c2c_atomic_note_query"
    src = (tree / "drivers/AppleAgxWddm/core/agxw_startmode.c").read_text()
    hdr = (tree / "drivers/AppleAgxWddm/core/agxw_startmode.h").read_text()
    m = re.search(r"\n(\w+) agxw_probe_note_query\(struct agxw_probe_result \*result,[^)]*\)\n\{\n(.*?)\n\}\n",
                  src, re.S)
    body = m.group(2) if m else ""
    checks = [
        ("agxw_probe_note_query is found in agxw_startmode.c", m is not None),
        ("the type bit is set by one atomic fetch-or on qai_types_requested",
         body.count("__atomic_fetch_or(&result->qai_types_requested, bit, __ATOMIC_SEQ_CST)") == 1),
        ("no plain read-modify-write of qai_types_requested in agxw_probe_note_query",
         re.search(r"qai_types_requested\s*(\|=|=[^=])", body) is None and
         "(result->qai_types_requested & bit)" not in body),
        ("agxw_probe_note_query returns void in agxw_startmode.c and agxw_startmode.h",
         m is not None and m.group(1) == "void" and
         re.search(r"\nvoid agxw_probe_note_query\(struct agxw_probe_result \*result,", hdr) is not None),
    ]
    failures = ["FAIL %s: %s" % (name, text) for text, ok in checks if not ok]
    case = {"case": name, "verdict": "FAIL" if failures else "PASS", "row": "source pin",
            "detail": "%d of %d source checks hold" % (len(checks) - len(failures), len(checks))}
    return case, failures


def run_mutant(m, tree, out, workspace, base_cases, base_failures):
    """Copy tree/drivers, apply the edit, run this workflow on the copy, judge it against the unmutated run."""
    mdir = out / ("mutant-" + m["name"])
    rec = {k: m[k] for k in ("name", "what", "file", "old", "new", "cases", "must_fail")}
    mtree = mdir / "tree"
    shutil.copytree(tree / "drivers", mtree / "drivers", symlinks=True)
    target = mtree / m["file"]
    text = target.read_text()
    rec["occurrences"] = text.count(m["old"])
    if rec["occurrences"] != 1:
        rec.update(built=False, killed=False, error="the edit does not apply exactly once")
        return rec
    target.write_text(text.replace(m["old"], m["new"]))
    rec["file_sha256"] = {"before": hashlib.sha256(text.encode()).hexdigest(), "after": sha(target)}
    (mtree / "TREE").write_text("mutant %s of %s: %s\n" % (m["name"], tree, m["what"]))
    cmd = [sys.executable, str(Path(__file__).resolve()), "--output", str(mdir / "run"), "--tree", str(mtree),
           "--workspace", str(workspace), "--skip-trap-selftests"]
    rec["command"] = cmd
    subprocess.run(cmd, capture_output=True, text=True, timeout=1800)
    try:
        r = json.loads((mdir / "run/result.json").read_text())
    except (OSError, ValueError) as e:
        rec.update(built=False, killed=False, error="no mutant result: %s" % e)
        return rec
    rec["result_sha256"] = sha(mdir / "run/result.json")
    rec["built"] = not r.get("error") and (mdir / "run/replay.bin").exists()
    rec["checks"] = r.get("checks")
    cases = {c["case"]: c["verdict"] for c in r.get("cases", [])}
    failures = r.get("failures", [])
    rec["cases_changed"] = sorted(c for c in set(cases) | set(base_cases) if cases.get(c) != base_cases.get(c))
    rec["failing_checks"] = [f for f in failures if any(f.startswith("FAIL %s:" % c) for c in m["cases"])]
    rec["must_fail_missing"] = [f for f in m["must_fail"] if f not in failures]
    # Added for 0.20.3.0: a witness line the unmutated run already prints distinguishes nothing.
    rec["must_fail_in_base"] = [f for f in m["must_fail"] if f in base_failures]
    others = [c for c in set(cases) | set(base_cases) if c not in m["cases"]]
    rec["other_cases_unchanged"] = (
        all(cases.get(c) == base_cases.get(c) for c in others) and
        sorted(f for f in failures if not any(f.startswith("FAIL %s:" % c) for c in m["cases"])) ==
        sorted(f for f in base_failures if not any(f.startswith("FAIL %s:" % c) for c in m["cases"])))
    rec["killed"] = (rec["built"] and not rec["must_fail_missing"] and not rec["must_fail_in_base"] and
                     all(cases.get(c) == "FAIL" for c in m["cases"]) and rec["other_cases_unchanged"])
    if r.get("error"):
        rec["error"] = r["error"]
    return rec


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--tree", type=Path, default=ROOT)
    ap.add_argument("--baseline", action="store_true",
                    help="build only the recorded-update replay (pre-fix tree)")
    ap.add_argument("--mutants", action="store_true",
                    help="also build and run the mutants (MUTANTS) from a copy of the tree's drivers/ and record "
                         "whether each is killed in result.json")
    # Internal: one trap self-test build (see TRAP_SELFTESTS); its run must end as FAIL at the trap.
    ap.add_argument("--selftest-call", type=int, default=0, help=argparse.SUPPRESS)
    # Internal: a mutant's run (judged by its cases against the unmutated run, not by its own result).
    ap.add_argument("--skip-trap-selftests", action="store_true", help=argparse.SUPPRESS)
    ap.add_argument("--workspace", type=Path, default=Path(os.environ.get(
        "AURORA_ASAHI_WORKSPACE", str(ROOT.parent / "asahi-workspace"))))
    args = ap.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    tree = args.tree.resolve()
    deps = args.workspace / "build/deps"
    wdk = deps / "wdk-arm64-26100.6584/package/c/Include/10.0.26100.0"
    sdk = deps / "windows-sdk-cpp-26100.6584/package/c/Include/10.0.26100.0"
    cc = os.environ.get("CLANG_CL", "/opt/homebrew/opt/llvm/bin/clang-cl")
    ld = os.environ.get("LINKER", "/opt/homebrew/bin/lld-link")
    qemu = shutil.which("qemu-system-aarch64")
    report = {"result": "incomplete",
              "scope": "offline: production AppleAgxWddm paging/submit DDIs on ARM64 TCG; "
                       "no hardware, no dxgkrnl, no VidMm",
              "tree": str(tree), "baseline": args.baseline, "commands": []}
    if tree != ROOT:
        try:
            report["tree_note"] = (tree / "TREE").read_text().strip()
        except OSError:
            pass
    shim = out / "shim"
    shim.mkdir()
    (shim / "wdm.h").write_text((wdk / "km/wdm.h").read_text().replace("&##_variable",
                                                                         "&_variable"))
    inc = [shim, wdk / "km/crt", wdk / "km", wdk / "shared", sdk / "shared", sdk / "ucrt",
           tree / "drivers/AppleAgxWddm/core"]
    inc += sorted(p for p in (tree / "drivers/AppleAgxWddm/legacy-cores").iterdir() if p.is_dir())
    inc += [tree / "common/acpi", tree / "drivers/AppleRtkit",
            tree / "drivers/AppleDart", tree / "common/dcp", tree / "common/display",
            tree / "drivers/AppleAgxWddm/km", HERE]
    # Production build-macos.sh flags, minus /GS and /guard:cf (no security
    # cookie or CFG runtime exists bare-metal) and plus the replay's
    # relocatable KUSER_SHARED_DATA (KeQueryInterruptTime reads it inline).
    cflags = [cc, "--target=aarch64-pc-windows-msvc", "/c", "/std:c11", "/O2", "/kernel",
              "/GS-", "/Zl", "/clang:-mstrict-align", "/D_ARM64_", "/DARM64", "/D_WIN64",
              "/D_KERNEL_MODE", "/DPOOL_NX_OPTIN=1", "/DNTDDI_VERSION=0x0A000010",
              "/D_WIN32_WINNT=0x0A00", "/DRELOCATABLE_USER_SHARED_DATA",
              "/clang:-Wno-everything"] + ["/I" + str(p) for p in inc]
    if args.baseline:
        cflags.append("/DREPLAY_BASELINE")
    if args.selftest_call:
        cflags.append(f"/DREPLAY_TRAP_SELFTEST={args.selftest_call}")
    sources = driver_sources(tree) + [HERE / "kstubs.c", HERE / "replay.c",
                                      HERE / "replay-start.S"]
    harness = [HERE / n for n in ("run.py", "replay.c", "replay.h", "kstubs.c",
                                  "replay-start.S", "replay-cases.c", "README.md")]
    report["sources"] = {str(p): sha(p) for p in sorted(set(
        sources + harness + list((tree / "drivers/AppleAgxWddm/km").glob("*.[ch]")) +
        list((tree / "drivers/AppleAgxWddm/core").glob("*.[ch]"))))}
    report["wdk"] = {str(p): sha(p) for p in (wdk / "shared/d3dkmddi.h",
                                               sdk / "shared/d3dukmdt.h", wdk / "km/wdm.h")}
    report["tools"] = {"clang_cl": subprocess.run([cc, "--version"], capture_output=True,
                                                  text=True).stdout.splitlines()[0],
                       "qemu": subprocess.run([qemu, "--version"], capture_output=True,
                                              text=True).stdout.splitlines()[0]}
    log = out / "build.log"

    def compile_one(src):
        obj = out / (src.stem + ".obj")
        cmd = cflags + ["/Fo" + str(obj), "--", str(src)]
        # cwd = the output: clang-cl leaves a preprocessed .asm of a .S there.
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=600, cwd=out)
        return src, obj, cmd, p.returncode, p.stdout + p.stderr

    try:
        if qemu is None:
            raise RuntimeError("qemu-system-aarch64 is required (TCG only)")
        objects = []
        with concurrent.futures.ThreadPoolExecutor(max(4, (os.cpu_count() or 8) - 2)) as pool:
            for src, obj, cmd, rc, text in pool.map(compile_one, sources):
                report["commands"].append(cmd)
                with log.open("a") as f:
                    f.write(text)
                if rc != 0:
                    raise RuntimeError(f"compile failed: {src.name}; see build.log")
                objects.append(obj)
        pe = out / "replay.exe"
        link = [ld, "/subsystem:native", "/machine:arm64", "/entry:AgxwReplayEntry",
                "/nodefaultlib", "/base:0x40200000", "/opt:ref", "/errorlimit:0",
                "/out:" + str(pe)] + [str(o) for o in objects]
        report["commands"].append(link)
        p = subprocess.run(link, capture_output=True, text=True, timeout=600)
        with log.open("a") as f:
            f.write(p.stdout + p.stderr)
        if p.returncode != 0:
            raise RuntimeError("link failed; see build.log")
        data = pe.read_bytes()
        off = struct.unpack_from("<I", data, 60)[0]
        ns, optlen = struct.unpack_from("<H", data, off + 6)[0], struct.unpack_from(
            "<H", data, off + 20)[0]
        opt = off + 24
        base = struct.unpack_from("<Q", data, opt + 24)[0]
        entry = base + struct.unpack_from("<I", data, opt + 16)[0]
        size = struct.unpack_from("<I", data, opt + 56)[0]
        image = bytearray(size)
        for i in range(ns):
            at = opt + optlen + i * 40
            vsize, va, rawsize, raw = struct.unpack_from("<IIII", data, at + 8)
            image[va:va + min(rawsize, vsize if vsize else rawsize)] = \
                data[raw:raw + min(rawsize, vsize if vsize else rawsize)]
        if base + size > 0x48000000 - 0x100000:
            raise RuntimeError("image overlaps the replay stack")
        raw = out / "replay.bin"
        raw.write_bytes(image)
        cmd = [qemu, "-machine", "virt", "-cpu", "cortex-a72", "-accel", "tcg", "-m", "2G",
               "-display", "none", "-monitor", "none", "-serial", "stdio", "-nodefaults",
               "-semihosting-config", "enable=on,target=native",
               "-device", f"loader,file={raw},addr={base},force-raw=on",
               "-device", f"loader,addr={entry},cpu-num=0"]
        report["commands"].append(cmd)
        q = subprocess.run(cmd, cwd=out, capture_output=True, timeout=1800)
        console = q.stdout.decode("latin-1") + q.stderr.decode("latin-1")
        (out / "console.log").write_text(console)
        cases = []
        for line in console.splitlines():
            m = re.match(r"CASE (PASS|FAIL) (\S+) \| ([^|]*)(?: \| (.*))?$", line)
            if m:
                cases.append({"case": m.group(2), "verdict": m.group(1),
                              "row": m.group(3).strip(), "detail": (m.group(4) or "").strip()})
        report["cases"] = cases
        report["failures"] = [l for l in console.splitlines() if l.startswith("FAIL ")]
        if not args.baseline:
            pin_case, pin_failures = note_query_pin(tree)
            cases.append(pin_case)
            report["failures"] += pin_failures
        report["returncode"] = q.returncode
        m = re.search(r"checks=(\d+) failures=(\d+)", console)
        report["checks"] = int(m.group(1)) if m else 0
        decoded = None
        if (out / "journal.bin").exists():
            dec = [sys.executable, "-I", str(ROOT / "integration/agx-wddm-g17-render-start/"
                                                    "decode-ddi-journal.py")]
            args_reg = [] if args.baseline else ["--registry", str(out / "registry.txt")]
            for suffix, extra in (("json", ["--json"]), ("txt", [])):
                cmdd = dec + extra + args_reg + [str(out / "journal.bin")]
                report["commands"].append(cmdd)
                d = subprocess.run(cmdd, capture_output=True, text=True, timeout=60)
                (out / f"journal.{suffix}").write_text(d.stdout + d.stderr)
                if d.returncode != 0:
                    report.setdefault("decoder_errors", []).append(suffix)
            try:
                decoded = json.loads((out / "journal.json").read_text())
            except ValueError:
                decoded = None
        report["decoded"] = decoded is not None
        ok = (q.returncode == 0 and "RESULT PASS" in console and not report["failures"]
              and len(cases) >= MIN_CASES[args.baseline]
              and all(c["verdict"] == "PASS" for c in cases)
              and "decoder_errors" not in report)
        if not args.baseline and decoded is not None:
            ok = ok and check_decoded(decoded, report)
        if not args.baseline and not args.selftest_call and not args.skip_trap_selftests:
            # A trap the replay reaches must end the run as FAIL, never return quietly. One build per kind:
            # a kernel import trap (kstubs.c) and a driver stand-in trap (replay.c), each reached first.
            report["trap_selftests"] = []
            for n, kind, name in TRAP_SELFTESTS:
                sub = out / f"trap-selftest-{n}"
                c = [sys.executable, str(Path(__file__).resolve()), "--output", str(sub), "--tree", str(tree),
                     "--workspace", str(args.workspace), "--selftest-call", str(n)]
                report["commands"].append(c)
                subprocess.run(c, capture_output=True, text=True, timeout=1800)
                sub_console = (sub / "console.log").read_text() if (sub / "console.log").exists() else ""
                sub_result = json.loads((sub / "result.json").read_text()).get("result") \
                    if (sub / "result.json").exists() else None
                loud = (sub_result == "failed" and f"UNEXPECTED {kind} CALL {name}" in sub_console and
                        "RESULT FAIL unexpected-" in sub_console and "trap returned" not in sub_console)
                report["trap_selftests"].append({"call": name, "kind": kind, "result": sub_result,
                                                 "failed_loudly": loud})
                ok = ok and loud
        if args.mutants and not args.baseline and not args.selftest_call:
            base_cases = {c["case"]: c["verdict"] for c in cases}
            if any(c not in base_cases for m in MUTANTS for c in m["cases"]):
                raise RuntimeError("--mutants: a mutant's case is missing from the unmutated run")
            report["mutants"] = []
            for m in MUTANTS:
                rec = run_mutant(m, tree, out, args.workspace, base_cases, report["failures"])
                report["commands"].append(rec.get("command"))
                report["mutants"].append(rec)
            report["mutants_killed"] = all(r["killed"] for r in report["mutants"])
            ok = ok and report["mutants_killed"]
        report["result"] = "passed" if ok else "failed"
        report["outputs"] = {n: sha(out / n) for n in (
            "replay.exe", "replay.bin", "console.log", "journal.bin", "journal.json",
            "journal.txt", "registry.txt")}
    except subprocess.TimeoutExpired as e:
        report["error"] = f"deadline: {e}"
    except Exception as e:  # noqa: BLE001 - recorded in the receipt
        report["error"] = str(e)
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({k: report.get(k) for k in ("result", "checks", "error")} |
                     {"cases": len(report.get("cases", [])),
                      "failed_cases": [c["case"] for c in report.get("cases", [])
                                       if c["verdict"] != "PASS"],
                      "failures": report.get("failures", [])[:20]} |
                     ({"mutants": [{k: r.get(k) for k in ("name", "built", "killed", "cases_changed",
                                                         "must_fail_missing", "other_cases_unchanged", "error")}
                                   for r in report["mutants"]]} if "mutants" in report else {})))
    return 0 if report["result"] == "passed" else 1


def check_decoded(decoded, report):
    """The decoder must name the new lines and the persisted summary."""
    problems = []
    entries = decoded.get("entries", [])
    reasons = {e.get("reason") for e in entries}
    for name in ("SINGLE_PAGE", "PAGING_DROPPED", "BINDS_DROPPED"):
        if name not in reasons:
            problems.append(f"decoder never named {name}")
    sp = [e for e in entries if e.get("reason") == "SINGLE_PAGE"]
    if not any(e.get("single_page", {}).get("verdict") == "repeated_4pfn_cycle" for e in sp):
        problems.append("no decoded SINGLE_PAGE line with a repeated 4-PFN cycle")
    if not any(e.get("dropped", {}).get("va") for e in entries
               if e.get("reason") == "PAGING_DROPPED"):
        problems.append("no decoded drop VA")
    if not any(e.get("binds_dropped", {}).get("dropped_updates", 0) >= 1 for e in entries
               if e.get("reason") == "BINDS_DROPPED"):
        problems.append("no decoded submit refusal with a count")
    summary = decoded.get("single_page_summary")
    if not summary or summary.get("applies", 0) < 2:
        problems.append("single-page summary missing from the decoder")
    report["decoder_problems"] = problems
    return not problems


if __name__ == "__main__":
    sys.exit(main())
