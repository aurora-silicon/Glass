#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AppleDisplay's start-telemetry REG_BINARY record ("ADST").

The driver writes this fixed-width blob to `AppleDisplayStartTelemetryV1`
under `PLUGPLAY_REGKEY_DEVICE` -- i.e. the `Device Parameters` subkey of the
PnP hardware key:

    HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ACPI\\NTAS0070\\<instance>\\Device Parameters

It is the ONLY readback channel that survives a failed start and a reboot,
which matters because a failing display driver is exactly the case where
nothing interactive is available.

THREE THINGS THIS DECODER REFUSES TO ASSUME.

1.  THE LAYOUT.  Offsets are never written down here.  The script parses
    `struct apple_display_start_telemetry_v1` out of
    common/display/AppleDisplayStartTelemetry.h, emits a throwaway C
    program of offsetof()/sizeof() calls, compiles it against that same
    header, and decodes with the result.  A hand-written table drifts the
    moment a field is added; a generated one cannot exist without agreeing
    with the compiler.  Same convention as
    tools/decode-apple-agx-start-telemetry.py and the Wi-Fi decoder.

2.  THE VERSION.  This tree's current driver writes the version and size
    declared by AppleDisplayStartTelemetry.h unconditionally from StartDevice
    (AppleDisplay.c, publish/init).  The known repo v2 (160-byte) and v3
    (168-byte) prefixes are still accepted so earlier takeover evidence remains
    usable.  Every other version/size pair is foreign.
    Measured on J414s 2026-08-06: the guest holds a version 10, 552-byte
    record under the same value name -- written by the PRE-REPO
    "0.4.12.0 (07/30/2026)" lineage, whose struct and stage enum no source
    in this tree defines.  Such a record is decoded only as an UNVERIFIED
    v1-prefix read, every line is labelled as such, no verdict is issued,
    and the exit code is nonzero.  A stale foreign record also carries its
    own finding: if the repo driver's StartDevice had run and its telemetry
    write had succeeded, the foreign record would have been overwritten --
    so its survival means the repo binary is not what started, or its
    silent-on-failure registry write failed.  Verify with the running-code
    hash, not the class-key DriverVersion.

3.  ZERO vs NOT WRITTEN.  Fields beyond the buffer or beyond the record's
    own declared size print as NOT PRESENT, never as zero.  Additionally the
    per-stage NTSTATUS fields are INITIALIZED to STATUS_NOT_SUPPORTED
    (0xC00000BB) as a "this stage never recorded" sentinel
    (AppleDisplay.c, AppleDisplayInitializeStartTelemetry), so 0xC00000BB is
    rendered as NOT RECORDED rather than as a measured failure.

Input may be:
  * a `reg query ... /v AppleDisplayStartTelemetryV1` capture (file or
    stdin), including one captured over a serial console,
  * a bare hex string,
  * a raw binary file (--raw).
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
HEADER = REPO / "common/display/AppleDisplayStartTelemetry.h"
STRUCT = "apple_display_start_telemetry_v1"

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
    r"APPLE_DISPLAY_START_TELEMETRY_SIGNATURE\s+UINT32_C\((0x[0-9A-Fa-f]+)\)"
)
VERSION = _parse_define(r"APPLE_DISPLAY_START_TELEMETRY_VERSION\s+(\d+)u")

# v2, v3, and v4 are exact prefixes of v5.  The compiler-generated current layout
# can decode every physically present legacy field without inventing suffixes.
KNOWN_LEGACY_LAYOUTS = frozenset({(2, 160), (3, 168), (4, 176)})


