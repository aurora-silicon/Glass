#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Differential E2E: the C G17 compute port vs the public Linux Rust.

The C (drivers/AppleAgxWddm/core/agxw_agx3_compute.c) must equal, byte for
byte, the Linux e50ba38 m5 Rust with its compute payload parsed in the
asahi_drm.h layout (the verbatim e50ba38 g18/uapi/command.rs parser) plus the
G17 exact-prior refusal. Every case where that reference differs from the
unchanged m5 Rust must fall in a documented payload class. Prints PASS or FAIL
and writes a receipt (result.json) with the hashes of everything it compared."""
import argparse
import collections
import gzip
import hashlib
import importlib.util
import json
from pathlib import Path
import platform
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
CORE = ROOT / "drivers/AppleAgxWddm/core"
KMD = ROOT / "drivers/AppleAgxWddm/core"
REVISION = "e50ba38b24140fc0751b811ea093c8f843bcec76"
DEFAULT_LINUX = "/path/to/worktree/linux"
M5 = "drivers/gpu/drm/asahi/m5"
# SHA-256 of `git show e50ba38b:drivers/gpu/drm/asahi/m5/<file>`.
REFERENCE_SHA = {
    "command.rs": "401f084a3feb20bbd8f31bc5f2a280f80ac2e9b13acb27e45cd91a2a4ea336e3",
    "compute.rs": "7eab2439db36247c95ff27fcb9854dd9c5b47bd51bd07eec425aaa46a6b3e73a",
    "channel.rs": "83c4f19c4b47dcbdaf26dbf2a0c5f29bcad5463995099d701da69edab0c1b705",
    "sksm.rs": "52a502ca62855c37306e5b8ed06a153c67406f61b6abbb7708ef6d7bdbdd1899",
    "submission.rs": "53223fb17075d20d1b67f1630cc95fe8cf228d61e9be5d41401b89f737f60be8",
    "completion.rs": "4db22874f842c04d983c56331819d3cfd850f649e1146ff3119206ce0c6a6d60",
    "render_desc.rs": "13ee5cc7d1789139a2e1bc84195e8545c31292b0d79ee5a699e97611cedfa937",
    "render.rs": "9f8700ac29dd63c12e412c07cff13c3543c8dc0888594e46060f79116c58fee8",
    "resources/application_compute.rs":
        "e0e62ae990216d89d28c4d7da5642f5d8e94cca5f42d0c073e79a03e32be0c7d",
    "drm.rs": "d1b26bb5cd3cdc3747d465f6b59bf3de2bca52dd13709220c11ad465e271e509",
    "live_boot.rs": "6685175785c11a2d6cd839130d33425dc11d17d883f8249513ce549dee495873",
    "resources.rs": "134c996d4913b45a39ea55fe47e0e4bee5932f42111620e101e1c8f96c14ae26",
    "resources/graphics_usc.rs": "4e05a11f837a4f5ef67baf84e5212f5eddd370c620a47f11e74fe489e7a36560",
}
COMPILED = ["command.rs", "compute.rs", "channel.rs", "sksm.rs", "submission.rs", "completion.rs",
            "render_desc.rs", "render.rs", "resources/application_compute.rs"]
G18_UAPI = "drivers/gpu/drm/asahi/g18/uapi/command.rs"
G18_UAPI_SHA = "9655c0eec6b40e1b998ebf8250ff137f2516f2f372dcd699c85a64922faa5fca"
# (m5/command.rs lines, g18/uapi/command.rs lines), applied bottom-up: the
# compute constants and UapiComputeCommand::parse.
UAPI_PATCH = [((399, 432), (476, 513)), ((17, 17), (63, 64)), ((15, 15), (60, 62)),
              ((13, 13), (48, 59))]
UAPI_PATCH_ANCHORS = {13: "pub(crate) const UAPI_COMPUTE_SIZE: usize = 88;",
                      15: "pub(crate) const UAPI_G18_COMPUTE_SIZE: usize = 136;",
                      17: "pub(crate) const COMPUTE_G18_RESOURCES: u32 = 1 << 2;",
                      399: "    fn parse(raw: &[u8]) -> Result<Self, UapiTranslateError> {",
                      429: "            prior_vdm: if has_resources { 0 } else { get_u64(&raw, 0x48) },",
                      432: "    }"}
# Payload classes where the asahi_drm.h reference may differ from unchanged
# m5, in the order a differing case is assigned to them.
DIVERGENCE = [
    ("flag_bit2", lambda p: len(p) >= 4 and p[0] & 4,
     "m5 COMPUTE_G18_RESOURCES (136-byte form, words at 72); asahi_drm.h DRM_ASAHI_COMPUTE_AS_BUILD, "
     "an unknown flag here"),
    ("flag_bit19", lambda p: len(p) >= 4 and p[2] & 8,
     "asahi_drm.h DRM_ASAHI_COMPUTE_G18_RESOURCES (264-byte form, words at 200); unknown to m5"),
    ("m5_scs_prior_0x40_0x58", lambda p: any(p[0x40:0x58]),
     "m5 reads scs_layout/prior_vdm/prior_cdm there; asahi_drm.h ts_end_copies[0..2], must be zero"),
    ("scs_0x80", lambda p: any(p[0x80:0x88]),
     "asahi_drm.h scs_layout (passed through, unused by the M5 descriptor); m5 refuses it as tail"),
    ("prior_0x88_0x98", lambda p: any(p[0x88:0x98]),
     "asahi_drm.h prior_vdm/prior_cdm (refused on the submit path); m5 refuses them as tail"),
    ("ts_copies_0x58_0x80", lambda p: any(p[0x58:0x80]), "both refuse; statuses agree except with a flag class"),
    ("g17p_0x98_200", lambda p: any(p[0x98:200]), "both refuse as tail"),
    ("beyond_136", lambda p: any(p[136:264]), "m5's padded form ends at 136, asahi_drm.h's at 264"),
    ("beyond_264", lambda p: any(p[264:]), "both refuse as tail"),
]
# On the submit path the KMD may admit what m5 refuses, and refuse what m5
# admits, only in these classes.
ADMITS_ONLY_KMD = {"scs_0x80"}
REFUSES_ONLY_KMD = {"m5_scs_prior_0x40_0x58"}
SOURCE = CORE / "agxw_agx3_compute.c"
DEPS = [CORE / "agxw_agx3_translate.c", CORE / "agxw_agx3_sksm.c"]
INCLUDES = ["-I", CORE, "-I", KMD]
MIN_CASES = 7000
FRAME_LIMIT = 4096
SANITIZED = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-fsanitize=address,undefined",
             "-fno-sanitize-recover=undefined", "-fno-omit-frame-pointer"]
STRICT = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic", "-Wvla", "-Wconversion",
          "-Wsign-conversion", "-Wshadow", "-Wparentheses", "-ffreestanding", "-O2"]
ALLOWED_IMPORTS = {"memset", "memcpy", "memmove", "bzero", "__bzero", "__memset_chk",
                   "__memcpy_chk", "__memmove_chk", "__stack_chk_fail", "__stack_chk_guard",
                   "agxw_g17_queue_usc_window_validate", "agxw_g17_encode_channel_config",
                   "agxw_g17_encode_channel_state_reset", "agxw_g17_encode_sksm_add_kicks",
                   "agxw_g17_prepare_sksm_entry", "agxw_g17_graphics_pointer_head",
                   "agxw_g17_compute_complete_at"}

# Statuses each op must produce at least once.
EXPECTED = {
    "parse": ["OK", "PayloadTruncated", "PayloadTail"],
    "translate": ["OK", "Parse(PayloadTruncated)", "Attach(AttachmentPayloadSize)",
                  "Attach(AttachmentCount)", "Attach(AttachmentFields)", "QueueUscAlignment",
                  "QueueUscRange", "FlagsUnknownBits", "AddressAlignment", "AddressRange",
                  "SamplerCount", "SamplerPair", "HelperProgram", "Add3ProofAttachments"],
    "submit": ["OK", "Parse(PayloadTruncated)", "Parse(PayloadTail)", "Prior", "Profile", "Stream",
               "Translate(AddressAlignment)", "Translate(AddressRange)", "Translate(HelperProgram)",
               "Translate(QueueUscAlignment)"],
    "registers": ["OK", "AddressOverflow", "BufferTooSmall"],
    "descriptor": ["OK", "AddressOverflow", "BufferTooSmall", "CdmTerminatorBeforeStream"],
    "session": ["OK", "ENOTSUPP", "EBUSY"],
    "owner": ["NEW:OK", "NEW:ENOTSUPP", "NEW:EBUSY", "NEW:EINVAL", "NEXT:OK", "NEXT:EBUSY",
              "NEXT:EINVAL", "PUB:OK", "PUB:EBUSY", "PUB:EINVAL", "DONE:1", "DONE:0", "DONE:EINVAL",
              "INST:1", "INST:0", "APP:OK", "APP:EBUSY", "APP:EINVAL"],
}
UNREACHABLE = {
    "translate FlagsUnsupported":
        "nonzero G18 words exist only with flag bit 19, which translate refuses first "
        "(FlagsUnknownBits); the check is ported in order anyway.",
    "translate AddressRange from base + size overflow":
        "end > base, so base + (end - base) = end cannot wrap.",
    "submit Translate(FlagsUnknownBits|SamplerCount|SamplerPair|Add3ProofAttachments)":
        "the drm.rs admission refuses flags, samplers and timestamps first (ENOTSUPP).",
    "owner NEW:EFAULT":
        "the alias translation check is the kernel mapper's (KM); both page-table shims agree.",
    "C-only refusals":
        "NULL payload with a length, an attachment list above 16 entries, storage within "
        "0x24000 of 2^64 (kernel Rust panics on the unchecked add): not generated.",
}

# Each mutant is a plausible porting mistake in agxw_agx3_compute.c; every one
# must change at least one case.
MUTANTS = [
    ("parse: G18 suffix behind bit 2 (m5)", "(get32(payload, 0) & AGXW_G17_COMPUTE_G18_RESOURCES)",
     "(get32(payload, 0) & (1u << 2))"),
    ("parse: ts_end_copies not checked", "!all_zero(raw + TS_COPIES, SCS_LAYOUT - TS_COPIES) ||", "0 ||"),
    ("parse: G17P words not checked", "!all_zero(raw + UNSUPPORTED, COMPUTE_SIZE - UNSUPPORTED) ||", "0 ||"),
    ("parse: unused tail ignores the flag", "unused_tail = has_resources ? G18_COMPUTE_SIZE : COMPUTE_SIZE;",
     "unused_tail = G18_COMPUTE_SIZE;"),
    ("parse: short flagged payload by 4", "if (has_resources && bytes < G18_COMPUTE_SIZE)",
     "if (has_resources && bytes < G18_COMPUTE_SIZE - 4u)"),
    ("parse: tail after 264 ignored", "if (bytes > G18_COMPUTE_SIZE && !all_zero(", "if (0 && !all_zero("),
    ("parse: prior words crossed", "out->prior_vdm = get64(raw, PRIOR_VDM);",
     "out->prior_vdm = get64(raw, PRIOR_CDM);"),
    ("parse: scs at m5 offset", "out->scs_layout = get64(raw, SCS_LAYOUT);", "out->scs_layout = get64(raw, 0x40);"),
    ("parse: G18 words at m5 offset", "get32(raw, COMPUTE_SIZE + i * 4u)", "get32(raw, 72u + i * 4u)"),
    ("parse: helper config offset", "out->helper.config = get32(raw, 0x24);", "out->helper.config = get32(raw, 0x20);"),
    ("parse: end handle offset", "out->timestamps.end.handle = get32(raw, 0x38);",
     "out->timestamps.end.handle = get32(raw, 0x3c);"),
    ("translate: window not validated", "if ((e = agxw_g17_queue_usc_window_validate(space)) != 0)",
     "if ((e = 0) != 0)"),
    ("translate: flag 16 admitted", "if ((command->flags & ~ADD3) != 0u)",
     "if ((command->flags & ~(ADD3 | (1u << 16))) != 0u)"),
    ("translate: end alignment", "(command->control_stream_end & 3u) != 0u ||", ""),
    ("translate: end == base admitted", "command->control_stream_end <= command->control_stream_base)",
     "command->control_stream_end < command->control_stream_base)"),
    ("translate: stream needs write", "command->control_stream_end - command->control_stream_base,\n"
     "                           AGXW_G17_GPU_READ)", "command->control_stream_end - command->control_stream_base,\n"
     "                           AGXW_G17_GPU_WRITE)"),
    ("translate: stream size + 4", "command->control_stream_end - command->control_stream_base,\n",
     "command->control_stream_end - command->control_stream_base + 4u,\n"),
    ("translate: 1024 samplers refused", "if (count > MAX_SAMPLERS)", "if (count >= MAX_SAMPLERS)"),
    ("translate: sampler pairing", "if ((heap == 0u) != (count == 0u))", "if (0)"),
    ("translate: sampler alignment 4", "if ((heap & (SAMPLER_SIZE - 1u)) != 0u)", "if ((heap & 3u) != 0u)"),
    ("translate: sampler size 4", "(uint64_t)count * SAMPLER_SIZE", "(uint64_t)count * 4u"),
    ("translate: helper data ignored", "h->binary == 0u && h->config == 0u && h->data == 0u",
     "h->binary == 0u && h->config == 0u"),
    ("translate: add3 size <=", "if (list->entries[i].size < ADD3_BYTES)", "if (list->entries[i].size <= ADD3_BYTES)"),
    ("translate: add3 output read", "list->entries[2].address, ADD3_BYTES, AGXW_G17_GPU_WRITE",
     "list->entries[2].address, ADD3_BYTES, AGXW_G17_GPU_READ"),
    ("translate: add3 count < 3", "if (list->count != 3u)", "if (list->count < 3u)"),
    ("translate: attachments read", "list->entries[i].size,\n                                   AGXW_G17_GPU_WRITE",
     "list->entries[i].size,\n                                   AGXW_G17_GPU_READ"),
    ("translate: terminator end - 8", "out->control_stream_terminator = command->control_stream_end - 4u;",
     "out->control_stream_terminator = command->control_stream_end - 8u;"),
    ("translate: usc base dropped", "out->usc_exec_base = space->usc_base;", "out->usc_exec_base = 0u;"),
    ("translate: scs dropped", "out->scs_layout = command->scs_layout;", "out->scs_layout = 0u;"),
    ("translate: attachments dropped", "out->attachments = *list;", "out->attachments = empty;"),
    ("admit: flags ignored", "if (command->flags != 0u || command->sampler_heap", "if (command->sampler_heap"),
    ("admit: start offset ignored", "t->start.handle != 0u || t->start.offset != 0u ||", "t->start.handle != 0u ||"),
    ("admit: 48 refused", "if (stream_bytes > AGXW_G17_M5_COMPUTE_STREAM_BYTES)",
     "if (stream_bytes >= AGXW_G17_M5_COMPUTE_STREAM_BYTES)"),
    ("admit: wrapping subtraction", "stream_bytes = command->control_stream_end > command->control_stream_base\n"
     "                       ? command->control_stream_end - command->control_stream_base\n"
     "                       : 0u;", "stream_bytes = command->control_stream_end - command->control_stream_base;"),
    ("submit: prior_cdm ignored", "if (command.prior_vdm != 0u || command.prior_cdm != 0u)",
     "if (command.prior_vdm != 0u)"),
    ("submit: prior after admission",
     "    if (command.prior_vdm != 0u || command.prior_cdm != 0u)\n"
     "        return AGXW_G17_TRANSLATE_PRIOR_REFUSED;\n"
     "    if ((e = agxw_g17_admit_compute(&command)) != 0)\n        return e;\n",
     "    if ((e = agxw_g17_admit_compute(&command)) != 0)\n        return e;\n"
     "    if (command.prior_vdm != 0u || command.prior_cdm != 0u)\n"
     "        return AGXW_G17_TRANSLATE_PRIOR_REFUSED;\n"),
    ("registers: 538 default", "p->descriptor_control_538 == 0u ? 0x60u :", "p->descriptor_control_538 == 0u ? 0x61u :"),
    ("registers: 60b bit", "(p->descriptor_flag_60b ? UINT64_C(0x80) : 0u)", "(p->descriptor_flag_60b ? UINT64_C(0x40) : 0u)"),
    ("registers: 10099/10091 crossed", "{0x10099u, v[6]},", "{0x10099u, v[7]},"),
    ("descriptor: secondary offsets as primary", "{5u, 0xf000u, 0xf405u, 0x1e400u}", "{0xf405u, 0xf000u, 5u, 0x1e400u}"),
    ("registers: robustness | 1 dropped", "{0x14070u, p->robustness | 1u},", "{0x14070u, p->robustness},"),
    ("registers: final a599 recomputed", "{0x0a599u, UINT64_C(0x0000006000400020)},",
     "{0x0a599u, (control_538 << 32) | UINT64_C(0x00400020)},"),
    ("descriptor: f68 not masked", "put64(raw, 0xf68, p->registers.dispatch_identity & UINT64_C(0xffffffff));",
     "put64(raw, 0xf68, p->registers.dispatch_identity);"),
    ("descriptor: register counts", "{37u, 39u, 39u, 40u}", "{40u, 40u, 40u, 40u}"),
    ("descriptor: terminator check", "if (p->cdm_terminator < p->registers.cdm_base)", "if (0)"),
    ("descriptor: enable byte", "raw[0xfba] = p->shared_control_enabled ? 1u : 0u;",
     "raw[0xfb9] = p->shared_control_enabled ? 1u : 0u;"),
    ("compute: add overflow >=", "if (offset > UINT64_MAX - base)", "if (offset >= UINT64_MAX - base)"),
    ("owner: scheduler record kept", "memset(descriptor + 0x4000, 0, 0xc8u);", "(void)0;"),
    ("owner: event stamp", "d.event_machine_stamp = generation * 0x100u;", "d.event_machine_stamp = generation;"),
    ("owner: preempt/robustness crossed", "d.registers.preempt_base = owner->storage + UINT64_C(0x20000);",
     "d.registers.preempt_base = owner->storage + UINT64_C(0x24000);"),
    ("owner: dispatch stamps", "d.dispatch_stamps[1] = SIGNALS + 0x80u;", "d.dispatch_stamps[1] = SIGNALS + 0x40u;"),
    # (Some(0) at generation 1 is not a mutant: unwrap_or(first_predecessor = 0) encodes it alike.)
    ("owner: previous stamp off by one", "queue.previous_stamp = generation != 1u ? (uint64_t)generation - 1u : 0u;",
     "queue.previous_stamp = generation != 1u ? (uint64_t)generation : 0u;"),
    ("owner: rce tags", "o.rce[0].tag = 37u;", "o.rce[0].tag = 4u;"),
    ("owner: owner context crossed", "c.owner_context = install ? 0u : 1u;", "c.owner_context = install ? 1u : 0u;"),
    ("owner: install config event", "c.has_event = (uint8_t)(install == 0);", "c.has_event = 1u;"),
    ("owner: item order", "put64(graph, ITEMS + 8u, DESC);", "put64(graph, ITEMS + 8u, GRAPH + CONFIG + 0x100u);"),
    ("owner: producer 0 at install", "put32(graph, POINTERS + 0x40u, 1u);", "put32(graph, POINTERS + 0x40u, 0u);"),
    ("owner: queue word 0x2c", "put32(graph, queue + 0x2cu, 2u);", "(void)queue;"),
    ("owner: slot[4] as u64", "(uint32_t)slot[4] == 2u", "slot[4] == 2u"),
    ("owner: bitmap bit", "bitmap == (UINT64_C(1) << QUEUE_ID)", "bitmap == (UINT64_C(1) << 11)"),
    ("owner: SKSM first use <=", "if (generation < 256u && !all_zero(", "if (generation <= 256u && !all_zero("),
    ("owner: pointer first use <=", "if (absolute < POINTER_COUNT && !all_zero(", "if (absolute <= POINTER_COUNT && !all_zero("),
    ("owner: next items order", "static const uint64_t addresses[3] = {DESC, GRAPH + CONFIG + 0x100u, GRAPH + CONFIG + 0x200u};",
     "static const uint64_t addresses[3] = {GRAPH + CONFIG + 0x100u, DESC, GRAPH + CONFIG + 0x200u};"),
    ("owner: next kick kept", "memcpy(objects->graph + CONFIG + 0x200u, kick, sizeof(kick));", "(void)kick;"),
    ("owner: publish head", "put32(graph, POINTERS + 0x40u, agxw_g17_compute_pointer_head(generation));",
     "put32(graph, POINTERS + 0x40u, agxw_g17_compute_pointer_head(generation + 1u));"),
    ("owner: completion stamp", "LIST, (uint8_t)QUEUE_ID, generation * 0x100u)", "LIST, (uint8_t)QUEUE_ID, generation << 4)"),
    ("owner: linked offset", "(size_t)(SCHEDULER - DESC) + 0x94u", "(size_t)(SCHEDULER - DESC) + 0x90u"),
    ("session: outer head >=", "(uint64_t)outer_head + 2u > 256u", "(uint64_t)outer_head + 2u >= 256u"),
    ("session: generation cap >", "if (compute_generation >= AGXW_G17_MAX_GRAPHICS_GENERATION)",
     "if (compute_generation > AGXW_G17_MAX_GRAPHICS_GENERATION)"),
    ("record: queue id", "out[22] = (uint8_t)QUEUE_ID;", "out[22] = 11u;"),
    ("record: word 16", "put32(out, 16, 2u);", "put32(out, 16, 1u);"),
    ("install: scheduler word ignored", "    if (registration->scheduler != 0u)\n        return AGXW_G17_COMPUTE_EBUSY;\n", ""),
]


def next_output():
    build = ROOT / "build"
    n = 1
    while (build / f"g17-compute-e2e-{n:02d}").exists():
        n += 1
    return build / f"g17-compute-e2e-{n:02d}"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def uapi_command(m5_text, g18_text):
    m = m5_text.split("\n")
    g = g18_text.split("\n")
    for line, anchor in UAPI_PATCH_ANCHORS.items():
        assert m[line - 1] == anchor, f"m5/command.rs:{line} is not {anchor!r}"
    for (ms, me), (gs, ge) in UAPI_PATCH:
        m[ms - 1:me] = g[gs - 1:ge]
    return "\n".join(m)


def excerpts(text, sources):
    """Every BEGIN/END EXCERPT block must equal the pinned file's lines."""
    checked, failed = [], []
    lines = text.split("\n")
    i = 0
    while i < len(lines):
        if lines[i].startswith("// BEGIN EXCERPT "):
            name, span = lines[i][len("// BEGIN EXCERPT "):].split()
            a, b = (int(x) for x in span.split("-"))
            j = i + 1
            while not lines[j].startswith("// END EXCERPT"):
                j += 1
            body = lines[i + 1:j]
            pinned = sources[name].decode().split("\n")[a - 1:b]
            (checked if body == pinned else failed).append(f"{name}:{a}-{b}")
            i = j
        i += 1
    return checked, failed


