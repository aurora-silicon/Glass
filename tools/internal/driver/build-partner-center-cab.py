#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Microsoft Partner Center CAB submission packager and verifier (MSCF v1.3).

Pure Python 3 standard library implementation (macOS, Linux, and Windows with
zero external binaries required).

Features:
  - Strict pre-submission validation of ARM64 driver packages:
      * [SourceDisksFiles] completeness and canonical casing
      * Zero private keys (.pfx/.p12/.key/.pem/.jks/.pvk/.spc) or build junk
        (.pdb/.obj/.tmp/.cat/.cdf/.log/.map) inside the CAB
      * PnpLockdown = 1, valid DriverVer (MM/DD/YYYY,a.b.c.d), CatalogFile,
        and zero unstamped $VAR$ / %Token% placeholders
      * ARM64 PE32+ header & HVCI W^X hygiene (IMAGE_FILE_MACHINE_ARM64,
        NX_COMPAT, DYNAMIC_BASE, SectionAlignment >= 0x1000, zero RWX sections,
        no TERMINAL_SERVER_AWARE on native kernel drivers)
      * Rejects OEM test-signed inner PEs by default; --strip-test-sigs strips
        embedded Authenticode signatures from staged copies via osslsigncode
        when present or a pure-Python PE stripper fallback
  - Deterministic MS-CAB v1.3 writer supporting NONE and MSZIP compression,
    exact [MS-CAB] CSUMCompute checksums, and optional MakeCab .ddf export
  - --verify mode validating CFHEADER/CFFOLDER/CFFILE, every CFDATA checksum,
    full decompression/extraction, and 1:1 SHA-256 parity with
    SUBMISSION-MANIFEST.json
  - Tier-1 (Glass#284 12 critical boot/core drivers) and Tier-2 (all shipping
    drivers) resolution via tools/internal/driver/sku_profiles.py

Failure modes catalog: tools/internal/driver/FAILURE-MODES-partner-center-cab.md
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import datetime as dt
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
from typing import Any
import zipfile
import zlib


SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[2]

DEFAULT_WDK_VERSION = "10.0.26100.6584"
DEFAULT_DOS_TIMESTAMP = "2027-01-01T00:00:00Z"

# Glass#284 Tier-1 critical boot/core drivers needed to boot and use Windows 11
# ARM64 on Apple Silicon with Secure Boot ON and Test Signing OFF.
TIER1_PACKAGES: tuple[str, ...] = (
    "AppleNvme",
    "AppleMtpHid",
    "AppleCpuFreqPep",
    "AppleAgxWddm",
    "AppleCentauriBus",
    "AppleCentauriWifi",
    "AppleCentauriBluetooth",
    "AppleSmcGpio",
    "AppleSmcBattery",
    "AppleSmcSensors",
    "AppleSmcButtons",
    "AppleAopAudio",
)
TIER1_SET = frozenset(TIER1_PACKAGES)

PRIVATE_KEY_SUFFIXES = frozenset({
    ".pfx", ".p12", ".key", ".pem", ".jks", ".pvk", ".spc",
})
BUILD_JUNK_SUFFIXES = frozenset({
    ".pdb", ".obj", ".tmp", ".ilk", ".exp", ".lib", ".iobj", ".ipdb",
    ".tlog", ".log", ".map", ".cat", ".cdf",
})
FORBIDDEN_MEMBER_SUFFIXES = PRIVATE_KEY_SUFFIXES | BUILD_JUNK_SUFFIXES
PE_SUFFIXES = frozenset({".sys", ".dll", ".exe"})
SKIP_SCAN_DIRS = frozenset({"wdk-clang-include", "logs", "__pycache__", ".git", ".svn"})

# MS-CAB v1.3 constants ([MS-CAB] specification)
CAB_MAGIC = b"MSCF"
CAB_VERSION_MAJOR = 1
CAB_VERSION_MINOR = 3
CAB_FLAG_PREV_CABINET = 0x0001
CAB_FLAG_NEXT_CABINET = 0x0002
CAB_FLAG_RESERVE_PRESENT = 0x0004
TCOMP_MASK_TYPE = 0x000F
TCOMP_TYPE_NONE = 0x0000
TCOMP_TYPE_MSZIP = 0x0001
CAB_CHUNK_SIZE = 32768
MSZIP_MAX_COMPRESSED_BLOCK = CAB_CHUNK_SIZE + 12  # Cabinet.dll CB_MAX_CHUNK + 12
MAX_BLOCKS_PER_FOLDER = 0xFFFF
# [MS-CAB] 2.2.3 reserves iFolder 0xFFFD..0xFFFF for multi-volume continuation sentinels.
MAX_FOLDERS_SINGLE_VOLUME = 0xFFFC
IFOLDER_SENTINEL_MIN = 0xFFFD
MAX_CAB_SIZE = 0xFFFFFFFF
FILE_ATTR_ARCHIVE = 0x0020
FILE_ATTR_UTF_NAME = 0x0080

# PE / HVCI constants
IMAGE_FILE_MACHINE_ARM64 = 0xAA64
IMAGE_FILE_EXECUTABLE_IMAGE = 0x0002
PE32_PLUS_MAGIC = 0x020B
IMAGE_SUBSYSTEM_NATIVE = 1
IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA = 0x0020
IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040
IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY = 0x0080
IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100
IMAGE_DLLCHARACTERISTICS_GUARD_CF = 0x4000
IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE = 0x8000
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_WRITE = 0x80000000
MIN_HVCI_SECTION_ALIGNMENT = 0x1000

OEM_TEST_CERT_MARKERS = (
    b"TEST ONLY",
    b"Windows OEM Test Cert",
    b"Windows OEM HAL Extension Test Cert",
    b"Windows OEM Intermediate 2017",
    b"Windows OEM Root 2017",
)

DRIVER_VER_RE = re.compile(
    r"^(?P<month>\d{1,2})/(?P<day>\d{1,2})/(?P<year>\d{4})\s*,\s*"
    r"(?P<v1>\d+)\.(?P<v2>\d+)\.(?P<v3>\d+)\.(?P<v4>\d+)$"
)
UNSTAMPED_VAR_RE = re.compile(r"\$[A-Za-z][A-Za-z0-9_]*\$")
UNEXPANDED_STR_RE = re.compile(r"%[^%\s]+%")


class PartnerCenterCabError(RuntimeError):
    """Fail-closed validation, packaging, or verification error."""


@dataclass(frozen=True)
class InfInfo:
    inf_path: Path
    inf_name: str
    inf_type: str  # "pnp" or "primitive"
    signature: str
    driver_class: str
    class_guid: str
    provider: str
    driver_ver: str
    catalog_file: str
    pnp_lockdown: int
    source_files: tuple[str, ...]
    hardware_ids: tuple[str, ...]
    has_hal_ext: bool


@dataclass(frozen=True)
class CabInputFile:
    cab_path: str  # Backslash-separated relative path inside CAB
    data: bytes


@dataclass
class ValidatedFile:
    cab_path: str
    rel_path: str
    source_path: Path
    staged_data: bytes
    size: int
    sha256: str
    kind: str  # "inf", "pe", or "data"
    pe_info: dict[str, Any] | None = None
    stripped_embedded_signature: bool = False
    strip_method: str | None = None
    original_sha256: str | None = None


@dataclass
class ValidatedPackage:
    name: str
    tier: str
    source_dir: Path
    inf: InfInfo
    files: list[ValidatedFile] = field(default_factory=list)
    pdb_files: list[tuple[str, Path]] = field(default_factory=list)
    companion_infs_skipped: list[str] = field(default_factory=list)


# ---------------------------------------------------------------------------
# Hashing & DOS timestamp utilities
# ---------------------------------------------------------------------------

