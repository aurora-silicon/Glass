#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Differential E2E: the J813 KMD's client VA rules vs Linux e50ba38's on M5.

The Rust reference (reference.rs: verbatim e50ba38 excerpts, SHA-pinned) gives
Linux's verdict for VM_BIND, the pages a byte range or DMA buffer touches,
command pointers (user_range_contains), the USC window
(QueueUscWindow::validate), VM_CREATE and GET_PARAMS. The C replay (replay.c)
gives the production verdicts: the J813 profile's v3/v5 submit-record checks,
the DMA fetch through agxw_dma_fetch_command_profile (the KMD's entry point,
over a UAT image that maps every page the buffer touches), the job's
translate_covers, the USC context validator, the paging guard, and the
winsys's bind, read-range and USC-base validators over the layout the
published params describe. Every verdict must equal Linux's except the
documented differences.

Linux's verdicts are independent of the KMD only for the user-window bounds,
DRIVER_BASE, USER_END, alignment and the USC rules. For the KMD-owned ranges
reference.rs is given the KMD's own driver range, so there "equal to Linux"
holds by construction, and the evidence is the C verdicts: every KMD-owned
range in a client device VM is probed at its first byte, its last byte,
straddling either edge and whole. The KMD refuses it as a read or clean range,
a DMA buffer, a command pointer and a USC window. A bind into it is refused
only by the winsys's user-mode validator; the KMD drops the bind's entries
with the paging guard (and, from 0x10_0200_0000, reserves the range in
VidMm). Mutants that each weaken one check must make a comparison fail.
See FAILURE-MODEL.md. Offline: no hardware, nothing fetched."""
import argparse
import collections
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
CORE = ROOT / "drivers/AppleAgxWddm/core"
KMD = ROOT / "drivers/AppleAgxWddm/core"
UAT = ROOT / "drivers/AppleAgxWddm/core"
PROFILE_C = CORE / "agxw_profile.c"
CONTRACT_C = CORE / "agxw_contract.c"
PAGING_C = CORE / "agxw_paging.c"
PARAMS_C = CORE / "agxw_agx3_params.c"
JOB_C = CORE / "agxw_agx3_job.c"
DMA_C = CORE / "agxw_dma_copy.c"
C_SOURCES = [PROFILE_C, CONTRACT_C, PAGING_C, PARAMS_C, DMA_C, UAT / "agx_uat.c"]
HEADERS = [CORE / n for n in ("agxw_profile.h", "agxw_contract.h", "agxw_paging.h",
                              "agxw_agx3_params.h", "agxw_agx3_translate.h",
                              "agxw_dma_copy.h")] + [UAT / "agx_uat.h"]
JOB_REPLAY = ROOT / "integration/agx-wddm-g17-job/replay.c"
JOB_RUN = ROOT / "integration/agx-wddm-g17-job/run.py"
TREE = ROOT  # the driver sources; --tree points it at an export (use_tree)

LINUX_REVISION = "e50ba38b24140fc0751b811ea093c8f843bcec76"
DEFAULT_LINUX = "/path/to/aurora-silicon/linux"
ASAHI = "drivers/gpu/drm/asahi"
LINUX_SHA = {
    "pgtable.rs": "ca3557b9a1c8c421b131fb7cb8a252ad510f8d1648208164ec6e9ea730e4c7ab",
    "util.rs": "a2a661f64f9c57d9fd154bb6bcb033a3ed2fd73c2cea826afec92946c7a5b68d",
    "m5/drm.rs": "d1b26bb5cd3cdc3747d465f6b59bf3de2bca52dd13709220c11ad465e271e509",
    "m5/command.rs": "401f084a3feb20bbd8f31bc5f2a280f80ac2e9b13acb27e45cd91a2a4ea336e3",
    "m5/vm_layout.rs": "88616d01f96b22b532f8f1fa70ec7da7cfec5a03496b4e9598d3c67f0c9d84b6",
    "m5/live_boot.rs": "6685175785c11a2d6cd839130d33425dc11d17d883f8249513ce549dee495873",
    "file.rs": "f6e0f13f1f8c332b2f923dfc3bd1218cd9cf340d07f1bd810c48576b686d181f",
}
MIN_EXCERPTS = 13

P = 0x4000
G4 = 1 << 32
M64 = (1 << 64) - 1
DRIVER_BASE = 0x10_0000_0000
KS, KE = 0x10_0040_0000, 0x18_0000_0000           # the KMD's driver range
COMPACT_END = 0x11_0000_0000
LEAF = 2048 * P                                   # one AGX leaf table, 32 MiB
RESERVED = (KS + LEAF - 1) & ~(LEAF - 1)          # DxgkCbReserveGpuVirtualAddressRange base
DATA_START, DATA_END = 0x40_0000_0000, 0x80_0000_0000
USC = 0x100_0000_0000
USER_START, USER_END = 0x4000, (1 << 42) - 0x8000
ZERO_PAGES = (0x1_0000_0000, 0x1_0002_0000)       # Honeykrisp's zero + scratch pages
DMA_HEADER = 16                                   # sizeof(struct agxw_dma_header)
DMA_MAX = (16 << 20) + DMA_HEADER                 # AgxwSubmitArgumentsValidate's DmaBufferSize bound
DMA_COPY_OK, DMA_COPY_ERR_RANGE = 0, -2           # agxw_dma_copy.h

# The job core's objects in the client VM (va, bytes, guard pages). Hand-written
# here and compared with the job replay's hand-written x_objects, which the job
# suite checks against the core's real leaves for one 256x256 job (and the J813
# 2026-09-12 hardware log). Nothing is enumerated at runtime: a placement
# change is a failure (FAILURE-MODEL 11).
OBJECTS = [
    ("usc_directory", 0x11_0000_0000, 0x400000, 2), ("usc_freelist", 0x11_0040_8000, 0x4000, 1),
    ("pb_block0", 0x10_0040_0000, 0x80000, 2), ("pb_block1", 0x10_0048_8000, 0x80000, 2),
    ("pb_block2", 0x10_0051_0000, 0x80000, 2), ("page_list", 0x10_0059_8000, 0x1c000, 2),
    ("metrics", 0x10_005c_0000, 0x4000, 2), ("scene", 0x10_005d_0000, 0x4000, 2),
    ("discard", 0x10_005e_0000, 0x8000, 2), ("target", 0x10_005f_0000, 0x4000, 2),
    ("tpc", 0x10_0060_0000, 0x4000, 2), ("deflake", 0x10_0061_0000, 0x4000, 2),
    ("ta_status", 0x10_0062_0000, 0x4000, 2), ("fragment_status", 0x10_0063_0000, 0x4000, 2),
    ("auxiliary", 0x10_0064_0000, 0x8000, 2), ("compute", 0x10_0065_0000, 0x28000, 2),
] + [(f"usc_block{k}", 0x11_0041_0000 + k * 0x208000, 0x200000, 2) for k in range(19)]

# One plausible weakening per check (FAILURE-MODEL 13); each must change a verdict.
MUTANTS = [
    (PROFILE_C, "profile_user_start_driver_base",
     "     UINT64_C(0x4000),\n     (UINT64_C(1) << 42) - UINT64_C(0x8000),",
     "     UINT64_C(0x1000000000),\n     (UINT64_C(1) << 42) - UINT64_C(0x8000),"),
    (PROFILE_C, "profile_private_start_late", "     AGXW_J813_DRIVER_START,\n",
     "     AGXW_J813_DRIVER_START + UINT64_C(0x4000),\n"),
    (PROFILE_C, "profile_private_end_short", "     AGXW_J813_DRIVER_END,\n",
     "     AGXW_J813_DRIVER_END - UINT64_C(0x4000),\n"),
    (PROFILE_C, "profile_overlap_low_edge",
     "return end <= profile->private_start || address >= profile->private_end;",
     "return end <= profile->private_start + 1u || address >= profile->private_end;"),
    (PROFILE_C, "profile_overlap_high_edge",
     "return end <= profile->private_start || address >= profile->private_end;",
     "return end <= profile->private_start || address + 1u >= profile->private_end;"),
    (PROFILE_C, "usc_below_driver_base", "        ctx->usc_exec_base < profile->driver_base ||\n", ""),
    (PROFILE_C, "usc_any_alignment",
     "(profile->id == AGXW_PROFILE_J813 && (ctx->usc_exec_base & (usc_window - 1u)) != 0u)", "0"),
    (PROFILE_C, "usc_base_page_only",
     "return agxw_profile_user_range(profile, ctx->usc_exec_base, usc_window) ? 0 : -1;",
     "return agxw_profile_user_range(profile, ctx->usc_exec_base, AGXW_PAGE_SIZE) ? 0 : -1;"),
    (PROFILE_C, "submit_read_ranges_unchecked",
     "        !agxw_profile_ranges_valid(profile, read, reads) ||\n", ""),
    (PROFILE_C, "reservation_short",
     "end = profile->private_end & ~(leaf_coverage - 1u);",
     "end = (profile->private_end - 1u) & ~(leaf_coverage - 1u);"),
    (CONTRACT_C, "layout_internal_from_kernel_min",
     "    out->internal_start = AGXW_J813_DRIVER_START;",
     "    out->internal_start = AGXW_J813_DRIVER_END - vm_kernel_min_size;"),
    (CONTRACT_C, "layout_overlap_low_edge",
     "    /* Half-open intervals overlap iff each start is below the other's end. */\n"
     "    if (base < layout->internal_end && layout->internal_start < end)",
     "    /* Half-open intervals overlap iff each start is below the other's end. */\n"
     "    if (base < layout->internal_end && layout->internal_start + AGXW_PAGE_SIZE < end)"),
    (CONTRACT_C, "layout_user_start_unchecked",
     "    if (base < layout->user_start || end > layout->user_end)\n        return 0;\n"
     "    /* Half-open",
     "    if (end > layout->user_end)\n        return 0;\n    /* Half-open"),
    (PAGING_C, "guard_misses_last_page", "hi = va_end < range_end ? va_end : range_end;",
     "hi = va_end < range_end ? va_end : range_end - native;"),
    (PAGING_C, "guard_misses_first_page", "lo = va0 > range_start ? va0 : range_start;",
     "lo = va0 > range_start ? va0 : range_start + native;"),
    (JOB_C, "cmd_below_driver_base", "address < DRIVER_BASE ||\n        ", ""),
    (JOB_C, "cmd_driver_range_low_edge", "address + size > KERNEL_START))",
     "address + size > KERNEL_START + 1u))"),
    (JOB_C, "cmd_driver_range_high_edge", "(address < KERNEL_END && address + size > KERNEL_START)",
     "(address + 1u < KERNEL_END && address + size > KERNEL_START)"),
    (JOB_C, "cmd_past_user_end", "address + size > USER_END ||", "address + size > USER_END + PAGE ||"),
    (PARAMS_C, "params_vm_start_driver_base", "out->vm_start = profile->user_start;",
     "out->vm_start = profile->driver_base;"),
    (PARAMS_C, "params_kernel_min_driver_range", "out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;",
     "out->vm_kernel_min_size = profile->private_end - profile->private_start;"),
    # FAILURE-MODEL 14(a): the DMA fetch walks and copies whatever VA it is given.
    (DMA_C, "dma_range_unchecked",
     "    if (!agxw_profile_user_range(profile, gpu_va, size))\n"
     "        return AGXW_DMA_COPY_ERR_RANGE;\n", ""),
    # FAILURE-MODEL 15: the winsys admits any page-aligned USC base.
    (CONTRACT_C, "winsys_usc_base_page_unchecked",
     "    if (!agxw_va_layout_range_is_user(layout, ctx->usc_exec_base,\n"
     "                                      AGXW_PAGE_SIZE)) {\n        return -1;\n    }\n", ""),
]
SANITIZED = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-fsanitize=address,undefined",
             "-fno-sanitize-recover=undefined", "-fno-omit-frame-pointer"]


def use_tree(tree):
    """Takes every driver source, header and mutant anchor from <tree>/drivers, e.g. an export
    of another commit's driver source; the harness (this folder, the job replay) stays this
    checkout's."""
    global TREE, CORE, KMD, UAT, PROFILE_C, CONTRACT_C, PAGING_C, PARAMS_C, JOB_C, DMA_C
    global C_SOURCES, HEADERS, MUTANTS
    old_core = CORE
    TREE = tree
    CORE = tree / "drivers/AppleAgxWddm/core"
    KMD = tree / "drivers/AppleAgxWddm/core"
    UAT = tree / "drivers/AppleAgxWddm/core"
    PROFILE_C, CONTRACT_C, PAGING_C = CORE / "agxw_profile.c", CORE / "agxw_contract.c", CORE / "agxw_paging.c"
    PARAMS_C, JOB_C, DMA_C = CORE / "agxw_agx3_params.c", CORE / "agxw_agx3_job.c", CORE / "agxw_dma_copy.c"
    C_SOURCES = [PROFILE_C, CONTRACT_C, PAGING_C, PARAMS_C, DMA_C, UAT / "agx_uat.c"]
    HEADERS = [CORE / n for n in ("agxw_profile.h", "agxw_contract.h", "agxw_paging.h",
                                  "agxw_agx3_params.h", "agxw_agx3_translate.h",
                                  "agxw_dma_copy.h")] + [UAT / "agx_uat.h"]
    MUTANTS = [(CORE / source.relative_to(old_core), name, old, new)
               for source, name, old, new in MUTANTS]


