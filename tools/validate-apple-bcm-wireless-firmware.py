#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate a locally extracted, machine-matched Apple Silicon BCM4388 package."""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import sys


REQUIRED_ROLES = {
    "wifi_firmware",
    "wifi_nvram",
    "wifi_clm",
    "wifi_txcap",
    "wifi_calibration_msf",
    "bluetooth_firmware",
    "bluetooth_ptb",
    "bluetooth_taurus_bf_calibration",
    "bluetooth_taurus_calibration",
}
OPTIONAL_ROLES = {"wifi_signature"}

# Kept for backward-compatible callers expecting the J414s constant.
EXPECTED_MACHINE = {
    "target": "J414s",
    "compatible": "apple,j414s",
    "board_type": "apple,tokara",
}

# Mirrors AppleBcmWifiManifestParse() in drivers/AppleBcmWifi/AppleBcmWifiCore.c.
KNOWN_MACHINES = {
    "J414s": {
        "target": "J414s",
        "compatible": "apple,j414s",
        "board_type": "apple,tokara",
        "board_short": "tokara",
        "board_display": "Tokara",
    },
    "J516c": {
        "target": "J516c",
        "compatible": "apple,j516c",
        "board_type": "apple,jura",
        "board_short": "jura",
        "board_display": "Jura",
    },
    "J514s": {
        "target": "J514s",
        "compatible": "apple,j514s",
        "board_type": "apple,texa",
        "board_short": "texa",
        "board_display": "Texa",
    },
    "J704": {
        "target": "J704",
        "compatible": "apple,j704",
        "board_type": "apple,linosa",
        "board_short": "linosa",
        "board_display": "Linosa",
    },
}

EXPECTED_PCI = {
    "wifi": "14e4:4434",
    "bluetooth": "14e4:5f72",
    "chip": "BCM4388",
}
SHA256 = re.compile(r"[0-9a-fA-F]{64}\Z")
TOKEN = re.compile(r"[A-Za-z0-9]+\Z")
REVISION = re.compile(r"[A-Za-z][0-9]\Z")
VERSION = re.compile(r"[0-9]+\.[0-9]+\Z")

# Mirrors APPLE_BCM_WIFI_MANIFEST_MAX_PATH in AppleBcmWifiCore.h.
MAX_NT_PATH = 260
NT_DRIVE_RE = re.compile(r"[A-Za-z]:\Z")
NT_DEVICE_NAME_RE = re.compile(r"[A-Za-z0-9._-]+\Z")
NT_FORBIDDEN_SEGMENT_CHARS = set('<>:"/\\|?*')
NT_FORBIDDEN_SYSTEM_ROOTS = {
    "windows",
    "winnt",
    "program files",
    "program files (x86)",
    "programdata",
    "system volume information",
    "$recycle.bin",
    "recovery",
    "boot",
    "efi",
}
WINDOWS_RESERVED_DEVICE_NAMES = {
    "con",
    "prn",
    "aux",
    "nul",
    *(f"com{i}" for i in range(1, 10)),
    *(f"lpt{i}" for i in range(1, 10)),
}

# Mirrors ValidateBluetoothSourceName() in AppleBcmWifiCore.c.
BLUETOOTH_VENDOR_NAMES = {
    "u": "USI",
    "a": "AMKOR",
    "m": "MUR",
}


def fail(message: str) -> None:
    raise ValueError(message)


def load_manifest(path: pathlib.Path) -> dict:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        fail(f"cannot read manifest: {exc}")
    if not isinstance(data, dict):
        fail("manifest root must be an object")
    return data


def _resolve_machine_spec(machine: object) -> dict[str, str]:
    if not isinstance(machine, dict):
        fail("machine must be an object")
    target = machine.get("target")
    spec = KNOWN_MACHINES.get(target) if isinstance(target, str) else None
    if spec is None:
        supported = ", ".join(sorted(KNOWN_MACHINES))
        fail(f"machine.target must be one of: {supported} (got {target!r})")
    for key in ("target", "compatible", "board_type"):
        if machine.get(key) != spec[key]:
            fail(f"machine.{key} must be {spec[key]!r}")
    return spec


