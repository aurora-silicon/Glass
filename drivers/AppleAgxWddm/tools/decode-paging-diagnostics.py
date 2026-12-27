#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode a persisted AgxwPagingDiagnostics blob into named fields.

The blob is written to the driver's registry key during TDR recovery, and is
the only telemetry that survives a boot in which the guest never became
reachable.  Pull it from the guest with:

    ssh <guest> 'powershell -NoProfile -c "$p = Get-ItemProperty
      \\"HKLM:\\SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0002\\";
      [Convert]::ToBase64String($p.AgxwPagingDiagnostics)"' | tr -d '\r\n ' | base64 -d > diag.bin

Field offsets are derived by compiling agxw_contract.h, never transcribed, so
this cannot drift from the contract the way a hand-written table does.  The
struct only ever grows at the tail, so an older blob still decodes: fields past
its struct_size are reported as absent rather than read out of bounds.

Usage: decode-paging-diagnostics.py diag.bin [--all]
       (default prints only non-zero fields)
"""
from __future__ import annotations

import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
REPO = TOOLS.parents[2]
HEADER = TOOLS.parent / "core" / "agxw_diagnostics.h"

FORMATS = {
    "uint64_t": ("<Q", 8), "int64_t": ("<q", 8),
    "uint32_t": ("<I", 4), "int32_t": ("<i", 4),
    "uint16_t": ("<H", 2), "int16_t": ("<h", 2),
    "uint8_t": ("<B", 1), "int8_t": ("<b", 1),
}


def struct_fields() -> list[tuple[str, str]]:
    source = HEADER.read_text()
    start = source.index("struct agxw_paging_diagnostics")
    end = source.index("\n};", start)
    body = source[source.index("{", start) + 1:end]
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    body = re.sub(r"//[^\n]*", "", body)
    pattern = r"\b(" + "|".join(FORMATS) + r")\s+([A-Za-z_]\w*)\s*(\[[^\]]*\])?\s*;"
    return [(m.group(1), m.group(2)) for m in re.finditer(pattern, body)]


def offsets() -> list[tuple[str, str, int, int]]:
    """Ask the compiler, so padding and alignment are never guessed."""
    fields = struct_fields()
    lines = ["#include <stdio.h>", "#include <stddef.h>", "#include <stdint.h>",
             f'#include "{HEADER}"', "int main(void){"]
    for typ, name in fields:
        lines.append(
            f'  printf("%s|%s|%zu|%zu\\n","{name}","{typ}",'
            f"offsetof(struct agxw_paging_diagnostics,{name}),"
            f"sizeof(((struct agxw_paging_diagnostics*)0)->{name}));")
    lines += ['  printf("TOTAL||%zu|0\\n", sizeof(struct agxw_paging_diagnostics));',
              "  return 0;}"]
    with tempfile.TemporaryDirectory() as tmp:
        csrc = Path(tmp) / "off.c"
        cbin = Path(tmp) / "off"
        csrc.write_text("\n".join(lines))
        subprocess.run(["cc", "-I", str(REPO), "-o", str(cbin), str(csrc)], check=True)
        text = subprocess.run([str(cbin)], check=True, capture_output=True, text=True).stdout
    parsed = []
    for line in text.splitlines():
        name, typ, off, size = line.split("|")
        parsed.append((name, typ, int(off), int(size)))
    return parsed


def main(argv: list[str]) -> int:
    if not argv or argv[0] in ("-h", "--help"):
        print(__doc__)
        return 0
    blob = Path(argv[0]).read_bytes()
    show_all = "--all" in argv
    magic, version, size = struct.unpack_from("<III", blob, 0)
    print(f"magic 0x{magic:08x}  version {version}  struct_size {size}  file {len(blob)} bytes")
    if magic != 0x44504741:
        print("not an AgxwPagingDiagnostics blob (bad magic)", file=sys.stderr)
        return 2
    if size != len(blob):
        print(f"note: struct_size {size} != file size {len(blob)}", file=sys.stderr)

    shown = 0
    for name, typ, off, total in offsets():
        if name == "TOTAL":
            continue
        fmt, width = FORMATS[typ]
        if off + total > len(blob):
            if show_all:
                print(f"{name:<52} (absent: field added after this blob's version)")
            continue
        values = [struct.unpack_from(fmt, blob, off + i * width)[0]
                  for i in range(total // width)]
        if not show_all and all(v == 0 for v in values):
            continue
        shown += 1
        if len(values) == 1:
            value = values[0]
            extra = f"  (0x{value:x})" if value > 9 else ""
            print(f"{name:<52} {value}{extra}")
        else:
            print(f"{name:<52} {values}")
    print(f"\n--- {shown} fields shown")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
