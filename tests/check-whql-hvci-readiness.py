#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""WHQL / Attestation Signing / HVCI / Universal DCH compliance checker for Glass.

Audits all Glass drivers across three complementary layers:
  1. Kernel C/C++ source code and ARM64 cross-build scripts (HVCI memory safety,
     POOL_NX_OPTIN=1 + ExInitializeDriverRuntime(DrvRtPoolNxOptIn), non-executable
     MMIO/MDL mappings, Control Flow Guard, section alignment/merging flags).
  2. Driver INF/INX packages against Microsoft Universal DCH (InfVerif /w /h)
     rules (PnpLockdown=1, DIRID 13 isolation, HKLM AddReg/DelReg classification
     for InfVerif 1304/1308, structural & SourceDisks/CopyFiles/AddService checks).
  3. Compiled ARM64 PE binaries (--pe-dir) for HVCI PE invariants (zero RWX
     sections, SectionAlignment >= 0x1000, NX_COMPAT / DYNAMIC_BASE /
     HIGH_ENTROPY_VA / GUARD_CF / zero orphan 0x0 sections / FORCE_INTEGRITY).

Failure modes covered: docs/FAILURE-MODES-signing-dch-hvci.md.
"""

from __future__ import annotations

import argparse
import json
import re
import struct
import sys
from pathlib import Path
from typing import Any


REPO_DEFAULT = Path(__file__).resolve().parents[1]

KERNEL_SOURCE_SUFFIXES = (".c", ".h", ".cc", ".cpp", ".cxx", ".hh", ".hpp", ".hxx")
SKIP_KERNEL_SUBDIRS = {
    "tests",
    "tools",
    "mft",
    "obs",
    "effects",
    "adapters",
    "host",
    "um",
    "umd",
}

# PE constants
IMAGE_FILE_MACHINE_ARM64 = 0xAA64
IMAGE_NT_OPTIONAL_HDR64_MAGIC = 0x20B
IMAGE_SUBSYSTEM_NATIVE = 1
IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA = 0x0020
IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040
IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY = 0x0080
IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100
IMAGE_DLLCHARACTERISTICS_GUARD_CF = 0x4000
IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE = 0x8000
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_READ = 0x40000000
IMAGE_SCN_MEM_WRITE = 0x80000000
IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG = 10
IMAGE_LOAD_CONFIG_MIN_CFG_SIZE = 0x94
IMAGE_GUARD_CF_REQUIRED_FLAGS = 0x0500  # CF_INSTRUMENTED (0x100) | CF_FUNCTION_TABLE_PRESENT (0x400)

# INF validation tables
VALID_GUID_RE = re.compile(
    r"^\{[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\}$"
)
DRIVER_VER_RE = re.compile(
    r"^(?:\$DRIVERVER\$|\d{2}/\d{2}/\d{4}\s*,\s*\d+(?:\.\d+){1,3})$"
)
WIN32_HARDCODED_PATH_RE = re.compile(
    r"(?i)(?:[A-Z]:\\Windows\\|[A-Z]:\\Program Files\\)"
)
ADD_SERVICE_VALID_MASK = 0x00001FFF

# Documented DIRID exceptions:
# (inf_rel, dest_section_lower) -> (expected_dirid_value, category, reason)
# category is either "sanctioned" (Microsoft OS loader requirement) or
# "whcp_remediation" (tracked platform exception flagged in --strict-whcp).
NON_13_DIRID_EXCEPTIONS: dict[tuple[str, str], tuple[str, str, str]] = {
    (
        "drivers/AicHal/HalExtAppleInterruptController.inf",
        "aic.copyfiles",
    ): (
        "11",
        "sanctioned",
        "Windows 26100 HAL extension loader requires %SystemRoot%\\System32\\ (matches inbox HalExt INFs)",
    ),
    (
        "drivers/AppleMesaBio/AppleMesaBio.inx",
        "adaptercopyfiles",
    ): (
        "11,winbioplugins",
        "sanctioned",
        "Microsoft WBDI specification requires WbioSrvc plug-in DLLs under %SystemRoot%\\System32\\WinBioPlugIns\\",
    ),
    (
        "drivers/AppleCpuFreqPep/AppleCpuFreqPep.inx",
        "defaultdestdir",
    ): (
        "12",
        "whcp_remediation",
        "Boot-start (StartType=0) Primitive PEP; pinned by Install-AppleCpuFreqPep.ps1 and cpufreq-pep-safety.py",
    ),
    (
        "drivers/AppleSdHost/AppleSdHost.inx",
        "applesdhostfilter_copyfiles",
    ): (
        "12",
        "whcp_remediation",
        "Device upper filter pinned at %12% to avoid live-upgrade 0xC000038E reload conflict on J414s",
    ),
}

# INFs that legitimately omit DefaultDestDir=13 because every copied file is
# explicitly mapped under an allowlisted OS loader directory.
ALLOW_MISSING_DEFAULT_DEST_DIR: dict[str, str] = {
    "drivers/AicHal/HalExtAppleInterruptController.inf": "HAL extension only copies to DIRID 11 (System32)",
}

# Documented non-%13% ServiceBinary exceptions:
# (inf_rel, service_section_lower) -> (expected_prefix_lower, category, reason)
NON_13_SERVICE_BINARY_EXCEPTIONS: dict[tuple[str, str], tuple[str, str, str]] = {
    (
        "drivers/AppleCpuFreqPep/AppleCpuFreqPep.inx",
        "applecpufreqpep_service",
    ): (
        "%12%\\applecpufreqpep.sys",
        "whcp_remediation",
        "Boot-start Primitive PEP loaded from %SystemRoot%\\System32\\drivers\\",
    ),
    (
        "drivers/AppleSdHost/AppleSdHost.inx",
        "applesdhostfilter_service",
    ): (
        "%12%\\applesdhostfilter.sys",
        "whcp_remediation",
        "Shared upper filter pinned at %12% for live-upgrade stability",
    ),
}

# Microsoft-sanctioned HKLM AddReg prefixes (InfVerif class exceptions).
# Key: inf_rel -> list of (subkey_prefix_lower, reason)
SANCTIONED_HKLM_PREFIXES: dict[str, list[tuple[str, str]]] = {
    "drivers/AicHal/HalExtAppleInterruptController.inf": [
        (
            r"system\currentcontrolset\control\osextensiondatabase\ven_appl&dev_0008",
            "Inbox HAL Extension OSExtensionDatabase CSRT registration",
        ),
    ],
    "drivers/AppleMesaBio/AppleMesaBio.inx": [
        (
            r"system\currentcontrolset\services\wbiosrvc\databases\{",
            "Microsoft WBDI biometric database registration (Class=Biometric)",
        ),
    ],
    "drivers/AppleAvd/AppleAvd.inx": [
        (
            r"software\microsoft\windows media foundation\hardwaremft",
            "Media Foundation Hardware MFT decoder enablement",
        ),
        (
            r"software\classes\clsid\{a5d81420-",
            "Media Foundation Hardware MFT decoder COM CLSID registration pointing to %13%",
        ),
        (
            r"software\classes\mediafoundation\transforms",
            "Media Foundation Hardware MFT decoder transform/category registration",
        ),
    ],
    "drivers/AppleAve/AppleAve.inx": [
        (
            r"software\microsoft\windows media foundation\hardwaremft",
            "Media Foundation Hardware MFT encoder enablement",
        ),
        (
            r"software\classes\clsid\{",
            "Media Foundation Hardware MFT COM CLSID registration pointing to %13%",
        ),
        (
            r"software\classes\mediafoundation\transforms",
            "Media Foundation Hardware MFT transform/category registration",
        ),
    ],
    "drivers/AppleJpeg/AppleJpeg.inx": [
        (
            r"software\classes\clsid\{8c1f6a52-3d0b-4e57-9f16-2a7c4b90d3e8}",
            "Microsoft WIC COM JPEG decoder CLSID registration pointing to %13%",
        ),
        (
            r"software\classes\clsid\{7ed96837-96f0-4812-b211-f13c24117ed3}\instance\{8c1f6a52-3d0b-4e57-9f16-2a7c4b90d3e8}",
            "Microsoft WIC CATID_WICBitmapDecoders instance registration for Aurora JPEG decoder",
        ),
    ],
}

# Tracked WHCP / InfVerif 1304/1308 remediation waivers (allowed in default
# mode so live hardware behavior is preserved; rejected in --strict-whcp mode).
WHCP_REMEDIATION_HKLM_PREFIXES: dict[str, list[tuple[str, str]]] = {
    "drivers/AppleAgxWddm/AppleAgxWddm.inx": [
        (
            r"software\khronos\vulkan\drivers",
            "InfVerif 1304: legacy Vulkan ICD HKLM fallback alongside DCH HKR,,VulkanDriverName",
        ),
        (
            r"system\currentcontrolset\control\timezoneinformation",
            "InfVerif 1304: RealTimeIsUniversal UTC RTC workaround (move to OS installer/.ppkg before WHQL)",
        ),
        (
            r"system\currentcontrolset\control\graphicsdrivers",
            "InfVerif 1304/1308: obsolete DelReg cleanup for legacy DisableAutoAcpiPostDeivce key",
        ),
    ],
    "drivers/ApplePmp/ApplePmp.inx": [
        (
            r"system\currentcontrolset\control\power\powersettings",
            "InfVerif 1304: Windows ARM64 power mode overlay defaults (migrate to AddPowerSetting/.ppkg before WHQL)",
        ),
    ],
    "drivers/AppleSdHost/AppleSdHost.inx": [
        (
            r"system\currentcontrolset\services\sdhost\parameters",
            "InfVerif 1304: inbox sdport.sys DisableRuntimePower/ForceF0State override (Glass#273/#189)",
        ),
    ],
}

# Drivers whose DriverEntry is user-mode (UMDF) rather than kernel-mode.
UMDF_DRIVER_DIRS = {
    "drivers/AppleDisplayExtIdd",
}

# Scripts that do not build kernel .sys drivers (INF-only or UMDF DLL).
INF_ONLY_BUILD_SCRIPTS = {
    "tools/internal/driver/build-aurora-usb-bot-package-macos.sh",
}
HAL_EXT_BUILD_SCRIPTS = {
    "tools/internal/driver/build-aic2-halext-macos.sh",
}
UMDF_BUILD_SCRIPTS = {
    "drivers/AppleDisplayExtIdd/build-macos.sh",
}


# ---------------------------------------------------------------------------
# C / C++ Comment and String Stripping + Balanced Call Extraction
# ---------------------------------------------------------------------------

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


def _find_balanced_calls(text: str, fn_name: str) -> list[tuple[int, str]]:
    """Return list of (1-based line_no, raw_args) for every call to fn_name(...)."""
    results: list[tuple[int, str]] = []
    pattern = re.compile(rf"\b{re.escape(fn_name)}\s*\(")
    for match in pattern.finditer(text):
        i = match.end()
        depth = 1
        while i < len(text) and depth > 0:
            ch = text[i]
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            i += 1
        args = text[match.end() : i - 1]
        lineno = text.count("\n", 0, match.start()) + 1
        results.append((lineno, args))
    return results


def _split_c_args(args: str) -> list[str]:
    """Split a C argument list at top-level commas."""
    parts: list[str] = []
    cur: list[str] = []
    depth = 0
    for ch in args:
        if ch in "([{":
            depth += 1
            cur.append(ch)
        elif ch in ")]}":
            depth = max(0, depth - 1)
            cur.append(ch)
        elif ch == "," and depth == 0:
            parts.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    parts.append("".join(cur).strip())
    return parts


# ---------------------------------------------------------------------------
# 1. PE Binary HVCI Inspection (--pe-dir)
# ---------------------------------------------------------------------------

def _classify_pe_kind(path: Path) -> str:
    low = path.name.lower()
    if low.endswith(".sys"):
        return "kernel_sys"
    if low.startswith("halext") and low.endswith(".dll"):
        return "hal_ext"
    if "idd" in low and low.endswith(".dll"):
        return "umdf_dll"
    if "mesabioadapter" in low and low.endswith(".dll"):
        return "winbio_plugin_dll"
    return "usermode_dll"


def inspect_pe_file(
    path: Path,
    *,
    require_guard_cf: bool | None = None,
    require_force_integrity: bool | None = None,
) -> dict[str, Any]:
    """Inspect a single ARM64 PE image against HVCI binary invariants."""
    kind = _classify_pe_kind(path)
    result: dict[str, Any] = {
        "path": str(path),
        "name": path.name,
        "kind": kind,
        "machine": None,
        "section_alignment": None,
        "file_alignment": None,
        "subsystem": None,
        "dll_characteristics": None,
        "flags": {},
        "load_config": None,
        "sections": [],
        "errors": [],
        "warnings": [],
    }
    try:
        data = path.read_bytes()
    except OSError as exc:
        result["errors"].append(f"{path.name}: cannot read file: {exc}")
        return result

    if len(data) < 0x100 or data[:2] != b"MZ":
        result["errors"].append(f"{path.name}: missing MZ signature or truncated DOS header")
        return result

    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off < 0x40 or pe_off + 24 > len(data) or data[pe_off : pe_off + 4] != b"PE\0\0":
        result["errors"].append(f"{path.name}: invalid or out-of-bounds PE signature")
        return result

    machine, num_sections, _, _, _, opt_size, _ = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    result["machine"] = machine
    if machine != IMAGE_FILE_MACHINE_ARM64:
        result["errors"].append(
            f"{path.name}: expected ARM64 machine (0xAA64), got 0x{machine:04X}"
        )

    opt_off = pe_off + 24
    if opt_size < 112 or opt_off + opt_size > len(data):
        result["errors"].append(f"{path.name}: incomplete optional header ({opt_size} bytes)")
        return result

    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC:
        result["errors"].append(f"{path.name}: expected PE32+ magic (0x20B), got 0x{magic:04X}")
        return result

    sec_align = struct.unpack_from("<I", data, opt_off + 32)[0]
    file_align = struct.unpack_from("<I", data, opt_off + 36)[0]
    subsystem = struct.unpack_from("<H", data, opt_off + 68)[0]
    dll_chars = struct.unpack_from("<H", data, opt_off + 70)[0]

    result["section_alignment"] = sec_align
    result["file_alignment"] = file_align
    result["subsystem"] = subsystem
    result["dll_characteristics"] = dll_chars

    flags = {
        "high_entropy_va": bool(dll_chars & IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA),
        "dynamic_base": bool(dll_chars & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE),
        "force_integrity": bool(dll_chars & IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY),
        "nx_compat": bool(dll_chars & IMAGE_DLLCHARACTERISTICS_NX_COMPAT),
        "guard_cf": bool(dll_chars & IMAGE_DLLCHARACTERISTICS_GUARD_CF),
        "tsaware": bool(dll_chars & IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE),
    }
    result["flags"] = flags

    # FM-HVCI-PE-2: SectionAlignment >= 0x1000 and power of 2
    if sec_align < 0x1000 or (sec_align & (sec_align - 1)) != 0:
        result["errors"].append(
            f"{path.name}: HVCI requires SectionAlignment >= 0x1000 (power of 2), got 0x{sec_align:X}"
        )

    # FM-HVCI-PE-3: Required mitigation flags
    if not flags["nx_compat"]:
        result["errors"].append(f"{path.name}: missing IMAGE_DLLCHARACTERISTICS_NX_COMPAT (0x0100)")
    if not flags["dynamic_base"]:
        result["errors"].append(f"{path.name}: missing IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE (0x0040)")
    if not flags["high_entropy_va"]:
        result["errors"].append(f"{path.name}: missing IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA (0x0020)")

    if kind in ("kernel_sys", "hal_ext"):
        if subsystem != IMAGE_SUBSYSTEM_NATIVE:
            result["errors"].append(
                f"{path.name}: expected IMAGE_SUBSYSTEM_NATIVE (1), got {subsystem}"
            )
        if flags["tsaware"]:
            result["errors"].append(
                f"{path.name}: forbidden IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE (0x8000) on native image"
            )

    # FM-HVCI-PE-4: GUARD_CF
    want_cfg = require_guard_cf
    if want_cfg is None:
        want_cfg = kind in ("kernel_sys", "umdf_dll")
    if want_cfg and not flags["guard_cf"]:
        result["errors"].append(f"{path.name}: missing IMAGE_DLLCHARACTERISTICS_GUARD_CF (0x4000)")

    # FM-HVCI-PE-6: FORCE_INTEGRITY
    want_fi = require_force_integrity
    if want_fi is None:
        want_fi = kind == "winbio_plugin_dll"
    if want_fi and not flags["force_integrity"]:
        result["errors"].append(
            f"{path.name}: missing IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY (0x0080)"
        )

    # Sections table validation: FM-HVCI-PE-1 (zero RWX) & FM-HVCI-PE-5 (zero 0x0 chars)
    sec_table = opt_off + opt_size
    if num_sections == 0 or num_sections > 96 or sec_table + num_sections * 40 > len(data):
        result["errors"].append(f"{path.name}: invalid section table (count={num_sections})")
        return result

    sec_records: list[tuple[str, int, int, int, int]] = []
    for idx in range(num_sections):
        off = sec_table + idx * 40
        raw_name = data[off : off + 8]
        sec_name = raw_name.split(b"\x00", 1)[0].decode("latin-1", "replace")
        virt_size, virt_addr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, off + 8)
        chars = struct.unpack_from("<I", data, off + 36)[0]
        if raw_size and raw_ptr + raw_size > len(data):
            result["errors"].append(f"{path.name}: section {sec_name!r} raw data exceeds file size")
        is_rwx = bool((chars & IMAGE_SCN_MEM_WRITE) and (chars & IMAGE_SCN_MEM_EXECUTE))
        is_zero = chars == 0
        sec_records.append((sec_name, virt_size, virt_addr, raw_size, raw_ptr))
        result["sections"].append(
            {
                "name": sec_name,
                "characteristics": chars,
                "rwx": is_rwx,
                "zero_char": is_zero,
            }
        )
        if is_rwx:
            result["errors"].append(
                f"{path.name}: RWX PE section {sec_name!r} (Characteristics=0x{chars:08X}) violates HVCI W^X"
            )
        if is_zero:
            result["errors"].append(
                f"{path.name}: section {sec_name!r} has Characteristics == 0x0 (missing linker /merge directive)"
            )

    # FM-HVCI-PE-4: Whenever GUARD_CF is set or required, DataDirectory[10]
    # (LOAD_CONFIG) must map inside a valid section with Size >= 0x94,
    # GuardFlags including CF_INSTRUMENTED | CF_FUNCTION_TABLE_PRESENT (0x500),
    # and GuardCFFunctionCount > 0.
    num_rva_and_sizes = struct.unpack_from("<I", data, opt_off + 108)[0]
    lc_dir_off = opt_off + 112 + IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG * 8
    lc_rva = 0
    lc_dir_size = 0
    if num_rva_and_sizes > IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG and lc_dir_off + 8 <= opt_off + opt_size:
        lc_rva, lc_dir_size = struct.unpack_from("<II", data, lc_dir_off)

    if flags["guard_cf"] or want_cfg:
        if lc_rva == 0 or lc_dir_size == 0:
            result["errors"].append(
                f"{path.name}: GUARD_CF enabled/required but DataDirectory[10] (LOAD_CONFIG) is empty "
                f"(LoadConfigTableRVA=0x{lc_rva:X}, Size=0x{lc_dir_size:X})"
            )
        else:
            mapped_off: int | None = None
            mapped_end: int = 0
            for _, virt_size, virt_addr, raw_size, raw_ptr in sec_records:
                span = max(virt_size, raw_size)
                if virt_addr <= lc_rva < virt_addr + span:
                    delta = lc_rva - virt_addr
                    if delta < raw_size:
                        mapped_off = raw_ptr + delta
                        mapped_end = min(raw_ptr + raw_size, len(data))
                    break
            if mapped_off is None:
                result["errors"].append(
                    f"{path.name}: LOAD_CONFIG RVA 0x{lc_rva:X} does not map inside a valid PE section"
                )
            elif lc_dir_size < IMAGE_LOAD_CONFIG_MIN_CFG_SIZE:
                result["errors"].append(
                    f"{path.name}: LOAD_CONFIG DataDirectory Size 0x{lc_dir_size:X} < 0x{IMAGE_LOAD_CONFIG_MIN_CFG_SIZE:X}"
                )
            elif mapped_off + IMAGE_LOAD_CONFIG_MIN_CFG_SIZE > mapped_end:
                result["errors"].append(
                    f"{path.name}: LOAD_CONFIG structure at 0x{mapped_off:X} truncated before GuardFlags (need 0x{IMAGE_LOAD_CONFIG_MIN_CFG_SIZE:X} bytes)"
                )
            else:
                lc_struct_size = struct.unpack_from("<I", data, mapped_off)[0]
                chk_fn, disp_fn, fids_tbl, fids_cnt, gflags = struct.unpack_from(
                    "<QQQQI", data, mapped_off + 0x70
                )
                result["load_config"] = {
                    "rva": lc_rva,
                    "dir_size": lc_dir_size,
                    "struct_size": lc_struct_size,
                    "guard_cf_check_function": chk_fn,
                    "guard_cf_dispatch_function": disp_fn,
                    "guard_cf_function_table": fids_tbl,
                    "guard_cf_function_count": fids_cnt,
                    "guard_flags": gflags,
                }
                if lc_struct_size < IMAGE_LOAD_CONFIG_MIN_CFG_SIZE:
                    result["errors"].append(
                        f"{path.name}: LOAD_CONFIG.Size 0x{lc_struct_size:X} < 0x{IMAGE_LOAD_CONFIG_MIN_CFG_SIZE:X}"
                    )
                if (gflags & IMAGE_GUARD_CF_REQUIRED_FLAGS) != IMAGE_GUARD_CF_REQUIRED_FLAGS:
                    result["errors"].append(
                        f"{path.name}: LOAD_CONFIG GuardFlags 0x{gflags:X} missing CF_INSTRUMENTED|CF_FUNCTION_TABLE_PRESENT (0x500)"
                    )
                if fids_cnt == 0:
                    result["errors"].append(
                        f"{path.name}: LOAD_CONFIG GuardCFFunctionCount == 0 (empty GFIDS table)"
                    )

    return result


def audit_pe_directory(pe_dir: Path, *, strict_whcp: bool = False) -> dict[str, Any]:
    """Audit every compiled ARM64 .sys and .dll under pe_dir."""
    errors: list[str] = []
    warnings: list[str] = []
    binaries: list[dict[str, Any]] = []

    if not pe_dir.is_dir():
        return {
            "pe_dir": str(pe_dir),
            "binaries": [],
            "errors": [f"PE directory does not exist: {pe_dir}"],
            "warnings": [],
        }

    candidates = sorted(
        p
        for p in pe_dir.rglob("*")
        if p.is_file()
        and p.suffix.lower() in (".sys", ".dll")
        and not p.name.lower().endswith(".unsigned.sys")
    )
    if not candidates:
        return {
            "pe_dir": str(pe_dir),
            "binaries": [],
            "errors": [f"FM-CHK-3: no .sys or .dll PE binaries found under {pe_dir}"],
            "warnings": [],
        }

    for pe_path in candidates:
        res = inspect_pe_file(pe_path)
        if strict_whcp and res["kind"] == "kernel_sys" and not res["flags"].get("force_integrity"):
            res["warnings"].append(
                f"{pe_path.name}: FORCE_INTEGRITY (0x0080) not set (optional for standard WHQL, recommended when embed-signed)"
            )
        binaries.append(res)
        errors.extend(res["errors"])
        warnings.extend(res["warnings"])

    return {
        "pe_dir": str(pe_dir),
        "binaries": binaries,
        "errors": errors,
        "warnings": warnings,
    }


# ---------------------------------------------------------------------------
# 2. Source Code & Build Script HVCI Audit
# ---------------------------------------------------------------------------

LEGACY_POOL_RE = re.compile(
    r"\bExAllocatePool(WithTag|WithQuota|WithQuotaTag|WithTagPriority)?\s*\("
)
EXEC_NONPAGED_POOL_RE = re.compile(
    r"\bNonPagedPool(?:Execute|CacheAligned|MustSucceed|Session|CacheAlignedMustS|CacheAlignedSession)?\b(?!Nx)"
)
POOL2_EXEC_RE = re.compile(r"\bPOOL_FLAG_NON_PAGED_EXECUTE\b")
PLAIN_MMIO_RE = re.compile(r"\bMmMapIoSpace\s*\(")
PAGE_EXECUTE_RE = re.compile(r"\bPAGE_EXECUTE\w*\b")
CONTIG_LEGACY_RE = re.compile(r"\bMmAllocateContiguousMemory\s*\(")
PRAGMA_SECTION_RE = re.compile(r"(?im)^[ \t]*#\s*pragma\s+section\s*\(([^)]*)\)")
DRIVER_ENTRY_RE = re.compile(r"\bDriverEntry\s*\(")
DRIVER_RUNTIME_NX_RE = re.compile(
    r"\bExInitializeDriverRuntime\s*\(\s*DrvRtPoolNxOptIn\s*\)"
)


def _kernel_source_files(repo_root: Path) -> list[Path]:
    files: list[Path] = []
    for top in ("drivers", "common"):
        root = repo_root / top
        if not root.is_dir():
            continue
        for path in sorted(root.rglob("*")):
            if not path.is_file() or path.suffix.lower() not in KERNEL_SOURCE_SUFFIXES:
                continue
            rel_parts = path.relative_to(repo_root).parts
            if any(part.lower() in SKIP_KERNEL_SUBDIRS for part in rel_parts):
                continue
            files.append(path)
    return files


def _audit_build_scripts(repo_root: Path) -> tuple[list[dict[str, Any]], list[str]]:
    reports: list[dict[str, Any]] = []
    errors: list[str] = []

    scripts: list[Path] = []
    common_script = repo_root / "tools" / "internal" / "driver" / "kmdf-build-common.sh"
    if common_script.is_file():
        scripts.append(common_script)
    scripts.extend(sorted(repo_root.glob("drivers/*/build-macos.sh")))
    scripts.extend(sorted(repo_root.glob("tools/internal/driver/build-*macos*.sh")))
    centauri = repo_root / "tools" / "internal" / "driver" / "build-apple-centauri.py"
    if centauri.is_file():
        scripts.append(centauri)

    seen: set[Path] = set()
    for script in scripts:
        if script in seen:
            continue
        seen.add(script)
        rel = script.relative_to(repo_root).as_posix()
        if rel in INF_ONLY_BUILD_SCRIPTS:
            reports.append({"script": rel, "kind": "inf_only", "ok": True})
            continue

        text = script.read_text(encoding="utf-8", errors="replace")
        uses_common = "kmdf-build-common.sh" in text and script != common_script
        script_errors: list[str] = []

        if rel in HAL_EXT_BUILD_SCRIPTS:
            kind = "hal_ext"
            for flag_name, pat in (
                ("/align:0x1000", r"/align:(?:0x1000|4096)\b"),
                ("/nxcompat", r"/nxcompat\b"),
                ("/dynamicbase", r"/dynamicbase\b"),
                ("/highentropyva", r"/highentropyva\b"),
                ("/merge:_guard_check_icall_=.rdata", r"/merge:_guard_check_icall_=\.rdata"),
                ("/merge:_guard_dispatch_icall_=.rdata", r"/merge:_guard_dispatch_icall_=\.rdata"),
                ("/merge:memcmp_=.text", r"/merge:memcmp_=\.text"),
            ):
                if not re.search(pat, text, re.I):
                    script_errors.append(f"{rel}: HAL ext build missing linker flag {flag_name}")
        elif rel in UMDF_BUILD_SCRIPTS:
            kind = "umdf"
            for flag_name, pat in (
                ("/guard:cf", r"/guard:cf\b"),
                ("/align:0x1000", r"/align:(?:0x1000|4096)\b"),
                ("/nxcompat", r"/nxcompat\b"),
                ("/dynamicbase", r"/dynamicbase\b"),
                ("/highentropyva", r"/highentropyva\b"),
                ("/merge:_guard_check_icall_=.rdata", r"/merge:_guard_check_icall_=\.rdata"),
            ):
                if not re.search(pat, text, re.I):
                    script_errors.append(f"{rel}: UMDF build missing flag {flag_name}")
        elif uses_common:
            kind = "kmdf_common_client"
            if re.search(r"(?m)^\s*KMDF_GUARD_CF\s*=\s*(?:(?:\"\"|'')\s*)?(?:#.*)?$", text):
                script_errors.append(
                    f"{rel}: clears KMDF_GUARD_CF (leaves driver objects uninstrumented while linker sets GUARD_CF)"
                )
        else:
            kind = "common" if script == common_script else "standalone_kernel"
            for flag_name, pat in (
                ("POOL_NX_OPTIN=1", r"POOL_NX_OPTIN=1\b"),
                ("/guard:cf", r"/guard:cf\b"),
                ("/align:0x1000", r"/align:(?:0x1000|4096)\b"),
                ("/nxcompat", r"/nxcompat\b"),
                ("/dynamicbase", r"/dynamicbase\b"),
                ("/highentropyva", r"/highentropyva\b"),
                ("/merge:_guard_check_icall_=.rdata", r"/merge:_guard_check_icall_=\.rdata"),
                ("/merge:_guard_dispatch_icall_=.rdata", r"/merge:_guard_dispatch_icall_=\.rdata"),
            ):
                if not re.search(pat, text, re.I):
                    script_errors.append(f"{rel}: kernel build missing required HVCI flag {flag_name}")

        reports.append({"script": rel, "kind": kind, "ok": not script_errors, "errors": script_errors})
        errors.extend(script_errors)

    return reports, errors


def audit_source_tree(repo_root: Path) -> dict[str, Any]:
    """Audit all kernel C/C++ sources and build scripts for HVCI compliance."""
    errors: list[str] = []
    driver_entries: list[dict[str, Any]] = []
    files = _kernel_source_files(repo_root)

    for path in files:
        rel = path.relative_to(repo_root).as_posix()
        raw = path.read_text(encoding="utf-8", errors="replace")
        stripped = strip_c_comments_and_strings(raw)

        # FM-HVCI-SRC-1: Executable pool APIs / constants
        for m in LEGACY_POOL_RE.finditer(stripped):
            ln = stripped.count("\n", 0, m.start()) + 1
            errors.append(f"{rel}:{ln}: FM-HVCI-SRC-1: legacy pool allocator {m.group(0).strip()}; use ExAllocatePool2")
        for m in EXEC_NONPAGED_POOL_RE.finditer(stripped):
            ln = stripped.count("\n", 0, m.start()) + 1
            errors.append(f"{rel}:{ln}: FM-HVCI-SRC-1: executable pool type {m.group(0)}; use NonPagedPoolNx / POOL_FLAG_NON_PAGED")
        for m in POOL2_EXEC_RE.finditer(stripped):
            ln = stripped.count("\n", 0, m.start()) + 1
            errors.append(f"{rel}:{ln}: FM-HVCI-SRC-1: executable POOL_FLAG_NON_PAGED_EXECUTE forbidden under HVCI")

        # FM-HVCI-SRC-3: Executable MMIO mappings
        for m in PLAIN_MMIO_RE.finditer(stripped):
            ln = stripped.count("\n", 0, m.start()) + 1
            errors.append(f"{rel}:{ln}: FM-HVCI-SRC-3: MmMapIoSpace( maps RWX on ARM64; use MmMapIoSpaceEx")
        for ln, args in _find_balanced_calls(stripped, "MmMapIoSpaceEx"):
            parts = _split_c_args(args)
            prot = parts[2] if len(parts) >= 3 else ""
            if not prot:
                errors.append(f"{rel}:{ln}: FM-HVCI-SRC-3: MmMapIoSpaceEx missing protection argument")
            elif PAGE_EXECUTE_RE.search(prot):
                errors.append(f"{rel}:{ln}: FM-HVCI-SRC-3: MmMapIoSpaceEx requests executable protection ({prot})")

        # FM-HVCI-SRC-4: Kernel MDL mappings without MdlMappingNoExecute
        for ln, args in _find_balanced_calls(stripped, "MmGetSystemAddressForMdlSafe"):
            parts = _split_c_args(args)
            prio = parts[1] if len(parts) >= 2 else ""
            if "MdlMappingNoExecute" not in prio:
                errors.append(
                    f"{rel}:{ln}: FM-HVCI-SRC-4: MmGetSystemAddressForMdlSafe missing MdlMappingNoExecute ({prio})"
                )
        for ln, args in _find_balanced_calls(stripped, "MmMapLockedPagesSpecifyCache"):
            parts = _split_c_args(args)
            mode = parts[1] if len(parts) >= 2 else ""
            prio = parts[5] if len(parts) >= 6 else ""
            if "UserMode" not in mode and "MdlMappingNoExecute" not in prio:
                errors.append(
                    f"{rel}:{ln}: FM-HVCI-SRC-4: KernelMode MmMapLockedPagesSpecifyCache missing MdlMappingNoExecute ({prio})"
                )

        # FM-HVCI-SRC-5: Contiguous legacy allocator, PAGE_EXECUTE*, writable-executable pragma
        for m in CONTIG_LEGACY_RE.finditer(stripped):
            ln = stripped.count("\n", 0, m.start()) + 1
            errors.append(
                f"{rel}:{ln}: FM-HVCI-SRC-5: MmAllocateContiguousMemory( lacks cache/NX control; use MmAllocateContiguousMemorySpecifyCache*"
            )
        for m in PAGE_EXECUTE_RE.finditer(stripped):
            ln = stripped.count("\n", 0, m.start()) + 1
            errors.append(f"{rel}:{ln}: FM-HVCI-SRC-5: executable page protection token {m.group(0)} forbidden in kernel source")
        for m in PRAGMA_SECTION_RE.finditer(raw):
            spec = m.group(1).lower()
            if "write" in spec and "execute" in spec:
                ln = raw.count("\n", 0, m.start()) + 1
                errors.append(f"{rel}:{ln}: FM-HVCI-SRC-5: writable+executable #pragma section forbidden under HVCI")

        # FM-HVCI-SRC-2: Kernel DriverEntry must call ExInitializeDriverRuntime(DrvRtPoolNxOptIn)
        rel_parts = path.relative_to(repo_root).parts
        if (
            rel_parts[0] == "drivers"
            and path.suffix.lower() in (".c", ".cpp")
            and DRIVER_ENTRY_RE.search(stripped)
        ):
            drv_root = f"{rel_parts[0]}/{rel_parts[1]}"
            if drv_root in UMDF_DRIVER_DIRS:
                continue
            has_nx_rt = bool(DRIVER_RUNTIME_NX_RE.search(stripped))
            driver_entries.append({"file": rel, "driver": rel_parts[1], "has_pool_nx_runtime": has_nx_rt})
            if not has_nx_rt:
                errors.append(
                    f"{rel}: FM-HVCI-SRC-2: DriverEntry does not call ExInitializeDriverRuntime(DrvRtPoolNxOptIn)"
                )

    build_reports, build_errors = _audit_build_scripts(repo_root)
    errors.extend(build_errors)

    return {
        "scanned_source_files": len(files),
        "driver_entries": driver_entries,
        "build_scripts": build_reports,
        "errors": errors,
    }


# ---------------------------------------------------------------------------
# 3. Universal DCH INF / INX Audit (InfVerif /w /h)
# ---------------------------------------------------------------------------

def _decode_inf_bytes(raw: bytes) -> str:
    if raw.startswith((b"\xff\xfe", b"\xfe\xff")):
        return raw.decode("utf-16")
    if raw.startswith(b"\xef\xbb\xbf"):
        return raw.decode("utf-8-sig")
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError:
        return raw.decode("latin-1")


def _strip_inf_comment(line: str) -> str:
    in_quotes = False
    i = 0
    while i < len(line):
        ch = line[i]
        if ch == '"':
            if in_quotes and i + 1 < len(line) and line[i + 1] == '"':
                i += 2
                continue
            in_quotes = not in_quotes
        elif ch == ";" and not in_quotes:
            return line[:i]
        i += 1
    return line


def _split_csv_quoted(line: str) -> list[str]:
    fields: list[str] = []
    cur: list[str] = []
    in_quotes = False
    i = 0
    while i < len(line):
        ch = line[i]
        if ch == '"':
            if in_quotes and i + 1 < len(line) and line[i + 1] == '"':
                cur.append('"')
                i += 2
                continue
            in_quotes = not in_quotes
            cur.append(ch)
        elif ch == "," and not in_quotes:
            fields.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
        i += 1
    fields.append("".join(cur))
    return fields


def _unquote(val: str) -> str:
    s = val.strip()
    if len(s) >= 2 and s[0] == '"' and s[-1] == '"':
        return s[1:-1].replace('""', '"')
    return s


def _expand_strings(value: str, strings: dict[str, str]) -> str:
    sentinel = "\x00PCT\x00"
    work = value.replace("%%", sentinel)

    def _repl(match: re.Match[str]) -> str:
        tok = match.group(1).lower()
        return strings.get(tok, match.group(0))

    out = re.sub(r"%([^%]+)%", _repl, work)
    return out.replace(sentinel, "%")


def _parse_inf_sections(text: str) -> tuple[dict[str, tuple[str, list[str]]], list[str]]:
    """Parse INF into {section_lower: (orig_name, [logical_lines])} + all logical lines."""
    sections: dict[str, tuple[str, list[str]]] = {}
    all_lines: list[str] = []
    cur_low: str | None = None
    buf = ""
    for raw in text.splitlines():
        code = _strip_inf_comment(raw).rstrip()
        if buf:
            code = code.lstrip()
        if code.endswith("\\"):
            buf += code[:-1]
            continue
        line = (buf + code).strip()
        buf = ""
        if not line:
            continue
        all_lines.append(line)
        if line.startswith("[") and line.endswith("]"):
            orig = line[1:-1].strip()
            cur_low = orig.lower()
            if cur_low not in sections:
                sections[cur_low] = (orig, [])
        elif cur_low is not None:
            sections[cur_low][1].append(line)
    if buf.strip():
        line = buf.strip()
        all_lines.append(line)
        if cur_low is not None:
            sections[cur_low][1].append(line)
    return sections, all_lines


def audit_inf_tree(
    repo_root: Path,
    *,
    strict_whcp: bool = False,
    check_waivers: bool = True,
) -> dict[str, Any]:
    """Audit all INF/INX files under drivers/ against DCH / InfVerif /w /h rules."""
    drivers_dir = repo_root / "drivers"
    inf_paths = sorted(
        list(drivers_dir.glob("*/*.inx")) + list(drivers_dir.glob("*/*.inf"))
    )

    errors: list[str] = []
    warnings: list[str] = []
    inf_reports: list[dict[str, Any]] = []

    used_dirid_waivers: set[tuple[str, str]] = set()
    used_missing_dd_waivers: set[str] = set()
    used_svcbin_waivers: set[tuple[str, str]] = set()
    used_sanctioned_hklm: set[tuple[str, str]] = set()
    used_whcp_hklm: set[tuple[str, str]] = set()

    for path in inf_paths:
        rel = path.relative_to(repo_root).as_posix()
        text = _decode_inf_bytes(path.read_bytes())
        sections, all_lines = _parse_inf_sections(text)
        inf_errors: list[str] = []
        inf_warnings: list[str] = []
        hklm_summary: list[dict[str, str]] = []
        dirid_summary: list[dict[str, str]] = []

        # Parse [Strings]
        strings: dict[str, str] = {}
        if "strings" in sections:
            for line in sections["strings"][1]:
                if "=" in line:
                    k, v = line.split("=", 1)
                    strings[k.strip().lower()] = _unquote(v)

        # [Version] checks: FM-DCH-INF-1 & FM-DCH-INF-4
        ver_map: dict[str, str] = {}
        if "version" in sections:
            for line in sections["version"][1]:
                if "=" in line:
                    k, v = line.split("=", 1)
                    ver_map[k.strip().lower()] = _unquote(v)
        else:
            inf_errors.append(f"{rel}: missing [Version] section")

        if ver_map.get("pnplockdown", "").strip() != "1":
            inf_errors.append(f"{rel}: FM-DCH-INF-1 (InfVerif 1324): missing PnpLockdown = 1")

        driver_ver = ver_map.get("driverver", "")
        if not driver_ver or not DRIVER_VER_RE.match(driver_ver):
            inf_errors.append(f"{rel}: FM-DCH-INF-4: missing or invalid DriverVer ({driver_ver!r})")

        has_catalog = any(
            (k == "catalogfile" or k.startswith("catalogfile.")) and v.lower().endswith(".cat")
            for k, v in ver_map.items()
        )
        if not has_catalog:
            inf_errors.append(f"{rel}: FM-DCH-INF-4: missing valid CatalogFile in [Version]")

        cls = ver_map.get("class", "")
        cls_guid = ver_map.get("classguid", "")
        if not cls or not VALID_GUID_RE.match(cls_guid):
            inf_errors.append(
                f"{rel}: FM-DCH-INF-4: missing Class ({cls!r}) or malformed ClassGuid ({cls_guid!r})"
            )

        # Architecture decoration: [Manufacturer] NTarm64/NT$ARCH$ or Primitive [DefaultInstall.NT$ARCH$]
        is_primitive = any(
            re.match(r"(?i)^defaultinstall\.nt(?:arm64|\$arch\$)", s) for s in sections
        )
        if "manufacturer" in sections:
            mfg_lines = [l for l in sections["manufacturer"][1] if "=" in l]
            if not mfg_lines:
                inf_errors.append(f"{rel}: FM-DCH-INF-4: empty [Manufacturer] section")
            for ml in mfg_lines:
                rhs = ml.split("=", 1)[1]
                parts = [p.strip() for p in rhs.split(",")]
                if len(parts) < 2 or not any(
                    re.match(r"(?i)^nt(?:arm64|\$arch\$)", p) for p in parts[1:]
                ):
                    inf_errors.append(
                        f"{rel}: FM-DCH-INF-4: [Manufacturer] entry missing NTarm64/NT$ARCH$ decoration ({ml})"
                    )
        elif not is_primitive:
            inf_errors.append(
                f"{rel}: FM-DCH-INF-4: missing [Manufacturer] and no Primitive [DefaultInstall.NT$ARCH$]"
            )

        # CoInstallers forbidden by Universal DCH (InfVerif 1301 / 1307)
        for sec_low, (sec_orig, sec_lines) in sections.items():
            if sec_low.endswith(".coinstallers"):
                inf_errors.append(
                    f"{rel}: FM-DCH-INF-4 (InfVerif 1301/1307): CoInstallers section [{sec_orig}] forbidden in Universal DCH"
                )
            for line in sec_lines:
                if re.search(r"(?i)\bCoInstallers32\b", line):
                    inf_errors.append(
                        f"{rel}: FM-DCH-INF-4 (InfVerif 1301/1307): CoInstallers32 directive forbidden in [{sec_orig}]"
                    )

        # Hardcoded Win32 C:\Windows paths
        for line in all_lines:
            if WIN32_HARDCODED_PATH_RE.search(line):
                inf_errors.append(f"{rel}: FM-DCH-INF-4: hardcoded Win32 path in INF ({line})")

        # CopyFiles / SourceDisksNames / SourceDisksFiles consistency
        copy_sections: set[str] = set()
        copied_files: set[str] = set()
        for sec_low, (sec_orig, sec_lines) in sections.items():
            for line in sec_lines:
                m_cf = re.match(r"(?i)^CopyFiles\s*=\s*(.+)$", line)
                if m_cf:
                    for item in m_cf.group(1).split(","):
                        item = item.strip()
                        if not item:
                            continue
                        if item.startswith("@"):
                            copied_files.add(item[1:].lower())
                        else:
                            copy_sections.add(item.lower())

        for cs in sorted(copy_sections):
            if cs not in sections:
                inf_errors.append(f"{rel}: FM-DCH-INF-4: CopyFiles references undefined section [{cs}]")
                continue
            for line in sections[cs][1]:
                fields = [f.strip() for f in line.split(",")]
                fname = fields[1] if len(fields) >= 2 and fields[1] else fields[0]
                if fname:
                    copied_files.add(fname.lower())

        has_sdn = any(k == "sourcedisksnames" or k.startswith("sourcedisksnames.") for k in sections)
        sdf_files: set[str] = set()
        for sec_low, (_, sec_lines) in sections.items():
            if sec_low == "sourcedisksfiles" or sec_low.startswith("sourcedisksfiles."):
                for line in sec_lines:
                    if "=" in line:
                        sdf_files.add(line.split("=", 1)[0].strip().lower())

        if copied_files:
            if not has_sdn or not sdf_files:
                inf_errors.append(
                    f"{rel}: FM-DCH-INF-4: INF copies files but is missing [SourceDisksNames] or [SourceDisksFiles]"
                )
            missing_in_sdf = sorted(copied_files - sdf_files)
            if missing_in_sdf:
                inf_errors.append(
                    f"{rel}: FM-DCH-INF-4 (InfVerif 2084): CopyFiles entries missing from [SourceDisksFiles]: {missing_in_sdf}"
                )
            unused_in_sdf = sorted(sdf_files - copied_files)
            if unused_in_sdf:
                inf_errors.append(
                    f"{rel}: FM-DCH-INF-4: [SourceDisksFiles] entries not referenced by CopyFiles: {unused_in_sdf}"
                )

            # FM-DCH-INF-2: [DestinationDirs] and DIRID 13 isolation
            if "destinationdirs" not in sections:
                inf_errors.append(f"{rel}: FM-DCH-INF-2: INF has CopyFiles but no [DestinationDirs]")
            else:
                dd_entries: dict[str, str] = {}
                for line in sections["destinationdirs"][1]:
                    if "=" in line:
                        k, v = line.split("=", 1)
                        dd_entries[k.strip().lower()] = re.sub(r"\s*,\s*", ",", v.strip())

                if "defaultdestdir" not in dd_entries:
                    if rel in ALLOW_MISSING_DEFAULT_DEST_DIR:
                        used_missing_dd_waivers.add(rel)
                    else:
                        inf_errors.append(
                            f"{rel}: FM-DCH-INF-2: [DestinationDirs] missing DefaultDestDir = 13"
                        )

                for key_low, val in dd_entries.items():
                    val_low = val.lower()
                    if val_low == "13" or val_low.startswith("13,"):
                        dirid_summary.append({"target": key_low, "dirid": val, "status": "dch_13"})
                        continue
                    waiver = NON_13_DIRID_EXCEPTIONS.get((rel, key_low))
                    if waiver and waiver[0] == val_low:
                        used_dirid_waivers.add((rel, key_low))
                        cat = waiver[1]
                        dirid_summary.append(
                            {"target": key_low, "dirid": val, "status": cat, "reason": waiver[2]}
                        )
                        if strict_whcp and cat == "whcp_remediation":
                            inf_errors.append(
                                f"{rel}: FM-DCH-INF-2 (--strict-whcp): non-13 DIRID {key_low}={val} ({waiver[2]})"
                            )
                        elif cat == "whcp_remediation":
                            inf_warnings.append(
                                f"{rel}: WHCP remediation DIRID {key_low}={val} ({waiver[2]})"
                            )
                    else:
                        inf_errors.append(
                            f"{rel}: FM-DCH-INF-2: non-13 DestinationDirs entry {key_low} = {val}"
                        )

        # ServiceBinary & AddService checks
        for sec_low, (sec_orig, sec_lines) in sections.items():
            for line in sec_lines:
                m_sb = re.match(r"(?i)^ServiceBinary\s*=\s*(.+)$", line)
                if m_sb:
                    sb = _unquote(m_sb.group(1))
                    sb_low = sb.lower()
                    if not sb_low.startswith("%13%\\"):
                        waiver = NON_13_SERVICE_BINARY_EXCEPTIONS.get((rel, sec_low))
                        if waiver and sb_low == waiver[0]:
                            used_svcbin_waivers.add((rel, sec_low))
                            cat = waiver[1]
                            if strict_whcp and cat == "whcp_remediation":
                                inf_errors.append(
                                    f"{rel}: FM-DCH-INF-2 (--strict-whcp): [{sec_orig}] ServiceBinary={sb} ({waiver[2]})"
                                )
                        else:
                            inf_errors.append(
                                f"{rel}: FM-DCH-INF-2: [{sec_orig}] ServiceBinary must use %13%\\, got {sb!r}"
                            )

                m_as = re.match(r"(?i)^AddService\s*=\s*(.+)$", line)
                if m_as:
                    fields = [f.strip() for f in m_as.group(1).split(",")]
                    if len(fields) >= 2 and fields[1]:
                        tok = _expand_strings(fields[1], strings)
                        try:
                            fl = int(tok, 0)
                            if fl < 0 or (fl & ~ADD_SERVICE_VALID_MASK):
                                inf_errors.append(
                                    f"{rel}: FM-DCH-INF-4: [{sec_orig}] invalid AddService flags 0x{fl:X} ({line})"
                                )
                        except ValueError:
                            inf_errors.append(
                                f"{rel}: FM-DCH-INF-4: [{sec_orig}] unparseable AddService flags {fields[1]!r} ({line})"
                            )

        # FM-DCH-INF-3: Absolute registry key classification (HKLM / HKCR / HKCU / HKU)
        for sec_low, (sec_orig, sec_lines) in sections.items():
            for line in sec_lines:
                m_reg = re.match(r"(?i)^(HKLM|HKCR|HKCU|HKU)\s*,", line)
                if not m_reg:
                    continue
                root_hive = m_reg.group(1).upper()
                fields = _split_csv_quoted(line)
                raw_subkey = _unquote(_expand_strings(fields[1], strings)) if len(fields) >= 2 else ""
                subkey_low = raw_subkey.lower()

                matched_category: str | None = None
                matched_reason = ""
                if root_hive == "HKLM":
                    for prefix, reason in SANCTIONED_HKLM_PREFIXES.get(rel, ()):
                        if subkey_low.startswith(prefix):
                            matched_category = "sanctioned"
                            matched_reason = reason
                            used_sanctioned_hklm.add((rel, prefix))
                            break
                    if matched_category is None:
                        for prefix, reason in WHCP_REMEDIATION_HKLM_PREFIXES.get(rel, ()):
                            if subkey_low.startswith(prefix):
                                matched_category = "whcp_remediation"
                                matched_reason = reason
                                used_whcp_hklm.add((rel, prefix))
                                break

                if matched_category == "sanctioned":
                    hklm_summary.append(
                        {"section": sec_orig, "subkey": raw_subkey, "classification": "sanctioned", "reason": matched_reason}
                    )
                elif matched_category == "whcp_remediation":
                    hklm_summary.append(
                        {"section": sec_orig, "subkey": raw_subkey, "classification": "whcp_remediation", "reason": matched_reason}
                    )
                    if strict_whcp:
                        inf_errors.append(
                            f"{rel}: FM-DCH-INF-3 (--strict-whcp): [{sec_orig}] {root_hive}\\{raw_subkey} ({matched_reason})"
                        )
                    else:
                        inf_warnings.append(
                            f"{rel}: WHCP remediation [{sec_orig}] {root_hive}\\{raw_subkey} ({matched_reason})"
                        )
                else:
                    inf_errors.append(
                        f"{rel}: FM-DCH-INF-3 (InfVerif 1304): unclassified absolute registry write [{sec_orig}] {root_hive}\\{raw_subkey}"
                    )

        inf_reports.append(
            {
                "inf": rel,
                "class": cls,
                "driver_ver": driver_ver,
                "pnp_lockdown": ver_map.get("pnplockdown", ""),
                "is_primitive": is_primitive,
                "copies_files": bool(copied_files),
                "dirids": dirid_summary,
                "hklm_entries": hklm_summary,
                "ok": not inf_errors,
                "errors": inf_errors,
                "warnings": inf_warnings,
            }
        )
        errors.extend(inf_errors)
        warnings.extend(inf_warnings)

    # FM-CHK-2: Waiver ratchet check (ensure no stale allowlist entries)
    if check_waivers:
        for key in sorted(set(NON_13_DIRID_EXCEPTIONS) - used_dirid_waivers):
            errors.append(f"FM-CHK-2: stale NON_13_DIRID_EXCEPTIONS entry: {key}")
        for key in sorted(set(ALLOW_MISSING_DEFAULT_DEST_DIR) - used_missing_dd_waivers):
            errors.append(f"FM-CHK-2: stale ALLOW_MISSING_DEFAULT_DEST_DIR entry: {key}")
        for key in sorted(set(NON_13_SERVICE_BINARY_EXCEPTIONS) - used_svcbin_waivers):
            errors.append(f"FM-CHK-2: stale NON_13_SERVICE_BINARY_EXCEPTIONS entry: {key}")
        for inf_rel, entries in SANCTIONED_HKLM_PREFIXES.items():
            for prefix, _ in entries:
                if (inf_rel, prefix) not in used_sanctioned_hklm:
                    errors.append(f"FM-CHK-2: stale SANCTIONED_HKLM_PREFIXES entry: {(inf_rel, prefix)}")
        for inf_rel, entries in WHCP_REMEDIATION_HKLM_PREFIXES.items():
            for prefix, _ in entries:
                if (inf_rel, prefix) not in used_whcp_hklm:
                    errors.append(f"FM-CHK-2: stale WHCP_REMEDIATION_HKLM_PREFIXES entry: {(inf_rel, prefix)}")

    return {
        "infs": inf_reports,
        "errors": errors,
        "warnings": warnings,
    }


def run_audit(
    repo_root: Path,
    *,
    pe_dir: Path | None = None,
    strict_whcp: bool = False,
    check_waivers: bool = True,
) -> dict[str, Any]:
    """Run full source, build-script, INF, and optional PE binary audit."""
    src_res = audit_source_tree(repo_root)
    inf_res = audit_inf_tree(repo_root, strict_whcp=strict_whcp, check_waivers=check_waivers)
    pe_res = audit_pe_directory(pe_dir, strict_whcp=strict_whcp) if pe_dir is not None else None

    all_errors = list(src_res["errors"]) + list(inf_res["errors"])
    all_warnings = list(inf_res["warnings"])
    if pe_res is not None:
        all_errors.extend(pe_res["errors"])
        all_warnings.extend(pe_res["warnings"])

    return {
        "passed": len(all_errors) == 0,
        "strict_whcp": strict_whcp,
        "summary": {
            "scanned_source_files": src_res["scanned_source_files"],
            "driver_entry_count": len(src_res["driver_entries"]),
            "build_script_count": len(src_res["build_scripts"]),
            "inf_count": len(inf_res["infs"]),
            "pe_binary_count": len(pe_res["binaries"]) if pe_res is not None else 0,
            "error_count": len(all_errors),
            "warning_count": len(all_warnings),
        },
        "source": src_res,
        "inf": inf_res,
        "pe": pe_res,
        "errors": all_errors,
        "warnings": all_warnings,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--repo",
        type=Path,
        default=REPO_DEFAULT,
        help="Path to Glass repository root",
    )
    parser.add_argument(
        "--pe-dir",
        type=Path,
        default=None,
        help="Optional directory of compiled ARM64 .sys/.dll binaries to inspect for HVCI PE compliance",
    )
    parser.add_argument(
        "--strict-whcp",
        action="store_true",
        help="Treat tracked WHCP/InfVerif remediation waivers as hard errors",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        dest="emit_json",
        help="Emit structured JSON report to stdout",
    )
    args = parser.parse_args(argv)

    report = run_audit(args.repo.resolve(), pe_dir=args.pe_dir, strict_whcp=args.strict_whcp)

    if args.emit_json:
        print(json.dumps(report, indent=2))
    else:
        s = report["summary"]
        for err in report["errors"]:
            print(f"ERROR: {err}", file=sys.stderr)
        status = "PASS" if report["passed"] else "FAIL"
        print(
            f"whql-hvci-readiness: {status} "
            f"(sources={s['scanned_source_files']}, driver_entries={s['driver_entry_count']}, "
            f"build_scripts={s['build_script_count']}, infs={s['inf_count']}, "
            f"pe_binaries={s['pe_binary_count']}, errors={s['error_count']}, warnings={s['warning_count']})"
        )
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
