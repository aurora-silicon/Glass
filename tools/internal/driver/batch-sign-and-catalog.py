#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Single-pass batched ARM64 Windows driver signing and catalog generator.

Embed-signs every PE (.sys/.dll/.exe) across a driver set in parallel on macOS
via osslsigncode, generates unsigned .cat files for all packages in ONE WinPE
QEMU pass (or local makecat), signs every .cat on macOS via osslsigncode, and
verifies every package with verify-catalog-hashes.py.

Security invariant:
  Private keys (.pfx/.p12/.key) NEVER enter the QEMU WinPE disk image or the
  signed output tree. WinPE executes only makecat.exe against already-signed
  PEs and .inf files; all cryptographic signing happens on the macOS host.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
import hashlib
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from typing import Any


SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[2]
DEFAULT_VERIFIER = SCRIPT_DIR / "verify-catalog-hashes.py"
DEFAULT_QEMU_LOCK = "/tmp/ntasi-qemu-catalog.lock"
STAGE_TAG_NAME = "NTASI-BATCH-CATALOG-STAGE.TAG"
MIN_FAT32_STAGE_MB = 264
FAT32_CLUSTER_SLACK_BYTES = 32 * 1024

HAL_EXTENSION_PFX = "OEM_HAL_Extension_Test_Cert_2017.pfx"
HAL_EXTENSION_SUBJECT = "CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)"
DRIVER_TEST_PFX = "OEM_Test_Cert_2017.pfx"
DRIVER_TEST_SUBJECT = "CN=Windows OEM Test Cert 2017 (TEST ONLY)"
INTERMEDIATE_CER = "OEM_Intermediate_Cert_2017.cer"

SKIP_SCAN_DIRS = {"wdk-clang-include", "logs", "__pycache__", ".git", ".svn"}
PRIVATE_KEY_SUFFIXES = {".pfx", ".p12", ".key", ".pem", ".jks"}


class BatchSignError(RuntimeError):
    """Fail-closed error raised by batch-sign-and-catalog."""


@dataclass(frozen=True)
class InfMetadata:
    inf_path: Path
    inf_name: str
    catalog_file: str
    source_files: list[str]
    strings: dict[str, str]
    has_hal_ext_attribute: bool


@dataclass(frozen=True)
class CertSpec:
    role: str
    pfx_path: Path
    intermediate_path: Path
    expected_subject: str


@dataclass(frozen=True)
class CatalogJob:
    package_name: str
    inf_name: str
    cdf_name: str
    catalog_name: str
    members: list[str]


@dataclass(frozen=True)
class ResolvedMember:
    canonical_rel: str
    source_path: Path
    is_pe: bool


@dataclass
class PackagePlan:
    name: str
    source_dir: Path
    cert_spec: CertSpec
    infs: list[InfMetadata]
    members: dict[str, ResolvedMember]
    catalog_jobs: list[CatalogJob]


# ---------------------------------------------------------------------------
# INF parsing (UTF-8 / UTF-16 / latin-1, ';' comments, '\' continuations,
# [Strings] substitution, [Version] CatalogFile, [SourceDisksFiles(.ARM64)])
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
    length = len(line)
    while i < length:
        ch = line[i]
        if ch == '"':
            if in_quotes and i + 1 < length and line[i + 1] == '"':
                i += 2
                continue
            in_quotes = not in_quotes
        elif ch == ";" and not in_quotes:
            return line[:i]
        i += 1
    return line


def _unquote_inf_value(value: str) -> str:
    stripped = value.strip()
    if len(stripped) >= 2 and stripped[0] == '"' and stripped[-1] == '"':
        return stripped[1:-1].replace('""', '"')
    return stripped


def _logical_inf_lines(text: str) -> list[str]:
    logical: list[str] = []
    buffer = ""
    for raw_line in text.splitlines():
        code = _strip_inf_comment(raw_line).rstrip()
        if buffer:
            code = code.lstrip()
        if code.endswith("\\"):
            buffer += code[:-1]
            continue
        combined = (buffer + code).strip()
        buffer = ""
        if combined:
            logical.append(combined)
    if buffer.strip():
        logical.append(buffer.strip())
    return logical


def _expand_inf_strings(value: str, strings: dict[str, str]) -> str:
    sentinel = "\x00PCT\x00"
    work = value.replace("%%", sentinel)

    def _replace(match: re.Match[str]) -> str:
        token = match.group(1)
        lowered = token.lower()
        if lowered in strings:
            return strings[lowered]
        return match.group(0)

    expanded = re.sub(r"%([^%]+)%", _replace, work)
    return expanded.replace(sentinel, "%")


def _split_csv_respecting_quotes(text: str) -> list[str]:
    fields: list[str] = []
    cur: list[str] = []
    in_quotes = False
    i = 0
    while i < len(text):
        ch = text[i]
        if ch == '"':
            if in_quotes and i + 1 < len(text) and text[i + 1] == '"':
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


def _validate_relative_member_path(raw_rel: str, inf_path: Path, field_label: str) -> str:
    if "%" in raw_rel and re.search(r"%[^%]+%", raw_rel):
        raise BatchSignError(
            f"{inf_path.name}: {field_label} contains unexpanded string token: {raw_rel!r}"
        )
    if re.search(r"\$[A-Za-z][A-Za-z0-9_]*\$", raw_rel):
        raise BatchSignError(
            f"{inf_path.name}: {field_label} contains unstamped variable: {raw_rel!r}"
        )
    normalized = raw_rel.replace("\\", "/").strip()
    if not normalized or normalized.startswith("/") or re.match(r"^[A-Za-z]:", normalized):
        raise BatchSignError(
            f"{inf_path.name}: invalid {field_label} path: {raw_rel!r}"
        )
    parts = [part for part in normalized.split("/") if part not in ("", ".")]
    if not parts or any(part == ".." for part in parts):
        raise BatchSignError(
            f"{inf_path.name}: path traversal rejected in {field_label}: {raw_rel!r}"
        )
    return "/".join(parts)


def parse_inf(inf_path: Path) -> InfMetadata:
    """Parse a Windows .inf/.inx file for CatalogFile, [SourceDisksFiles], and HAL attributes."""
    try:
        raw = inf_path.read_bytes()
    except OSError as err:
        raise BatchSignError(f"failed to read INF {inf_path}: {err}") from err

    text = _decode_inf_bytes(raw)
    sections: dict[str, list[str]] = {}
    current_section: str | None = None
    for line in _logical_inf_lines(text):
        if line.startswith("[") and line.endswith("]"):
            current_section = line[1:-1].strip().lower()
            sections.setdefault(current_section, [])
        elif current_section is not None:
            sections[current_section].append(line)

    # Parse [Strings] (plus [Strings.0409] fallback if present).
    strings: dict[str, str] = {}
    for sec_name in ("strings.0409", "strings"):
        for line in sections.get(sec_name, []):
            if "=" not in line:
                continue
            key, val = line.split("=", 1)
            key_norm = key.strip().lower()
            if key_norm:
                strings[key_norm] = _unquote_inf_value(val)

    # Parse [Version] -> CatalogFile(.NTARM64 / .NT / bare)
    version_kv: dict[str, str] = {}
    for line in sections.get("version", []):
        if "=" not in line:
            continue
        key, val = line.split("=", 1)
        version_kv[key.strip().lower()] = val.strip()

    catalog_raw: str | None = None
    for key in ("catalogfile.ntarm64", "catalogfile.nt", "catalogfile"):
        if key in version_kv and version_kv[key]:
            catalog_raw = version_kv[key]
            break
    if not catalog_raw:
        raise BatchSignError(f"{inf_path.name}: missing [Version] CatalogFile directive")

    catalog_expanded = _unquote_inf_value(_expand_inf_strings(catalog_raw, strings))
    catalog_rel = _validate_relative_member_path(catalog_expanded, inf_path, "CatalogFile")
    if "/" in catalog_rel or not catalog_rel.lower().endswith(".cat"):
        raise BatchSignError(
            f"{inf_path.name}: CatalogFile must be a bare .cat filename (got {catalog_expanded!r})"
        )

    # Parse [SourceDisksFiles], [SourceDisksFiles.ARM64], [SourceDisksFiles.NTARM64]
    source_files: list[str] = []
    seen_lower: dict[str, str] = {}
    for sec_name in ("sourcedisksfiles", "sourcedisksfiles.arm64", "sourcedisksfiles.ntarm64"):
        for line in sections.get(sec_name, []):
            if "=" not in line:
                continue
            lhs, rhs = line.split("=", 1)
            file_expanded = _unquote_inf_value(_expand_inf_strings(lhs, strings))
            rhs_fields = _split_csv_respecting_quotes(rhs)
            subdir = ""
            if len(rhs_fields) >= 2:
                subdir = _unquote_inf_value(_expand_inf_strings(rhs_fields[1], strings)).strip()
            combined = f"{subdir}/{file_expanded}" if subdir else file_expanded
            rel = _validate_relative_member_path(combined, inf_path, "[SourceDisksFiles]")
            key_lower = rel.lower()
            if key_lower in seen_lower:
                if seen_lower[key_lower] != rel:
                    raise BatchSignError(
                        f"{inf_path.name}: conflicting case variants in [SourceDisksFiles]: "
                        f"{seen_lower[key_lower]!r} vs {rel!r}"
                    )
                continue
            seen_lower[key_lower] = rel
            source_files.append(rel)

    # Detect HAL Extension signature attribute declarations.
    has_hal_ext = False
    for sec_name, lines in sections.items():
        if sec_name == "signatureattributes" or sec_name.startswith("signatureattributes."):
            for line in lines:
                if "=" not in line:
                    continue
                k, v = line.split("=", 1)
                k_low = k.strip().lower()
                v_low = _unquote_inf_value(v).strip().lower()
                if k_low == "halext" and v_low in ("true", "1"):
                    has_hal_ext = True
                elif sec_name == "signatureattributes" and v_low == "signatureattributes.halext":
                    has_hal_ext = True

    return InfMetadata(
        inf_path=inf_path,
        inf_name=inf_path.name,
        catalog_file=catalog_rel,
        source_files=source_files,
        strings=strings,
        has_hal_ext_attribute=has_hal_ext,
    )


