#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Extract per-Mac J704 (MacBook Pro M5 / Mac17,2) Touch ID FDR3 records on macOS without sudo.

[INPUT]: depends on macOS /System/Volumes/Hardware factory-data cache and live IODeviceTree ioreg
[OUTPUT]: emits SEP SBIO-ready FDR3 DER records msrk-j704.bin and mesacal-j704.bin
[POS]: standalone host extraction utility in Glass/tools pairing with AppleMesaBioJ804.c

SEP SBIO opcodes 0x86 (SENSOR_ROOT_KEY) and 0x5B (LOAD_CALIBRATION source=6)
require each factory record in combined FDR3 DER wire format:
  comb { fdrd: OCTET_STRING(IMG4 { IM4P, [0] seal }), secb: OCTET_STRING(trust) }
Standalone IMG4 files in com.apple.factorydata (MSRk-00003356-*, FSC2-00003356-*)
carry station IM4M manifests and are rejected if sent raw. This tool validates
live J704 Mesa V3 identity, checks minimal definite-length DER structure and
IM4P digest provenance against seal-*, and emits pure-byte msrk-j704.bin and
mesacal-j704.bin without copying macOS extended attributes or printing secret bytes.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import errno
import hashlib
import os
import pathlib
import plistlib
import re
import secrets
import stat
import subprocess
import sys


DEFAULT_FACTORY_DIR = pathlib.Path(
    "/System/Volumes/Hardware/FactoryData/System/Library/Caches/com.apple.factorydata"
)

IOREG_BIN = "/usr/sbin/ioreg"
IOREG_TIMEOUT_SECS = 15

RECORD_MAX = 1 << 20
SUFFIX_MAX = 64
BUNDLES_MAX = 8
CHILDREN_MAX = 64

CALIBRATION_KINDS = (b"FSCl", b"FSC2")
STANDALONE_CALIBRATION_KINDS = (b"FSC2",)
ROOT_KEY_KINDS = (b"MSRk",)

TRUSTOBJECT_HEX_RE = re.compile(r"\A[0-9a-fA-F]{64}\Z")

FCHMOD_IGNORED_ERRNOS = frozenset(
    err
    for err in (
        getattr(errno, "EPERM", None),
        getattr(errno, "ENOTSUP", None),
        getattr(errno, "EOPNOTSUPP", None),
        getattr(errno, "EINVAL", None),
        getattr(errno, "ENOSYS", None),
    )
    if err is not None
)

TAG_OCTET = 0x04
TAG_IA5 = 0x16
TAG_SEQ = 0x30
TAG_CTX0 = 0xA0


@dataclass(frozen=True)
class Tlv:
    tag: int
    start: int
    content: int
    end: int


def fail(message: str) -> None:
    raise ValueError(message)


def _sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _der_element(data: bytes, at: int, limit: int) -> Tlv:
    if at < 0 or limit > len(data) or at >= limit:
        fail("malformed DER: truncated tag")
    tag = data[at]
    i = at + 1
    if (tag & 0x1F) == 0x1F:
        number = 0
        for n in range(5):
            if i >= limit:
                fail("malformed DER: truncated high-tag number")
            b = data[i]
            i += 1
            if n == 4 or (n == 0 and b == 0x80):
                fail("malformed DER: non-minimal or oversized high-tag number")
            number = (number << 7) | (b & 0x7F)
            if (b & 0x80) == 0:
                break
        if number < 0x1F:
            fail("malformed DER: non-minimal high-tag number")

    if i >= limit:
        fail("malformed DER: truncated length")
    first = data[i]
    i += 1
    if first < 0x80:
        length = first
    else:
        count = first & 0x7F
        if count == 0 or count > 4 or i + count > limit:
            fail("malformed DER: indefinite or invalid length octets")
        if data[i] == 0:
            fail("malformed DER: non-minimal length leading zero")
        length = int.from_bytes(data[i : i + count], "big")
        i += count
        if length < 0x80:
            fail("malformed DER: non-minimal long-form length")

    end = i + length
    if end > limit:
        fail("malformed DER: element exceeds parent boundary")
    return Tlv(tag=tag, start=at, content=i, end=end)


