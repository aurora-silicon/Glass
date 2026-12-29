#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Replay a persisted G17 refusal (AgxwRefusalRecord, driver 0.19.18.0) through
the production translator and job checks, and reproduce it byte for byte.

Input (a path, or - for stdin), any of:
  - the raw REG_BINARY bytes (4368, magic 'G17F');
  - `reg query <driver key> /v AgxwRefusalRecord` output;
  - a .reg export containing "AgxwRefusalRecord"=hex:...;
  - a replay's registry.txt (AgxwRefusalRecord=b:<hex>);
  - a bare hex string, or base64 (--base64, or detected when it is not hex).

The record's command bytes run through agxw_g17_job_check_command (the check
agxw_g17_job_submit runs; open's translate for a JOB_OPEN record) in a host
build of the production core (clang, ASan/UBSan, as the integration harnesses
build it), against the recorded retained width, height, layers, utile_config
and tib_blocks. The client VM's covers() is answered from the record (every
query mapped except the recorded refused one). The record is rebuilt with the
production filler and compared byte for byte (replay-refusal.c).

The command bytes are persisted only when the boot had the driver-key
REG_DWORD AgxwPersistRefusedPayload = 1 (the arm / diagnostic scripts set
it on bring-up boots). Without it the record has the status, detail,
mismatch, sizes and SHA-256 only, and there is nothing to replay.

Exit: 0 reproduced; 1 not reproduced; 2 unreadable, not a record, or the bytes
do not match the recorded SHA-256; 3 truncated record (not replayable); 4 no
command bytes (the payload switch was off).
"""
import argparse
import base64
import binascii
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CORE = ROOT / "drivers/AppleAgxWddm/core"
UAT = ROOT / "drivers/AppleAgxWddm/core"
KMD = ROOT / "drivers/AppleAgxWddm/core"
MAGIC = (0x46373147).to_bytes(4, "little")
SIZE = 0x110 + 4096
SOURCES = [HERE / "replay-refusal.c"] + \
    [CORE / f"agxw_g17_{n}.c" for n in ("job", "boot", "graph", "render", "sksm", "bundle",
                                         "translate", "refusal", "compute")] + \
    [CORE / "agxw_kernel_uat.c", UAT / "agx_uat.c"]


def record_bytes(raw, force_base64=False):
    if not force_base64 and len(raw) == SIZE and raw[:4] == MAGIC:
        return raw
    text = raw.decode("utf-16") if raw[:2] in (b"\xff\xfe", b"\xfe\xff") else \
        raw.decode("latin-1")
    for pattern in (r'"?AgxwRefusalRecord"?\s*=\s*hex:([0-9a-fA-F,\\\s]+)',
                    r"AgxwRefusalRecord\s+REG_BINARY\s+([0-9a-fA-F]+)",
                    r"^AgxwRefusalRecord=b:([0-9a-fA-F]*)$"):
        m = re.search(pattern, text, re.M)
        if m:
            return bytes.fromhex(re.sub(r"[^0-9a-fA-F]", "", m.group(1)))
    compact = re.sub(r"\s", "", text)
    if not force_base64 and re.fullmatch(r"[0-9a-fA-F]*", compact) and len(compact) % 2 == 0:
        return bytes.fromhex(compact)
    try:
        return base64.b64decode(compact, validate=True)
    except (binascii.Error, ValueError):
        return b""


def build(work):
    """The tool, rebuilt when a source or header changed (keyed by their hashes)."""
    inputs = SOURCES + sorted(CORE.glob("*.h")) + sorted(UAT.glob("*.h")) + sorted(KMD.glob("*.h"))
    key = hashlib.sha256(b"".join(hashlib.sha256(p.read_bytes()).digest()
                                  for p in inputs)).hexdigest()[:16]
    exe = work / f"replay-refusal-{key}"
    if exe.exists():
        return exe, key
    cc = os.environ.get("CC", "clang")
    cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-fsanitize=address,undefined",
           "-fno-sanitize-recover=undefined", "-fno-omit-frame-pointer", "-I", str(CORE), "-I",
           str(UAT), "-I", str(KMD)] + [str(p) for p in SOURCES] + ["-o", str(exe)]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        sys.stderr.write(p.stdout + p.stderr)
        raise SystemExit("replay-refusal: build failed")
    return exe, key


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input", nargs="?", default="-")
    ap.add_argument("--base64", action="store_true", help="the input is base64")
    ap.add_argument("--work", type=Path, default=ROOT / "build/agx-wddm-g17-refusal-replay",
                    help="where the tool is built and the extracted record is written")
    args = ap.parse_args()
    raw = sys.stdin.buffer.read() if args.input == "-" else Path(args.input).read_bytes()
    record = record_bytes(raw, args.base64)
    args.work.mkdir(parents=True, exist_ok=True)
    exe, key = build(args.work)
    extracted = args.work / f"record-{hashlib.sha256(record).hexdigest()[:16]}.bin"
    extracted.write_bytes(record)
    p = subprocess.run([str(exe), str(extracted)], capture_output=True, text=True)
    try:
        result = json.loads(p.stdout.strip().splitlines()[-1])
    except (ValueError, IndexError):
        result = {"result": "tool_error", "output": p.stdout + p.stderr}
    result.update({"exit": p.returncode, "record_sha256": hashlib.sha256(record).hexdigest(),
                   "record_bytes": len(record), "tool": exe.name, "tool_key": key})
    print(json.dumps(result))
    return p.returncode


if __name__ == "__main__":
    sys.exit(main())
