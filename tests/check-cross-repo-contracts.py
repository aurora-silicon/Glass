#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-repo & standalone Glass contract parity CI gate.

Zero external dependencies (Python 3 standard library only).

Standalone Glass checks (always enforced in CI; any violation exits non-zero):
  1. Profile & packaging parity:
     - Every driver referenced in tools/profiles/families.json and skus.json
       exists in tools/driver DRIVERS.
     - Packaging is consistent: every profile driver either has a matching
       .inx file, expands via installer_package_groups to .inx drivers, or is
       an explicitly allowlisted PE-only boot/HAL/PEP/TSO driver.
     - Every nvme_storage_id declared in families.json is matched by
       drivers/AppleNvme/AppleNvme.inx.
  2. .inx [Manufacturer] / HWID hygiene & ADT map-size parity:
     - Every drivers/*/*.inx has valid [Version], [Manufacturer], referenced
       model sections, valid Windows HWID syntax, no duplicate HWIDs within a
       model section, no conflicting ACPI HWID claims across distinct drivers,
       and no known legacy HWID typos (e.g. NTAS2032).
     - common/adt/AppleAdtCore.h AppleAdtMapBytesForChip() explicitly covers
       every SoC chip ID in tools/profiles/families.json plus Ultra SoCs
       (0x6002, 0x6022, 0x6032, 0x6052) and T6051, stays <= Aura's 0xB8000
       ADT_EL2_WINDOW_SIZE ceiling, and gives Ultras + T6050/T6051 the full
       backed 0xB8000 window; kArmIoChips[] also covers every declared SoC.
  3. Single-SoC 0x8142 / T8142 lockout regression ratchet:
     - Scans drivers/ and common/ (excluding tests/ and tools/, with comments
       and string literals stripped) for single-SoC == / != 0x8142 / T8142
       checks outside an audited legacy baseline ceiling. Any newly added file
       or increased lockout count fails CI immediately.

Optional cross-repo checks (run automatically when MU_ROOT / AURA_ROOT env
vars, CLI flags, or sibling ../mu / ../aura checkouts are present; skipped
gracefully in standalone Glass CI):
  4. Mu _HID/_CID publishers vs Glass .inx ACPI HWIDs (reporting exact
     mismatches such as NTAS2032 or unemitted AURA8181/AURA8183).
  5. Aura HV_AURA_CAP_* bit-contract parity and /chosen/aura,* marker parity
     against Glass (and Mu when present).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Iterable


REPO = Path(__file__).resolve().parents[1]

# Aura src/hv/windows/windows_compat.h:21 (ADT_EL2_WINDOW_SIZE = 0xb8000UL)
AURA_EL2_ADT_WINDOW_MAX = 0xB8000
ADT_MAP_MIN_BYTES = 0x60000
ADT_PAGE_ALIGN = 0x4000

# Dual-die Ultra SoCs + M5 Pro/Max + T8152 M6 (J873 ADT = 0xB48D4) that must
# map the full Aura-backed EL2 window (0xB8000).
FULL_WINDOW_SOC_IDS = {0x6002, 0x6022, 0x6032, 0x6050, 0x6051, 0x6052, 0x8152}
REQUIRED_EXTRA_SOC_IDS = {0x6052}

# Drivers referenced in tools/profiles/ that intentionally ship as PE-only
# boot/HAL/TSO images (no .inx file).
PE_ONLY_PROFILE_DRIVERS = {
    "aic-hal": "AicHal",
    "tso": "AppleTso",
}

# Known orphaned/legacy HWID typos that must never enter Glass .inx files.
FORBIDDEN_GLASS_HWIDS = {
    "NTAS2032",  # Mu MacMini2026Pkg DSDT typo (canonical SMCG is NTAS0052)
}

# Valid Windows HWID bus prefixes and syntax.
VALID_HWID_BUSES = {
    "ACPI",
    "APPLEBCM",
    "AURORA",
    "BTHENUM",
    "HDAUDIO",
    "HID",
    "PCI",
    "ROOT",
    "SCSI",
    "STORAGE",
    "SWD",
    "UMB",
    "USB",
}
ACPI_ID_RE = re.compile(r"^[A-Z][A-Z0-9]{2,3}[0-9A-Z]{4}$")
HWID_TOKEN_RE = re.compile(r"^([A-Za-z0-9_]+)\\([A-Za-z0-9_&\\.\-]+)$")

KERNEL_SOURCE_SUFFIXES = (".c", ".h", ".cc", ".cpp", ".cxx", ".hh", ".hpp", ".hxx")

# Single-SoC 0x8142 / T8142 equality/inequality lockout pattern.
T8142_LOCKOUT_RE = re.compile(
    r"(?:==|!=)\s*(?:0x8142[uUlL]*|[A-Za-z0-9_]*T8142(?:\.[A-Za-z0-9_]+)?\b)"
    r"|\b(?:0x8142[uUlL]*|[A-Za-z0-9_]*T8142(?:\.[A-Za-z0-9_]+)?)\s*(?:==|!=)"
)

# Audited pre-existing baseline ceiling for T8142/0x8142 == / != checks in
# Glass (ratchet: new files or higher counts fail CI; reductions pass cleanly).
# Note: drivers/AppleSmcGpio/AppleSmcGpio.c is intentionally absent (0 allowed).
T8142_LOCKOUT_BASELINE: dict[str, int] = {
    "drivers/AppleAgxWddm/km/AppleAgxWddmUnifiedGpu.c": 5,
    "drivers/AppleAne/AppleAne.c": 1,
    "drivers/AppleAopAudio/AppleAopT8152Hw.c": 2,
    "drivers/AppleAvd/AppleAvd.c": 1,
    "drivers/AppleAve/AppleAve.c": 2,
    "drivers/AppleCentauriBus/AppleCentauriBus.c": 4,
    "drivers/AppleCentauriBus/AppleCentauriBusAdt.h": 3,
    "drivers/AppleCentauriCommon/Centauri.c": 1,
    "drivers/AppleCentauriCommon/CentauriPlatformCore.c": 1,
    "drivers/AppleIsp/AppleIspT8142.c": 1,
    "drivers/AppleTypeC/AppleTypeC.c": 4,
    "drivers/AppleUsb4/AppleUsb4PcieCore.c": 1,
}

# Audited cross-repo drift items (11-cross-repo-drift.md P0-3, P1-5, P2-1, P2-4).
# Reported as warnings in default cross-repo mode and errors under
# --strict-cross-repo. Any NEW mismatch outside these sets always fails.
KNOWN_MU_ONLY_HIDS = {
    "AURA8142",  # P2-1: CPUF.asl (AppleCpuFreqPep uses a boot-start Primitive INF w/o ACPI HWIDs)
    "AURA8170",  # P2-1: Retired split GPU HID
    "AURA8180",  # P2-1: Retired split display HID
    "NTAS0023",  # P2-1: Retired split display HID
    "NTAS0031",  # P2-1: J414s CPUF.asl (AppleCpuFreqPep uses a boot-start Primitive INF w/o ACPI HWIDs)
    "NTAS0070",  # P2-1: Retired split GPU HID
    "NTAS0082",  # P2-1: Legacy J414s LIDA.asl lid HID
    "NTAS2032",  # P2-1: Typo in Mu MacMini2026Pkg DSDT.asl (SMC0)
}
KNOWN_GLASS_ONLY_HIDS = {
    "AURA8181",  # P1-5/P2-1: AppleDisplayExt.inx (no Mu publisher yet on older Mu trees)
    "AURA8183",  # P1-5/P2-1: AppleDpAudio.inx (no Mu publisher yet on older Mu trees)
}
# Intentionally mutually-exclusive diagnostic HIDs that shipping Mu firmware
# never publishes alongside their production counterpart.
DIAGNOSTIC_ONLY_GLASS_HIDS = {
    "NTAS0032": "drivers/AppleSmc/AppleSmc.inx",  # Mutually exclusive with AppleSmcGpio (NTAS0052)
}
KNOWN_UNCONSUMED_AURA_CAPS = {
    "HV_AURA_CAP_USB_PROXY_CTL",  # P0-3: BIT(3)
    "HV_AURA_CAP_STANDBY_SLEEP",  # P0-3: BIT(5)
}
KNOWN_RETIRED_GLASS_CHOSEN = {
    "aura,windows-cppc-v1",  # P2-4: Retired hv_cppc marker still queried in AppleCpuFreqCore.c
}

# Standard Windows/ACPI inbox IDs excluded from custom Apple/Aurora parity sets.
INBOX_ACPI_PREFIXES = ("PNP", "ACPI", "MSFT")


@dataclass
class Finding:
    check: str
    severity: str  # "error" or "warning"
    message: str


def strip_c_comments_and_strings(text: str) -> str:
    """Strip C/C++ comments and string/char literals while preserving line numbers."""
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            span_end = n if end < 0 else end + 2
            newlines = text.count("\n", i, span_end)
            out.append(" " + ("\n" * newlines) + (" " if newlines else ""))
            i = span_end
        elif c == "/" and nxt == "/":
            end = text.find("\n", i)
            i = n if end < 0 else end
            out.append(" ")
        elif c in "\"'":
            quote = c
            start = i
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == quote:
                    i += 1
                    break
                i += 1
            newlines = text.count("\n", start, min(i, n))
            out.append(" " + ("\n" * newlines) + (" " if newlines else ""))
        else:
            out.append(c)
            i += 1
    return "".join(out)


def strip_c_comments_only(text: str) -> str:
    """Strip C/ASL comments while preserving string literals and line numbers."""
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            span_end = n if end < 0 else end + 2
            newlines = text.count("\n", i, span_end)
            out.append(" " + ("\n" * newlines))
            i = span_end
        elif c == "/" and nxt == "/":
            end = text.find("\n", i)
            i = n if end < 0 else end
            out.append(" ")
        elif c == '"':
            out.append(c)
            i += 1
            while i < n:
                ch = text[i]
                out.append(ch)
                i += 1
                if ch == "\\" and i < n:
                    out.append(text[i])
                    i += 1
                elif ch == '"':
                    break
        else:
            out.append(c)
            i += 1
    return "".join(out)


def parse_tools_driver_registry(repo_root: Path) -> dict[str, str]:
    driver_cli = repo_root / "tools" / "driver"
    text = driver_cli.read_text(encoding="utf-8")
    match = re.search(r"DRIVERS\s*=\s*\{(.*?)\n\}", text, re.S)
    if not match:
        raise ValueError(f"cannot locate DRIVERS dict in {driver_cli}")
    return dict(re.findall(r'"([^"]+)"\s*:\s*"([^"]+)"', match.group(1)))


def parse_inx_sections(text: str) -> dict[str, list[tuple[int, str]]]:
    """Return {section_name_lower: [(lineno, stripped_line), ...]} and raw names."""
    sections: dict[str, list[tuple[int, str]]] = {}
    current: str | None = None
    for lineno, raw in enumerate(text.splitlines(), start=1):
        line = raw.split(";", 1)[0].strip()
        if not line:
            continue
        sec_match = re.fullmatch(r"\[([^\]]+)\]", line)
        if sec_match:
            current = sec_match.group(1).strip().lower()
            sections.setdefault(current, [])
        elif current is not None:
            sections[current].append((lineno, line))
    return sections


def extract_inx_hwids(inx_path: Path) -> tuple[list[tuple[int, str, str]], list[str]]:
    """Parse one .inx file, returning ([(lineno, model_sec, hwid), ...], errors)."""
    text = inx_path.read_text(encoding="utf-8", errors="replace")
    sections = parse_inx_sections(text)
    errors: list[str] = []
    hwids: list[tuple[int, str, str]] = []

    version_lines = sections.get("version")
    if version_lines is None:
        errors.append("missing [Version] section")
    else:
        keys = {
            line.split("=", 1)[0].strip().lower()
            for _, line in version_lines
            if "=" in line
        }
        for req in ("signature", "class", "classguid", "driverver"):
            if req not in keys:
                errors.append(f"[Version] missing required directive {req!r}")

    mfr_lines = sections.get("manufacturer")
    default_install_secs = [
        sec
        for sec in sections
        if (sec == "defaultinstall" or sec.startswith("defaultinstall."))
        and not sec.endswith(".services")
    ]
    default_uninstall_secs = [
        sec
        for sec in sections
        if sec == "defaultuninstall" or sec.startswith("defaultuninstall.")
    ]
    if default_uninstall_secs:
        errors.append(
            f"prohibited Primitive INF uninstall section(s): {default_uninstall_secs}"
        )
    if mfr_lines is not None and default_install_secs:
        errors.append(
            f"INF must not mix [Manufacturer] with Primitive INF section(s) {default_install_secs}"
        )
        return hwids, errors
    if mfr_lines is None:
        if default_install_secs:
            decorated = [
                sec for sec in default_install_secs if sec.startswith("defaultinstall.nt")
            ]
            if not decorated:
                errors.append(
                    f"Primitive INF [DefaultInstall] must be architecture-decorated "
                    f"(e.g. [DefaultInstall.NT$ARCH$]): {default_install_secs}"
                )
            for sec in decorated:
                svc_sec = f"{sec}.services"
                svc_entries = sections.get(svc_sec)
                if not svc_entries:
                    errors.append(
                        f"Primitive INF [{sec}] missing matching [{svc_sec}] section"
                    )
                    continue
                if not any(
                    line.split("=", 1)[0].strip().lower() == "addservice"
                    for _, line in svc_entries
                    if "=" in line
                ):
                    errors.append(
                        f"Primitive INF [{svc_sec}] declares no AddService directive"
                    )
            return hwids, errors
        errors.append("missing [Manufacturer] section")
        return hwids, errors

    model_targets: list[tuple[int, str]] = []
    for lineno, line in mfr_lines:
        if "=" not in line:
            errors.append(f"line {lineno}: malformed [Manufacturer] entry {line!r}")
            continue
        rhs = line.split("=", 1)[1].strip()
        tokens = [t.strip() for t in rhs.split(",") if t.strip()]
        if not tokens:
            errors.append(f"line {lineno}: empty [Manufacturer] model target")
            continue
        base = tokens[0]
        if len(tokens) == 1:
            model_targets.append((lineno, base.lower()))
        else:
            for decor in tokens[1:]:
                model_targets.append((lineno, f"{base}.{decor}".lower()))

    if not model_targets:
        errors.append("[Manufacturer] declares no model sections")
        return hwids, errors

    for mfr_line, target in model_targets:
        entries = sections.get(target)
        if entries is None:
            errors.append(
                f"line {mfr_line}: [Manufacturer] references missing model section [{target}]"
            )
            continue
        if not entries:
            errors.append(f"model section [{target}] has no device entries")
            continue
        seen_in_section: set[str] = set()
        for lineno, line in entries:
            if "=" not in line:
                errors.append(f"line {lineno}: malformed model entry {line!r}")
                continue
            rhs = line.split("=", 1)[1].strip()
            parts = [p.strip() for p in rhs.split(",")]
            if len(parts) < 2 or not parts[0]:
                errors.append(
                    f"line {lineno}: model entry must specify '<InstallSection>, <HWID>': {line!r}"
                )
                continue
            for raw_hwid in parts[1:]:
                if not raw_hwid:
                    continue
                hwid_match = HWID_TOKEN_RE.fullmatch(raw_hwid)
                if not hwid_match:
                    errors.append(f"line {lineno}: invalid HWID syntax {raw_hwid!r}")
                    continue
                bus = hwid_match.group(1).upper()
                ident = hwid_match.group(2)
                if bus not in VALID_HWID_BUSES:
                    errors.append(
                        f"line {lineno}: unrecognized HWID bus prefix {bus!r} in {raw_hwid!r}"
                    )
                    continue
                if bus == "ACPI":
                    ident_up = ident.upper()
                    if not ACPI_ID_RE.fullmatch(ident_up):
                        errors.append(
                            f"line {lineno}: invalid ACPI hardware ID {raw_hwid!r}"
                        )
                        continue
                    if ident_up in FORBIDDEN_GLASS_HWIDS:
                        errors.append(
                            f"line {lineno}: forbidden legacy/typo ACPI HWID {raw_hwid!r}"
                        )
                        continue
                norm = f"{bus}\\{ident.upper()}"
                if norm in seen_in_section:
                    errors.append(
                        f"line {lineno}: duplicate HWID {raw_hwid!r} in [{target}]"
                    )
                seen_in_section.add(norm)
                hwids.append((lineno, target, raw_hwid))

    return hwids, errors


# ---------------------------------------------------------------------------
# Standalone Check 1: Profile <-> tools/driver & .inx / PE-only packaging
# ---------------------------------------------------------------------------


def check_profile_driver_packaging(repo_root: Path) -> list[Finding]:
    findings: list[Finding] = []
    families_path = repo_root / "tools" / "profiles" / "families.json"
    skus_path = repo_root / "tools" / "profiles" / "skus.json"

    try:
        families = json.loads(families_path.read_text(encoding="utf-8"))
        skus = json.loads(skus_path.read_text(encoding="utf-8"))
        registry = parse_tools_driver_registry(repo_root)
    except Exception as exc:
        return [Finding("profile-packaging", "error", f"failed to load manifests: {exc}")]

    package_groups: dict[str, list[str]] = families.get("installer_package_groups", {})
    referenced: set[str] = set(families.get("base", []))
    for stage_drivers in families.get("installer_driver_stages", {}).values():
        referenced.update(stage_drivers)
    for group_key, members in package_groups.items():
        referenced.add(group_key)
        referenced.update(members)
    for ff_drivers in families.get("form_factors", {}).values():
        referenced.update(ff_drivers)
    for trait_drivers in families.get("traits", {}).values():
        referenced.update(trait_drivers)
    for sku in skus.get("skus", []):
        for field in ("add_drivers", "remove_drivers"):
            referenced.update(sku.get(field, []))

    for key in sorted(referenced):
        if key not in registry:
            findings.append(
                Finding(
                    "profile-packaging",
                    "error",
                    f"profile driver {key!r} is not registered in tools/driver DRIVERS",
                )
            )
            continue

        driver_dir_name = registry[key]
        driver_dir = repo_root / "drivers" / driver_dir_name
        if not driver_dir.is_dir():
            findings.append(
                Finding(
                    "profile-packaging",
                    "error",
                    f"driver {key!r} maps to missing directory drivers/{driver_dir_name}",
                )
            )
            continue

        if key in package_groups:
            members = package_groups[key]
            if not members:
                findings.append(
                    Finding(
                        "profile-packaging",
                        "error",
                        f"installer_package_groups[{key!r}] is empty",
                    )
                )
            for member in members:
                if member not in registry:
                    findings.append(
                        Finding(
                            "profile-packaging",
                            "error",
                            f"package group {key!r} member {member!r} missing from tools/driver",
                        )
                    )
                    continue
                mdir = repo_root / "drivers" / registry[member]
                if not list(mdir.glob("*.inx")):
                    findings.append(
                        Finding(
                            "profile-packaging",
                            "error",
                            f"package group {key!r} member {member!r} (drivers/{registry[member]}) has no .inx",
                        )
                    )
            continue

        inx_files = sorted(driver_dir.glob("*.inx"))
        if key in PE_ONLY_PROFILE_DRIVERS:
            if inx_files:
                findings.append(
                    Finding(
                        "profile-packaging",
                        "error",
                        f"PE-only driver {key!r} now ships {[p.name for p in inx_files]}; "
                        "remove it from PE_ONLY_PROFILE_DRIVERS",
                    )
                )
        else:
            expected_inx = driver_dir / f"{driver_dir_name}.inx"
            if not expected_inx.is_file():
                findings.append(
                    Finding(
                        "profile-packaging",
                        "error",
                        f"profile driver {key!r} (drivers/{driver_dir_name}) lacks "
                        f"{driver_dir_name}.inx and is not allowlisted as PE-only",
                    )
                )

    # Verify every family's nvme_storage_id is bound by AppleNvme.inx.
    nvme_inx = repo_root / "drivers" / "AppleNvme" / "AppleNvme.inx"
    if nvme_inx.is_file():
        nvme_hwids, _ = extract_inx_hwids(nvme_inx)
        nvme_acpi = {
            h.split("\\", 1)[1].upper()
            for _, _, h in nvme_hwids
            if h.upper().startswith("ACPI\\")
        }
        for fam_id, fam in sorted(families.get("soc_families", {}).items()):
            storage_id = str(fam.get("nvme_storage_id", "")).upper()
            if not storage_id:
                findings.append(
                    Finding(
                        "profile-packaging",
                        "error",
                        f"families.json soc_families[{fam_id!r}] missing nvme_storage_id",
                    )
                )
            elif storage_id not in nvme_acpi:
                findings.append(
                    Finding(
                        "profile-packaging",
                        "error",
                        f"families.json {fam_id} nvme_storage_id {storage_id!r} not in AppleNvme.inx",
                    )
                )

    return findings


# ---------------------------------------------------------------------------
# Standalone Check 2: .inx syntax, HWID hygiene, and conflicting ACPI claims
# ---------------------------------------------------------------------------


def collect_glass_inx_acpi_hwids(
    repo_root: Path,
) -> tuple[dict[str, list[str]], list[Finding]]:
    findings: list[Finding] = []
    acpi_owners: dict[str, list[str]] = {}
    inx_files = sorted((repo_root / "drivers").glob("*/*.inx"))
    if not inx_files:
        findings.append(Finding("inx-hwid", "error", "no drivers/*/*.inx files found"))
        return acpi_owners, findings

    for inx in inx_files:
        rel = inx.relative_to(repo_root).as_posix()
        hwids, errors = extract_inx_hwids(inx)
        for err in errors:
            findings.append(Finding("inx-hwid", "error", f"{rel}: {err}"))
        for _, _, hwid in hwids:
            if hwid.upper().startswith("ACPI\\"):
                ident = hwid.split("\\", 1)[1].upper()
                acpi_owners.setdefault(ident, [])
                if rel not in acpi_owners[ident]:
                    acpi_owners[ident].append(rel)

    for ident, owners in sorted(acpi_owners.items()):
        if len(owners) > 1:
            findings.append(
                Finding(
                    "inx-hwid",
                    "error",
                    f"ACPI\\{ident} is claimed by multiple .inx files: {owners}",
                )
            )
    return acpi_owners, findings


