#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fail-closed verifier for an AppleNvme read-only validation build."""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path


class VerificationError(RuntimeError):
    """The package does not implement the validation-only contract."""


EXPECTED_MODE = {
    "schema": "1",
    "mode": "readonly-validation",
    "require_read_only": "1",
    "binary_marker": "NTASI_APPLE_NVME_READONLY_REQUIRED=1",
}
EXPECTED_PARAMETERS = [
    "profile=t8015;sart=0;readonly=1",
    "profile=modern;sart=2;readonly=1",
    "profile=modern;sart=3;readonly=1",
    "profile=modern;sart=4;readonly=1",
]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise VerificationError(message)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def parse_mode(path: Path) -> dict[str, str]:
    result: dict[str, str] = {}
    for raw_line in path.read_text(encoding="utf-8").splitlines():
        require("=" in raw_line, f"invalid BUILD-MODE line: {raw_line!r}")
        key, value = raw_line.split("=", 1)
        require(key not in result and key != "", f"duplicate/empty BUILD-MODE key: {key!r}")
        result[key] = value
    require(result == EXPECTED_MODE, f"BUILD-MODE differs: {result!r}")
    return result


def section(text: str, name: str) -> str:
    match = re.search(
        rf"^\[{re.escape(name)}\]\s*$([\s\S]*?)(?=^\[|\Z)",
        text,
        re.MULTILINE | re.IGNORECASE,
    )
    require(match is not None, f"INF is missing [{name}]")
    return match.group(1)


def verify(package: Path, readobj: Path) -> dict[str, object]:
    package = package.resolve()
    required = {
        "sys": package / "AppleNvme.sys",
        "inf": package / "AppleNvme.inf",
        "mode": package / "BUILD-MODE.txt",
    }
    for label, path in required.items():
        require(path.is_file(), f"missing {label}: {path}")
    require(readobj.is_file(), f"missing llvm-readobj: {readobj}")

    mode = parse_mode(required["mode"])
    inf = required["inf"].read_text(encoding="utf-8", errors="strict")
    require("$READONLY_PARAMETER$" not in inf and
            "$DRIVER_PARAMETER_FLAGS$" not in inf and
            "$ARCH$" not in inf,
            "INF contains unresolved build variables")
    parameters = re.findall(
        r'^\s*HKR\s*,\s*"Parameters\\Device"\s*,\s*"DriverParameter"\s*,'
        r'\s*0x00000000\s*,\s*"([^"]+)"\s*$',
        inf,
        re.MULTILINE | re.IGNORECASE,
    )
    require(parameters == EXPECTED_PARAMETERS,
            f"INF DriverParameter set differs: {parameters!r}")
    # 2026-07-31: the SART services are DEMAND start (3), not boot start (0).
    #
    # Boot start was the cause of an INF/registry race that bugchecked 0x7B on
    # the boot AFTER a deploy: `dism` re-runs AddService and reverts registry
    # patches, so the service came back boot-start with no device to bind. The
    # premise for boot start ("the boot disk is ANS") is also false -- Windows
    # boots from the external USB SSD, and NTAS2003 is PnP-enumerated by ACPI,
    # so PnP loads the service on demand when it enumerates the devnode.
    #
    # This assertion is kept, inverted, rather than deleted: a silent
    # regression back to StartType=0 costs a boot, so it must stay checkable.
    for sart_section in (
        "AppleNvme_Sart2_Service",
        "AppleNvme_Sart3_Service",
        "AppleNvme_Sart4_Service",
    ):
        require(
            re.search(r'^\s*StartType\s*=\s*3\s*$',
                      section(inf, sart_section), re.MULTILINE) is not None,
            f"{sart_section} is not demand-start (StartType=3)",
        )
    require(
        re.search(r'^\s*HKR\s*,\s*"Interrupt Management\\Affinity Policy"\s*,\s*"DevicePolicy"\s*,\s*0x00010001\s*,\s*3\s*$', inf, re.MULTILINE | re.IGNORECASE) is not None,
        "INF does not install DevicePolicy=3",
    )

    image = required["sys"].read_bytes()
    marker = EXPECTED_MODE["binary_marker"].encode("ascii")
    require(marker in image, "SYS lacks the compiled read-only-required marker")
    require(b"NTASI_APPLE_NVME_READONLY_REQUIRED=0" not in image,
            "SYS contains the standard writable build marker")

    result = subprocess.run(
        [str(readobj), "--file-headers", "--coff-imports", str(required["sys"])],
        check=False,
        capture_output=True,
        text=True,
    )
    require(result.returncode == 0, f"llvm-readobj failed: {result.stderr.strip()}")
    require("IMAGE_FILE_MACHINE_ARM64" in result.stdout, "SYS is not ARM64")
    require("Name: storport.sys" in result.stdout, "SYS does not import StorPort")
    require("Symbol: StorPortSynchronizeAccess" in result.stdout,
            "SYS lacks ISR/poller synchronization")

    records = {
        label: {
            "file": path.name,
            "size": path.stat().st_size,
            "sha256": sha256(path),
        }
        for label, path in required.items()
    }
    return {
        "schema_version": 1,
        "result": "eligible-for-read-only-storport-packaging",
        "package": str(package),
        "mode": mode,
        "inf_driver_parameters": parameters,
        "contracts": {
            "write_cdbs": "DATA PROTECT / WRITE PROTECTED",
            "synchronize_cache": "no-op success",
            "srb_flush_shutdown": "no-op success",
            "mode_sense_write_protect": True,
            "caches_data": False,
        },
        "files": records,
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("package", type=Path)
    parser.add_argument(
        "--llvm-readobj",
        type=Path,
        default=Path("/opt/homebrew/opt/llvm/bin/llvm-readobj"),
    )
    parser.add_argument("--json-out", type=Path)
    args = parser.parse_args()
    try:
        report = verify(args.package, args.llvm_readobj)
    except VerificationError as exc:
        parser.error(str(exc))
    encoded = json.dumps(report, indent=2, sort_keys=True) + "\n"
    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(encoded, encoding="utf-8")
    print(encoded, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
