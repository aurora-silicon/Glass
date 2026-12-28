#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AppleDisplay's one-shot ADSC/ADTC mode-set census records."""

from __future__ import annotations

import argparse
import binascii
import hashlib
import re
import struct
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
HEADER = REPO / "common/display/AppleDisplayModeSetCensus.h"
HEADER_TEXT = HEADER.read_text()

KINDS = {
    "source": {
        "struct": "apple_display_source_mode_census_v1",
        "signature_define": "APPLE_DISPLAY_SOURCE_MODE_CENSUS_SIGNATURE",
        "value": "AppleDisplaySourceModeCensusV1",
        "mask_prefix": "APPLE_DISPLAY_SOURCE_MISMATCH_",
        "mask_fields": (
            "rejected_mismatch_mask_or",
            "first_rejected_mismatch_mask",
        ),
    },
    "target": {
        "struct": "apple_display_target_mode_census_v1",
        "signature_define": "APPLE_DISPLAY_TARGET_MODE_CENSUS_SIGNATURE",
        "value": "AppleDisplayTargetModeCensusV1",
        "mask_prefix": "APPLE_DISPLAY_TARGET_MISMATCH_",
        "mask_fields": (
            "rejected_exact_mismatch_mask_or",
            "rejected_legacy_mismatch_mask_or",
            "first_rejected_exact_mismatch_mask",
            "first_rejected_legacy_mismatch_mask",
        ),
    },
}


def _define_value(name: str) -> int:
    match = re.search(
        rf"^#define\s+{re.escape(name)}\s+(?:\\\s*)?(?:UINT32_C\()?"
        r"(0x[0-9A-Fa-f]+|\d+)(?:\))?",
        HEADER_TEXT,
        re.MULTILINE,
    )
    if match is None:
        raise SystemExit(f"missing numeric define {name} in {HEADER}")
    return int(match.group(1), 0)


VERSION = _define_value("APPLE_DISPLAY_MODE_SET_CENSUS_VERSION")


def struct_fields(name: str) -> tuple[str, ...]:
    body = re.search(rf"struct\s+{re.escape(name)}\s*\{{(.*?)\}};",
                     HEADER_TEXT, re.S)
    if body is None:
        raise SystemExit(f"missing struct {name} in {HEADER}")
    return tuple(re.findall(r"\buint32_t\s+(\w+)\s*;", body.group(1)))


def mask_definitions(prefix: str) -> dict[int, str]:
    masks: dict[int, str] = {}
    for suffix, value in re.findall(
        rf"^#define\s+{re.escape(prefix)}(\w+)\s+UINT32_C\((0x[0-9A-Fa-f]+)\)",
        HEADER_TEXT,
        re.MULTILINE,
    ):
        masks[int(value, 0)] = suffix
    if not masks:
        raise SystemExit(f"no mask definitions with prefix {prefix}")
    return masks


for _kind, _info in KINDS.items():
    _info["signature"] = _define_value(str(_info["signature_define"]))
    _info["fields"] = struct_fields(str(_info["struct"]))
    _info["size"] = 4 * len(_info["fields"])
    _info["masks"] = mask_definitions(str(_info["mask_prefix"]))


def extract_hex(text: str) -> bytes:
    for info in KINDS.values():
        match = re.search(
            re.escape(str(info["value"])) + r"\s+REG_BINARY\s+([0-9A-Fa-f]+)",
            text,
        )
        if match:
            return binascii.unhexlify(match.group(1))
    cleaned = text
    for info in KINDS.values():
        cleaned = re.sub(re.escape(str(info["value"])), " ", cleaned,
                         flags=re.IGNORECASE)
    cleaned = re.sub(r"(?i)REG_BINARY|0x", " ", cleaned)
    digits = re.sub(r"[^0-9A-Fa-f]", "", cleaned)
    if len(digits) < 24:
        raise SystemExit(f"found {len(digits) // 2} bytes of hex; need at least 12")
    if len(digits) % 2:
        raise SystemExit("hex input has an odd number of digits")
    return binascii.unhexlify(digits)


def decode(blob: bytes) -> tuple[str, dict[str, int]]:
    hits: list[tuple[int, str]] = []
    for kind, info in KINDS.items():
        offset = blob.find(struct.pack("<I", int(info["signature"])))
        if offset >= 0:
            hits.append((offset, kind))
    if not hits:
        raise SystemExit("neither ADSC nor ADTC signature appears in the input")
    base, kind = min(hits)
    info = KINDS[kind]
    fields = info["fields"]
    body = blob[base:]
    record: dict[str, int] = {}
    for index, name in enumerate(fields):
        offset = index * 4
        if offset + 4 <= len(body):
            record[str(name)] = struct.unpack_from("<I", body, offset)[0]
    if "size" not in record:
        raise SystemExit("record is too short to contain its size")
    return kind, record


