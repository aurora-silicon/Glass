#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
pack-tunables.py - packs the ProRes engine's start-up settings, taken from the
user's own Mac, into the file AppleProRes.sys loads
(\\SystemRoot\\System32\\drivers\\apple-prores-t<chip>.bin).

Input: text, one setting per line, in the order the engine wants them. Blank
lines and '#' comments are ignored.
  <system|engine|wrapper|control> <hex offset in the block> <hex mask> <hex value>

Output: "APRI", version 1, chip, active_block_count; then per active block its
number (1=system, 2=engine, 3=wrapper, 4=control, in ascending order), its
number of rows, and the rows (offset, mask, value). All little-endian 32-bit
words.

Supported SoC block layouts:
  - 0x8142 (M5), 0x6050/0x6051 (M5 Pro/Max): 4 blocks (system, engine, wrapper, control)
  - 0x6040/0x6041 (M4 Pro/Max): 3 blocks (system, engine, wrapper)
  - 0x8140 (A18 Pro): 2 blocks (engine, wrapper; 32 KiB wrapper limit)
"""

import argparse
import pathlib
import struct

BLOCK_ORDER = ("system", "engine", "wrapper", "control")
DEFAULT_LIMITS = {"system": 0x4000, "engine": 0x4000, "wrapper": 0x1000000, "control": 0x4000}
SOC_LIMITS: dict[int, dict[str, int]] = {
    0x8142: DEFAULT_LIMITS,
    0x6050: DEFAULT_LIMITS,
    0x6051: DEFAULT_LIMITS,
    0x6040: {"system": 0x4000, "engine": 0x4000, "wrapper": 0x1000000},
    0x6041: {"system": 0x4000, "engine": 0x4000, "wrapper": 0x1000000},
    0x8140: {"engine": 0x4000, "wrapper": 0x8000},
}


def main() -> None:
    parser = argparse.ArgumentParser(description="Pack ProRes start-up settings")
    parser.add_argument("--soc", type=lambda s: int(s, 0), default=0x8142)
    parser.add_argument("input", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    args = parser.parse_args()

    limits = SOC_LIMITS.get(args.soc, DEFAULT_LIMITS)
    rows: dict[str, list[tuple[int, int, int]]] = {name: [] for name in BLOCK_ORDER if name in limits}
    for number, raw in enumerate(args.input.read_text().splitlines(), 1):
        parts = raw.split("#", 1)[0].split()
        if not parts:
            continue
        if len(parts) != 4 or parts[0] not in limits:
            parser.error(f"{args.input}:{number}: expected '<{'|'.join(rows)}> <offset> <mask> <value>'")
        offset, mask, value = (int(p, 16) for p in parts[1:])
        if offset & 3 or offset >= limits[parts[0]] or not 0 < mask <= 0xFFFFFFFF or value & ~mask:
            parser.error(f"{args.input}:{number}: not a possible setting")
        if any(offset == row[0] for row in rows[parts[0]]):
            parser.error(f"{args.input}:{number}: {parts[0]} 0x{offset:x} is there twice")
        rows[parts[0]].append((offset, mask, value))

    data = bytearray(b"APRI" + struct.pack("<III", 1, args.soc, len(rows)))
    for number, name in enumerate(BLOCK_ORDER, 1):
        if name not in rows:
            continue
        block = rows[name]
        if not 0 < len(block) <= 128:
            parser.error(f"{name}: {len(block)} settings, the driver takes 1 to 128")
        data += struct.pack("<II", number, len(block))
        for row in block:
            data += struct.pack("<III", *row)
    args.output.write_bytes(data)
    print(f"{args.output}: {len(data)} bytes, " + ", ".join(f"{len(v)} {k}" for k, v in rows.items()))


if __name__ == "__main__":
    main()