# ---------------------------------------------------------------------------
# Certificate role selection & PE inspection
# ---------------------------------------------------------------------------

def select_cert_spec(package_name: str, infs: list[InfMetadata], certs_dir: Path) -> CertSpec:
    """Select HAL extension cert for AicHal / HalExt*, OEM test cert for all other drivers."""
    pkg_low = package_name.lower()
    is_hal = pkg_low in {"aichal", "aic-hal"} or any(
        inf.has_hal_ext_attribute or inf.inf_name.lower().startswith("halext")
        for inf in infs
    )
    if is_hal:
        return CertSpec(
            role="hal_extension",
            pfx_path=certs_dir / HAL_EXTENSION_PFX,
            intermediate_path=certs_dir / INTERMEDIATE_CER,
            expected_subject=HAL_EXTENSION_SUBJECT,
        )
    return CertSpec(
        role="driver",
        pfx_path=certs_dir / DRIVER_TEST_PFX,
        intermediate_path=certs_dir / INTERMEDIATE_CER,
        expected_subject=DRIVER_TEST_SUBJECT,
    )


def is_pe_file(path: Path) -> bool:
    """Return True iff path has a valid DOS MZ header pointing to a PE\\0\\0 COFF header."""
    try:
        with path.open("rb") as fh:
            dos = fh.read(0x40)
            if len(dos) < 0x40 or dos[:2] != b"MZ":
                return False
            e_lfanew = struct.unpack_from("<I", dos, 0x3C)[0]
            if e_lfanew < 0x40:
                return False
            fh.seek(e_lfanew)
            pe_hdr = fh.read(24)
            return len(pe_hdr) == 24 and pe_hdr[:4] == b"PE\x00\x00"
    except OSError:
        return False


def pe_has_embedded_signature(path: Path) -> bool:
    """Inspect PE Optional Header Security Directory (entry #4) for an existing Authenticode table."""
    try:
        data = path.read_bytes()
    except OSError:
        return False
    if len(data) < 0x40 or data[:2] != b"MZ":
        return False
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if e_lfanew + 24 > len(data) or data[e_lfanew:e_lfanew + 4] != b"PE\x00\x00":
        return False
    opt_off = e_lfanew + 24
    if opt_off + 2 > len(data):
        return False
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic == 0x010B:  # PE32
        rva_count_off = opt_off + 92
        dd_off = opt_off + 96
    elif magic == 0x020B:  # PE32+
        rva_count_off = opt_off + 108
        dd_off = opt_off + 112
    else:
        return False
    if dd_off + 5 * 8 > len(data):
        return False
    num_rvas = struct.unpack_from("<I", data, rva_count_off)[0]
    if num_rvas <= 4:
        return False
    sec_addr, sec_size = struct.unpack_from("<II", data, dd_off + 4 * 8)
    return sec_addr != 0 and sec_size != 0


# ---------------------------------------------------------------------------
# Deterministic CDF rendering & WinPE batch script generation
# ---------------------------------------------------------------------------

def render_cdf(catalog_file: str, inf_name: str, members: list[str]) -> str:
    """Emit a deterministic Windows ARM64 SHA-256 MakeCat .cdf file."""
    entries = [inf_name, *members]
    lines = [
        "[CatalogHeader]",
        f"Name={catalog_file}",
        r"ResultDir=.\\",
        "PublicVersion=0x00000001",
        "CatalogVersion=2",
        "HashAlgorithms=SHA256",
        "EncodingType=0x00010001",
        "CATATTR1=0x10010001:OSAttr:2:10.0_ARM64",
        "",
        "[CatalogFiles]",
    ]
    # Note: ResultDir=.\ (single backslash)
    lines[2] = "ResultDir=.\\"
    for entry in entries:
        win_rel = entry.replace("/", "\\")
        tag = entry.replace("/", "_").replace("\\", "_")
        lines.append(f"<HASH>{tag}={win_rel}")
    return "\n".join(lines) + "\n"


def render_winpe_batch_script(jobs: list[CatalogJob], *, tag_name: str = STAGE_TAG_NAME) -> str:
    """Generate batch-catalog.cmd that runs makecat.exe across all packages in ONE WinPE pass.

    Zero private keys or signing tools are referenced or staged inside WinPE.
    """
    lines = [
        "@echo off",
        "rem SPDX-License-Identifier: MIT",
        "rem Single-pass WinPE MakeCat batch runner (no private keys in VM).",
        "setlocal EnableExtensions EnableDelayedExpansion",
        "",
        'set "MEDIA=%~1"',
        'if "%MEDIA%"=="" exit /b 20',
        f'if not exist "%MEDIA%{tag_name}" exit /b 21',
        'if not exist "%MEDIA%makecat\\makecat.exe" exit /b 25',
        'if not exist "%MEDIA%results" mkdir "%MEDIA%results"',
        'set "STATUS_FILE=%MEDIA%results\\per-package.status"',
        'type nul > "%STATUS_FILE%"',
        'set "AGGREGATE_RC=0"',
        "",
    ]
    for idx, job in enumerate(jobs):
        cat_stem = Path(job.catalog_name).stem
        log_name = f"{idx:03d}_{job.package_name}__{cat_stem}.log"
        lines.extend([
            f'rem --- Package: {job.package_name} ({job.catalog_name}) ---',
            f'set "PKG_DIR=%MEDIA%packages\\{job.package_name}"',
            f'set "PKG_LOG=%MEDIA%results\\{log_name}"',
            'set "PKG_RC=0"',
            'if not exist "!PKG_DIR!\\' + job.cdf_name + '" (',
            '    set "PKG_RC=24"',
            ') else (',
            '    pushd "!PKG_DIR!"',
            f'    "%MEDIA%makecat\\makecat.exe" -v "{job.cdf_name}" >"!PKG_LOG!" 2>&1',
            '    set "PKG_RC=!ERRORLEVEL!"',
            '    popd',
            '    if "!PKG_RC!"=="0" (',
            f'        if not exist "!PKG_DIR!\\{job.catalog_name}" (',
            '            set "PKG_RC=29"',
            '        ) else (',
            f'            for %%F in ("!PKG_DIR!\\{job.catalog_name}") do if %%~zF LEQ 0 set "PKG_RC=30"',
            '        )',
            '    )',
            ')',
            f'echo {job.package_name}^|{job.catalog_name}^|!PKG_RC!>>"%STATUS_FILE%"',
            'if not "!PKG_RC!"=="0" set "AGGREGATE_RC=1"',
            "",
        ])
    lines.extend([
        "rem --- Post-verify all generated catalogs remain present and non-empty ---",
        'set "POST_VERIFY_FILE=%MEDIA%results\\post-verify.status"',
        'type nul > "%POST_VERIFY_FILE%"',
        "",
    ])
    for job in jobs:
        cat_rel = f"%MEDIA%packages\\{job.package_name}\\{job.catalog_name}"
        lines.extend([
            'set "PV_RC=0"',
            f'if not exist "{cat_rel}" (',
            '    set "PV_RC=31"',
            ') else (',
            f'    for %%F in ("{cat_rel}") do if %%~zF LEQ 0 set "PV_RC=32"',
            ')',
            f'echo {job.package_name}^|{job.catalog_name}^|!PV_RC!>>"%POST_VERIFY_FILE%"',
            'if not "!PV_RC!"=="0" set "AGGREGATE_RC=1"',
        ])
    lines.extend(["", "exit /b !AGGREGATE_RC!"])
    return "\r\n".join(lines) + "\r\n"


def render_winpe_startnet_script(*, tag_name: str = STAGE_TAG_NAME) -> str:
    """Generate ntasi-batch-catalog.cmd injected into WinPE boot.wim System32."""
    lines = [
        "@echo off",
        "rem SPDX-License-Identifier: MIT",
        "setlocal EnableExtensions EnableDelayedExpansion",
        "",
        "wpeinit",
        "set MEDIA=",
        "set MOUNTED_M=0",
        "for /L %%N in (1,1,15) do if not defined MEDIA (",
        "    for %%D in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do if not defined MEDIA (",
        f'        if exist "%%D:\\{tag_name}" set "MEDIA=%%D:\\"',
        "    )",
        '    if not defined MEDIA for /f "tokens=1" %%V in (\'mountvol ^| find "\\\\?\\Volume{"\') do if not defined MEDIA call :tryvol %%V',
        "    if not defined MEDIA ping -n 2 127.0.0.1 >nul",
        ")",
        "if not defined MEDIA (",
        "    echo 20>X:\\ntasi-batch-catalog.result",
        "    wpeutil shutdown",
        "    exit /b 20",
        ")",
        "",
        'if not exist "!MEDIA!results" mkdir "!MEDIA!results"',
        'call "!MEDIA!batch-catalog.cmd" "!MEDIA!"',
        'set "RESULT=!ERRORLEVEL!"',
        'echo !RESULT!>"!MEDIA!results\\catalog-winpe.result"',
        'if "!MOUNTED_M!"=="1" mountvol M: /D >nul 2>&1',
        "wpeutil shutdown",
        "exit /b !RESULT!",
        "",
        ":tryvol",
        "mountvol M: %1 >nul 2>&1",
        f'if not exist "M:\\{tag_name}" (',
        "    mountvol M: /D >nul 2>&1",
        "    exit /b 0",
        ")",
        'set "MEDIA=M:\\"',
        'set "MOUNTED_M=1"',
        "exit /b 0",
    ]
    return "\r\n".join(lines) + "\r\n"


def render_winpe_winpeshl_ini() -> str:
    lines = [
        "[LaunchApps]",
        "%SYSTEMROOT%\\System32\\cmd.exe, /c %SYSTEMROOT%\\System32\\ntasi-batch-catalog.cmd",
    ]
    return "\r\n".join(lines) + "\r\n"


