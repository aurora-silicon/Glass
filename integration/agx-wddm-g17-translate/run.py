#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Differential E2E: the C G17 render-command translator vs the public Linux Rust.

The C must equal, byte for byte, the Linux e50ba38 m5 Rust with its render
payload parsed in the asahi_drm.h layout (the verbatim e50ba38
g18/uapi/command.rs parser) plus the G17 exact-prior refusal; every case where
that reference differs from the unchanged m5 Rust must fall in a documented
class (FAILURE-MODEL.md 30-35)."""
import argparse
import collections
import gzip
import hashlib
import importlib.util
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
REVISION = "e50ba38b24140fc0751b811ea093c8f843bcec76"
DEFAULT_LINUX = "/path/to/worktree/linux"
M5 = "drivers/gpu/drm/asahi/m5"
# SHA-256 of `git show e50ba38b:drivers/gpu/drm/asahi/m5/<file>`. The first four
# are compiled unchanged; drm.rs and the two resources files supply verbatim
# excerpts (compared line by line below).
REFERENCE_SHA = {
    "command.rs": "401f084a3feb20bbd8f31bc5f2a280f80ac2e9b13acb27e45cd91a2a4ea336e3",
    "render_desc.rs": "13ee5cc7d1789139a2e1bc84195e8545c31292b0d79ee5a699e97611cedfa937",
    "render.rs": "9f8700ac29dd63c12e412c07cff13c3543c8dc0888594e46060f79116c58fee8",
    "submission.rs": "53223fb17075d20d1b67f1630cc95fe8cf228d61e9be5d41401b89f737f60be8",
    "drm.rs": "d1b26bb5cd3cdc3747d465f6b59bf3de2bca52dd13709220c11ad465e271e509",
    "resources/graphics_job.rs": "1416e1517a8c0b4012f327536c23ccc12c30a8ebd48ac6e4aef932eae13eb1fd",
    "resources/graphics_usc.rs": "4e05a11f837a4f5ef67baf84e5212f5eddd370c620a47f11e74fe489e7a36560",
}
COMPILED = ["command.rs", "render_desc.rs", "render.rs", "submission.rs"]
# The asahi_drm.h render layout as Linux e50ba38 parses it for G18.
G18_UAPI = "drivers/gpu/drm/asahi/g18/uapi/command.rs"
G18_UAPI_SHA = "9655c0eec6b40e1b998ebf8250ff137f2516f2f372dcd699c85a64922faa5fca"
# (m5/command.rs lines, replacement lines of g18/uapi/command.rs or None),
# applied bottom-up: the render constants and UapiRenderCommand::parse.
UAPI_PATCH = [((11, 11), (34, 47)), ((19, 20), None), ((22, 24), (65, 67)),
              ((324, 380), (398, 457))]
UAPI_PATCH_ANCHORS = {11: "pub(crate) const UAPI_RENDER_SIZE: usize = 272;",
                      20: "pub(crate) const UAPI_G18_RENDER_SIZE: usize = UAPI_RENDER_SIZE + 80;",
                      24: "pub(crate) const RENDER_G18_RESOURCES: u32 = 1 << 21;",
                      324: "    fn parse(raw: &[u8]) -> Result<Self, UapiTranslateError> {",
                      376: "            prior_vdm: get_u64(&raw, 0x100),",
                      380: "    }"}
# Payload classes where the asahi_drm.h reference may differ from unchanged m5.
DIVERGENCE = {
    "ts_copy_words_0_1": "nonzero byte in 0x100..0x110: m5 reads it as prior_vdm/prior_cdm "
                         "(unused); asahi_drm.h ts_frag_end_copies[0..1], must be zero",
    "prior_ordinals": "nonzero byte in 0x140..0x150: m5 refuses it as PayloadTail; asahi_drm.h "
                      "prior_vdm/prior_cdm, parsed, refused on the submit path (no EXACT_PRIOR)",
    "flag_bit21": "m5 RENDER_G18_RESOURCES (suffix at 272); asahi_drm.h RENDER_SHADER_WRITES, "
                  "an unknown flag here",
    "flag_bit25": "asahi_drm.h RENDER_G18_RESOURCES (suffix at 448); an unknown flag to m5",
}
TRANSLATOR = CORE / "agxw_agx3_translate.c"
HEADERS = [CORE / "agxw_agx3_translate.h", CORE / "agxw_agx3_render.h", CORE / "agxw_agx3_uapi.h"]
JOB_C = CORE / "agxw_agx3_job.c"
RENDER = CORE / "agxw_agx3_render.c"  # the "job" op's C encoders
# Stage 1 (drivers/AppleAgxWddm/FAILURE-MODES-stage1-tib.md, failure mode 12):
# the Rust TA || fragment bytes of the job E2E's own (shape, generation)
# cases, pinned; integration/agx-wddm-g17-job checks its production
# descriptors against the same file.
STAGE1_PINS = ROOT / "integration/agx-wddm-g17-job/stage1-linux-descriptors.json"
ENCODERS_CASES = ROOT / "integration/agx-wddm-g17-encoders/cases.py"
INCLUDES = ["-I", CORE, "-I", KMD]
MIN_CASES = 9000
MESA_LENGTH, PRIOR_LENGTH, TRIANGLE_LENGTH = 320, 336, 448
MIN_RANDOM = {"translate": 600, "submit": 400}
FRAME_LIMIT = 4096
SANITIZED = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-fsanitize=address,undefined",
             "-fno-sanitize-recover=undefined", "-fno-omit-frame-pointer"]
STRICT = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic", "-Wvla", "-Wconversion",
          "-Wsign-conversion", "-Wshadow", "-Wparentheses", "-ffreestanding", "-O2"]
ALLOWED_IMPORTS = {"memset", "memcpy", "memmove", "bzero", "__bzero", "__memset_chk",
                   "__memcpy_chk", "__memmove_chk", "__stack_chk_fail", "__stack_chk_guard"}

PARSE = ["PayloadTruncated", "PayloadTail"]
ATTACH = ["AttachmentPayloadSize", "AttachmentCount", "AttachmentFields"]
EXPECTED = {  # op -> statuses that must each be produced at least once
    "parse": ["OK"] + PARSE,
    "attachments": ["OK"] + ATTACH,
    "window": ["OK", "QueueUscAlignment", "QueueUscRange"],
    "translate": ["OK"] + PARSE + ATTACH + [
        "FlagsUnknownBits", "FlagsUnsupported", "Dimensions", "Layers", "UtileDimensions",
        "Samples", "TilebufferSize", "AddressAlignment", "AddressRange", "ZlsFields",
        "SamplerCount", "SamplerPair", "HelperProgram", "QueueUscAlignment", "QueueUscRange",
        "ProgramOffset"],
    "depth": ["OK", "ZlsFields", "AddressRange"] + PARSE,
    "admit": ["OK", "Reference"],
    "barrier": ["OK", "BarrierFuture"],
    "submit": ["OK", "Prior", "Reference", "Depth(ZlsFields)", "Depth(AddressRange)"] + PARSE +
    ATTACH + [
        "FlagsUnknownBits", "FlagsUnsupported", "TilebufferSize", "AddressAlignment",
        "AddressRange", "ZlsFields", "HelperProgram", "QueueUscAlignment", "QueueUscRange",
        "ProgramOffset"],
}
UNREACHABLE = {
    "HeaderTruncated, CommandType, AttachmentBarrier, HardwareCommandCount":
        "UapiCommandParser only (command headers); this port takes the render payload and the "
        "attachment payloads, so they cannot occur (named in the status enum). Its first-command "
        "barrier rule (BarrierFuture) is the barrier op.",
    "Add3ProofAttachments": "translate_compute_command only.",
    "RenderBuild(..)": "never returned by translate_render_command.",
    "ProgramOffset from base + offset overflow":
        "full_program validates the window first, so base + 2^32 cannot overflow; only the "
        "zero tag produces ProgramOffset (the overflow check is ported anyway).",
    "AddressRange from validate_zls checked_mul/checked_add":
        "with g18_subpage false the largest size is (2^18) * 0x4000 * 2047 + 1 < 2^64.",
    "submit: Dimensions, Layers, UtileDimensions, Samples, SamplerCount, SamplerPair":
        "admit_reference_render refuses these payloads first (ENOTSUPP).",
}

# Each mutant is a plausible porting mistake in agxw_agx3_translate.c; every one
# must change at least one case.
MUTANTS = [
    ("g18_flag_m5_bit21", "(get32(payload, 0) & AGXW_G17_TRANSLATE_RENDER_G18_RESOURCES) != 0u",
     "(get32(payload, 0) & (1u << 21)) != 0u"),
    ("tail_ignored",
     "if (bytes > G18_RENDER_SIZE && !all_zero(payload + G18_RENDER_SIZE, bytes - G18_RENDER_SIZE))",
     "if (0)"),
    ("ts_copies_unchecked", "!all_zero(raw + TIMESTAMP_COPIES, PRIOR_VDM - TIMESTAMP_COPIES) ||",
     "0 ||"),
    ("ts_copies_short", "!all_zero(raw + TIMESTAMP_COPIES, PRIOR_VDM - TIMESTAMP_COPIES) ||",
     "!all_zero(raw + TIMESTAMP_COPIES + 16u, PRIOR_VDM - TIMESTAMP_COPIES - 16u) ||"),
    ("ray_query_unchecked", "!all_zero(raw + RAY_QUERY, RENDER_SIZE - RAY_QUERY) ||", "0 ||"),
    ("g18_suffix_unchecked", "!all_zero(raw + unused_tail, G18_RENDER_SIZE - unused_tail))",
     "0)"),
    ("prior_admitted",
     "    if (command.prior_vdm != 0u || command.prior_cdm != 0u)\n"
     "        return AGXW_G17_TRANSLATE_PRIOR_REFUSED;\n", ""),
    ("prior_cdm_admitted", "if (command.prior_vdm != 0u || command.prior_cdm != 0u)",
     "if (command.prior_vdm != 0u)"),
    ("prior_after_admission",
     "    if (command.prior_vdm != 0u || command.prior_cdm != 0u)\n"
     "        return AGXW_G17_TRANSLATE_PRIOR_REFUSED;\n"
     "    if ((e = agxw_g17_admit_reference_render(&command)) != 0)\n        return e;",
     "    if ((e = agxw_g17_admit_reference_render(&command)) != 0)\n        return e;\n"
     "    if (command.prior_vdm != 0u || command.prior_cdm != 0u)\n"
     "        return AGXW_G17_TRANSLATE_PRIOR_REFUSED;"),
    ("barrier_zero_refused", "vdm_barrier != AGXW_G17_UAPI_BARRIER_NONE && vdm_barrier > 0u",
     "vdm_barrier != AGXW_G17_UAPI_BARRIER_NONE"),
    ("barrier_one_admitted", "cdm_barrier != AGXW_G17_UAPI_BARRIER_NONE && cdm_barrier > 0u",
     "cdm_barrier != AGXW_G17_UAPI_BARRIER_NONE && cdm_barrier > 1u"),
    ("barrier_cdm_unchecked",
     " ||\n        (cdm_barrier != AGXW_G17_UAPI_BARRIER_NONE && cdm_barrier > 0u))", ")"),
    ("barrier_fffe_none", "(vdm_barrier != AGXW_G17_UAPI_BARRIER_NONE && vdm_barrier > 0u)",
     "(vdm_barrier < 0xfffeu && vdm_barrier > 0u)"),
    ("g18_short_accepted", "has_resources && bytes < G18_RENDER_SIZE",
     "has_resources && bytes < RENDER_SIZE"),
    ("high_words_uncrossed", "program(raw, 0xa8, 0xf8, &out->background);\n    program(raw, 0xb0, 0xf0,",
     "program(raw, 0xa8, 0xf0, &out->background);\n    program(raw, 0xb0, 0xf8,"),
    ("prior_at_m5_offset", "out->prior_vdm = get64(raw, PRIOR_VDM);",
     "out->prior_vdm = get64(raw, 0x100);"),
    ("prior_cdm_at_m5_offset", "out->prior_cdm = get64(raw, PRIOR_CDM);",
     "out->prior_cdm = get64(raw, 0x108);"),
    ("probe_flag_accepted", "if ((c->flags & ~RENDER_FLAGS) != 0u)",
     "if ((c->flags & ~(RENDER_FLAGS | (1u << 31))) != 0u)"),
    ("flag_check_order",
     "    if ((c->flags & ~RENDER_FLAGS) != 0u)\n        return AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS;\n"
     "    if ((c->flags & (RENDER_VERTEX_SCRATCH | RENDER_NO_VERTEX_CLUSTERING)) != 0u)\n"
     "        return AGXW_G17_TRANSLATE_FLAGS_UNSUPPORTED;",
     "    if ((c->flags & (RENDER_VERTEX_SCRATCH | RENDER_NO_VERTEX_CLUSTERING)) != 0u)\n"
     "        return AGXW_G17_TRANSLATE_FLAGS_UNSUPPORTED;\n"
     "    if ((c->flags & ~RENDER_FLAGS) != 0u)\n        return AGXW_G17_TRANSLATE_FLAGS_UNKNOWN_BITS;"),
    ("rsrc_mask_ignored",
     "resource_spec_mask = (c->flags & RENDER_RSRC_SPEC_HI) != 0u ? UINT64_MAX : UINT64_C(0xffffffff);",
     "resource_spec_mask = UINT64_MAX;"),
    ("layers_limit", "c->layers > 2048u", "c->layers > 2047u"),
    ("utile_16x32_accepted", "(c->utile_width == 16u && c->utile_height == 16u)))",
     "(c->utile_width == 16u && (c->utile_height == 16u || c->utile_height == 32u))))"),
    ("tilebuffer_ge", "utile_bytes > AGXW_G17_TRANSLATE_TILE_CAPACITY",
     "utile_bytes >= AGXW_G17_TRANSLATE_TILE_CAPACITY"),
    ("blocks_floor", "blocks_per_utile = div_ceil(utile_bytes, 2048u);",
     "blocks_per_utile = utile_bytes / 2048u;"),
    ("vdm_align8", "(c->vdm_base & 3u) != 0u", "(c->vdm_base & 7u) != 0u"),
    ("oq_read_access", "c->occlusion_query_base, 8u, AGXW_G17_GPU_WRITE",
     "c->occlusion_query_base, 8u, AGXW_G17_GPU_READ"),
    ("zls_stride_bits", "(value->stride & 0x3fffu) != 1u", "(value->stride & 0x3ffu) != 1u"),
    ("zls_layer_stride", "(((uint64_t)value->stride >> 14) + 1u) * PAGE_SIZE",
     "((uint64_t)value->stride >> 14) * PAGE_SIZE"),
    ("stencil_before_depth",
     "if ((e = validate_zls(space, &c->depth, c->layers)) != 0 ||\n        (e = validate_zls(space, &c->stencil, c->layers)) != 0)",
     "if ((e = validate_zls(space, &c->stencil, c->layers)) != 0 ||\n        (e = validate_zls(space, &c->depth, c->layers)) != 0)"),
    ("sampler_check_order",
     "    if (count > MAX_SAMPLERS)\n        return AGXW_G17_TRANSLATE_SAMPLER_COUNT;\n"
     "    if ((heap == 0u) != (count == 0u))\n        return AGXW_G17_TRANSLATE_SAMPLER_PAIR;",
     "    if ((heap == 0u) != (count == 0u))\n        return AGXW_G17_TRANSLATE_SAMPLER_PAIR;\n"
     "    if (count > MAX_SAMPLERS)\n        return AGXW_G17_TRANSLATE_SAMPLER_COUNT;"),
    ("sampler_bytes", "(uint64_t)count * SAMPLER_SIZE", "(uint64_t)count * 4u"),
    ("helper_config_ignored", "h->binary == 0u && h->config == 0u && h->data == 0u",
     "h->binary == 0u && h->data == 0u"),
    ("tag_mask_3", "tagged_offset & ~UINT32_C(7)", "tagged_offset & ~UINT32_C(3)"),
    ("window_start_inclusive", "space->usc_base < space->user_start ||",
     "space->usc_base + 1u < space->user_start ||"),
    ("fragment_attachments_skipped", "(e = validate_attachments(space, fragment_attachments)) != 0)",
     "(e = validate_attachments(space, NULL)) != 0)"),
    ("covers_before_size_check",
     "    if (size == 0u || end <= address || space->covers == NULL ||\n"
     "        !space->covers(space->context, address, size, access))",
     "    if (space->covers == NULL || !space->covers(space->context, address, size, access) ||\n"
     "        size == 0u || end <= address)"),
    ("partial_depth_bits", "(UINT64_C(1) << 15) | (UINT64_C(1) << 19)", "(UINT64_C(1) << 15)"),
    ("eot_prefix", "p->store_pipeline_bind = c->end_of_tile.resource_spec & resource_spec_mask;",
     "p->store_pipeline_bind = prefix | (c->end_of_tile.resource_spec & resource_spec_mask);"),
    ("stencil_clear_masked", "p->stencil_clear_value = c->stencil_clear;",
     "p->stencil_clear_value = c->stencil_clear & 0xffu;"),
    ("tile_config_layers", "if (c->layers > 1u)\n        tile_config |= 1u;",
     "if (c->layers > 2u)\n        tile_config |= 1u;"),
    ("depth_z16_test", "z16 = (command->zls_control & (UINT64_C(3) << 25)) == (UINT64_C(2) << 25);",
     "z16 = (command->zls_control & (UINT64_C(2) << 25)) != 0u;"),
    ("depth_tile_z16", "tile_width = 128u;\n            tile_height = 64u;",
     "tile_width = 64u;\n            tile_height = 64u;"),
    ("depth_nan_ge", "> 0x7f800000u", ">= 0x7f800000u"),
    ("admit_4x_utile", "command->utile_width == 32u && command->utile_height == 16u &&",
     "command->utile_width == 32u && command->utile_height == 32u &&"),
    ("admit_timestamp_word", "f->end.handle != 0u || f->end.offset != 0u", "f->end.handle != 0u"),
    ("msaa_tib_shift", "p->tib_blocks = (uint64_t)command.samples << 16;",
     "p->tib_blocks = (uint64_t)command.samples << 15;"),
    ("msaa_flag_bit", "controls.fragment.resource_flags |= UINT64_C(1) << 32;",
     "controls.fragment.resource_flags |= UINT64_C(1) << 31;"),
    ("aux_fb_z16_ignored", "p->aux_fb_flags = z16 ? UINT64_C(0x14c000) : UINT64_C(0x10c000);",
     "p->aux_fb_flags = UINT64_C(0x10c000);"),
    ("depth_stride_kept", "    p->depth_stride = 0;\n    p->depth_aux_stride = 0;",
     "    p->depth_aux_stride = 0;"),
    ("stage_order",
     "    if ((e = agxw_g17_admit_reference_render(&command)) != 0)\n        return e;\n"
     "    if ((e = agxw_g17_validate_m5_reference_depth(&command, space)) != 0)\n"
     "        return AGXW_G17_TRANSLATE_DEPTH_REFUSED | e;",
     "    if ((e = agxw_g17_validate_m5_reference_depth(&command, space)) != 0)\n"
     "        return AGXW_G17_TRANSLATE_DEPTH_REFUSED | e;\n"
     "    if ((e = agxw_g17_admit_reference_render(&command)) != 0)\n        return e;"),
    ("refusal_writes_output",
     "    if (payload == NULL && bytes != 0u)\n        return AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED;",
     "    memset(out, 0, sizeof(*out));\n    if (payload == NULL && bytes != 0u)\n"
     "        return AGXW_G17_TRANSLATE_PAYLOAD_TRUNCATED;"),
    ("attachment_check_order",
     "    if (bytes % AGXW_G17_UAPI_ATTACHMENT_SIZE != 0u)\n        return AGXW_G17_TRANSLATE_ATTACHMENT_PAYLOAD_SIZE;\n"
     "    count = bytes / AGXW_G17_UAPI_ATTACHMENT_SIZE;\n    if (count > AGXW_G17_UAPI_MAX_ATTACHMENTS)\n"
     "        return AGXW_G17_TRANSLATE_ATTACHMENT_COUNT;",
     "    count = bytes / AGXW_G17_UAPI_ATTACHMENT_SIZE;\n    if (count > AGXW_G17_UAPI_MAX_ATTACHMENTS)\n"
     "        return AGXW_G17_TRANSLATE_ATTACHMENT_COUNT;\n"
     "    if (bytes % AGXW_G17_UAPI_ATTACHMENT_SIZE != 0u)\n        return AGXW_G17_TRANSLATE_ATTACHMENT_PAYLOAD_SIZE;"),
]

JOB_REQUIRED = ["translate", "triangle_command", "triangle_parameters"]


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def load_results(path):
    out = collections.OrderedDict()
    for line in Path(path).read_text().splitlines():
        cid, status, payload = line.split(" ")
        assert cid not in out, f"duplicate result {cid}"
        out[cid] = (status, payload)
    return out


def excerpts(reference_text, sources):
    """Every BEGIN/END EXCERPT block of reference.rs must equal the named pinned
    lines (leading/trailing whitespace ignored, so only indentation may differ)."""
    checked, failed = [], []
    blocks = re.findall(r"// BEGIN EXCERPT (\S+) (\d+)-(\d+)\n(.*?)\n\s*// END EXCERPT",
                        reference_text, re.S)
    for name, first, last, body in blocks:
        want = sources[name].decode().splitlines()[int(first) - 1:int(last)]
        got = body.splitlines()
        ok = [line.strip() for line in got] == [line.strip() for line in want]
        checked.append({"file": name, "lines": f"{first}-{last}", "equal": ok})
        if not ok:
            failed.append(f"{name}:{first}-{last}")
    return checked, failed


def block(text, start):
    """The text from `start` to its matching closing brace (and `;` if any)."""
    at = text.index(start)
    depth, i = 0, text.index("{", at)
    while True:
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                end = i + 1
                if text[end:end + 1] == ";":
                    end += 1
                return text[at:end]
        i += 1


def extract_job(text):
    """#defines, triangle_command, translate() and every static function or
    static const object it reaches (fail() and covers() are stubbed)."""
    lines, defines, pending = text.splitlines(), [], ""
    for line in lines:
        if pending or line.startswith("#define "):
            pending += line + "\n"
            if not line.endswith("\\"):
                defines.append(pending)
                pending = ""
    items = {}
    for m in re.finditer(r"^static [^;={]*?\b(\w+)\s*\([^;{]*\)\s*\{", text, re.M):
        items[m.group(1)] = (m.start(), block(text[m.start():], text[m.start():m.end()]))
    for m in re.finditer(r"^static const [^;=(]*?\b(\w+)\s*(\[[^\]]*\])*\s*=", text, re.M):
        start = m.start()
        rest = text[start:]
        brace, semi = rest.find("{"), rest.find(";")
        body = block(rest, rest[:m.end() - start]) if 0 <= brace < semi else rest[:semi + 1]
        items[m.group(1)] = (start, body)
    stubbed = {"fail", "covers"}
    keep, todo = set(), ["translate", "triangle_command"]
    while todo:
        name = todo.pop()
        if name in keep or name in stubbed or name not in items:
            continue
        keep.add(name)
        todo += [n for n in items if re.search(r"\b%s\b" % re.escape(n), items[name][1])]
    missing = [n for n in JOB_REQUIRED if n not in keep]
    assert not missing, f"agxw_agx3_job.c: {missing} not found"
    parts = ["/* Generated by run.py from agxw_agx3_job.c; do not edit. */"] + defines
    parts += [items[n][1] for n in sorted(keep, key=lambda n: items[n][0])]
    return "\n".join(parts) + "\n", sorted(keep)


def parse_kv_lines(path):
    out = {}
    for line in Path(path).read_text().splitlines():
        key, value = line.split(" ", 1)
        out[key] = value
    return out


def unhex(s):
    return b"" if s == "-" else bytes.fromhex(s)


def uapi_command(m5_text, g18_text):
    """m5/command.rs with its render constants and UapiRenderCommand::parse
    replaced by the verbatim g18/uapi/command.rs ones (UAPI_PATCH)."""
    lines, g18 = m5_text.splitlines(), g18_text.splitlines()
    for number, anchor in UAPI_PATCH_ANCHORS.items():
        assert lines[number - 1] == anchor, f"m5/command.rs:{number} is not {anchor!r}"
    for (first, last), source in sorted(UAPI_PATCH, reverse=True):
        lines[first - 1:last] = g18[source[0] - 1:source[1]] if source else []
    return "\n".join(lines) + "\n"


def payload_classes(line):
    """The DIVERGENCE classes of a case's render payload (empty: none)."""
    raw = b""
    for kv in line.split(" ")[2:]:
        key, value = kv.split("=", 1)
        if key == "payload":
            raw = unhex(value)
    out = set()
    if any(raw[0x100:0x110]):
        out.add("ts_copy_words_0_1")
    if any(raw[0x140:0x150]):
        out.add("prior_ordinals")
    if len(raw) >= 4:
        flags = int.from_bytes(raw[:4], "little")
        if flags & (1 << 21):
            out.add("flag_bit21")
        if flags & (1 << 25):
            out.add("flag_bit25")
    return out, len(raw) if raw else None


