#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Prove the telemetry decoder still matches the driver's C struct.

The decoder generates its layout by compiling offsetof()/sizeof() against
`common/display/AppleDisplayStartTelemetry.h`, so it cannot drift from
the struct silently. What CAN still go wrong, and what this suite pins:

  * the header parse missing a field or an enum value (compared here against
    an independent regex over the same header),
  * the packed layout disagreeing with the compiler (padding),
  * a FOREIGN record -- wrong version or size -- being decoded as fact.
    Measured on J414s 2026-08-06: the guest holds a version 10, 552-byte
    record written by the pre-repo "0.4.12.0" lineage under the same value
    name. The decoder must refuse a verdict on it, label every field
    unverified, and exit nonzero,
  * the STATUS_NOT_SUPPORTED initializer sentinel (0xC00000BB) being
    rendered as a measured failure instead of "this stage never recorded"
    (AppleDisplay.c, AppleDisplayInitializeStartTelemetry).
"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import re
import struct
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
HEADER = REPO / "common/display/AppleDisplayStartTelemetry.h"
DECODER = REPO / "tools/decode-apple-display-start-telemetry.py"

_spec = importlib.util.spec_from_file_location("aurora_display_telemetry", DECODER)
assert _spec is not None and _spec.loader is not None
decoder = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(decoder)

C_TO_STRUCT = {"uint32_t": "I", "int32_t": "i", "uint64_t": "Q"}


def header_fields() -> list[tuple[str, str]]:
    text = HEADER.read_text()
    body = re.search(
        r"struct apple_display_start_telemetry_v1\s*\{(.*?)\};", text, re.S
    )
    assert body is not None, "telemetry struct not found in the header"
    fields = []
    for ctype, name in re.findall(
        r"\b(uint32_t|int32_t|uint64_t)\s+(\w+)\s*;", body.group(1)
    ):
        fields.append((name, C_TO_STRUCT[ctype]))
    return fields


def packed_record(**overrides) -> bytes:
    values = {name: 0 for name, _code in decoder.FIELDS}
    values["signature"] = decoder.SIGNATURE
    values["version"] = decoder.VERSION
    values["size"] = decoder.expected_size()
    values.update(overrides)
    layout = "<" + "".join(code for _name, code in decoder.FIELDS)
    return struct.pack(layout, *[values[name] for name, _code in decoder.FIELDS])


def run_report(record: dict) -> tuple[int, str]:
    out = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
        code = decoder.report(record)
    return code, out.getvalue()