def _der_whole_seq(data: bytes) -> Tlv:
    if not data:
        fail("malformed DER: empty record")
    outer = _der_element(data, 0, len(data))
    if outer.tag != TAG_SEQ or outer.end != len(data):
        fail("malformed DER: record is not a single outer SEQUENCE")
    return outer


def _der_children(data: bytes, parent: Tlv) -> list[Tlv]:
    out: list[Tlv] = []
    at = parent.content
    while at < parent.end:
        if len(out) >= CHILDREN_MAX:
            fail("malformed DER: too many child elements")
        child = _der_element(data, at, parent.end)
        out.append(child)
        at = child.end
    return out


def _der_ia5_text(data: bytes, tlv: Tlv) -> bytes | None:
    if tlv.tag != TAG_IA5:
        return None
    return data[tlv.content : tlv.end]


def _der_encode_tlv(tag: int, content: bytes) -> bytes:
    n = len(content)
    if n > 0xFFFFFFFF:
        fail("DER element too large")
    if n < 0x80:
        return bytes([tag, n]) + content
    length_bytes = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([tag, 0x80 | len(length_bytes)]) + length_bytes + content


def _validate_im4m(data: bytes, tlv: Tlv) -> None:
    if tlv.tag != TAG_SEQ:
        fail("malformed DER: IM4M is not a SEQUENCE")
    kids = _der_children(data, tlv)
    if not kids or _der_ia5_text(data, kids[0]) != b"IM4M":
        fail("malformed DER: manifest does not begin with IA5String('IM4M')")


def _extract_img4_parts(
    data: bytes, img_tlv: Tlv, allowed_kinds: tuple[bytes, ...]
) -> tuple[bytes, bytes]:
    if img_tlv.tag != TAG_SEQ:
        fail("malformed DER: IMG4 container is not a SEQUENCE")
    parts = _der_children(data, img_tlv)
    if (
        len(parts) != 3
        or _der_ia5_text(data, parts[0]) != b"IMG4"
        or parts[1].tag != TAG_SEQ
        or parts[2].tag != TAG_CTX0
    ):
        fail("malformed DER: expected IMG4 { IM4P, [0] IM4M }")

    fields = _der_children(data, parts[1])
    kind = _der_ia5_text(data, fields[1]) if len(fields) >= 2 else None
    if (
        len(fields) < 4
        or _der_ia5_text(data, fields[0]) != b"IM4P"
        or kind not in allowed_kinds
        or fields[2].tag != TAG_IA5
        or fields[3].tag != TAG_OCTET
        or fields[3].content == fields[3].end
    ):
        fail("malformed DER: invalid IM4P header or empty payload")

    wrapper = _der_children(data, parts[2])
    if len(wrapper) != 1:
        fail("malformed DER: IMG4 [0] manifest wrapper must hold one IM4M")
    _validate_im4m(data, wrapper[0])
    im4p_bytes = data[parts[1].start : parts[1].end]
    im4m_bytes = data[wrapper[0].start : wrapper[0].end]
    return im4p_bytes, im4m_bytes


def _extract_img4_im4p(
    data: bytes, img_tlv: Tlv, allowed_kinds: tuple[bytes, ...]
) -> bytes:
    im4p_bytes, _ = _extract_img4_parts(data, img_tlv, allowed_kinds)
    return im4p_bytes


def _verify_im4p_sealed(im4p: bytes, manifest: bytes, label: str) -> None:
    sha384_digest = hashlib.sha384(im4p).digest()
    sha256_digest = hashlib.sha256(im4p).digest()
    if sha384_digest not in manifest and sha256_digest not in manifest:
        fail(f"IM4P digest is not sealed by {label}")


