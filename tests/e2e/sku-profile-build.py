#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end verification of `tools/driver profile build` against the real ARM64 WDK/SDK.

Runs dry-run planning for `j516c`, then executes a real parallel ARM64
cross-compilation via `tools/driver profile build` (defaulting to the four newly
wired drivers on `j813`: centauri-hfp-audio, dp-audio, usb4-net, uasp), inspects
every produced ARM64 PE image with `llvm-readobj`, checks Fast IPI writes in
hardware HAL builds, and writes a repeatable receipt at `<out>/e2e-result.json`.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys


REPO = Path(__file__).resolve().parents[2]
DRIVER_CLI = REPO / "tools" / "driver"
HAL_DLL = "HalExtAppleInterruptController.dll"


def fast_ipi_writes(path: Path) -> dict[str, int]:
    # A HAL built for the emulator doorbell can still link and export the
    # expected entry points but hang Windows on the first hardware rendezvous.
    # Check the three MSRs in HalExtAppleInterruptController.c, ignoring Rt.
    registers = {0xD51DF000: "IPI_RR_LOCAL", 0xD51DF020: "IPI_RR_GLOBAL", 0xD51DF120: "IPI_SR"}
    counts = dict.fromkeys(registers.values(), 0)
    image = path.read_bytes()
    pe = struct.unpack_from("<I", image, 60)[0]
    if image[pe:pe + 4] != b"PE\0\0":
        raise ValueError(f"invalid PE signature in {path}")
    sections = struct.unpack_from("<H", image, pe + 6)[0]
    optional_size = struct.unpack_from("<H", image, pe + 20)[0]
    table = pe + 24 + optional_size
    for index in range(sections):
        section = table + 40 * index
        flags = struct.unpack_from("<I", image, section + 36)[0]
        if not flags & 0x20000000:  # IMAGE_SCN_MEM_EXECUTE
            continue
        size, _, raw_size, offset = struct.unpack_from("<IIII", image, section + 8)
        if offset + raw_size > len(image):
            raise ValueError(f"truncated executable section in {path}")
        # Exclude file alignment padding and any partial instruction.
        code = image[offset:offset + (min(size, raw_size) & ~3)]
        for (word,) in struct.iter_unpack("<I", code):
            register = registers.get(word & ~0x1F)
            if register:
                counts[register] += 1
    return counts


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def run_step(label: str, cmd: list[str], out: Path, env: dict[str, str]) -> tuple[dict, str]:
    res = subprocess.run(cmd, cwd=REPO, env=env, text=True, capture_output=True)
    log = out / f"{label}.log"
    log.write_text(json.dumps(cmd) + "\n" + res.stdout + res.stderr, encoding="utf-8")
    if res.returncode != 0:
        raise RuntimeError(f"{label} failed (exit {res.returncode}); see {log}\n{res.stderr[-2000:]}")
    return (
        {
            "case": label,
            "exit_code": res.returncode,
            "log": str(log),
            "log_sha256": sha256_file(log),
        },
        res.stdout,
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="new retained evidence directory")
    parser.add_argument("--sku", default="j813", help="SKU to cross-build (default: j813)")
    parser.add_argument(
        "--only",
        default="centauri-hfp-audio,dp-audio,usb4-net,uasp",
        help="comma-separated driver subset (pass 'all' for every driver in --sku)",
    )
    parser.add_argument("--jobs", type=int, default=4, help="parallel build jobs")
    args = parser.parse_args()

    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    env = os.environ.copy()
    readobj = env.get("LLVM_READOBJ", "/opt/homebrew/opt/llvm/bin/llvm-readobj")

    cases: list[dict] = []

    # 1. Dry-run E2E check on j516c
    case, dry_stdout = run_step(
        "dry-run-j516c",
        [sys.executable, str(DRIVER_CLI), "profile", "build", "j516c", "--dry-run", "--jobs", str(args.jobs), "--json"],
        out,
        env,
    )
    dry_plan = json.loads(dry_stdout)
    case["sku"] = dry_plan["sku"]
    case["planned_drivers"] = len(dry_plan["steps"])
    cases.append(case)

    # 2. Real parallel ARM64 cross-build via `tools/driver profile build`
    build_out = out / f"build-{args.sku}"
    cmd = [
        sys.executable,
        str(DRIVER_CLI),
        "profile",
        "build",
        args.sku,
        "--jobs",
        str(args.jobs),
        "--out",
        str(build_out),
    ]
    if args.only.lower() != "all":
        cmd += ["--only", args.only]

    build_case, _ = run_step(f"build-{args.sku}", cmd, out, env)
    summary_path = build_out / "profile-build-summary.json"
    if not summary_path.is_file():
        raise RuntimeError(f"missing build summary receipt: {summary_path}")
    summary = json.loads(summary_path.read_text(encoding="utf-8"))
    if summary.get("failed") != 0:
        raise RuntimeError(f"profile build reported failures: {summary}")

    # 3. Verify every produced .sys/.dll PE binary targets ARM64
    verified_binaries: list[dict] = []
    for step in summary["results"]:
        for rel, digest in step.get("artifacts", {}).items():
            artifact = Path(step["out_dir"]) / rel
            if not artifact.is_file():
                raise RuntimeError(f"missing artifact listed in summary: {artifact}")
            actual = sha256_file(artifact)
            if actual != digest:
                raise RuntimeError(f"digest mismatch for {artifact}: {actual} != {digest}")
            if artifact.suffix.lower() in {".sys", ".dll"}:
                hdr = subprocess.run(
                    [readobj, "--file-headers", str(artifact)],
                    text=True,
                    capture_output=True,
                    check=True,
                )
                if "IMAGE_FILE_MACHINE_ARM64" not in hdr.stdout:
                    raise RuntimeError(f"{artifact} is not an ARM64 PE image")
                if step["driver"] == "aic-hal" and rel == HAL_DLL:
                    # Mirror the explicit doorbell override and tracing fallback
                    # in build-aic2-halext-macos.sh.
                    doorbell = env.get("NTASI_ENABLE_QEMU_IPI_DOORBELL") or env.get("NTASI_ENABLE_QEMU_MMIO_TRACING")
                    counts = fast_ipi_writes(artifact)
                    build_case["qemu_ipi_doorbell"] = doorbell == "1"
                    build_case["fast_ipi_msr_counts"] = counts
                    if doorbell != "1" and not all(counts.values()):
                        raise RuntimeError(f"{artifact} missing Fast IPI writes: {counts}")
                verified_binaries.append({"driver": step["driver"], "file": rel, "sha256": actual})

    if args.only.lower() == "all" or "aic-hal" in map(str.strip, args.only.split(",")):
        if "fast_ipi_msr_counts" not in build_case:
            raise RuntimeError(f"missing {HAL_DLL} in aic-hal build results")
    if not verified_binaries:
        raise RuntimeError("no ARM64 .sys/.dll binaries were produced or verified")

    build_case["summary_sha256"] = sha256_file(summary_path)
    build_case["passed_drivers"] = summary["passed"]
    build_case["verified_binaries"] = verified_binaries
    cases.append(build_case)

    receipt = {
        "result": "passed",
        "sku": args.sku,
        "only": args.only,
        "jobs": args.jobs,
        "cases": cases,
    }
    receipt_path = out / "e2e-result.json"
    receipt_path.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(f"PASS: verified {len(verified_binaries)} ARM64 binaries; receipt: {receipt_path}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, RuntimeError, struct.error) as err:
        print(f"FAIL: {err}", file=sys.stderr)
        raise SystemExit(1)