def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_dos_timestamp(spec: str | None) -> tuple[int, int, str]:
    """Parse an ISO-8601 UTC timestamp or integer epoch into MS-DOS (date, time, iso)."""
    raw = spec
    if not raw:
        raw = os.environ.get("SOURCE_DATE_EPOCH") or DEFAULT_DOS_TIMESTAMP
    raw = raw.strip()
    if raw.isdigit():
        ts = dt.datetime.fromtimestamp(int(raw), tz=dt.timezone.utc)
    else:
        iso = raw[:-1] + "+00:00" if raw.endswith("Z") else raw
        try:
            ts = dt.datetime.fromisoformat(iso)
        except ValueError as err:
            raise PartnerCenterCabError(f"invalid --dos-timestamp value {raw!r}: {err}") from err
        if ts.tzinfo is None:
            ts = ts.replace(tzinfo=dt.timezone.utc)
        else:
            ts = ts.astimezone(dt.timezone.utc)
    if not (1980 <= ts.year <= 2107):
        raise PartnerCenterCabError(
            f"MS-DOS CAB timestamp year must be in 1980..2107 (got {ts.year})"
        )
    dos_date = ((ts.year - 1980) << 9) | (ts.month << 5) | ts.day
    dos_time = (ts.hour << 11) | (ts.minute << 5) | (ts.second // 2)
    iso_out = ts.strftime("%Y-%m-%dT%H:%M:%SZ")
    return dos_date, dos_time, iso_out


# ---------------------------------------------------------------------------
# MS-CAB v1.3 binary engine (exact [MS-CAB] CSUMCompute, NONE, MSZIP)
# ---------------------------------------------------------------------------

def csum_compute(data: bytes | memoryview, seed: int = 0) -> int:
    """Exact [MS-CAB] Section 2.2.4 CSUMCompute checksum algorithm.

    Full 4-byte dwords are XORed little-endian; trailing 1..3 bytes are packed
    big-endian (highest byte first) per Microsoft's Cabinet SDK specification.
    """
    mv = memoryview(data)
    length = len(mv)
    csum = seed & 0xFFFFFFFF
    full_len = length & ~3
    if full_len:
        for (word,) in struct.iter_unpack("<I", mv[:full_len]):
            csum ^= word
    rem = length - full_len
    if rem:
        if rem == 3:
            ul = (mv[full_len] << 16) | (mv[full_len + 1] << 8) | mv[full_len + 2]
        elif rem == 2:
            ul = (mv[full_len] << 8) | mv[full_len + 1]
        else:
            ul = mv[full_len]
        csum ^= ul
    return csum & 0xFFFFFFFF


def cfdata_checksum(payload: bytes | memoryview, cb_uncomp: int, reserve: bytes = b"") -> int:
    """Compute the MS-CAB CFDATA checksum over payload, optional reserve, and (cbData, cbUncomp)."""
    partial = csum_compute(payload, 0)
    header_tail = struct.pack("<HH", len(payload), cb_uncomp) + reserve
    return csum_compute(header_tail, partial)


def normalize_cab_path(raw_path: str) -> str:
    """Validate and normalize an MS-CAB relative backslash path (CAB5 / MAN3)."""
    if not raw_path or "\x00" in raw_path:
        raise PartnerCenterCabError(f"invalid empty or NUL CAB path: {raw_path!r}")
    if any(ord(ch) < 0x20 for ch in raw_path):
        raise PartnerCenterCabError(f"control character rejected in CAB path: {raw_path!r}")
    if raw_path.startswith(("/", "\\")) or re.match(r"^[A-Za-z]:", raw_path):
        raise PartnerCenterCabError(f"absolute or drive-qualified CAB path rejected: {raw_path!r}")
    if "/" in raw_path:
        raise PartnerCenterCabError(
            f"CAB path must use Windows backslash separators, got forward slash: {raw_path!r}"
        )
    parts = raw_path.split("\\")
    for part in parts:
        if part in ("", ".", ".."):
            raise PartnerCenterCabError(f"invalid or traversal component in CAB path: {raw_path!r}")
    return "\\".join(parts)


def _compress_mszip_chunk(chunk: bytes) -> bytes:
    """Compress a <=32768-byte chunk into MSZIP format ('CK' + raw RFC 1951 DEFLATE)."""
    if len(chunk) > CAB_CHUNK_SIZE:
        raise PartnerCenterCabError(
            f"MSZIP chunk length {len(chunk)} exceeds {CAB_CHUNK_SIZE}"
        )
    comp = zlib.compressobj(level=9, method=zlib.DEFLATED, wbits=-15)
    deflated = comp.compress(chunk) + comp.flush()
    # Incompressible chunks must never exceed Cabinet.dll CB_MAX_CHUNK + 12 (32780 bytes).
    # An RFC 1951 non-compressed stored block is len(chunk) + 5 bytes (+2 'CK' = len(chunk) + 7 <= 32775).
    if len(deflated) > len(chunk) + 5 or len(deflated) + 2 > MSZIP_MAX_COMPRESSED_BLOCK:
        deflated = struct.pack("<BHH", 0x01, len(chunk), (~len(chunk)) & 0xFFFF) + chunk
    payload = b"CK" + deflated
    if len(payload) > MSZIP_MAX_COMPRESSED_BLOCK:
        raise PartnerCenterCabError(
            f"MSZIP compressed block length {len(payload)} exceeds {MSZIP_MAX_COMPRESSED_BLOCK}"
        )
    return payload


def _decompress_mszip_chunk(payload: bytes, expected_uncomp: int, prev_uncomp: bytes) -> bytes:
    """Decompress one MSZIP CFDATA block, supporting cross-block 32 KiB LZ77 history."""
    if len(payload) < 2 or payload[:2] != b"CK":
        raise PartnerCenterCabError(
            f"MSZIP CFDATA block missing 'CK' signature (got {payload[:2]!r})"
        )
    if prev_uncomp:
        decomp = zlib.decompressobj(-15, zdict=prev_uncomp[-CAB_CHUNK_SIZE:])
    else:
        decomp = zlib.decompressobj(-15)
    try:
        out = decomp.decompress(payload[2:], expected_uncomp + 1)
        if decomp.unconsumed_tail:
            raise PartnerCenterCabError(
                f"MSZIP block expanded beyond declared cbUncomp={expected_uncomp}"
            )
        out += decomp.flush()
    except zlib.error as err:
        raise PartnerCenterCabError(f"MSZIP inflate failed: {err}") from err
    if len(out) != expected_uncomp:
        raise PartnerCenterCabError(
            f"MSZIP block uncompressed length mismatch: expected {expected_uncomp}, got {len(out)}"
        )
    return out


def build_cab_bytes(
    entries: list[CabInputFile],
    *,
    compression: str = "mszip",
    dos_date: int,
    dos_time: int,
    set_id: int | None = None,
) -> bytes:
    """Build a deterministic, spec-compliant Microsoft Cabinet (MSCF v1.3) byte image."""
    if not entries:
        raise PartnerCenterCabError("cannot build empty CAB archive (zero files)")
    comp_norm = compression.lower()
    if comp_norm == "none":
        type_compress = TCOMP_TYPE_NONE
    elif comp_norm == "mszip":
        type_compress = TCOMP_TYPE_MSZIP
    else:
        raise PartnerCenterCabError(f"unsupported CAB compression: {compression!r}")

    # Validate paths and reject case-insensitive duplicates (CAB5).
    seen_lower: dict[str, str] = {}
    validated_entries: list[CabInputFile] = []
    for entry in entries:
        norm = normalize_cab_path(entry.cab_path)
        key = norm.lower()
        if key in seen_lower:
            raise PartnerCenterCabError(
                f"duplicate CAB member path (case-insensitive): {seen_lower[key]!r} vs {norm!r}"
            )
        seen_lower[key] = norm
        if len(entry.data) > MAX_CAB_SIZE:
            raise PartnerCenterCabError(f"CAB member {norm!r} exceeds 4 GiB limit")
        validated_entries.append(CabInputFile(cab_path=norm, data=entry.data))

    # Deterministic setID derived from ordered paths + payload digests (CAB7).
    if set_id is None:
        h = hashlib.sha256()
        for item in validated_entries:
            h.update(item.cab_path.encode("utf-8"))
            h.update(b"\x00")
            h.update(hashlib.sha256(item.data).digest())
        set_id = struct.unpack_from("<H", h.digest(), 0)[0]
    else:
        set_id &= 0xFFFF

    # Partition files into folders so each folder's CFDATA count stays <= 65535 (CAB1).
    max_folder_bytes = MAX_BLOCKS_PER_FOLDER * CAB_CHUNK_SIZE
    folder_files: list[list[tuple[CabInputFile, int]]] = []
    cur_files: list[tuple[CabInputFile, int]] = []
    cur_offset = 0
    for item in validated_entries:
        if len(item.data) > max_folder_bytes:
            raise PartnerCenterCabError(
                f"single file {item.cab_path!r} ({len(item.data)} bytes) exceeds max single-folder capacity"
            )
        if cur_files and cur_offset + len(item.data) > max_folder_bytes:
            folder_files.append(cur_files)
            cur_files = []
            cur_offset = 0
        cur_files.append((item, cur_offset))
        cur_offset += len(item.data)
    if cur_files:
        folder_files.append(cur_files)

    if len(folder_files) > MAX_FOLDERS_SINGLE_VOLUME or len(validated_entries) > 0xFFFF:
        raise PartnerCenterCabError(
            "CAB folder count exceeds 0xFFFC single-volume limit or file count exceeds uint16 MSCF limit"
        )

    # Build CFFILE table.
    cffile_chunks: list[bytes] = []
    for folder_idx, items in enumerate(folder_files):
        for item, uoff in items:
            try:
                name_bytes = item.cab_path.encode("ascii")
                attribs = FILE_ATTR_ARCHIVE
            except UnicodeEncodeError:
                name_bytes = item.cab_path.encode("utf-8")
                attribs = FILE_ATTR_ARCHIVE | FILE_ATTR_UTF_NAME
            cffile_chunks.append(
                struct.pack(
                    "<IIHHHH",
                    len(item.data),
                    uoff,
                    folder_idx,
                    dos_date,
                    dos_time,
                    attribs,
                )
                + name_bytes
                + b"\x00"
            )
    cffiles_blob = b"".join(cffile_chunks)

    # Build CFDATA streams for each folder.
    folder_cfdata_blobs: list[bytes] = []
    folder_block_counts: list[int] = []
    for items in folder_files:
        stream = b"".join(item.data for item, _ in items)
        blocks: list[bytes] = []
        if stream:
            for pos in range(0, len(stream), CAB_CHUNK_SIZE):
                chunk = stream[pos:pos + CAB_CHUNK_SIZE]
                payload = chunk if type_compress == TCOMP_TYPE_NONE else _compress_mszip_chunk(chunk)
                csum = cfdata_checksum(payload, len(chunk))
                blocks.append(struct.pack("<IHH", csum, len(payload), len(chunk)) + payload)
        if len(blocks) > MAX_BLOCKS_PER_FOLDER:
            raise PartnerCenterCabError(f"CFDATA block count {len(blocks)} exceeds uint16 limit")
        folder_block_counts.append(len(blocks))
        folder_cfdata_blobs.append(b"".join(blocks))

    cfheader_size = 36
    cffolders_size = len(folder_files) * 8
    coff_files = cfheader_size + cffolders_size
    data_cursor = coff_files + len(cffiles_blob)

    cffolder_chunks: list[bytes] = []
    for blob, block_count in zip(folder_cfdata_blobs, folder_block_counts):
        if data_cursor > MAX_CAB_SIZE:
            raise PartnerCenterCabError("CAB folder offset exceeds 4 GiB uint32 limit")
        cffolder_chunks.append(struct.pack("<IHH", data_cursor, block_count, type_compress))
        data_cursor += len(blob)

    cb_cabinet = data_cursor
    if cb_cabinet > MAX_CAB_SIZE:
        raise PartnerCenterCabError(f"total CAB size {cb_cabinet} exceeds 4 GiB uint32 limit")

    cfheader = struct.pack(
        "<4sIIIIIBBHHHHH",
        CAB_MAGIC,
        0,  # reserved1
        cb_cabinet,
        0,  # reserved2
        coff_files,
        0,  # reserved3
        CAB_VERSION_MINOR,
        CAB_VERSION_MAJOR,
        len(folder_files),
        len(validated_entries),
        0,  # flags
        set_id,
        0,  # iCabinet
    )
    return b"".join([cfheader, *cffolder_chunks, cffiles_blob, *folder_cfdata_blobs])


def parse_and_verify_cab_bytes(cab_bytes: bytes) -> dict[str, Any]:
    """Parse an MS-CAB v1.3 archive, verify every CFDATA checksum, and extract all files."""
    if len(cab_bytes) < 36:
        raise PartnerCenterCabError(f"CAB truncated ({len(cab_bytes)} < 36 bytes)")
    (
        sig,
        _res1,
        cb_cabinet,
        _res2,
        coff_files,
        _res3,
        ver_minor,
        ver_major,
        c_folders,
        c_files,
        flags,
        set_id,
        i_cabinet,
    ) = struct.unpack_from("<4sIIIIIBBHHHHH", cab_bytes, 0)

    if sig != CAB_MAGIC:
        raise PartnerCenterCabError(f"invalid CAB signature: expected {CAB_MAGIC!r}, got {sig!r}")
    if (ver_major, ver_minor) != (CAB_VERSION_MAJOR, CAB_VERSION_MINOR):
        raise PartnerCenterCabError(
            f"unsupported CAB version {ver_major}.{ver_minor} (expected 1.3)"
        )
    if cb_cabinet < 36 or cb_cabinet > len(cab_bytes):
        raise PartnerCenterCabError(
            f"CFHEADER cbCabinet out of bounds: header={cb_cabinet}, actual={len(cab_bytes)}"
        )
    if flags & (CAB_FLAG_PREV_CABINET | CAB_FLAG_NEXT_CABINET):
        raise PartnerCenterCabError(
            f"multi-volume split CAB archives are not supported (flags=0x{flags:04x})"
        )
    unknown_flags = flags & ~(CAB_FLAG_PREV_CABINET | CAB_FLAG_NEXT_CABINET | CAB_FLAG_RESERVE_PRESENT)
    if unknown_flags:
        raise PartnerCenterCabError(f"unsupported CFHEADER flags: 0x{flags:04x}")
    if c_folders == 0 or c_folders > MAX_FOLDERS_SINGLE_VOLUME or c_files == 0:
        raise PartnerCenterCabError(
            f"invalid CAB folder/file count (folders={c_folders}, files={c_files}; "
            f"max single-volume folders=0x{MAX_FOLDERS_SINGLE_VOLUME:04x})"
        )

    pos = 36
    cb_cfheader = 0
    cb_cffolder = 0
    cb_cfdata = 0
    hdr_reserve = b""
    if flags & CAB_FLAG_RESERVE_PRESENT:
        if pos + 4 > cb_cabinet:
            raise PartnerCenterCabError("truncated CFHEADER reserve lengths")
        cb_cfheader, cb_cffolder, cb_cfdata = struct.unpack_from("<HBB", cab_bytes, pos)
        pos += 4
        if pos + cb_cfheader > cb_cabinet:
            raise PartnerCenterCabError("CFHEADER reserve region extends past cbCabinet")
        hdr_reserve = cab_bytes[pos:pos + cb_cfheader]
        pos += cb_cfheader

    authenticode_signed = False
    signature_offset = 0
    signature_size = 0
    if len(cab_bytes) > cb_cabinet:
        # Authenticode-signed CABs store (sig_off, sig_size) at hdr_reserve[4:12]
        # with cbCFHeader >= 20 and append the PKCS#7 blob immediately at cbCabinet.
        if not (flags & CAB_FLAG_RESERVE_PRESENT) or cb_cfheader < 20:
            raise PartnerCenterCabError(
                f"CFHEADER cbCabinet mismatch: header={cb_cabinet}, actual={len(cab_bytes)} "
                "(trailing bytes without >=20-byte Authenticode CFHEADER reserve)"
            )
        sig_off, sig_size = struct.unpack_from("<II", hdr_reserve, 4)
        if sig_off != cb_cabinet or sig_size == 0 or sig_off + sig_size != len(cab_bytes):
            raise PartnerCenterCabError(
                f"invalid Authenticode CAB signature trailer: cbCabinet={cb_cabinet}, "
                f"sig_off={sig_off}, sig_size={sig_size}, actual_len={len(cab_bytes)}"
            )
        authenticode_signed = True
        signature_offset = sig_off
        signature_size = sig_size

    # Parse CFFOLDER entries (strictly bounded within cb_cabinet).
    folders: list[dict[str, Any]] = []
    folder_entry_size = 8 + cb_cffolder
    if pos + c_folders * folder_entry_size > cb_cabinet:
        raise PartnerCenterCabError("CFFOLDER table extends past cbCabinet")
    for idx in range(c_folders):
        coff_cab_start, c_cfdata, type_compress = struct.unpack_from("<IHH", cab_bytes, pos)
        pos += folder_entry_size
        comp_type = type_compress & TCOMP_MASK_TYPE
        if comp_type not in (TCOMP_TYPE_NONE, TCOMP_TYPE_MSZIP):
            raise PartnerCenterCabError(
                f"folder {idx}: unsupported compression type 0x{type_compress:04x}"
            )
        if coff_cab_start > cb_cabinet:
            raise PartnerCenterCabError(
                f"folder {idx}: coffCabStart ({coff_cab_start}) extends past cbCabinet"
            )
        folders.append({
            "index": idx,
            "coff_cab_start": coff_cab_start,
            "c_cfdata": c_cfdata,
            "type_compress": comp_type,
            "compression": "none" if comp_type == TCOMP_TYPE_NONE else "mszip",
        })

    # Parse CFFILE entries (strictly bounded within cb_cabinet).
    if coff_files < pos or coff_files >= cb_cabinet:
        raise PartnerCenterCabError(f"invalid CFHEADER coffFiles={coff_files}")
    fpos = coff_files
    file_records: list[dict[str, Any]] = []
    seen_lower: set[str] = set()
    for idx in range(c_files):
        if fpos + 17 > cb_cabinet:
            raise PartnerCenterCabError(f"CFFILE entry {idx} truncated")
        cb_file, uoff_start, i_folder, dos_date, dos_time, attribs = struct.unpack_from(
            "<IIHHHH", cab_bytes, fpos
        )
        fpos += 16
        nul = cab_bytes.find(b"\x00", fpos, cb_cabinet)
        if nul < 0:
            raise PartnerCenterCabError(f"CFFILE entry {idx} missing NUL terminator")
        raw_name = cab_bytes[fpos:nul]
        fpos = nul + 1
        try:
            name_str = raw_name.decode("utf-8" if (attribs & FILE_ATTR_UTF_NAME) else "ascii")
        except UnicodeDecodeError as err:
            raise PartnerCenterCabError(f"CFFILE entry {idx} invalid filename encoding: {err}") from err
        norm_name = normalize_cab_path(name_str)
        low = norm_name.lower()
        if low in seen_lower:
            raise PartnerCenterCabError(f"duplicate CFFILE path in CAB: {norm_name!r}")
        seen_lower.add(low)
        if i_folder >= IFOLDER_SENTINEL_MIN:
            raise PartnerCenterCabError(
                f"CFFILE {norm_name!r} uses reserved multi-volume sentinel iFolder=0x{i_folder:04x}"
            )
        if i_folder >= c_folders:
            raise PartnerCenterCabError(
                f"CFFILE {norm_name!r} references out-of-range iFolder={i_folder} (cFolders={c_folders})"
            )
        file_records.append({
            "cab_path": norm_name,
            "cb_file": cb_file,
            "uoff_folder_start": uoff_start,
            "i_folder": i_folder,
            "dos_date": dos_date,
            "dos_time": dos_time,
            "attribs": attribs,
        })

    # Verify CFDATA checksums and decompress every folder (bounded within cb_cabinet).
    folder_streams: list[bytes] = []
    total_blocks_verified = 0
    for folder in folders:
        dpos = folder["coff_cab_start"]
        uncomp_chunks: list[bytes] = []
        prev_uncomp = b""
        for bidx in range(folder["c_cfdata"]):
            if dpos + 8 + cb_cfdata > cb_cabinet:
                raise PartnerCenterCabError(
                    f"folder {folder['index']} CFDATA[{bidx}] header truncated at offset {dpos}"
                )
            stored_csum, cb_data, cb_uncomp = struct.unpack_from("<IHH", cab_bytes, dpos)
            dpos += 8
            reserve = cab_bytes[dpos:dpos + cb_cfdata]
            dpos += cb_cfdata
            if dpos + cb_data > cb_cabinet:
                raise PartnerCenterCabError(
                    f"folder {folder['index']} CFDATA[{bidx}] payload truncated "
                    f"(need {cb_data} bytes at offset {dpos})"
                )
            payload = cab_bytes[dpos:dpos + cb_data]
            dpos += cb_data

            if cb_uncomp > CAB_CHUNK_SIZE:
                raise PartnerCenterCabError(
                    f"folder {folder['index']} CFDATA[{bidx}] cbUncomp={cb_uncomp} > {CAB_CHUNK_SIZE}"
                )
            expected_csum = cfdata_checksum(payload, cb_uncomp, reserve)
            if stored_csum != expected_csum:
                raise PartnerCenterCabError(
                    f"folder {folder['index']} CFDATA[{bidx}] checksum mismatch: "
                    f"stored=0x{stored_csum:08x}, expected=0x{expected_csum:08x}"
                )

            if folder["type_compress"] == TCOMP_TYPE_NONE:
                if cb_data != cb_uncomp:
                    raise PartnerCenterCabError(
                        f"folder {folder['index']} CFDATA[{bidx}] NONE block size mismatch: "
                        f"cbData={cb_data} != cbUncomp={cb_uncomp}"
                    )
                uncomp = payload
            else:
                uncomp = _decompress_mszip_chunk(payload, cb_uncomp, prev_uncomp)
            uncomp_chunks.append(uncomp)
            prev_uncomp = uncomp
            total_blocks_verified += 1
        folder_streams.append(b"".join(uncomp_chunks))

    # Reconstruct individual files from folder streams.
    extracted: dict[str, bytes] = {}
    for rec in file_records:
        stream = folder_streams[rec["i_folder"]]
        start = rec["uoff_folder_start"]
        end = start + rec["cb_file"]
        if end > len(stream):
            raise PartnerCenterCabError(
                f"CFFILE {rec['cab_path']!r} slice [{start}:{end}] exceeds folder "
                f"{rec['i_folder']} uncompressed length {len(stream)}"
            )
        extracted[rec["cab_path"]] = stream[start:end]

    return {
        "version": f"{ver_major}.{ver_minor}",
        "cb_cabinet": cb_cabinet,
        "flags": flags,
        "set_id": set_id,
        "authenticode_signed": authenticode_signed,
        "signature_offset": signature_offset,
        "signature_size": signature_size,
        "folder_count": c_folders,
        "file_count": c_files,
        "cfdata_blocks_verified": total_blocks_verified,
        "folders": folders,
        "files": file_records,
        "extracted": extracted,
    }


# ---------------------------------------------------------------------------
# PE32+ ARM64 / HVCI inspection and Authenticode signature stripping
# ---------------------------------------------------------------------------

def _is_pe_magic(data: bytes) -> bool:
    if len(data) < 0x40 or data[:2] != b"MZ":
        return False
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    return e_lfanew >= 0x40 and e_lfanew + 24 <= len(data) and data[e_lfanew:e_lfanew + 4] == b"PE\x00\x00"


def compute_pe_checksum(data: bytes | bytearray, checksum_offset: int) -> int:
    """Compute the standard Windows PE OptionalHeader CheckSum (CheckSumMappedFile)."""
    total = 0
    length = len(data)
    limit = length & ~1
    i = 0
    while i < limit:
        if i == checksum_offset or i == checksum_offset + 2:
            i += 2
            continue
        word = data[i] | (data[i + 1] << 8)
        total += word
        total = (total & 0xFFFF) + (total >> 16)
        i += 2
    if length & 1:
        total += data[-1]
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return (total + length) & 0xFFFFFFFF


def inspect_pe_bytes(data: bytes, label: str, *, is_sys: bool = False) -> dict[str, Any]:
    """Validate ARM64 PE32+ headers, HVCI W^X hygiene, and detect Authenticode signatures."""
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise PartnerCenterCabError(f"{label}: missing DOS MZ header")
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if e_lfanew < 0x40 or (e_lfanew % 4) != 0 or e_lfanew + 24 > len(data):
        raise PartnerCenterCabError(
            f"{label}: e_lfanew (0x{e_lfanew:x}) misaligned or out of bounds"
        )
    if data[e_lfanew:e_lfanew + 4] != b"PE\x00\x00":
        raise PartnerCenterCabError(f"{label}: missing PE\\0\\0 signature")

    machine, num_sections, _ts, _sym_ptr, _num_syms, opt_size, coff_chars = struct.unpack_from(
        "<HHIIIHH", data, e_lfanew + 4
    )
    if machine != IMAGE_FILE_MACHINE_ARM64:
        raise PartnerCenterCabError(
            f"{label}: PE machine is 0x{machine:04x}, expected IMAGE_FILE_MACHINE_ARM64 (0xAA64)"
        )
    if not (coff_chars & IMAGE_FILE_EXECUTABLE_IMAGE):
        raise PartnerCenterCabError(f"{label}: COFF IMAGE_FILE_EXECUTABLE_IMAGE flag not set")

    opt_off = e_lfanew + 24
    if opt_size < 160 or opt_off + opt_size > len(data):
        raise PartnerCenterCabError(f"{label}: truncated PE optional header (size={opt_size})")
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != PE32_PLUS_MAGIC:
        raise PartnerCenterCabError(
            f"{label}: optional header magic is 0x{magic:04x}, expected PE32+ (0x020B)"
        )

    section_alignment = struct.unpack_from("<I", data, opt_off + 32)[0]
    file_alignment = struct.unpack_from("<I", data, opt_off + 36)[0]
    subsystem = struct.unpack_from("<H", data, opt_off + 68)[0]
    dll_chars = struct.unpack_from("<H", data, opt_off + 70)[0]
    num_rva_and_sizes = struct.unpack_from("<I", data, opt_off + 108)[0]
    dd_off = opt_off + 112

    if section_alignment < MIN_HVCI_SECTION_ALIGNMENT:
        raise PartnerCenterCabError(
            f"{label}: HVCI violation: SectionAlignment=0x{section_alignment:x} < 0x1000"
        )
    nx_compat = bool(dll_chars & IMAGE_DLLCHARACTERISTICS_NX_COMPAT)
    dynamic_base = bool(dll_chars & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE)
    high_entropy_va = bool(dll_chars & IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA)
    guard_cf = bool(dll_chars & IMAGE_DLLCHARACTERISTICS_GUARD_CF)
    force_integrity = bool(dll_chars & IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY)
    ts_aware = bool(dll_chars & IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE)

    if not nx_compat:
        raise PartnerCenterCabError(
            f"{label}: HVCI violation: IMAGE_DLLCHARACTERISTICS_NX_COMPAT (0x0100) not set"
        )
    if not dynamic_base:
        raise PartnerCenterCabError(
            f"{label}: HVCI violation: IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE (0x0040) not set"
        )
    if (is_sys or subsystem == IMAGE_SUBSYSTEM_NATIVE) and ts_aware:
        raise PartnerCenterCabError(
            f"{label}: native ARM64 driver carries IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE"
        )

    sec_table_off = opt_off + opt_size
    if not (1 <= num_sections <= 96) or sec_table_off + num_sections * 40 > len(data):
        raise PartnerCenterCabError(f"{label}: invalid section table (count={num_sections})")

    rwx_sections: list[str] = []
    max_raw_end = sec_table_off + num_sections * 40
    for idx in range(num_sections):
        soff = sec_table_off + idx * 40
        sec_name = data[soff:soff + 8].rstrip(b"\x00").decode("ascii", errors="replace")
        raw_size, raw_ptr = struct.unpack_from("<II", data, soff + 16)
        sec_chars = struct.unpack_from("<I", data, soff + 36)[0]
        if raw_size > 0:
            if raw_ptr + raw_size > len(data):
                raise PartnerCenterCabError(
                    f"{label}: section {sec_name!r} raw data extends past EOF"
                )
            max_raw_end = max(max_raw_end, raw_ptr + raw_size)
        if (sec_chars & IMAGE_SCN_MEM_WRITE) and (sec_chars & IMAGE_SCN_MEM_EXECUTE):
            rwx_sections.append(sec_name)
    if rwx_sections:
        raise PartnerCenterCabError(
            f"{label}: HVCI violation: RWX section(s) forbidden: {', '.join(rwx_sections)}"
        )

    has_sig = False
    cert_offset = 0
    cert_size = 0
    is_oem_test_cert = False
    if num_rva_and_sizes > 4 and dd_off + 5 * 8 <= opt_off + opt_size:
        cert_offset, cert_size = struct.unpack_from("<II", data, dd_off + 4 * 8)
        if cert_offset != 0 or cert_size != 0:
            has_sig = True
            if cert_offset < max_raw_end or cert_offset + cert_size > len(data):
                raise PartnerCenterCabError(
                    f"{label}: corrupt PE Security Directory (offset=0x{cert_offset:x}, size=0x{cert_size:x})"
                )
            cert_blob = data[cert_offset:cert_offset + cert_size]
            is_oem_test_cert = any(marker in cert_blob for marker in OEM_TEST_CERT_MARKERS)

    return {
        "machine": "ARM64",
        "subsystem": subsystem,
        "section_alignment": f"0x{section_alignment:x}",
        "file_alignment": f"0x{file_alignment:x}",
        "nx_compat": nx_compat,
        "dynamic_base": dynamic_base,
        "high_entropy_va": high_entropy_va,
        "guard_cf": guard_cf,
        "force_integrity": force_integrity,
        "terminal_server_aware": ts_aware,
        "rwx_sections": rwx_sections,
        "has_embedded_signature": has_sig,
        "oem_test_cert_detected": is_oem_test_cert,
        "_cert_offset": cert_offset,
        "_cert_size": cert_size,
        "_sec_dd_off": dd_off + 4 * 8,
        "_checksum_off": opt_off + 64,
        "_max_raw_end": max_raw_end,
    }


def strip_pe_signature_bytes(
    src_path: Path,
    label: str,
    *,
    is_sys: bool = False,
    prefer_osslsigncode: bool = True,
) -> tuple[bytes, str]:
    """Strip an embedded Authenticode signature without mutating src_path.

    Uses `osslsigncode remove-signature` when available on PATH, falling back
    to a pure-Python PE Authenticode stripper + CheckSumMappedFile recalculation.
    """
    raw = src_path.read_bytes()
    info = inspect_pe_bytes(raw, label, is_sys=is_sys)
    if not info["has_embedded_signature"]:
        return raw, "none"

    ossl = shutil.which("osslsigncode") if prefer_osslsigncode else None
    if ossl:
        with tempfile.TemporaryDirectory(prefix="glass-strip-sig-") as tmpdir:
            out_path = Path(tmpdir) / src_path.name
            proc = subprocess.run(
                [ossl, "remove-signature", "-in", str(src_path), "-out", str(out_path)],
                capture_output=True,
                text=True,
            )
            if proc.returncode != 0 or not out_path.is_file():
                raise PartnerCenterCabError(
                    f"{label}: osslsigncode remove-signature failed (rc={proc.returncode}): "
                    f"{(proc.stdout + proc.stderr).strip()}"
                )
            stripped = out_path.read_bytes()
        post = inspect_pe_bytes(stripped, f"{label} (stripped)", is_sys=is_sys)
        if post["has_embedded_signature"]:
            raise PartnerCenterCabError(
                f"{label}: embedded Authenticode signature persisted after osslsigncode removal"
            )
        return stripped, "osslsigncode"

    # Pure-Python fallback: certificate table must sit cleanly at EOF (PE5 / PE6).
    cert_off = info["_cert_offset"]
    cert_size = info["_cert_size"]
    if cert_off + cert_size != len(raw):
        raise PartnerCenterCabError(
            f"{label}: cannot strip PE signature in pure Python when trailing overlay exists "
            f"(cert_end=0x{cert_off + cert_size:x} != len=0x{len(raw):x})"
        )
    buf = bytearray(raw[:cert_off])
    struct.pack_into("<II", buf, info["_sec_dd_off"], 0, 0)
    checksum = compute_pe_checksum(buf, info["_checksum_off"])
    struct.pack_into("<I", buf, info["_checksum_off"], checksum)
    stripped = bytes(buf)
    post = inspect_pe_bytes(stripped, f"{label} (stripped)", is_sys=is_sys)
    if post["has_embedded_signature"]:
        raise PartnerCenterCabError(f"{label}: pure-Python signature stripping failed")
    return stripped, "python-pe-strip"


# ---------------------------------------------------------------------------
# Strict INF parser and pre-submission validator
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
    n = len(line)
    while i < n:
        ch = line[i]
        if ch == '"':
            if in_quotes and i + 1 < n and line[i + 1] == '"':
                i += 2
                continue
            in_quotes = not in_quotes
        elif ch == ";" and not in_quotes:
            return line[:i]
        i += 1
    return line


def _unquote_inf_value(value: str) -> str:
    s = value.strip()
    if len(s) >= 2 and s[0] == '"' and s[-1] == '"':
        return s[1:-1].replace('""', '"')
    return s


def _logical_inf_lines(text: str) -> list[str]:
    logical: list[str] = []
    buf = ""
    for raw_line in text.splitlines():
        code = _strip_inf_comment(raw_line).rstrip()
        if buf:
            code = code.lstrip()
        if code.endswith("\\"):
            buf += code[:-1]
            continue
        combined = (buf + code).strip()
        buf = ""
        if combined:
            logical.append(combined)
    if buf.strip():
        logical.append(buf.strip())
    return logical


def _expand_inf_strings(value: str, strings: dict[str, str]) -> str:
    sentinel = "\x00PCT\x00"
    work = value.replace("%%", sentinel)

    def _replace(match: re.Match[str]) -> str:
        tok = match.group(1)
        return strings.get(tok.lower(), match.group(0))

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


def _validate_rel_member(raw_rel: str, inf_name: str, field_label: str) -> str:
    if UNEXPANDED_STR_RE.search(raw_rel):
        raise PartnerCenterCabError(
            f"{inf_name}: {field_label} contains unexpanded string token: {raw_rel!r}"
        )
    if UNSTAMPED_VAR_RE.search(raw_rel):
        raise PartnerCenterCabError(
            f"{inf_name}: {field_label} contains unstamped variable: {raw_rel!r}"
        )
    norm = raw_rel.replace("\\", "/").strip()
    if not norm or norm.startswith("/") or re.match(r"^[A-Za-z]:", norm):
        raise PartnerCenterCabError(f"{inf_name}: invalid {field_label} path: {raw_rel!r}")
    parts = [p for p in norm.split("/") if p not in ("", ".")]
    if not parts or any(p == ".." for p in parts):
        raise PartnerCenterCabError(f"{inf_name}: path traversal rejected in {field_label}: {raw_rel!r}")
    return "/".join(parts)


def validate_driver_ver(driver_ver: str, inf_name: str) -> str:
    """Validate Windows INF DriverVer = MM/DD/YYYY,a.b.c.d (VAL5)."""
    cleaned = driver_ver.strip()
    m = DRIVER_VER_RE.match(cleaned)
    if not m:
        raise PartnerCenterCabError(
            f"{inf_name}: invalid [Version] DriverVer {driver_ver!r} (expected MM/DD/YYYY,a.b.c.d)"
        )
    month = int(m.group("month"))
    day = int(m.group("day"))
    year = int(m.group("year"))
    if not (2000 <= year <= 2099):
        raise PartnerCenterCabError(f"{inf_name}: DriverVer year out of range (2000..2099): {driver_ver!r}")
    try:
        dt.date(year, month, day)
    except ValueError as err:
        raise PartnerCenterCabError(
            f"{inf_name}: DriverVer has invalid calendar date {driver_ver!r}: {err}"
        ) from err
    parts = [int(m.group(k)) for k in ("v1", "v2", "v3", "v4")]
    if any(p < 0 or p > 65535 for p in parts):
        raise PartnerCenterCabError(
            f"{inf_name}: DriverVer version component out of 0..65535 range: {driver_ver!r}"
        )
    return f"{month:02d}/{day:02d}/{year:04d},{parts[0]}.{parts[1]}.{parts[2]}.{parts[3]}"


def parse_and_validate_inf(inf_path: Path) -> InfInfo:
    """Parse and strictly validate a Windows ARM64 INF for Partner Center submission."""
    try:
        raw = inf_path.read_bytes()
    except OSError as err:
        raise PartnerCenterCabError(f"failed to read INF {inf_path}: {err}") from err
    if not raw:
        raise PartnerCenterCabError(f"{inf_path.name}: INF file is empty")

    text = _decode_inf_bytes(raw)
    logical_lines = _logical_inf_lines(text)

    # Reject any unstamped template variable ($ARCH$, $DRIVERVER$, $KMDFVERSION$, etc.)
    # outside [Version] Signature = "$WINDOWS NT$" or "$CHICAGO$".
    sections: dict[str, list[str]] = {}
    current_sec: str | None = None
    for line in logical_lines:
        if line.startswith("[") and line.endswith("]"):
            current_sec = line[1:-1].strip().lower()
            sections.setdefault(current_sec, [])
            if UNSTAMPED_VAR_RE.search(line):
                raise PartnerCenterCabError(
                    f"{inf_path.name}: unstamped template token in section header: {line!r}"
                )
            continue
        if current_sec is not None:
            sections[current_sec].append(line)
            if UNSTAMPED_VAR_RE.search(line):
                raise PartnerCenterCabError(
                    f"{inf_path.name}: unstamped template token in [{current_sec}]: {line!r}"
                )

    strings: dict[str, str] = {}
    for sec_name in ("strings.0409", "strings"):
        for line in sections.get(sec_name, []):
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            kn = k.strip().lower()
            if kn:
                strings[kn] = _unquote_inf_value(v)

    version_kv: dict[str, str] = {}
    for line in sections.get("version", []):
        if "=" not in line:
            continue
        k, v = line.split("=", 1)
        version_kv[k.strip().lower()] = v.strip()

    if not version_kv:
        raise PartnerCenterCabError(f"{inf_path.name}: missing [Version] section")

    sig_val = _unquote_inf_value(_expand_inf_strings(version_kv.get("signature", ""), strings))
    if sig_val.upper() != "$WINDOWS NT$":
        raise PartnerCenterCabError(
            f"{inf_path.name}: [Version] Signature must be '$WINDOWS NT$' (got {sig_val!r})"
        )

    lockdown_raw = _unquote_inf_value(_expand_inf_strings(version_kv.get("pnplockdown", ""), strings))
    if lockdown_raw != "1":
        raise PartnerCenterCabError(
            f"{inf_path.name}: [Version] PnpLockdown must be 1 for Partner Center / DCH "
            f"(got {lockdown_raw!r})"
        )

    dv_raw = _unquote_inf_value(_expand_inf_strings(version_kv.get("driverver", ""), strings))
    if not dv_raw:
        raise PartnerCenterCabError(f"{inf_path.name}: missing [Version] DriverVer directive")
    driver_ver = validate_driver_ver(dv_raw, inf_path.name)

    catalog_raw: str | None = None
    for key in ("catalogfile.ntarm64", "catalogfile.nt", "catalogfile"):
        if version_kv.get(key):
            catalog_raw = version_kv[key]
            break
    if not catalog_raw:
        raise PartnerCenterCabError(f"{inf_path.name}: missing [Version] CatalogFile directive")
    cat_expanded = _unquote_inf_value(_expand_inf_strings(catalog_raw, strings))
    cat_rel = _validate_rel_member(cat_expanded, inf_path.name, "CatalogFile")
    if "/" in cat_rel or not cat_rel.lower().endswith(".cat"):
        raise PartnerCenterCabError(
            f"{inf_path.name}: CatalogFile must be a bare .cat filename (got {cat_expanded!r})"
        )

    driver_class = _unquote_inf_value(_expand_inf_strings(version_kv.get("class", ""), strings))
    class_guid = _unquote_inf_value(_expand_inf_strings(version_kv.get("classguid", ""), strings))
    provider = _unquote_inf_value(_expand_inf_strings(version_kv.get("provider", ""), strings))

    # Parse [SourceDisksFiles], [SourceDisksFiles.ARM64], [SourceDisksFiles.NTARM64].
    source_files: list[str] = []
    seen_lower: dict[str, str] = {}
    for sec_name in ("sourcedisksfiles", "sourcedisksfiles.arm64", "sourcedisksfiles.ntarm64"):
        for line in sections.get(sec_name, []):
            if "=" not in line:
                continue
            lhs, rhs = line.split("=", 1)
            file_exp = _unquote_inf_value(_expand_inf_strings(lhs, strings))
            rhs_fields = _split_csv_respecting_quotes(rhs)
            subdir = ""
            if len(rhs_fields) >= 2:
                subdir = _unquote_inf_value(_expand_inf_strings(rhs_fields[1], strings)).strip()
            combined = f"{subdir}/{file_exp}" if subdir else file_exp
            rel = _validate_rel_member(combined, inf_path.name, "[SourceDisksFiles]")
            suffix = Path(rel).suffix.lower()
            if suffix in PRIVATE_KEY_SUFFIXES:
                raise PartnerCenterCabError(
                    f"{inf_path.name}: security violation: private-key file referenced in "
                    f"[SourceDisksFiles]: {rel!r}"
                )
            if suffix in BUILD_JUNK_SUFFIXES:
                raise PartnerCenterCabError(
                    f"{inf_path.name}: forbidden build/catalog artifact in [SourceDisksFiles]: {rel!r}"
                )
            key = rel.lower()
            if key in seen_lower:
                if seen_lower[key] != rel:
                    raise PartnerCenterCabError(
                        f"{inf_path.name}: conflicting case in [SourceDisksFiles]: "
                        f"{seen_lower[key]!r} vs {rel!r}"
                    )
                continue
            seen_lower[key] = rel
            source_files.append(rel)

    if not source_files:
        raise PartnerCenterCabError(
            f"{inf_path.name}: [SourceDisksFiles] declares zero payload files"
        )

    # Extract Hardware IDs from [Manufacturer] model sections (or detect Primitive INF).
    hardware_ids: list[str] = []
    seen_hids: set[str] = set()
    mfg_lines = sections.get("manufacturer", [])
    if mfg_lines:
        inf_type = "pnp"
        model_sections: list[str] = []
        for line in mfg_lines:
            if "=" not in line:
                continue
            _, rhs = line.split("=", 1)
            fields = [_unquote_inf_value(f).strip() for f in _split_csv_respecting_quotes(rhs)]
            if not fields or not fields[0]:
                continue
            base = fields[0].lower()
            decos = [f.lower() for f in fields[1:] if f.strip()]
            if decos:
                for deco in decos:
                    model_sections.append(f"{base}.{deco}")
            else:
                model_sections.append(base)
        for sec_key in model_sections:
            for mline in sections.get(sec_key, []):
                if "=" not in mline:
                    continue
                _, mrhs = mline.split("=", 1)
                mfields = [
                    _unquote_inf_value(_expand_inf_strings(f, strings)).strip()
                    for f in _split_csv_respecting_quotes(mrhs)
                ]
                for hid in mfields[1:]:
                    if hid and hid.upper() not in seen_hids:
                        seen_hids.add(hid.upper())
                        hardware_ids.append(hid)
    else:
        has_default_install = any(
            sec == "defaultinstall" or sec.startswith("defaultinstall.")
            for sec in sections
        )
        inf_type = "primitive" if has_default_install else "unknown"

    has_hal_ext = False
    for sec_name, lines in sections.items():
        if sec_name == "signatureattributes" or sec_name.startswith("signatureattributes."):
            for line in lines:
                if "=" not in line:
                    continue
                k, v = line.split("=", 1)
                if k.strip().lower() == "halext" and _unquote_inf_value(v).strip().lower() in ("true", "1"):
                    has_hal_ext = True
                elif sec_name == "signatureattributes" and _unquote_inf_value(v).strip().lower() == "signatureattributes.halext":
                    has_hal_ext = True

    return InfInfo(
        inf_path=inf_path,
        inf_name=inf_path.name,
        inf_type=inf_type,
        signature=sig_val,
        driver_class=driver_class,
        class_guid=class_guid,
        provider=provider,
        driver_ver=driver_ver,
        catalog_file=cat_rel,
        pnp_lockdown=1,
        source_files=tuple(source_files),
        hardware_ids=tuple(hardware_ids),
        has_hal_ext=has_hal_ext,
    )


# ---------------------------------------------------------------------------
# Package directory scanning, validation & staging
# ---------------------------------------------------------------------------

def _assert_no_private_keys_in_dir(pkg_dir: Path) -> None:
    leaked: list[str] = []
    for root, dirs, files in os.walk(pkg_dir):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_SCAN_DIRS)
        for fname in sorted(files):
            if Path(fname).suffix.lower() in PRIVATE_KEY_SUFFIXES:
                rel = Path(root, fname).relative_to(pkg_dir).as_posix()
                leaked.append(rel)
    if leaked:
        raise PartnerCenterCabError(
            f"{pkg_dir.name}: security violation: private-key file(s) found in package directory: "
            f"{', '.join(leaked)}"
        )