# ---------------------------------------------------------------------------
# Standalone Check 3: AppleAdtMapBytesForChip & kArmIoChips SoC coverage
# ---------------------------------------------------------------------------


def parse_adt_map_bytes_table(header_text: str) -> tuple[dict[str, int], dict[int, int]]:
    """Parse APPLE_ADT_MAP_BYTES_* macros and AppleAdtMapBytesForChip switch cases."""
    raw_macros: dict[str, str] = {}
    for name, expr in re.findall(
        r"^\s*#define\s+(APPLE_ADT_MAP_BYTES_[A-Z0-9_]+)\s+([^\s/]+)",
        header_text,
        flags=re.M,
    ):
        raw_macros[name] = expr

    macros: dict[str, int] = {}
    for _ in range(8):
        progressed = False
        for name, expr in raw_macros.items():
            if name in macros:
                continue
            cleaned = re.sub(r"[uUlL]+$", "", expr)
            if cleaned.lower().startswith("0x") or cleaned.isdigit():
                macros[name] = int(cleaned, 0)
                progressed = True
            elif cleaned in macros:
                macros[name] = macros[cleaned]
                progressed = True
        if not progressed:
            break

    fn_match = re.search(
        r"AppleAdtMapBytesForChip\s*\([^)]*\)\s*\{(.*?)\n\}", header_text, re.S
    )
    if not fn_match:
        raise ValueError("AppleAdtMapBytesForChip() not found in AppleAdtCore.h")
    body = strip_c_comments_and_strings(fn_match.group(1))

    case_map: dict[int, int] = {}
    pending_cases: list[int] = []
    for line in body.splitlines():
        for c_match in re.finditer(r"\bcase\s+(0x[0-9a-fA-F]+)[uUlL]*\s*:", line):
            pending_cases.append(int(c_match.group(1), 16))
        ret_match = re.search(r"\breturn\s+([A-Za-z0-9_]+)\s*;", line)
        if ret_match:
            token = ret_match.group(1)
            val = macros.get(token)
            if val is None:
                cleaned = re.sub(r"[uUlL]+$", "", token)
                if cleaned.lower().startswith("0x") or cleaned.isdigit():
                    val = int(cleaned, 0)
            if val is not None:
                for chip_id in pending_cases:
                    case_map[chip_id] = val
            pending_cases.clear()

    return macros, case_map