class TelemetryDecoder(unittest.TestCase):
    def test_field_order_matches_the_header(self) -> None:
        self.assertEqual(list(decoder.FIELDS), header_fields())

    def test_layout_is_compiler_generated_and_matches_the_header_assert(self) -> None:
        text = HEADER.read_text()
        match = re.search(
            r"sizeof\(struct apple_display_start_telemetry_v1\)\s*==\s*(\d+)u", text
        )
        self.assertIsNotNone(match)
        self.assertEqual(decoder.expected_size(), int(match.group(1)))
        # The compiled offsets must cover every parsed field, and the packed
        # layout must reach the compiled size (no hidden padding).
        offsets, size = decoder.layout()
        self.assertEqual(set(offsets), {name for name, _ in decoder.FIELDS})
        layout = "<" + "".join(code for _name, code in decoder.FIELDS)
        self.assertEqual(struct.calcsize(layout), size)
        # Spot-pin the two offsets a shifted decode would corrupt first.
        self.assertEqual(offsets["signature"], 0)
        self.assertEqual(offsets["version"], 4)

    def test_signature_version_and_stage_names_match_the_header(self) -> None:
        text = HEADER.read_text()
        signature = re.search(r"SIGNATURE\s+UINT32_C\(0x([0-9A-Fa-f]+)\)", text)
        self.assertIsNotNone(signature)
        self.assertEqual(decoder.SIGNATURE, int(signature.group(1), 16))
        version = re.search(r"TELEMETRY_VERSION\s+(\d+)u", text)
        self.assertIsNotNone(version)
        self.assertEqual(decoder.VERSION, int(version.group(1)))
        # Every stage enumerator in the header must be named by the decoder,
        # or a run will report a stage number with no meaning attached.
        for name, value in re.findall(
            r"APPLE_DISPLAY_START_STAGE_(\w+)\s*=\s*(\d+)", text
        ):
            self.assertEqual(decoder.STAGES.get(int(value)), name)

    def test_round_trip_of_a_successful_start(self) -> None:
        blob = packed_record(
            stage=next(v for v, n in decoder.STAGES.items() if n == "COMPLETE"),
            source=1,
            flags=0x1,
            physical_address=0x8000_0000,
            width=3024,
            height=1964,
            pitch=12096,
        )
        record = decoder.decode(blob)
        self.assertEqual(decoder.STAGES[record["stage"]], "COMPLETE")
        self.assertEqual(record["width"], 3024)
        self.assertEqual(record["pitch"], 12096)
        self.assertEqual(record["physical_address"], 0x8000_0000)
        code, text = run_report(record)
        self.assertEqual(code, 0)
        self.assertIn("COMPLETE", text)

    def test_negative_ntstatus_survives_as_a_status(self) -> None:
        # The status fields are int32_t; a failure like 0xC0000225 is negative
        # when read as signed, and must still print as the right NTSTATUS.
        blob = packed_record(stage=4, terminal_status=-1073741275)
        record = decoder.decode(blob)
        self.assertEqual(record["terminal_status"] & 0xFFFFFFFF, 0xC0000225)
        self.assertIn(
            "STATUS_NOT_FOUND", decoder.status_text(record["terminal_status"])
        )

    def test_not_supported_is_the_never_recorded_sentinel(self) -> None:
        # AppleDisplayInitializeStartTelemetry seeds every per-stage status
        # with STATUS_NOT_SUPPORTED; rendering that as a measured failure
        # would send an investigation at the wrong subsystem.
        rendered = decoder.status_text(-1073741637, "initial_black_status")
        self.assertIn("NOT RECORDED", rendered)
        # The same value in terminal_status is NOT a sentinel and must render
        # as the plain NTSTATUS.
        self.assertIn(
            "STATUS_NOT_SUPPORTED", decoder.status_text(-1073741637, None)
        )

    def test_reg_query_capture_is_parsed(self) -> None:
        blob = packed_record(
            stage=next(v for v, n in decoder.STAGES.items() if n == "COMPLETE"),
            source=2,
            width=3024,
        )
        capture = (
            "\r\nHKEY_LOCAL_MACHINE\\SYSTEM\\...\\Device Parameters\r\n"
            "    AppleDisplayStartTelemetryV1    REG_BINARY    "
            + blob.hex().upper()
            + "\r\n\r\n"
        )
        record = decoder.decode(decoder.extract_hex(capture))
        self.assertEqual(decoder.STAGES[record["stage"]], "COMPLETE")
        self.assertEqual(record["source"], 2)

    def test_known_repo_v2_prefix_remains_decodable(self) -> None:
        # AppleDisplay 0.5.3.0 wrote the exact first 160 bytes of v3.  Keep
        # those failed-start records usable while honestly reporting that the
        # two post-RTKit statuses had not been added yet.
        blob = bytearray(
            packed_record(stage=8, source=2, terminal_status=0x103)[:160]
        )
        struct.pack_into("<I", blob, 4, 2)
        struct.pack_into("<I", blob, 8, 160)
        record = decoder.decode(bytes(blob))
        self.assertNotIn("dcp_takeover_status", record)
        code, text = run_report(record)
        self.assertEqual(code, 1)
        self.assertIn("known repo legacy record v2/160", text)
        self.assertIn("takeover_status           : NOT PRESENT", text)
        self.assertIn("OUTCOME NOT RECORDED", text)
        self.assertIn("ownership is UNKNOWN", text)
        self.assertNotIn("FOREIGN RECORD", text)

    def test_v3_prints_exact_takeover_and_cleanup_statuses(self) -> None:
        blob = packed_record(
            stage=8,
            source=2,
            terminal_status=-2147483631,  # 0x80000011 STATUS_DEVICE_BUSY
            dcp_takeover_status=-1073741637,  # 0xC00000BB sentinel
            dcp_cleanup_status=-2147483631,
        )
        record = decoder.decode(blob)
        code, text = run_report(record)
        self.assertEqual(code, 1)
        self.assertIn("takeover_status", text)
        self.assertIn("cleanup_status", text)
        self.assertIn("0x80000011", text)

    def test_v5_prints_dcpep_readiness_and_exact_transcript(self) -> None:
        first = (4 << 32) | 2  # Msg, CB context, truncated four-byte frame.
        blob = packed_record(
            stage=11,
            source=2,
            terminal_status=0,
            dcp_boot_stage=12,
            dcp_takeover_active=1,
            dcpep_ready=0,
            dcpep_init_status=-1073741434,  # 0xC0000186 protocol error
            dcpep_core_status=-185,
            dcpep_init_poll_count=3,
            dcpep_init_elapsed_us=200,
            dcpep_shmem_dva=0x10012340000,
            dcpep_set_shmem_payload=0x100123400000000,
            dcpep_first_payload=first,
            dcpep_last_payload=first,
            dcpep_init_message_count=1,
        )
        record = decoder.decode(blob)
        code, text = run_report(record)
        self.assertEqual(code, 0)
        self.assertIn("dcpep ready          : 0", text)
        self.assertIn("STATUS_DEVICE_PROTOCOL_ERROR", text)
        self.assertIn("ASI_DCP_DCPEP_RUNTIME_ERR_RANGE", text)
        self.assertIn("type=Msg ctx=0", text)
        self.assertIn("len=0x4", text)

    def test_known_repo_v4_prefix_remains_decodable(self) -> None:
        blob = bytearray(packed_record(stage=11, source=2)[:176])
        struct.pack_into("<I", blob, 4, 4)
        struct.pack_into("<I", blob, 8, 176)
        record = decoder.decode(bytes(blob))
        self.assertIn("dcpep_ready", record)
        self.assertIn("dcpep_init_status", record)
        self.assertNotIn("dcpep_core_status", record)
        code, text = run_report(record)
        self.assertEqual(code, 0)
        self.assertIn("known repo legacy record v4/176", text)
        self.assertNotIn("dcpep core status", text)

    def test_known_repo_v3_prefix_remains_decodable(self) -> None:
        blob = bytearray(packed_record(stage=11, source=2)[:168])
        struct.pack_into("<I", blob, 4, 3)
        struct.pack_into("<I", blob, 8, 168)
        record = decoder.decode(bytes(blob))
        self.assertNotIn("dcpep_ready", record)
        self.assertNotIn("dcpep_init_status", record)
        code, text = run_report(record)
        self.assertEqual(code, 0)
        self.assertIn("known repo legacy record v3/168", text)
        self.assertIn("dcpep_init_status         : NOT PRESENT", text)

    def test_short_record_is_rejected(self) -> None:
        with self.assertRaises(SystemExit):
            decoder.decode(b"\x00" * 8)

    def test_truncated_record_reports_not_present_not_zero(self) -> None:
        # Cut the record after the status block: the scanout fields must be
        # missing from the decode, never fabricated as zero.
        blob = packed_record(stage=6, width=3024)[:56]
        record = decoder.decode(blob)
        self.assertIn("stage", record)
        self.assertNotIn("physical_address", record)
        self.assertNotIn("width", record)

    def test_foreign_version_gets_no_verdict_and_nonzero_exit(self) -> None:
        # The exact shape measured on J414s 2026-08-06: version 10, declared
        # size 552, written by the pre-repo 0.4.12.0 lineage. The decoder
        # must refuse to interpret it, and must say the record's survival
        # implicates the running binary rather than the record's contents.
        blob = packed_record(version=10, size=552, stage=14, source=1)
        record = decoder.decode(blob)
        code, text = run_report(record)
        self.assertEqual(code, 3)
        self.assertIn("FOREIGN RECORD", text)
        self.assertIn("UNVERIFIED", text)
        self.assertIn("VERDICT: none", text)
        self.assertNotIn("driver owns the Windows-side scanout", text)

    def test_wrong_size_alone_is_also_foreign(self) -> None:
        blob = packed_record(size=104)
        record = decoder.decode(blob)
        code, text = run_report(record)
        self.assertEqual(code, 3)
        self.assertIn("FOREIGN RECORD", text)

    def test_record_is_located_by_signature_not_assumed_at_zero(self) -> None:
        blob = b"\xEE" * 7 + packed_record(stage=2)
        record = decoder.decode(blob)
        self.assertEqual(record["stage"], 2)


if __name__ == "__main__":
    unittest.main()