def validate_identity(data: dict) -> tuple[dict[str, str], dict[str, str]]:
    if data.get("schema_version") != 2:
        fail("schema_version must be 2")
    machine_spec = _resolve_machine_spec(data.get("machine"))
    pci = data.get("pci")
    if not isinstance(pci, dict):
        fail("pci must be an object")
    for key, value in EXPECTED_PCI.items():
        if pci.get(key) != value:
            fail(f"pci.{key} must be {value!r}")

    otp = data.get("otp")
    if not isinstance(otp, dict) or not otp:
        fail("otp must contain values captured from the target")
    required_otp = {
        "wifi_chip_revision": REVISION,
        "wifi_module": TOKEN,
        "wifi_vendor": TOKEN,
        "wifi_version": VERSION,
        "antenna_sku": TOKEN,
        "bluetooth_stepping": REVISION,
        "bluetooth_vendor": TOKEN,
    }
    missing = sorted(required_otp.keys() - otp.keys())
    extra = sorted(otp.keys() - required_otp.keys())
    if missing:
        fail("missing otp fields: " + ", ".join(missing))
    if extra:
        fail("unknown otp fields: " + ", ".join(extra))
    for key, pattern in required_otp.items():
        value = otp.get(key)
        if not isinstance(value, str) or not value or "REPLACE" in value:
            fail(f"otp.{key} is not populated from the target")
        if not pattern.fullmatch(value):
            fail(f"otp.{key} has an invalid format: {value!r}")

    source = data.get("firmware_source")
    if not isinstance(source, dict):
        fail("firmware_source must be an object")
    expected_family = "C-4388__s-" + otp["wifi_chip_revision"].upper()
    if source.get("wifi_family") != expected_family:
        fail(f"firmware_source.wifi_family must be {expected_family!r}")
    return otp, machine_spec


def asahi_wifi_board_candidates(
    otp: dict[str, str], board_type: str = EXPECTED_MACHINE["board_type"]
) -> list[str]:
    board = board_type
    module = otp["wifi_module"]
    vendor = otp["wifi_vendor"]
    version = otp["wifi_version"]
    antenna = otp["antenna_sku"]
    return [
        f"{board}-{module}-{vendor}-{version}-{antenna}",
        f"{board}-{module}-{vendor}-{version}",
        f"{board}-{module}-{vendor}",
        f"{board}-{module}",
        f"{board}-{antenna}",
        board,
    ]


def _fixed_source_names(board_short: str) -> dict[str, str]:
    return {
        "wifi_firmware": f"{board_short}.trx",
        "wifi_clm": f"{board_short}.clmb",
        "wifi_txcap": f"{board_short}.txcb",
        "wifi_signature": f"{board_short}.sig",
        "wifi_calibration_msf": "wifi-calibration-msf.bin",
        "bluetooth_taurus_bf_calibration": "bluetooth-taurus-calibration-bf.bin",
        "bluetooth_taurus_calibration": "bluetooth-taurus-calibration.bin",
    }