def assert_no_private_keys(root: Path) -> None:
    """Fail closed if any private-key file exists anywhere under root."""
    if not root.exists():
        return
    leaked: list[str] = []
    for path in sorted(root.rglob("*")):
        if path.is_file() and path.suffix.lower() in PRIVATE_KEY_SUFFIXES:
            leaked.append(str(path.relative_to(root)))
    if leaked:
        raise BatchSignError(
            f"security violation: private-key file(s) found under {root}: {', '.join(leaked)}"
        )


def parse_winpe_results(results_dir: Path, expected_jobs: list[CatalogJob]) -> dict[str, Any]:
    """Validate WinPE catalog-winpe.result and per-package.status; fail closed on any error."""
    agg_path = results_dir / "catalog-winpe.result"
    if not agg_path.is_file():
        raise BatchSignError(f"WinPE did not write aggregate result file: {agg_path}")
    agg_text = agg_path.read_text(encoding="utf-8", errors="replace").strip()
    try:
        aggregate_rc = int(agg_text)
    except ValueError as err:
        raise BatchSignError(f"malformed WinPE aggregate result: {agg_text!r}") from err

    status_path = results_dir / "per-package.status"
    entries: dict[tuple[str, str], int] = {}
    if status_path.is_file():
        for raw_line in status_path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw_line.strip()
            if not line:
                continue
            parts = line.split("|")
            if len(parts) != 3:
                raise BatchSignError(f"malformed per-package.status line: {line!r}")
            pkg, cat, rc_s = parts
            try:
                rc = int(rc_s.strip())
            except ValueError as err:
                raise BatchSignError(f"non-integer return code in per-package.status: {line!r}") from err
            entries[(pkg, cat)] = rc

    post_verify_path = results_dir / "post-verify.status"
    post_verify: dict[tuple[str, str], int] = {}
    if post_verify_path.is_file():
        for raw_line in post_verify_path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw_line.strip()
            if not line:
                continue
            parts = line.split("|")
            if len(parts) != 3:
                raise BatchSignError(f"malformed post-verify.status line: {line!r}")
            pkg, cat, rc_s = parts
            try:
                rc = int(rc_s.strip())
            except ValueError as err:
                raise BatchSignError(f"non-integer return code in post-verify.status: {line!r}") from err
            post_verify[(pkg, cat)] = rc

    failures: list[str] = []
    for idx, job in enumerate(expected_jobs):
        key = (job.package_name, job.catalog_name)
        cat_stem = Path(job.catalog_name).stem
        log_path = results_dir / f"{idx:03d}_{job.package_name}__{cat_stem}.log"
        tail = ""
        if log_path.is_file():
            log_lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
            tail = " | " + " ; ".join(log_lines[-10:]) if log_lines else ""
        if key not in entries:
            failures.append(f"{job.package_name}/{job.catalog_name}: missing status entry{tail}")
            continue
        rc = entries[key]
        if rc != 0:
            failures.append(f"{job.package_name}/{job.catalog_name}: makecat exit {rc}{tail}")
            continue
        pv_rc = post_verify.get(key, 0)
        if pv_rc != 0:
            failures.append(
                f"{job.package_name}/{job.catalog_name}: post-verify failed (rc={pv_rc}; "
                f"catalog vanished or empty before WinPE shutdown){tail}"
            )

    if aggregate_rc != 0 or failures:
        detail = "\n  ".join(failures) if failures else f"aggregate exit code {aggregate_rc}"
        raise BatchSignError(
            f"WinPE batch catalog generation failed (aggregate_rc={aggregate_rc}):\n  {detail}"
        )

    return {
        "aggregate_rc": aggregate_rc,
        "entries": [
            {"package": pkg, "catalog": cat, "rc": rc}
            for (pkg, cat), rc in entries.items()
        ],
    }


# ---------------------------------------------------------------------------
# Discovery, member resolution, and SKU profile integration
# ---------------------------------------------------------------------------

def _load_repo_driver_maps() -> tuple[dict[str, str], dict[str, str]]:
    driver_cli = REPO_ROOT / "tools" / "driver"
    if not driver_cli.is_file():
        return {}, {}
    try:
        loader = importlib.machinery.SourceFileLoader("_aurora_driver_cli_meta", str(driver_cli))
        spec = importlib.util.spec_from_loader(loader.name, loader)
        if spec is None or spec.loader is None:
            return {}, {}
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return dict(getattr(mod, "DRIVERS", {})), dict(getattr(mod, "HOST_BUILD", {}))
    except Exception:
        return {}, {}