def _parse_struct_fields() -> list[tuple[str, str]]:
    """[(name, struct_code)] in declaration order, parsed from the header."""
    body = re.search(
        r"struct %s\s*\{(.*?)\};" % STRUCT, _HEADER_TEXT, re.S
    )
    if body is None:
        raise SystemExit(f"struct {STRUCT} not found in {HEADER}")
    text = re.sub(r"/\*.*?\*/", " ", body.group(1), flags=re.S)
    fields = []
    for ctype, name in re.findall(
        r"\b(uint64_t|int64_t|uint32_t|int32_t)\s+(\w+)\s*;", text
    ):
        fields.append((name, FORMATS[ctype][0].lstrip("<")))
    return fields


def _parse_stages() -> dict[int, str]:
    stages = {}
    for name, value in re.findall(
        r"APPLE_DISPLAY_START_STAGE_(\w+)\s*=\s*(\d+)", _HEADER_TEXT
    ):
        stages[int(value)] = name
    return stages


def _parse_sources() -> dict[int, str]:
    sources = {}
    for name, value in re.findall(
        r"APPLE_DISPLAY_START_SOURCE_(\w+)\s*=\s*(\d+)", _HEADER_TEXT
    ):
        sources[int(value)] = name
    return sources


def _parse_flags() -> tuple[tuple[int, str], ...]:
    flags = []
    for name, value in re.findall(
        r"APPLE_DISPLAY_START_FLAG_(\w+)\s+UINT32_C\((0x[0-9A-Fa-f]+)\)",
        _HEADER_TEXT,
    ):
        flags.append((int(value, 0), name))
    return tuple(flags)


FIELDS = tuple(_parse_struct_fields())
STAGES = _parse_stages()

_RTKIT_HEADER = REPO / "common/display/AppleDisplayRtkitPlatform.h"
DCP_STAGES = {
    int(v): n
    for n, v in re.findall(
        r"APPLE_DISPLAY_DCP_BOOT_(\w+)\s*=\s*(\d+)",
        _RTKIT_HEADER.read_text(),
    )
}
SOURCES = _parse_sources()
FLAGS = _parse_flags()

_SOURCE_NOTES = {
    "POST": "DxgkCbAcquirePostDisplayOwnership granted the framebuffer",
    "RETAINED_DART": "no POST record; the unique shared low-IOVA run was used",
}

_STAGE_NOTES = {
    "NONE": "the driver never reached StartDevice",
}

# Names for the NTSTATUS values this path actually produces.
STATUS_NAMES = {
    0x00000000: "STATUS_SUCCESS",
    0x00000103: "STATUS_PENDING",
    0x80000011: "STATUS_DEVICE_BUSY",
    0xC000000D: "STATUS_INVALID_PARAMETER",
    0xC0000001: "STATUS_UNSUCCESSFUL",
    0xC0000002: "STATUS_NOT_IMPLEMENTED",
    0xC0000010: "STATUS_INVALID_DEVICE_REQUEST",
    0xC000009A: "STATUS_INSUFFICIENT_RESOURCES",
    0xC00000BB: "STATUS_NOT_SUPPORTED",
    0xC0000225: "STATUS_NOT_FOUND",
    0xC0000184: "STATUS_INVALID_DEVICE_STATE",
    0xC0000388: "STATUS_DEVICE_CONFIGURATION_ERROR",
    0xC0000185: "STATUS_IO_DEVICE_ERROR",
    0xC00000B5: "STATUS_IO_TIMEOUT",
    0xC0000186: "STATUS_DEVICE_PROTOCOL_ERROR",
    0xC0000469: "STATUS_DEVICE_HARDWARE_ERROR",
}

DCPEP_CORE_STATUS_NAMES = {
    0: "ASI_DCP_DCPEP_RUNTIME_OK",
    -180: "ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT",
    -181: "ASI_DCP_DCPEP_RUNTIME_ERR_STATE",
    -182: "ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT",
    -183: "ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT",
    -184: "ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL",
    -185: "ASI_DCP_DCPEP_RUNTIME_ERR_RANGE",
    -186: "ASI_DCP_DCPEP_RUNTIME_ERR_FIRMWARE",
}