def validate_source_selection(
    otp: dict[str, str],
    by_role: dict[str, dict],
    machine_spec: dict[str, str] | None = None,
) -> None:
    if machine_spec is None:
        machine_spec = KNOWN_MACHINES["J414s"]
    board_short = machine_spec["board_short"]
    board_display = machine_spec["board_display"]

    for role, expected in _fixed_source_names(board_short).items():
        entry = by_role.get(role)
        if entry is not None and entry.get("source_name") != expected:
            fail(f"{role}.source_name must be {expected!r}")

    nvram_pattern = re.compile(
        rf"P-{re.escape(board_short)}(?:-(?P<antenna>[A-Za-z0-9]+))?_M-"
        r"(?P<module>[A-Za-z0-9]+)_V-(?P<vendor>[A-Za-z0-9]+)__m-"
        r"(?P<version>[0-9]+\.[0-9]+)\.txt\Z"
    )
    nvram_name = by_role["wifi_nvram"].get("source_name")
    if not isinstance(nvram_name, str):
        fail("wifi_nvram.source_name must be populated")
    match = nvram_pattern.fullmatch(nvram_name)
    if match is None:
        fail(f"wifi_nvram.source_name is not a {board_display} Apple NVRAM name")
    for field, otp_key in (
        ("module", "wifi_module"),
        ("vendor", "wifi_vendor"),
        ("version", "wifi_version"),
    ):
        if match.group(field) != otp[otp_key]:
            fail(
                f"wifi_nvram {field} {match.group(field)!r} does not match "
                f"otp.{otp_key} {otp[otp_key]!r}"
            )
    if match.group("antenna") not in (None, otp["antenna_sku"]):
        fail("wifi_nvram antenna suffix does not match otp.antenna_sku")

    expected_bt_vendor = BLUETOOTH_VENDOR_NAMES.get(otp["bluetooth_vendor"])
    if expected_bt_vendor is None:
        fail(
            "bluetooth OTP vendor has no proven macOS-filename mapping: "
            f"{otp['bluetooth_vendor']!r}"
        )
    bt_pattern = re.compile(
        rf"BCM4388(?P<stepping>[A-Za-z][0-9])_.*_{re.escape(board_display)}_.*"
        r"\.(?P<suffix>bin|ptb)\Z",
        re.IGNORECASE,
    )
    for role, suffix in (
        ("bluetooth_firmware", "bin"),
        ("bluetooth_ptb", "ptb"),
    ):
        source_name = by_role[role].get("source_name")
        if not isinstance(source_name, str):
            fail(f"{role}.source_name must be populated")
        match = bt_pattern.fullmatch(source_name)
        if match is None:
            fail(f"{role}.source_name is not a board-matched {board_display} name")
        if match.group("suffix").lower() != suffix:
            fail(f"{role}.source_name must end in .{suffix}")
        if match.group("stepping").lower() != otp["bluetooth_stepping"].lower():
            fail(f"{role} stepping does not match otp.bluetooth_stepping")
        if f"_{expected_bt_vendor}_" not in source_name.upper():
            fail(f"{role} vendor does not match otp.bluetooth_vendor")


def _has_control_chars(value: str) -> bool:
    return any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in value)


def _validate_nt_segment(segment: str, context: str) -> None:
    if not segment:
        fail(f"{context} contains an empty path segment")
    if _has_control_chars(segment):
        fail(f"{context} contains control characters: {segment!r}")
    if segment in (".", ".."):
        fail(f"{context} contains disallowed path traversal segment: {segment!r}")
    if ":" in segment:
        fail(f"{context} contains disallowed ':' (NTFS ADS): {segment!r}")
    if any(ch in NT_FORBIDDEN_SEGMENT_CHARS for ch in segment):
        fail(f"{context} contains illegal Windows path characters: {segment!r}")
    if segment[-1] in (" ", "."):
        fail(f"{context} must not end with a trailing space or dot: {segment!r}")
    stem = segment.split(".", 1)[0].lower()
    if stem in WINDOWS_RESERVED_DEVICE_NAMES:
        fail(f"{context} uses reserved Windows device name: {segment!r}")


def validate_nt_device_root(
    device_root: str, *, context: str = "device_root"
) -> str:
    if not isinstance(device_root, str) or not device_root:
        fail(f"{context} must be a non-empty NT object-manager directory path")
    if len(device_root) >= MAX_NT_PATH:
        fail(f"{context} exceeds maximum NT path length ({MAX_NT_PATH - 1} chars)")
    if _has_control_chars(device_root):
        fail(f"{context} contains control characters: {device_root!r}")
    if "/" in device_root:
        fail(f"{context} uses '/' inside an NT object-manager path")
    if "\\\\" in device_root:
        fail(f"{context} contains an empty path segment: {device_root!r}")

    # Normalize at most a single trailing backslash cleanly (double trailing
    # backslashes were already rejected above).
    normalized = device_root[:-1] if device_root.endswith("\\") else device_root

    if normalized.startswith("\\??\\"):
        remainder = normalized[len("\\??\\") :]
        segments = remainder.split("\\")
        if len(segments) < 2:
            fail(
                f"{context} must include a drive and subdirectory under \\??\\ "
                f"(got {device_root!r})"
            )
        drive = segments[0]
        if not NT_DRIVE_RE.fullmatch(drive):
            fail(
                f"{context} must start with a valid \\??\\<Drive>:\\ prefix "
                f"(got {device_root!r})"
            )
        dir_segments = segments[1:]
    elif normalized.startswith("\\Device\\"):
        remainder = normalized[len("\\Device\\") :]
        segments = remainder.split("\\")
        if len(segments) < 2:
            fail(
                f"{context} must include a device object and subdirectory under "
                f"\\Device\\ (got {device_root!r})"
            )
        device_name = segments[0]
        if (
            device_name in (".", "..")
            or not NT_DEVICE_NAME_RE.fullmatch(device_name)
            or device_name[-1] in (" ", ".")
        ):
            fail(f"{context} has an invalid NT device name: {device_name!r}")
        dir_segments = segments[1:]
    else:
        fail(
            f"{context} must start with '\\??\\' or '\\Device\\' "
            f"(got {device_root!r})"
        )

    for seg in dir_segments:
        _validate_nt_segment(seg, context)

    if dir_segments[0].lower() in NT_FORBIDDEN_SYSTEM_ROOTS:
        fail(
            f"{context} targets a forbidden Windows system directory: "
            f"{normalized!r}"
        )

    return normalized


