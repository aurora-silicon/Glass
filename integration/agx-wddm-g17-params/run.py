#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Differential E2E: the KMD's G17G GET_PARAMS bytes vs Linux e50ba38's.

For every case (SGX identity words + RAM size) the Rust reference (verbatim
Linux excerpts, reference.rs) and the C core (drivers/AppleAgxWddm/core/
agxw_agx3_params.c) produce the 616-byte drm_asahi_params_global. Every field
must be equal except the documented Windows differences (DIFFERENCES), each of
which must hold its exact Windows value; refusals must match errno for errno.
Mutants of the C must each be caught. See FAILURE-MODEL.md."""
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
PARAMS_C = CORE / "agxw_agx3_params.c"
CONTRACT_C = CORE / "agxw_contract.c"
C_SOURCES = [PARAMS_C, CORE / "agxw_profile.c", CONTRACT_C]
HEADERS = [CORE / "agxw_agx3_params.h", CORE / "agxw_contract.h", CORE / "agxw_profile.h"]

LINUX_REVISION = "e50ba38b24140fc0751b811ea093c8f843bcec76"
DEFAULT_LINUX = "/path/to/aurora-silicon/linux"
ASAHI = "drivers/gpu/drm/asahi"
LINUX_SHA = {  # `git show e50ba38:<path>`, path relative to drivers/gpu/drm/asahi
    "regs.rs": "f65bc726e65ca97743bc22cf49319dac51fe27890eef5912e23593f715fc526d",
    "hw/mod.rs": "a7131a9b3d1091d202a656a61a7652acc1f63ebd6ba11f3a9cff9343e881625b",
    "m5/drm.rs": "d1b26bb5cd3cdc3747d465f6b59bf3de2bca52dd13709220c11ad465e271e509",
    "m5/mod.rs": "a95de951dd9dd58cca5fc59d6f88049c139c4d268af0e986f3945cae02607ca8",
    "gpu.rs": "7399ae17954e0c393aba7dd16e295d0b5a725aadd267ba749b511c6c2517c47b",
    "file.rs": "f6e0f13f1f8c332b2f923dfc3bd1218cd9cf340d07f1bd810c48576b686d181f",
    "memacct.rs": "f25c668596e93a2817b92f3b63f9e51f8aabc94ea201d45688228450b2e9b273",
    "pgtable.rs": "ca3557b9a1c8c421b131fb7cb8a252ad510f8d1648208164ec6e9ea730e4c7ab",
    "fw/microseq.rs": "a44f47a9fb169fa45344c0083ff9c7f0120f7d3e6ba8ad1f2817353d578e7947",
    "asahi_core.rs": "3e4d663c88ef9d4634b48ff56343c1c2d76df06910d53f65e1570b28c6efa3bf",
}
LINUX_UAPI = ("include/uapi/drm/asahi_drm.h",
              "06515e4d1a6b1cbb23eaf45529214221eeb6e131a9a3e597a1ad6e046c0021b2")
MESA_REVISION = "cd05d39fcacc8d93259e60b5bac3ec418a77aee3"
DEFAULT_MESA = "/path/to/aurora-silicon/mesa-wt/j813-g17g-agx3c"
MESA_SHA = {
    "include/drm-uapi/asahi_drm.h": "8fd7f7204abf846b2ec8b28569a6eaa27f95239c5ae3d4e4947a0577d035d47f",
    "src/asahi/lib/agx_m5_va.h": "e6b0e5ef5115c04614a6c3a01274c6a3b60ac864be1d65436584d8af6f95c4fa",
}
# Mesa's drm.h pulls drm_mode.h and the Linux ioctl machinery; asahi_drm.h needs
# only the fixed-width types and the ioctl number macros (never evaluated here).
DRM_SHIM = """#pragma once
#include <stdint.h>
typedef uint8_t __u8; typedef uint16_t __u16; typedef uint32_t __u32; typedef uint64_t __u64;
typedef int8_t __s8; typedef int16_t __s16; typedef int32_t __s32; typedef int64_t __s64;
#define DRM_COMMAND_BASE 0x40
#define DRM_IO(nr) (nr)
#define DRM_IOR(nr, type) ((nr) + 0 * (int)sizeof(type))
#define DRM_IOW(nr, type) ((nr) + 0 * (int)sizeof(type))
#define DRM_IOWR(nr, type) ((nr) + 0 * (int)sizeof(type))
"""

# drm_asahi_params_global, Mesa cd05d39 order: (name, offset, width).
FIELDS = [("features", 0, 8), ("gpu_generation", 8, 4), ("gpu_variant", 12, 4),
          ("gpu_revision", 16, 4), ("chip_id", 20, 4), ("num_dies", 24, 4),
          ("num_clusters_total", 28, 4), ("num_cores_per_cluster", 32, 4),
          ("max_frequency_khz", 36, 4)] + \
         [(f"core_masks[{i}]", 40 + 8 * i, 8) for i in range(64)] + \
         [("vm_start", 552, 8), ("vm_end", 560, 8), ("vm_kernel_min_size", 568, 8),
          ("max_commands_per_submission", 576, 4), ("max_attachments", 580, 4),
          ("command_timestamp_frequency_hz", 584, 8), ("usc_generation", 592, 4),
          ("gpu_hal_generation", 596, 4), ("memory_limit", 600, 8),
          ("client_memory_limit", 608, 8)]
SIZE = 616
# The Windows differences: field -> (why, Windows value as a function of the
# J813 profile printed by `replay --checks`). Everything else equals Linux.
DIFFERENCES = {
    "features": ("Linux sets VM_STATUS | VM_STATUS_MIRROR (supports_vm_status); the KMD "
                 "has no VM_STATUS parameter group in its escape. SOFT_FAULTS kept as Linux.",
                 lambda p: 0x1),
    "memory_limit": ("Linux: memacct ledger, 67 % of RAM. The KMD keeps no committed-memory "
                     "ledger on G17 (VidMm owns residency): no driver limit.", lambda p: 0),
    "client_memory_limit": ("Linux: memacct ledger, 50 % of RAM. As memory_limit.",
                            lambda p: 0),
}
GIB = 1 << 30
RAMS = [8 * GIB, 16 * GIB, 24 * GIB, 32 * GIB, 16 * GIB + 12345]
SEED = 0x4731_3750_4152_0001
MIN_CASES = 4000
SANITIZED = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-fsanitize=address,undefined",
             "-fno-sanitize-recover=undefined", "-fno-omit-frame-pointer"]
STRICT = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic", "-Wvla", "-Wconversion",
          "-Wsign-conversion", "-Wshadow", "-ffreestanding", "-O2"]

# One plausible mistake per field family (FAILURE-MODEL 3-12); each must be caught.
MUTANTS = [
    (PARAMS_C, "revision_byte", "revision = (identity->id_version >> 8) & 0xffu;",
     "revision = (identity->id_version >> 16) & 0xffu;"),
    (PARAMS_C, "clusters_not_times_dies", "clusters = ((identity->id_counts_1 >> 8) & 0xffu) * dies;",
     "clusters = (identity->id_counts_1 >> 8) & 0xffu;"),
    (PARAMS_C, "cores_7_bits", "cores = identity->id_counts_1 & 0xffu;",
     "cores = identity->id_counts_1 & 0x7fu;"),
    (PARAMS_C, "cores_32_refused", "cores > 32u ||", "cores >= 32u ||"),
    (PARAMS_C, "core_budget", "cores * clusters > 3u * 32u", "cores * clusters > 4u * 32u"),
    (PARAMS_C, "carry_dropped",
     "regs[i] |= (32u - cores) >= 32u ? 0u : regs[i + 1u] << (32u - cores);", "(void)0;"),
    (PARAMS_C, "mask_untrimmed", "uint32_t mask = regs[0] & max_mask;", "uint32_t mask = regs[0];"),
    (PARAMS_C, "leftover_ignored", "if ((regs[0] | regs[1] | regs[2]) != 0u)\n        return AGXW_G17_PARAMS_ERR_IO;",
     ""),
    (PARAMS_C, "revision_c1_unknown", "revision != 0x21u", "revision != 0x22u"),
    (PARAMS_C, "gate_ten_only", "(total != 8u && total != 10u)", "(total != 10u)"),
    (PARAMS_C, "gate_family", "!= 0xbu || dies != 1u", "!= 0xau || dies != 1u"),
    (PARAMS_C, "clusters_beyond_64", "if (count > AGXW_G17_PARAMS_MAX_CLUSTERS)\n        return AGXW_G17_PARAMS_ERR_IO;",
     ""),
    (PARAMS_C, "chip_id", "#define CHIP_ID 0x8142u", "#define CHIP_ID 0x8132u"),
    (PARAMS_C, "variant", "#define GPU_VARIANT 0x47u", "#define GPU_VARIANT 0x53u"),
    (PARAMS_C, "usc_generation", "#define USC_GENERATION 3u", "#define USC_GENERATION 2u"),
    (PARAMS_C, "hal_generation", "#define GPU_HAL_GENERATION 300u", "#define GPU_HAL_GENERATION 200u"),
    (PARAMS_C, "max_commands", "#define MAX_COMMANDS 1u", "#define MAX_COMMANDS 64u"),
    (PARAMS_C, "max_attachments", "#define MAX_ATTACHMENTS 16u", "#define MAX_ATTACHMENTS 15u"),
    (PARAMS_C, "timestamp_hz", "#define TIMESTAMP_HZ UINT64_C(1000000000)",
     "#define TIMESTAMP_HZ UINT64_C(24000000)"),
    (PARAMS_C, "vm_end", "out->vm_end = profile->user_end;", "out->vm_end = profile->user_end + 0x4000u;"),
    (PARAMS_C, "vm_start_driver_base", "out->vm_start = profile->user_start;",
     "out->vm_start = profile->driver_base;"),
    (PARAMS_C, "kernel_min_driver_range", "out->vm_kernel_min_size = VM_KERNEL_MIN_SIZE;",
     "out->vm_kernel_min_size = profile->private_end - profile->private_start;"),
    (PARAMS_C, "features_vm_status", "out->features = AGXW_G17_FEATURE_SOFT_FAULTS;",
     "out->features = AGXW_G17_FEATURE_SOFT_FAULTS | AGXW_G17_FEATURE_VM_STATUS;"),
    (PARAMS_C, "max_frequency", "#define MAX_FREQUENCY_KHZ 0u", "#define MAX_FREQUENCY_KHZ 1u"),
    (PARAMS_C, "identity_revision", "identity->gpu_revision = params->gpu_revision;",
     "identity->gpu_revision = params->chip_id;"),
    (PARAMS_C, "identity_blob_592", "identity->params_blob_size = (uint32_t)sizeof(*params);",
     "identity->params_blob_size = AGXW_PARAMS_GLOBAL_SIZE;"),
    (CONTRACT_C, "escape_any_size",
     "        if (escape->payload_size != AGXW_PARAMS_GLOBAL_SIZE &&\n"
     "            escape->payload_size != AGXW_PARAMS_GLOBAL_G17_SIZE) {\n            return -1;\n        }\n",
     ""),
    (CONTRACT_C, "escape_592_only",
     "        if (escape->payload_size != AGXW_PARAMS_GLOBAL_SIZE &&\n"
     "            escape->payload_size != AGXW_PARAMS_GLOBAL_G17_SIZE) {",
     "        if (escape->payload_size != AGXW_PARAMS_GLOBAL_SIZE) {"),
]


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Rng:
    """splitmix64: identical on every Python version."""

    def __init__(self, seed):
        self.state = seed & (2**64 - 1)

    def next(self):
        self.state = (self.state + 0x9E3779B97F4A7C15) & (2**64 - 1)
        z = self.state
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & (2**64 - 1)
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & (2**64 - 1)
        return z ^ (z >> 31)

    def bits(self, n):
        return self.next() & ((1 << n) - 1)

    def pick(self, seq):
        return seq[self.next() % len(seq)]


def counts(dies, clusters_per_die, cores):
    return (dies << 16) | (clusters_per_die << 8) | cores


def pack_masks(masks, cores):
    """Pack per-cluster masks the way split_core_masks unpacks them."""
    value = 0
    for i, m in enumerate(masks):
        value |= (m & ((1 << cores) - 1)) << (i * cores)
    return [(value >> (32 * i)) & 0xFFFFFFFF for i in range(3)]


def generate_cases():
    """(id, version, counts, mask0..2, ram) rows and a class per case."""
    rng = Rng(SEED)
    rows, n = [], 0

    def add(cls, version, cnt, masks, ram=None):
        nonlocal n
        rows.append((f"{cls}.{n}", cls, version & 0xFFFFFFFF, cnt & 0xFFFFFFFF,
                     [m & 0xFFFFFFFF for m in masks], RAMS[n % len(RAMS)] if ram is None else ram))
        n += 1

    m5 = counts(1, 1, 10)
    # The J813 shapes: 10 cores, 8 with two fused off, the boot replay's 2x5.
    shapes = [(m5, [0x3FF, 0, 0]), (m5, [0x3FC, 0, 0]), (m5, [0x2FD, 0, 0]),
              (counts(1, 1, 8), [0xFF, 0, 0]), (counts(1, 2, 5), [0x3FF, 0, 0]),
              (counts(1, 2, 5), pack_masks([0x1E, 0x1E], 5))]
    for cnt, masks in shapes:
        for rev in range(256):
            add("revision", 0x0B000000 | (rev << 8), cnt, masks)
        for family in range(256):
            add("family", (family << 24) | 0x1000, cnt, masks)
        for ram in RAMS + [0, 1, 99, 100, 2**64 - 1]:
            add("ram", 0x0B011000, cnt, masks, ram)
    # Each byte of ID_COUNTS_1 and the masks, around the valid shape.
    for dies in range(0, 16):
        add("counts", 0x0B011000, counts(dies, 1, 10), [0x3FF, 0, 0])
    for cpd in range(0, 256):
        add("counts", 0x0B011000, counts(1, cpd, 10), [0x3FF, 0, 0])
    for cores in range(0, 256):
        add("counts", 0x0B011000, counts(1, 1, cores), [(1 << min(cores, 32)) - 1, 0, 0])
    # Edges: 32 cores, three registers, clusters beyond 64, leftovers.
    for cores in (1, 2, 5, 8, 10, 16, 31, 32):
        for clusters in sorted({1, 2, 3, 96 // cores, 64, 65, 96}):
            if cores * clusters > 96:
                continue
            for pattern in ("ten", "eight", "all", "first", "leftover"):
                masks = [0] * clusters
                bits = {"ten": 10, "eight": 8, "all": cores * clusters, "first": 1,
                        "leftover": 10}[pattern]
                for b in range(min(bits, cores * clusters)):
                    masks[b % clusters] |= 1 << (b // clusters)
                regs = pack_masks(masks, cores)
                if pattern == "leftover":
                    regs[2] |= 0x80000000
                add("edge", 0x0B011000, counts(1, clusters, cores), regs)
    # Accepted identities: every 8-of-10 fusing, one to ten clusters, every
    # known revision, random variant and low bytes of ID_VERSION.
    revs = [0x00, 0x01, 0x10, 0x11, 0x20, 0x21]
    for fused in range(1 << 10):
        if bin(fused).count("1") not in (8, 10):
            continue
        for rev in revs:
            add("accepted", 0x0B000000 | (rng.bits(8) << 16) | (rev << 8) | rng.bits(8), m5,
                [fused, 0, 0])
    for _ in range(600):
        clusters = 1 + rng.bits(4) % 10
        cores = rng.pick([c for c in range(1, 33) if c * clusters >= 10 and c * clusters <= 96])
        total = rng.pick([8, 10])
        slots = list(range(cores * clusters))
        chosen = set()
        while len(chosen) < total:
            chosen.add(slots[rng.next() % len(slots)])
        masks = [0] * clusters
        for s in chosen:
            masks[s // cores] |= 1 << (s % cores)
        add("accepted", 0x0B000000 | (rng.pick(revs) << 8) | rng.bits(8), counts(1, clusters, cores),
            pack_masks(masks, cores))
    # Random words, and random words near the valid shape.
    for _ in range(1500):
        add("random", rng.bits(32), rng.bits(32), [rng.bits(32), rng.bits(32), rng.bits(32)],
            rng.bits(40))
    for _ in range(1500):
        cores = rng.pick([1, 2, 4, 5, 8, 10, 16, 32, rng.bits(6)])
        clusters = rng.pick([1, 1, 2, rng.bits(7)])
        masks = [rng.bits(32) & ((1 << cores) - 1) if cores else 0 for _ in range(max(clusters, 1))]
        regs = pack_masks(masks[:max(1, 96 // max(cores, 1))], cores) if cores else [0, 0, 0]
        if rng.pick([0, 0, 0, 1]):
            regs[rng.bits(2) % 3] ^= 1 << rng.bits(5)
        add("near", 0x0B000000 | (rng.pick([0, 1, 0x10, 0x11, 0x20, 0x21, rng.bits(8)]) << 8),
            counts(rng.pick([1, 1, 1, rng.bits(4)]), clusters, cores), regs)
    # The J813 record: the identity words the real J813 reports (Windows boots
    # 103-104 boot traces; Linux e50ba38 GET_PARAMS gpu_revision 0x20 on the
    # same machine): ID_VERSION 0x0b022000 (revision 0x20, C0), ID_COUNTS_1
    # 0x0011010a, masks 0x3ff/0/0. Added last so no other case moves; 16 GiB
    # of RAM as the earlier record.
    add("j813", 0x0B022000, 0x0011010A, [0x3FF, 0, 0], 16 * GIB)
    return rows


def decode(blob):
    return {name: int.from_bytes(blob[o:o + w], "little") for name, o, w in FIELDS}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--linux", type=Path, default=Path(DEFAULT_LINUX))
    parser.add_argument("--mesa", type=Path, default=Path(DEFAULT_MESA))
    parser.add_argument("--no-mutants", action="store_true")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    cc = os.environ.get("CC", "clang")
    rustc = os.environ.get("RUSTC", "rustc")
    report = {"result": "incomplete",
              "scope": "offline byte equality of the KMD's G17G GET_PARAMS record with Linux "
                       "e50ba38 except documented Windows differences; not hardware",
              "sources": {str(p.relative_to(ROOT)): sha(p.read_bytes()) for p in
                          [HERE / n for n in ("FAILURE-MODEL.md", "README.md", "run.py",
                                              "reference.rs", "replay.c")] + C_SOURCES + HEADERS},
              "linux": {"revision": LINUX_REVISION, "files": {}},
              "mesa": {"revision": MESA_REVISION, "files": {}},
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

    def show(repo, rev, path):
        return subprocess.run(["git", "-C", str(repo), "show", f"{rev}:{path}"],
                              capture_output=True, check=True).stdout

    try:
        # 1. Pinned sources.
        linux = {}
        for name, pinned in LINUX_SHA.items():
            data = show(args.linux, LINUX_REVISION, f"{ASAHI}/{name}")
            report["linux"]["files"][name] = {"sha256": sha(data), "pinned": pinned}
            assert sha(data) == pinned, f"{name}: SHA-256 differs from the pin"
            linux[name] = data.decode()
        linux_uapi = show(args.linux, LINUX_REVISION, LINUX_UAPI[0])
        assert sha(linux_uapi) == LINUX_UAPI[1], "Linux asahi_drm.h differs from the pin"
        report["linux"]["files"][LINUX_UAPI[0]] = {"sha256": sha(linux_uapi)}
        inc = out / "mesa-include"
        inc.mkdir()
        mesa = {}
        for path, pinned in MESA_SHA.items():
            data = show(args.mesa, MESA_REVISION, path)
            report["mesa"]["files"][path] = {"sha256": sha(data), "pinned": pinned}
            assert sha(data) == pinned, f"{path}: SHA-256 differs from the pin"
            (inc / Path(path).name).write_bytes(data)
            mesa[path] = data.decode()
        (inc / "drm.h").write_text(DRM_SHIM)

        # 2. Excerpts verbatim; struct bodies, feature values and parameter
        # defaults the shim transcribes.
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
        if len(blocks) < 19:
            failures.append({"reason": f"only {len(blocks)} excerpts"})

        def struct_body(text):
            m = re.search(r"struct drm_asahi_params_global \{(.*?)\n\};", text, re.S)
            body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
            return [l.strip() for l in body.splitlines() if l.strip()]
        same_struct = struct_body(linux_uapi.decode()) == \
            struct_body(mesa["include/drm-uapi/asahi_drm.h"])
        report["uapi_struct_equal_linux_mesa"] = same_struct
        if not same_struct:
            failures.append({"reason": "drm_asahi_params_global differs between Linux and Mesa"})
        rust_struct = re.search(r"pub struct drm_asahi_params_global \{(.*?)\n    \}", ref_text,
                                re.S).group(1)
        rust_fields = re.findall(r"pub (\w+): (\[u64; 64\]|u\d+),", rust_struct)
        c_fields = [re.match(r"__(u\d+) (\w+)(\[DRM_ASAHI_MAX_CLUSTERS\])?;", l).groups()
                    for l in struct_body(mesa["include/drm-uapi/asahi_drm.h"])]
        if [(n, "[u64; 64]" if arr else t) for t, n, arr in c_fields] != rust_fields:
            failures.append({"reason": "reference.rs struct differs from asahi_drm.h"})
        header = linux_uapi.decode()
        for name, bit in (("SOFT_FAULTS", 0), ("VM_STATUS", 1), ("INDEPENDENT_QUEUES", 2),
                          ("VM_STATUS_MIRROR", 11)):
            if not re.search(rf"DRM_ASAHI_FEATURE_{name} = \(1UL\) << {bit},", header) or \
               f"drm_asahi_feature_DRM_ASAHI_FEATURE_{name}: drm_asahi_feature = 1 << {bit};" \
               not in ref_text:
                failures.append({"reason": f"feature {name} is not bit {bit} in both"})
        core = linux["asahi_core.rs"]
        for name, value in (("fault_control", "0xb"), ("mem_limit_pct", "67"),
                            ("client_mem_limit_pct", "50")):
            if not re.search(rf"{name}: u32 \{{\s*default: {value},", core) or \
               not re.search(rf"static {name}: Param = Param\({value}\);", ref_text):
                failures.append({"reason": f"module parameter {name} default is not {value}"})

        # 3. Builds.
        for mode, checks in (("checked", "on"), ("wrapping", "off")):
            run([rustc, "--edition=2021", "-O", "-C", f"overflow-checks={checks}",
                 HERE / "reference.rs", "-o", out / f"reference-{mode}"], f"rust-{mode}.log")
        includes = ["-I", CORE, "-I", KMD, "-I", UAT, "-I", inc]
        run([cc] + SANITIZED + includes + [HERE / "replay.c"] + C_SOURCES +
            ["-o", out / "replay"], "c-build.log")
        run([cc] + STRICT + ["-I", CORE, "-I", KMD, "-I", UAT, "-c", PARAMS_C, "-o",
                             out / "params.o"], "strict.log")
        shim = out / "msvc-shim"
        shim.mkdir()
        (shim / "string.h").write_text("#pragma once\n#include <stddef.h>\n"
                                       "void *memset(void *, int, size_t);\n"
                                       "void *memcpy(void *, const void *, size_t);\n")
        run([cc, "--driver-mode=cl", "--target=aarch64-pc-windows-msvc", "/std:c11", "/W4",
             "/WX", "/Zs", "/X", "-imsvc", shim, "/I", CORE, "/I", KMD, "/I", UAT, "--",
             PARAMS_C], "clang-cl.log")

        # 4. Layout: Rust struct offsets equal Mesa's.
        run([out / "reference-checked", "--layout", out / "rust-layout.txt"], "rust-layout.log")
        rust_layout = dict(l.split() for l in (out / "rust-layout.txt").read_text().splitlines())
        want_layout = {n: o for n, o, _ in FIELDS if "[" not in n}
        want_layout["core_masks"] = 40
        want_layout["sizeof"] = SIZE
        if {k: int(v) for k, v in rust_layout.items()} != want_layout:
            failures.append({"reason": "reference.rs struct offsets differ from Mesa's"})

        # 5. Checks (layout asserts are compile-time in replay.c).
        rc = run([out / "replay", "--checks", out / "checks.txt"], "checks.log", check=False)
        check_lines = (out / "checks.txt").read_text().splitlines()
        profile = {k: int(v, 16) for k, v in
                   (kv.split("=") for kv in check_lines[0].split()[1:])}
        report["profile"] = {k: hex(v) for k, v in profile.items()}
        report["checks"] = [l for l in check_lines[1:]]
        if rc != 0 or not check_lines[-1].startswith("RESULT PASS"):
            failures.append({"reason": "replay --checks failed"})

        # 6. Cases through both engines.
        rows = generate_cases()
        case_text = "".join(f"{cid} version={v:x} counts={c:x} mask0={m[0]:x} mask1={m[1]:x} "
                            f"mask2={m[2]:x} ram={ram:x}\n" for cid, _, v, c, m, ram in rows)
        (out / "cases.txt").write_text(case_text)
        results = {}
        for name in ("reference-checked", "reference-wrapping", "replay"):
            run([out / name, out / "cases.txt", out / f"results-{name}.txt"], f"{name}-run.log")
            results[name] = [l.split(" ") for l in
                             (out / f"results-{name}.txt").read_text().splitlines()]
            assert [r[0] for r in results[name]] == [r[0] for r in rows], f"{name}: case order"
        stats = collections.Counter()
        by_class = collections.defaultdict(collections.Counter)
        linux_values = collections.defaultdict(set)
        expected_windows = {f: fn(profile) for f, (_, fn) in DIFFERENCES.items()}
        for (cid, cls, *_), lin, lin2, kmd in zip(rows, results["reference-checked"],
                                                   results["reference-wrapping"],
                                                   results["replay"]):
            if lin != lin2:
                failures.append({"case": cid, "reason": "checked and wrapping Rust differ"})
            by_class[cls][lin[1]] += 1
            if lin[1] != "OK":
                stats["refused"] += 1
                if kmd[1] != lin[1]:
                    failures.append({"case": cid, "linux": lin[1], "kmd": kmd[1]})
                continue
            stats["accepted"] += 1
            if kmd[1] != "OK":
                failures.append({"case": cid, "linux": "OK", "kmd": kmd[1]})
                continue
            a, b = decode(bytes.fromhex(lin[2])), decode(bytes.fromhex(kmd[2]))
            if len(bytes.fromhex(kmd[2])) != SIZE or len(bytes.fromhex(lin[2])) != SIZE:
                failures.append({"case": cid, "reason": "not 616 bytes"})
            for name, _, _ in FIELDS:
                if name in DIFFERENCES:
                    linux_values[name].add(a[name])
                    if b[name] != expected_windows[name]:
                        failures.append({"case": cid, "field": name, "kmd": hex(b[name]),
                                         "expected": hex(expected_windows[name])})
                elif a[name] != b[name]:
                    failures.append({"case": cid, "field": name, "linux": hex(a[name]),
                                     "kmd": hex(b[name])})
            stats["fields_compared"] += len(FIELDS)
        if len(rows) < MIN_CASES:
            failures.append({"reason": f"only {len(rows)} cases"})
        if stats["accepted"] < 1000 or stats["refused"] < 1000:
            failures.append({"reason": f"too few accepted/refused cases {dict(stats)}"})

        # 7. The artifact: the J813 10-core record from both engines.
        j813 = next(i for i, r in enumerate(rows) if r[1] == "j813" and r[2] == 0x0B022000)
        kmd_blob = bytes.fromhex(results["replay"][j813][2])
        lin_blob = bytes.fromhex(results["reference-checked"][j813][2])
        (out / "j813-g17g-params-kmd.bin").write_bytes(kmd_blob)
        (out / "j813-g17g-params-linux.bin").write_bytes(lin_blob)
        kmd_fields, lin_fields = decode(kmd_blob), decode(lin_blob)
        report["artifact"] = {
            "identity": {"id_version": hex(rows[j813][2]), "id_counts_1": hex(rows[j813][3]),
                         "core_masks": [hex(m) for m in rows[j813][4]],
                         "ram": rows[j813][5]},
            "kmd_bin_sha256": sha(kmd_blob), "linux_bin_sha256": sha(lin_blob),
            "fields": {n: {"kmd": hex(kmd_fields[n]), "linux": hex(lin_fields[n])}
                       for n, _, _ in FIELDS
                       if not n.startswith("core_masks[") or kmd_fields[n] or lin_fields[n]}}

        # 8. Mutants.
        mutants = []
        if not args.no_mutants:
            for source, name, old, new in MUTANTS:
                work = out / "mutants" / name
                work.mkdir(parents=True)
                text = source.read_text()
                if text.count(old) != 1:
                    failures.append({"reason": f"mutant {name}: anchor not unique"})
                    continue
                for s in C_SOURCES + HEADERS:
                    shutil.copyfile(s, work / s.name)
                (work / source.name).write_text(text.replace(old, new))
                built = run([cc, "-std=c11", "-w", "-O1", "-I", work, "-I", CORE, "-I", KMD, "-I", UAT,
                             "-I", inc, HERE / "replay.c"] + [work / s.name for s in C_SOURCES] +
                            ["-o", work / "replay"], f"mutant-{name}-build.log", check=False) == 0
                killed = False
                if built:
                    rc1 = run([work / "replay", "--checks", work / "checks.txt"],
                              f"mutant-{name}-checks.log", check=False)
                    rc2 = run([work / "replay", out / "cases.txt", work / "results.txt"],
                              f"mutant-{name}-run.log", check=False)
                    differing = 0
                    if rc2 == 0:
                        got = (work / "results.txt").read_text().splitlines()
                        want = (out / "results-replay.txt").read_text().splitlines()
                        differing = sum(1 for x, y in zip(got, want) if x != y) + \
                            abs(len(got) - len(want))
                    killed = rc1 != 0 or rc2 != 0 or differing > 0
                mutants.append({"name": name, "file": source.name, "built": built,
                                "killed": killed})
                if not killed:
                    failures.append({"reason": f"mutant survived or did not build: {name}"})
        report.update({
            "cases": {"total": len(rows), "seed": hex(SEED), **dict(stats),
                      "by_class": {k: dict(v) for k, v in sorted(by_class.items())}},
            "differences": {f: {"why": why, "windows": hex(expected_windows[f]),
                                "linux_values_seen": sorted(hex(v) for v in linux_values[f])[:8]}
                            for f, (why, _) in DIFFERENCES.items()},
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
            "cases": report.get("cases", {}).get("total"),
            "accepted": report.get("cases", {}).get("accepted"),
            "failures": len(failures),
            "mutants_killed": report.get("mutants", {}).get("killed"),
            "receipt": str(out / "result.json")}))
    sys.exit(0 if report["result"] == "passed" else 1)


if __name__ == "__main__":
    main()