def dcpep_core_status_text(value: int) -> str:
    if value == 0x7FFFFFFF:
        return "NOT ATTEMPTED"
    return f"{value} {DCPEP_CORE_STATUS_NAMES.get(value, 'UNKNOWN')}"


def dcpep_payload_text(value: int) -> str:
    msg_type = value & 0xF
    if msg_type == 0:
        return (
            f"0x{value:016X} type=SetShmem "
            f"dva=0x{value >> 16:X} flag={(value >> 4) & 0xF}"
        )
    if msg_type == 1:
        return f"0x{value:016X} type=InitComplete"
    if msg_type == 2:
        return (
            f"0x{value:016X} type=Msg ctx={(value >> 8) & 0xF} "
            f"ack={(value >> 6) & 1} off=0x{(value >> 16) & 0xFFFF:X} "
            f"len=0x{value >> 32:X}"
        )
    return f"0x{value:016X} type={msg_type} (unrecognised)"

# The initializer writes STATUS_NOT_SUPPORTED into every per-stage status as
# a "never recorded" sentinel (AppleDisplayInitializeStartTelemetry).  These
# are the fields where that sentinel applies; terminal_status uses
# STATUS_PENDING for "still running" instead.
SENTINEL_STATUS_FIELDS = frozenset(
    {
        "device_info_status",
        "dcp_prepare_status",
        "acquire_post_status",
        "retained_discovery_status",
        "framebuffer_map_status",
        "initial_black_status",
        "dart_adopt_status",
        "dcp_takeover_status",
        "dcp_cleanup_status",
        "dcpep_init_status",
    }
)

_LAYOUT_CACHE: tuple[dict[str, int], int] | None = None


def layout() -> tuple[dict[str, int], int]:
    """(offsets, size), compiled from the header via offsetof()/sizeof()."""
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
    # Cross-check: the packed layout must agree with the compiler, or the
    # struct gained padding and every assumption here is wrong.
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


def status_text(value: int, field: str | None = None) -> str:
    unsigned = value & 0xFFFFFFFF
    if unsigned == 0xC00000BB and field in SENTINEL_STATUS_FIELDS:
        return (
            "0xC00000BB NOT RECORDED (initializer sentinel: this stage never "
            "ran or never recorded; not a measured failure)"
        )
    name = STATUS_NAMES.get(unsigned)
    if name is not None:
        return f"0x{unsigned:08X} {name}"
    return f"0x{unsigned:08X}"


def extract_hex(text: str) -> bytes:
    """Pull the blob out of a reg query capture, or a bare hex string."""
    # `reg query` prints: <name>    REG_BINARY    414453540100...
    match = re.search(
        r"AppleDisplayStartTelemetryV1\s+REG_BINARY\s+([0-9A-Fa-f]+)", text
    )
    if match:
        return binascii.unhexlify(match.group(1))
    # PowerShell / other captures may wrap or space the bytes.
    cleaned = re.sub(r"(?i)AppleDisplayStartTelemetryV1|REG_BINARY", " ", text)
    cleaned = re.sub(r"0x", " ", cleaned)
    digits = re.sub(r"[^0-9A-Fa-f]", "", cleaned)
    if len(digits) < 24:  # signature + version + size
        raise SystemExit(
            f"found {len(digits)//2} bytes of hex; need at least 12"
        )
    if len(digits) % 2:
        raise SystemExit("hex input has an odd number of digits -- it lost characters")
    return binascii.unhexlify(digits)


def locate(blob: bytes) -> int:
    """Base offset of the record inside the input, found by signature."""
    offsets, _size = layout()
    packed = struct.pack("<I", SIGNATURE)
    hit = blob.find(packed)
    if hit < 0:
        raise SystemExit(
            "the ADST signature does not appear anywhere in this input; "
            "either it is not an AppleDisplay telemetry record or the "
            "capture lost bytes in transit"
        )
    return hit - offsets["signature"]