def _parse_nt_blob_path(role: str, raw_path: str) -> tuple[str, str]:
    context = f"{role}.path"
    if len(raw_path) >= MAX_NT_PATH:
        fail(f"{context} exceeds maximum NT path length ({MAX_NT_PATH - 1} chars)")
    if _has_control_chars(raw_path):
        fail(f"{context} contains control characters: {raw_path!r}")
    if "/" in raw_path:
        fail(f"{context} uses '/' inside an NT object-manager path")
    if raw_path.endswith("\\"):
        fail(f"{context} must not end with a trailing backslash: {raw_path!r}")
    if "\\\\" in raw_path:
        fail(f"{context} contains an empty path segment: {raw_path!r}")

    nt_dir, sep, leaf = raw_path.rpartition("\\")
    if not sep or not leaf:
        fail(f"{context} is not a valid NT object-manager file path: {raw_path!r}")
    normalized_dir = validate_nt_device_root(nt_dir, context=context)
    _validate_nt_segment(leaf, context=f"{context} leaf")
    return normalized_dir, leaf


def _resolve_relative_blob_path(
    root: pathlib.Path, role: str, raw_path: str
) -> pathlib.Path:
    context = f"{role}.path"
    if _has_control_chars(raw_path):
        fail(f"{context} contains control characters: {raw_path!r}")
    if raw_path.startswith("/") or raw_path.startswith("\\"):
        fail(f"{context} escapes the package directory (must be relative): {raw_path!r}")
    if "\\" in raw_path:
        fail(f"{context} contains disallowed backslash in relative path: {raw_path!r}")
    if raw_path.endswith("/"):
        fail(f"{context} must not end with a trailing slash: {raw_path!r}")

    cur = root
    for seg in raw_path.split("/"):
        _validate_nt_segment(seg, context=context)
        cur = cur / seg
        if cur.is_symlink():
            fail(f"{context} must not traverse or target a symlink: {raw_path!r}")

    candidate = cur.resolve()
    try:
        candidate.relative_to(root)
    except ValueError:
        fail(f"{context} escapes the package directory")
    return candidate


def _resolve_blob_candidate(
    root: pathlib.Path,
    role: str,
    raw_path: str,
    *,
    expected_nt_dir: str | None = None,
) -> tuple[pathlib.Path, str | None]:
    root = root.resolve()
    if raw_path.startswith("\\??\\") or raw_path.startswith("\\Device\\"):
        nt_dir, leaf = _parse_nt_blob_path(role, raw_path)
        if expected_nt_dir is not None and nt_dir != expected_nt_dir:
            fail(
                f"{role}.path NT directory prefix {nt_dir!r} does not match "
                f"expected --device-root {expected_nt_dir!r}"
            )
        local_target = root / leaf
        if local_target.is_symlink():
            fail(f"{role}.path must not target a symlink: {local_target}")
        candidate = local_target.resolve()
        try:
            candidate.relative_to(root)
        except ValueError:
            fail(f"{role}.path escapes the package directory")
        return candidate, nt_dir

    if expected_nt_dir is not None:
        fail(
            f"{role}.path {raw_path!r} is not an NT object-manager path "
            f"matching --device-root {expected_nt_dir!r}"
        )
    return _resolve_relative_blob_path(root, role, raw_path), None