def _resolve_member_on_disk(pkg_dir: Path, canonical_rel: str) -> Path:
    """Resolve an INF [SourceDisksFiles] relative path case-insensitively; fail closed on missing/ambiguous."""
    parts = [p for p in canonical_rel.split("/") if p]
    cur = pkg_dir
    for part in parts:
        if not cur.is_dir():
            raise PartnerCenterCabError(
                f"{pkg_dir.name}: missing [SourceDisksFiles] member {canonical_rel!r}"
            )
        entries = list(cur.iterdir())
        exact = [e for e in entries if e.name == part]
        if len(exact) == 1:
            cur = exact[0]
            continue
        ci = [e for e in entries if e.name.lower() == part.lower()]
        if len(ci) == 1:
            cur = ci[0]
            continue
        if len(ci) > 1:
            names = ", ".join(sorted(e.name for e in ci))
            raise PartnerCenterCabError(
                f"{pkg_dir.name}: ambiguous case-insensitive match for {canonical_rel!r}: {names}"
            )
        raise PartnerCenterCabError(
            f"{pkg_dir.name}: missing [SourceDisksFiles] member {canonical_rel!r}"
        )
    if not cur.is_file():
        raise PartnerCenterCabError(
            f"{pkg_dir.name}: [SourceDisksFiles] member {canonical_rel!r} is not a regular file"
        )
    if cur.stat().st_size <= 0:
        raise PartnerCenterCabError(
            f"{pkg_dir.name}: [SourceDisksFiles] member {canonical_rel!r} is zero bytes"
        )
    return cur