def _load_sku_profiles_module():
    module_path = SCRIPT_DIR / "sku_profiles.py"
    if not module_path.is_file():
        raise BatchSignError(f"missing SKU profile module: {module_path}")
    spec = importlib.util.spec_from_file_location("_aurora_sku_profiles_batch", module_path)
    if spec is None or spec.loader is None:
        raise BatchSignError(f"unable to load SKU profile module: {module_path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _camel_to_kebab(name: str) -> str:
    return re.sub(r"(?<!^)(?=[A-Z0-9])", "-", name).lower()


def _list_direct_infs(directory: Path) -> list[Path]:
    if not directory.is_dir():
        return []
    return sorted(
        p for p in directory.iterdir()
        if p.is_file() and p.suffix.lower() == ".inf" and not p.name.startswith(".")
    )


def _is_pe_only_driver(canonical_name: str) -> bool:
    """Return True iff `drivers/<canonical_name>` intentionally builds PE-only (no .inf/.inx)."""
    src_dir = REPO_ROOT / "drivers" / canonical_name
    if not src_dir.is_dir() or not (src_dir / "build-macos.sh").is_file():
        return False
    return not any(
        p.is_file() and p.suffix.lower() in (".inf", ".inx")
        for p in src_dir.rglob("*")
    )


def _has_direct_sys(directory: Path, canonical_name: str) -> bool:
    if not directory.is_dir():
        return False
    target = f"{canonical_name}.sys".lower()
    return any(
        p.is_file() and p.name.lower() == target and not p.name.startswith(".")
        for p in directory.iterdir()
    )


def _match_pe_only_dir(directory: Path, drivers_map: dict[str, str]) -> str | None:
    """Match a directory name to a known repo PE-only driver containing <Canonical>.sys."""
    if not directory.is_dir():
        return None
    dir_low = directory.name.lower()
    dir_compact = dir_low.replace("-", "").replace("_", "")

    candidates: list[str] = []
    if dir_low in drivers_map:
        candidates.append(drivers_map[dir_low])
    for drv, canonical in drivers_map.items():
        if canonical in candidates:
            continue
        if (
            dir_low in (canonical.lower(), _camel_to_kebab(canonical), f"apple-{drv}")
            or dir_compact == canonical.lower()
        ):
            candidates.append(canonical)

    for canonical in candidates:
        if _is_pe_only_driver(canonical) and _has_direct_sys(directory, canonical):
            return canonical
    return None


def _derive_package_name(
    pkg_dir: Path,
    infs: list[InfMetadata],
    drivers_map: dict[str, str],
    explicit_name: str | None = None,
) -> str:
    if explicit_name:
        return explicit_name
    dir_name = pkg_dir.name
    dir_low = dir_name.lower()
    if dir_low in drivers_map:
        return drivers_map[dir_low]

    is_hal = any(
        inf.has_hal_ext_attribute or inf.inf_name.lower().startswith("halext")
        for inf in infs
    )
    if is_hal and dir_low in {"package", "pkg", "out", "aic-hal", "aichal", "qemu-aic2"}:
        return "AicHal"

    if len(infs) == 1:
        stem = Path(infs[0].inf_name).stem
        if dir_low in {"package", "pkg", "out"}:
            return stem
        if stem.lower() == dir_name.replace("-", "").replace("_", "").lower():
            return stem

    return dir_name


def resolve_source_member(pkg_dir: Path, canonical_rel: str) -> Path:
    """Resolve an INF [SourceDisksFiles] relative path case-insensitively; fail closed if missing/ambiguous."""
    parts = [p for p in canonical_rel.split("/") if p]
    cur = pkg_dir
    for part in parts:
        if not cur.is_dir():
            raise BatchSignError(
                f"{pkg_dir}: missing member {canonical_rel!r} (parent {cur} is not a directory)"
            )
        entries = list(cur.iterdir())
        exact = [e for e in entries if e.name == part]
        if len(exact) == 1:
            cur = exact[0]
            continue
        ci_matches = [e for e in entries if e.name.lower() == part.lower()]
        if len(ci_matches) == 1:
            cur = ci_matches[0]
            continue
        if len(ci_matches) > 1:
            names = ", ".join(sorted(e.name for e in ci_matches))
            raise BatchSignError(
                f"{pkg_dir}: ambiguous case-insensitive match for {canonical_rel!r}: {names}"
            )
        raise BatchSignError(
            f"{pkg_dir}: missing [SourceDisksFiles] member {canonical_rel!r}"
        )
    if not cur.is_file():
        raise BatchSignError(
            f"{pkg_dir}: [SourceDisksFiles] member {canonical_rel!r} is not a regular file"
        )
    return cur


def _discover_dirs_under_packages_dir(root: Path) -> list[tuple[Path, str | None]]:
    if not root.is_dir():
        raise BatchSignError(f"--packages-dir does not exist: {root}")
    drivers_map, _ = _load_repo_driver_maps()
    found: list[tuple[Path, str | None]] = []

    def _walk(cur: Path) -> None:
        infs = _list_direct_infs(cur)
        if infs:
            found.append((cur, None))
            return
        pe_only_name = _match_pe_only_dir(cur, drivers_map)
        if pe_only_name is not None:
            found.append((cur, pe_only_name))
            return
        for child in sorted(cur.iterdir()):
            if not child.is_dir():
                continue
            if child.name.startswith(".") or child.name in SKIP_SCAN_DIRS:
                continue
            _walk(child)

    _walk(root)
    return found


def _probe_matches_package(probe: Path, canonical: str, *, allow_pe_only: bool) -> bool:
    if _list_direct_infs(probe):
        return True
    if allow_pe_only and _has_direct_sys(probe, canonical):
        return True
    return False


def _discover_dirs_for_sku(
    sku_query: str,
    build_root: Path,
    only_csv: str | None,
) -> tuple[str, list[tuple[Path, str | None]]]:
    drivers_map, host_build = _load_repo_driver_maps()
    sku_mod = _load_sku_profiles_module()
    _, lookup = sku_mod.load_catalog(REPO_ROOT, drivers_map, host_build)
    profile = sku_mod.resolve_sku(sku_query, lookup)
    sku = profile["sku"]

    drivers = list(profile["drivers"])
    if only_csv:
        requested = [item.strip() for item in only_csv.split(",") if item.strip()]
        if not requested:
            raise BatchSignError("--only must list at least one driver")
        invalid = [d for d in requested if d not in profile["drivers"]]
        if invalid:
            raise BatchSignError(
                f"--only driver(s) not in SKU profile '{sku}': {', '.join(invalid)}"
            )
        drivers = list(dict.fromkeys(requested))

    search_bases: list[Path] = []
    profile_base = build_root / "profiles" / sku
    if profile_base.is_dir():
        search_bases.append(profile_base)
    if build_root.is_dir() and build_root not in search_bases:
        search_bases.append(build_root)
    if not search_bases:
        raise BatchSignError(
            f"--build-root does not exist for SKU '{sku}': {build_root}"
        )

    resolved: list[tuple[Path, str | None]] = []
    missing: list[str] = []

    for drv in drivers:
        canonical = profile["driver_dirs"][drv]
        packages = profile["installer_packages"][drv]
        if len(packages) > 1:
            # Accept nested profile builds or flat, already split packages.
            for folder in (parent for base in search_bases for parent in (base / drv, base)):
                if all(
                    _probe_matches_package(folder / name, name, allow_pe_only=_is_pe_only_driver(name))
                    for name in packages
                ):
                    resolved.extend((folder / name, name) for name in packages)
                    break
            else:
                missing.append(drv)
            continue

        allow_pe_only = _is_pe_only_driver(canonical)
        candidates = [canonical, drv, _camel_to_kebab(canonical)]
        if canonical.startswith("Apple"):
            apple_slug = f"apple-{drv}"
            if apple_slug not in candidates:
                candidates.append(apple_slug)
        if drv == "aic-hal":
            candidates.append("qemu-aic2/package")

        hit: Path | None = None
        for base in search_bases:
            for cand in candidates:
                probe = base / cand
                if _probe_matches_package(probe, canonical, allow_pe_only=allow_pe_only):
                    hit = probe
                    break
            if hit is not None:
                break
        if hit is not None:
            # A stale shared build directory must not silently switch a SKU
            # back to DXVK, or pair a fresh kernel with an incomplete UMD.
            if drv == "agx-wddm":
                check = subprocess.run(
                    [sys.executable, str(REPO_ROOT / "drivers/AppleAgxWddm/render_inf.py"),
                     os.environ.get("AGX_WDDM_D3D11_BACKEND", "native"), "--check", str(hit)],
                    capture_output=True, text=True,
                )
                if check.returncode:
                    raise BatchSignError(f"{sku} AGX package {hit}: {check.stderr.strip()}")
            resolved.append((hit, canonical))
        else:
            missing.append(f"{drv} (expected {canonical})")

    if missing:
        raise BatchSignError(
            f"SKU '{sku}' is missing built driver package(s) under {build_root}: "
            + ", ".join(missing)
        )
    return sku, resolved


def build_package_plans(
    package_inputs: list[tuple[Path, str | None]],
    certs_dir: Path,
) -> list[PackagePlan]:
    if not package_inputs:
        raise BatchSignError("no driver package directories were discovered")

    drivers_map, _ = _load_repo_driver_maps()
    plans: list[PackagePlan] = []
    seen_names: dict[str, Path] = {}
    seen_dirs: set[Path] = set()

    for raw_dir, explicit_name in package_inputs:
        pkg_dir = raw_dir.resolve()
        if pkg_dir in seen_dirs:
            continue
        seen_dirs.add(pkg_dir)

        inf_paths = _list_direct_infs(pkg_dir)
        if not inf_paths:
            pe_only_name: str | None = None
            if explicit_name and _is_pe_only_driver(explicit_name):
                pe_only_name = explicit_name
            elif explicit_name is None:
                pe_only_name = _match_pe_only_dir(pkg_dir, drivers_map)

            if pe_only_name is None:
                raise BatchSignError(f"driver package directory contains no .inf files: {pkg_dir}")

            pkg_key = pe_only_name.lower()
            if pkg_key in seen_names:
                raise BatchSignError(
                    f"duplicate package name {pe_only_name!r} from {seen_names[pkg_key]} and {pkg_dir}"
                )
            seen_names[pkg_key] = pkg_dir

            canonical_sys = f"{pe_only_name}.sys"
            sys_file = resolve_source_member(pkg_dir, canonical_sys)
            if not is_pe_file(sys_file):
                raise BatchSignError(
                    f"{pe_only_name}: PE-only member {sys_file.name!r} is not a valid PE image"
                )
            cert_spec = select_cert_spec(pe_only_name, [], certs_dir)
            plans.append(
                PackagePlan(
                    name=pe_only_name,
                    source_dir=pkg_dir,
                    cert_spec=cert_spec,
                    infs=[],
                    members={
                        canonical_sys.lower(): ResolvedMember(
                            canonical_rel=canonical_sys,
                            source_path=sys_file,
                            is_pe=True,
                        )
                    },
                    catalog_jobs=[],
                )
            )
            continue

        infs = [parse_inf(p) for p in inf_paths]
        pkg_name = _derive_package_name(pkg_dir, infs, drivers_map, explicit_name=explicit_name)
        pkg_key = pkg_name.lower()
        if pkg_key in seen_names:
            raise BatchSignError(
                f"duplicate package name {pkg_name!r} from {seen_names[pkg_key]} and {pkg_dir}"
            )
        seen_names[pkg_key] = pkg_dir

        cert_spec = select_cert_spec(pkg_name, infs, certs_dir)

        members: dict[str, ResolvedMember] = {}
        catalog_jobs: list[CatalogJob] = []
        seen_cats: set[str] = set()

        for inf in infs:
            cat_low = inf.catalog_file.lower()
            if cat_low in seen_cats:
                raise BatchSignError(
                    f"{pkg_name}: multiple INFs declare the same CatalogFile {inf.catalog_file!r}"
                )
            seen_cats.add(cat_low)

            for rel in inf.source_files:
                src_file = resolve_source_member(pkg_dir, rel)
                rel_key = rel.lower()
                if rel_key not in members:
                    members[rel_key] = ResolvedMember(
                        canonical_rel=rel,
                        source_path=src_file,
                        is_pe=is_pe_file(src_file),
                    )
                elif members[rel_key].canonical_rel != rel:
                    raise BatchSignError(
                        f"{pkg_name}: conflicting case for member {rel!r} vs "
                        f"{members[rel_key].canonical_rel!r}"
                    )

            cdf_name = Path(inf.catalog_file).stem + ".cdf"
            catalog_jobs.append(
                CatalogJob(
                    package_name=pkg_name,
                    inf_name=inf.inf_name,
                    cdf_name=cdf_name,
                    catalog_name=inf.catalog_file,
                    members=list(inf.source_files),
                )
            )

        plans.append(
            PackagePlan(
                name=pkg_name,
                source_dir=pkg_dir,
                cert_spec=cert_spec,
                infs=infs,
                members=members,
                catalog_jobs=catalog_jobs,
            )
        )

    plans.sort(key=lambda p: p.name.lower())
    return plans


# ---------------------------------------------------------------------------
# Toolchain auto-discovery
# ---------------------------------------------------------------------------

def _resolve_asahi_workspace(env: dict[str, str]) -> Path | None:
    ws = env.get("AURORA_ASAHI_WORKSPACE")
    if ws:
        return Path(ws).expanduser()
    return None


def resolve_certs_dir(explicit: Path | None, env: dict[str, str]) -> Path:
    if explicit is not None:
        return explicit.expanduser().resolve()
    for var in ("WDK_CERT_DIR", "CERTS_ROOT"):
        if env.get(var):
            return Path(env[var]).expanduser().resolve()
    if env.get("WDK_ROOT"):
        return (Path(env["WDK_ROOT"]).expanduser() / "tools" / "certificates").resolve()
    ws = _resolve_asahi_workspace(env)
    if ws is not None:
        return (
            ws / "build" / "deps" / "wdk-arm64-26100.6584" / "package" / "c" / "tools" / "certificates"
        ).resolve()
    return Path("<unset-certs-dir>")


def resolve_makecat(explicit: Path | None, backend: str, env: dict[str, str]) -> Path | None:
    if explicit is not None:
        return explicit.expanduser().resolve()
    if env.get("MAKECAT"):
        return Path(env["MAKECAT"]).expanduser().resolve()

    sdk_roots: list[Path] = []
    if env.get("SDK_ROOT"):
        sdk_roots.append(Path(env["SDK_ROOT"]).expanduser())
    ws = _resolve_asahi_workspace(env)
    if ws is not None:
        sdk_roots.append(ws / "build" / "deps" / "windows-sdk-cpp-26100.6584" / "package" / "c")

    for sdk in sdk_roots:
        pinned = sdk / "bin" / "10.0.26100.0" / "arm64" / "makecat.exe"
        if pinned.is_file():
            return pinned.resolve()
        if (sdk / "bin").is_dir():
            matches = sorted((sdk / "bin").glob("*/arm64/makecat.exe"))
            if matches:
                return matches[-1].resolve()

    if backend == "local-makecat":
        for name in ("makecat", "makecat.exe"):
            found = shutil.which(name)
            if found:
                return Path(found).resolve()
    return None


def resolve_osslsigncode(explicit: Path | None, env: dict[str, str]) -> str | None:
    if explicit is not None:
        return str(explicit.expanduser().resolve())
    if env.get("OSSLSIGNCODE"):
        return env["OSSLSIGNCODE"]
    return shutil.which("osslsigncode")


def resolve_qemu_assets(
    args: argparse.Namespace,
    env: dict[str, str],
) -> tuple[Path, Path, Path]:
    ws = _resolve_asahi_workspace(env)

    qemu_candidates: list[Path] = []
    if args.qemu:
        qemu_candidates.append(args.qemu.expanduser())
    elif env.get("QEMU"):
        qemu_candidates.append(Path(env["QEMU"]).expanduser())
    else:
        if ws is not None:
            qemu_candidates.append(ws / "build" / "qemu-aic2" / "qemu-system-aarch64")
        which_qemu = shutil.which("qemu-system-aarch64")
        if which_qemu:
            qemu_candidates.append(Path(which_qemu))
        qemu_candidates.append(Path("/opt/homebrew/bin/qemu-system-aarch64"))

    qemu_path = next((p.resolve() for p in qemu_candidates if p.is_file()), None)
    if qemu_path is None:
        raise BatchSignError(
            "missing qemu-system-aarch64; pass --qemu or set QEMU / AURORA_ASAHI_WORKSPACE"
        )

    fw_candidates: list[Path] = []
    if args.uefi_code:
        fw_candidates.append(args.uefi_code.expanduser())
    elif env.get("UEFI_CODE"):
        fw_candidates.append(Path(env["UEFI_CODE"]).expanduser())
    else:
        if ws is not None:
            fw_candidates.append(
                ws / "build" / "vm" / "hvf-native-gic-smoke" / "firmware" / "edk2-aarch64-code.fd"
            )
        fw_candidates.append(Path("/opt/homebrew/share/qemu/edk2-aarch64-code.fd"))

    fw_path = next((p.resolve() for p in fw_candidates if p.is_file()), None)
    if fw_path is None:
        raise BatchSignError(
            "missing edk2-aarch64-code.fd UEFI firmware; pass --uefi-code or set UEFI_CODE"
        )

    iso_candidates: list[Path] = []
    if args.winpe_iso_tree:
        iso_candidates.append(args.winpe_iso_tree.expanduser())
    elif env.get("WINDOWS_SETUP_TREE"):
        iso_candidates.append(Path(env["WINDOWS_SETUP_TREE"]).expanduser())
    elif ws is not None:
        iso_candidates.append(ws / "build" / "vm" / "hvf-aic3-driver" / "iso-tree")

    iso_tree = next(
        (
            p.resolve()
            for p in iso_candidates
            if (p / "sources" / "boot.wim").is_file()
            and (p / "efi" / "boot" / "bootaa64.efi").is_file()
        ),
        None,
    )
    if iso_tree is None:
        raise BatchSignError(
            "missing WinPE iso-tree (sources/boot.wim + efi/boot/bootaa64.efi); "
            "pass --winpe-iso-tree or set WINDOWS_SETUP_TREE / AURORA_ASAHI_WORKSPACE"
        )

    return qemu_path, fw_path, iso_tree


# ---------------------------------------------------------------------------
# Host signing & verification (osslsigncode + verify-catalog-hashes.py)
# ---------------------------------------------------------------------------

def _run_checked(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None, timeout: int | None = None) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        env=env,
        text=True,
        capture_output=True,
        timeout=timeout,
    )
    if proc.returncode != 0:
        detail = (proc.stdout + proc.stderr).strip()
        raise BatchSignError(f"command failed (exit {proc.returncode}): {' '.join(cmd)}\n{detail}")
    return proc


