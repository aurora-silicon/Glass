#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Replay firmware messages through the five linked boot backends, without hardware."""

import argparse
import hashlib
import json
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
CORE = HERE.parents[1] / "drivers/AppleAgxWddm/core"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=False)

    # Use the actual file-local transports and clock entry points. Only the
    # hardware-facing DMA and mailbox callbacks are replaced by the replay.
    sources = [HERE / "rtkit-replay.c"]
    for number, chip, transport, clock in [
        (14, "g14_v27_2", "g14_rtkit_tr", "admit_clock(b, &b->config)"),
        (15, "g15", "g15_rtkit_tr_boot", "admit_clock(b)"),
        (16, "g16x", "g16x_rtkit_tr", None),
    ]:
        unit = out / f"{chip}.c"
        shim = (
            f'#include "agxw_{chip}_boot.c"\n'
            f"const struct agxw_rtkit_transport *transport{number}(void) "
            f"{{ return &{transport}; }}\n"
        )
        if clock:
            shim += f"int clock{number}(struct agxw_g17_boot *b) {{ return {clock}; }}\n"
        unit.write_text(shim)
        sources.append(unit)

    sources.extend(CORE / name for name in (
        "agxw_agx3_boot.c", "agxw_g18_boot.c", "agxw_boot_common.c",
        "agxw_rtkit_common.c", "agxw_agx3_graph.c", "agxw_kernel_uat.c", "agx_uat.c",
    ))
    binary = out / "replay"
    command = [
        "clang", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-I", str(CORE), *map(str, sources), "-o", str(binary),
    ]
    with (out / "build.log").open("w") as log:
        build = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT)
    status = build.returncode
    if not status:
        with (out / "run.log").open("w") as log:
            status = subprocess.run([binary], stdout=log, stderr=subprocess.STDOUT).returncode

    inputs = [*sources, Path(__file__).resolve(), *CORE.glob("*.h"), *CORE.glob("agxw_*_boot.c")]
    files = [*inputs, *(f for f in out.iterdir() if f.is_file())]
    receipt = {
        "result": "failed" if status else "passed",
        "hardware": False,
        "compile": command,
        "sha256": {str(f): hashlib.sha256(f.read_bytes()).hexdigest() for f in sorted(set(files))},
    }
    (out / "result.json").write_text(json.dumps(receipt, indent=2) + "\n")
    print(receipt["result"], out / "result.json")
    return status


if __name__ == "__main__":
    raise SystemExit(main())