def check_adt_map_sizes_cover_families(repo_root: Path) -> list[Finding]:
    findings: list[Finding] = []
    families_path = repo_root / "tools" / "profiles" / "families.json"
    adt_header_path = repo_root / "common" / "adt" / "AppleAdtCore.h"

    try:
        families = json.loads(families_path.read_text(encoding="utf-8"))
        header_text = adt_header_path.read_text(encoding="utf-8")
        _, case_map = parse_adt_map_bytes_table(header_text)
    except Exception as exc:
        return [Finding("adt-map-sizes", "error", f"failed to parse ADT map sizes: {exc}")]

    declared_chips: set[int] = set(REQUIRED_EXTRA_SOC_IDS)
    for fam_id, fam in families.get("soc_families", {}).items():
        soc_str = str(fam.get("soc", ""))
        m = re.fullmatch(r"[Tt]([0-9A-Fa-f]{4})", soc_str)
        if not m:
            findings.append(
                Finding(
                    "adt-map-sizes",
                    "error",
                    f"families.json {fam_id} has invalid soc identifier {soc_str!r}",
                )
            )
            continue
        declared_chips.add(int(m.group(1), 16))

    # Every declared SoC + Ultra SoC must have an explicit case in AppleAdtMapBytesForChip.
    for chip_id in sorted(declared_chips):
        if chip_id not in case_map:
            findings.append(
                Finding(
                    "adt-map-sizes",
                    "error",
                    f"AppleAdtMapBytesForChip() missing explicit case for SoC 0x{chip_id:04X}",
                )
            )
            continue
        size = case_map[chip_id]
        if size < ADT_MAP_MIN_BYTES or (size % ADT_PAGE_ALIGN) != 0:
            findings.append(
                Finding(
                    "adt-map-sizes",
                    "error",
                    f"AppleAdtMapBytesForChip(0x{chip_id:04X}) = 0x{size:X} is invalid or unaligned",
                )
            )
        if size > AURA_EL2_ADT_WINDOW_MAX:
            findings.append(
                Finding(
                    "adt-map-sizes",
                    "error",
                    f"AppleAdtMapBytesForChip(0x{chip_id:04X}) = 0x{size:X} exceeds Aura "
                    f"ADT_EL2_WINDOW_SIZE (0x{AURA_EL2_ADT_WINDOW_MAX:X})",
                )
            )
        if chip_id in FULL_WINDOW_SOC_IDS and size != AURA_EL2_ADT_WINDOW_MAX:
            findings.append(
                Finding(
                    "adt-map-sizes",
                    "error",
                    f"AppleAdtMapBytesForChip(0x{chip_id:04X}) = 0x{size:X}, expected full "
                    f"backed window 0x{AURA_EL2_ADT_WINDOW_MAX:X} for Ultra/M5 Pro/Max",
                )
            )

    # Also verify kArmIoChips[] covers every declared SoC.
    arm_io_chips = {
        int(hex_id, 16)
        for hex_id in re.findall(r'"arm-io,t([0-9a-fA-F]{4})"', header_text)
    }
    for chip_id in sorted(declared_chips):
        if chip_id not in arm_io_chips:
            findings.append(
                Finding(
                    "adt-map-sizes",
                    "error",
                    f"AppleAdtCore.h kArmIoChips[] missing arm-io,t{chip_id:04x}",
                )
            )

    return findings