def embed_sign_pe(
    pe_path: Path,
    cert_spec: CertSpec,
    osslsigncode_bin: str,
    *,
    description: str,
    signing_time: int | None = None,
) -> None:
    """Embed-sign a PE file on macOS host, stripping any stale prior signature first."""
    sign_input = pe_path
    stripped_tmp: Path | None = None
    signed_tmp = pe_path.with_name(f".{pe_path.name}.signed.tmp")

    try:
        if pe_has_embedded_signature(pe_path):
            stripped_tmp = pe_path.with_name(f".{pe_path.name}.unsigned.tmp")
            _run_checked([
                osslsigncode_bin,
                "remove-signature",
                "-in", str(pe_path),
                "-out", str(stripped_tmp),
            ])
            sign_input = stripped_tmp

        cmd = [
            osslsigncode_bin,
            "sign",
            "-pkcs12", str(cert_spec.pfx_path),
            "-pass", "",
            "-ac", str(cert_spec.intermediate_path),
            "-h", "sha256",
            "-n", description,
        ]
        if signing_time is not None:
            cmd.extend(["-time", str(signing_time)])
        cmd.extend(["-in", str(sign_input), "-out", str(signed_tmp)])
        _run_checked(cmd)
        os.replace(signed_tmp, pe_path)
    finally:
        for tmp in (stripped_tmp, signed_tmp):
            if tmp is not None and tmp.exists():
                tmp.unlink(missing_ok=True)


def verify_pe_signature(
    pe_path: Path,
    cert_spec: CertSpec,
    osslsigncode_bin: str,
) -> None:
    """Verify embedded Authenticode signature subject and digest match on a signed PE."""
    proc = subprocess.run(
        [osslsigncode_bin, "verify", "-in", str(pe_path)],
        text=True,
        capture_output=True,
    )
    output = proc.stdout + proc.stderr
    expected_line = f"Subject: {cert_spec.expected_subject}"
    if expected_line not in output and cert_spec.expected_subject not in output:
        raise BatchSignError(
            f"{pe_path.name}: embedded PE signer mismatch (expected {cert_spec.expected_subject!r})\n{output.strip()}"
        )
    cur = re.search(r"Current message digest\s*:\s*([0-9A-Fa-f]+)", output)
    calc = re.search(r"Calculated message digest\s*:\s*([0-9A-Fa-f]+)", output)
    if not cur or not calc or cur.group(1).upper() != calc.group(1).upper():
        raise BatchSignError(
            f"{pe_path.name}: embedded PE Authenticode digest verification failed\n{output.strip()}"
        )


def sign_catalog(
    cat_path: Path,
    cert_spec: CertSpec,
    osslsigncode_bin: str,
    *,
    description: str,
    signing_time: int | None = None,
) -> None:
    """Sign an unsigned .cat file on macOS host via osslsigncode."""
    signed_tmp = cat_path.with_name(f".{cat_path.name}.signed.tmp")
    try:
        cmd = [
            osslsigncode_bin,
            "sign",
            "-pkcs12", str(cert_spec.pfx_path),
            "-pass", "",
            "-ac", str(cert_spec.intermediate_path),
            "-h", "sha256",
            "-n", description,
        ]
        if signing_time is not None:
            cmd.extend(["-time", str(signing_time)])
        cmd.extend(["-in", str(cat_path), "-out", str(signed_tmp)])
        _run_checked(cmd)
        os.replace(signed_tmp, cat_path)
    finally:
        if signed_tmp.exists():
            signed_tmp.unlink(missing_ok=True)


def verify_signed_catalog(
    pkg_dir: Path,
    job: CatalogJob,
    cert_spec: CertSpec,
    osslsigncode_bin: str,
    verifier_path: Path,
) -> str:
    """Verify catalog signer subject and run verify-catalog-hashes.py against all members."""
    cat_path = pkg_dir / job.catalog_name
    inf_path = pkg_dir / job.inf_name
    member_paths = [pkg_dir / rel for rel in job.members]
    pe_members = [p for p in member_paths if p.is_file() and is_pe_file(p)]

    # Verify the catalog carries the expected certificate subject.
    # For PE-bearing packages check via `-catalog <cat> -in <pe>`; also check
    # `osslsigncode verify -in <cat>` so INF-only packages are subject-verified too.
    subject_verified = False
    verify_outputs: list[str] = []
    probes: list[list[str]] = [[osslsigncode_bin, "verify", "-in", str(cat_path)]]
    if pe_members:
        probes.append([osslsigncode_bin, "verify", "-catalog", str(cat_path), "-in", str(pe_members[0])])

    for probe in probes:
        proc = subprocess.run(probe, text=True, capture_output=True)
        out = proc.stdout + proc.stderr
        verify_outputs.append(out.strip())
        if cert_spec.expected_subject in out:
            subject_verified = True
            break

    if not subject_verified:
        raise BatchSignError(
            f"{job.package_name}/{job.catalog_name}: catalog signer mismatch "
            f"(expected {cert_spec.expected_subject!r})\n" + "\n---\n".join(verify_outputs)
        )

    # Run verify-catalog-hashes.py on the catalog + INF + every [SourceDisksFiles] member.
    verify_env = os.environ.copy()
    verify_env["OSSLSIGNCODE"] = osslsigncode_bin
    proc = subprocess.run(
        [
            sys.executable,
            str(verifier_path),
            str(cat_path),
            str(inf_path),
            *(str(p) for p in member_paths),
        ],
        env=verify_env,
        text=True,
        capture_output=True,
    )
    if proc.returncode != 0:
        detail = (proc.stdout + proc.stderr).strip()
        raise BatchSignError(
            f"{job.package_name}/{job.catalog_name}: verify-catalog-hashes.py failed:\n{detail}"
        )
    return proc.stdout.strip()


# ---------------------------------------------------------------------------
# Catalog generation backends (local-makecat and single-pass QEMU WinPE)
# ---------------------------------------------------------------------------

