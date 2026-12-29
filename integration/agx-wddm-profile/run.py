#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline production WDK/DDI replay. Never opens a hardware device."""

import argparse, hashlib, json, os, pathlib, shutil, struct, subprocess, sys

ROOT = pathlib.Path(__file__).resolve().parents[2]


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest() if p.exists() else "absent"


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--output", type=pathlib.Path, required=True)
    ap.add_argument(
        "--workspace",
        type=pathlib.Path,
        default=pathlib.Path(
            os.environ.get(
                "AURORA_ASAHI_WORKSPACE",
                str(ROOT.parent / "asahi-workspace"),
            )
        ),
    )
    args = ap.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    deps = args.workspace / "build/deps"
    wdk = deps / "wdk-arm64-26100.6584/package/c/Include/10.0.26100.0"
    sdk = deps / "windows-sdk-cpp-26100.6584/package/c/Include/10.0.26100.0"
    cc = os.environ.get("CLANG_CL", "/opt/homebrew/opt/llvm/bin/clang-cl")
    ld = os.environ.get("LINKER", "/opt/homebrew/bin/lld-link")
    qemu = shutil.which("qemu-system-aarch64")
    if not qemu:
        raise RuntimeError("qemu-system-aarch64 is required (TCG only)")
    shim = out / "shim"
    shim.mkdir()
    (shim / "wdm.h").write_text(
        (wdk / "km/wdm.h").read_text().replace("&##_variable", "&_variable")
    )
    driver = ROOT / "drivers/AppleAgxWddm"
    uat = ROOT / "drivers/AppleAgxWddm/core"
    cflags = [
        cc,
        "--target=aarch64-pc-windows-msvc",
        "/c",
        "/std:c11",
        "/O1",
        "/Gy",
        "/Zl",
        "/GS-",
        "/Gs9999999",
        "/clang:-mgeneral-regs-only",
        "/clang:-mstrict-align",
        "/clang:-fno-builtin",
        "/D_ARM64_",
        "/D_KERNEL_MODE",
        "/DARM64",
        "/DWINNT",
        "/D_WIN64",
        "/D_WIN32_WINNT=0x0A00",
        "/DNTDDI_VERSION=0x0A000010",
        "/DPOOL_NX_OPTIN=1",
    ]
    for p in [
        shim,
        wdk / "km/crt",
        wdk / "km",
        wdk / "shared",
        sdk / "shared",
        sdk / "ucrt",
        driver / "core",
        uat,
        driver / "km",
    ]:
        cflags += ["/I" + str(p)]
    for p in (ROOT / "drivers/AppleAgxWddm/legacy-cores").iterdir():
        if p.is_dir():
            cflags += ["/I" + str(p)]
    cflags += ["/I" + str(ROOT / "common/acpi")]
    for p in ["drivers/AppleDart", "common/dcp", "common/display", "drivers/AppleRtkit"]:
        cflags += ["/I" + str(ROOT / p)]
    cflags += [
        "/clang:-Wno-everything"
    ]  # WDK warning policy is verified by the separate /W4 /WX driver build.
    sources = [
        ROOT / "integration/agx-wddm-profile/replay-start.S",
        ROOT / "integration/agx-wddm-profile/replay.c",
        driver / "km/AppleAgxWddmProfile.c",
        driver / "core/agxw_contract.c",
        driver / "core/agxw_profile.c",
        driver / "core/agxw_vm.c",
        driver / "core/agxw_dma_copy.c",
        driver / "core/agxw_startmode.c",
        uat / "agx_uat.c",
    ]
    report = {
        "result": "incomplete",
        "scope": "offline ARM64 WDK production DDI replay; no hardware qualification",
        "commands": [],
        "sources": {
            str(p.relative_to(ROOT)): sha(p)
            for p in sorted(
                set(
                    sources
                    + list((driver / "km").glob("*.[ch]"))
                    + list((driver / "core").glob("*.[ch]"))
                    + [uat / "agx_uat.h", pathlib.Path(__file__).resolve()]
                )
            )
        },
        "wdk": {
            str(p): sha(p)
            for p in [wdk / "shared/d3dkmddi.h", sdk / "shared/d3dukmdt.h"]
        },
    }

    def run(cmd):
        report["commands"].append([str(x) for x in cmd])
        p = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=90,
            cwd=out,
        )
        with (out / "build.log").open("a") as f:
            f.write(p.stdout)
        if p.returncode:
            raise RuntimeError("build failed; see build.log")

    try:
        objects = []
        for p in sources:
            obj = out / (p.stem + ".obj")
            run(cflags + ["/Fo" + str(obj), "--", str(p)])
            objects.append(obj)
        pe = out / "replay.exe"
        run(
            [
                ld,
                "/subsystem:native",
                "/machine:arm64",
                "/entry:AgxwReplayEntry",
                "/nodefaultlib",
                "/base:0x40200000",
                "/opt:ref",
                "/out:" + str(pe),
                *objects,
            ]
        )
        data = pe.read_bytes()
        off = struct.unpack_from("<I", data, 60)[0]
        ns, optlen = (
            struct.unpack_from("<H", data, off + 6)[0],
            struct.unpack_from("<H", data, off + 20)[0],
        )
        opt = off + 24
        base = struct.unpack_from("<Q", data, opt + 24)[0]
        entry = base + struct.unpack_from("<I", data, opt + 16)[0]
        size = struct.unpack_from("<I", data, opt + 56)[0]
        image = bytearray(size)
        for i in range(ns):
            at = opt + optlen + i * 40
            vsize, va, rawsize, raw = struct.unpack_from("<IIII", data, at + 8)
            image[va : va + rawsize] = data[raw : raw + rawsize]
        raw = out / "replay.bin"
        raw.write_bytes(image)
        cmd = [
            qemu,
            "-machine",
            "virt",
            "-cpu",
            "cortex-a72",
            "-accel",
            "tcg",
            "-m",
            "256M",
            "-display",
            "none",
            "-monitor",
            "none",
            "-serial",
            "stdio",
            "-semihosting-config",
            "enable=on,target=native",
            "-device",
            f"loader,file={raw},addr={base},force-raw=on",
            "-device",
            f"loader,addr={entry},cpu-num=0",
        ]
        report["commands"].append(cmd)
        p = subprocess.run(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=20
        )
        (out / "console.log").write_text(p.stdout)
        report.update(
            returncode=p.returncode,
            checks=p.stdout.count("PASS ") + p.stdout.count("FAIL "),
            failures=[s for s in p.stdout.splitlines() if s.startswith("FAIL ")],
            pe_sha256=sha(pe),
            image_sha256=sha(raw),
        )
        report["result"] = (
            "passed"
            if p.returncode == 0
            and "RESULT PASS" in p.stdout
            and report["checks"] >= 43
            and not report["failures"]
            else "failed"
        )
    except subprocess.TimeoutExpired as e:
        (out / "console.log").write_bytes(e.stdout or b"")
        report["error"] = "QEMU/build deadline expired"
    except Exception as e:
        report["error"] = str(e)
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(
        json.dumps(
            {
                k: report[k]
                for k in ["result", "checks", "failures", "error"]
                if k in report
            }
        )
    )
    return 0 if report["result"] == "passed" else 1


if __name__ == "__main__":
    sys.exit(main())
