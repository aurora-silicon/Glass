#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
pack-tunables.py - packs the ProRes engine's start-up settings, taken from the
user's own Mac, into the file AppleProRes.sys loads
(\\SystemRoot\\System32\\drivers\\apple-prores-t8142.bin).

Input: text, one setting per line, in the order the engine wants them. Blank
lines and '#' comments are ignored.
  <system|engine|wrapper|control> <hex offset in the block> <hex mask> <hex value>

Output: "APRI", version 1, chip, 4; then per block its number (1 to 4, in the
order above), its number of rows, and the rows (offset, mask, value). All
little-endian 32-bit words.
"""

import argparse
import pathlib
import struct

BLOCKS = {"system": 0x4000, "engine": 0x4000, "wrapper": 0x1000000, "control": 0x4000}


def main() -> None:
    parser = argparse.ArgumentParser(description="Pack ProRes start-up settings")
    parser.add_argument("--soc", type=lambda s: int(s, 0), default=0x8142)
    parser.add_argument("input", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    args = parser.parse_args()

    rows: dict[str, list[tuple[int, int, int]]] = {name: [] for name in BLOCKS}
    for number, raw in enumerate(args.input.read_text().splitlines(), 1):
        parts = raw.split("#", 1)[0].split()
        if not parts:
            continue
        if len(parts) != 4 or parts[0] not in BLOCKS:
            parser.error(f"{args.input}:{number}: expected '<block> <offset> <mask> <value>'")
        offset, mask, value = (int(p, 16) for p in parts[1:])
        if offset & 3 or offset >= BLOCKS[parts[0]] or not 0 < mask <= 0xFFFFFFFF or value & ~mask:
            parser.error(f"{args.input}:{number}: not a possible setting")
        if any(offset == row[0] for row in rows[parts[0]]):
            parser.error(f"{args.input}:{number}: {parts[0]} 0x{offset:x} is there twice")
        rows[parts[0]].append((offset, mask, value))

    data = bytearray(b"APRI" + struct.pack("<III", 1, args.soc, len(BLOCKS)))
    for number, (name, block) in enumerate(rows.items(), 1):
        if not 0 < len(block) <= 128:
            parser.error(f"{name}: {len(block)} settings, the driver takes 1 to 128")
        data += struct.pack("<II", number, len(block))
        for row in block:
            data += struct.pack("<III", *row)
    args.output.write_bytes(data)
    print(f"{args.output}: {len(data)} bytes, " + ", ".join(f"{len(v)} {k}" for k, v in rows.items()))


if __name__ == "__main__":
    main()