def _run_local_makecat_backend(
    packages_root: Path,
    all_jobs: list[CatalogJob],
    makecat_bin: Path,
    jobs_count: int,
    timeout: int,
) -> None:
    def _one(job: CatalogJob) -> None:
        pkg_dir = packages_root / job.package_name
        cat_path = pkg_dir / job.catalog_name
        cat_path.unlink(missing_ok=True)
        try:
            proc = subprocess.run(
                [str(makecat_bin), "-v", job.cdf_name],
                cwd=str(pkg_dir),
                text=True,
                capture_output=True,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired as err:
            raise BatchSignError(
                f"{job.package_name}/{job.catalog_name}: local makecat timed out after {timeout}s"
            ) from err
        if proc.returncode != 0:
            detail = (proc.stdout + proc.stderr).strip()
            raise BatchSignError(
                f"{job.package_name}/{job.catalog_name}: local makecat failed (exit {proc.returncode}):\n{detail}"
            )
        if not cat_path.is_file() or cat_path.stat().st_size == 0:
            raise BatchSignError(
                f"{job.package_name}/{job.catalog_name}: makecat succeeded but did not create {job.catalog_name}"
            )

    with ThreadPoolExecutor(max_workers=jobs_count) as pool:
        futs = [pool.submit(_one, job) for job in all_jobs]
        for fut in as_completed(futs):
            fut.result()


def _attach_dmg(dmg_path: Path) -> tuple[str, Path]:
    proc = _run_checked(["hdiutil", "attach", "-nobrowse", str(dmg_path)])
    lines = [line for line in proc.stdout.splitlines() if line.strip()]
    if not lines:
        raise BatchSignError(f"hdiutil attach returned empty output for {dmg_path}")
    device = lines[0].split()[0]
    mount_point: Path | None = None
    for line in lines:
        cols = line.split("\t")
        if len(cols) >= 3 and cols[-1].startswith("/Volumes/"):
            mount_point = Path(cols[-1].strip())
    if not device or mount_point is None or not mount_point.is_dir():
        raise BatchSignError(f"failed to parse hdiutil attach mount point for {dmg_path}:\n{proc.stdout}")
    return device, mount_point


def _detach_dmg(device: str | None) -> None:
    if not device:
        return
    res = subprocess.run(["hdiutil", "detach", device, "-force"], capture_output=True, text=True)
    if res.returncode != 0 and shutil.which("diskutil"):
        subprocess.run(["diskutil", "eject", device], capture_output=True, text=True)


def _dir_size_mb(root: Path) -> int:
    total = 0
    for p in root.rglob("*"):
        if p.is_file():
            total += p.stat().st_size
    return (total + (1024 * 1024 - 1)) // (1024 * 1024)


def compute_stage_image_mb_from_sizes(file_sizes: list[int], *, job_count: int) -> int:
    """Compute FAT32 stage image size in MiB with cluster-slack and metadata headroom.

    Enforces a >= 264 MiB floor so macOS `hdiutil create -fs "MS-DOS FAT32"`
    selects 4 KiB clusters (avoiding 512-byte FAT32 clusters and FAT16 fallback).
    """
    slack = FAT32_CLUSTER_SLACK_BYTES
    allocated_bytes = 0
    for size in file_sizes:
        units = max(1, (max(0, size) + slack - 1) // slack)
        allocated_bytes += units * slack
    payload_mb = (allocated_bytes + (1024 * 1024 - 1)) // (1024 * 1024)
    overhead_mb = max(128, (payload_mb + 3) // 4 + max(0, job_count) * 4)
    return max(MIN_FAT32_STAGE_MB, payload_mb + overhead_mb)


def compute_stage_image_mb(stage_dir: Path, *, job_count: int) -> int:
    sizes = [p.stat().st_size for p in stage_dir.rglob("*") if p.is_file()]
    return compute_stage_image_mb_from_sizes(sizes, job_count=job_count)


def build_stage_dmg_create_command(stage_dmg: Path, stage_mb: int) -> list[str]:
    """Build hdiutil create command explicitly formatting MS-DOS FAT32."""
    return [
        "hdiutil", "create",
        "-size", f"{stage_mb}m",
        "-fs", "MS-DOS FAT32",
        "-volname", "NTASI_BCAT",
        "-layout", "MBRSPUD",
        "-ov", str(stage_dmg),
    ]


def build_qemu_winpe_command(
    *,
    qemu_lock: Path,
    qemu_bin: Path,
    firmware_args: list[str],
    stage_dmg: Path,
    winpe_boot_dmg: Path,
    serial_log: Path,
) -> list[str]:
    """Build the QEMU WinPE catalog command.

    Attaches the FAT32 stage image via usb-storage + cache=writeback (matching
    tools/internal/driver/make-*-catalog-qemu.sh) instead of -device nvme +
    cache=unsafe, which dropped FAT directory cluster writes under Windows 11
    ARM64 stornvme.sys + HVF during multi-package batches.
    """
    return [
        "lockf", str(qemu_lock),
        str(qemu_bin),
        "-M", "virt",
        "-accel", "hvf",
        "-cpu", "host",
        "-smp", "4",
        "-m", "4G",
        *firmware_args,
        "-device", "ramfb",
        "-device", "qemu-xhci,id=xhci",
        "-drive", f"if=none,id=stage,format=raw,file={stage_dmg.resolve()},cache=writeback",
        "-device", "usb-storage,drive=stage,removable=on",
        "-drive", f"if=none,id=setup,format=raw,file={winpe_boot_dmg.resolve()},readonly=on",
        "-device", "usb-storage,drive=setup,removable=on,bootindex=1",
        "-nic", "none",
        "-serial", f"file:{serial_log}",
        "-display", "none",
        "-no-reboot",
    ]


def format_winpe_missing_catalog_diagnostics(
    *,
    mount_point: Path,
    job_index: int,
    job: CatalogJob,
    serial_log: Path | None = None,
) -> str:
    """Format actionable diagnostics when WinPE exited 0 but a .cat is missing/empty."""
    parts = [
        f"WinPE reported success but did not create non-empty {job.package_name}/{job.catalog_name}"
    ]
    results_dir = mount_point / "results"
    cat_stem = Path(job.catalog_name).stem
    job_log = results_dir / f"{job_index:03d}_{job.package_name}__{cat_stem}.log"
    if job_log.is_file():
        lines = job_log.read_text(encoding="utf-8", errors="replace").splitlines()
        excerpt = "\n".join(f"    {line}" for line in lines[-40:])
        parts.append(f"  makecat log ({job_log.name}):\n{excerpt}")
    else:
        parts.append(f"  makecat log ({job_log.name}): <missing>")

    for status_name in ("per-package.status", "post-verify.status"):
        sp = results_dir / status_name
        if sp.is_file():
            content = "\n".join(
                f"    {line}"
                for line in sp.read_text(encoding="utf-8", errors="replace").splitlines()
            )
            parts.append(f"  {status_name}:\n{content}")

    pkg_dir = mount_point / "packages" / job.package_name
    if pkg_dir.is_dir():
        listing = sorted(
            f"{p.name} ({p.stat().st_size} bytes)"
            for p in pkg_dir.iterdir()
            if p.is_file()
        )
        parts.append(f"  files in packages/{job.package_name}: {', '.join(listing) or '<empty>'}")
    else:
        parts.append(f"  packages/{job.package_name}: <directory missing>")

    if serial_log is not None and serial_log.is_file():
        ser_lines = serial_log.read_text(encoding="utf-8", errors="replace").splitlines()[-40:]
        if ser_lines:
            parts.append("  serial.log tail:\n" + "\n".join(f"    {line}" for line in ser_lines))

    return "\n".join(parts)


def _run_qemu_winpe_backend(
    packages_root: Path,
    all_jobs: list[CatalogJob],
    makecat_exe: Path,
    qemu_bin: Path,
    uefi_code: Path,
    winpe_iso_tree: Path,
    qemu_lock: Path,
    timeout: int,
) -> dict[str, Any]:
    for required_tool in ("wimlib-imagex", "hdiutil", "lockf"):
        if not shutil.which(required_tool):
            raise BatchSignError(f"missing required host command for qemu backend: {required_tool}")

    with tempfile.TemporaryDirectory(prefix="aurora-batch-catalog-qemu.") as tmp:
        work = Path(tmp)
        vm_stage = work / "stage"
        vm_packages = vm_stage / "packages"
        vm_makecat = vm_stage / "makecat"
        vm_results = vm_stage / "results"
        vm_makecat.mkdir(parents=True)
        vm_results.mkdir(parents=True)

        # Copy ONLY signed packages (.inf, signed PEs, data files, .cdf) + makecat.exe.
        shutil.copytree(packages_root, vm_packages)
        shutil.copy2(makecat_exe, vm_makecat / "makecat.exe")
        (vm_stage / "batch-catalog.cmd").write_bytes(
            render_winpe_batch_script(all_jobs, tag_name=STAGE_TAG_NAME).encode("ascii")
        )
        (vm_stage / STAGE_TAG_NAME).write_text(
            f"Aurora Silicon batch catalog WinPE stage ({len(all_jobs)} catalog(s))\n",
            encoding="ascii",
        )

        # Security invariant: zero private keys may EVER exist in the VM stage!
        assert_no_private_keys(vm_stage)

        stage_dmg = work / "batch-stage.dmg"
        stage_mb = compute_stage_image_mb(vm_stage, job_count=len(all_jobs))
        _run_checked(build_stage_dmg_create_command(stage_dmg, stage_mb))

        device: str | None = None
        try:
            device, mount_point = _attach_dmg(stage_dmg)
            cp_env = os.environ.copy()
            cp_env["COPYFILE_DISABLE"] = "1"
            _run_checked(["cp", "-R", f"{vm_stage}/.", f"{mount_point}/"], env=cp_env)
            if Path("/usr/sbin/dot_clean").is_file():
                subprocess.run(["/usr/sbin/dot_clean", "-m", str(mount_point)], capture_output=True)
            assert_no_private_keys(mount_point)
            subprocess.run(["sync"], check=False)
        finally:
            _detach_dmg(device)
            device = None

        # Clone WinPE setup tree, inject startnet + winpeshl.ini into boot.wim index 2,
        # and build a FAT32 UEFI boot image so EDK2 boots \efi\boot\bootaa64.efi natively
        # without ISO9660/UDF El Torito limitations.
        setup_copy = work / "setup"
        cp_clone = subprocess.run(["cp", "-cR", str(winpe_iso_tree), str(setup_copy)], capture_output=True, text=True)
        if cp_clone.returncode != 0:
            if setup_copy.exists():
                shutil.rmtree(setup_copy)
            shutil.copytree(winpe_iso_tree, setup_copy)
        _run_checked(["chmod", "-R", "u+w", str(setup_copy)])
        install_wim = setup_copy / "sources" / "install.wim"
        if install_wim.exists():
            install_wim.unlink()

        startnet_path = work / "ntasi-batch-catalog.cmd"
        winpeshl_path = work / "winpeshl.ini"
        startnet_path.write_bytes(render_winpe_startnet_script(tag_name=STAGE_TAG_NAME).encode("ascii"))
        winpeshl_path.write_bytes(render_winpe_winpeshl_ini().encode("ascii"))

        wim_commands = (
            f"add '{startnet_path}' '\\Windows\\System32\\ntasi-batch-catalog.cmd'\n"
            f"add '{winpeshl_path}' '\\Windows\\System32\\winpeshl.ini'\n"
        )
        wim_proc = subprocess.run(
            ["wimlib-imagex", "update", str(setup_copy / "sources" / "boot.wim"), "2", "--check"],
            input=wim_commands,
            text=True,
            capture_output=True,
        )
        if wim_proc.returncode != 0:
            raise BatchSignError(
                f"wimlib-imagex update failed (exit {wim_proc.returncode}):\n"
                f"{(wim_proc.stdout + wim_proc.stderr).strip()}"
            )

        winpe_boot_dmg = work / "batch-catalog-winpe.dmg"
        boot_mb = max(768, _dir_size_mb(setup_copy) + 96)
        _run_checked([
            "hdiutil", "create",
            "-size", f"{boot_mb}m",
            "-fs", "MS-DOS",
            "-volname", "WINPEBOOT",
            "-layout", "NONE",
            "-ov", str(winpe_boot_dmg),
        ])
        try:
            device, mount_point = _attach_dmg(winpe_boot_dmg)
            cp_env = os.environ.copy()
            cp_env["COPYFILE_DISABLE"] = "1"
            _run_checked(["cp", "-R", f"{setup_copy}/.", f"{mount_point}/"], env=cp_env)
            if Path("/usr/sbin/dot_clean").is_file():
                subprocess.run(["/usr/sbin/dot_clean", "-m", str(mount_point)], capture_output=True)
            subprocess.run(["sync"], check=False)
        finally:
            _detach_dmg(device)
            device = None

        firmware_args: list[str]
        vars_template = uefi_code.with_name("edk2-arm-vars.fd")
        if vars_template.is_file():
            vars_copy = work / "edk2-vars.fd"
            shutil.copy2(vars_template, vars_copy)
            vars_copy.chmod(vars_copy.stat().st_mode | 0o200)
            firmware_args = [
                "-drive", f"if=pflash,format=raw,readonly=on,file={uefi_code}",
                "-drive", f"if=pflash,format=raw,file={vars_copy}",
            ]
        else:
            firmware_args = ["-bios", str(uefi_code)]

        serial_log = work / "serial.log"
        qemu_cmd = build_qemu_winpe_command(
            qemu_lock=qemu_lock,
            qemu_bin=qemu_bin,
            firmware_args=firmware_args,
            stage_dmg=stage_dmg,
            winpe_boot_dmg=winpe_boot_dmg,
            serial_log=serial_log,
        )

        t0 = time.monotonic()
        proc = subprocess.Popen(
            qemu_cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            stdout, stderr = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            serial_tail = ""
            if serial_log.is_file():
                serial_tail = "\n" + "\n".join(
                    serial_log.read_text(encoding="utf-8", errors="replace").splitlines()[-40:]
                )
            raise BatchSignError(
                f"QEMU WinPE batch catalog pass timed out after {timeout}s{serial_tail}"
            ) from None
        qemu_elapsed = round(time.monotonic() - t0, 3)

        if proc.returncode != 0:
            serial_tail = ""
            if serial_log.is_file():
                serial_tail = "\n" + "\n".join(
                    serial_log.read_text(encoding="utf-8", errors="replace").splitlines()[-40:]
                )
            raise BatchSignError(
                f"QEMU WinPE exited with status {proc.returncode}:\n{(stdout + stderr).strip()}{serial_tail}"
            )

        # Harvest unsigned .cat files and WinPE status back to host packages_root.
        try:
            device, mount_point = _attach_dmg(stage_dmg)
            winpe_status = parse_winpe_results(mount_point / "results", all_jobs)
            for idx, job in enumerate(all_jobs):
                src_cat = mount_point / "packages" / job.package_name / job.catalog_name
                if not src_cat.is_file() or src_cat.stat().st_size == 0:
                    raise BatchSignError(
                        format_winpe_missing_catalog_diagnostics(
                            mount_point=mount_point,
                            job_index=idx,
                            job=job,
                            serial_log=serial_log,
                        )
                    )
                shutil.copy2(src_cat, packages_root / job.package_name / job.catalog_name)
        finally:
            _detach_dmg(device)
            device = None

        winpe_status["qemu_seconds"] = qemu_elapsed
        return winpe_status


# ---------------------------------------------------------------------------
# End-to-end pipeline orchestration & manifest generation
# ---------------------------------------------------------------------------

def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _write_sha256sums(root: Path) -> Path:
    sums_path = root / "SHA256SUMS.txt"
    lines: list[str] = []
    files = sorted(
        (p for p in root.rglob("*") if p.is_file() and p != sums_path),
        key=lambda p: str(p.relative_to(root)),
    )
    for p in files:
        rel = "./" + p.relative_to(root).as_posix()
        lines.append(f"{_sha256_file(p)}  {rel}")
    sums_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return sums_path


def _plan_to_dict(plan: PackagePlan) -> dict[str, Any]:
    return {
        "name": plan.name,
        "source_dir": str(plan.source_dir),
        "pe_only": not plan.infs,
        "cert_role": plan.cert_spec.role,
        "pfx": plan.cert_spec.pfx_path.name,
        "intermediate": plan.cert_spec.intermediate_path.name,
        "expected_subject": plan.cert_spec.expected_subject,
        "pe_files": sorted(m.canonical_rel for m in plan.members.values() if m.is_pe),
        "data_files": sorted(m.canonical_rel for m in plan.members.values() if not m.is_pe),
        "catalogs": [
            {
                "inf": job.inf_name,
                "cdf": job.cdf_name,
                "catalog": job.catalog_name,
                "members": job.members,
            }
            for job in plan.catalog_jobs
        ],
    }


def _publish_output_tree(staged_out: Path, output_dir: Path, *, overwrite: bool) -> None:
    if output_dir.exists():
        if any(output_dir.iterdir()):
            if not overwrite:
                raise BatchSignError(
                    f"output directory is non-empty: {output_dir} (pass --overwrite to replace)"
                )
            for child in list(output_dir.iterdir()):
                if child.is_dir() and not child.is_symlink():
                    shutil.rmtree(child)
                else:
                    child.unlink()
    else:
        output_dir.mkdir(parents=True, exist_ok=True)

    for child in sorted(staged_out.iterdir()):
        dst = output_dir / child.name
        if child.is_dir():
            shutil.copytree(child, dst)
        else:
            shutil.copy2(child, dst)


def run_pipeline(args: argparse.Namespace) -> dict[str, Any]:
    env = os.environ.copy()
    wall_start = time.monotonic()

    if args.jobs < 1:
        raise BatchSignError(f"--jobs must be >= 1 (got {args.jobs})")
    if args.timeout < 1:
        raise BatchSignError(f"--timeout must be >= 1 (got {args.timeout})")

    certs_dir = resolve_certs_dir(args.certs_dir, env)
    raw_inputs: list[tuple[Path, str | None]] = []
    resolved_sku: str | None = None

    if args.sku:
        build_root = (
            args.build_root.expanduser().resolve()
            if args.build_root
            else (REPO_ROOT / "build").resolve()
        )
        resolved_sku, sku_dirs = _discover_dirs_for_sku(args.sku, build_root, args.only)
        raw_inputs.extend(sku_dirs)

    for pkg_dir in args.packages_dir or []:
        raw_inputs.extend(_discover_dirs_under_packages_dir(pkg_dir.expanduser().resolve()))

    for pkg in args.package or []:
        p = pkg.expanduser().resolve()
        if not p.is_dir():
            raise BatchSignError(f"--package directory does not exist: {p}")
        raw_inputs.append((p, None))

    if not raw_inputs:
        raise BatchSignError("specify at least one of --packages-dir, --package, or --sku")

    plans = build_package_plans(raw_inputs, certs_dir)
    all_jobs = [job for plan in plans for job in plan.catalog_jobs]

    if args.backend == "plan-only":
        return {
            "schema_version": 1,
            "backend": "plan-only",
            "sku": resolved_sku,
            "certs_dir": str(certs_dir),
            "package_count": len(plans),
            "catalog_count": len(all_jobs),
            "packages": [_plan_to_dict(plan) for plan in plans],
        }

    # Execution backends require --output-dir, valid certs, osslsigncode, makecat, verifier.
    if args.output_dir is None:
        raise BatchSignError(f"--output-dir is required for --backend {args.backend}")
    output_dir = args.output_dir.expanduser().resolve()
    if output_dir.exists() and any(output_dir.iterdir()) and not args.overwrite:
        raise BatchSignError(
            f"output directory is non-empty: {output_dir} (pass --overwrite to replace)"
        )

    osslsigncode_bin = resolve_osslsigncode(args.osslsigncode, env)
    if not osslsigncode_bin:
        raise BatchSignError("osslsigncode not found; install osslsigncode or pass --osslsigncode")

    verifier_path: Path | None = None
    makecat_path: Path | None = None
    qemu_assets: tuple[Path, Path, Path] | None = None

    if all_jobs:
        verifier_path = (args.verifier or DEFAULT_VERIFIER).expanduser().resolve()
        if not verifier_path.is_file():
            raise BatchSignError(f"missing catalog verifier: {verifier_path}")

        makecat_path = resolve_makecat(args.makecat, args.backend, env)
        if makecat_path is None or not makecat_path.is_file():
            raise BatchSignError(
                f"missing makecat executable for backend {args.backend!r}; pass --makecat or set SDK_ROOT / AURORA_ASAHI_WORKSPACE"
            )

        if args.backend == "qemu":
            qemu_assets = resolve_qemu_assets(args, env)

    # Validate every required certificate file upfront before doing any work.
    for plan in plans:
        if not plan.cert_spec.pfx_path.is_file():
            raise BatchSignError(f"{plan.name}: missing signing certificate {plan.cert_spec.pfx_path}")
        if not plan.cert_spec.intermediate_path.is_file():
            raise BatchSignError(
                f"{plan.name}: missing intermediate certificate {plan.cert_spec.intermediate_path}"
            )

    signing_time: int | None = args.signing_time
    if signing_time is None and env.get("SOURCE_DATE_EPOCH"):
        try:
            signing_time = int(env["SOURCE_DATE_EPOCH"])
        except ValueError as err:
            raise BatchSignError(f"invalid SOURCE_DATE_EPOCH: {env['SOURCE_DATE_EPOCH']!r}") from err

    with tempfile.TemporaryDirectory(prefix="aurora-batch-sign-out.") as tmp_out_str:
        staged_out = Path(tmp_out_str)

        # Stage clean self-contained <PackageName>/ directories (only INF + [SourceDisksFiles] + CDF).
        pe_sign_tasks: list[tuple[Path, PackagePlan]] = []
        for plan in plans:
            pkg_out = staged_out / plan.name
            pkg_out.mkdir(parents=True, exist_ok=True)
            for inf in plan.infs:
                shutil.copy2(inf.inf_path, pkg_out / inf.inf_name)
            for member in plan.members.values():
                dst = pkg_out / member.canonical_rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(member.source_path, dst)
                if member.is_pe:
                    pe_sign_tasks.append((dst, plan))
            for job in plan.catalog_jobs:
                cdf_text = render_cdf(job.catalog_name, job.inf_name, job.members)
                (pkg_out / job.cdf_name).write_text(cdf_text, encoding="ascii")

        # Step 1: Parallel PE embed-signing + embedded signature verification on macOS host.
        def _sign_and_verify_pe(task: tuple[Path, PackagePlan]) -> None:
            pe_path, plan = task
            embed_sign_pe(
                pe_path,
                plan.cert_spec,
                osslsigncode_bin,
                description=f"Aurora Silicon {plan.name}",
                signing_time=signing_time,
            )
            verify_pe_signature(pe_path, plan.cert_spec, osslsigncode_bin)

        if pe_sign_tasks:
            with ThreadPoolExecutor(max_workers=args.jobs) as pool:
                futs = [pool.submit(_sign_and_verify_pe, t) for t in pe_sign_tasks]
                for fut in as_completed(futs):
                    fut.result()

        # Verify zero private keys exist before cataloging.
        assert_no_private_keys(staged_out)

        # Step 2: Single-pass catalog generation (ONE QEMU WinPE boot or local makecat).
        backend_meta: dict[str, Any] = {}
        verify_logs: dict[tuple[str, str], str] = {}
        if all_jobs:
            assert makecat_path is not None
            assert verifier_path is not None
            if args.backend == "local-makecat":
                _run_local_makecat_backend(staged_out, all_jobs, makecat_path, args.jobs, args.timeout)
            elif args.backend == "qemu":
                assert qemu_assets is not None
                qemu_bin, uefi_code, winpe_iso_tree = qemu_assets
                qemu_lock = Path(args.qemu_lock or env.get("QEMU_CATALOG_LOCK") or DEFAULT_QEMU_LOCK)
                backend_meta["winpe"] = _run_qemu_winpe_backend(
                    staged_out,
                    all_jobs,
                    makecat_path,
                    qemu_bin,
                    uefi_code,
                    winpe_iso_tree,
                    qemu_lock,
                    args.timeout,
                )
            else:
                raise BatchSignError(f"unsupported backend: {args.backend}")

            # Step 3: Parallel host catalog signing + verify-catalog-hashes.py verification.
            plan_by_name = {p.name: p for p in plans}

            def _sign_and_verify_cat(job: CatalogJob) -> tuple[str, str, str]:
                plan = plan_by_name[job.package_name]
                pkg_dir = staged_out / job.package_name
                cat_path = pkg_dir / job.catalog_name
                sign_catalog(
                    cat_path,
                    plan.cert_spec,
                    osslsigncode_bin,
                    description=f"Aurora Silicon {job.package_name} catalog",
                    signing_time=signing_time,
                )
                verify_out = verify_signed_catalog(
                    pkg_dir,
                    job,
                    plan.cert_spec,
                    osslsigncode_bin,
                    verifier_path,
                )
                return job.package_name, job.catalog_name, verify_out

            with ThreadPoolExecutor(max_workers=args.jobs) as pool:
                futs = [pool.submit(_sign_and_verify_cat, job) for job in all_jobs]
                for fut in as_completed(futs):
                    pkg_name, cat_name, vout = fut.result()
                    verify_logs[(pkg_name, cat_name)] = vout

        # Final security invariant check before emitting manifest and publishing.
        assert_no_private_keys(staged_out)

        wall_seconds = round(time.monotonic() - wall_start, 3)
        manifest_packages: list[dict[str, Any]] = []
        for plan in plans:
            pkg_dir = staged_out / plan.name
            pkg_files = {
                p.relative_to(pkg_dir).as_posix(): _sha256_file(p)
                for p in sorted(pkg_dir.rglob("*"))
                if p.is_file()
            }
            entry = _plan_to_dict(plan)
            entry["verified"] = True
            entry["files"] = pkg_files
            if plan.catalog_jobs:
                entry["verification"] = {
                    job.catalog_name: verify_logs[(plan.name, job.catalog_name)]
                    for job in plan.catalog_jobs
                }
            else:
                entry["verification"] = {
                    m.canonical_rel: "authenticode-embedded-verified"
                    for m in sorted(plan.members.values(), key=lambda x: x.canonical_rel.lower())
                    if m.is_pe
                }
            manifest_packages.append(entry)

        manifest: dict[str, Any] = {
            "schema_version": 1,
            "backend": args.backend,
            "sku": resolved_sku,
            "jobs": args.jobs,
            "wall_seconds": wall_seconds,
            "output_dir": str(output_dir),
            "package_count": len(plans),
            "catalog_count": len(all_jobs),
            "packages": manifest_packages,
        }
        if backend_meta:
            manifest.update(backend_meta)

        (staged_out / "MANIFEST.json").write_text(
            json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
        )
        _write_sha256sums(staged_out)

        _publish_output_tree(staged_out, output_dir, overwrite=args.overwrite)
        return manifest


def build_parser() -> argparse.ArgumentParser:
    default_jobs = min(max(os.cpu_count() or 1, 1), 8)
    parser = argparse.ArgumentParser(
        prog="batch-sign-and-catalog.py",
        description=__doc__,
    )
    parser.add_argument(
        "--packages-dir",
        action="append",
        type=Path,
        help="directory to scan recursively for driver package folders containing .inf files (repeatable)",
    )
    parser.add_argument(
        "--package",
        action="append",
        type=Path,
        help="explicit driver package directory containing .inf file(s) (repeatable)",
    )
    parser.add_argument(
        "--sku",
        help="Mac SKU (e.g. j516c, j813) resolved via sku_profiles.py from --build-root",
    )
    parser.add_argument(
        "--only",
        help="comma-separated subset of drivers when --sku is set (e.g. avd,ave,aic-hal)",
    )
    parser.add_argument(
        "--build-root",
        type=Path,
        help="root directory containing built SKU driver folders (default: <repo>/build)",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        help="destination directory for clean signed <PackageName>/ folders, MANIFEST.json, and SHA256SUMS.txt",
    )
    parser.add_argument(
        "--overwrite",
        action="store_true",
        help="allow replacing an existing non-empty --output-dir",
    )
    parser.add_argument(
        "--certs-dir",
        type=Path,
        help="WDK test certificates directory (default: $WDK_ROOT/tools/certificates)",
    )
    parser.add_argument(
        "--makecat",
        type=Path,
        help="path to ARM64 makecat.exe (for qemu) or local makecat executable (for local-makecat)",
    )
    parser.add_argument(
        "--backend",
        choices=("qemu", "local-makecat", "plan-only"),
        default="qemu",
        help="catalog generation backend (default: qemu)",
    )
    parser.add_argument(
        "--jobs",
        "-j",
        type=int,
        default=default_jobs,
        help=f"parallel workers for host osslsigncode signing & verification (default: {default_jobs})",
    )
    parser.add_argument(
        "--timeout",
        type=int,
        default=300,
        help="timeout in seconds for QEMU WinPE pass or local makecat (default: 300)",
    )
    parser.add_argument("--osslsigncode", type=Path, help="override path to osslsigncode")
    parser.add_argument("--verifier", type=Path, help="override path to verify-catalog-hashes.py")
    parser.add_argument("--qemu", type=Path, help="override path to qemu-system-aarch64")
    parser.add_argument("--uefi-code", type=Path, help="override path to edk2-aarch64-code.fd")
    parser.add_argument("--winpe-iso-tree", type=Path, help="override path to WinPE iso-tree")
    parser.add_argument("--qemu-lock", help="lockfile path for serializing QEMU HVF runs")
    parser.add_argument("--signing-time", type=int, help="optional Unix epoch passed to osslsigncode -time")
    parser.add_argument("--json", action="store_true", help="emit structured JSON summary to stdout")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        result = run_pipeline(args)
    except BatchSignError as err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 1

    if args.backend == "plan-only" or args.json:
        print(json.dumps(result, indent=2))
    else:
        print(
            f"Signed and verified {result['package_count']} package(s) / "
            f"{result['catalog_count']} catalog(s) via {result['backend']} "
            f"in {result['wall_seconds']:.2f}s -> {result['output_dir']}"
        )
        for pkg in result["packages"]:
            cats = ", ".join(c["catalog"] for c in pkg["catalogs"]) or "(PE-only, no catalog)"
            print(f"  PASS  {pkg['name']:<26s} [{pkg['cert_role']:<13s}] {cats}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