def validate_combined_fdr_record(
    data: bytes, allowed_kinds: tuple[bytes, ...]
) -> None:
    outer = _der_whole_seq(data)
    fields = _der_children(data, outer)
    if (
        len(fields) != 3
        or _der_ia5_text(data, fields[0]) != b"comb"
        or fields[1].tag != TAG_SEQ
        or fields[2].tag != TAG_SEQ
    ):
        fail("malformed DER: expected comb { fdrd, secb }")

    record = _der_children(data, fields[1])
    if (
        len(record) != 2
        or _der_ia5_text(data, record[0]) != b"fdrd"
        or record[1].tag != TAG_OCTET
    ):
        fail("malformed DER: expected fdrd { 'fdrd', OCTET_STRING }")

    security = _der_children(data, fields[2])
    if (
        len(security) != 2
        or _der_ia5_text(data, security[0]) != b"secb"
        or security[1].tag != TAG_OCTET
        or security[1].content == security[1].end
    ):
        fail("malformed DER: expected non-empty secb { 'secb', OCTET_STRING }")

    secb_bytes = data[security[1].content : security[1].end]
    secb_outer = _der_whole_seq(secb_bytes)
    if secb_outer.content == secb_outer.end:
        fail("malformed DER: empty secb SEQUENCE")

    img = _der_element(data, record[1].content, record[1].end)
    if img.end != record[1].end:
        fail("malformed DER: trailing bytes inside fdrd OCTET_STRING")
    im4p_bytes, im4m_bytes = _extract_img4_parts(data, img, allowed_kinds)
    _verify_im4p_sealed(im4p_bytes, im4m_bytes, "combined IM4M manifest")


def _reseal_im4p(
    im4p: bytes,
    seal: bytes,
    trust: bytes,
    allowed_kinds: tuple[bytes, ...],
) -> bytes:
    _verify_im4p_sealed(im4p, seal, "factory seal manifest")

    inner_img4 = _der_encode_tlv(
        TAG_SEQ,
        _der_encode_tlv(TAG_IA5, b"IMG4")
        + im4p
        + _der_encode_tlv(TAG_CTX0, seal),
    )
    fdrd = _der_encode_tlv(
        TAG_SEQ,
        _der_encode_tlv(TAG_IA5, b"fdrd") + _der_encode_tlv(TAG_OCTET, inner_img4),
    )
    secb = _der_encode_tlv(
        TAG_SEQ,
        _der_encode_tlv(TAG_IA5, b"secb") + _der_encode_tlv(TAG_OCTET, trust),
    )
    combined = _der_encode_tlv(
        TAG_SEQ,
        _der_encode_tlv(TAG_IA5, b"comb") + fdrd + secb,
    )
    validate_combined_fdr_record(combined, allowed_kinds)
    return combined


def _read_bounded_file(path: pathlib.Path, max_bytes: int = RECORD_MAX) -> bytes:
    if path.is_symlink():
        fail(f"refusing symlink factory record: {path.name}")
    flags = (
        os.O_RDONLY
        | getattr(os, "O_NOFOLLOW", 0)
        | getattr(os, "O_NONBLOCK", 0)
        | getattr(os, "O_CLOEXEC", 0)
        | getattr(os, "O_BINARY", 0)
    )
    try:
        fd = os.open(path, flags)
    except OSError as exc:
        if exc.errno in (errno.ELOOP, errno.EMLINK):
            fail(f"refusing symlink factory record: {path.name}")
        raise
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            fail(f"factory record is not a regular file: {path.name}")
        if st.st_size > max_bytes:
            fail(
                f"factory record size out of bounds (>{max_bytes} bytes): {path.name}"
            )
        with os.fdopen(fd, "rb") as handle:
            fd = -1
            data = handle.read(max_bytes + 1)
    finally:
        if fd >= 0:
            os.close(fd)
    if not data or len(data) > max_bytes:
        fail(f"factory record size out of bounds ({len(data)} bytes): {path.name}")
    return data


def _check_output_target_safe(dst: pathlib.Path) -> None:
    try:
        st = os.lstat(dst)
    except FileNotFoundError:
        return
    if stat.S_ISLNK(st.st_mode):
        fail(f"refusing to overwrite symlink output path: {dst}")
    if not stat.S_ISREG(st.st_mode):
        fail(f"refusing to overwrite non-regular output path: {dst}")