def _list_direct_infs(pkg_dir: Path) -> list[Path]:
    return sorted(
        p for p in pkg_dir.iterdir()
        if p.is_file() and p.suffix.lower() == ".inf" and not p.name.startswith(".")
    )


def validate_package_dir(
    pkg_dir: Path,
    *,
    canonical_name: str | None = None,
    strip_test_sigs: bool = False,
    prefer_osslsigncode: bool = True,
) -> ValidatedPackage:
    """Validate one driver package directory for Microsoft Partner Center CAB submission."""
    if not pkg_dir.is_dir():
        raise PartnerCenterCabError(f"package directory does not exist: {pkg_dir}")

    # Security invariant VAL2: fail closed if ANY private key sits in the package dir.
    _assert_no_private_keys_in_dir(pkg_dir)

    infs = _list_direct_infs(pkg_dir)
    if not infs:
        raise PartnerCenterCabError(
            f"{pkg_dir.name}: no .inf file found (Partner Center CAB requires an INF per driver package)"
        )
    companion_infs_skipped: list[str] = []
    if len(infs) > 1:
        # Handle driver directories that ship a primary INF plus companion setup INF
        # (for example, AppleBcmBluetooth.inf + AppleBcmBtHfpAudio.inf) when the
        # primary INF uniquely matches canonical_name (or the package directory name).
        match_stem = (canonical_name or pkg_dir.name).lower()
        primary_matches = [p for p in infs if p.stem.lower() == match_stem]
        if len(primary_matches) == 1:
            selected_inf = primary_matches[0]
            companion_infs_skipped = sorted(p.name for p in infs if p != selected_inf)
        else:
            names = ", ".join(p.name for p in infs)
            raise PartnerCenterCabError(
                f"{pkg_dir.name}: multiple .inf files in one package directory ({names}); "
                "split into separate subdirectories per INF for Partner Center"
            )
    else:
        selected_inf = infs[0]

    inf_info = parse_and_validate_inf(selected_inf)
    pkg_name = canonical_name or pkg_dir.name
    if pkg_name.lower() in ("package", "pkg", "out"):
        pkg_name = Path(inf_info.inf_name).stem
    tier_label = "tier1" if pkg_name in TIER1_SET else "tier2"

    validated = ValidatedPackage(
        name=pkg_name,
        tier=tier_label,
        source_dir=pkg_dir,
        inf=inf_info,
        companion_infs_skipped=companion_infs_skipped,
    )

    # Collect optional .pdb files for separate symbols zip (never added to CAB).
    for pdb_path in sorted(pkg_dir.rglob("*.pdb")):
        if pdb_path.is_file() and not any(p in SKIP_SCAN_DIRS for p in pdb_path.relative_to(pkg_dir).parts):
            rel_pdb = f"{pkg_name}/{pdb_path.relative_to(pkg_dir).as_posix()}"
            validated.pdb_files.append((rel_pdb, pdb_path))

    # Stage the INF itself.
    inf_bytes = inf_info.inf_path.read_bytes()
    inf_rel = f"{pkg_name}/{inf_info.inf_name}"
    validated.files.append(
        ValidatedFile(
            cab_path=normalize_cab_path(inf_rel.replace("/", "\\")),
            rel_path=inf_rel,
            source_path=inf_info.inf_path,
            staged_data=inf_bytes,
            size=len(inf_bytes),
            sha256=sha256_bytes(inf_bytes),
            kind="inf",
        )
    )

    # Resolve and validate every [SourceDisksFiles] member.
    for member_rel in sorted(inf_info.source_files, key=str.lower):
        member_path = _resolve_member_on_disk(pkg_dir, member_rel)
        raw = member_path.read_bytes()
        rel_full = f"{pkg_name}/{member_rel}"
        cab_rel = normalize_cab_path(rel_full.replace("/", "\\"))
        suffix = member_path.suffix.lower()
        is_pe = suffix in PE_SUFFIXES or _is_pe_magic(raw)

        if is_pe:
            is_sys = suffix == ".sys"
            pe_info = inspect_pe_bytes(raw, rel_full, is_sys=is_sys)
            orig_sha = sha256_bytes(raw)
            stripped_flag = False
            strip_method: str | None = None
            final_bytes = raw

            if pe_info["has_embedded_signature"]:
                if not strip_test_sigs:
                    cert_desc = (
                        "OEM test certificate" if pe_info["oem_test_cert_detected"]
                        else "embedded Authenticode signature"
                    )
                    raise PartnerCenterCabError(
                        f"{rel_full}: {cert_desc} detected; Microsoft Partner Center requires "
                        "unsigned inner driver binaries (pass --strip-test-sigs or rebuild unsigned)"
                    )
                final_bytes, strip_method = strip_pe_signature_bytes(
                    member_path,
                    rel_full,
                    is_sys=is_sys,
                    prefer_osslsigncode=prefer_osslsigncode,
                )
                stripped_flag = True
                pe_info = inspect_pe_bytes(final_bytes, rel_full, is_sys=is_sys)

            public_pe = {k: v for k, v in pe_info.items() if not k.startswith("_")}
            public_pe["had_embedded_signature"] = stripped_flag or pe_info["has_embedded_signature"]
            public_pe["embedded_signature_stripped"] = stripped_flag

            validated.files.append(
                ValidatedFile(
                    cab_path=cab_rel,
                    rel_path=rel_full,
                    source_path=member_path,
                    staged_data=final_bytes,
                    size=len(final_bytes),
                    sha256=sha256_bytes(final_bytes),
                    kind="pe",
                    pe_info=public_pe,
                    stripped_embedded_signature=stripped_flag,
                    strip_method=strip_method,
                    original_sha256=orig_sha if stripped_flag else None,
                )
            )
        else:
            validated.files.append(
                ValidatedFile(
                    cab_path=cab_rel,
                    rel_path=rel_full,
                    source_path=member_path,
                    staged_data=raw,
                    size=len(raw),
                    sha256=sha256_bytes(raw),
                    kind="data",
                )
            )

    validated.files.sort(key=lambda f: f.cab_path.lower())
    return validated


