# SPDX-License-Identifier: MIT
"""Stamp the shared AGX INF, keeping registration and copied DLLs together."""
import argparse
import csv
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def render(inx, backend):
    inf = inx.replace("$ARCH$", "arm64")
    if backend == "native":
        return inf
    if backend != "triton":
        raise ValueError(f"unknown AGX D3D11 backend {backend!r}")

    # Both install sections use the same UMD. Preserve slot order, including
    # the D3D9 sentinel on the unified path and the optional D3D12 forwarder.
    inf = re.sub(r"(?m)^(HKR,,\s*(?:InstalledDisplayDrivers|UserModeDriverName),.*)$",
                 lambda m: m[0].replace("AuroraD3D11", "AuroraD3D11Triton"), inf)
    members = ("AuroraD3D11Triton.dll", "dxvk_d3d11.dll", "dxvk_dxgi.dll")
    inf, count = re.subn(r"(?m)^AuroraD3D11\.dll(\s*=.*|,.*)$",
                         lambda m: "\n".join(name + m[1] for name in members), inf)
    if count != 2 or re.search(r"\bAuroraD3D11\b", inf):
        raise ValueError("incomplete Triton conversion of AGX INF")
    return inf


def check_native_pe(path):
    # The DDI diagnostic shim has the same filename and OpenAdapter exports.
    reader = os.environ.get("LLVM_READOBJ") or shutil.which("llvm-readobj") or "/opt/homebrew/opt/llvm/bin/llvm-readobj"
    report = subprocess.check_output([reader, "--file-headers", "--coff-exports", "--coff-imports", path], text=True)
    if "Machine: IMAGE_FILE_MACHINE_ARM64 (0xAA64)" not in report or "IMAGE_FILE_DLL" not in report:
        raise ValueError(f"expected an ARM64 DLL at {path}")
    symbols = set(re.findall(r"^\s*Name: (\w+)$", report, re.M))
    if not {"OpenAdapter10", "OpenAdapter10_2", "AuroraD3D11IsLinearShared"} <= symbols:
        raise ValueError(f"{path} is missing the native Mesa D3D11 exports")
    if any(name.startswith(("AuroraGpuBridge", "D3DKMT")) for name in symbols):
        raise ValueError(f"{path} exports Triton bridge or diagnostic D3DKMT symbols")
    dependencies = {name.casefold() for name in re.findall(r"^\s*Name: (\S+\.dll)$", report, re.I | re.M)}
    unexpected = dependencies & {
        "d3d11.dll", "d3d10.dll", "dxgi.dll", "dxvk_d3d11.dll", "dxvk_dxgi.dll",
        "vulkan-1.dll", "vulkan_asahi.dll",
    }
    if unexpected:
        raise ValueError(f"{path} imports a graphics runtime: {sorted(unexpected)}")


def sections(path):
    # This is the generated, flat AGX package format, not a general INF parser.
    result = {}
    section = None
    for raw in path.read_text(encoding="utf-8-sig").splitlines():
        # Semicolons inside quoted SDDL strings are data.
        line = re.match(r'^(?:[^";]|"[^"]*")*', raw)[0].strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].casefold()
            if section in result:
                raise ValueError(f"duplicate section {line}")
            result[section] = []
        elif section is not None:
            result[section].append(line)
    return result


def check(package, backend, require_cdf=False):
    """Check the same package layout before MakeCat, signing and deployment."""
    native = ["AuroraD3D11.dll"]
    triton = ["AuroraD3D11Triton.dll", "dxvk_d3d11.dll", "dxvk_dxgi.dll"]
    selected, forbidden = (native, triton) if backend == "native" else (triton, native)
    files = {p.name.casefold() for p in package.iterdir() if p.is_file()}
    if any(name.casefold() in files for name in forbidden):
        raise ValueError(f"mixed D3D11 backends in {package}")
    triad = ["AuroraD3D12.dll", "AuroraD3D12_arm64.dll", "AuroraD3D12_ec.dll"]
    d12 = triad if any(name.casefold() in files for name in triad) else []
    if "d3d12agx_umd.dll" in files:
        if d12:
            raise ValueError("mixed D3D12 backends")
        d12 = ["d3d12agx_umd.dll"]
    members = ["AppleAgxWddm.sys", *selected, *d12, "vulkan_asahi.dll", "asahi_d3dkmt_icd.json"]
    for name in members:
        if not (package / name).is_file():
            raise ValueError(f"missing {package / name}")
    if backend == "native":
        check_native_pe(package / native[0])
    inf = sections(package / "AppleAgxWddm.inf")
    sources = [line.partition("=")[0].strip() for line in inf.get("sourcedisksfiles", [])]
    copies = [line.partition(",")[0].strip()
              for section in ("appleagxwddm_driver", "appleagxwddm_umd")
              for line in inf.get(section, [])]
    if sorted(sources) != sorted(members) or sorted(copies) != sorted(members):
        raise ValueError(f"expected {backend} members {members}, found SourceDisksFiles={sources}, CopyFiles={copies}")

    # D3D9 on the unified device has a sentinel. D3D10/11 use the same
    # runtime, and D3D12 always occupies slot 3 when present.
    unified = "appleagxwddm_unified_settings"
    legacy = "appleagxwddm_softwaredevicesettings"
    keys = ("installeddisplaydrivers", "usermodedrivername", "vulkandrivername")
    registered = {}
    for section, lines in inf.items():
        for line in lines:
            if not re.match(r"^HKR\s*,", line, re.I):
                continue
            fields = [v.strip().casefold() for v in next(csv.reader([line], skipinitialspace=True, strict=True))]
            if len(fields) < 3 or fields[2] not in keys:
                continue
            if fields[1] or (section, fields[2]) in registered:
                raise ValueError(f"invalid registration in [{section}] {line}")
            registered[section, fields[2]] = fields[3:]
    expected = {}
    for section in (unified, legacy):
        dlls = [selected[0]] * 3 + d12[:1]
        if section == unified:
            dlls[0] = "AgxwNoUmd.dll"
        stems = [name[:-4].casefold() for name in dlls]
        paths = [("" if name == "AgxwNoUmd.dll" else "%13%\\") + name.casefold() for name in dlls]
        expected[section, keys[0]] = ["%reg_multi_sz%", *stems]
        expected[section, keys[1]] = ["%reg_multi_sz%", *paths]
        expected[section, keys[2]] = ["%reg_sz%", "%13%\\asahi_d3dkmt_icd.json"]
    if registered != expected:
        raise ValueError(f"AGX INF registrations disagree with {backend} package")
    cdf = package / "AppleAgxWddm.cdf"
    if require_cdf or cdf.is_file():
        entries = sections(cdf).get("catalogfiles", [])
        hashes = [f"<HASH>{name}={name}" for name in ["AppleAgxWddm.inf", *members]]
        if sorted(entries) != sorted(hashes):
            raise ValueError("CDF hashes disagree with the AGX package")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("backend", choices=("native", "triton"))
    parser.add_argument("--check", type=Path, metavar="PACKAGE")
    parser.add_argument("--native-pe", type=Path)
    parser.add_argument("--require-cdf", action="store_true")
    args = parser.parse_args()
    try:
        if args.check:
            check(args.check, args.backend, args.require_cdf)
        elif args.native_pe:
            check_native_pe(args.native_pe)
        else:
            sys.stdout.write(render(Path(__file__).with_name("AppleAgxWddm.inx").read_text(), args.backend))
    except (ValueError, OSError, csv.Error, subprocess.CalledProcessError) as error:
        sys.exit(f"AGX package validation failed: {error}")