def rel(p):
    """A source's name in the receipt: relative to the driver tree or to this checkout."""
    for base in (TREE, ROOT):
        try:
            return str(p.relative_to(base))
        except ValueError:
            pass
    return str(p)


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Rng:
    """splitmix64: identical on every Python version."""

    def __init__(self, seed):
        self.state = seed & M64

    def next(self):
        self.state = (self.state + 0x9E3779B97F4A7C15) & M64
        z = self.state
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M64
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M64
        return z ^ (z >> 31)


def extract_covers(job_text):
    """job.c's address constants and translate_covers, for replay.c."""
    want = ("PAGE", "PHYS42", "DRIVER_BASE", "COMPACT_END", "USER_START", "USER_END",
            "KERNEL_START", "KERNEL_END")
    defines = [m.group(0) for m in re.finditer(r"^#define (\w+) .*$", job_text, re.M)
               if m.group(1) in want]
    if len(defines) != len(want):  # not assert: python -O strips asserts
        raise RuntimeError(f"agxw_agx3_job.c: constants {len(defines)}/{len(want)}")
    start = job_text.index("static int translate_covers(")
    depth, i = 0, job_text.index("{", start)
    while True:
        depth += {"{": 1, "}": -1}.get(job_text[i], 0)
        i += 1
        if depth == 0:
            break
    return ("/* Generated by run.py from agxw_agx3_job.c; do not edit. */\n" +
            "\n".join(defines) + "\n" + job_text[start:i] + "\n")


