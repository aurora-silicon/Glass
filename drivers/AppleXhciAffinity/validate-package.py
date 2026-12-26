#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fail-closed static checks for the INF-only xHCI affinity extension."""

from __future__ import annotations

import argparse
import json
import pathlib
import re


class PackageError(ValueError):
    pass


def normalized(path: pathlib.Path) -> list[str]:
    return [
        re.sub(r"\s+", "", line.split(";", 1)[0]).casefold()
        for line in path.read_text(encoding="utf-8-sig").splitlines()
        if line.split(";", 1)[0].strip()
    ]


def validate(inf: pathlib.Path, cdf: pathlib.Path, package: pathlib.Path) -> dict:
    lines = normalized(inf)
    required = {
        "extension class": "class=extension",
        "extension class GUID": "classguid={e2f84ce7-8efa-411c-aa69-97454ca4cb57}",
        "owned extension ID": "extensionid={1d3a6136-bdeb-452d-bda5-8880f7ec869a}",
        "ARM64 model": "%manufacturername%=models,ntarm64.10.0...26100",
        "xHCI hardware ID": "%devicedesc%=applexhciaffinity_install,acpi\\pnp0d15",
        "hardware AddReg": "addreg=applexhciaffinity_interruptpolicy",
        "specified-processor policy": "hkr,\"interruptmanagement\\affinitypolicy\",\"devicepolicy\",0x00010001,4",
        "normal interrupt priority": "hkr,\"interruptmanagement\\affinitypolicy\",\"devicepriority\",0x00010001,2",
        "E-core assignment mask": "hkr,\"interruptmanagement\\affinitypolicy\",\"assignmentsetoverride\",0x00000001,03,00,00,00,00,00,00,00",
        "catalog": "catalogfile=applexhciaffinity.cat",
        "PnP lockdown": "pnplockdown=1",
    }
    missing = [name for name, value in required.items() if value not in lines]
    if missing:
        raise PackageError("missing constraints: " + ", ".join(missing))

    joined = "\n".join(lines)
    forbidden = {
        "service": r"addservice=|servicebinary=",
        "binary copy": r"copyfiles=|sourcedisksfiles",
        "filter": r"upperfilters|lowerfilters",
        "architecture token": r"\$arch\$",
    }
    violations = [name for name, pattern in forbidden.items() if re.search(pattern, joined)]
    if violations:
        raise PackageError("forbidden content: " + ", ".join(violations))

    binary_suffixes = {".sys", ".dll", ".exe", ".efi"}
    binaries = sorted(
        str(path.relative_to(package))
        for path in package.rglob("*")
        if path.is_file() and path.suffix.casefold() in binary_suffixes
    )
    if binaries:
        raise PackageError("binary payloads present: " + ", ".join(binaries))

    cdf_lines = normalized(cdf)
    if "catattr1=0x10010001:osattr:2:10.0_arm64" not in cdf_lines:
        raise PackageError("catalog is not ARM64-only")
    if cdf_lines[cdf_lines.index("[catalogfiles]") + 1 :] != [
        "<hash>applexhciaffinity.inf=applexhciaffinity.inf"
    ]:
        raise PackageError("catalog must hash only AppleXhciAffinity.inf")

    return {
        "gate": "pass",
        "architecture": "ARM64",
        "hardware_ids": [r"ACPI\PNP0D15"],
        "device_policy": 4,
        "device_priority": 2,
        "assignment_set_override": "03,00,00,00,00,00,00,00",
        "binary_payloads": binaries,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--inf", type=pathlib.Path, required=True)
    parser.add_argument("--cdf", type=pathlib.Path, required=True)
    parser.add_argument("--package", type=pathlib.Path, required=True)
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    try:
        result = validate(args.inf, args.cdf, args.package)
    except (OSError, ValueError) as error:
        print(f"Apple xHCI affinity package: FAIL: {error}")
        return 1
    print(json.dumps(result, indent=2, sort_keys=True) if args.json else "Apple xHCI affinity package: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
