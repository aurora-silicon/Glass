#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Prove the runtime-telemetry decoder matches the driver's C struct and
that its verdict tree names the right broken link for the states that
matter -- above all the measured 2026-08-06 dark panel: start COMPLETE and
deliberately black, DWM/LogonUI compositing, and the question being which
of DMM-probe / commit / visibility / present is the first link that never
happened."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import re
import struct
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
HEADER = REPO / "common/display/AppleDisplayRuntimeTelemetry.h"
DECODER = REPO / "tools/decode-apple-display-runtime-telemetry.py"

_spec = importlib.util.spec_from_file_location("aurora_display_runtime", DECODER)
assert _spec is not None and _spec.loader is not None
decoder = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(decoder)

C_TO_STRUCT = {"uint32_t": "I", "int32_t": "i", "uint64_t": "Q"}


def header_fields() -> list[tuple[str, str]]:
    text = HEADER.read_text()
    body = re.search(
        r"struct apple_display_runtime_telemetry_v1\s*\{(.*?)\};", text, re.S
    )
    assert body is not None
    stripped = re.sub(r"/\*.*?\*/", " ", body.group(1), flags=re.S)
    return [
        (name, C_TO_STRUCT[ctype])
        for ctype, name in re.findall(
            r"\b(uint32_t|int32_t|uint64_t)\s+(\w+)\s*;", stripped
        )
    ]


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


S = None  # populated in setUpModule


def setUpModule() -> None:
    global S
    S = decoder.SAMPLED_BITS


