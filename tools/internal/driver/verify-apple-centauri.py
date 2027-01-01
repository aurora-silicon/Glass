#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify an unsigned N1 build against its sources and pinned dependencies."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys

REPO = Path(__file__).resolve().parents[3]
DEVICES = {"AppleCentauriWifi": "PCI\\VEN_106B&DEV_1902", "AppleCentauriBluetooth": "PCI\\VEN_106B&DEV_1903",
           "AppleCentauriBus": "ACPI\\AURA8130"}


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def verify(out):
    receipt = json.loads((out / "build-receipt.json").read_text())
    if receipt.get("schema_version") != 4 or receipt.get("result") != "centauri-drivers-platform-and-control-built":
        raise ValueError("unrecognized build receipt")
    for flag in ("hardware_accessed", "hardware_qualified", "signed"):
        if receipt.get(flag) is not False:
            raise ValueError(f"receipt incorrectly claims {flag}")
    if receipt.get("platform_provider_implemented") is not True:
        raise ValueError("receipt does not identify the built platform provider")
    expected = {f"{name}/{name}.{ext}" for name in DEVICES for ext in ("sys", "inf")}
    expected.add("AppleCentauriPlatform/AppleCentauriPlatform.lib")
    expected.update(f"AppleCentauriWifi/{name}.exe" for name in ("CentauriWifiControl", "CentauriWifiHelper"))
    pe_receipts = {f"{name}/pe-validation.json": (f"{name}/{name}.sys", "native") for name in DEVICES}
    pe_receipts["AppleCentauriWifi/control-pe-validation.json"] = ("AppleCentauriWifi/CentauriWifiControl.exe", "console")
    pe_receipts["AppleCentauriWifi/helper-pe-validation.json"] = ("AppleCentauriWifi/CentauriWifiHelper.exe", "console")
    expected.update(pe_receipts)
    if set(receipt["artifacts"]) != expected:
        raise ValueError("receipt must contain all three drivers, INFs, platform library, Wi-Fi control and helper executables and PE validation receipts")
    for category, base in (("artifacts", out), ("sources", REPO), ("tools", None),
                           ("libraries", None), ("headers", None)):
        entries = receipt[category]
        if not entries:
            raise ValueError(f"missing {category} fingerprints")
        for name, expected_hash in entries.items():
            path = Path(name) if base is None else base / name
            if base and not path.resolve().is_relative_to(base):
                raise ValueError(f"path escapes {category}: {name}")
            if digest(path) != expected_hash:
                raise ValueError(f"hash mismatch in {category}: {name}")
    # Recompute, without overwriting the retained evidence, so a changed outer
    # artifact hash cannot bless a stale or falsely successful PE receipt.
    gate = REPO / "tools/internal/driver/verify-windows-arm64-pe.py"
    inspect_pe = runpy.run_path(str(gate))["inspect"]
    for name, (artifact, kind) in pe_receipts.items():
        expected_pe = {"schema": 1, "passed": True, "windows_execution": False,
                       "gate_sha256": digest(gate), **inspect_pe(out / artifact, kind)}
        if json.loads((out / name).read_text()) != expected_pe:
            raise ValueError(f"PE validation receipt mismatch: {name}")
    readobj = os.environ.get("LLVM_READOBJ", "/opt/homebrew/opt/llvm/bin/llvm-readobj")
    if str(Path(readobj).resolve()) not in receipt["tools"]:
        raise ValueError("PE inspector is not a fingerprinted build tool")
    archive = out / "AppleCentauriPlatform/AppleCentauriPlatform.lib"
    info = subprocess.run([readobj, "--file-headers", "--symbols", str(archive)],
                          text=True, capture_output=True, check=True).stdout
    if info.count("Machine: IMAGE_FILE_MACHINE_ARM64") != 3:
        raise ValueError("platform library must contain three ARM64 objects")
    for symbol in ("cen_core_init", "cen_core_boot", "cen_core_shutdown", "CenPlatformProviderDescribe",
                   "CenPlatformProviderBindRadio", "CenPlatformProviderStop", "cen_pcie_cycle", "cen_pcie_quiet"):
        if f"Name: {symbol}\n" not in info:
            raise ValueError(f"missing platform library symbol: {symbol}")
    for name, device in DEVICES.items():
        binary = out / name / (name + ".sys")
        result = subprocess.run([readobj, "--file-headers", "--coff-imports", str(binary)],
                                text=True, capture_output=True, check=True)
        headers = result.stdout
        for required in ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_NATIVE",
                         "Name: WDFLDR.SYS", "Name: ntoskrnl.exe",
                         "IMAGE_DLL_CHARACTERISTICS_GUARD_CF",
                         "IMAGE_DLL_CHARACTERISTICS_NX_COMPAT"):
            if required not in headers:
                raise ValueError(f"{name}: missing {required}")
        if re.search(r"AddressOfEntryPoint: 0x0\s", headers):
            raise ValueError(f"{name}: no driver entry point")
        if "IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE" in headers:
            raise ValueError(f"{name}: user-mode PE flag")
        imports = re.findall(r"^  Name: (.+)$", headers, re.MULTILINE)
        if {entry.lower() for entry in imports} - {"ntoskrnl.exe", "hal.dll", "wdfldr.sys", "ksecdd.sys", "cng.sys"}:
            raise ValueError(f"{name}: unexpected driver imports: {imports}")
        if name.endswith("Wifi"):
            if "Symbol: WdfVersionBindClass" not in headers or "NetAdapterCx".encode("utf-16le") not in binary.read_bytes():
                raise ValueError("missing NetAdapterCx class binding")
        elif name.endswith("Bluetooth") and "Symbol: BCryptGenRandom" not in headers:
            raise ValueError("missing Bluetooth cryptographic random provider")
        elif name.endswith("Bus") and "Symbol: BCryptHash" not in headers:
            raise ValueError("missing bus firmware hash provider")
        inf = (out / name / (name + ".inf")).read_text()
        for required in (device, "Models.NTarm64.10.0...26100",
                         f"ServiceBinary = %13%\\{name}.sys", "KmdfLibraryVersion = 1.33"):
            if required not in inf:
                raise ValueError(f"{name}: INF missing {required}")
        if re.search(r"\$[A-Z][A-Z0-9_]*\$", inf):
            raise ValueError(f"{name}: unresolved INF token")
    # The control utility never touches a password. The helper service reads one
    # saved profile (wlanapi), decrypts and derives the key (crypt32, bcrypt)
    # and has no console, file or network path.
    for name, title, libraries, symbols in (
            ("CentauriWifiControl", "Wi-Fi control executable", {"kernel32.dll", "shell32.dll", "ntdll.dll"},
             ("DeviceIoControl",)),
            ("CentauriWifiHelper", "Wi-Fi helper service",
             {"kernel32.dll", "advapi32.dll", "wlanapi.dll", "bcrypt.dll", "crypt32.dll", "cfgmgr32.dll", "ole32.dll", "ntdll.dll"},
             ("DeviceIoControl", "StartServiceCtrlDispatcherW", "WlanGetProfile", "CM_Register_Notification"))):
        headers = subprocess.run([readobj, "--file-headers", "--coff-imports", str(out / f"AppleCentauriWifi/{name}.exe")],
                                 text=True, capture_output=True, check=True).stdout
        for required in ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_WINDOWS_CUI", "IMAGE_DLL_CHARACTERISTICS_GUARD_CF",
                         "IMAGE_DLL_CHARACTERISTICS_NX_COMPAT", *(f"Symbol: {symbol}" for symbol in symbols)):
            if required not in headers:
                raise ValueError(f"{title} missing {required}")
        imports = re.findall(r"^  Name: (.+)$", headers, re.MULTILINE)
        if any(entry.lower() not in libraries and not entry.lower().startswith("api-ms-win-crt-") for entry in imports):
            raise ValueError(f"{title}: unexpected user-mode imports: {imports}")
        if name == "CentauriWifiHelper" and re.search(r"Symbol: (Write|Read)(File|Console)", headers):
            raise ValueError(f"{title} can write or read a file or console")
        if re.search(r"AddressOfEntryPoint: 0x0\s", headers):
            raise ValueError(f"{title} has no entry point")
    print(json.dumps({"result": "verified", "artifacts": receipt["artifacts"],
                      "hardware_qualified": False}, sort_keys=True))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    try:
        verify(args.out.resolve())
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