# ---------------------------------------------------------------------------
# SKU profile & Tier resolution (integrates tools/internal/driver/sku_profiles.py)
# ---------------------------------------------------------------------------

def _load_repo_driver_maps(repo_root: Path = REPO_ROOT) -> tuple[dict[str, str], dict[str, str]]:
    driver_cli = repo_root / "tools" / "driver"
    if not driver_cli.is_file():
        return {}, {}
    loader = importlib.machinery.SourceFileLoader("_glass_driver_cli_cab", str(driver_cli))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    if spec is None or spec.loader is None:
        return {}, {}
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return dict(getattr(mod, "DRIVERS", {})), dict(getattr(mod, "HOST_BUILD", {}))


def _load_sku_profiles_module(repo_root: Path = REPO_ROOT):
    mod_path = repo_root / "tools" / "internal" / "driver" / "sku_profiles.py"
    if not mod_path.is_file():
        raise PartnerCenterCabError(f"missing SKU profile module: {mod_path}")
    spec = importlib.util.spec_from_file_location("_glass_sku_profiles_cab", mod_path)
    if spec is None or spec.loader is None:
        raise PartnerCenterCabError(f"unable to load SKU profile module: {mod_path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _has_inf_source(repo_root: Path, canonical_pkg: str) -> bool:
    src_dir = repo_root / "drivers" / canonical_pkg
    if not src_dir.is_dir():
        return True
    return any(
        p.is_file() and p.suffix.lower() in (".inf", ".inx")
        for p in src_dir.iterdir()
    )


def resolve_tier_packages(
    *,
    tier: str = "tier1",
    sku: str | None = None,
    repo_root: Path = REPO_ROOT,
) -> dict[str, Any]:
    """Resolve canonical Partner Center package names and CLI build slugs for tier/SKU."""
    if tier not in ("tier1", "all"):
        raise PartnerCenterCabError(f"unknown tier {tier!r} (expected 'tier1' or 'all')")

    drivers_map, host_build = _load_repo_driver_maps(repo_root)
    sku_mod = _load_sku_profiles_module(repo_root)
    profiles, lookup = sku_mod.load_catalog(repo_root, drivers_map, host_build)

    # Reverse map canonical package dir -> CLI driver slug (prefer non-group slug).
    pkg_to_slug: dict[str, str] = {}
    for slug, canonical in drivers_map.items():
        if slug in ("centauri-wireless", "centauri-platform"):
            continue
        pkg_to_slug.setdefault(canonical, slug)

    resolved_sku: str | None = None
    if sku:
        try:
            profile = sku_mod.resolve_sku(sku, lookup)
        except SystemExit as err:
            raise PartnerCenterCabError(str(err)) from None
        resolved_sku = profile["sku"]
        sku_packages: list[str] = []
        seen: set[str] = set()
        for drv_id in profile["drivers"]:
            for pkg_name in profile["installer_packages"][drv_id]:
                if pkg_name not in seen and _has_inf_source(repo_root, pkg_name):
                    seen.add(pkg_name)
                    sku_packages.append(pkg_name)
        if tier == "tier1":
            packages = [p for p in TIER1_PACKAGES if p in seen]
        else:
            packages = sku_packages
    else:
        if tier == "tier1":
            packages = list(TIER1_PACKAGES)
        else:
            all_set: set[str] = set()
            for prof in profiles:
                for pkg_list in prof["installer_packages"].values():
                    for pkg_name in pkg_list:
                        if _has_inf_source(repo_root, pkg_name):
                            all_set.add(pkg_name)
            # Keep Tier-1 first in canonical order, followed by sorted Tier-2 packages.
            tier1_ordered = [p for p in TIER1_PACKAGES if p in all_set]
            tier2_ordered = sorted(p for p in all_set if p not in TIER1_SET)
            packages = tier1_ordered + tier2_ordered

    # Map canonical packages back to buildable CLI slugs (collapsing Centauri trio to centauri-wireless).
    build_slugs: list[str] = []
    seen_slugs: set[str] = set()
    centauri_members = {"AppleCentauriBus", "AppleCentauriWifi", "AppleCentauriBluetooth"}
    for pkg in packages:
        slug = "centauri-wireless" if pkg in centauri_members else pkg_to_slug.get(pkg)
        if slug and slug not in seen_slugs:
            seen_slugs.add(slug)
            build_slugs.append(slug)

    return {
        "tier": tier,
        "sku": resolved_sku,
        "packages": packages,
        "build_slugs": build_slugs,
        "tier1_packages": list(TIER1_PACKAGES),
    }


def _camel_to_kebab(name: str) -> str:
    return re.sub(r"(?<!^)(?=[A-Z0-9])", "-", name).lower()


def _find_package_dir_under_root(
    root: Path,
    canonical_name: str,
    *,
    drivers_map: dict[str, str] | None = None,
) -> Path | None:
    """Locate a canonical package directory under a packages root (supports flat, slug, or profile layouts)."""
    if not root.is_dir():
        return None
    if drivers_map is None:
        drivers_map, _ = _load_repo_driver_maps()

    slug = _camel_to_kebab(canonical_name)
    short_slug = slug.removeprefix("apple-").removeprefix("aurora-")
    cli_slugs = [
        drv_slug for drv_slug, canon in sorted(drivers_map.items())
        if canon.lower() == canonical_name.lower()
    ]

    candidates: list[str] = []
    for cand in (
        canonical_name,
        *cli_slugs,
        slug,
        short_slug,
        f"centauri-wireless/{canonical_name}",
        f"centauri-platform/{canonical_name}",
    ):
        if cand and cand not in candidates:
            candidates.append(cand)

    # 1. Exact/nested candidate checks first.
    for cand in candidates:
        p = root / cand
        if p.is_dir() and _list_direct_infs(p):
            return p

    # 2. Case-insensitive direct child or 1-level nested match against directory names / CLI slugs.
    want_lower = {canonical_name.lower(), slug.lower(), short_slug.lower(), *(s.lower() for s in cli_slugs)}
    for child in sorted(root.iterdir()):
        if not child.is_dir() or child.name in SKIP_SCAN_DIRS:
            continue
        if child.name.lower() in want_lower and _list_direct_infs(child):
            return child
        for sub in sorted(child.iterdir()):
            if sub.is_dir() and sub.name not in SKIP_SCAN_DIRS and sub.name.lower() in want_lower and _list_direct_infs(sub):
                return sub

    # 3. Fallback: scan child (and 1-level nested) directories for a matching <canonical_name>.inf.
    want_inf = f"{canonical_name}.inf".lower()
    inf_matches: list[Path] = []
    for child in sorted(root.iterdir()):
        if not child.is_dir() or child.name in SKIP_SCAN_DIRS:
            continue
        if any(p.name.lower() == want_inf for p in _list_direct_infs(child)):
            inf_matches.append(child)
        for sub in sorted(child.iterdir()):
            if sub.is_dir() and sub.name not in SKIP_SCAN_DIRS:
                if any(p.name.lower() == want_inf for p in _list_direct_infs(sub)):
                    inf_matches.append(sub)
    if len(inf_matches) == 1:
        return inf_matches[0]
    if len(inf_matches) > 1:
        rels = ", ".join(p.relative_to(root).as_posix() for p in inf_matches)
        raise PartnerCenterCabError(
            f"ambiguous package directories containing {canonical_name}.inf under {root.name}: {rels}"
        )
    return None


# ---------------------------------------------------------------------------
# Git metadata, DDF export, symbols zip, manifest & SHA256SUMS
# ---------------------------------------------------------------------------

def collect_git_metadata(repo_root: Path = REPO_ROOT) -> dict[str, Any]:
    """Collect git SHA, ref, and clean-tree flag without failing outside git (MAN4)."""
    if not shutil.which("git"):
        return {"sha": None, "ref": None, "dirty": None}
    try:
        sha_p = subprocess.run(
            ["git", "rev-parse", "HEAD"],
            cwd=repo_root,
            capture_output=True,
            text=True,
            timeout=5,
        )
        if sha_p.returncode != 0:
            return {"sha": None, "ref": None, "dirty": None}
        ref_p = subprocess.run(
            ["git", "rev-parse", "--abbrev-ref", "HEAD"],
            cwd=repo_root,
            capture_output=True,
            text=True,
            timeout=5,
        )
        status_p = subprocess.run(
            ["git", "status", "--porcelain"],
            cwd=repo_root,
            capture_output=True,
            text=True,
            timeout=5,
        )
        return {
            "sha": sha_p.stdout.strip() or None,
            "ref": ref_p.stdout.strip() if ref_p.returncode == 0 else None,
            "dirty": bool(status_p.stdout.strip()) if status_p.returncode == 0 else None,
        }
    except (OSError, subprocess.SubprocessError):
        return {"sha": None, "ref": None, "dirty": None}


def render_ddf(
    cab_filename: str,
    packages: list[ValidatedPackage],
    *,
    compression: str = "mszip",
) -> str:
    """Render a deterministic Windows MakeCab .ddf directive file matching Partner Center layout."""
    compress_on = compression.lower() != "none"
    lines = [
        "; SPDX-License-Identifier: MIT",
        "; Auto-generated Microsoft Partner Center MakeCab Directive File (.ddf).",
        "; Rebuild on Windows from the staged relative driver tree with:",
        ";   makecab.exe /F <this-file.ddf>",
        ".OPTION EXPLICIT",
        f'.Set CabinetNameTemplate="{cab_filename}"',
        '.Set DiskDirectoryTemplate="."',
        ".Set Cabinet=ON",
        f".Set Compress={'ON' if compress_on else 'OFF'}",
    ]
    if compress_on:
        lines.append(".Set CompressionType=MSZIP")
    lines.extend([
        ".Set MaxDiskSize=0",
        ".Set UniqueFiles=OFF",
        ".Set FolderSizeThreshold=0",
        "",
    ])
    for pkg in sorted(packages, key=lambda p: p.name.lower()):
        current_dest: str | None = None
        for vf in pkg.files:
            # Keep only relative paths (zero host filesystem paths, CAB8 / MAN4).
            parent_parts = vf.cab_path.split("\\")[:-1]
            dest_dir = "\\".join(parent_parts) if parent_parts else pkg.name
            if dest_dir != current_dest:
                lines.append(f'.Set DestinationDir="{dest_dir}"')
                current_dest = dest_dir
            lines.append(f'"{vf.cab_path}"')
        lines.append("")
    return "\r\n".join(lines) + "\r\n"


def write_symbols_zip(
    zip_path: Path,
    packages: list[ValidatedPackage],
    *,
    dos_timestamp_iso: str,
) -> dict[str, Any]:
    """Write a deterministic separate symbols .zip containing .pdb files (never inside CAB)."""
    ts = dt.datetime.fromisoformat(dos_timestamp_iso.replace("Z", "+00:00"))
    zdt = (ts.year, ts.month, ts.day, ts.hour, ts.minute, ts.second)
    entries: list[dict[str, Any]] = []
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for pkg in sorted(packages, key=lambda p: p.name.lower()):
            for rel_pdb, src_pdb in sorted(pkg.pdb_files, key=lambda item: item[0].lower()):
                data = src_pdb.read_bytes()
                zi = zipfile.ZipInfo(filename=rel_pdb, date_time=zdt)
                zi.compress_type = zipfile.ZIP_DEFLATED
                zi.external_attr = 0o644 << 16
                zf.writestr(zi, data)
                entries.append({
                    "rel_path": rel_pdb,
                    "size": len(data),
                    "sha256": sha256_bytes(data),
                })
    return {
        "file": zip_path.name,
        "sha256": sha256_file(zip_path),
        "size": zip_path.stat().st_size,
        "pdb_count": len(entries),
        "files": entries,
    }


def build_submission_manifest(
    *,
    cab_path: Path,
    cab_sha256: str,
    cab_size: int,
    compression: str,
    tier: str | None,
    sku: str | None,
    wdk_version: str,
    dos_timestamp_iso: str,
    git_meta: dict[str, Any],
    packages: list[ValidatedPackage],
    skipped_packages: list[dict[str, str]],
    ddf_filename: str | None = None,
    symbols_meta: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Build deterministic SUBMISSION-MANIFEST.json payload (zero host-private paths)."""
    pkg_entries: list[dict[str, Any]] = []
    total_files = 0
    for pkg in sorted(packages, key=lambda p: p.name.lower()):
        file_entries: list[dict[str, Any]] = []
        for vf in pkg.files:
            fdoc: dict[str, Any] = {
                "cab_path": vf.cab_path,
                "rel_path": vf.rel_path,
                "size": vf.size,
                "sha256": vf.sha256,
                "kind": vf.kind,
            }
            if vf.kind == "pe":
                fdoc["stripped_embedded_signature"] = vf.stripped_embedded_signature
                if vf.strip_method:
                    fdoc["strip_method"] = vf.strip_method
                if vf.original_sha256:
                    fdoc["original_sha256"] = vf.original_sha256
                if vf.pe_info is not None:
                    fdoc["pe"] = vf.pe_info
            file_entries.append(fdoc)
            total_files += 1
        pkg_doc: dict[str, Any] = {
            "name": pkg.name,
            "tier": pkg.tier,
            "inf": f"{pkg.name}/{pkg.inf.inf_name}",
            "inf_type": pkg.inf.inf_type,
            "driver_ver": pkg.inf.driver_ver,
            "catalog_file": pkg.inf.catalog_file,
            "class": pkg.inf.driver_class,
            "class_guid": pkg.inf.class_guid,
            "provider": pkg.inf.provider,
            "pnp_lockdown": pkg.inf.pnp_lockdown,
            "has_hal_ext": pkg.inf.has_hal_ext,
            "hardware_ids": list(pkg.inf.hardware_ids),
            "files": file_entries,
        }
        if pkg.companion_infs_skipped:
            pkg_doc["companion_infs_skipped"] = list(pkg.companion_infs_skipped)
        pkg_entries.append(pkg_doc)

    manifest: dict[str, Any] = {
        "schema_version": 1,
        "tool": "build-partner-center-cab.py",
        "cab_file": cab_path.name,
        "cab_sha256": cab_sha256,
        "cab_size": cab_size,
        "compression": compression,
        "tier": tier,
        "sku": sku,
        "wdk_version": wdk_version,
        "dos_timestamp": dos_timestamp_iso,
        "git": git_meta,
        "package_count": len(pkg_entries),
        "file_count": total_files,
        "packages": pkg_entries,
        "skipped_packages": skipped_packages,
    }
    if ddf_filename:
        manifest["ddf_file"] = ddf_filename
    if symbols_meta is not None:
        manifest["symbols_zip"] = symbols_meta
    return manifest


def write_sha256sums(path: Path, artifacts: list[Path]) -> None:
    """Write deterministic GNU/BSD-style SHA256SUMS.txt using basenames only (MAN4)."""
    lines: list[str] = []
    seen: set[str] = set()
    for art in sorted(artifacts, key=lambda p: p.name.lower()):
        if not art.is_file() or art.name in seen:
            continue
        seen.add(art.name)
        lines.append(f"{sha256_file(art)}  {art.name}")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


# ---------------------------------------------------------------------------
# End-to-end packaging & verification workflows
# ---------------------------------------------------------------------------

def package_partner_center_cab(
    *,
    package_dirs: list[tuple[str | None, Path]],
    out_cab: Path,
    compression: str = "mszip",
    manifest_path: Path | None = None,
    sha256sums_path: Path | None = None,
    ddf_path: Path | None = None,
    symbols_zip_path: Path | None = None,
    strip_test_sigs: bool = False,
    prefer_osslsigncode: bool = True,
    tier: str | None = None,
    sku: str | None = None,
    wdk_version: str = DEFAULT_WDK_VERSION,
    dos_timestamp: str | None = None,
    skipped_packages: list[dict[str, str]] | None = None,
    repo_root: Path = REPO_ROOT,
) -> dict[str, Any]:
    """Validate packages, write deterministic MS-CAB v1.3, manifest, and SHA256SUMS."""
    if not package_dirs:
        raise PartnerCenterCabError("no driver packages selected to pack")

    dos_date, dos_time, dos_iso = parse_dos_timestamp(dos_timestamp)

    validated_pkgs: list[ValidatedPackage] = []
    seen_names: dict[str, Path] = {}
    for explicit_name, pkg_dir in package_dirs:
        vp = validate_package_dir(
            pkg_dir,
            canonical_name=explicit_name,
            strip_test_sigs=strip_test_sigs,
            prefer_osslsigncode=prefer_osslsigncode,
        )
        key = vp.name.lower()
        if key in seen_names:
            raise PartnerCenterCabError(
                f"duplicate package name {vp.name!r}: {seen_names[key]} and {pkg_dir}"
            )
        seen_names[key] = pkg_dir
        validated_pkgs.append(vp)

    validated_pkgs.sort(key=lambda p: p.name.lower())

    cab_inputs: list[CabInputFile] = []
    for pkg in validated_pkgs:
        for vf in pkg.files:
            cab_inputs.append(CabInputFile(cab_path=vf.cab_path, data=vf.staged_data))

    cab_bytes = build_cab_bytes(
        cab_inputs,
        compression=compression,
        dos_date=dos_date,
        dos_time=dos_time,
    )

    out_cab.parent.mkdir(parents=True, exist_ok=True)
    out_cab.write_bytes(cab_bytes)
    cab_sha = sha256_bytes(cab_bytes)

    artifacts_to_hash: list[Path] = [out_cab]

    ddf_filename: str | None = None
    if ddf_path is not None:
        ddf_path.parent.mkdir(parents=True, exist_ok=True)
        ddf_path.write_text(
            render_ddf(out_cab.name, validated_pkgs, compression=compression),
            encoding="utf-8",
        )
        ddf_filename = ddf_path.name
        artifacts_to_hash.append(ddf_path)

    symbols_meta: dict[str, Any] | None = None
    if symbols_zip_path is not None:
        symbols_meta = write_symbols_zip(
            symbols_zip_path,
            validated_pkgs,
            dos_timestamp_iso=dos_iso,
        )
        artifacts_to_hash.append(symbols_zip_path)

    actual_manifest = manifest_path or (out_cab.parent / "SUBMISSION-MANIFEST.json")
    manifest = build_submission_manifest(
        cab_path=out_cab,
        cab_sha256=cab_sha,
        cab_size=len(cab_bytes),
        compression=compression,
        tier=tier,
        sku=sku,
        wdk_version=wdk_version,
        dos_timestamp_iso=dos_iso,
        git_meta=collect_git_metadata(repo_root),
        packages=validated_pkgs,
        skipped_packages=list(skipped_packages or []),
        ddf_filename=ddf_filename,
        symbols_meta=symbols_meta,
    )
    actual_manifest.parent.mkdir(parents=True, exist_ok=True)
    actual_manifest.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    artifacts_to_hash.append(actual_manifest)

    actual_sums = sha256sums_path or (out_cab.parent / "SHA256SUMS.txt")
    write_sha256sums(actual_sums, artifacts_to_hash)

    return {
        "cab_path": str(out_cab),
        "manifest_path": str(actual_manifest),
        "sha256sums_path": str(actual_sums),
        "ddf_path": str(ddf_path) if ddf_path else None,
        "symbols_zip_path": str(symbols_zip_path) if symbols_zip_path else None,
        "manifest": manifest,
    }


def verify_partner_center_cab(
    cab_path: Path,
    *,
    manifest_path: Path | None = None,
    require_manifest: bool = False,
    check_manifest: bool = True,
    extract_dir: Path | None = None,
) -> dict[str, Any]:
    """Verify CAB headers, every CFDATA checksum, decompression, and SUBMISSION-MANIFEST.json."""
    if not cab_path.is_file():
        raise PartnerCenterCabError(f"CAB file does not exist: {cab_path}")

    cab_bytes = cab_path.read_bytes()
    cab_sha = sha256_bytes(cab_bytes)
    parsed = parse_and_verify_cab_bytes(cab_bytes)
    extracted: dict[str, bytes] = parsed["extracted"]

    # Defense in depth: confirm zero private keys or build junk inside extracted CAB.
    file_hashes: dict[str, dict[str, Any]] = {}
    for cab_rel, data in sorted(extracted.items(), key=lambda kv: kv[0].lower()):
        suffix = Path(cab_rel.replace("\\", "/")).suffix.lower()
        if suffix in PRIVATE_KEY_SUFFIXES:
            raise PartnerCenterCabError(
                f"security violation: private-key file inside CAB: {cab_rel!r}"
            )
        if suffix in BUILD_JUNK_SUFFIXES:
            raise PartnerCenterCabError(
                f"forbidden build/catalog artifact inside CAB: {cab_rel!r}"
            )
        file_hashes[cab_rel] = {
            "size": len(data),
            "sha256": sha256_bytes(data),
        }

    # Resolve manifest if checking manifest parity.
    resolved_manifest: Path | None = None
    if check_manifest:
        if manifest_path is not None:
            if not manifest_path.is_file():
                raise PartnerCenterCabError(f"manifest file does not exist: {manifest_path}")
            resolved_manifest = manifest_path
        else:
            sibling = cab_path.parent / "SUBMISSION-MANIFEST.json"
            if sibling.is_file():
                resolved_manifest = sibling
            elif require_manifest:
                raise PartnerCenterCabError(
                    f"missing required SUBMISSION-MANIFEST.json beside {cab_path}"
                )

    manifest_verified = False
    if resolved_manifest is not None:
        try:
            manifest = json.loads(resolved_manifest.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as err:
            raise PartnerCenterCabError(
                f"failed to parse manifest {resolved_manifest}: {err}"
            ) from err
        if manifest.get("schema_version") != 1:
            raise PartnerCenterCabError(
                f"unsupported manifest schema_version: {manifest.get('schema_version')!r}"
            )
        if manifest.get("cab_sha256") != cab_sha:
            raise PartnerCenterCabError(
                f"CAB SHA-256 mismatch vs manifest: cab={cab_sha}, "
                f"manifest={manifest.get('cab_sha256')}"
            )
        if manifest.get("cab_size") != len(cab_bytes):
            raise PartnerCenterCabError(
                f"CAB size mismatch vs manifest: cab={len(cab_bytes)}, "
                f"manifest={manifest.get('cab_size')}"
            )
        expected_files: dict[str, dict[str, Any]] = {}
        for pkg in manifest.get("packages", []):
            for fentry in pkg.get("files", []):
                cp = normalize_cab_path(fentry["cab_path"])
                expected_files[cp] = {
                    "size": int(fentry["size"]),
                    "sha256": str(fentry["sha256"]).lower(),
                }
        actual_keys = set(file_hashes)
        expected_keys = set(expected_files)
        missing = sorted(expected_keys - actual_keys)
        extra = sorted(actual_keys - expected_keys)
        if missing:
            raise PartnerCenterCabError(
                f"CAB missing file(s) declared in manifest: {', '.join(missing)}"
            )
        if extra:
            raise PartnerCenterCabError(
                f"CAB contains unmanifested extra file(s): {', '.join(extra)}"
            )
        for cp, exp in sorted(expected_files.items()):
            act = file_hashes[cp]
            if act["size"] != exp["size"] or act["sha256"] != exp["sha256"]:
                raise PartnerCenterCabError(
                    f"manifest hash/size mismatch for {cp!r}: "
                    f"actual=({act['size']}, {act['sha256']}), "
                    f"expected=({exp['size']}, {exp['sha256']})"
                )
        manifest_verified = True

    # Optional safe extraction (MAN3: enforce strict containment inside extract_dir).
    if extract_dir is not None:
        base = extract_dir.resolve()
        base.mkdir(parents=True, exist_ok=True)
        for cab_rel, data in sorted(extracted.items(), key=lambda kv: kv[0].lower()):
            rel_posix = normalize_cab_path(cab_rel).replace("\\", "/")
            target = (base / rel_posix).resolve()
            if not target.is_relative_to(base):
                raise PartnerCenterCabError(
                    f"extraction path traversal rejected: {cab_rel!r}"
                )
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)

    return {
        "verified": True,
        "cab_file": cab_path.name,
        "cab_sha256": cab_sha,
        "cab_size": len(cab_bytes),
        "cab_version": parsed["version"],
        "authenticode_signed": parsed["authenticode_signed"],
        "signature_offset": parsed["signature_offset"],
        "signature_size": parsed["signature_size"],
        "folder_count": parsed["folder_count"],
        "file_count": parsed["file_count"],
        "cfdata_blocks_verified": parsed["cfdata_blocks_verified"],
        "compressions": sorted({f["compression"] for f in parsed["folders"]}),
        "manifest_verified": manifest_verified,
        "files": file_hashes,
    }


# ---------------------------------------------------------------------------
# CLI entrypoint
# ---------------------------------------------------------------------------

def _discover_inputs(args: argparse.Namespace) -> tuple[list[tuple[str | None, Path]], list[dict[str, str]], str | None, str | None]:
    explicit_dirs: list[Path] = []
    for p in args.packages or []:
        explicit_dirs.append(Path(p).expanduser().resolve())
    for p in args.package or []:
        explicit_dirs.append(Path(p).expanduser().resolve())

    skipped: list[dict[str, str]] = []
    if explicit_dirs and args.packages_root:
        raise PartnerCenterCabError("cannot combine explicit package directories with --packages-root")

    if explicit_dirs:
        return [(None, d) for d in explicit_dirs], skipped, args.tier, args.sku

    if not args.packages_root:
        raise PartnerCenterCabError(
            "provide one or more package directories, --package <dir>, or --packages-root <dir>"
        )

    root = Path(args.packages_root).expanduser().resolve()
    if not root.is_dir():
        raise PartnerCenterCabError(f"--packages-root directory does not exist: {root}")

    if args.tier or args.sku:
        tier = args.tier or "all"
        resolved = resolve_tier_packages(tier=tier, sku=args.sku)
        selected: list[tuple[str | None, Path]] = []
        missing: list[str] = []
        for pkg_name in resolved["packages"]:
            found = _find_package_dir_under_root(root, pkg_name)
            if found is None:
                missing.append(pkg_name)
                skipped.append({"package": pkg_name, "reason": "not found under packages root"})
            else:
                selected.append((pkg_name, found))
        if missing and not args.allow_missing_packages:
            raise PartnerCenterCabError(
                f"missing required {tier} package(s) under {root.name}: {', '.join(missing)} "
                "(pass --allow-missing-packages to pack a partial subset)"
            )
        if not selected:
            raise PartnerCenterCabError(
                f"no matching {tier} packages found under {root}"
            )
        return selected, skipped, resolved["tier"], resolved["sku"]

    # Plain --packages-root without --tier/--sku: discover all direct INF-bearing subdirectories.
    discovered: list[tuple[str | None, Path]] = []
    for child in sorted(root.iterdir()):
        if not child.is_dir() or child.name in SKIP_SCAN_DIRS:
            continue
        if _list_direct_infs(child):
            discovered.append((child.name, child))
    if not discovered:
        raise PartnerCenterCabError(f"no INF-bearing driver package directories found under {root}")
    return discovered, skipped, None, None


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Build or verify Microsoft Partner Center ARM64 driver submission CABs (MSCF v1.3)."
    )
    parser.add_argument(
        "packages",
        nargs="*",
        help="driver package directories to validate and pack into the CAB",
    )
    parser.add_argument(
        "--package",
        action="append",
        help="explicit driver package directory (repeatable)",
    )
    parser.add_argument(
        "--packages-root",
        type=Path,
        help="root directory containing built driver packages (used with --tier / --sku)",
    )
    parser.add_argument(
        "--tier",
        choices=("tier1", "all"),
        help="driver submission tier: 'tier1' (Glass#284 12 core drivers) or 'all' (full platform)",
    )
    parser.add_argument(
        "--sku",
        help="optional Apple Silicon Mac SKU resolved via tools/profiles/ (e.g. j813, j516c)",
    )
    parser.add_argument(
        "--allow-missing-packages",
        action="store_true",
        help="allow packing a partial --tier/--sku subset when some packages are absent from --packages-root",
    )
    parser.add_argument(
        "--list-tiers",
        action="store_true",
        help="print resolved Tier-1 / Tier-2 / SKU package list and exit",
    )
    parser.add_argument(
        "--out",
        type=Path,
        help="output .cab file path",
    )
    parser.add_argument(
        "--compression",
        choices=("mszip", "none"),
        default="mszip",
        help="MS-CAB compression method (default: mszip)",
    )
    parser.add_argument(
        "--strip-test-sigs",
        action="store_true",
        help="strip embedded Authenticode test signatures from staged PEs before packing",
    )
    parser.add_argument(
        "--ddf",
        type=Path,
        help="optional output path for a Windows MakeCab .ddf directive file",
    )
    parser.add_argument(
        "--symbols-zip",
        type=Path,
        help="optional separate .zip archive for .pdb symbol files (never placed inside .cab)",
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        help="path to write or read SUBMISSION-MANIFEST.json",
    )
    parser.add_argument(
        "--sha256sums",
        type=Path,
        help="path to write SHA256SUMS.txt (default: sibling of --out)",
    )
    parser.add_argument(
        "--wdk-version",
        default=DEFAULT_WDK_VERSION,
        help=f"WDK version recorded in SUBMISSION-MANIFEST.json (default: {DEFAULT_WDK_VERSION})",
    )
    parser.add_argument(
        "--dos-timestamp",
        help=f"deterministic UTC ISO-8601 or epoch timestamp (default: $SOURCE_DATE_EPOCH or {DEFAULT_DOS_TIMESTAMP})",
    )
    parser.add_argument(
        "--verify",
        type=Path,
        help="verify an existing .cab archive (CFHEADER, CFDATA checksums, decompression, manifest)",
    )
    parser.add_argument(
        "--no-manifest",
        action="store_true",
        help="in --verify mode, skip SUBMISSION-MANIFEST.json comparison",
    )
    parser.add_argument(
        "--extract-dir",
        type=Path,
        help="in --verify mode, extract verified CAB contents into this directory",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="emit machine-readable JSON output",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    try:
        if args.list_tiers:
            info = resolve_tier_packages(tier=args.tier or "tier1", sku=args.sku)
            if args.json:
                print(json.dumps(info, indent=2))
            else:
                scope = f"tier={info['tier']}" + (f", sku={info['sku']}" if info["sku"] else "")
                print(f"Resolved Partner Center packages ({scope}, count={len(info['packages'])}):")
                for idx, pkg in enumerate(info["packages"], 1):
                    tag = "tier1" if pkg in TIER1_SET else "tier2"
                    print(f"  {idx:2d}. {pkg:<28s} [{tag}]")
                print(f"\nBuild slugs ({len(info['build_slugs'])}): {', '.join(info['build_slugs'])}")
            return 0

        if args.verify is not None:
            report = verify_partner_center_cab(
                args.verify.expanduser().resolve(),
                manifest_path=args.manifest.expanduser().resolve() if args.manifest else None,
                require_manifest=args.manifest is not None,
                check_manifest=not args.no_manifest,
                extract_dir=args.extract_dir.expanduser().resolve() if args.extract_dir else None,
            )
            if args.json:
                print(json.dumps(report, indent=2))
            else:
                print(
                    f"VERIFIED {report['cab_file']}: MSCF v{report['cab_version']}, "
                    f"{report['file_count']} file(s), {report['folder_count']} folder(s), "
                    f"{report['cfdata_blocks_verified']} CFDATA block(s), "
                    f"compression={','.join(report['compressions'])}, "
                    f"manifest_verified={report['manifest_verified']}, "
                    f"sha256={report['cab_sha256']}"
                )
            return 0

        if args.out is None:
            raise PartnerCenterCabError("--out <file.cab> is required unless using --verify or --list-tiers")

        pkg_dirs, skipped, tier, sku = _discover_inputs(args)
        result = package_partner_center_cab(
            package_dirs=pkg_dirs,
            out_cab=args.out.expanduser().resolve(),
            compression=args.compression,
            manifest_path=args.manifest.expanduser().resolve() if args.manifest else None,
            sha256sums_path=args.sha256sums.expanduser().resolve() if args.sha256sums else None,
            ddf_path=args.ddf.expanduser().resolve() if args.ddf else None,
            symbols_zip_path=args.symbols_zip.expanduser().resolve() if args.symbols_zip else None,
            strip_test_sigs=args.strip_test_sigs,
            tier=tier,
            sku=sku,
            wdk_version=args.wdk_version,
            dos_timestamp=args.dos_timestamp,
            skipped_packages=skipped,
        )
        m = result["manifest"]
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            print(
                f"PACKED {m['cab_file']}: {m['package_count']} package(s), "
                f"{m['file_count']} file(s), {m['cab_size']} bytes, "
                f"compression={m['compression']}, sha256={m['cab_sha256']}"
            )
            print(f"Manifest:   {result['manifest_path']}")
            print(f"SHA256SUMS: {result['sha256sums_path']}")
            if result["ddf_path"]:
                print(f"DDF:        {result['ddf_path']}")
            if result["symbols_zip_path"]:
                print(f"Symbols:    {result['symbols_zip_path']}")
        return 0
    except PartnerCenterCabError as err:
        print(f"partner-center-cab error: {err}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