# ---------------------------------------------------------------------------
# Standalone Check 4: Single-SoC 0x8142 / T8142 lockout regression ratchet
# ---------------------------------------------------------------------------


def check_t8142_single_soc_lockouts(
    repo_root: Path,
    *,
    baseline: dict[str, int] = T8142_LOCKOUT_BASELINE,
) -> list[Finding]:
    findings: list[Finding] = []
    for top in ("drivers", "common"):
        root = repo_root / top
        if not root.is_dir():
            continue
        for path in sorted(root.rglob("*")):
            if not path.is_file() or path.suffix.lower() not in KERNEL_SOURCE_SUFFIXES:
                continue
            rel = path.relative_to(repo_root).as_posix()
            parts = path.relative_to(repo_root).parts
            if any(part.lower() in ("tests", "tools") for part in parts):
                continue
            stripped = strip_c_comments_and_strings(path.read_text(errors="replace"))
            matches = list(T8142_LOCKOUT_RE.finditer(stripped))
            if not matches:
                continue
            allowed = baseline.get(rel, 0)
            if len(matches) > allowed:
                lines = [stripped.count("\n", 0, m.start()) + 1 for m in matches]
                if allowed == 0:
                    findings.append(
                        Finding(
                            "t8142-lockout",
                            "error",
                            f"{rel}: new hardcoded 0x8142/T8142 single-SoC check(s) at "
                            f"lines {lines}; use ADT discovery or a multi-SoC table",
                        )
                    )
                else:
                    findings.append(
                        Finding(
                            "t8142-lockout",
                            "error",
                            f"{rel}: 0x8142/T8142 lockout count grew from baseline {allowed} "
                            f"to {len(matches)} (lines {lines})",
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Optional Cross-Repo Check 1: Mu _HID/_CID publishers vs Glass .inx HWIDs
# ---------------------------------------------------------------------------

ASL_HID_CID_RE = re.compile(
    r'Name\s*\(\s*_(?:HID|CID)\s*,\s*(?:Package\s*\([^)]*\)\s*\{([^}]+)\}|"([^"]+)")',
    re.S,
)
C_AML_HID_CID_RE = re.compile(
    r'AmlCodeGenNameString\s*\(\s*"_(?:HID|CID)"\s*,\s*"([^"]+)"',
    re.S,
)
C_FIELD_HID_CID_RE = re.compile(
    r'\.(?:[A-Za-z0-9_]*(?:Hid|Cid)|Hid|Cid)\s*=\s*"((?:NTAS|AURA|APPL)[0-9A-Z]{4})"'
)
C_MEDIA_PUB_RE = re.compile(
    r'"((?:AURAAVD0|AURAAVE0|AURAJPG0|AURAPRS0|AURASCL0|AURAPMP0|AURASEC0|NTAS00B0|NTAS0011|NTAS0053|NTAS0023|NTAS0024|NTAS0070|NTAS1000|NTAS2002|NTAS2003|NTAS2004))"'
)
C_GPU_HID_RE = re.compile(
    r'"((?:AURA(?:600[0-2]|602[0-2]|603[01]|604[01]|605[0-2]|8101|8112|8122|8132|8140|8151|8171|8174|AGX0)))"'
)


def is_custom_apple_hid(hid: str) -> bool:
    up = hid.upper()
    return not up.startswith(INBOX_ACPI_PREFIXES) and up.startswith(
        ("NTAS", "AURA", "APPL")
    )


def collect_mu_published_hids(mu_root: Path) -> dict[str, set[str]]:
    """Collect custom Apple/Aurora ACPI _HID/_CID values published by Mu."""
    published: dict[str, set[str]] = {}
    roots = [mu_root / "Platform", mu_root / "Silicon" / "Apple"]
    for root in roots:
        if not root.is_dir():
            continue
        for path in sorted(root.rglob("*")):
            if not path.is_file():
                continue
            suf = path.suffix.lower()
            rel = path.relative_to(mu_root).as_posix()
            if suf in (".asl", ".asi"):
                text = strip_c_comments_only(path.read_text(errors="replace"))
                for match in ASL_HID_CID_RE.finditer(text):
                    if match.group(2):
                        hid = match.group(2).upper()
                        if is_custom_apple_hid(hid):
                            published.setdefault(hid, set()).add(rel)
                    elif match.group(1):
                        for item in re.findall(r'"([^"]+)"', match.group(1)):
                            hid = item.upper()
                            if is_custom_apple_hid(hid):
                                published.setdefault(hid, set()).add(rel)
            elif suf in (".c", ".h") and (
                "AcpiPlatformDxe" in rel or "Publisher" in path.name
            ):
                text = strip_c_comments_only(path.read_text(errors="replace"))
                for pat in (
                    C_AML_HID_CID_RE,
                    C_FIELD_HID_CID_RE,
                    C_MEDIA_PUB_RE,
                    C_GPU_HID_RE,
                ):
                    for m in pat.finditer(text):
                        hid = m.group(1).upper()
                        if is_custom_apple_hid(hid):
                            published.setdefault(hid, set()).add(rel)
                # Dynamic AsciiSPrint("NTAS%04x", Handoff->ChipId) in AcpiDisplayGpuPublisher.c
                if '"NTAS%04x"' in text or '"NTAS%04X"' in text:
                    for chip in (
                        "NTAS6000",
                        "NTAS6001",
                        "NTAS6002",
                        "NTAS6020",
                        "NTAS6021",
                        "NTAS6022",
                    ):
                        published.setdefault(chip, set()).add(rel)
    return published


def check_mu_glass_hwid_parity(
    repo_root: Path,
    mu_root: Path,
    *,
    strict: bool = False,
    glass_acpi: dict[str, list[str]] | None = None,
) -> list[Finding]:
    findings: list[Finding] = []
    if glass_acpi is None:
        glass_acpi, _ = collect_glass_inx_acpi_hwids(repo_root)

    glass_custom = {
        hid: owners for hid, owners in glass_acpi.items() if is_custom_apple_hid(hid)
    }
    mu_published = collect_mu_published_hids(mu_root)

    for hid in sorted(set(mu_published) - set(glass_custom)):
        sev = "error" if (strict or hid not in KNOWN_MU_ONLY_HIDS) else "warning"
        sample = sorted(mu_published[hid])[:3]
        findings.append(
            Finding(
                "mu-glass-hwid",
                sev,
                f"Mu publishes _HID/_CID {hid} with no matching Glass .inx "
                f"(sources: {', '.join(sample)})",
            )
        )

    for hid in sorted(set(glass_custom) - set(mu_published)):
        if (
            hid in DIAGNOSTIC_ONLY_GLASS_HIDS
            and glass_custom[hid] == [DIAGNOSTIC_ONLY_GLASS_HIDS[hid]]
        ):
            continue
        sev = "error" if (strict or hid not in KNOWN_GLASS_ONLY_HIDS) else "warning"
        findings.append(
            Finding(
                "mu-glass-hwid",
                sev,
                f"Glass .inx matches ACPI\\{hid} ({', '.join(glass_custom[hid])}) "
                "but no Mu publisher emits it",
            )
        )

    return findings


# ---------------------------------------------------------------------------
# Optional Cross-Repo Check 2: Aura HV_AURA_CAP_* & /chosen/aura,* parity
# ---------------------------------------------------------------------------

CAP_DEF_RE = re.compile(
    r"^\s*#define\s+(HV_AURA_CAP_[A-Z0-9_]+)\s+"
    r"(?:"
    r"BIT\(\s*(\d+)[uUlL]*\s*\)"
    r"|\(?\s*(?:UINT(?:64|32)_C\(\s*1[uUlL]*\s*\)|1[uUlL]*)\s*<<\s*(\d+)[uUlL]*\s*\)?"
    r")\s*$",
    flags=re.M,
)
CHOSEN_PROP_RE = re.compile(r'["\'](aura,[a-z0-9][a-z0-9_-]*)["\']')


def collect_cap_defines(root: Path, subdirs: Iterable[str]) -> dict[str, set[int]]:
    caps: dict[str, set[int]] = {}
    for sd in subdirs:
        base = root / sd
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file() or path.suffix.lower() not in (".c", ".h"):
                continue
            if any(part.lower() == "tests" for part in path.relative_to(root).parts):
                continue
            text = strip_c_comments_only(path.read_text(errors="replace"))
            for match in CAP_DEF_RE.finditer(text):
                name = match.group(1)
                bit = int(match.group(2) if match.group(2) is not None else match.group(3))
                caps.setdefault(name, set()).add(bit)
    return caps


def collect_aura_chosen_props(
    root: Path, subdirs: Iterable[str], suffixes: tuple[str, ...]
) -> dict[str, set[str]]:
    props: dict[str, set[str]] = {}
    for sd in subdirs:
        base = root / sd
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file() or path.suffix.lower() not in suffixes:
                continue
            rel = path.relative_to(root).as_posix()
            if any(part.lower() == "tests" for part in path.relative_to(root).parts):
                continue
            raw = path.read_text(errors="replace")
            text = raw if path.suffix.lower() == ".py" else strip_c_comments_only(raw)
            for m in CHOSEN_PROP_RE.finditer(text):
                props.setdefault(m.group(1), set()).add(rel)
    return props


def check_aura_caps_and_chosen_parity(
    repo_root: Path,
    aura_root: Path,
    mu_root: Path | None = None,
    *,
    strict: bool = False,
) -> list[Finding]:
    findings: list[Finding] = []

    aura_caps = collect_cap_defines(aura_root, ("src/hv/windows",))
    glass_caps = collect_cap_defines(repo_root, ("drivers", "common", "include"))

    for cap, bits in sorted(aura_caps.items()):
        if len(bits) != 1:
            findings.append(
                Finding(
                    "aura-caps",
                    "error",
                    f"Aura defines conflicting bit positions for {cap}: {sorted(bits)}",
                )
            )
            continue
        aura_bit = next(iter(bits))
        if cap not in glass_caps:
            sev = (
                "error"
                if (strict or cap not in KNOWN_UNCONSUMED_AURA_CAPS)
                else "warning"
            )
            findings.append(
                Finding(
                    "aura-caps",
                    sev,
                    f"Aura publishes {cap} (BIT({aura_bit})) with no Glass consumer definition",
                )
            )
        elif glass_caps[cap] != {aura_bit}:
            findings.append(
                Finding(
                    "aura-caps",
                    "error",
                    f"{cap} bit mismatch: Aura has BIT({aura_bit}), "
                    f"Glass has {sorted(glass_caps[cap])}",
                )
            )

    for cap, bits in sorted(glass_caps.items()):
        if cap not in aura_caps:
            findings.append(
                Finding(
                    "aura-caps",
                    "error",
                    f"Glass defines {cap} ({sorted(bits)}) not present in Aura",
                )
            )

    # /chosen/aura,* markers
    aura_win_props = collect_aura_chosen_props(
        aura_root, ("src/hv/windows",), (".c", ".h")
    )
    aura_all_props = collect_aura_chosen_props(
        aura_root, ("src", "proxyclient"), (".c", ".h", ".py")
    )
    glass_props = collect_aura_chosen_props(
        repo_root, ("drivers", "common", "include"), (".c", ".h")
    )
    mu_props: dict[str, set[str]] = {}
    if mu_root is not None:
        mu_props = collect_aura_chosen_props(
            mu_root, ("Silicon/Apple", "Platform"), (".c", ".h", ".asl", ".asi", ".inc")
        )

    for prop in sorted(set(glass_props) - set(aura_all_props)):
        sev = (
            "error"
            if (strict or prop not in KNOWN_RETIRED_GLASS_CHOSEN)
            else "warning"
        )
        findings.append(
            Finding(
                "aura-chosen",
                sev,
                f"Glass references /chosen/{prop} ({', '.join(sorted(glass_props[prop]))}) "
                "which Aura never publishes",
            )
        )

    # Only check Aura -> consumer coverage when Mu is also available, because
    # many aura,windows-* markers are consumed by Mu firmware rather than Glass.
    if mu_root is not None:
        all_consumers = set(glass_props) | set(mu_props)
        for prop in sorted(set(aura_win_props) - all_consumers):
            findings.append(
                Finding(
                    "aura-chosen",
                    "error" if strict else "warning",
                    f"Aura src/hv/windows publishes /chosen/{prop} with neither Glass nor Mu consumer",
                )
            )

    return findings


# ---------------------------------------------------------------------------
# Discovery & CLI orchestration
# ---------------------------------------------------------------------------


def resolve_optional_repo(
    cli_value: str | None,
    env_var: str,
    sibling_dir: Path,
    marker_rel: str,
    label: str,
) -> tuple[Path | None, Finding | None]:
    explicit = cli_value if cli_value is not None else os.environ.get(env_var)
    if explicit:
        path = Path(explicit)
        if not path.is_dir():
            return None, Finding(
                "cross-repo-discovery",
                "error",
                f"{label} explicitly set to {path}, which does not exist",
            )
        return path, None
    if (sibling_dir / marker_rel).exists():
        return sibling_dir, None
    return None, None


def run_all_checks(
    repo_root: Path,
    *,
    mu_root: Path | None = None,
    aura_root: Path | None = None,
    strict_cross_repo: bool = False,
    require_sibling_repos: bool = False,
) -> dict[str, object]:
    findings: list[Finding] = []
    skipped: list[str] = []

    findings.extend(check_profile_driver_packaging(repo_root))
    glass_acpi, inx_findings = collect_glass_inx_acpi_hwids(repo_root)
    findings.extend(inx_findings)
    findings.extend(check_adt_map_sizes_cover_families(repo_root))
    findings.extend(check_t8142_single_soc_lockouts(repo_root))

    if mu_root is not None:
        findings.extend(
            check_mu_glass_hwid_parity(
                repo_root, mu_root, strict=strict_cross_repo, glass_acpi=glass_acpi
            )
        )
    elif require_sibling_repos:
        findings.append(
            Finding(
                "cross-repo-discovery",
                "error",
                "MU_ROOT / sibling ../mu not present (required by --strict-repos / --require-sibling-repos)",
            )
        )
    else:
        skipped.append("mu-glass-hwid (MU_ROOT / sibling ../mu not present)")

    if aura_root is not None:
        findings.extend(
            check_aura_caps_and_chosen_parity(
                repo_root, aura_root, mu_root=mu_root, strict=strict_cross_repo
            )
        )
    elif require_sibling_repos:
        findings.append(
            Finding(
                "cross-repo-discovery",
                "error",
                "AURA_ROOT / sibling ../aura not present (required by --strict-repos / --require-sibling-repos)",
            )
        )
    else:
        skipped.append("aura-caps/chosen (AURA_ROOT / sibling ../aura not present)")

    errors = [f for f in findings if f.severity == "error"]
    warnings = [f for f in findings if f.severity == "warning"]
    return {
        "ok": len(errors) == 0,
        "error_count": len(errors),
        "warning_count": len(warnings),
        "mu_root": str(mu_root) if mu_root else None,
        "aura_root": str(aura_root) if aura_root else None,
        "skipped": skipped,
        "findings": [asdict(f) for f in findings],
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Check Glass standalone & optional Mu/Aura cross-repo contract parity."
    )
    parser.add_argument("--repo-root", type=Path, default=REPO)
    parser.add_argument("--mu-root", default=None, help="Path to Project Mu checkout")
    parser.add_argument("--aura-root", default=None, help="Path to Aura checkout")
    parser.add_argument(
        "--strict-cross-repo",
        action="store_true",
        help="Treat known pre-existing cross-repo drift as hard errors",
    )
    parser.add_argument(
        "--strict-repos",
        "--require-sibling-repos",
        action="store_true",
        dest="strict_repos",
        help="Fail if MU_ROOT or AURA_ROOT sibling checkout is missing instead of skipping",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        dest="as_json",
        help="Emit machine-readable JSON report to stdout",
    )
    args = parser.parse_args(argv)

    repo_root = args.repo_root.resolve()
    discovery_errors: list[Finding] = []
    mu_root, mu_err = resolve_optional_repo(
        args.mu_root, "MU_ROOT", repo_root.parent / "mu", "Silicon/Apple", "MU_ROOT"
    )
    if mu_err:
        discovery_errors.append(mu_err)
    elif args.strict_repos and mu_root is None:
        discovery_errors.append(
            Finding(
                "cross-repo-discovery",
                "error",
                "MU_ROOT / sibling ../mu not present (required by --strict-repos / --require-sibling-repos)",
            )
        )
    aura_root, aura_err = resolve_optional_repo(
        args.aura_root,
        "AURA_ROOT",
        repo_root.parent / "aura",
        "src/hv/windows",
        "AURA_ROOT",
    )
    if aura_err:
        discovery_errors.append(aura_err)
    elif args.strict_repos and aura_root is None:
        discovery_errors.append(
            Finding(
                "cross-repo-discovery",
                "error",
                "AURA_ROOT / sibling ../aura not present (required by --strict-repos / --require-sibling-repos)",
            )
        )

    report = run_all_checks(
        repo_root,
        mu_root=mu_root,
        aura_root=aura_root,
        strict_cross_repo=args.strict_cross_repo,
        require_sibling_repos=False,
    )
    if discovery_errors:
        all_findings = [asdict(e) for e in discovery_errors] + list(report["findings"])
        report["findings"] = all_findings
        report["error_count"] = int(report["error_count"]) + len(discovery_errors)
        report["ok"] = False

    if args.as_json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        for item in report["findings"]:
            stream = sys.stderr if item["severity"] == "error" else sys.stdout
            print(
                f"cross-repo-contracts [{item['severity'].upper()}] "
                f"({item['check']}): {item['message']}",
                file=stream,
            )
        for sk in report["skipped"]:
            print(f"cross-repo-contracts [SKIP]: {sk}")
        print(
            f"cross-repo-contracts: "
            f"{'PASS' if report['ok'] else 'FAIL'} "
            f"(errors={report['error_count']}, warnings={report['warning_count']})"
        )

    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