def c_value(expr, defs, seen=()):
    """One of the job replay's address expressions, with C's meaning: numbers, UINT64_C(n),
    names from the replay's own #defines, +, -, ?: and parentheses (uint64 arithmetic).
    Anything else raises; nothing is read as 0 (REPAIR-20261118, items 1-2)."""
    tokens = re.findall(r"0[xX][0-9a-fA-F]+|\d+|\w+|\S", expr)
    pos = 0

    def take(want=None):
        nonlocal pos
        t = tokens[pos] if pos < len(tokens) else None
        if t is None or (want is not None and t != want):
            raise ValueError(f"job table: expected {want or 'a term'} at {t!r} in {expr!r}")
        pos += 1
        return t

    def number(t):
        if not re.fullmatch(r"0[xX][0-9a-fA-F]+|0|[1-9]\d*", t):
            raise ValueError(f"job table: not a plain number {t!r} in {expr!r}")
        return int(t, 0)

    def primary():
        t = take()
        if t == "(":
            v = cond()
            take(")")
            return v
        if t == "UINT64_C":
            take("(")
            v = number(take())
            take(")")
            return v
        if t[0].isdigit():
            return number(t)
        if re.fullmatch(r"[A-Za-z_]\w*", t) and t in defs and t not in seen:
            return c_value(defs[t], defs, seen + (t,))
        raise ValueError(f"job table: unknown name or token {t!r} in {expr!r}")

    def add():
        v = primary()
        while pos < len(tokens) and tokens[pos] in ("+", "-"):
            r = primary() if take() == "+" else -primary()
            v = (v + r) & M64
        return v

    def cond():
        v = add()
        if pos < len(tokens) and tokens[pos] == "?":
            take("?")
            a = cond()
            take(":")
            b = cond()
            return a if v else b
        return v

    value = cond()
    if pos != len(tokens):
        raise ValueError(f"job table: trailing {tokens[pos:]} in {expr!r}")
    return value