def _write_atomic_private(dst: pathlib.Path, data: bytes) -> None:
    _check_output_target_safe(dst)
    flags = (
        os.O_WRONLY
        | os.O_CREAT
        | os.O_EXCL
        | getattr(os, "O_NOFOLLOW", 0)
        | getattr(os, "O_CLOEXEC", 0)
        | getattr(os, "O_BINARY", 0)
    )

    tmp_path: pathlib.Path | None = None
    fd = -1
    for _ in range(8):
        candidate = dst.parent / f".{dst.name}.{secrets.token_hex(8)}.tmp"
        try:
            fd = os.open(candidate, flags, 0o600)
            tmp_path = candidate
            break
        except FileExistsError:
            continue
    if fd < 0 or tmp_path is None:
        fail(f"unable to allocate temporary output file for {dst}")

    try:
        if hasattr(os, "fchmod"):
            try:
                os.fchmod(fd, 0o600)
            except OSError as exc:
                if exc.errno not in FCHMOD_IGNORED_ERRNOS:
                    raise
        with os.fdopen(fd, "wb") as handle:
            fd = -1
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())

        _check_output_target_safe(dst)
        os.replace(tmp_path, dst)
        tmp_path = None
    finally:
        if fd >= 0:
            os.close(fd)
        if tmp_path is not None:
            try:
                os.unlink(tmp_path)
            except FileNotFoundError:
                pass


def _read_sealing_records(
    seal_paths: list[pathlib.Path],
    current_path: pathlib.Path | None,
    named_bundles: list[tuple[pathlib.Path, bytes]],
) -> tuple[bytes, bytes]:
    if not seal_paths:
        fail("missing seal-* manifest in factory-data directory")
    if len(seal_paths) > 1:
        fail("ambiguous factory-data directory: multiple seal-* manifests")
    seal = _read_bounded_file(seal_paths[0])
    seal_outer = _der_whole_seq(seal)
    _validate_im4m(seal, seal_outer)

    if current_path is not None:
        trust = _read_bounded_file(current_path)
        digest = hashlib.sha256(trust).digest()
        matches = [p for p, d in named_bundles if d == digest]
        if not matches:
            fail("trustobject-current SHA-256 does not match any named trustobject-*")
        if len(matches) > 1:
            fail("ambiguous trustobject-* bundles matching trustobject-current")
        if _read_bounded_file(matches[0]) != trust:
            fail("trustobject-current bytes differ from matching named trustobject-*")
    else:
        if not named_bundles:
            fail("missing trustobject bundle in factory-data directory")
        if len(named_bundles) > 1:
            fail("ambiguous trustobject-* bundles without trustobject-current")
        only_path, expected_digest = named_bundles[0]
        trust = _read_bounded_file(only_path)
        if hashlib.sha256(trust).digest() != expected_digest:
            fail("named trustobject-* digest does not match its content")

    trust_outer = _der_whole_seq(trust)
    if trust_outer.content == trust_outer.end:
        fail("malformed DER: empty trustobject SEQUENCE")
    return seal, trust


def probe_live_macos() -> dict:
    """Read live J704 root and mesa IODeviceTree nodes without sudo."""
    root_proc = subprocess.run(
        [IOREG_BIN, "-a", "-rd1", "-c", "IOPlatformExpertDevice"],
        capture_output=True,
        check=True,
        timeout=IOREG_TIMEOUT_SECS,
    )
    root_plist = plistlib.loads(root_proc.stdout)
    if not isinstance(root_plist, list):
        fail("unexpected IOPlatformExpertDevice ioreg plist structure")
    compatible = b""
    target_type = b""
    for entry in root_plist:
        if isinstance(entry, dict):
            if isinstance(entry.get("compatible"), (bytes, bytearray)) and not compatible:
                compatible = bytes(entry["compatible"])
            if isinstance(entry.get("target-type"), (bytes, bytearray)) and not target_type:
                target_type = bytes(entry["target-type"])

    mesa_dt: dict[str, object] = {}
    mesa_proc = subprocess.run(
        [IOREG_BIN, "-a", "-rd1", "-p", "IODeviceTree", "-n", "mesa"],
        capture_output=True,
        check=True,
        timeout=IOREG_TIMEOUT_SECS,
    )
    if mesa_proc.stdout.strip():
        mesa_plist = plistlib.loads(mesa_proc.stdout)
        if not isinstance(mesa_plist, list):
            fail("unexpected mesa IODeviceTree ioreg plist structure")
        for item in mesa_plist:
            if isinstance(item, dict):
                for key, val in item.items():
                    if not key.startswith("IO"):
                        mesa_dt.setdefault(key, val)

    return {
        "compatible": compatible,
        "target_type": target_type,
        "mesa_dt": mesa_dt,
    }