def decode(blob: bytes) -> dict[str, int]:
    """Decode every field that is physically present. Absent fields are
    simply missing from the dict -- never fabricated as zero."""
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


def _print_field(record: dict[str, int], name: str, label: str | None = None,
                 declared: int | None = None) -> None:
    offsets, _size = layout()
    label = label or name
    if name not in record or (declared is not None and offsets[name] >= declared):
        print(f"  {label:<26}: NOT PRESENT")
        return
    value = record[name]
    if name.endswith("_status"):
        print(f"  {label:<26}: {status_text(value, name)}")
    elif name == "signature":
        print(f"  {label:<26}: 0x{value:08X}"
              + (" 'ADST'" if value == SIGNATURE else " (NOT 'ADST')"))
    elif name in ("physical_address", "retained_device_address"):
        print(f"  {label:<26}: 0x{value:016X}")
    elif name == "retained_mapped_length":
        print(f"  {label:<26}: 0x{value:X}")
    else:
        print(f"  {label:<26}: {value}")


def report(record: dict[str, int], provenance: str = "") -> int:
    size = expected_size()
    if provenance:
        print(provenance)

    version = record.get("version")
    declared = record.get("size")

    current = version == VERSION and declared == size
    legacy = (version, declared) in KNOWN_LEGACY_LAYOUTS
    foreign = not current and not legacy
    if foreign and version != VERSION:
        print(
            f"WARNING: version {version} != {VERSION}; no header in this "
            "tree defines that version",
            file=sys.stderr,
        )
    if foreign and declared != size:
        print(
            f"WARNING: declared size {declared} != {size}", file=sys.stderr
        )

    if foreign:
        print()
        print("*** FOREIGN RECORD -- NOT WRITTEN BY THIS REPO'S DRIVER ***")
        print()
        print(f"  This tree's current driver writes version {VERSION}, {size} bytes,")
        print("  unconditionally, from StartDevice (AppleDisplay.c,")
        print("  AppleDisplayInitializeStartTelemetry /")
        print("  AppleDisplayPublishStartTelemetry). The known other writer on")
        print("  J414s is the PRE-REPO \"0.4.12.0 (07/30/2026)\" lineage,")
        print("  measured 2026-08-06 writing version 10, 552 bytes, under the")
        print("  same value name. No source in this tree defines that layout,")
        print("  its field meanings, or its grown stage enum -- a stage number")
        print("  from it cannot be named here, and same-named fields may not")
        print("  mean what the v1 labels say.")
        print()
        print("  THE RECORD'S SURVIVAL IS ITSELF THE FINDING: had this repo's")
        print("  driver started and its telemetry write succeeded, this record")
        print("  would have been overwritten with a current repo record. So")
        print("  either the")
        print("  running binary is not the repo build (verify the hash of the")
        print("  file named by the AppleDisplay service ImagePath -- the")
        print("  class-key DriverVersion is install evidence, not running-code")
        print("  evidence), or StartDevice has not re-run since the install")
        print("  (restart the device or reboot), or the silent-on-failure")
        print("  registry write failed (re-read after a reboot).")
        print()
        print("  v1-PREFIX READ (UNVERIFIED -- cross-check every value):")
        for name, _code in FIELDS:
            _print_field(record, name)
        print()
        print("VERDICT: none. A foreign record supports no conclusions about")
        print("         this driver's start. Re-read after the running binary")
        print("         is verified and the device has restarted.")
        return 3

    if legacy:
        print(
            f"NOTE: known repo legacy record v{version}/{declared}; fields "
            "added after this exact prefix are NOT PRESENT."
        )
        print()

    stage = record.get("stage")
    stage_name = STAGES.get(stage, "UNKNOWN")
    stage_note = _STAGE_NOTES.get(stage_name, "")
    source = record.get("source")
    source_name = SOURCES.get(source, "UNKNOWN")
    source_note = _SOURCE_NOTES.get(source_name, "")

    print(f"stage                : {stage} {stage_name}"
          + (f" ({stage_note})" if stage_note else ""))
    print(f"source               : {source} {source_name}"
          + (f" ({source_note})" if source_note else ""))
    flags = record.get("flags", 0)
    names = [name for bit, name in FLAGS if flags & bit]
    print(f"flags                : 0x{flags:08X} {' '.join(names) or '-'}")
    print()
    print("per-stage status:")
    for name, _code in FIELDS:
        if name.endswith("_status"):
            _print_field(record, name, declared=declared)
    print()
    print("scanout:")
    for name in ("physical_address", "retained_device_address",
                 "retained_mapped_length"):
        _print_field(record, name, declared=declared)
    if all(k in record for k in ("width", "height", "pitch", "color_format")):
        print(
            f"  {'geometry':<26}: {record['width']}x{record['height']} "
            f"pitch {record['pitch']} format {record['color_format']}"
        )
    for name in ("target_id", "acpi_id"):
        _print_field(record, name, declared=declared)
    print()

    dcp_stage = record.get("dcp_boot_stage")
    if dcp_stage is not None:
        print("dcp takeover (rung b):")
        _print_field(record, "dcp_takeover_status", "takeover_status",
                     declared=declared)
        _print_field(record, "dcp_cleanup_status", "cleanup_status",
                     declared=declared)
        if dcp_stage == 0 and not record.get("dcp_takeover_active"):
            dart_adopt = next(
                (v for v, n in STAGES.items() if n == "DART_ADOPT"), None
            )
            if legacy and dart_adopt is not None and stage == dart_adopt:
                print(
                    "  OUTCOME NOT RECORDED: v2 flushed this DART_ADOPT "
                    "snapshot immediately before RTKit boot, but did not "
                    "publish boot or cleanup failures afterward"
                )
            else:
                print("  NOT RUN (EnableDcpTakeover gate off, or start never "
                      "reached it)")
        else:
            print(f"  boot stage           : {dcp_stage} "
                  f"{DCP_STAGES.get(dcp_stage, 'UNKNOWN')}")
            print(f"  takeover_active      : {record.get('dcp_takeover_active')}"
                  f"   rtkit_crashed: {record.get('dcp_rtkit_crashed')}"
                  f"   panel_powered: {record.get('dcp_panel_powered')}")
            print(f"  timing_count         : {record.get('dcp_timing_count')}")
            dcpep_ready = record.get("dcpep_ready")
            dcpep_status = record.get("dcpep_init_status")
            print(f"  dcpep ready          : "
                  f"{('NOT PRESENT' if dcpep_ready is None else dcpep_ready)}"
                  + ("   init status: NOT PRESENT" if dcpep_status is None
                     else f"   init status: {status_text(dcpep_status, 'dcpep_init_status')}"))
            core_status = record.get("dcpep_core_status")
            if core_status is not None:
                print(f"  dcpep core status    : {dcpep_core_status_text(core_status)}")
                print(f"  init polls/elapsed   : "
                      f"{record.get('dcpep_init_poll_count')} / "
                      f"{record.get('dcpep_init_elapsed_us')} us")
                print(f"  shmem DVA            : "
                      f"0x{record.get('dcpep_shmem_dva', 0):016X}")
                print(f"  SetShmem tx          : "
                      f"{dcpep_payload_text(record.get('dcpep_set_shmem_payload', 0))}")
                print(f"  endpoint messages    : "
                      f"{record.get('dcpep_init_message_count')} "
                      f"ignored {record.get('dcpep_init_ignored_count')}")
                if record.get("dcpep_init_message_count", 0):
                    print(f"  first endpoint word  : "
                          f"{dcpep_payload_text(record.get('dcpep_first_payload', 0))}")
                    print(f"  last endpoint word   : "
                          f"{dcpep_payload_text(record.get('dcpep_last_payload', 0))}")
                else:
                    print("  first endpoint word  : NOT OBSERVED")
                    print("  last endpoint word   : NOT OBSERVED")
            print(f"  dcpep callbacks      : seen "
                  f"{record.get('dcpep_callbacks_seen')} declined "
                  f"{record.get('dcpep_callbacks_declined')} last tag "
                  f"{record.get('dcpep_last_declined_tag', 0).to_bytes(4, 'little').decode('ascii', 'replace')!r}")
            print(f"  swaps                : submitted "
                  f"{record.get('swaps_submitted')} completed "
                  f"{record.get('swaps_completed')}")
            in_len = record.get("swap_complete_input_size", 0)
            if in_len:
                print(f"  D589 in_len          : {in_len} "
                      f"(layout classifier {record.get('swap_complete_layout')})"
                      " <- resolves architecture doc SS9.2: 0x6F0=m1n1, "
                      "0x6D7=Asahi")
            else:
                print("  D589 in_len          : NOT OBSERVED (no swap "
                      "completion arrived)")
        print()

    complete = next(
        (v for v, n in STAGES.items() if n == "COMPLETE"), None
    )
    initial_black = next(
        (v for v, n in STAGES.items() if n == "INITIAL_BLACK"), None
    )
    wrote_pixels = any(
        name == "START_WROTE_PIXELS" and (flags & bit) for bit, name in FLAGS
    )

    # The one-line verdict, because that is what a run is actually asking.
    if stage == complete and record.get("terminal_status") == 0:
        expected_pitch = 3024 * 4
        note = ""
        if record.get("width") and record.get("pitch") not in (expected_pitch, 12096):
            note = "  (unexpected pitch for a 3024-wide surface)"
        print(f"VERDICT: start COMPLETE, driver owns the Windows-side scanout{note}")
        if source_name == "RETAINED_DART":
            print(
                "         via the RETAINED-DART fallback, not a POST record -- the "
                "ownership edge was the first visibility commit"
            )
        if wrote_pixels:
            print(
                "         START_WROTE_PIXELS: the framebuffer was deliberately "
                "painted BLACK at StartDevice (WDDM 1.2 contract; "
                "AppleDisplay.c, AppleDisplayBlackInheritedFrameBuffer). An "
                "all-black framebuffer is EXPECTED until dxgkrnl's first "
                "visibility commit and the first presents land; it only "
                "indicates a fault if it persists through live desktop "
                "interaction."
            )
        return 0
    print(
        f"VERDICT: start stopped at stage {stage} ({stage_name}); terminal "
        f"{status_text(record.get('terminal_status', 0))}"
    )
    if initial_black is not None and stage is not None and stage >= initial_black \
            and wrote_pixels:
        print(
            "         START_WROTE_PIXELS: the framebuffer was painted black at "
            "start by design; black content alone does not localise the "
            "failure."
        )
    if legacy and stage_name == "DART_ADOPT" and record.get("terminal_status") == 0x103:
        print(
            "         ownership is UNKNOWN: this v2 snapshot predates the "
            "RTKit call, so a later takeover/cleanup failure can leave the "
            "panel dark while the registry still says PENDING."
        )
    else:
        print(
            "         StartDevice did not complete. Do not infer physical "
            "panel ownership without the takeover and cleanup statuses."
        )
    return 1


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Decode an AppleDisplay start-telemetry REG_BINARY record."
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

    # Provenance, printed first and always: output that does not carry its
    # own origin gets quoted out of context and becomes evidence for
    # something that was never measured.
    provenance = (
        f"input:  {len(blob)} bytes from {origin}\n"
        f"sha256: {hashlib.sha256(blob).hexdigest()}\n"
        f"record: struct {STRUCT}, {expected_size()} bytes expected, "
        f"version {VERSION}"
    )
    return report(decode(blob), provenance)


if __name__ == "__main__":
    raise SystemExit(main())