class RuntimeTelemetryDecoder(unittest.TestCase):
    def test_field_order_matches_the_header(self) -> None:
        self.assertEqual(list(decoder.FIELDS), header_fields())

    def test_layout_matches_the_header_assert(self) -> None:
        text = HEADER.read_text()
        match = re.search(
            r"sizeof\(struct apple_display_runtime_telemetry_v1\)\s*==\s*(\d+)u",
            text,
        )
        self.assertIsNotNone(match)
        self.assertEqual(decoder.expected_size(), int(match.group(1)))
        layout = "<" + "".join(code for _name, code in decoder.FIELDS)
        self.assertEqual(struct.calcsize(layout), decoder.expected_size())
        offsets, _size = decoder.layout()
        self.assertEqual(offsets["signature"], 0)

    def test_every_sampled_bit_in_the_header_is_known(self) -> None:
        text = HEADER.read_text()
        for name, _v in re.findall(
            r"APPLE_DISPLAY_RUNTIME_SAMPLED_(\w+)\s+UINT32_C\((0x[0-9A-Fa-f]+)\)",
            text,
        ):
            self.assertIn(name, decoder.SAMPLED_BITS)
            self.assertIn(name, decoder.GROUPS, f"sampled bit {name} gates nothing")

    def test_group_members_exist_and_cover_all_measured_fields(self) -> None:
        field_names = {name for name, _code in decoder.FIELDS}
        gated = set()
        for group, members in decoder.GROUPS.items():
            for member in members:
                self.assertIn(member, field_names, f"{group} gates unknown {member}")
                gated.add(member)
        # Everything except the header and bookkeeping must be gated by a
        # sampled bit, or a zero in it is ambiguous -- the exact failure the
        # convention exists to prevent.
        ungated = field_names - gated - {
            "signature", "version", "size", "sampled",
            "publish_count", "publish_failures", "reserved0", "reserved1",
        }
        self.assertEqual(ungated, set(), f"fields without a sampled gate: {ungated}")

    def test_nothing_sampled_names_the_upstream(self) -> None:
        record = decoder.decode(packed_record())
        code, text = run_report(record)
        self.assertEqual(code, 2)
        self.assertIn("NOTHING SAMPLED", text)

    def test_unsampled_group_renders_not_sampled_not_zero(self) -> None:
        record = decoder.decode(packed_record(sampled=S["COMMIT"]))
        _code, text = run_report(record)
        # visibility group is unsampled: its zeros must not print as values.
        match = re.search(r"visibility_on_calls\s*:\s*(.+)", text)
        self.assertIsNotNone(match)
        self.assertIn("NOT SAMPLED", match.group(1))

    def test_the_dark_panel_state_names_visibility_as_the_missing_link(self) -> None:
        # The predicted state behind the measured black panel: DMM probed,
        # commit succeeded, visibility never called, presents dying on
        # not_visible.
        blob = packed_record(
            sampled=S["DMM"] | S["COMMIT"] | S["PRESENT_DROP"],
            query_child_relations_calls=1,
            query_child_status_calls=2,
            is_supported_vidpn_calls=3,
            enum_cofunc_calls=4,
            commit_calls=1,
            committed=1,
            present_calls=500,
            present_dropped_total=500,
            present_dropped_not_visible=500,
        )
        record = decoder.decode(blob)
        _code, text = run_report(record)
        self.assertIn("SetVidPnSourceVisibility: NOT SAMPLED", text)
        self.assertIn("dominant reason: not_visible", text)

    def test_driver_refusing_visibility_is_called_our_bug(self) -> None:
        blob = packed_record(
            sampled=S["VISIBILITY"],
            visibility_calls=3,
            visibility_on_calls=3,
            last_visibility_value=1,
            last_visibility_status=-1073741661,  # 0xC00000A3 DEVICE_NOT_READY
        )
        record = decoder.decode(blob)
        _code, text = run_report(record)
        self.assertIn("DRIVER REFUSED", text)
        self.assertIn("STATUS_DEVICE_NOT_READY", text)

    def test_flowing_pixels_shift_blame_to_scanout(self) -> None:
        blob = packed_record(
            sampled=S["VISIBILITY"] | S["PRESENT_BLIT"],
            visibility_calls=1,
            visibility_on_calls=1,
            last_visibility_value=1,
            source_visible=1,
            present_calls=1000,
            present_blits=1000,
            bytes_blitted_total=23768678400,
            last_present_bytes=23755776,
        )
        record = decoder.decode(blob)
        code, text = run_report(record)
        self.assertEqual(code, 0)
        self.assertIn("pixels ARE being written", text)
        self.assertIn("SCANOUT", text)

    def test_enum_fail_step_is_named_with_its_substatus(self) -> None:
        # The v2 field pair that turns "INVALID_FREQUENCY somewhere in ~12
        # calls" into a located failure.  15 = TARGET_ADD_MODE.
        blob = packed_record(
            sampled=S["DMM"],
            enum_cofunc_calls=4,
            last_enum_cofunc_status=-1071774966,  # 0xC01E030A
            enum_cofunc_fail_step=15,
            enum_cofunc_fail_substatus=-1071774966,
            target_native_add_status=-1071774966,
            target_fallback_add_status=0,
        )
        record = decoder.decode(blob)
        _code, text = run_report(record)
        self.assertIn("TARGET_ADD_MODE", text)
        self.assertIn("0xC01E030A", text)
        self.assertIn("accepts the sample shape and rejects", text)

    def test_j813_display_only_shape_is_named(self) -> None:
        # 0.7.1.0 on the J813 publishes only the KMDOD sample shape and records
        # the explicit slot as not attempted (STATUS_NOT_SUPPORTED).
        rejected = packed_record(
            sampled=S["DMM"],
            enum_cofunc_calls=1,
            target_native_add_status=-1073741637,  # 0xC00000BB
            target_fallback_add_status=-1071774966,  # 0xC01E030A
        )
        _code, text = run_report(decoder.decode(rejected))
        self.assertIn("rejected the KMDOD sample shape too", text)

    def test_target_assign_step_points_at_monitor_cofunctionality(self) -> None:
        blob = packed_record(
            sampled=S["DMM"],
            enum_cofunc_calls=4,
            enum_cofunc_fail_step=16,  # TARGET_ASSIGN
            enum_cofunc_fail_substatus=-1071774966,
        )
        record = decoder.decode(blob)
        _code, text = run_report(record)
        self.assertIn("TARGET_ASSIGN", text)
        self.assertIn("monitor cofunctionality", text)

    def test_hwcap_query_proves_color_conversion_contract(self) -> None:
        blob = packed_record(
            sampled=S["DMM"],
            query_vidpn_hwcap_calls=7,
            last_query_vidpn_hwcap_status=0,
            last_query_vidpn_hwcap_source_id=0,
            last_query_vidpn_hwcap_target_id=0,
            last_query_vidpn_hwcap_rotation=1,
            last_query_vidpn_hwcap_color_convert=1,
        )
        record = decoder.decode(blob)
        _code, text = run_report(record)
        self.assertIn("QueryVidPnHWCapability x7", text)
        self.assertIn("color-convert=1", text)

    def test_v4_pivot_cycle_is_visible(self) -> None:
        blob = packed_record(
            sampled=S["DMM"],
            enum_cofunc_calls=35,
            enum_pivot_source_calls=9,
            enum_pivot_target_calls=9,
            enum_pivot_scaling_calls=9,
            enum_pivot_rotation_calls=8,
            enum_last_pivot_type=4,
            enum_source_pinned_seen=17,
            enum_source_unpinned_seen=18,
            enum_source_rebuilds=9,
            enum_target_pinned_seen=18,
            enum_target_unpinned_seen=17,
            enum_target_rebuilds=8,
            enum_path_updates=17,
        )
        record = decoder.decode(blob)
        _code, text = run_report(record)
        self.assertIn("enum_last_pivot_type", text)
        self.assertIn("4 ROTATION", text)
        self.assertIn("Enum pivots: source=9, target=9, scaling=9, rotation=8", text)
        self.assertIn("source pinned/unpinned/rebuilt=17/18/9", text)

    def test_foreign_version_gets_no_verdict(self) -> None:
        record = decoder.decode(packed_record(version=9, size=300))
        code, text = run_report(record)
        self.assertEqual(code, 3)
        self.assertIn("FOREIGN RECORD", text)
        self.assertIn("VERDICT: none", text)

    def test_record_is_located_by_signature(self) -> None:
        blob = b"\xAB" * 11 + packed_record(sampled=S["COMMIT"], commit_calls=7)
        record = decoder.decode(blob)
        self.assertEqual(record["commit_calls"], 7)

    def test_reg_query_capture_is_parsed(self) -> None:
        blob = packed_record(sampled=S["COMMIT"], commit_calls=5)
        capture = (
            "\r\nHKEY_LOCAL_MACHINE\\SYSTEM\\...\\Device Parameters\r\n"
            "    AppleDisplayRuntimeTelemetryV1    REG_BINARY    "
            + blob.hex().upper()
            + "\r\n\r\n"
        )
        record = decoder.decode(decoder.extract_hex(capture))
        self.assertEqual(record["commit_calls"], 5)


if __name__ == "__main__":
    unittest.main()