def parse_job_objects(text):
    """x_objects and the USC blocks from the job suite's replay, as the job suite builds it.

    Since 949b637 the table's addresses are expressions over AGXW_G17_COLD_MODEL (two
    placements). They are evaluated with the replay's own #ifndef default, the placement the job
    suite builds and proves (job/run.py passes no -D for it). Every entry must evaluate; an entry
    that does not is an error, never a skipped row. Returns (objects, model, table entries)."""
    defs = {}
    for m in re.finditer(r"^#define ([A-Za-z_]\w*)[ \t]+(.*?)[ \t]*(?:/\*.*|//.*)?$", text, re.M):
        if defs.setdefault(m.group(1), m.group(2)) != m.group(2):
            raise ValueError(f"job replay: {m.group(1)} is defined twice, differently")
    match = re.search(r"\} x_objects\[\] = \{(.*?)\};", text, re.S)
    if not match:
        raise ValueError("job replay: no x_objects table")
    body, entries, depth, start = match.group(1), [], 0, None
    for i, ch in enumerate(body):
        if ch == "{":
            depth += 1
            if depth == 1:
                start = i + 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                entries.append(body[start:i])
        elif depth == 0 and not (ch.isspace() or ch == ","):
            raise ValueError(f"job replay: x_objects holds {ch!r} outside an entry")
    if depth != 0 or not entries:
        raise ValueError(f"job replay: x_objects has {len(entries)} entries, braces depth {depth}")
    objects = []
    for entry in entries:
        fields, level, last = [], 0, 0
        for i, ch in enumerate(entry):
            level += {"(": 1, ")": -1}.get(ch, 0)
            if ch == "," and level == 0:
                fields.append(entry[last:i])
                last = i + 1
        fields.append(entry[last:])
        if len(fields) != 3:
            raise ValueError(f"job replay: x_objects entry {{{entry}}} has {len(fields)} fields")
        objects.append(tuple(c_value(f.strip(), defs) for f in fields))
    base, stride = c_value("X_USC_BLOCK0", defs), c_value("X_USC_BLOCK_STRIDE", defs)
    for k in range(19):
        objects.append((base + k * stride, 0x200000, 2))
    # None for a table older than the switch; a table that uses it without its default fails
    # above, on the unknown name.
    model = {"AGXW_G17_COLD_MODEL": c_value("AGXW_G17_COLD_MODEL", defs)
             if "AGXW_G17_COLD_MODEL" in defs else None}
    return sorted(objects), model, len(entries)


def kmd_ranges():
    """Every range the KMD owns in a client device VM: (name, start, end)."""
    ranges = [("driver_range", KS, KE), ("compact_aperture", KS, COMPACT_END),
              ("usc_pool_range", COMPACT_END, KE), ("guarded_head", KS, RESERVED),
              ("reserved_per_process", RESERVED, KE)]
    for name, va, nbytes, guards in OBJECTS:
        ranges.append((name, va, va + nbytes))
        ranges.append((f"{name}+guards", va, va + nbytes + guards * P))
        ranges.append((f"{name}.guards", va + nbytes, va + nbytes + guards * P))
    return ranges