def mask_text(kind: str, value: int) -> str:
    masks = KINDS[kind]["masks"]
    names = [str(name) for bit, name in sorted(masks.items()) if value & int(bit)]
    known = 0
    for bit in masks:
        known |= int(bit)
    if value & ~known:
        names.append(f"UNKNOWN(0x{value & ~known:08X})")
    return f"0x{value:08X} {'|'.join(names) if names else 'NONE'}"


def report(kind: str, record: dict[str, int], provenance: str = "") -> int:
    info = KINDS[kind]
    expected_size = int(info["size"])
    if provenance:
        print(provenance)
    foreign = (record.get("version") != VERSION or
               record.get("size") != expected_size)
    if foreign:
        print(
            f"FOREIGN {kind.upper()} RECORD: version={record.get('version')} "
            f"size={record.get('size')}; this tree expects version={VERSION} "
            f"size={expected_size}. No interpretation is safe."
        )
        return 3

    print()
    for name in info["fields"]:
        field = str(name)
        if field not in record:
            rendered = "NOT PRESENT"
        elif field in info["mask_fields"]:
            rendered = mask_text(kind, record[field])
        elif field == "signature":
            rendered = f"0x{record[field]:08X} '{'ADSC' if kind == 'source' else 'ADTC'}'"
        elif "additional_signal_info" in field:
            rendered = f"0x{record[field]:08X}"
        else:
            rendered = str(record[field])
        print(f"  {field:<47}: {rendered}")

    if kind == "target" and record.get("rejected_modes", 0):
        rate = ((record.get("first_rejected_pixel_rate_high", 0) << 32) |
                record.get("first_rejected_pixel_rate_low", 0))
        print(f"  {'first_rejected_pixel_rate_64':<47}: {rate} (0x{rate:X})")

    print()
    total = record.get("total_modes", 0)
    matched = record.get("matched_modes", 0)
    rejected = record.get("rejected_modes", 0)
    if total != matched + rejected:
        print("VERDICT: CORRUPT census: total != matched + rejected")
        return 2
    if rejected == 0:
        print(
            "VERDICT: no rejected mode captured in this StartDevice epoch "
            "(the driver publishes an empty record before DMM runs)."
        )
        return 0
    if kind == "source":
        first_mask = record.get("first_rejected_mismatch_mask", 0)
        print(
            f"VERDICT: first rejected source set had {total} modes: "
            f"{matched} matched, {rejected} rejected. First mismatch: "
            f"{mask_text(kind, first_mask)}"
        )
        if first_mask == 0:
            print("WARNING: matcher rejected a source whose diagnostic mask is zero.")
            return 2
    else:
        exact = record.get("first_rejected_exact_mismatch_mask", 0)
        legacy = record.get("first_rejected_legacy_mismatch_mask", 0)
        print(
            f"VERDICT: first rejected target set had {total} modes: "
            f"{matched} matched, {rejected} rejected. Versus exact: "
            f"{mask_text(kind, exact)}; versus legacy: {mask_text(kind, legacy)}"
        )
        if exact == 0 or legacy == 0:
            print("WARNING: matcher rejected a target equal to one accepted shape.")
            return 2
    return 1


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Decode an AppleDisplay source/target mode-set census REG_BINARY."
    )
    parser.add_argument("source", nargs="?", help="capture file, or '-' for stdin")
    parser.add_argument("--raw", action="store_true",
                        help="treat the input file as a raw binary blob")
    args = parser.parse_args()

    if args.source is None or args.source == "-":
        blob = extract_hex(sys.stdin.read())
        origin = "<stdin>"
    elif args.raw:
        blob = Path(args.source).read_bytes()
        origin = str(Path(args.source).resolve())
    else:
        data = Path(args.source).read_bytes()
        try:
            blob = extract_hex(data.decode("utf-8", errors="replace"))
        except SystemExit:
            if len(data) >= 12:
                blob = data
            else:
                raise
        origin = str(Path(args.source).resolve())

    kind, record = decode(blob)
    info = KINDS[kind]
    provenance = (
        f"input:  {len(blob)} bytes from {origin}\n"
        f"sha256: {hashlib.sha256(blob).hexdigest()}\n"
        f"record: {info['struct']}, {info['size']} bytes expected, version {VERSION}"
    )
    return report(kind, record, provenance)


if __name__ == "__main__":
    raise SystemExit(main())
