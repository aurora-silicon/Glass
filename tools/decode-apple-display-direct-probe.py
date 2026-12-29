#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AppleDisplayDirectProbeV1 (REG_BINARY in the ACPI\\AURA8180 device key)
into JSON. Layout: common/display/AppleDisplayDirectCore.c
asi_direct_probe_serialize(). Input is the raw bytes or a hex string."""
import argparse
import json
import struct
import sys
from pathlib import Path

MAGIC = 0x5044384A
HEADER = 0xF0
RUN = 0x20
STREAMS = 3
STATUS = {
    0: "ok", -300: "argument", -301: "count", -302: "memory", -303: "interrupt",
    -304: "io", -305: "map", -306: "wire", -307: "unsupported", -308: "not-found",
    -309: "ambiguous", -310: "incomplete", -311: "size", -312: "table-in-os-ram",
}
ATTACH = {0: "ok", -80: "argument", -81: "io", -82: "params", -83: "tcr", -84: "ttbr",
          -85: "range", -86: "busy", -87: "timeout"}
ROLE = {2: "disp0-dart", 3: "dcp-dart"}


def s32(value):
    return struct.unpack("<i", struct.pack("<I", value))[0]


def decode(data: bytes) -> dict:
    if len(data) < HEADER:
        raise ValueError(f"record is {len(data)} bytes, header needs {HEADER}")
    magic, version, total, status, flags = struct.unpack_from("<IIIII", data, 0)
    if magic != MAGIC or version != 1:
        raise ValueError(f"not an AppleDisplayDirectProbeV1 record ({magic:#x} v{version})")
    if total != len(data):
        raise ValueError(f"record says {total} bytes, got {len(data)}")
    cpu_control, cpu_status, a2i, i2a = struct.unpack_from("<IIII", data, 0x14)
    params = struct.unpack_from("<6I", data, 0x24)
    fb_status, = struct.unpack_from("<I", data, 0x3C)
    fb_iova, fb_pa, fb_len = struct.unpack_from("<QQQ", data, 0x40)
    out = {
        "status": STATUS.get(s32(status), s32(status)),
        "armed": bool(flags & 1),
        "registers_read": bool(flags & 2),
        "runs_truncated": bool(flags & 4),
        "dcp_cpu": {"control": hex(cpu_control), "status": hex(cpu_status),
                    "running": bool(cpu_control & 0x10)},
        "mailbox": {"a2i_control": hex(a2i), "a2i_full": bool(a2i >> 16 & 1),
                    "a2i_empty": bool(a2i >> 17 & 1), "i2a_control": hex(i2a),
                    "i2a_full": bool(i2a >> 16 & 1), "i2a_empty": bool(i2a >> 17 & 1)},
        "dart_params": {"disp0": [hex(v) for v in params[:3]],
                        "dcp": [hex(v) for v in params[3:]]},
        "framebuffer": {"status": STATUS.get(s32(fb_status), s32(fb_status)),
                        "iova": hex(fb_iova), "physical": hex(fb_pa), "length": hex(fb_len)},
        "streams": [],
        "runs": [],
    }
    for i in range(STREAMS):
        base = 0x58 + 0x30 * i
        role, sid, pa_width, walked = data[base:base + 4]
        attach, tcr, ttbr, root, walk, runs, mapped, ram = struct.unpack_from(
            "<IIIQIIQI", data, base + 4)
        out["streams"].append({
            "dart": ROLE.get(role, role), "sid": sid, "pa_width": pa_width,
            "walked": bool(walked), "attach": ATTACH.get(s32(attach), s32(attach)),
            "tcr": hex(tcr), "ttbr": hex(ttbr), "root": hex(root),
            "walk": STATUS.get(s32(walk), s32(walk)), "run_count": runs,
            "mapped_bytes": mapped, "os_ram_pages": ram})
    recorded, = struct.unpack_from("<I", data, 0xE8)
    if total != HEADER + recorded * RUN:
        raise ValueError("run count does not match the record size")
    for i in range(recorded):
        iova, pa, length = struct.unpack_from("<QQQ", data, HEADER + RUN * i)
        stream, os_ram = data[HEADER + RUN * i + 0x18:HEADER + RUN * i + 0x1A]
        out["runs"].append({"stream": stream, "iova": hex(iova), "physical": hex(pa),
                            "length": hex(length), "os_ram": bool(os_ram)})
    ram_pages = sum(s["os_ram_pages"] for s in out["streams"])
    tables_in_ram = any(s["walk"] == "table-in-os-ram" for s in out["streams"])
    out["verdict"] = {
        "dcp_running": out["dcp_cpu"]["running"],
        "all_streams_walked": all(s["walked"] for s in out["streams"]),
        "dcp_memory_in_os_ram": bool(ram_pages) or tables_in_ram,
        "framebuffer_found": out["framebuffer"]["status"] == "ok",
        "adoption_may_proceed": (out["dcp_cpu"]["running"] and not ram_pages
                                 and not tables_in_ram
                                 and all(s["walked"] for s in out["streams"])
                                 and out["framebuffer"]["status"] == "ok"),
    }
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("record", help="binary file, or '-' for hex on stdin")
    args = parser.parse_args()
    if args.record == "-":
        data = bytes.fromhex("".join(sys.stdin.read().split()))
    else:
        data = Path(args.record).read_bytes()
    print(json.dumps(decode(data), indent=2))


if __name__ == "__main__":
    main()