def classify(payload):
    for name, test, _ in DIVERGENCE:
        if test(payload):
            return name
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--linux", type=Path, default=Path(DEFAULT_LINUX),
                        help="clone containing " + REVISION)
    parser.add_argument("--output", type=Path, help="default: build/g17-compute-e2e-NN (next free)")
    parser.add_argument("--no-mutants", action="store_true")
    args = parser.parse_args()
    out = args.output or next_output()
    out.mkdir(parents=True)
    cc, rustc = shutil.which("clang") or "clang", shutil.which("rustc") or "rustc"
    report = {"revision": REVISION, "linux_reference": {"repository": str(args.linux), "files": {}},
              "failures": []}
    failures = report["failures"]

    def run(command, log, check=True, cwd=None, stdout=None):
        with open(out / log, "w") as f:
            rc = subprocess.run([str(c) for c in command], stdout=stdout or f, stderr=f, cwd=cwd).returncode
        if check and rc != 0:
            raise RuntimeError(f"{command[0]} failed ({rc}); see {out / log}")
        return rc

    def capture(command):
        return subprocess.run([str(c) for c in command], capture_output=True, text=True,
                              check=True).stdout.strip()

    try:
        # 1. Reference sources, byte-exact at the pinned commit.
        commit = capture(["git", "-C", args.linux, "rev-parse", "--verify", REVISION + "^{commit}"])
        assert commit == REVISION, "pinned commit not found"
        sources = {}
        for name, expected in REFERENCE_SHA.items():
            data = subprocess.run(["git", "-C", str(args.linux), "show", f"{REVISION}:{M5}/{name}"],
                                  capture_output=True, check=True).stdout
            actual = sha(data)
            report["linux_reference"]["files"][name] = {
                "sha256": actual, "pinned": expected,
                "use": "compiled unchanged" if name in COMPILED else "verbatim excerpts"}
            assert actual == expected, f"{name}: SHA-256 {actual} != pinned {expected}"
            sources[name] = data
        g18 = subprocess.run(["git", "-C", str(args.linux), "show", f"{REVISION}:{G18_UAPI}"],
                             capture_output=True, check=True).stdout
        report["linux_reference"]["files"][G18_UAPI] = {
            "sha256": sha(g18), "pinned": G18_UAPI_SHA,
            "use": "lines %s replace m5/command.rs lines %s in the uapi build" % (
                [s for _, s in UAPI_PATCH], [m for m, _ in UAPI_PATCH])}
        assert sha(g18) == G18_UAPI_SHA, f"{G18_UAPI}: SHA-256 mismatch"
        for variant in ("linux", "uapi"):
            ref = out / f"reference-{variant}"
            (ref / "m5" / "resources").mkdir(parents=True)
            for name in COMPILED:
                (ref / "m5" / name).write_bytes(sources[name])
            shutil.copyfile(HERE / "reference.rs", ref / "reference.rs")
        patched = uapi_command(sources["command.rs"].decode(), g18.decode())
        (out / "reference-uapi" / "m5" / "command.rs").write_text(patched)
        report["linux_reference"]["uapi_command_rs_sha256"] = sha(patched.encode())
        checked, failed = excerpts((HERE / "reference.rs").read_text(), sources)
        report["excerpts"] = {"verbatim": checked, "differ": failed}
        failures += [{"reason": f"reference.rs excerpt differs from pinned {f}"} for f in failed]
        if len(checked) < 6:
            failures.append({"reason": f"only {len(checked)} excerpts found"})
        report["toolchain"] = {"rustc": capture([rustc, "-vV"]),
                               "clang": capture([cc, "--version"]).splitlines()[0],
                               "python": sys.version.split()[0], "host": platform.platform()}

        # 2. Builds.
        engines = {}
        for variant in ("uapi", "linux"):
            for mode, checks in (("checked", "on"), ("wrapping", "off")):
                exe = out / f"{variant}-{mode}"
                cfg = ["--cfg", "uapi_layout"] if variant == "uapi" else []
                run([rustc, "--edition=2021", "-O", "-C", f"overflow-checks={checks}"] + cfg +
                    ["reference.rs", "-o", exe], f"rust-{variant}-{mode}.log",
                    cwd=out / f"reference-{variant}")
                engines[f"{variant}-{mode}"] = exe
        run([cc] + SANITIZED + INCLUDES + [HERE / "replay.c", SOURCE] + DEPS + ["-o", out / "replay"],
            "c-build.log")
        engines["c"] = out / "replay"
        obj = out / "agxw_agx3_compute.o"
        run([cc] + STRICT + INCLUDES + ["-c", SOURCE, "-o", obj], "strict-compute.log")
        names = capture(["nm", "-u", obj]).split()
        if platform.system() == "Darwin":
            names = [n[1:] if n.startswith("_") else n for n in names]
        extra = set(names) - ALLOWED_IMPORTS
        if extra:
            failures.append({"reason": f"compute port imports {sorted(extra)}"})
        shim = out / "msvc-shim"
        shim.mkdir()
        (shim / "string.h").write_text("#pragma once\n#include <stddef.h>\n"
                                       "void *memset(void *, int, size_t);\n"
                                       "void *memcpy(void *, const void *, size_t);\n"
                                       "void *memmove(void *, const void *, size_t);\n")
        for target in ("aarch64-pc-windows-msvc", "x86_64-pc-windows-msvc"):
            run([cc, "--driver-mode=cl", f"--target={target}", "/std:c11", "/W4", "/WX", "/Zs",
                 "/X", "-imsvc", shim, "/I", CORE, "/I", KMD, "--", SOURCE], f"clang-cl-{target}.log")
        run([cc, "--target=aarch64-pc-windows-msvc", "-std=c11", "-ffreestanding", "-O2",
             "-fstack-usage", "-isystem", shim] + INCLUDES +
            ["-c", SOURCE, "-o", out / "agxw_agx3_compute.obj"], "stack-compute.log", cwd=out)
        frames = {}
        for line in (out / "agxw_g17_compute.su").read_text().splitlines():
            where, size, kind = line.split("\t")
            frames[where.rsplit(":", 1)[-1]] = {"bytes": int(size), "kind": kind}
        worst = max(v["bytes"] for v in frames.values())
        if worst >= FRAME_LIMIT or any(v["kind"] != "static" for v in frames.values()):
            failures.append({"reason": f"stack frame {worst} >= {FRAME_LIMIT} or dynamic"})
        report["build"] = {"sanitized_flags": SANITIZED, "strict_flags": STRICT,
                           "imports": sorted(set(names)),
                           "clang_cl": ["/std:c11", "/W4", "/WX", "/Zs"],
                           "aarch64_windows_frames": dict(sorted(frames.items(),
                                                                 key=lambda kv: -kv[1]["bytes"])),
                           "frame_limit": FRAME_LIMIT}

        # 3. Cases.
        spec = importlib.util.spec_from_file_location("compute_cases", HERE / "cases.py")
        cases = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cases)
        generated = cases.generate()
        case_file = out / "cases.txt"
        case_file.write_text("\n".join(generated.lines) + "\n")
        meta = generated.meta
        report["cases"] = {"count": len(meta), "seed": hex(cases.SEED),
                           "sha256": sha(case_file.read_bytes()),
                           "by_op": dict(collections.Counter(m["op"] for m in meta)),
                           "by_family": dict(collections.Counter(m["family"].split("/")[0] + "/" +
                                                                 m["family"].split("/")[1]
                                                                 for m in meta))}
        if len(meta) < MIN_CASES:
            failures.append({"reason": f"only {len(meta)} cases (< {MIN_CASES})"})

        # 4. Engines.
        results, digests = {}, {}
        for name, exe in engines.items():
            path = out / f"out-{name}.txt"
            with open(path, "w") as f:
                rc = subprocess.run([str(exe), str(case_file)], stdout=f,
                                    stderr=open(out / f"run-{name}.log", "w")).returncode
            if rc != 0:
                failures.append({"reason": f"engine {name} exited {rc}"})
            data = path.read_bytes()
            digests[name] = sha(data)
            results[name] = [line.split(" ", 2) for line in data.decode().splitlines()]
            if len(results[name]) != len(meta):
                failures.append({"reason": f"engine {name}: {len(results[name])} results"})
        report["outputs"] = {"sha256": digests,
                             "compared_bytes": sum(len(r[2]) // 2 for r in results["c"] if len(r) > 2)}

        # 5. Comparisons.
        expected = results["uapi-checked"]
        for a, b, why in (("uapi-checked", "uapi-wrapping", "checked and wrapping uapi Rust differ"),
                          ("linux-checked", "linux-wrapping", "checked and wrapping linux Rust differ"),
                          ("uapi-checked", "c", "C differs from the uapi Rust")):
            bad = [i for i, (x, y) in enumerate(zip(results[a], results[b])) if x != y]
            for i in bad[:25]:
                failures.append({"case": i, "family": meta[i]["family"], "reason": why,
                                 a: results[a][i][1], b: results[b][i][1]})
            if len(bad) > 25:
                failures.append({"reason": f"{why}: {len(bad)} cases in all"})
        panics = [i for i, r in enumerate(expected) if r[1] == "PANIC"]
        if panics:
            failures.append({"reason": f"{len(panics)} reference panics", "first": panics[:10]})
        wrong = [(i, meta[i]["family"], meta[i]["expect"], expected[i][1]) for i in range(len(meta))
                 if "expect" in meta[i] and meta[i]["expect"] != expected[i][1]]
        for i, family, want, got in wrong:
            failures.append({"case": i, "family": family, "reason": f"expected {want}, got {got}"})
        produced = collections.defaultdict(set)
        statuses = collections.Counter()
        for i, r in enumerate(expected):
            op = meta[i]["op"]
            if op == "owner":
                for token in r[1].split(","):
                    key = ":".join(token.split(":")[:2]) if not token.startswith(("CNT", "CPL")) else token[:3]
                    produced[op].add(key)
                    statuses[(op, key)] += 1
            else:
                produced[op].add(r[1])
                statuses[(op, r[1])] += 1
        for op, want in EXPECTED.items():
            missing = [s for s in want if s not in produced[op]]
            if missing:
                failures.append({"reason": f"{op}: never produced {missing}"})
        report["statuses"] = {f"{op} {s}": n for (op, s), n in sorted(statuses.items())}
        report["unreachable"] = UNREACHABLE

        # Mesa-shaped submits: the early answer's streams, as the KMD answers them.
        mesa = collections.defaultdict(collections.Counter)
        for i, m in enumerate(meta):
            if m["family"].startswith("mesa/"):
                mesa[m["family"][5:]][expected[i][1]] += 1
        report["mesa_shapes"] = {k: dict(v) for k, v in sorted(mesa.items())}

        # uapi vs unchanged m5.
        divergence = {"equal": 0, "differ": 0, "classes": collections.Counter(),
                      "kmd_admits_m5_refuses": collections.Counter(),
                      "kmd_refuses_m5_admits": collections.Counter()}
        for i, m in enumerate(meta):
            ours, theirs = expected[i], results["linux-checked"][i]
            if ours == theirs:
                divergence["equal"] += 1
                continue
            divergence["differ"] += 1
            payload = bytes.fromhex(m.get("payload", ""))
            cls = classify(payload) if "payload" in m else None
            if cls is None:
                failures.append({"case": i, "family": m["family"], "reason": "unclassified uapi/linux difference",
                                 "uapi": ours[1], "linux": theirs[1]})
                continue
            divergence["classes"][cls] += 1
            if m["op"] == "submit":
                if ours[1] == "OK" and theirs[1] != "OK":
                    divergence["kmd_admits_m5_refuses"][cls] += 1
                    if cls not in ADMITS_ONLY_KMD:
                        failures.append({"case": i, "reason": f"KMD admits what m5 refuses ({cls})"})
                if ours[1] != "OK" and theirs[1] == "OK":
                    divergence["kmd_refuses_m5_admits"][cls] += 1
                    if cls not in REFUSES_ONLY_KMD:
                        failures.append({"case": i, "reason": f"KMD refuses what m5 admits ({cls})"})
        report["divergence"] = {k: (dict(v) if isinstance(v, collections.Counter) else v)
                                for k, v in divergence.items()}
        report["divergence_classes"] = {name: why for name, _, why in DIVERGENCE}
        # Mesa's 128-byte payloads outside every divergence class (no flag bit 2/19)
        # must equal unchanged m5: the asahi_drm.h layout changes nothing for them.
        mesa_equal = all(expected[i] == results["linux-checked"][i] for i, m in enumerate(meta)
                         if m["family"].startswith("mesa/") and len(bytes.fromhex(m["payload"])) == 128
                         and classify(bytes.fromhex(m["payload"])) is None)
        report["mesa_128_byte_equal_to_m5"] = mesa_equal
        if not mesa_equal:
            failures.append({"reason": "a Mesa-shaped 128-byte payload differs from unchanged m5"})

        # 6. Mutants.
        mutants = []
        if not args.no_mutants:
            text = SOURCE.read_text()
            expected_bytes = (out / "out-uapi-checked.txt").read_bytes()
            for k, (name, old, new) in enumerate(MUTANTS):
                if text.count(old) != 1:
                    failures.append({"reason": f"mutant anchor not unique ({text.count(old)}): {name}"})
                    continue
                mdir = out / "mutants" / f"{k:02d}"
                mdir.mkdir(parents=True)
                (mdir / "agxw_agx3_compute.c").write_text(text.replace(old, new))
                rc = run([cc, "-std=c11", "-O1", "-w"] + INCLUDES + [HERE / "replay.c",
                         mdir / "agxw_agx3_compute.c"] + DEPS + ["-o", mdir / "replay"],
                         f"mutants/{k:02d}/build.log", check=False)
                if rc != 0:
                    mutants.append({"name": name, "killed": False, "why": "did not build"})
                    failures.append({"reason": f"mutant did not build: {name}"})
                    continue
                proc = subprocess.run([str(mdir / "replay"), str(case_file)], capture_output=True,
                                      timeout=600)
                got = proc.stdout
                killed = proc.returncode != 0 or got != expected_bytes
                first = None
                if killed and proc.returncode == 0:
                    for line_a, line_b in zip(expected_bytes.split(b"\n"), got.split(b"\n")):
                        if line_a != line_b:
                            first = int(line_a.split(b" ")[0])
                            break
                mutants.append({"name": name, "killed": killed,
                                "first_case": first, "family": meta[first]["family"] if first is not None else None})
                if not killed:
                    failures.append({"reason": f"mutant survived: {name}"})
                (mdir / "replay").unlink(missing_ok=True)
                shutil.rmtree(mdir / "replay.dSYM", ignore_errors=True)
        report["mutants"] = {"count": len(mutants), "killed": sum(m["killed"] for m in mutants),
                             "list": mutants}

        # 7. Receipt artefacts.
        for name in ["cases.txt"] + [f"out-{e}.txt" for e in engines]:
            raw = (out / name).read_bytes()
            with gzip.GzipFile(out / (name + ".gz"), "wb", mtime=0) as f:
                f.write(raw)
            report.setdefault("artefacts", {})[name + ".gz"] = {"sha256_gz": sha((out / (name + ".gz")).read_bytes()),
                                                                 "sha256_raw": sha(raw)}
            (out / name).unlink()
        (out / "cases.json").write_text(json.dumps(meta))
        report["sources"] = {str(p.relative_to(ROOT)): sha(p.read_bytes()) for p in
                             [SOURCE, CORE / "agxw_agx3_compute.h"] + DEPS +
                             [HERE / "reference.rs", HERE / "replay.c", HERE / "cases.py", HERE / "run.py"]}
    except Exception as e:  # noqa: BLE001 - every failure goes into the receipt
        failures.append({"reason": f"harness error: {e}"})
    report["result"] = "FAIL" if failures else "PASS"
    (out / "result.json").write_text(json.dumps(report, indent=2, default=str) + "\n")
    print(report["result"], out / "result.json")
    if failures:
        for f in failures[:20]:
            print(" ", f)
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
