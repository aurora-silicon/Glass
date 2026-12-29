#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AppleDisplay's runtime-telemetry REG_BINARY record ("ADRT").

The driver publishes this record to `AppleDisplayRuntimeTelemetryV1` under
`PLUGPLAY_REGKEY_DEVICE` -- the `Device Parameters` subkey of the PnP
hardware key, beside the start record:

    HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\NTAS0070\\<instance>\\Device Parameters

It answers the question start telemetry cannot: after StartDevice painted
the framebuffer black by design and left SourceVisible FALSE, what did
dxgkrnl do next?  Did it probe the child, build and commit a VidPN, turn
visibility on, and are presents reaching the blit or dying in the silent
drop gate (which returns STATUS_SUCCESS by WDDM contract)?

Same discipline as decode-apple-display-start-telemetry.py:

  * layout compiled from the header via offsetof()/sizeof(), never written
    down here;
  * record located by signature, never assumed at byte 0;
  * fields beyond the buffer report NOT PRESENT, never zero;
  * a group whose `sampled` bit is clear reports NOT SAMPLED -- its zeros
    were never written by anyone;
  * a record with a foreign version or size gets no verdict and a nonzero
    exit.

The verdict walks the chain in causal order -- DMM probe, commit,
visibility, present -- and names the FIRST broken link, because every later
symptom follows from it.
"""

from __future__ import annotations

import argparse
import binascii
import hashlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
HEADER = REPO / "common/display/AppleDisplayRuntimeTelemetry.h"
STRUCT = "apple_display_runtime_telemetry_v1"
VALUE_NAME = "AppleDisplayRuntimeTelemetryV1"

_HEADER_TEXT = HEADER.read_text()

FORMATS = {
    "uint64_t": ("<Q", 8),
    "int64_t": ("<q", 8),
    "uint32_t": ("<I", 4),
    "int32_t": ("<i", 4),
}


def _parse_define(pattern: str) -> int:
    match = re.search(pattern, _HEADER_TEXT)
    if match is None:
        raise SystemExit(f"header no longer matches {pattern!r}")
    return int(match.group(1), 0)


SIGNATURE = _parse_define(
    r"APPLE_DISPLAY_RUNTIME_TELEMETRY_SIGNATURE\s+UINT32_C\((0x[0-9A-Fa-f]+)\)"
)
VERSION = _parse_define(r"APPLE_DISPLAY_RUNTIME_TELEMETRY_VERSION\s+(\d+)u")


def _parse_struct_fields() -> tuple[tuple[str, str], ...]:
    body = re.search(r"struct %s\s*\{(.*?)\};" % STRUCT, _HEADER_TEXT, re.S)
    if body is None:
        raise SystemExit(f"struct {STRUCT} not found in {HEADER}")
    text = re.sub(r"/\*.*?\*/", " ", body.group(1), flags=re.S)
    fields = []
    for ctype, name in re.findall(
        r"\b(uint64_t|int64_t|uint32_t|int32_t)\s+(\w+)\s*;", text
    ):
        fields.append((name, FORMATS[ctype][0].lstrip("<")))
    return tuple(fields)


def _parse_sampled_bits() -> dict[str, int]:
    bits = {}
    for name, value in re.findall(
        r"APPLE_DISPLAY_RUNTIME_SAMPLED_(\w+)\s+UINT32_C\((0x[0-9A-Fa-f]+)\)",
        _HEADER_TEXT,
    ):
        bits[name] = int(value, 0)
    return bits


def _parse_enum_steps() -> dict[int, str]:
    steps = {}
    for name, value in re.findall(
        r"APPLE_DISPLAY_ENUM_STEP_(\w+)\s+(\d+)u", _HEADER_TEXT
    ):
        steps[int(value)] = name
    return steps


FIELDS = _parse_struct_fields()
SAMPLED_BITS = _parse_sampled_bits()
ENUM_STEPS = _parse_enum_steps()

STATUS_NAMES = {
    0x00000000: "STATUS_SUCCESS",
    0x00000103: "STATUS_PENDING",
    0xC000000D: "STATUS_INVALID_PARAMETER",
    0xC0000001: "STATUS_UNSUCCESSFUL",
    0xC0000002: "STATUS_NOT_IMPLEMENTED",
    0xC0000010: "STATUS_INVALID_DEVICE_REQUEST",
    0xC000009A: "STATUS_INSUFFICIENT_RESOURCES",
    0xC00000BB: "STATUS_NOT_SUPPORTED",
    0xC0000225: "STATUS_NOT_FOUND",
    0xC0000184: "STATUS_INVALID_DEVICE_STATE",
    0xC00000A3: "STATUS_DEVICE_NOT_READY",
    0xC0000120: "STATUS_CANCELLED",
    0xC0000005: "STATUS_ACCESS_VIOLATION",
    0xC0000388: "STATUS_DEVICE_CONFIGURATION_ERROR",
    0xC0000185: "STATUS_IO_DEVICE_ERROR",
    0xC00000B5: "STATUS_IO_TIMEOUT",
    0xC0000186: "STATUS_DEVICE_PROTOCOL_ERROR",
    0xC0000469: "STATUS_DEVICE_HARDWARE_ERROR",
}

# field name -> sampled-bit name gating it.  Ungated fields (header, publish
# bookkeeping) are always rendered.
GROUPS = {
    "COMMIT": (
        "commit_calls",
        "commit_failures",
        "last_commit_status",
        "committed",
        "committed_source_id",
    ),
    "VISIBILITY": (
        "visibility_calls",
        "visibility_on_calls",
        "visibility_off_calls",
        "last_visibility_status",
        "last_visibility_value",
        "source_visible",
    ),
    "PRESENT_BLIT": (
        "present_blits",
        "present_failures",
        "last_present_status",
        "last_present_fullscreen",
        "last_present_dirty_rects",
        "last_present_moves",
        "last_present_rect_left",
        "last_present_rect_top",
        "last_present_rect_right",
        "last_present_rect_bottom",
        "bytes_blitted_total",
        "last_present_bytes",
    ),
    "PRESENT_DROP": (
        "present_dropped_total",
        "present_dropped_not_started",
        "present_dropped_not_committed",
        "present_dropped_not_visible",
        "present_dropped_no_framebuffer",
        "present_dropped_wrong_source",
    ),
    "PRESENT_REJECT": ("present_rejected_bpp",),
    # present_calls increments on every DDI entry and is then accounted to
    # exactly one of blit/drop/reject, so it is sampled iff ANY of the three
    # present bits is set.
    "PRESENT_ANY": ("present_calls",),
    "DMM": (
        "is_supported_vidpn_calls",
        "last_is_supported_vidpn_status",
        "is_supported_vidpn_no",
        "enum_cofunc_calls",
        "last_enum_cofunc_status",
        "recommend_monitor_modes_calls",
        "last_recommend_monitor_modes_status",
        "update_active_path_calls",
        "last_update_active_path_status",
        "query_child_relations_calls",
        "query_child_status_calls",
        "query_device_descriptor_calls",
        "last_query_device_descriptor_status",
        "enum_cofunc_fail_step",
        "enum_cofunc_fail_substatus",
        "target_native_add_status",
        "target_fallback_add_status",
        "query_vidpn_hwcap_calls",
        "last_query_vidpn_hwcap_status",
        "last_query_vidpn_hwcap_source_id",
        "last_query_vidpn_hwcap_target_id",
        "last_query_vidpn_hwcap_rotation",
        "last_query_vidpn_hwcap_color_convert",
        "recommend_functional_calls",
        "last_recommend_functional_status",
        "enum_pivot_uninitialized_calls",
        "enum_pivot_source_calls",
        "enum_pivot_target_calls",
        "enum_pivot_scaling_calls",
        "enum_pivot_rotation_calls",
        "enum_pivot_no_pivot_calls",
        "enum_last_pivot_type",
        "enum_last_pivot_source_id",
        "enum_last_pivot_target_id",
        "enum_paths_seen",
        "enum_last_path_source_id",
        "enum_last_path_target_id",
        "enum_source_pinned_seen",
        "enum_source_unpinned_seen",
        "enum_source_rebuilds",
        "enum_target_pinned_seen",
        "enum_target_unpinned_seen",
        "enum_target_rebuilds",
        "enum_path_updates",
        "enum_last_scaling",
        "enum_last_scaling_support_before",
        "enum_last_scaling_support_after",
        "enum_last_rotation",
        "enum_last_rotation_support_before",
        "enum_last_rotation_support_after",
        "enum_last_target_color_basis",
    ),
    "BRIGHTNESS": (
        "brightness_interface_queries",
        "brightness_interface_rejections",
        "brightness_get_possible_calls",
        "brightness_get_calls",
        "brightness_set_calls",
        "brightness_set_failures",
        "last_brightness_status",
        "desired_brightness_percent",
        "desired_brightness_nits",
        "desired_brightness_dac",
        "applied_brightness_percent",
        "applied_brightness_nits",
        "applied_brightness_dac",
        "brightness_update_pending",
        "brightness_apply_count",
    ),
}

PIVOT_NAMES = {
    0: "UNINITIALIZED",
    1: "VIDPNSOURCE",
    2: "VIDPNTARGET",
    3: "SCALING",
    4: "ROTATION",
    5: "NOPIVOT",
}

_LAYOUT_CACHE: tuple[dict[str, int], int] | None = None


def layout() -> tuple[dict[str, int], int]:
    global _LAYOUT_CACHE
    if _LAYOUT_CACHE is not None:
        return _LAYOUT_CACHE
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if cc is None:
        raise SystemExit("no C compiler found; this decoder generates its layout")

    lines = [
        "#include <stdio.h>",
        "#include <stddef.h>",
        '#include "%s"' % HEADER,
        "int main(void){",
        '  printf("__size__ %%zu\\n", sizeof(struct %s));' % STRUCT,
    ]
    for name, _code in FIELDS:
        lines.append(
            '  printf("%s %%zu\\n", offsetof(struct %s, %s));'
            % (name, STRUCT, name)
        )
    lines.append("  return 0; }")

    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "layout.c"
        exe = Path(td) / "layout"
        src.write_text("\n".join(lines))
        result = subprocess.run(
            [cc, "-std=c11", "-o", str(exe), str(src)],
            capture_output=True,
            text=True,
        )
        if result.returncode != 0:
            raise SystemExit("layout probe failed to compile:\n" + result.stderr)
        out = subprocess.run([str(exe)], capture_output=True, text=True).stdout

    offsets: dict[str, int] = {}
    size = 0
    for line in out.splitlines():
        key, value = line.split()
        if key == "__size__":
            size = int(value)
        else:
            offsets[key] = int(value)
    packed = struct.calcsize("<" + "".join(code for _n, code in FIELDS))
    if packed != size:
        raise SystemExit(
            f"struct {STRUCT} is {size} bytes but its fields pack to "
            f"{packed}; it gained padding and this decoder must be revisited"
        )
    _LAYOUT_CACHE = (offsets, size)
    return _LAYOUT_CACHE


def expected_size() -> int:
    return layout()[1]


def status_text(value: int) -> str:
    unsigned = value & 0xFFFFFFFF
    name = STATUS_NAMES.get(unsigned)
    if name is not None:
        return f"0x{unsigned:08X} {name}"
    return f"0x{unsigned:08X}"


def extract_hex(text: str) -> bytes:
    match = re.search(
        VALUE_NAME + r"\s+REG_BINARY\s+([0-9A-Fa-f]+)", text
    )
    if match:
        return binascii.unhexlify(match.group(1))
    cleaned = re.sub(r"(?i)" + VALUE_NAME + r"|REG_BINARY", " ", text)
    cleaned = re.sub(r"0x", " ", cleaned)
    digits = re.sub(r"[^0-9A-Fa-f]", "", cleaned)
    if len(digits) < 24:
        raise SystemExit(f"found {len(digits)//2} bytes of hex; need at least 12")
    if len(digits) % 2:
        raise SystemExit("hex input has an odd number of digits -- it lost characters")
    return binascii.unhexlify(digits)


def locate(blob: bytes) -> int:
    offsets, _size = layout()
    packed = struct.pack("<I", SIGNATURE)
    hit = blob.find(packed)
    if hit < 0:
        raise SystemExit(
            "the ADRT signature does not appear anywhere in this input; "
            "either it is not an AppleDisplay runtime record or the capture "
            "lost bytes in transit"
        )
    return hit - offsets["signature"]


def decode(blob: bytes) -> dict[str, int]:
    offsets, _size = layout()
    base = locate(blob)
    body = blob[base:]
    record: dict[str, int] = {}
    for name, code in FIELDS:
        fmt = "<" + code
        width = struct.calcsize(fmt)
        off = offsets[name]
        if off + width > len(body):
            continue
        record[name] = struct.unpack_from(fmt, body, off)[0]
    if "size" not in record:
        raise SystemExit(
            f"record is {len(body)} bytes past the signature base; too short "
            "to carry even its own size field"
        )
    return record


def _field_gate(name: str) -> str | None:
    for group, members in GROUPS.items():
        if name in members:
            return group
    return None


def _gate_mask(group: str) -> int:
    if group == "PRESENT_ANY":
        return (
            SAMPLED_BITS.get("PRESENT_BLIT", 0)
            | SAMPLED_BITS.get("PRESENT_DROP", 0)
            | SAMPLED_BITS.get("PRESENT_REJECT", 0)
        )
    return SAMPLED_BITS.get(group, 0)


def _render(record: dict[str, int], name: str, sampled: int) -> str:
    gate = _field_gate(name)
    if gate is not None and not (sampled & _gate_mask(gate)):
        return "NOT SAMPLED (no path has recorded this group)"
    if name not in record:
        return "NOT PRESENT"
    value = record[name]
    if name.startswith("last_") and name.endswith("_status"):
        return status_text(value)
    if name in ("enum_cofunc_fail_substatus", "target_native_add_status",
                "target_fallback_add_status"):
        return status_text(value)
    if name == "enum_cofunc_fail_step":
        return f"{value} {ENUM_STEPS.get(value, 'UNKNOWN')}"
    if name == "enum_last_pivot_type":
        return f"{value} {PIVOT_NAMES.get(value, 'UNKNOWN')}"
    if name in (
        "enum_last_scaling_support_before",
        "enum_last_scaling_support_after",
        "enum_last_rotation_support_before",
        "enum_last_rotation_support_after",
    ):
        return f"0x{value:08X}"
    if name == "signature":
        return f"0x{value:08X}" + (" 'ADRT'" if value == SIGNATURE else " (NOT 'ADRT')")
    if name in ("bytes_blitted_total", "last_present_bytes"):
        return f"{value} (0x{value:X})"
    if name == "sampled":
        names = [n for n, bit in SAMPLED_BITS.items() if value & bit]
        return f"0x{value:08X} {' '.join(names) or '-'}"
    return str(value)


def report(record: dict[str, int], provenance: str = "") -> int:
    size = expected_size()
    if provenance:
        print(provenance)

    version = record.get("version")
    declared = record.get("size")
    foreign = version != VERSION or declared != size
    if version != VERSION:
        print(
            f"WARNING: version {version} != {VERSION}; no header in this "
            "tree defines that version",
            file=sys.stderr,
        )
    if declared != size:
        print(f"WARNING: declared size {declared} != {size}", file=sys.stderr)
    if foreign:
        print()
        print("*** FOREIGN RECORD -- NOT WRITTEN BY THIS REPO'S DRIVER ***")
        print("    This tree's driver writes version "
              f"{VERSION}, {size} bytes. Do not interpret these fields; "
              "verify the running binary hash and re-read.")
        print()
        for name, _code in FIELDS:
            print(f"  {name:<38}: {_render(record, name, 0xFFFFFFFF)} "
                  "[UNVERIFIED]")
        print()
        print("VERDICT: none. A foreign record supports no conclusions.")
        return 3

    sampled = record.get("sampled", 0)
    print()
    for name, _code in FIELDS:
        print(f"  {name:<38}: {_render(record, name, sampled)}")
    print()

    # The causal chain, first broken link first.  Every verdict names the
    # field it is derived from, so it can be checked against the dump above.
    def bit(group: str) -> bool:
        return bool(sampled & SAMPLED_BITS.get(group, 0))

    print("--- verdicts, in causal order ---")
    exit_code = 1

    if sampled == 0:
        print(
            "  NOTHING SAMPLED: since this StartDevice, dxgkrnl has called "
            "none of the instrumented DDIs -- no child probe, no VidPN "
            "build, no visibility, no presents. The VidPN was never driven; "
            "the cause is above the driver (or the record was read before "
            "anything ran)."
        )
        return 2

    if bit("DMM"):
        print(
            f"  DMM probe: child relations x{record.get('query_child_relations_calls', 0)}, "
            f"child status x{record.get('query_child_status_calls', 0)}, "
            f"descriptor x{record.get('query_device_descriptor_calls', 0)}, "
            f"IsSupportedVidPn x{record.get('is_supported_vidpn_calls', 0)} "
            f"(answered-no x{record.get('is_supported_vidpn_no', 0)}), "
            f"EnumCofuncModality x{record.get('enum_cofunc_calls', 0)}, "
            f"RecommendMonitorModes x{record.get('recommend_monitor_modes_calls', 0)}, "
            f"RecommendFunctionalVidPn x{record.get('recommend_functional_calls', 0)}, "
            f"QueryVidPnHWCapability x{record.get('query_vidpn_hwcap_calls', 0)} "
            f"(rotation={record.get('last_query_vidpn_hwcap_rotation', 0)}, "
            f"color-convert={record.get('last_query_vidpn_hwcap_color_convert', 0)})"
        )
        if record.get("enum_cofunc_calls", 0):
            print(
                "    Enum pivots: "
                f"source={record.get('enum_pivot_source_calls', 0)}, "
                f"target={record.get('enum_pivot_target_calls', 0)}, "
                f"scaling={record.get('enum_pivot_scaling_calls', 0)}, "
                f"rotation={record.get('enum_pivot_rotation_calls', 0)}, "
                f"nopivot={record.get('enum_pivot_no_pivot_calls', 0)}, "
                f"uninitialized={record.get('enum_pivot_uninitialized_calls', 0)}; "
                f"source pinned/unpinned/rebuilt="
                f"{record.get('enum_source_pinned_seen', 0)}/"
                f"{record.get('enum_source_unpinned_seen', 0)}/"
                f"{record.get('enum_source_rebuilds', 0)}, target="
                f"{record.get('enum_target_pinned_seen', 0)}/"
                f"{record.get('enum_target_unpinned_seen', 0)}/"
                f"{record.get('enum_target_rebuilds', 0)}, "
                f"path-updates={record.get('enum_path_updates', 0)}"
            )
        if record.get("is_supported_vidpn_no", 0) > 0:
            print(
                "    ^ the driver answered 'VidPN NOT supported' at least "
                "once -- if commit never arrived, THIS is the suspect: DMM "
                "abandons topologies the driver rejects."
            )
        fail_step = record.get("enum_cofunc_fail_step", 0)
        if fail_step:
            print(
                f"    EnumCofuncModality last failed at step {fail_step} "
                f"{ENUM_STEPS.get(fail_step, 'UNKNOWN')} with "
                f"{status_text(record.get('enum_cofunc_fail_substatus', 0))}"
            )
            if ENUM_STEPS.get(fail_step) == "TARGET_ADD_MODE":
                print(
                    "      -> dxgkrnl rejected BOTH target-mode "
                    "representations at pfnAddMode; see the two add "
                    "statuses below."
                )
            elif ENUM_STEPS.get(fail_step) == "TARGET_ASSIGN":
                print(
                    "      -> the modes were accepted individually but the "
                    "SET was refused at pfnAssignTargetModeSet -- monitor "
                    "cofunctionality; compare against the monitor mode set "
                    "RecommendMonitorModes built."
                )
        native = record.get("target_native_add_status")
        fallback = record.get("target_fallback_add_status")
        if native is not None and fallback is not None and \
                (native != 0 or fallback != 0):
            print(
                f"    target pfnAddMode: selected full signal = "
                f"{status_text(native)}; legacy NOTSPECIFIED fallback = "
                f"{status_text(fallback)}"
            )
            not_attempted = native == -1073741637  # 0xC00000BB
            if not_attempted and fallback == 0:
                print(
                    "      -> J813 display-only path (AppleDisplay 0.7.1.0+): "
                    "only the KMDOD sample shape was published, and dxgkrnl "
                    "accepted it."
                )
            elif not_attempted:
                print(
                    "      -> J813 display-only path: dxgkrnl rejected the "
                    "KMDOD sample shape too (J813 failure model item 48)."
                )
            elif native != 0 and fallback == 0:
                print(
                    "      -> dxgkrnl accepts the sample shape and rejects "
                    "our exact rationals: the 120 Hz signal representation "
                    "is the bug, and the panel should be lit via the "
                    "fallback mode."
                )
    else:
        print(
            "  DMM probe: NOT SAMPLED -- dxgkrnl never even probed the "
            "child/VidPN. Look at child status reporting and monitor "
            "arrival, not at commit/visibility."
        )

    if bit("COMMIT"):
        status = record.get("last_commit_status", 0) & 0xFFFFFFFF
        if status == 0:
            print(
                f"  CommitVidPn: x{record.get('commit_calls', 0)}, last "
                "SUCCEEDED; committed="
                f"{record.get('committed', 0)}"
            )
        else:
            print(
                f"  CommitVidPn: x{record.get('commit_calls', 0)} with "
                f"{record.get('commit_failures', 0)} failures, last "
                f"{status_text(record.get('last_commit_status', 0))} <- if "
                "visibility never arrived, THIS is the broken link"
            )
    else:
        print(
            "  CommitVidPn: NOT SAMPLED -- dxgkrnl never tried to commit a "
            "VidPN. If the DMM probe ran, its answers stopped DMM from "
            "reaching a committable topology."
        )

    if bit("VISIBILITY"):
        status = record.get("last_visibility_status", 0) & 0xFFFFFFFF
        print(
            f"  SetVidPnSourceVisibility: x{record.get('visibility_calls', 0)} "
            f"(on x{record.get('visibility_on_calls', 0)}, "
            f"off x{record.get('visibility_off_calls', 0)}), last value="
            f"{record.get('last_visibility_value', 0)} last "
            f"{status_text(record.get('last_visibility_status', 0))}; "
            f"source_visible now {record.get('source_visible', 0)}"
        )
        if record.get("visibility_on_calls", 0) == 0:
            print(
                "    ^ visibility was NEVER turned on. The start-painted "
                "black is still on the panel by design; the failure is "
                "upstream (commit / DMM)."
            )
        elif status != 0:
            print(
                "    ^ dxgkrnl asked and the DRIVER REFUSED "
                f"({status_text(record.get('last_visibility_status', 0))}). "
                "This is our bug: the panel is black because we declined to "
                "show the source."
            )
        elif record.get("source_visible", 0) == 0 and \
                record.get("last_visibility_value", 0) == 1:
            print(
                "    ^ INCONSISTENT: last call turned visibility ON and "
                "succeeded, but the device holds source_visible=0. Driver "
                "state bug."
            )
    else:
        print(
            "  SetVidPnSourceVisibility: NOT SAMPLED -- never called. With "
            "start telemetry showing START_WROTE_PIXELS, the panel is black "
            "because the driver painted it black at start BY DESIGN and "
            "nothing ever asked to show the source."
        )
        if bit("COMMIT") and (record.get("last_commit_status", 0) & 0xFFFFFFFF) == 0:
            print(
                "    ^ and commit SUCCEEDED, so dxgkrnl committed a topology "
                "it then never showed. Suspect the committed source/target "
                "pairing is not the one the console output is bound to, or "
                "dxgkrnl is deliberately holding the source hidden -- "
                "compare committed_source_id against the source LogonUI/DWM "
                "present to (present_dropped_wrong_source would climb if "
                "they differ)."
            )
        else:
            print(
                "    ^ the broken link is upstream: commit (if sampled and "
                "failing) or the DMM probe."
            )

    blits = record.get("present_blits", 0)
    if bit("PRESENT_BLIT") and blits > 0:
        bytes_total = record.get("bytes_blitted_total", 0)
        print(
            f"  PresentDisplayOnly: {blits} executed blits, "
            f"{record.get('present_failures', 0)} failures, "
            f"{bytes_total} requested bytes total"
        )
        if bytes_total > 0 and record.get("present_failures", 0) == 0:
            print(
                "    ^ pixels ARE being written into the framebuffer. A "
                "dark panel with this record implicates SCANOUT (what DCP "
                "is displaying), not composition -- re-run the framebuffer "
                "capture; if IT shows content while the panel is dark, the "
                "scanout address and the mapped framebuffer have diverged."
            )
            exit_code = 0
    if bit("PRESENT_DROP"):
        reasons = {
            "not_started": record.get("present_dropped_not_started", 0),
            "not_committed": record.get("present_dropped_not_committed", 0),
            "not_visible": record.get("present_dropped_not_visible", 0),
            "no_framebuffer": record.get("present_dropped_no_framebuffer", 0),
            "wrong_source": record.get("present_dropped_wrong_source", 0),
        }
        top = max(reasons, key=lambda k: reasons[k])
        print(
            f"  Present drop gate: {record.get('present_dropped_total', 0)} "
            f"presents swallowed (STATUS_SUCCESS by contract): "
            + ", ".join(f"{k}={v}" for k, v in reasons.items() if v)
        )
        if reasons[top] > 0:
            print(
                f"    ^ dominant reason: {top}. DWM/LogonUI are presenting; "
                "the pixels die here."
            )
    elif not bit("PRESENT_BLIT"):
        print(
            "  PresentDisplayOnly: NOT SAMPLED -- no present has entered the "
            "DDI at all since StartDevice."
        )
    if bit("PRESENT_REJECT"):
        print(
            f"  BytesPerPixel rejections: {record.get('present_rejected_bpp', 0)}"
        )

    return exit_code


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Decode an AppleDisplay runtime-telemetry REG_BINARY record."
    )
    parser.add_argument("source", nargs="?", help="capture file, or '-' for stdin")
    parser.add_argument(
        "--raw", action="store_true", help="treat the input file as a raw binary blob"
    )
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

    provenance = (
        f"input:  {len(blob)} bytes from {origin}\n"
        f"sha256: {hashlib.sha256(blob).hexdigest()}\n"
        f"record: struct {STRUCT}, {expected_size()} bytes expected, "
        f"version {VERSION}"
    )
    return report(decode(blob), provenance)


if __name__ == "__main__":
    raise SystemExit(main())