def overlap_pages(va, size):
    lo, hi = max(va, KS), min(va + size, KE)
    if lo >= hi:
        return 0
    return (((hi - 1) // P) - (lo // P)) + 1


def window_overlaps_driver(base):
    return base < KE and base + G4 > KS


def generate_cases():
    """(id, kind, va, size, class) rows; class is 'walk:<range>:<probe>', 'grid' or 'random'."""
    rows, seen = [], set()

    def add(cls, kind, va, size):
        if va < 0 or va > M64 or size < 0 or size > M64 or (kind, va, size) in seen and cls == "grid":
            return
        seen.add((kind, va, size))
        rows.append((f"c{len(rows)}", kind, va, size, cls))

    for name, a, b in kmd_ranges():
        page_probes = {"first_page": (a, P), "last_page": (b - P, P), "straddle_low": (a - P, 2 * P),
                       "straddle_high": (b - P, 2 * P), "whole": (a, b - a)}
        byte_probes = {"first_byte": (a, 1), "last_byte": (b - 1, 1), "straddle_low_byte": (a - 1, 2),
                       "straddle_high_byte": (b - 1, 2)}
        for probe, (va, size) in page_probes.items():
            for kind in ("bind", "pages", "cmd"):
                add(f"walk:{name}:{probe}", kind, va, size)
        for probe, (va, size) in byte_probes.items():
            for kind in ("pages", "cmd"):
                add(f"walk:{name}:{probe}", kind, va, size)
        for base in sorted({a & ~(G4 - 1), (b - 1) & ~(G4 - 1)}):
            add(f"walk:{name}:usc_window", "usc", base, 0)

    boundaries = [0, P, 2 * P, G4 - P, G4, ZERO_PAGES[0] + 0x10000, ZERO_PAGES[1], DRIVER_BASE - P,
                  DRIVER_BASE, DRIVER_BASE + 0x18000, KS - P, KS, KS + P, RESERVED - P, RESERVED,
                  RESERVED + P, COMPACT_END - P, COMPACT_END, COMPACT_END + P, KE - P, KE, KE + P,
                  DATA_START, DATA_END, USC - P, USC, USC + G4, USER_END - P, USER_END,
                  USER_END + P, (1 << 42) - P, 1 << 42, M64 + 1 - P]
    sizes = [0, 1, 4, 8, P - 1, P, 2 * P, 0x10000, 0x20000, 0x400000, LEAF, G4, 1 << 40, 1 << 63,
             M64 + 1 - P]
    for boundary in boundaries:
        for offset in (-P, -1, 0, 1, P):
            for size in sizes:
                for kind in ("bind", "pages", "cmd"):
                    add("grid", kind, boundary + offset, size)
    for k in range(1 << 10):
        for offset in (0, P, -P, G4 >> 1):
            add("grid", "usc", k * G4 + offset, 0)
    for base in (M64 + 1 - G4, M64 + 1 - 2 * G4, 1 << 42, (1 << 42) - G4):
        add("grid", "usc", base, 0)
    for start, end in ((KS, KE), (DRIVER_BASE, KE), (DRIVER_BASE, KE + P), (KS, COMPACT_END),
                       (COMPACT_END - P, KE), (KS + 1, KE), (KS, KS + 0x1fffc000)):
        add("grid", "vmcreate", start, end - start)

    rng = Rng(0x4731_3756_4100_0001)
    points = [ZERO_PAGES[0], DRIVER_BASE, KS, RESERVED, COMPACT_END, KE, DATA_START, USC, USER_END]
    for _ in range(6000):
        r = rng.next()
        if r & 3 == 0:
            va = rng.next() & ((1 << 43) - 1)
        else:
            va = points[rng.next() % len(points)] + ((rng.next() % (1 << 26)) - (1 << 25))
        if r & 4:
            va &= ~(P - 1)
        size = [P, 2 * P, 0x10000, rng.next() % (1 << 24), rng.next() % (1 << 34), 1][rng.next() % 6]
        if r & 8:
            size = (size + P - 1) & ~(P - 1)
        add("random", ["bind", "pages", "cmd"][rng.next() % 3], va & M64, size)

    # DMA buffers, DmaBufferSize in (16, 16 MiB + 16] (FAILURE-MODEL 14). Appended so the rows
    # above keep their ids. The walk's byte probes use the smallest buffer the KMD receives:
    # one byte past the 16-byte header.
    h, s = DMA_HEADER, DMA_HEADER + 1
    for name, a, b in kmd_ranges():
        for probe, (va, size) in {
                "first_byte": (a, s), "last_byte": (b - s, s), "straddle_low_byte": (a - h, s),
                "straddle_high_byte": (b - 1, s), "header_inside_high": (b - h, s),
                "first_page": (a, P), "last_page": (b - P, P), "straddle_low": (a - P, 2 * P),
                "straddle_high": (b - P, 2 * P), "whole": (a, min(b - a, DMA_MAX))}.items():
            add(f"walk:{name}:{probe}", "dma", va, size)
    for boundary in boundaries:
        for offset in (-P, -1, 0, 1, P):
            for size in (s, 0x40, P, P + h, 2 * P, 0x10000, 0x400000, DMA_MAX):
                add("grid", "dma", boundary + offset, size)          # starting there
                add("grid", "dma", boundary + offset - size, size)   # ending there
    rng = Rng(0x4731_3756_4100_0002)
    for _ in range(1500):
        r = rng.next()
        if r & 3 == 0:
            va = rng.next() & ((1 << 43) - 1)
        else:
            va = points[rng.next() % len(points)] + ((rng.next() % (1 << 26)) - (1 << 25))
        if r & 4:
            va &= ~(P - 1)
        size = [s, P, 2 * P + h, 0x10000, s + rng.next() % (DMA_MAX - h)][rng.next() % 5]
        add("random", "dma", va & M64, size)
    return rows


def usc_base_page_rule(base):
    """The winsys's USC check (agxw_context_private_validate_layout without a window
    reservation): the base page is page aligned, inside the published window and outside the
    driver range."""
    return base % P == 0 and USER_START <= base and base + P <= USER_END and \
        not (base < KE and base + P > KS)


def judge(rows, lin_rows, lin2_rows, kmd_rows):
    """Every comparison of one replay's case verdicts with Linux's and with the walk's
    requirements. Returns (failures, stats, walk, usc_differences, winsys_only_usc)."""
    failures, stats = [], collections.Counter()
    walk = collections.defaultdict(collections.Counter)
    usc_differences, winsys_only = set(), set()
    if len(kmd_rows) != len(rows):
        return ([{"reason": f"replay gave {len(kmd_rows)} verdicts for {len(rows)} cases"}],
                stats, walk, usc_differences, winsys_only)
    for (cid, kind, va, size, cls), lin, lin2, kmd in zip(rows, lin_rows, lin2_rows, kmd_rows):
        lin_v, lin2_v = lin.split()[1], lin2.split()[1]
        kv = dict(p.split("=") for p in kmd.split()[1:] if "=" in p)
        if lin.split()[0] != cid or kmd.split()[0] != cid:
            failures.append({"case": cid, "reason": "case order"})
            continue
        if lin_v != lin2_v:
            failures.append({"case": cid, "reason": "checked and wrapping Rust differ"})
        ok = lin_v == "OK"
        stats[f"{kind}_{'accepted' if ok else 'refused'}"] += 1
        bad = []
        kmd_refused = winsys_refused = guard_dropped = None
        if kind == "bind":
            if int(kv["winsys"]) != ok:
                bad.append(f"winsys bind {kv['winsys']}")
            for g in ("guard4", "guard64"):
                if int(kv[g]) == -1 or (int(kv[g]) >= 0 and int(kv[g]) != overlap_pages(va, size)):
                    bad.append(f"{g} {kv[g]} != {overlap_pages(va, size)} driver-range pages")
            winsys_refused = kv["winsys"] == "0"
            guard_dropped = int(kv["guard4"]) == overlap_pages(va, size) > 0
        elif kind == "pages":
            aligned = size != 0 and (va | size) & (P - 1) == 0
            for key in ("read3", "read5"):
                if int(kv[key]) != ok:
                    bad.append(f"{key} {kv[key]}")
            if int(kv["winsys_read"]) != (ok and aligned):
                bad.append(f"winsys_read {kv['winsys_read']}")
            kmd_refused = kv["read3"] == "0" and kv["read5"] == "0"
            winsys_refused = kv["winsys_read"] == "0"
        elif kind == "dma":
            want = DMA_COPY_OK if ok else DMA_COPY_ERR_RANGE
            if int(kv["dma"]) != want:
                bad.append(f"dma {kv['dma']} != {want}")
            if int(kv["kread"]) != 0:
                bad.append(f"dma fetch read {kv['kread']} driver-range bytes")
            kmd_refused = int(kv["dma"]) == DMA_COPY_ERR_RANGE and kv["kread"] == "0"
        elif kind == "cmd":
            if int(kv["cmd"]) != ok:
                bad.append(f"cmd {kv['cmd']}")
            kmd_refused = kv["cmd"] == "0"
        elif kind == "usc":
            want = ok and not window_overlaps_driver(va)
            if ok and window_overlaps_driver(va):
                usc_differences.add(va)
            if int(kv["usc"]) != want:
                bad.append(f"usc {kv['usc']}")
            want_winsys = usc_base_page_rule(va)
            if int(kv["winsys_usc"]) != want_winsys:
                bad.append(f"winsys_usc {kv['winsys_usc']} != base-page rule {int(want_winsys)}")
            if kv["usc"] == "1" and kv["winsys_usc"] != "1":
                bad.append("the winsys refuses a USC base the KMD admits")
            if want_winsys and not want:
                winsys_only.add(va)
            kmd_refused = kv["usc"] == "0"
        else:
            stats[f"vmcreate_{hex(va)}_{hex(va + size)}"] = lin_v
        if cls.startswith("walk:"):
            w = walk[cls.split(":")[1]]
            w["probes"] += 1
            if kmd_refused is not None:
                w["kmd_probes"] += 1
                w["kmd_refused"] += kmd_refused
                if not kmd_refused:
                    bad.append("the KMD admits a KMD-owned range")
            if winsys_refused is not None:
                w["winsys_probes"] += 1
                w["winsys_refused"] += winsys_refused
                if not winsys_refused:
                    bad.append("the winsys admits a KMD-owned range")
            if guard_dropped is not None:
                w["guard_probes"] += 1
                w["guard_dropped"] += guard_dropped
                if not guard_dropped:
                    bad.append("the guard let a driver-range page reach the hardware twin")
            if kind in ("bind", "pages", "dma", "cmd") and ok:
                bad.append("Linux admits a KMD-owned range")
        if bad:
            failures.append({"case": cid, "kind": kind, "va": hex(va), "size": hex(size),
                             "class": cls, "linux": lin_v, "kmd": kmd, "why": bad})
    if usc_differences != set(range(DRIVER_BASE, KE, G4)):
        failures.append({"reason": "USC differences beyond the documented set: "
                                   f"{sorted(hex(b) for b in usc_differences)}"})
    for name, _, _ in kmd_ranges():
        w = walk[name]
        if w["kmd_probes"] == 0 or w["kmd_refused"] != w["kmd_probes"] or \
                w["winsys_refused"] != w["winsys_probes"] or w["guard_dropped"] != w["guard_probes"]:
            failures.append({"reason": f"walk {name}: {dict(w)}"})
    return failures, stats, walk, usc_differences, winsys_only


def judge_checks(check_lines, linux_params, rc):
    """The structural checks and GET_PARAMS against Linux. Returns (failures, kmd_params)."""
    failures, kmd_params = [], {}
    if check_lines and check_lines[0].startswith("params "):
        kmd_params = dict(kv.split("=") for kv in check_lines[0].split()[1:])
    for field in ("vm_start", "vm_end", "vm_kernel_min_size"):
        if field not in kmd_params or int(linux_params[field], 16) != int(kmd_params[field], 16):
            failures.append({"reason": f"GET_PARAMS {field}: KMD {kmd_params.get(field)} "
                                       f"Linux {linux_params[field]}"})
    if rc != 0 or not check_lines or not check_lines[-1].startswith("RESULT PASS"):
        failures.append({"reason": "replay --checks failed: " +
                                   "; ".join(l for l in check_lines if l.startswith("FAIL"))})
    return failures, kmd_params


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--linux", type=Path, default=Path(DEFAULT_LINUX))
    parser.add_argument("--no-mutants", action="store_true")
    parser.add_argument("--tree", type=Path, default=ROOT,
                        help="the driver sources: a checkout or an export holding drivers/ "
                             "(default: this checkout)")
    args = parser.parse_args()
    use_tree(args.tree.resolve())
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    cc = os.environ.get("CC", "clang")
    rustc = os.environ.get("RUSTC", "rustc")
    report = {"result": "incomplete",
              "scope": "offline: the J813 KMD's and winsys's client VA verdicts against Linux "
                       "e50ba38's M5 rules, and how each KMD-owned range is refused (KMD read, "
                       "clean, DMA, command-pointer and USC checks; winsys bind and read "
                       "validators) or dropped (paging guard); not hardware",
              "independence": "Linux's verdicts are independent of the KMD for the user-window "
                              "bounds, DRIVER_BASE, USER_END, alignment and the USC rules. For "
                              "the KMD-owned ranges reference.rs is given the KMD's own driver "
                              "range, an empty driver-mapping list and a covers_range that "
                              "always passes, so Linux refuses them by construction; the "
                              "evidence there is the C verdicts.",
              "protection": {
                  "kmd_refuses": "read and clean ranges (v3/v5 submit records), DMA buffers "
                                 "(agxw_dma_fetch_command_profile), command pointers "
                                 "(translate_covers, first bytes only) and the USC window "
                                 "(CreateContext; on J813 the checked base never reaches "
                                 "hardware, the job uses USC_EXEC_BASE)",
                  "binds": "refused only by the winsys's user-mode validator; a raw "
                           "D3DKMTMapGpuVirtualAddress bypasses it. The KMD reserves "
                           "[0x10_0200_0000, 0x18_0000_0000) per process (arithmetic tested, "
                           "call not run) and the paging guard drops driver-range entries "
                           "(span arithmetic tested, enabling conditions not). In the head "
                           "[0x10_0040_0000, 0x10_0200_0000) a raw bind is dropped, not "
                           "refused."},
              "tree": str(TREE),
              "tree_note": (TREE / "TREE").read_text().strip() if (TREE / "TREE").is_file() else None,
              "no_mutants": args.no_mutants,
              "sources": {rel(p): sha(p.read_bytes()) for p in
                          [HERE / n for n in ("FAILURE-MODEL.md", "README.md", "run.py",
                                              "reference.rs", "replay.c")] + C_SOURCES +
                          [JOB_C, JOB_REPLAY, JOB_RUN] + HEADERS},
              "linux": {"revision": LINUX_REVISION, "files": {}},
              "commands": [], "failures": []}
    failures = report["failures"]

    def run(command, log, check=True):
        command = [str(c) for c in command]
        report["commands"].append(command)
        with (out / log).open("wb") as handle:
            rc = subprocess.run(command, cwd=ROOT, stdout=handle, stderr=subprocess.STDOUT,
                                timeout=900).returncode
        if check and rc != 0:
            raise RuntimeError(f"{command[0]} failed ({rc}); see {log}")
        return rc

    def build_replay(directory, sources, flags, log):
        (directory / "job_covers.inc").write_text(extract_covers((directory / JOB_C.name).read_text()
                                                                 if (directory / JOB_C.name).exists()
                                                                 else JOB_C.read_text()))
        return run([cc] + flags + ["-I", directory, "-I", CORE, "-I", KMD, "-I", UAT,
                                   HERE / "replay.c"] + sources + ["-o", directory / "replay"],
                   log, check=False) == 0

    try:
        # 1. Pinned Linux sources and verbatim excerpts.
        linux = {}
        for name, pinned in LINUX_SHA.items():
            data = subprocess.run(["git", "-C", str(args.linux), "show",
                                   f"{LINUX_REVISION}:{ASAHI}/{name}"],
                                  capture_output=True, check=True).stdout
            report["linux"]["files"][name] = {"sha256": sha(data), "pinned": pinned}
            if sha(data) != pinned:  # not assert: python -O strips asserts
                raise RuntimeError(f"{name}: SHA-256 differs from the pin")
            linux[name] = data.decode()
        ref_text = (HERE / "reference.rs").read_text()
        blocks = re.findall(r"// BEGIN EXCERPT (\S+) (\d+)-(\d+)\n(.*?)\n\s*// END EXCERPT",
                            ref_text, re.S)
        report["excerpts"] = []
        for name, first, last, body in blocks:
            want = linux[name].splitlines()[int(first) - 1:int(last)]
            ok = [l.strip() for l in body.splitlines()] == [l.strip() for l in want]
            report["excerpts"].append({"file": name, "lines": f"{first}-{last}", "equal": ok})
            if not ok:
                failures.append({"reason": f"excerpt {name}:{first}-{last} differs"})
        if len(blocks) < MIN_EXCERPTS:
            failures.append({"reason": f"only {len(blocks)} excerpts"})

        # 2. The KMD's objects in the client VM are where the job suite proves them.
        # The placement compared is the one the job suite builds: the replay's own model
        # default. A job runner that overrode it would prove another placement.
        if "AGXW_G17_COLD_MODEL" in JOB_RUN.read_text():
            raise RuntimeError("the job runner sets AGXW_G17_COLD_MODEL; the placement it proves "
                               "is no longer the replay's default")
        parsed, model, entries = parse_job_objects(JOB_REPLAY.read_text())
        held = sorted((va, n, g) for _, va, n, g in OBJECTS)
        report["objects"] = {"count": len(held), "equal_job_suite": parsed == held,
                             "job_table_entries": entries, "job_model": model,
                             "span": [hex(min(v for v, _, _ in held)),
                                      hex(max(v + n + g * P for v, n, g in held))]}
        if parsed != held:
            failures.append({"reason": "job objects moved: the job suite's placements differ"})
        for name, va, nbytes, guards in OBJECTS:
            if not (KS <= va and va + nbytes + guards * P <= KE):
                failures.append({"reason": f"{name} is outside the driver range"})

        # 3. Builds.
        for mode, checks in (("checked", "on"), ("wrapping", "off")):
            run([rustc, "--edition=2021", "-O", "-C", f"overflow-checks={checks}",
                 HERE / "reference.rs", "-o", out / f"reference-{mode}"], f"rust-{mode}.log")
        if not build_replay(out, C_SOURCES, SANITIZED, "c-build.log"):
            raise RuntimeError("replay build failed; see c-build.log")

        # 4. Params and structural checks.
        run([out / "reference-checked", "--params", out / "linux-params.txt"], "rust-params.log")
        linux_params = dict(kv.split("=") for kv in (out / "linux-params.txt").read_text().split())
        rc = run([out / "replay", "--checks", out / "checks.txt"], "checks.log", check=False)
        check_lines = (out / "checks.txt").read_text().splitlines()
        check_failures, kmd_params = judge_checks(check_lines, linux_params, rc)
        failures.extend(check_failures)
        report["params"] = {"linux": linux_params, "kmd": kmd_params}
        report["checks"] = check_lines[1:]

        # 5. Cases through both engines.
        rows = generate_cases()
        (out / "cases.txt").write_text("".join(f"{cid} {kind} {va:x} {size:x}\n"
                                               for cid, kind, va, size, _ in rows))
        results = {}
        for name in ("reference-checked", "reference-wrapping", "replay"):
            run([out / name, out / "cases.txt", out / f"results-{name}.txt"], f"{name}-run.log")
            results[name] = (out / f"results-{name}.txt").read_text().splitlines()
            if len(results[name]) != len(rows):  # not assert: python -O strips asserts
                raise RuntimeError(f"{name}: {len(results[name])} results for {len(rows)} cases")
        linux_rows = (results["reference-checked"], results["reference-wrapping"])
        case_failures, stats, walk, usc_differences, winsys_only_usc = judge(
            rows, *linux_rows, results["replay"])
        failures.extend(case_failures)
        if stats["vmcreate_0x1000400000_0x1800000000"] != "OK":
            failures.append({"reason": "Linux refuses the KMD's driver range as a VM_CREATE range"})
        if len(rows) < 20000 or stats["bind_accepted"] < 500 or stats["bind_refused"] < 500 or \
                stats["dma_accepted"] < 500 or stats["dma_refused"] < 500:
            failures.append({"reason": f"too few cases {len(rows)} {dict(stats)}"})

        # 6. The artifact: every KMD-owned range and how each probe was refused or dropped.
        lines = ["# range start end probes kmd_probes kmd_refused winsys_probes winsys_refused "
                 "guard_probes guard_dropped",
                 "# kmd: read3+read5, dma (agxw_dma_fetch_command_profile), cmd, usc probes; "
                 "winsys: bind and read probes; guard: bind probes whose driver-range pages the "
                 "paging guard keeps from the hardware twin"]
        columns = ("probes", "kmd_probes", "kmd_refused", "winsys_probes", "winsys_refused",
                   "guard_probes", "guard_dropped")
        for name, a, b in kmd_ranges():
            lines.append(f"{name} {a:#x} {b:#x} " + " ".join(str(walk[name][c]) for c in columns))
        (out / "kmd-owned-ranges.txt").write_text("\n".join(lines) + "\n")
        report["walk"] = {"ranges": len(kmd_ranges()),
                          **{c: sum(w[c] for w in walk.values()) for c in columns},
                          "artifact_sha256": sha((out / "kmd-owned-ranges.txt").read_bytes())}

        # 7. Mutants. One is caught only when the comparisons above fail on its output.
        mutants = []
        if not args.no_mutants:
            for source, name, old, new in MUTANTS:
                work = out / "mutants" / name
                work.mkdir(parents=True)
                text = source.read_text()
                if text.count(old) != 1:
                    failures.append({"reason": f"mutant {name}: anchor not unique ({text.count(old)})"})
                    continue
                for s in C_SOURCES + [JOB_C]:
                    shutil.copyfile(s, work / s.name)
                (work / source.name).write_text(text.replace(old, new))
                built = build_replay(work, [work / s.name for s in C_SOURCES],
                                     ["-std=c11", "-w", "-O1"], f"mutant-{name}-build.log")
                caught, changed = [{"reason": "did not build"}] if not built else [], None
                if built:
                    rc1 = run([work / "replay", "--checks", work / "checks.txt"],
                              f"mutant-{name}-checks.log", check=False)
                    rc2 = run([work / "replay", out / "cases.txt", work / "results.txt"],
                              f"mutant-{name}-run.log", check=False)
                    got = (work / "results.txt").read_text().splitlines() if rc2 == 0 else []
                    got_checks = (work / "checks.txt").read_text().splitlines() \
                        if (work / "checks.txt").exists() else []
                    changed = sum(1 for x, y in zip(got, results["replay"]) if x != y) + \
                        abs(len(got) - len(results["replay"]))
                    caught = judge_checks(got_checks, linux_params, rc1)[0] + \
                        (judge(rows, *linux_rows, got)[0] if rc2 == 0 else
                         [{"reason": f"replay exited {rc2}"}])
                mutants.append({"name": name, "file": source.name, "built": built,
                                "killed": bool(caught), "comparison_failures": len(caught),
                                "verdicts_changed": changed,
                                "first": [c.get("reason") or f"{c['case']} {c['kind']}: "
                                          f"{'; '.join(c['why'])}" for c in caught[:2]]})
                if not caught:
                    failures.append({"reason": f"mutant survived: {name}"})
        vmcreate = {k[9:]: v for k, v in stats.items() if k.startswith("vmcreate")}
        not_compared = sum(1 for _, kind, _, _, _ in rows if kind == "vmcreate")
        report.update({
            "cases": {"total": len(rows), "compared": len(rows) - not_compared,
                      "vmcreate_not_compared": not_compared,
                      **{k: v for k, v in stats.items() if not k.startswith("vmcreate")},
                      "vmcreate": vmcreate},
            "documented_differences": {
                "usc_window_over_driver_range": {
                    "bases": [hex(b) for b in sorted(usc_differences)],
                    "why": "Linux admits these USC bases at queue creation (QueueUscWindow::validate) "
                           "and refuses every command pointer into the overlap; the KMD refuses the "
                           "window at CreateContext."},
                "paging_outside_user_window": "no paging path refuses VidMm PTEs in [0, 0x4000) "
                    "or [2^42 - 0x8000, 2^42): a bind there is refused only by the winsys's "
                    "user-mode validator. The KMD's read-range, DMA, command-pointer and USC "
                    "checks refuse those pages, and nothing the KMD owns is there.",
                "command_pointers_in_client_compact_prefix": "Linux refuses command pointers in the "
                    "client's whole VM_CREATE range (Mesa: from 0x10_0000_0000); the KMD's is fixed "
                    "from 0x10_0040_0000, so [0x10_0000_0000, 0x10_0040_0000) stays the client's "
                    "(the J813 reference reserves exactly the KMD's range). The driver range starts "
                    "4 MiB above DRIVER_BASE, inside the same 32 MiB leaf, which is why its head "
                    "[0x10_0040_0000, 0x10_0200_0000) cannot be reserved and has only the guard.",
                "winsys_usc_base_page_only": {
                    "count": len(winsys_only_usc),
                    "sample": [hex(b) for b in sorted(winsys_only_usc)[:8]],
                    "why": "the winsys checks only the USC base page, so it admits these bases "
                           "(below DRIVER_BASE, off 4 GiB alignment, a window over the driver "
                           "range or past USER_END); the KMD refuses them at CreateContext. "
                           "Error reporting only. Every base the KMD admits, the winsys admits."}},
            "mutants": {"total": len(mutants), "killed": sum(m["killed"] for m in mutants),
                        "detail": mutants},
            "toolchain": {"rustc": subprocess.run([rustc, "--version"], capture_output=True,
                                                  text=True).stdout.strip(),
                          "cc": subprocess.run([cc, "--version"], capture_output=True,
                                               text=True).stdout.splitlines()[0],
                          "host": platform.platform()},
        })
        if len(failures) > 200:
            report["failures_truncated"] = len(failures)
            del failures[200:]
        report["result"] = "passed" if not failures else "failed"
    except Exception as error:
        report["result"] = "failed"
        report["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        (out / "result.json").write_text(json.dumps(report, indent=1) + "\n")
        print(("PASS " if report["result"] == "passed" else "FAIL ") + json.dumps({
            "cases_compared": report.get("cases", {}).get("compared"),
            "vmcreate_not_compared": report.get("cases", {}).get("vmcreate_not_compared"),
            "walk_probes": report.get("walk", {}).get("probes"),
            "kmd_refused": f"{report.get('walk', {}).get('kmd_refused')}/"
                           f"{report.get('walk', {}).get('kmd_probes')}",
            "winsys_refused": f"{report.get('walk', {}).get('winsys_refused')}/"
                              f"{report.get('walk', {}).get('winsys_probes')}",
            "guard_dropped": f"{report.get('walk', {}).get('guard_dropped')}/"
                             f"{report.get('walk', {}).get('guard_probes')}",
            "failures": len(failures),
            "mutants_killed": f"{report.get('mutants', {}).get('killed')}/"
                              f"{report.get('mutants', {}).get('total')}",
            "receipt": str(out / "result.json")}))
    sys.exit(0 if report["result"] == "passed" else 1)


if __name__ == "__main__":
    main()