def validate_files(
    data: dict,
    root: pathlib.Path,
    *,
    device_root: str | None = None,
) -> list[tuple[str, str, int]]:
    entries = data.get("files")
    if not isinstance(entries, list):
        fail("files must be an array")
    by_role: dict[str, dict] = {}
    for entry in entries:
        if not isinstance(entry, dict) or not isinstance(entry.get("role"), str):
            fail("each file entry must contain a string role")
        role = entry["role"]
        if role in by_role:
            fail(f"duplicate role: {role}")
        by_role[role] = entry
    missing = sorted(REQUIRED_ROLES - by_role.keys())
    allowed_roles = REQUIRED_ROLES | OPTIONAL_ROLES
    extra = sorted(by_role.keys() - allowed_roles)
    if missing:
        fail("missing roles: " + ", ".join(missing))
    if extra:
        fail("unknown roles: " + ", ".join(extra))

    otp, machine_spec = validate_identity(data)
    validate_source_selection(otp, by_role, machine_spec)

    expected_nt_dir = (
        validate_nt_device_root(device_root, context="--device-root")
        if device_root is not None
        else None
    )

    verified = []
    root = root.resolve()
    seen_path_mode: str | None = None
    observed_nt_dir: str | None = None
    for role in sorted(by_role):
        entry = by_role[role]
        relative = entry.get("path")
        source_name = entry.get("source_name")
        expected_hash = entry.get("sha256")
        if not isinstance(relative, str) or not relative or "REPLACE" in relative:
            fail(f"{role}.path is not populated")
        if not isinstance(expected_hash, str) or not SHA256.fullmatch(expected_hash):
            fail(f"{role}.sha256 must be a 64-digit SHA-256 digest")
        if not isinstance(source_name, str) or not source_name or "REPLACE" in source_name:
            fail(f"{role}.source_name is not populated")
        candidate, nt_dir = _resolve_blob_candidate(
            root, role, relative, expected_nt_dir=expected_nt_dir
        )
        mode = "nt" if nt_dir is not None else "relative"
        if seen_path_mode is None:
            seen_path_mode = mode
        elif mode != seen_path_mode:
            fail(
                f"{role}.path mixes NT object-manager paths and relative paths "
                "within the same manifest"
            )
        if nt_dir is not None:
            if observed_nt_dir is None:
                observed_nt_dir = nt_dir
            elif nt_dir != observed_nt_dir:
                fail(
                    f"{role}.path NT directory prefix {nt_dir!r} does not match "
                    f"other roles ({observed_nt_dir!r})"
                )
        if not candidate.is_file():
            fail(f"{role} file does not exist: {candidate}")
        digest = hashlib.sha256(candidate.read_bytes()).hexdigest()
        if digest.lower() != expected_hash.lower():
            fail(f"{role} SHA-256 mismatch: expected {expected_hash}, got {digest}")
        verified.append((role, relative, candidate.stat().st_size))
    return verified


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("manifest", type=pathlib.Path)
    parser.add_argument(
        "--root",
        type=pathlib.Path,
        help="package root; defaults to the manifest directory",
    )
    parser.add_argument(
        "--device-root",
        default=None,
        help=(
            "expected Windows NT directory prefix for NT-path manifests "
            r"(e.g. \??\C:\NTASI\wireless)"
        ),
    )
    args = parser.parse_args()
    try:
        data = load_manifest(args.manifest)
        root = args.root if args.root is not None else args.manifest.parent
        verified = validate_files(data, root, device_root=args.device_root)
    except ValueError as exc:
        print(f"wireless firmware package invalid: {exc}", file=sys.stderr)
        return 2
    for role, relative, size in verified:
        print(f"verified {role}: {relative} ({size} bytes)")
    board_type = data["machine"]["board_type"]
    target = data["machine"]["target"]
    print("Asahi Wi-Fi board fallback order:")
    for candidate in asahi_wifi_board_candidates(data["otp"], board_type):
        print(f"  {candidate}")
    print(f"{target} BCM4388 firmware package verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