def next_output():
    build = ROOT / "build"
    n = 1
    while (build / f"g17-translate-e2e-{n:02d}").exists():
        n += 1
    return build / f"g17-translate-e2e-{n:02d}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, help="default: build/g17-translate-e2e-NN (next free)")
    parser.add_argument("--linux", type=Path, default=Path(DEFAULT_LINUX),
                        help="any git clone containing commit " + REVISION)
    # dd968aa is the last agxw_agx3_job.c with its own triangle-subset translate()
    # (the one boots 71/72 ran); later revisions call this translator instead.
    parser.add_argument("--job-rev", default="dd968aa",
                        help="read agxw_agx3_job.c from this git revision (default dd968aa: the last "
                             "revision with its own triangle translate(); '' = the working tree)")
    parser.add_argument("--no-mutants", action="store_true", help="skip mutation testing")
    args = parser.parse_args()
    out = (args.output or next_output()).resolve()
    out.mkdir(parents=True, exist_ok=False)
    cc = os.environ.get("CC", "clang")
    rustc = os.environ.get("RUSTC", "rustc")
    harness = [HERE / n for n in ("FAILURE-MODEL.md", "README.md", "run.py", "cases.py",
                                  "reference.rs", "replay.c")]
    report = {
        "result": "incomplete",
        "scope": "offline byte equality of the C G17 render-command translator with the "
                 "unchanged public Linux Rust; not hardware qualification",
        "linux_reference": {"repository": str(args.linux), "revision": REVISION, "files": {}},
        "sources": {str(p.relative_to(ROOT)): sha(p) for p in
                    harness + [TRANSLATOR, RENDER, STAGE1_PINS, ENCODERS_CASES] + HEADERS
                    if p.is_file()},
        "commands": [], "failures": [],
    }

    def run(command, log, timeout=900, check=True, cwd=ROOT):
        command = [str(c) for c in command]
        report["commands"].append(command)
        with (out / log).open("wb") as handle:
            rc = subprocess.run(command, cwd=cwd, stdout=handle, stderr=subprocess.STDOUT,
                                timeout=timeout).returncode
        if check and rc != 0:
            raise RuntimeError(f"{command[0]} failed ({rc}); see {log}")
        return rc

    def capture(command):
        return subprocess.run([str(c) for c in command], capture_output=True, text=True,
                              check=True).stdout.strip()

    try:
        failures = report["failures"]
        # 1. Reference sources, byte-exact at the pinned commit.
        ref = out / "reference"
        (ref / "m5").mkdir(parents=True)
        commit = capture(["git", "-C", args.linux, "rev-parse", "--verify", REVISION + "^{commit}"])
        assert commit == REVISION, "pinned commit not found"
        sources = {}
        for name, expected in REFERENCE_SHA.items():
            data = subprocess.run(["git", "-C", str(args.linux), "show", f"{REVISION}:{M5}/{name}"],
                                  capture_output=True, check=True).stdout
            actual = hashlib.sha256(data).hexdigest()
            report["linux_reference"]["files"][name] = {"sha256": actual, "pinned": expected,
                                                        "use": "compiled unchanged" if name in COMPILED
                                                        else "verbatim excerpts"}
            assert actual == expected, f"{name}: SHA-256 {actual} != pinned {expected}"
            sources[name] = data
            if name in COMPILED:
                (ref / "m5" / name).write_bytes(data)
        shutil.copyfile(HERE / "reference.rs", ref / "reference.rs")
        # The asahi_drm.h-layout reference: same files, patched command.rs.
        g18_data = subprocess.run(["git", "-C", str(args.linux), "show", f"{REVISION}:{G18_UAPI}"],
                                  capture_output=True, check=True).stdout
        g18_sha = hashlib.sha256(g18_data).hexdigest()
        report["linux_reference"]["files"][G18_UAPI] = {
            "sha256": g18_sha, "pinned": G18_UAPI_SHA,
            "use": "lines %s replace m5/command.rs lines %s in the uapi build" % (
                [s for _, s in UAPI_PATCH if s], [m for m, _ in UAPI_PATCH])}
        assert g18_sha == G18_UAPI_SHA, f"{G18_UAPI}: SHA-256 {g18_sha} != pinned"
        ref_uapi = out / "reference-uapi"
        (ref_uapi / "m5").mkdir(parents=True)
        for name in COMPILED:
            (ref_uapi / "m5" / name).write_bytes(sources[name])
        patched = uapi_command(sources["command.rs"].decode(), g18_data.decode())
        (ref_uapi / "m5" / "command.rs").write_text(patched)
        shutil.copyfile(HERE / "reference.rs", ref_uapi / "reference.rs")
        report["linux_reference"]["uapi_command_rs_sha256"] = hashlib.sha256(
            patched.encode()).hexdigest()
        checked, failed = excerpts((HERE / "reference.rs").read_text(), sources)
        report["excerpts"] = checked
        failures += [{"reason": f"reference.rs excerpt differs from pinned {f}"} for f in failed]
        if len(checked) < 9:
            failures.append({"reason": f"only {len(checked)} excerpts found"})
        report["toolchain"] = {"rustc": capture([rustc, "-vV"]),
                               "clang": capture([cc, "--version"]).splitlines()[0],
                               "python": sys.version.split()[0], "host": platform.platform()}

        # 2. Builds: both Rust references with and without overflow checks; C
        # sanitized and strict.
        for mode, checks in (("checked", "on"), ("wrapping", "off")):
            run([rustc, "--edition=2021", "-O", "-C", f"overflow-checks={checks}",
                 "--cfg", "uapi_layout", ref_uapi / "reference.rs", "-o",
                 out / f"reference-{mode}"], f"rust-{mode}-build.log")
            run([rustc, "--edition=2021", "-O", "-C", f"overflow-checks={checks}",
                 ref / "reference.rs", "-o", out / f"linux-{mode}"], f"linux-{mode}-build.log")
        run([cc] + SANITIZED + INCLUDES + [HERE / "replay.c", TRANSLATOR, RENDER, "-o", out / "replay"],
            "c-build.log")
        obj = out / "agxw_agx3_translate.o"
        run([cc] + STRICT + INCLUDES + ["-c", TRANSLATOR, "-o", obj], "strict-translate.log")
        names = capture(["nm", "-u", obj]).split()
        if platform.system() == "Darwin":
            names = [n[1:] if n.startswith("_") else n for n in names]
        extra = set(names) - ALLOWED_IMPORTS
        if extra:
            failures.append({"reason": f"translator imports {sorted(extra)}"})
        shim = out / "msvc-shim"
        shim.mkdir()
        (shim / "string.h").write_text("#pragma once\n#include <stddef.h>\n"
                                       "void *memset(void *, int, size_t);\n"
                                       "void *memcpy(void *, const void *, size_t);\n"
                                       "void *memmove(void *, const void *, size_t);\n")
        for target in ("aarch64-pc-windows-msvc", "x86_64-pc-windows-msvc"):
            run([cc, "--driver-mode=cl", f"--target={target}", "/std:c11", "/W4", "/WX", "/Zs",
                 "/X", "-imsvc", shim, "/I", CORE, "/I", KMD, "--", TRANSLATOR],
                f"clang-cl-{target}.log")
        run([cc, "--target=aarch64-pc-windows-msvc", "-std=c11", "-ffreestanding", "-O2",
             "-fstack-usage", "-isystem", shim] + INCLUDES +
            ["-c", TRANSLATOR, "-o", out / "agxw_agx3_translate.obj"], "stack-translate.log", cwd=out)
        frames = {}
        for line in (out / "agxw_g17_translate.su").read_text().splitlines():
            where, size, kind = line.split("\t")
            frames[where.rsplit(":", 1)[-1]] = {"bytes": int(size), "kind": kind}
        worst = max(v["bytes"] for v in frames.values())
        if worst >= FRAME_LIMIT or any(v["kind"] != "static" for v in frames.values()):
            failures.append({"reason": f"stack frame {worst} >= {FRAME_LIMIT} or dynamic"})
        report["build"] = {"sanitized_flags": SANITIZED, "strict_flags": STRICT,
                           "translator_imports": sorted(set(names)),
                           "clang_cl": ["/std:c11", "/W4", "/WX", "/Zs"],
                           "aarch64_windows_frames": dict(sorted(frames.items(),
                                                                 key=lambda kv: -kv[1]["bytes"])),
                           "frame_limit": FRAME_LIMIT}

        # 3. agxw_agx3_job.c translate(): the triangle the new translator must reproduce.
        if args.job_rev:
            job_text = capture(["git", "-C", ROOT, "show",
                                f"{args.job_rev}:{JOB_C.relative_to(ROOT)}"]) + "\n"
        else:
            job_text = JOB_C.read_text()
        job_inc, job_items = extract_job(job_text)
        (out / "job_triangle.inc").write_text(job_inc)
        run([cc] + SANITIZED + INCLUDES + ["-I", UAT, "-I", out, "-DAGXW_TRANSLATE_JOB",
                                           HERE / "replay.c", CORE / "agxw_agx3_render.c",
                                           TRANSLATOR, "-o", out / "job-shim"], "job-shim-build.log")
        run([out / "job-shim", out / "job-triangle.txt"], "job-shim.log")
        job = parse_kv_lines(out / "job-triangle.txt")
        report["job_translate"] = {
            "source": f"git {args.job_rev}" if args.job_rev else str(JOB_C.relative_to(ROOT)),
            "sha256": hashlib.sha256(job_text.encode()).hexdigest(),
            "status": int(job["status"]),
            "extracted": job_items,
            "delegates_to_new_translator": "agxw_g17_translate_render" in job_inc,
        }
        if int(job["status"]) != 0:
            failures.append({"reason": f"job.c translate() refused the triangle ({job['status']})"})
        triangle = {"command": unhex(job["command"]), "profile": unhex(job["profile"]),
                    "controls": unhex(job["controls"])}

        # 4. The Rust triangle_parameters() must be job.c's triangle_parameters().
        run([out / "reference-checked", "--triangle-profile", out / "rust-triangle.txt"],
            "rust-triangle.log")
        rust_tri = parse_kv_lines(out / "rust-triangle.txt")
        profile_equal = rust_tri["profile"] == job["profile"] and \
            rust_tri["controls"] == job["controls"]
        report["job_translate"]["triangle_parameters_equal_rust"] = profile_equal
        if not profile_equal:
            failures.append({"reason": "job.c triangle_parameters() differs from Rust"})

        # 5. One case file for every engine.
        spec = importlib.util.spec_from_file_location("g17_translate_cases", HERE / "cases.py")
        cases = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cases)
        generated = cases.generate(triangle)
        case_file = out / "cases.txt"
        case_file.write_text(generated.text())
        meta = generated.meta

        # 6. Engines.
        engines = {"rust_checked": out / "reference-checked",
                   "rust_wrapping": out / "reference-wrapping",
                   "linux_checked": out / "linux-checked",
                   "linux_wrapping": out / "linux-wrapping", "c": out / "replay"}
        results = {}
        for name, binary in engines.items():
            run([binary, case_file, out / f"results-{name}.txt"], f"{name}.log")
            results[name] = load_results(out / f"results-{name}.txt")
            assert list(results[name]) == list(meta), f"{name}: case set or order differs"
        expected, checked_build, actual = (results["rust_wrapping"], results["rust_checked"],
                                           results["c"])
        linux, linux_checked = results["linux_wrapping"], results["linux_checked"]
        case_lines = {line.split(" ", 1)[0]: line for line in generated.text().splitlines()}

        # 7. Comparison.
        per_case, statuses = {}, collections.defaultdict(collections.Counter)
        compared_bytes = 0
        for cid, info in meta.items():
            want, got, strict = expected[cid], actual[cid], checked_build[cid]
            statuses[info["op"]][got[0][4:] if got[0].startswith("ERR:") else got[0]] += 1
            if got != want:
                offset = next((i // 2 for i in range(0, min(len(got[1]), len(want[1])), 2)
                               if got[1][i:i + 2] != want[1][i:i + 2]), None)
                failures.append({"case": cid, "op": info["op"], "rust": want[0], "c": got[0],
                                 "first_byte": offset})
            if strict != want:
                failures.append({"case": cid, "reason": "checked and wrapping Rust differ"})
            if linux_checked[cid] != linux[cid]:
                failures.append({"case": cid, "reason": "checked and wrapping linux Rust differ"})
            for s in (want[0], got[0]):
                if s.split(":")[0] in ("BADCASE", "PANIC", "CVIOLATION", "INCONSISTENT") or \
                   s.startswith(("BADCASE", "PANIC", "CVIOLATION", "INCONSISTENT")):
                    failures.append({"case": cid, "reason": f"invalid status {s}"})
            if "expect" in info and want[0] != info["expect"]:
                failures.append({"case": cid, "reason": f"expected {info['expect']}, Rust {want[0]}"})
            payload = unhex(got[1])
            compared_bytes += len(payload)
            per_case[cid] = {"op": info["op"], "class": info["class"], "status": got[0],
                             "bytes": len(payload), "sha256": hashlib.sha256(payload).hexdigest()}
        # 7b. The asahi_drm.h reference against unchanged m5: every difference
        # in a documented class; the submit op never admits what m5 refuses
        # and refuses what m5 admits only for nonzero ts-copy words 0-1.
        divergence = {"equal": 0, "differing": 0, "by_class": collections.Counter(),
                      "by_op": collections.Counter(), "submit_linux_ok_kmd_refused": 0,
                      "submit_kmd_ok_linux_refused": 0, "by_length": {}}
        for cid, info in meta.items():
            classes, length = payload_classes(case_lines[cid])
            ours, theirs = expected[cid], linux[cid]
            if length in (MESA_LENGTH, PRIOR_LENGTH, TRIANGLE_LENGTH):
                row = divergence["by_length"].setdefault(length, collections.Counter())
                row["cases"] += 1
                row["equal_to_linux" if ours == theirs else "differs_from_linux"] += 1
                row["kmd_ok" if ours[0] == "OK" else "kmd_refused"] += 1
            if ours == theirs:
                divergence["equal"] += 1
                continue
            divergence["differing"] += 1
            divergence["by_op"][info["op"]] += 1
            for name in sorted(classes) or ["none"]:
                divergence["by_class"][name] += 1
            if not classes:
                failures.append({"case": cid, "op": info["op"], "linux": theirs[0],
                                 "kmd": ours[0], "reason": "undocumented divergence from m5"})
            if info["op"] == "submit" and ours[0] == "OK" and theirs[0] != "OK":
                divergence["submit_kmd_ok_linux_refused"] += 1
                failures.append({"case": cid, "reason": f"KMD admits what m5 refuses ({theirs[0]})"})
            if info["op"] == "submit" and theirs[0] == "OK" and ours[0] != "OK":
                divergence["submit_linux_ok_kmd_refused"] += 1
                if "ts_copy_words_0_1" not in classes:
                    failures.append({"case": cid, "reason": "KMD refuses an m5 admission outside "
                                                            "the ts-copy class"})
        if len(meta) < MIN_CASES:
            failures.append({"reason": f"only {len(meta)} cases (minimum {MIN_CASES})"})
        random_ok = collections.Counter(m["op"] for c, m in meta.items()
                                        if m["class"] == "random" and expected[c][0] == "OK")
        for op, minimum in MIN_RANDOM.items():
            if random_ok[op] < minimum:
                failures.append({"reason": f"{op}: only {random_ok[op]} accepted random cases"})
        missing = [f"{op}:{s}" for op, wanted in EXPECTED.items() for s in wanted
                   if statuses[op][s] == 0]
        failures += [{"reason": f"refusal path never exercised: {m}"} for m in missing]

        # 8. The triangle through the new translator equals job.c translate().
        sizes = {"parameters": cases.PARAMS_BYTES, "controls": cases.CONTROLS_BYTES}
        tri_out = unhex(actual["triangle.submit"][1])
        p_end = sizes["parameters"]
        c_end = p_end + sizes["controls"]
        new = {"parameters": tri_out[:p_end], "out_controls": tri_out[p_end:c_end],
               "count": tri_out[c_end:c_end + 4], "usc": tri_out[c_end + 4:c_end + 20]}
        triangle_check = {}
        for key in ("parameters", "out_controls", "usc"):
            equal = new[key] == unhex(job[key])
            triangle_check[key] = {"equal": equal, "sha256": hashlib.sha256(new[key]).hexdigest()}
            if not equal:
                failures.append({"reason": f"triangle {key} differs from job.c translate()"})
        report["job_translate"]["comparison"] = triangle_check
        artifacts = out / "triangle"
        artifacts.mkdir()
        manifest = {}
        for key in ("parameters", "out_controls", "usc"):
            path = artifacts / f"{key}.bin"
            path.write_bytes(new[key])
            manifest[path.name] = {"bytes": len(new[key]),
                                   "sha256": hashlib.sha256(new[key]).hexdigest()}
        (artifacts / "command.bin").write_bytes(triangle["command"])
        manifest["command.bin"] = {"bytes": len(triangle["command"]),
                                   "sha256": hashlib.sha256(triangle["command"]).hexdigest()}
        report["triangle"] = {"directory": str(artifacts), "files": manifest}

        # 8b. Stage 1: the job E2E's payloads, and Honeykrisp's cube, from payload
        # to TA and fragment bytes (C == Rust is checked above for every case).
        stage1_dir = out / "stage1"
        stage1_dir.mkdir()
        pins = json.loads(STAGE1_PINS.read_text())["descriptors"]
        stage1 = {"cases": {}, "pinned": len(pins)}
        names = [name for name, _ in cases.PARAMS]
        tib_at = sum(cases.width_of(w) for _, w in cases.PARAMS[:names.index("tib_blocks")])
        for cid, info in meta.items():
            if not cid.startswith("stage1."):
                continue
            status, blob = expected[cid][0], unhex(expected[cid][1])
            row = {"op": info["op"], "status": status, "c_equals_rust": actual[cid] == expected[cid],
                   "c_equals_linux_m5": linux[cid] == expected[cid]}
            if info["op"] == "submit" and status == "OK":
                row["tib_blocks"] = int.from_bytes(blob[tib_at:tib_at + 8], "little")
            if info["op"] == "job" and status == "OK":
                fragment = blob[0x9C0:]
                at = next((0xA0 + 12 * i + 4 for i in range(90)
                           if int.from_bytes(fragment[0xA0 + 12 * i:0xA4 + 12 * i], "little") == 0x10051),
                          None)
                row.update(sha256=hashlib.sha256(blob).hexdigest(), bytes=len(blob),
                           register_10051=int.from_bytes(fragment[at:at + 8], "little") if at else None,
                           fragment_1f38=int.from_bytes(fragment[0x1F38:0x1F40], "little"),
                           fragment_1fac=int.from_bytes(fragment[0x1FAC:0x1FB4], "little"))
                (stage1_dir / f"{cid}.bin").write_bytes(blob)
                key = cid[len("stage1.job."):] if cid.startswith("stage1.job.") else None
                if key is not None:
                    row["pinned"] = pins.get(key)
                    row["equal_to_pin"] = pins.get(key) == row["sha256"]
                    if not row["equal_to_pin"]:
                        failures.append({"case": cid, "reason": "stage1: Rust bytes differ from "
                                                                f"{STAGE1_PINS.name}"})
            if status != "OK":
                failures.append({"case": cid, "reason": f"stage1: {status}"})
            stage1["cases"][cid] = row
        want_tib = {f"stage1.triangle.ss{ss}.submit": tib
                    for ss, tib in cases.STAGE1_SAMPLE_SIZES.items()}
        want_tib.update({f"stage1.hkcube.ss{ss}.submit": ss // 2 for ss in (8, 16, 32)})
        for cid, tib in want_tib.items():
            if stage1["cases"].get(cid, {}).get("tib_blocks") != tib:
                failures.append({"case": cid, "reason": f"stage1: tib_blocks is not {tib}"})
        for cid, row in stage1["cases"].items():
            if row["op"] == "job" and row["status"] == "OK":
                tib = 4 if ".cube." in cid else 0 if ".triangle." in cid else int(cid.split(".ss")[1].split(".")[0]) // 2
                if (row["register_10051"], row["fragment_1f38"], row["fragment_1fac"]) != (tib, tib, (8 << 32) | 0x300):
                    failures.append({"case": cid, "reason": f"stage1: tib sites are not {tib}, {tib}, 0x800000300"})
        if sum(1 for r in stage1["cases"].values() if r.get("equal_to_pin")) != len(pins):
            failures.append({"reason": "stage1: not every pinned (shape, generation) was produced"})
        report["stage1"] = stage1

        # 9. Mutation testing: every plausible porting mistake must be caught.
        mutants = []
        if not args.no_mutants:
            text = TRANSLATOR.read_text()
            for name, old, new_text in MUTANTS:
                work = out / "mutants" / name
                work.mkdir(parents=True)
                for p in [TRANSLATOR] + HEADERS:
                    shutil.copyfile(p, work / p.name)
                if text.count(old) != 1:
                    failures.append({"reason": f"mutant {name}: anchor not unique"})
                    continue
                (work / TRANSLATOR.name).write_text(text.replace(old, new_text))
                built = run([cc, "-std=c11", "-O1", "-w", "-I", work, "-I", KMD, HERE / "replay.c",
                             work / TRANSLATOR.name, RENDER, "-o", work / "replay"],
                            f"mutant-{name}-build.log", check=False) == 0
                rc = run([work / "replay", case_file, work / "results.txt"],
                         f"mutant-{name}.log", check=False) if built else None
                differing = []
                if rc == 0:
                    try:
                        mutated = load_results(work / "results.txt")
                        differing = [c for c in meta if mutated.get(c) != expected[c]]
                    except (ValueError, AssertionError):
                        differing = ["<malformed results>"]
                killed = built and (rc != 0 or bool(differing))
                mutants.append({"name": name, "built": built, "exit": rc,
                                "differing_cases": len(differing),
                                "first": differing[0] if differing else None, "killed": killed})
                if not built:
                    failures.append({"reason": f"mutant did not build: {name}"})
                elif not killed:
                    failures.append({"reason": f"mutant survived: {name}"})
                (work / "results.txt").unlink(missing_ok=True)
                (work / "replay").unlink(missing_ok=True)

        # 10. Receipt.
        compressed = {}
        for name in list(engines) + ["cases"]:
            path = out / ("cases.txt" if name == "cases" else f"results-{name}.txt")
            compressed[name] = {"sha256": sha(path)}
            with path.open("rb") as src, gzip.open(str(path) + ".gz", "wb") as dst:
                shutil.copyfileobj(src, dst)
            path.unlink()
        report.update({
            "minimums": {"cases": MIN_CASES, "accepted_random": MIN_RANDOM,
                         "frame_bytes_below": FRAME_LIMIT},
            "checks": {"cases": len(meta), "engines": len(engines),
                       "case_comparisons": len(meta) * (len(engines) - 1),
                       "compared_output_bytes": compared_bytes,
                       "expected_status_cases": sum(1 for m in meta.values() if "expect" in m),
                       "statuses_required": sum(len(v) for v in EXPECTED.values()),
                       "excerpts": len(checked), "mutants": len(mutants),
                       "triangle_fields": 3},
            "cases": {"total": len(meta), "seed": hex(cases.SEED),
                      "by_class": dict(collections.Counter(m["class"] for m in meta.values())),
                      "by_op": dict(collections.Counter(m["op"] for m in meta.values())),
                      "accepted_random_by_op": dict(random_ok),
                      "statuses": {op: dict(c) for op, c in sorted(statuses.items())}},
            "files": compressed,
            "coverage": {"required": sum(len(v) for v in EXPECTED.values()), "missing": missing,
                         "unreachable": UNREACHABLE},
            "uapi_vs_linux_m5": {
                "classes": DIVERGENCE, "equal": divergence["equal"],
                "differing": divergence["differing"],
                "by_class": dict(divergence["by_class"]), "by_op": dict(divergence["by_op"]),
                "submit_linux_ok_kmd_refused": divergence["submit_linux_ok_kmd_refused"],
                "submit_kmd_ok_linux_refused": divergence["submit_kmd_ok_linux_refused"],
                "by_payload_length": {str(k): dict(v) for k, v in
                                      sorted(divergence["by_length"].items())}},
            "mutants": {"total": len(mutants), "killed": sum(m["killed"] for m in mutants),
                        "detail": mutants},
            "per_case": per_case,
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
        summary = {"result": report["result"], "cases": report.get("cases", {}).get("total"),
                   "failures": len(report["failures"]),
                   "uapi_vs_linux_m5": {k: report.get("uapi_vs_linux_m5", {}).get(k) for k in
                                        ("differing", "by_class", "submit_linux_ok_kmd_refused",
                                         "by_payload_length")},
                   "mutants_killed": report.get("mutants", {}).get("killed"),
                   "receipt": str(out / "result.json")}
        print(("PASS " if report["result"] == "passed" else "FAIL ") + json.dumps(summary))
    sys.exit(0 if report["result"] == "passed" else 1)


if __name__ == "__main__":
    main()