def _decode_cstr(value: object) -> str:
    if isinstance(value, (bytes, bytearray)):
        return bytes(value).split(b"\x00", 1)[0].decode("ascii", errors="ignore").strip()
    if isinstance(value, str):
        return value.strip()
    return ""


def _validate_j704_mesa_probe(probe: dict) -> tuple[str, str]:
    compatible_raw = probe.get("compatible") or b""
    target_str = _decode_cstr(probe.get("target_type")).lower()
    compat_tokens: set[str] = set()
    if isinstance(compatible_raw, (bytes, bytearray)):
        for tok in bytes(compatible_raw).split(b"\x00"):
            if tok:
                compat_tokens.add(tok.decode("ascii", errors="ignore"))

    if target_str:
        if target_str != "j704":
            fail(f"refusing non-J704 target-type {target_str!r} (expected 'j704')")
    elif "J704AP" not in compat_tokens and "Mac17,2" not in compat_tokens:
        fail("host is not a MacBook Pro M5 (J704 / Mac17,2)")

    if compat_tokens and "J704AP" not in compat_tokens and "Mac17,2" not in compat_tokens:
        fail(f"refusing non-J704 compatible tokens: {sorted(compat_tokens)}")

    mesa_dt = probe.get("mesa_dt")
    if not isinstance(mesa_dt, dict) or not mesa_dt:
        fail("missing IODeviceTree 'mesa' node on this host")

    mesa_compat = _decode_cstr(mesa_dt.get("compatible"))
    if mesa_compat != "biosensor,mesa":
        fail(f"unexpected mesa compatible {mesa_compat!r} (expected 'biosensor,mesa')")

    if "MesaSelfTest" in mesa_dt:
        self_test = _decode_cstr(mesa_dt.get("MesaSelfTest"))
        if self_test != "OK":
            fail(f"MesaSelfTest is not OK ({self_test!r}); refusing calibration extraction")

    sensor_raw = mesa_dt.get("sensor-id")
    if isinstance(sensor_raw, str):
        sensor_bytes = sensor_raw.encode("ascii")
    elif isinstance(sensor_raw, (bytes, bytearray)):
        sensor_bytes = bytes(sensor_raw)
    else:
        sensor_bytes = b""

    sensor_id = _decode_cstr(sensor_bytes)
    if not sensor_bytes or len(sensor_bytes) > 4 or not sensor_id:
        fail("invalid or missing mesa sensor-id property in IODeviceTree")

    sensor_u32 = int.from_bytes(sensor_bytes.ljust(4, b"\x00")[:4], "little")
    sensor_prefix = f"{sensor_u32:08X}"
    return sensor_id, sensor_prefix


