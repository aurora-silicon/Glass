#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline production G17 graph/UAT replay against unchanged public Rust."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
REVISION = "e50ba38b24140fc0751b811ea093c8f843bcec76"
URL = f"https://raw.githubusercontent.com/aurora-silicon/linux/{REVISION}/drivers/gpu/drm/asahi/m5/initdata.rs"
REFERENCE_SHA = "cfb19a3618070d71dbddfc911e62e1431324ab45f126403592685185bd3b8b31"


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def expected_mappings(directory):
    result = {}
    layouts = []
    protections = [0, 0, 1, 2, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 2]

    def insert(va, pa, size, protection):
        # Public pgtable.rs Prot layout: OS, UXN, AttrIndx, AP, AF, NG.
        attr = 0 if protection == 2 else (1 if protection >= 4 else 2)
        ap = 2 if protection == 3 else 1
        bits = (1 << 55) | (int(protection in (1, 2, 3, 5)) << 54)
        # pgtable.rs pte_bits(): NG only in driver-owned tables. Upper-half
        # objects/MMIO live under the borrowed `pagetables` root (global);
        # the low aliases live in the driver-owned kernel_lower_vm root.
        bits |= (int(va < (1 << 42)) << 11) | (1 << 10) | (ap << 6) | (attr << 2) | 3
        for offset in range(0, size, 0x4000):
            assert va + offset not in result, "reference mapping overlaps"
            result[va + offset] = (pa + offset, (pa + offset) | bits)

    for line in (directory / "objects.txt").read_text().splitlines():
        i, va, size = line.split()
        i, va, size = int(i), int(va, 16), int(size, 16)
        layouts.append((va, size))
        insert(va, 0x10020000000 + i * 0x200000, size, protections[i])
    for line in (directory / "aliases.txt").read_text().splitlines():
        i, va = line.split()
        i = int(i)
        insert(int(va, 16), 0x10020000000 + i * 0x200000, layouts[i][1], 3)
    for line in (directory / "mmio.txt").read_text().splitlines():
        pa, va, size, flag = line.split()
        insert(int(va, 16), int(pa, 16), int(size, 16), 4 if int(flag) == 0 else 5)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--reference", type=Path, help="optional hash-verified public source cache")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    core = ROOT / "drivers/AppleAgxWddm/core"
    uat = ROOT / "drivers/AppleAgxWddm/core"
    inputs = list(HERE.glob("*")) + list(core.glob("agxw_g17*"))
    inputs += [core / "agxw_kernel_uat.c", core / "agxw_kernel_uat.h", uat / "agx_uat.c", uat / "agx_uat.h"]
    report = {"result": "incomplete", "scope": "offline production C graph/UAT; not hardware qualification",
              "sources": {str(p.relative_to(ROOT)): sha(p) for p in sorted(inputs) if p.is_file()},
              "reference": {"url": URL, "sha256": REFERENCE_SHA}, "commands": [], "runs": []}

    def run(command, name, timeout=90):
        command = list(map(str, command))
        report["commands"].append(command)
        with (out / name).open("wb") as log:
            subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=timeout)

    try:
        source = args.reference.read_bytes() if args.reference else urllib.request.urlopen(URL, timeout=30).read()
        assert hashlib.sha256(source).hexdigest() == REFERENCE_SHA, "public Rust source hash mismatch"
        (out / "public_initdata.rs").write_bytes(source)
        shutil.copyfile(HERE / "reference.rs", out / "reference.rs")
        run(["rustc", "--edition=2021", "-O", out / "reference.rs", "-o", out / "reference"], "rust-build.log")
        run([out / "reference", out / "zero", "0"], "reference-zero.log")
        spec = importlib.util.spec_from_file_location("g17_generate", HERE / "generate.py")
        generator = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(generator)
        generated = generator.render(out / "zero").encode()
        (out / "regenerated.h").write_bytes(generated)
        assert generated == (core / "agxw_agx3_generated.h").read_bytes(), "checked-in public initialization data drift"
        cc = os.environ.get("CC", "clang")
        flags = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", core, "-I", uat]
        run(flags + [HERE / "replay.c", core / "agxw_agx3_graph.c", core / "agxw_kernel_uat.c", uat / "agx_uat.c", "-o", out / "replay"], "c-build.log")
        for timestamp in (0, 0x0123456789ABCDEF, 0xFFFFFFFFFFFFFFFF):
            case = out / f"timestamp-{timestamp:016x}"
            ref, actual = case / "reference", case / "actual"
            actual.mkdir(parents=True)
            run([out / "reference", ref, timestamp], f"reference-{timestamp:x}.log")
            run([out / "replay", actual, timestamp], f"replay-{timestamp:x}.log")
            files = sorted(ref.glob("object-*.bin"))
            assert len(files) == 15
            for p in files:
                assert p.read_bytes() == (actual / p.name).read_bytes(), f"complete buffer mismatch: {p.name}"
            expected = expected_mappings(ref)
            observed = {}
            for line in (actual / "mappings.txt").read_text().splitlines():
                va, pa, pte = [int(v, 16) for v in line.split()]
                assert va not in observed, "duplicate actual leaf"
                observed[va] = (pa, pte)
            assert observed == expected, "actual UAT leaves differ from public reference RAM/aliases/MMIO plan"
            log = (out / f"replay-{timestamp:x}.log").read_text()
            assert "RESULT PASS " in log
            report["runs"].append({"timestamp": timestamp, "complete_buffers": {p.name: sha(p) for p in files},
                                   "mapped_pages": len(observed), "mapping_sha256": sha(actual / "mappings.txt"),
                                   "checks": int(log.split("RESULT PASS ")[-1].strip())})
        legacy = ROOT / "drivers/AppleAgxWddm/tests/AgxwKernelUatTests.c"
        report["sources"][str(legacy.relative_to(ROOT))] = sha(legacy)
        run(flags + [legacy, core / "agxw_kernel_uat.c", uat / "agx_uat.c", "-o", out / "legacy"], "legacy-build.log")
        run([out / "legacy"], "legacy.log")
        report["legacy_g14"] = (out / "legacy.log").read_text().strip()
        report["result"] = "passed"
    except Exception as error:
        report["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
        print(json.dumps({"result": report["result"], "receipt": str(out / "result.json")}))


if __name__ == "__main__":
    main()
