#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
r"""Extract a machine-matched J704 (MacBook Pro M5 / Mac17,2) BCM4388 wireless bundle on macOS.

Sudo-free extractor for ANY MacBook Pro M5 (`Mac17,2` / `J704`, `T8142`,
`apple,linosa`):
  * reads live IODeviceTree (`wlan`, `bluetooth`, root `compatible`) for the
    board module (`linosa`), antenna SKU (`X0`, `X2`, `X3`, `ID`), factory IEEE
    `local-mac-address`, and unit-specific RF calibration blobs
    (`wifi-calibration-msf`, `bluetooth-taurus-calibration-bf`,
    `bluetooth-taurus-calibration`);
  * reads live IOService (`AppleBCMWLANBusInterfacePCIe` / `AppleBCMWLANCore`)
    for the converged BCM4388 OTP selectors (`s=C2`, `M=WLMT`, `V=a` AMKOR vs
    `V=u` USI vs `V=m` MUR, `m=4.9`) and `IO80211CountryCode`, cross-checked
    against `SPBluetoothDataType` when Bluetooth is active;
  * pulls exact matching Wi-Fi and Bluetooth firmware files from
    `/usr/share/firmware/{wifi,bluetooth}`;
  * emits a schema-2 `manifest.json` validated by
    `tools/validate-apple-bcm-wireless-firmware.py` and accepted directly by
    `AppleBcmWifi.sys` / `AppleBcmBluetooth.sys` at `\??\C:\NTASI\wireless\`,
    alongside per-machine configuration (`wireless-machine-config.json` and
    `apply-wireless-config.ps1`) carrying `ProvisionedMacAddress` and
    `ActiveCountry`;
  * writes pure file bytes without copying macOS extended attributes so ExFAT
    and FAT32 destinations never acquire AppleDouble (`._*`) sidecar files.
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import pathlib
import plistlib
import re
import secrets
import stat
import subprocess
import sys


ROLE_ORDER = (
    "wifi_firmware",
    "wifi_nvram",
    "wifi_clm",
    "wifi_txcap",
    "wifi_calibration_msf",
    "wifi_signature",
    "bluetooth_firmware",
    "bluetooth_ptb",
    "bluetooth_taurus_bf_calibration",
    "bluetooth_taurus_calibration",
)

BLUETOOTH_VENDOR_MAP = {
    "a": "AMKOR",
    "u": "USI",
    "m": "MUR",
}
VENDOR_TOKEN_TO_CODE = {v: k for k, v in BLUETOOTH_VENDOR_MAP.items()}

DEFAULT_STORE_ROOT = pathlib.Path("/usr/share/firmware")
DEFAULT_DEVICE_ROOT = r"\??\C:\NTASI\wireless"

REVISION_RE = re.compile(r"[A-Za-z][0-9]\Z")
TOKEN_RE = re.compile(r"[A-Za-z0-9]+\Z")
VERSION_RE = re.compile(r"[0-9]+\.[0-9]+\Z")
MAC_HEX_RE = re.compile(r"[0-9a-fA-F]{12}\Z")
COUNTRY_RE = re.compile(r"[A-Z]{2}\Z")
INVALID_COUNTRY_CODES = {"00", "XX", "XZ", "ZZ"}


def fail(message: str) -> None:
    raise ValueError(message)


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _format_mac(raw_or_str: bytes | str) -> str:
    if isinstance(raw_or_str, bytes):
        if len(raw_or_str) < 6:
            fail(f"MAC byte array too short ({len(raw_or_str)} bytes)")
        hex12 = raw_or_str[:6].hex()
    else:
        cleaned = re.sub(r"[:\-\.]", "", raw_or_str.strip())
        if not MAC_HEX_RE.fullmatch(cleaned):
            fail(f"invalid MAC address format: {raw_or_str!r}")
        hex12 = cleaned.lower()

    octets = bytes.fromhex(hex12)
    if octets == b"\x00" * 6 or octets == b"\xff" * 6:
        fail(f"all-zero or broadcast MAC address is not valid: {hex12}")
    if octets == b"\x02\x00\x00\x00\x00\x00":
        fail("refusing macOS TCC-redacted dummy MAC address 02:00:00:00:00:00")
    if (octets[0] & 0x01) != 0:
        fail(f"MAC address has multicast bit set (must be unicast): {hex12}")
    return ":".join(f"{b:02x}" for b in octets)


def _try_format_mac(raw_or_str: bytes | str | None) -> str | None:
    if not raw_or_str:
        return None
    try:
        return _format_mac(raw_or_str)
    except ValueError:
        return None


def _parse_country(io80211_country: str | None, apple_locale: str | None) -> str | None:
    if isinstance(io80211_country, str):
        cc = io80211_country.strip().upper()
        if COUNTRY_RE.fullmatch(cc) and cc not in INVALID_COUNTRY_CODES:
            return cc

    if isinstance(apple_locale, str) and apple_locale.strip():
        loc = apple_locale.strip()
        # Handle e.g. "en_GB@rg=jpzzzz" -> "JP" first, then "en_US" -> "US".
        rg_match = re.search(r"@rg=([A-Za-z]{2})", loc)
        if rg_match:
            cc = rg_match.group(1).upper()
            if COUNTRY_RE.fullmatch(cc) and cc not in INVALID_COUNTRY_CODES:
                return cc
        base = loc.split("@", 1)[0]
        parts = re.split(r"[_\-]", base)
        if len(parts) >= 2:
            cc = parts[1].upper()
            if COUNTRY_RE.fullmatch(cc) and cc not in INVALID_COUNTRY_CODES:
                return cc

    return None


def _parse_otp_from_strings(text: str) -> dict[str, str]:
    found: dict[str, str] = {}
    for key, pat in (
        ("s", r"\bs=([A-Za-z][0-9])\b"),
        ("M", r"\bM=([A-Za-z0-9]+)\b"),
        ("V", r"\bV=([A-Za-z0-9]+)\b"),
        ("m", r"\bm=([0-9]+\.[0-9]+)\b"),
    ):
        m = re.search(pat, text)
        if m:
            found[key] = m.group(1)
    return found


def _extract_otp(
    probe: dict, *, antenna_sku_override: str | None = None
) -> dict[str, str]:
    wlan_dt = probe.get("wlan_dt") or {}
    wlan_svc = probe.get("wlan_service") or {}
    sp_bt = probe.get("sp_bluetooth") or {}

    hw = wlan_svc.get("HWIdentifiers")
    parsed: dict[str, str] = {}
    if isinstance(hw, dict) and hw:
        for k in ("s", "M", "V", "m"):
            val = hw.get(k)
            if isinstance(val, str) and val.strip():
                parsed[k] = val.strip()

    if len(parsed) < 4:
        mod_info = wlan_svc.get("ModuleInfo")
        if isinstance(mod_info, str):
            for k, v in _parse_otp_from_strings(mod_info).items():
                parsed.setdefault(k, v)

    if len(parsed) < 4:
        raw_otp = wlan_svc.get("OTP")
        if isinstance(raw_otp, (bytes, bytearray)):
            ascii_chunks = "".join(
                chr(b) if 32 <= b < 127 else " " for b in raw_otp
            )
            for k, v in _parse_otp_from_strings(ascii_chunks).items():
                parsed.setdefault(k, v)

    missing = [k for k in ("s", "M", "V", "m") if k not in parsed]
    if missing:
        fail(
            "could not determine BCM4388 Wi-Fi OTP selectors from IOService "
            f"(missing: {', '.join(missing)})"
        )

    wifi_rev = parsed["s"].upper()
    wifi_module = parsed["M"]
    wifi_vendor = parsed["V"].lower()
    wifi_version = parsed["m"]

    if wifi_vendor not in BLUETOOTH_VENDOR_MAP:
        fail(
            f"BCM4388 OTP vendor {wifi_vendor!r} has no proven firmware mapping "
            f"(supported: {sorted(BLUETOOTH_VENDOR_MAP)})"
        )

    if antenna_sku_override is not None:
        antenna_sku = antenna_sku_override.strip()
        if (
            not antenna_sku
            or antenna_sku != antenna_sku_override
            or not TOKEN_RE.fullmatch(antenna_sku)
        ):
            fail(f"invalid --antenna-sku token: {antenna_sku_override!r}")
    else:
        sku_bytes = wlan_dt.get("wifi-antenna-sku-info")
        if not isinstance(sku_bytes, (bytes, bytearray)) or len(sku_bytes) < 10:
            got_len = (
                f"{len(sku_bytes)} bytes"
                if isinstance(sku_bytes, (bytes, bytearray))
                else "absent"
            )
            fail(
                "missing or truncated IODeviceTree wifi-antenna-sku-info "
                f"(expected >= 10 bytes, got {got_len}); pass --antenna-sku <SKU> "
                "explicitly only if verified for this machine"
            )
        raw_sku = bytes(sku_bytes[8:16]).split(b"\x00", 1)[0]
        try:
            antenna_sku = raw_sku.decode("ascii").strip()
        except UnicodeDecodeError:
            fail(
                f"non-ASCII wifi-antenna-sku-info bytes: {raw_sku!r}; "
                "pass --antenna-sku <SKU> explicitly only if verified for this machine"
            )
        if not antenna_sku or not TOKEN_RE.fullmatch(antenna_sku):
            fail(
                f"missing or invalid wifi-antenna-sku-info token: {raw_sku!r}; "
                "pass --antenna-sku <SKU> explicitly only if verified for this machine"
            )

    bt_stepping = wifi_rev.lower()
    bt_chipset = sp_bt.get("controller_chipset")
    if isinstance(bt_chipset, str) and bt_chipset.strip():
        m = re.search(r"4388([A-Za-z][0-9])", bt_chipset)
        if m:
            bt_stepping = m.group(1).lower()

    if not REVISION_RE.fullmatch(wifi_rev) or not REVISION_RE.fullmatch(bt_stepping):
        fail(f"invalid BCM4388 stepping revision: wifi={wifi_rev!r} bt={bt_stepping!r}")
    if not TOKEN_RE.fullmatch(wifi_module) or not VERSION_RE.fullmatch(wifi_version):
        fail(f"invalid BCM4388 module/version: M={wifi_module!r} m={wifi_version!r}")

    return {
        "wifi_chip_revision": wifi_rev,
        "wifi_module": wifi_module,
        "wifi_vendor": wifi_vendor,
        "wifi_version": wifi_version,
        "antenna_sku": antenna_sku,
        "bluetooth_stepping": bt_stepping,
        "bluetooth_vendor": wifi_vendor,
    }


def _select_store_files(
    store_root: pathlib.Path, otp: dict[str, str], bt_fw_version: str | None
) -> dict[str, pathlib.Path]:
    wifi_family = "C-4388__s-" + otp["wifi_chip_revision"].upper()
    family_dir = store_root / "wifi" / wifi_family
    bt_dir = store_root / "bluetooth"
    if not family_dir.is_dir():
        fail(f"Wi-Fi firmware family directory not found: {family_dir}")
    if not bt_dir.is_dir():
        fail(f"Bluetooth firmware directory not found: {bt_dir}")

    selected: dict[str, pathlib.Path] = {}
    for role, filename, required in (
        ("wifi_firmware", "linosa.trx", True),
        ("wifi_clm", "linosa.clmb", True),
        ("wifi_txcap", "linosa.txcb", True),
        ("wifi_signature", "linosa.sig", False),
    ):
        candidate = family_dir / filename
        if candidate.is_file():
            selected[role] = candidate
        elif required:
            fail(f"missing required Wi-Fi firmware file: {candidate}")

    sku_nvram = (
        family_dir
        / f"P-linosa-{otp['antenna_sku']}_M-{otp['wifi_module']}_V-{otp['wifi_vendor']}__m-{otp['wifi_version']}.txt"
    )
    base_nvram = (
        family_dir
        / f"P-linosa_M-{otp['wifi_module']}_V-{otp['wifi_vendor']}__m-{otp['wifi_version']}.txt"
    )
    if sku_nvram.is_file():
        selected["wifi_nvram"] = sku_nvram
    elif base_nvram.is_file():
        selected["wifi_nvram"] = base_nvram
    else:
        fail(
            f"no matching J704 linosa NVRAM in {family_dir} for "
            f"SKU={otp['antenna_sku']} M={otp['wifi_module']} "
            f"V={otp['wifi_vendor']} m={otp['wifi_version']}"
        )

    vendor_token = BLUETOOTH_VENDOR_MAP[otp["bluetooth_vendor"]]
    stepping_upper = otp["bluetooth_stepping"].upper()
    all_linosa_bt = [
        p
        for p in sorted(bt_dir.iterdir())
        if p.is_file()
        and p.name.upper().startswith(f"BCM4388{stepping_upper}_")
        and "_LINOSA_" in p.name.upper()
    ]

    # Cross-check live Bluetooth firmware version if active: if macOS Bluetooth
    # loaded a version belonging to a DIFFERENT vendor (e.g. USI vs AMKOR), fail closed.
    if isinstance(bt_fw_version, str) and bt_fw_version.strip():
        ver_token = f"_{bt_fw_version.strip()}_"
        ver_matches = [
            p for p in all_linosa_bt if ver_token in p.name and p.suffix.lower() == ".bin"
        ]
        if ver_matches and not any(f"_{vendor_token}_" in p.name.upper() for p in ver_matches):
            other_names = ", ".join(p.name for p in ver_matches)
            fail(
                f"Wi-Fi/Bluetooth vendor conflict: Wi-Fi OTP reported V={otp['wifi_vendor']} "
                f"({vendor_token}), but live Bluetooth firmware {bt_fw_version} matches {other_names}"
            )

    for role, suffix in (("bluetooth_firmware", ".bin"), ("bluetooth_ptb", ".ptb")):
        candidates = [
            p
            for p in all_linosa_bt
            if p.suffix.lower() == suffix and f"_{vendor_token}_" in p.name.upper()
        ]
        if not candidates:
            fail(
                f"no J704 Linosa Bluetooth {suffix} in {bt_dir} for "
                f"stepping={stepping_upper} vendor={vendor_token}"
            )
        if len(candidates) > 1 and role == "bluetooth_firmware" and bt_fw_version:
            exact_ver = [p for p in candidates if f"_{bt_fw_version.strip()}_" in p.name]
            if len(exact_ver) == 1:
                candidates = exact_ver
        if len(candidates) > 1 and role == "bluetooth_ptb":
            finals = [p for p in candidates if "_FINAL" in p.name.upper()]
            if len(finals) == 1:
                candidates = finals
        if len(candidates) > 1:
            # Deterministic latest-filename tie-breaker only within exact board+stepping+vendor.
            candidates = [sorted(candidates, key=lambda p: p.name)[-1]]
        selected[role] = candidates[0]

    return selected


def _load_validator_module():
    validator_path = pathlib.Path(__file__).resolve().parent / "validate-apple-bcm-wireless-firmware.py"
    spec = importlib.util.spec_from_file_location("validate_apple_bcm_wireless_firmware", validator_path)
    if spec is None or spec.loader is None:
        fail(f"cannot load validator script: {validator_path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def probe_live_macos() -> dict:
    """Read live J704 IODeviceTree, IOService, en0 MAC, and locale without sudo."""
    root_raw = subprocess.check_output(
        ["ioreg", "-a", "-rd1", "-c", "IOPlatformExpertDevice"]
    )
    root_plist = plistlib.loads(root_raw)
    compatible = b""
    if isinstance(root_plist, list):
        for entry in root_plist:
            if isinstance(entry, dict) and isinstance(
                entry.get("compatible"), (bytes, bytearray)
            ):
                compatible = bytes(entry["compatible"])
                break

    def merge_dt_nodes(name: str) -> dict:
        out: dict = {}
        proc = subprocess.run(
            ["ioreg", "-a", "-rd1", "-p", "IODeviceTree", "-n", name],
            capture_output=True,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            for item in plistlib.loads(proc.stdout):
                if isinstance(item, dict):
                    for k, v in item.items():
                        if not k.startswith("IO"):
                            out.setdefault(k, v)
        return out

    wlan_dt = merge_dt_nodes("wlan")
    bluetooth_dt = merge_dt_nodes("bluetooth")

    wlan_service: dict = {}
    for cls in ("AppleBCMWLANBusInterfacePCIe", "AppleBCMWLANCore"):
        proc = subprocess.run(
            ["ioreg", "-a", "-r", "-c", cls, "-d", "4"],
            capture_output=True,
        )
        if proc.returncode != 0 or not proc.stdout.strip():
            continue
        try:
            items = plistlib.loads(proc.stdout)
        except Exception:
            continue

        def walk_svc(obj: object) -> None:
            if isinstance(obj, dict):
                for key in (
                    "HWIdentifiers",
                    "ModuleInfo",
                    "ModuleDictionary",
                    "OTP",
                    "IO80211CountryCode",
                    "vendor-id",
                ):
                    if key in obj and key not in wlan_service:
                        wlan_service[key] = obj[key]
                for child in obj.get("IORegistryEntryChildren", []) or []:
                    walk_svc(child)
            elif isinstance(obj, list):
                for elem in obj:
                    walk_svc(elem)

        walk_svc(items)
        if "ModuleInfo" not in wlan_service and isinstance(
            wlan_service.get("ModuleDictionary"), dict
        ):
            md = wlan_service["ModuleDictionary"]
            chip = md.get("ChipInfo", "")
            mod = md.get("ModuleInfo", "")
            if chip or mod:
                wlan_service["ModuleInfo"] = f"{chip} {mod}".strip()

    sp_bluetooth: dict = {}
    sp_proc = subprocess.run(
        ["system_profiler", "SPBluetoothDataType", "-json"],
        capture_output=True,
        text=True,
    )
    if sp_proc.returncode == 0 and sp_proc.stdout.strip():
        try:
            sp_data = json.loads(sp_proc.stdout)
            entries = sp_data.get("SPBluetoothDataType") or []
            if entries and isinstance(entries[0], dict):
                ctrl = entries[0].get("controller_properties") or {}
                if isinstance(ctrl, dict):
                    sp_bluetooth = ctrl
        except Exception:
            pass

    en0_mac = ""
    if_proc = subprocess.run(["ifconfig", "en0"], capture_output=True, text=True)
    if if_proc.returncode == 0:
        m = re.search(r"\bether\s+([0-9a-fA-F:]{17})\b", if_proc.stdout)
        if m:
            en0_mac = m.group(1).lower()

    apple_locale = ""
    loc_proc = subprocess.run(
        ["defaults", "read", "-g", "AppleLocale"], capture_output=True, text=True
    )
    if loc_proc.returncode == 0:
        apple_locale = loc_proc.stdout.strip()

    return {
        "compatible": compatible,
        "wlan_dt": wlan_dt,
        "bluetooth_dt": bluetooth_dt,
        "wlan_service": wlan_service,
        "sp_bluetooth": sp_bluetooth,
        "en0_mac": en0_mac,
        "apple_locale": apple_locale,
    }


def _compatible_tokens(compatible_raw: object) -> set[bytes]:
    if not isinstance(compatible_raw, (bytes, bytearray)):
        return set()
    return {tok for tok in bytes(compatible_raw).split(b"\x00") if tok}


def _check_not_symlink_or_special_file(path: pathlib.Path) -> None:
    try:
        st = os.lstat(path)
    except FileNotFoundError:
        return
    if stat.S_ISLNK(st.st_mode):
        fail(f"refusing to overwrite pre-existing symlink: {path}")
    if not stat.S_ISREG(st.st_mode):
        fail(f"refusing to overwrite non-regular file: {path}")


def _ensure_safe_output_dir(output_dir: pathlib.Path) -> None:
    try:
        st = os.lstat(output_dir)
    except FileNotFoundError:
        output_dir.mkdir(parents=True, exist_ok=True)
        st = os.lstat(output_dir)
    if stat.S_ISLNK(st.st_mode):
        fail(f"refusing to write into symlink output directory: {output_dir}")
    if not stat.S_ISDIR(st.st_mode):
        fail(f"output path exists and is not a directory: {output_dir}")


def _read_bytes_nofollow(path: pathlib.Path) -> bytes:
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path, flags)
    except OSError as exc:
        fail(f"cannot read back {path} safely: {exc}")
    with os.fdopen(fd, "rb") as handle:
        return handle.read()


def _write_bytes_atomic(dst_path: pathlib.Path, data: bytes) -> None:
    if dst_path.parent.is_symlink():
        fail(f"refusing to write into symlink directory: {dst_path.parent}")
    _check_not_symlink_or_special_file(dst_path)

    open_flags = (
        os.O_WRONLY
        | os.O_CREAT
        | os.O_EXCL
        | getattr(os, "O_NOFOLLOW", 0)
    )
    tmp_path: pathlib.Path | None = None
    fd: int | None = None
    for _ in range(32):
        candidate = dst_path.parent / f".j704tmp-{secrets.token_hex(8)}"
        try:
            fd = os.open(candidate, open_flags, 0o600)
            tmp_path = candidate
            break
        except FileExistsError:
            continue
    if fd is None or tmp_path is None:
        fail(f"could not allocate atomic temporary file in {dst_path.parent}")

    try:
        with os.fdopen(fd, "wb") as handle:
            fd = None
            try:
                os.fchmod(handle.fileno(), 0o600)
            except OSError:
                # FAT32/ExFAT volumes may reject POSIX chmod; tolerate cleanly.
                pass
            handle.write(data)
            handle.flush()
        _check_not_symlink_or_special_file(dst_path)
        os.replace(tmp_path, dst_path)
        tmp_path = None
    finally:
        if fd is not None:
            try:
                os.close(fd)
            except OSError:
                pass
        if tmp_path is not None:
            try:
                os.unlink(tmp_path)
            except OSError:
                pass


def extract_wireless_bundle(
    *,
    output_dir: pathlib.Path,
    store_root: pathlib.Path = DEFAULT_STORE_ROOT,
    device_root: str = DEFAULT_DEVICE_ROOT,
    probe: dict | None = None,
    mac_override: str | None = None,
    use_factory_mac: bool = False,
    country_override: str | None = None,
    antenna_sku_override: str | None = None,
) -> dict:
    validator = _load_validator_module()
    nt_prefix = validator.validate_nt_device_root(
        device_root, context="--device-root"
    )
    if len(f"{nt_prefix}\\manifest.json") >= validator.MAX_NT_PATH:
        fail(
            f"--device-root {nt_prefix!r} is too long for manifest.json "
            f"(max {validator.MAX_NT_PATH - 1} chars)"
        )

    if probe is None:
        probe = probe_live_macos()

    compatible_raw = probe.get("compatible") or b""
    wlan_dt = probe.get("wlan_dt") or {}
    bluetooth_dt = probe.get("bluetooth_dt") or {}
    wlan_svc = probe.get("wlan_service") or {}
    sp_bt = probe.get("sp_bluetooth") or {}

    mod_inst_raw = wlan_dt.get("module-instance") or b""
    if isinstance(mod_inst_raw, (bytes, bytearray)):
        raw_mod = bytes(mod_inst_raw).split(b"\x00", 1)[0]
        try:
            board_module = raw_mod.decode("ascii")
        except UnicodeDecodeError:
            board_module = ""
    else:
        board_module = str(mod_inst_raw)

    compat_tokens = _compatible_tokens(compatible_raw)
    is_j704 = (
        b"J704AP" in compat_tokens or b"Mac17,2" in compat_tokens
    ) and (board_module == "linosa")
    if not is_j704:
        fail(
            f"target host is not a J704 MacBook Pro M5 (apple,linosa): "
            f"compatible={compatible_raw!r}, wlan.module-instance={board_module!r}"
        )

    cal_blobs: dict[str, bytes] = {}
    for role, dt_dict, prop_name in (
        ("wifi_calibration_msf", wlan_dt, "wifi-calibration-msf"),
        ("bluetooth_taurus_bf_calibration", bluetooth_dt, "bluetooth-taurus-calibration-bf"),
        ("bluetooth_taurus_calibration", bluetooth_dt, "bluetooth-taurus-calibration"),
    ):
        blob = dt_dict.get(prop_name)
        if not isinstance(blob, (bytes, bytearray)) or len(blob) == 0:
            fail(f"missing or empty IODeviceTree calibration property: {prop_name}")
        cal_blobs[role] = bytes(blob)

    otp = _extract_otp(probe, antenna_sku_override=antenna_sku_override)
    selected_store = _select_store_files(
        store_root, otp, sp_bt.get("controller_firmwareVersion")
    )

    factory_mac = _format_mac(wlan_dt.get("local-mac-address") or b"")
    active_en0_mac = _try_format_mac(probe.get("en0_mac"))

    if mac_override is not None:
        provisioned_mac = _format_mac(mac_override)
        mac_source = "cli_override"
    elif use_factory_mac or not active_en0_mac:
        provisioned_mac = factory_mac
        mac_source = "iodt_local_mac_address"
    else:
        provisioned_mac = active_en0_mac
        mac_source = "active_en0"

    if country_override is not None:
        cc = country_override.strip().upper()
        if not COUNTRY_RE.fullmatch(cc) or cc in INVALID_COUNTRY_CODES:
            fail(f"invalid --country ISO alpha-2 code: {country_override!r}")
        active_country = cc
    else:
        parsed_country = _parse_country(
            wlan_svc.get("IO80211CountryCode"), probe.get("apple_locale")
        )
        if parsed_country is None:
            fail(
                "could not determine Wi-Fi regulatory country from IO80211CountryCode "
                "or AppleLocale; pass --country <ISO2> (e.g. --country US, GB, JP)"
            )
        active_country = parsed_country

    rev_lower = otp["wifi_chip_revision"].lower()
    bt_step_lower = otp["bluetooth_stepping"].lower()
    dest_filenames = {
        "wifi_firmware": f"brcmfmac4388{rev_lower}-pcie.apple,linosa.bin",
        "wifi_nvram": (
            f"brcmfmac4388{rev_lower}-pcie.apple,linosa-"
            f"{otp['wifi_module']}-{otp['wifi_vendor']}.txt"
        ),
        "wifi_clm": f"brcmfmac4388{rev_lower}-pcie.apple,linosa.clm_blob",
        "wifi_txcap": f"brcmfmac4388{rev_lower}-pcie.apple,linosa.txcap_blob",
        "wifi_calibration_msf": "wifi-calibration-msf.bin",
        "wifi_signature": f"brcmfmac4388{rev_lower}-pcie.apple,linosa.sig",
        "bluetooth_firmware": (
            f"brcmbt4388{bt_step_lower}-apple,linosa-{otp['bluetooth_vendor']}.bin"
        ),
        "bluetooth_ptb": (
            f"brcmbt4388{bt_step_lower}-apple,linosa-{otp['bluetooth_vendor']}.ptb"
        ),
        "bluetooth_taurus_bf_calibration": "bluetooth-taurus-calibration-bf.bin",
        "bluetooth_taurus_calibration": "bluetooth-taurus-calibration.bin",
    }

    planned_blobs: list[tuple[str, str, bytes, str, str]] = []
    for role in ROLE_ORDER:
        dst_name = dest_filenames[role]
        nt_blob_path = f"{nt_prefix}\\{dst_name}"
        if len(nt_blob_path) >= validator.MAX_NT_PATH:
            fail(
                f"{role} NT path exceeds maximum length "
                f"({validator.MAX_NT_PATH - 1} chars): {nt_blob_path!r}"
            )
        if role in cal_blobs:
            payload = cal_blobs[role]
            source_name = dst_name
        elif role in selected_store:
            src_file = selected_store[role]
            payload = src_file.read_bytes()
            source_name = src_file.name
        else:
            # Optional wifi_signature if absent from store
            continue
        planned_blobs.append((role, dst_name, payload, source_name, nt_blob_path))

    _ensure_safe_output_dir(output_dir)
    for _, dst_name, _, _, _ in planned_blobs:
        _check_not_symlink_or_special_file(output_dir / dst_name)
    for meta_name in (
        "manifest.json",
        "wireless-machine-config.json",
        "apply-wireless-config.ps1",
    ):
        _check_not_symlink_or_special_file(output_dir / meta_name)

    manifest_files: list[dict[str, str]] = []
    for role, dst_name, payload, source_name, nt_blob_path in planned_blobs:
        dst_path = output_dir / dst_name
        # Pure atomic byte write avoids copying macOS xattrs onto ExFAT/FAT32
        # and refuses pre-existing symlinks.
        _write_bytes_atomic(dst_path, payload)
        digest = _sha256_bytes(payload)
        if _sha256_bytes(_read_bytes_nofollow(dst_path)) != digest:
            fail(f"write verification failed for {dst_path}")

        manifest_files.append(
            {
                "role": role,
                "path": nt_blob_path,
                "source_name": source_name,
                "sha256": digest,
            }
        )

    manifest = {
        "schema_version": 2,
        "machine": {
            "target": "J704",
            "compatible": "apple,j704",
            "board_type": "apple,linosa",
        },
        "pci": {
            "wifi": "14e4:4434",
            "bluetooth": "14e4:5f72",
            "chip": "BCM4388",
        },
        "otp": otp,
        "firmware_source": {
            "wifi_family": "C-4388__s-" + otp["wifi_chip_revision"].upper(),
        },
        "files": manifest_files,
    }

    manifest_path = output_dir / "manifest.json"
    # Match canonical schema-2 manifest formatting byte-for-byte.
    manifest_bytes = (json.dumps(manifest, indent=2) + "\n").encode("utf-8")
    _write_bytes_atomic(manifest_path, manifest_bytes)

    verified = validator.validate_files(manifest, output_dir, device_root=nt_prefix)

    mac_hex = provisioned_mac.replace(":", "")
    config = {
        "target": "J704",
        "model": "Mac17,2",
        "board_type": "apple,linosa",
        "ProvisionedMacAddress": provisioned_mac,
        "ProvisionedMacAddressHex": mac_hex,
        "ProvisionedMacSource": mac_source,
        "FactoryMacAddress": factory_mac,
        "ActiveEn0MacAddress": active_en0_mac,
        "PrivateWifiAddressActive": bool(
            active_en0_mac and active_en0_mac.lower() != factory_mac.lower()
        ),
        "ActiveCountry": active_country,
        "VendorName": BLUETOOTH_VENDOR_MAP[otp["wifi_vendor"]],
        "Otp": otp,
        "DeviceManifestPath": f"{nt_prefix}\\manifest.json",
        "WindowsRegistryCommands": [
            f'reg.exe add "HKLM\\SYSTEM\\CurrentControlSet\\Services\\AppleBcmWifi\\Parameters" /v ProvisionedMacAddress /t REG_BINARY /d {mac_hex} /f',
            f'reg.exe add "HKLM\\SYSTEM\\CurrentControlSet\\Services\\AppleBcmWifi\\Parameters" /v WifiCountry /t REG_SZ /d {active_country} /f',
        ],
    }
    _write_bytes_atomic(
        output_dir / "wireless-machine-config.json",
        (json.dumps(config, indent=2) + "\n").encode("utf-8"),
    )

    ps1_lines = [
        "# SPDX-License-Identifier: MIT",
        "# Auto-generated per-machine J704 BCM4388 Wi-Fi configuration snippet.",
        f"# Machine: J704 (Mac17,2 / apple,linosa, vendor={config['VendorName']} V-{otp['wifi_vendor']}, SKU={otp['antenna_sku']})",
        f"# Factory ADT MAC: {factory_mac} | Active macOS en0 MAC: {active_en0_mac or 'n/a'}",
        '$ErrorActionPreference = "Stop"',
        '$regPath = "HKLM:\\SYSTEM\\CurrentControlSet\\Services\\AppleBcmWifi\\Parameters"',
        "if (-not (Test-Path $regPath)) { New-Item -Path $regPath -Force | Out-Null }",
        "$macBytes = [byte[]]@(" + ", ".join(f"0x{b}" for b in re.findall(r"..", mac_hex)) + ")",
        'Set-ItemProperty -Path $regPath -Name "ProvisionedMacAddress" -Type Binary -Value $macBytes',
        f'Set-ItemProperty -Path $regPath -Name "WifiCountry" -Type String -Value "{active_country}"',
        f'Write-Host "[AURORA] Configured AppleBcmWifi ProvisionedMacAddress={provisioned_mac} WifiCountry={active_country}"',
    ]
    _write_bytes_atomic(
        output_dir / "apply-wireless-config.ps1",
        ("\r\n".join(ps1_lines) + "\r\n").encode("ascii"),
    )

    return {
        "manifest_path": manifest_path,
        "manifest": manifest,
        "verified": verified,
        "config": config,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Extract unit-matched J704 (MacBook Pro M5) Wi-Fi/Bluetooth firmware and calibration from macOS without sudo."
    )
    parser.add_argument(
        "--output",
        type=pathlib.Path,
        required=True,
        help="Destination directory for manifest.json, firmware/calibration blobs, and machine config.",
    )
    parser.add_argument(
        "--store-root",
        type=pathlib.Path,
        default=DEFAULT_STORE_ROOT,
        help=f"macOS firmware store root (default: {DEFAULT_STORE_ROOT})",
    )
    parser.add_argument(
        "--device-root",
        default=DEFAULT_DEVICE_ROOT,
        help=f"Windows NT path where blobs will reside (default: {DEFAULT_DEVICE_ROOT})",
    )
    parser.add_argument(
        "--mac",
        default=None,
        help="Explicit unicast MAC override (e.g. 02:00:00:00:00:01). Defaults to active en0 MAC (or factory ADT MAC).",
    )
    parser.add_argument(
        "--factory-mac",
        action="store_true",
        help="Use factory IODeviceTree local-mac-address instead of active en0 Private Wi-Fi Address.",
    )
    parser.add_argument(
        "--country",
        default=None,
        help="Explicit 2-letter ISO Wi-Fi regulatory country override (e.g. US, GB, JP).",
    )
    parser.add_argument(
        "--antenna-sku",
        default=None,
        help="Explicit ASCII antenna SKU override (e.g. X0, X2, X3, ID) only if IODeviceTree wifi-antenna-sku-info is absent.",
    )
    args = parser.parse_args(argv)

    try:
        result = extract_wireless_bundle(
            output_dir=args.output,
            store_root=args.store_root,
            device_root=args.device_root,
            mac_override=args.mac,
            use_factory_mac=args.factory_mac,
            country_override=args.country,
            antenna_sku_override=args.antenna_sku,
        )
    except ValueError as exc:
        print(f"ERROR: J704 wireless extraction failed: {exc}", file=sys.stderr)
        return 2

    cfg = result["config"]
    otp = cfg["Otp"]
    print(f"J704 (Mac17,2 / apple,linosa) wireless bundle extracted to: {args.output}")
    print(
        f"  OTP         : rev={otp['wifi_chip_revision']} module={otp['wifi_module']} "
        f"vendor={otp['wifi_vendor']} ({cfg['VendorName']}) ver={otp['wifi_version']} "
        f"sku={otp['antenna_sku']} bt={otp['bluetooth_stepping']}/{otp['bluetooth_vendor']}"
    )
    print(
        f"  MAC address : ProvisionedMacAddress={cfg['ProvisionedMacAddress']} "
        f"(source={cfg['ProvisionedMacSource']}, factory={cfg['FactoryMacAddress']}, "
        f"en0={cfg['ActiveEn0MacAddress'] or 'n/a'})"
    )
    print(f"  Country     : ActiveCountry={cfg['ActiveCountry']}")
    print(f"  Verified    : {len(result['verified'])} blobs + schema-2 manifest.json")
    print(
        "  NOTE        : This folder contains this Mac's private MAC addresses "
        "and RF calibration data; keep it local and do not share or commit it."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