def extract_mesa_calibration(
    *,
    output_dir: pathlib.Path,
    factory_dir: pathlib.Path = DEFAULT_FACTORY_DIR,
    probe: dict | None = None,
) -> dict:
    if probe is None:
        probe = probe_live_macos()

    sensor_id, sensor_prefix = _validate_j704_mesa_probe(probe)
    if not factory_dir.is_dir():
        fail(f"factory-data directory not found: {factory_dir}")
    factory_root = factory_dir.resolve(strict=True)

    calibrations: list[tuple[pathlib.Path, bytes, str]] = []
    roots: list[tuple[pathlib.Path, str]] = []
    seals: list[pathlib.Path] = []
    current_trust: pathlib.Path | None = None
    named_bundles: list[tuple[pathlib.Path, bytes]] = []

    for entry in sorted(factory_dir.iterdir(), key=lambda p: p.name):
        name = entry.name
        prefix_bytes = (
            name[:4].encode("ascii")
            if len(name) >= 5 and name[4] == "-" and name[:4].isascii()
            else b""
        )
        is_cal = prefix_bytes in CALIBRATION_KINDS
        is_root = prefix_bytes in ROOT_KEY_KINDS
        is_seal = name.startswith("seal-")
        is_trust = name.startswith("trustobject-")
        if not (is_cal or is_root or is_seal or is_trust):
            continue

        entry_st = os.lstat(entry)
        resolved_entry = entry
        if stat.S_ISLNK(entry_st.st_mode):
            if name != "trustobject-current":
                fail(f"refusing symlink in factory-data directory: {name}")
            try:
                target = entry.resolve(strict=True)
            except (OSError, RuntimeError) as exc:
                raise ValueError(
                    "invalid trustobject-current symlink in factory-data directory"
                ) from exc
            if target == factory_root or not target.is_relative_to(factory_root):
                fail("trustobject-current symlink escapes factory-data directory")
            target_st = os.lstat(target)
            if not stat.S_ISREG(target_st.st_mode):
                fail("trustobject-current symlink target is not a regular file")
            resolved_entry = target
        elif not stat.S_ISREG(entry_st.st_mode):
            fail(f"factory-data entry is not a regular file: {name}")

        if is_cal:
            suffix = name[5:]
            if not suffix or len(suffix) > SUFFIX_MAX:
                fail("malformed calibration record suffix length")
            calibrations.append((resolved_entry, prefix_bytes, suffix))
        elif is_root:
            suffix = name[5:]
            if not suffix or len(suffix) > SUFFIX_MAX:
                fail("malformed MSRk record suffix length")
            roots.append((resolved_entry, suffix))
        elif is_seal:
            suffix = name[len("seal-") :]
            if not suffix or len(suffix) > SUFFIX_MAX:
                fail("malformed seal-* manifest suffix length")
            seals.append(resolved_entry)
        elif name == "trustobject-current":
            current_trust = resolved_entry
        else:
            hex_part = name[len("trustobject-") :]
            if not TRUSTOBJECT_HEX_RE.fullmatch(hex_part):
                fail("malformed trustobject-* digest filename")
            digest = bytes.fromhex(hex_part)
            if len(named_bundles) >= BUNDLES_MAX:
                fail("ambiguous factory-data directory: too many trustobject-* bundles")
            named_bundles.append((resolved_entry, digest))

    if not calibrations:
        fail("missing FSC2-*/FSCl-* calibration record in factory-data directory")
    if len(calibrations) > 1:
        fail("ambiguous factory-data directory: multiple FSC2-*/FSCl-* calibration records")
    if not roots:
        fail("missing MSRk-* sensor root key record in factory-data directory")
    if len(roots) > 1:
        fail("ambiguous factory-data directory: multiple MSRk-* sensor root key records")

    cal_path, cal_kind, cal_suffix = calibrations[0]
    root_path, root_suffix = roots[0]
    if cal_suffix != root_suffix:
        fail("sensor suffix mismatch between MSRk-* and calibration record")

    suffix_upper = cal_suffix.upper()
    if suffix_upper != sensor_prefix and not suffix_upper.startswith(f"{sensor_prefix}-"):
        fail(
            f"IODeviceTree mesa sensor-id {sensor_id!r} ({sensor_prefix}) "
            "does not match factory record sensor prefix"
        )

    sealing_cache: tuple[bytes, bytes] | None = None

    def get_sealing() -> tuple[bytes, bytes]:
        nonlocal sealing_cache
        if sealing_cache is None:
            sealing_cache = _read_sealing_records(seals, current_trust, named_bundles)
        return sealing_cache

    cal_raw = _read_bounded_file(cal_path)
    cal_outer = _der_whole_seq(cal_raw)
    cal_children = _der_children(cal_raw, cal_outer)
    if not cal_children:
        fail("malformed calibration DER record")
    cal_first = _der_ia5_text(cal_raw, cal_children[0])
    if cal_first == b"comb":
        validate_combined_fdr_record(cal_raw, (cal_kind,))
        mesacal_bytes = cal_raw
        resealed_calibration = False
    elif cal_first == b"IMG4":
        if cal_kind not in STANDALONE_CALIBRATION_KINDS:
            fail(
                f"unexpected standalone IMG4 calibration record for "
                f"{cal_kind.decode('ascii')}"
            )
        cal_im4p = _extract_img4_im4p(cal_raw, cal_outer, (cal_kind,))
        seal, trust = get_sealing()
        mesacal_bytes = _reseal_im4p(cal_im4p, seal, trust, (cal_kind,))
        resealed_calibration = True
    else:
        fail("malformed calibration DER record: expected 'comb' or 'IMG4'")

    root_raw = _read_bounded_file(root_path)
    root_outer = _der_whole_seq(root_raw)
    root_im4p = _extract_img4_im4p(root_raw, root_outer, ROOT_KEY_KINDS)
    seal, trust = get_sealing()
    msrk_bytes = _reseal_im4p(root_im4p, seal, trust, ROOT_KEY_KINDS)

    if output_dir.is_symlink():
        fail(f"refusing symlink output directory: {output_dir}")
    if output_dir.exists() and not output_dir.is_dir():
        fail(f"output path is not a regular directory: {output_dir}")
    output_dir.mkdir(parents=True, exist_ok=True)
    if output_dir.is_symlink() or not output_dir.is_dir():
        fail(f"output path is not a regular directory: {output_dir}")

    msrk_dst = output_dir / "msrk-j704.bin"
    mesacal_dst = output_dir / "mesacal-j704.bin"
    _check_output_target_safe(msrk_dst)
    _check_output_target_safe(mesacal_dst)

    # Atomic 0600 pure-byte writes avoid macOS xattrs, symlinks, and world-readable modes.
    _write_atomic_private(msrk_dst, msrk_bytes)
    _write_atomic_private(mesacal_dst, mesacal_bytes)

    msrk_sha256 = _sha256_hex(msrk_bytes)
    mesacal_sha256 = _sha256_hex(mesacal_bytes)
    if (
        _sha256_hex(_read_bounded_file(msrk_dst, max_bytes=max(RECORD_MAX, len(msrk_bytes))))
        != msrk_sha256
    ):
        fail(f"write verification failed for {msrk_dst}")
    if (
        _sha256_hex(
            _read_bounded_file(mesacal_dst, max_bytes=max(RECORD_MAX, len(mesacal_bytes)))
        )
        != mesacal_sha256
    ):
        fail(f"write verification failed for {mesacal_dst}")

    return {
        "board_tag": "j704",
        "sensor_id": sensor_id,
        "sensor_prefix": sensor_prefix,
        "resealed_calibration": resealed_calibration,
        "msrk_path": msrk_dst,
        "msrk_bytes": len(msrk_bytes),
        "msrk_sha256": msrk_sha256,
        "mesacal_path": mesacal_dst,
        "mesacal_bytes": len(mesacal_bytes),
        "mesacal_sha256": mesacal_sha256,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Extract unit-matched J704 (MacBook Pro M5) Touch ID FDR3 MSRk and "
            "calibration records from macOS without sudo."
        )
    )
    parser.add_argument(
        "-o",
        "--output",
        type=pathlib.Path,
        required=True,
        help="Destination directory for msrk-j704.bin and mesacal-j704.bin.",
    )
    parser.add_argument(
        "--factory-dir",
        type=pathlib.Path,
        default=DEFAULT_FACTORY_DIR,
        help=f"macOS factory-data directory (default: {DEFAULT_FACTORY_DIR})",
    )
    args = parser.parse_args(argv)

    try:
        result = extract_mesa_calibration(
            output_dir=args.output,
            factory_dir=args.factory_dir,
        )
    except (
        ValueError,
        OSError,
        subprocess.CalledProcessError,
        subprocess.TimeoutExpired,
        plistlib.InvalidFileException,
    ) as exc:
        print(f"ERROR: J704 Touch ID extraction failed: {exc}", file=sys.stderr)
        return 2

    mode = "resealed-comb" if result["resealed_calibration"] else "precombined-comb"
    print(f"J704 (Mac17,2) Touch ID FDR3 bundle extracted to: {args.output}")
    print(
        f"  Sensor      : mesa {result['sensor_id']} ({result['sensor_prefix']}), "
        f"board_tag={result['board_tag']}, mode={mode}"
    )
    print(
        f"  msrk-j704   : {result['msrk_bytes']} B | sha256={result['msrk_sha256']}"
    )
    print(
        f"  mesacal-j704: {result['mesacal_bytes']} B | sha256={result['mesacal_sha256']}"
    )
    print(
        "Note: msrk-j704.bin and mesacal-j704.bin are per-Mac biometric "
        "factory records; do not share or commit them."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
