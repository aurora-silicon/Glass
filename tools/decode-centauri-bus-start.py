#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AppleCentauriBus's AppleCentauriBusStartV1 record (12 LE ULONGs).

Input is the hex string a guest probe prints for the REG_BINARY value.
Field layout and meanings: drivers/AppleCentauriBus/AppleCentauriBus.c
(RecordStart) and drivers/AppleCentauriCommon/CentauriPcieCore.[ch].
"""
import argparse
import json
import struct
import sys

PHASES = {0: "started", 1: "PCIe init", 2: "Control BAR map", 3: "ROM stage not 0",
          4: "core init (first drain/port cycle)", 5: "firmware boot", 6: "child PDOs"}
STEPS = {1: "root identity", 2: "GPIO pad", 3: "root link capability", 4: "endpoint identity",
         5: "bridge/BAR assignment", 6: "init complete",
         40: "drain: endpoint BME/D3hot", 41: "drain: PME_Turn_Off", 42: "drain: root command/buses",
         43: "drain: PERST assert", 44: "drain: advisory link indicators",
         50: "cycle: PIPE/lane reset", 51: "cycle: port reset tables", 52: "cycle: PHY handshake bit 2",
         53: "cycle: PHY handshake bit 3", 54: "cycle: PERST release", 55: "cycle: port RUN",
         56: "cycle: LTSSM L0", 57: "cycle: bridge restore", 58: "cycle: Control BAR assignment",
         59: "cycle complete"}
ADVISORY = (
    (1 << 0, "PME ack"),
    (1 << 1, "L2"),
    (1 << 2, "PORT+0x804 bit 2"),
    (1 << 3, "PORT+0x820"),
    (1 << 4, "LTSSM 0x14"),
    (1 << 5, "LINKSTS bit 12"),
    (1 << 6, "PIPE idle"),
    (1 << 7, "PIPE lanes"),
    (1 << 8, "PORT_STATUS RUN clear"),
    (1 << 9, "PIPE idle after release"),
    (1 << 10, "Wi-Fi interrupt routing"),
    (1 << 11, "link_power"),
)
CORE_PHASES = ("NEW", "DOMAIN", "BOOTING", "READY", "FAILED", "STOPPED")
CORE_ERRORS = {0: "OK", -1: "ARGUMENT", -2: "STATE", -3: "IDENTITY", -4: "IO", -5: "TIMEOUT",
               -6: "MEMORY", -7: "FIRMWARE", -8: "PROTOCOL", -9: "QUARANTINED", -10: "CAPACITY"}
FIELDS = ("magic", "phase", "status", "step", "last", "advisory", "pad", "lanes",
          "core_phase", "core_error", "flags", "handoff_pad")


def decode(raw):
    if len(raw) != 48:
        raise ValueError(f"record is {len(raw)} bytes, expected 48")
    v = dict(zip(FIELDS, struct.unpack("<12I", raw)))
    if v["magic"] != 0x31534243:
        raise ValueError(f"bad magic {v['magic']:#x}")
    flags = v["flags"]
    return {
        "phase": f"{v['phase']} ({PHASES.get(v['phase'], 'unknown')})",
        "status": f"{v['status']:#010x}",
        "pcie_step": f"{v['step']} ({STEPS.get(v['step'], 'unknown')})",
        "last_wait_value": f"{v['last']:#010x}",
        "advisory_unsettled": [n for bit, n in ADVISORY if v["advisory"] & bit],
        "gpio_pad_now": f"{v['pad']:#010x} (PERST {'asserted' if v['pad'] & 15 == 2 else 'released' if v['pad'] & 15 == 3 else 'other'})",
        "gpio_pad_at_init": f"{v['handoff_pad']:#010x}",
        "lanes_mask": v["lanes"],
        "core_phase": CORE_PHASES[v["core_phase"]] if v["core_phase"] < len(CORE_PHASES) else v["core_phase"],
        "core_error": CORE_ERRORS.get(struct.unpack("<i", struct.pack("<I", v["core_error"]))[0],
                                      v["core_error"]),
        "flags": {"clamped": bool(flags & 1), "link_up": bool(flags & 2), "failed": bool(flags & 4),
                  "initial_drain_done": bool(flags & 8), "link_recovery_attempted": bool(flags & 16),
                  "link_recovered": bool(flags & 32),
                  "el2_relink": ("not tried", "not offered", "failed", "relinked")[flags >> 6 & 3],
                  "cold_admitted_without_cycle": bool(flags & 256),
                  "wifi_interrupt": ("none", "described, not routed", "invalid", "routed")[flags >> 9 & 3]},
    }


SNAP_FIELDS = ("root_command_status", "root_buses", "root_memory_window", "root_link_ctl_sta", "root_ltssm_debug",
               "port_ltssmctl_0x80", "port_linksts_0x208", "port_status_0x804", "port_appclk_0x800",
               "port_perst_0x82c", "port_pipe_0xa8", "port_0x820", "port_0x13c", "phy_0", "gpio_pad",
               "endpoint_identity")


def decode_snapshot(raw):
    """AppleCentauriBusSnapV1: magic CBN1 + 16 LE ULONGs (CentauriPcieCore.c snapshot())."""
    values = struct.unpack("<17I", raw)
    if values[0] != 0x314e4243:
        raise ValueError(f"bad snapshot magic {values[0]:#x}")
    out = {n: f"{v:#010x}" for n, v in zip(SNAP_FIELDS, values[1:])}
    buses, lnk, ltssm = values[2], values[4], values[5]
    out["summary"] = {"secondary_bus": buses >> 8 & 255, "subordinate_bus": buses >> 16 & 255,
                      "link_width": lnk >> 20 & 63, "link_speed": lnk >> 16 & 15,
                      "dll_active": bool(lnk >> 29 & 1), "ltssm": f"{ltssm & 63:#x}",
                      "port_link_up": bool(values[7] & 1), "perst": "asserted" if values[15] & 15 == 2 else
                      "released" if values[15] & 15 == 3 else "other"}
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("hex", nargs="?", help="record hex; read from stdin when omitted")
    parser.add_argument("--snapshot", help="AppleCentauriBusSnapV1 hex, decoded alongside")
    parser.add_argument("--relink", help="AppleCentauriBusRelinkV1 hex, decoded alongside")
    args = parser.parse_args()
    text = (args.hex or sys.stdin.read()).strip()
    out = decode(bytes.fromhex(text))
    if args.snapshot:
        out["snapshot"] = decode_snapshot(bytes.fromhex(args.snapshot.strip()))
    if args.relink:
        v = struct.unpack("<6I", bytes.fromhex(args.relink.strip()))
        if v[0] != 0x31524243:
            raise ValueError(f"bad relink magic {v[0]:#x}")
        signed = lambda x: struct.unpack("<i", struct.pack("<I", x))[0]
        out["relink"] = {"outcome": ("?", "not offered", "failed", "relinked")[v[1]] if v[1] < 4 else v[1],
                         "caps_status": signed(v[2]), "caps": v[3], "relink_status": signed(v[4]),
                         "relink_detail": v[5]}
    print(json.dumps(out, indent=2))


if __name__ == "__main__":
    main()
