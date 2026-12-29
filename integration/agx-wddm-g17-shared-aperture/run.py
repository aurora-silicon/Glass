#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""J813 G17 shared direct-aperture E2E: the production BuildPagingBuffer under QEMU TCG.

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
MIN_CASES = {True: 2, False: 13}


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


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--tree", type=Path, default=ROOT)
    ap.add_argument("--baseline", action="store_true",
                    help="build only the recorded-update replay (pre-fix tree)")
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
    sources = driver_sources(tree) + [HERE / "kstubs.c", HERE / "replay.c",
                                      HERE / "replay-start.S"]
    harness = [HERE / n for n in ("run.py", "replay.c", "replay.h", "kstubs.c",
                                  "replay-start.S", "replay-cases.c", "README.md")]
    report["sources"] = {str(p): sha(p) for p in sorted(set(
        sources + harness + list((HERE.parent / "agx-wddm-g17-paging").glob("*")) + list((tree / "drivers/AppleAgxWddm/km").glob("*.[ch]")) +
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
        if decoded is None:
            ok = False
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
                      "failures": report.get("failures", [])[:20]}))
    return 0 if report["result"] == "passed" else 1


if __name__ == "__main__":
    sys.exit(main())
