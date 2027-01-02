# J813 G17 render-command translator: C port and differential E2E

The WDDM driver must turn a client's M5 `drm_asahi` render payload into the
same `G17pRenderParameters` the public Linux M5 backend (J813, GPU G17G) builds.
`drivers/AppleAgxWddm/core/agxw_agx3_translate.{h,c}` *(formerly `agxw_g17_translate.{h,c}`)* is a WDK-free C11 port of
aurora-silicon/linux `e50ba38b24140fc0751b811ea093c8f843bcec76`
`drivers/gpu/drm/asahi/m5/command.rs` (render half) and the render path of
`m5/drm.rs` `M5Queue::submit` (GPL-2.0-only OR MIT; MIT option). It includes
only `<stdint.h>`, `<stddef.h>`, `<string.h>` and the project headers
`agxw_agx3_render.h` / `agxw_agx3_uapi.h` (the latter for static offset asserts),
allocates nothing, has no VLAs or recursion, and reads every field
byte-by-byte little-endian. `FAILURE-MODEL.md` (written before the C) lists the
35 ways the port could diverge and the check for each.

One deliberate difference from m5 (E1, FAILURE-MODEL 30-34): the render payload
is parsed in the `asahi_drm.h` layout of Mesa cd05d39, exactly as Linux e50ba38
parses it in `g18/uapi/command.rs`: `ts_frag_end_copies` at 0x100..0x140 (must
be zero), `prior_vdm`/`prior_cdm` at 0x140/0x148, ray-query stages to 448 (must
be zero), `DRM_ASAHI_RENDER_G18_RESOURCES` = bit 25 with its suffix at 448.
m5/command.rs instead reads the prior words at 0x100/0x108 (inside the
timestamp copies, then ignores them) and a G18 suffix at 272 behind bit 21.
G17 advertises no `EXACT_PRIOR_BARRIERS`, so the submit path refuses a nonzero
prior ordinal (`PRIOR_REFUSED`, ENOTSUPP). The differential's reference is the
m5 Rust with exactly that parser swapped in (verbatim `g18/uapi/command.rs`
lines) plus that refusal; every case where it differs from unchanged m5 must
fall in one of four payload classes, and on the submit path the KMD may refuse
what m5 admits only when timestamp-copy words 0-1 are nonzero, which Mesa never
writes.

## C API

| C | Rust |
|---|---|
| `agxw_g17_parse_render_command` | `UapiRenderCommand::parse` (+ `padded_payload`) |
| `agxw_g17_parse_attachments` | `UapiAttachmentList::parse` |
| `agxw_g17_queue_usc_window_validate` | `QueueUscWindow::validate` |
| `agxw_g17_validate_m5_reference_depth` | `validate_m5_reference_depth` |
| `agxw_g17_admit_reference_render` | drm.rs `admit_reference_render` |
| `agxw_g17_translate_render_command` | `translate_render_command` = `_with_capacity(.., 32_768, false)`, with `require_range`, `full_program`, `validate_zls/_sampler/_attachments`, `g17p_bg_resource_spec` |
| `agxw_g17_translate_render` | drm.rs:263-363 for one render: parse, the G17 exact-prior refusal, admission, depth admission, translate with the reference profile, the drm.rs adjustments; outputs the parameters, controls and USC sizes passed to `submit_application` |
| `agxw_g17_single_command_barriers` | `UapiCommandParser::next_hardware`'s barrier rule for a submit's only hardware command (NONE or 0) |

`struct agxw_g17_translate_space` stands in for `GpuAddressSpace` (a
`covers(context, va, size, access)` callback, access Read/Write/ReadWrite) plus
the queue's `QueueUscWindow` (`usc_base`, `user_start`, `user_end`). The
reference profile (`triangle_parameters()`) is an input, as Rust's
`RenderInternalState` is. Statuses (`enum agxw_g17_translate_status`) name every
`UapiTranslateError` variant (1..27, Rust order), `RENDER_BUILD + e`, and keep
the drm.rs stage: `REFERENCE_REFUSED` and `DEPTH_REFUSED | variant` (Rust maps
both to ENOTSUPP; everything else to EINVAL). On refusal no output is written.
Worst-case stack is 1.7 KiB (`agxw_g17_translate_render`, aarch64 Windows
`-O2`) plus at most 0.2 KiB below it; every frame is gated below 4 KiB.

## G17 only: what was left out

- `validate_zls`'s `g18_subpage` branches (sub-page `stride & 0x3fff == 0`,
  the 0x80 layer unit for even strides, the waived layered-stride rule): G17
  calls it with `false`, so only that path is ported.
- `translate_render_command_with_capacity`'s capacity parameter: fixed at
  32768 as `translate_render_command` passes; other capacities are the G18
  adapter's.
- `RENDER_G18_RESOURCES` (bit 21 in m5/command.rs): the parser keeps Rust's
  truncation/tail rules and reads the 20 resource words (so parsing is
  byte-exact), and translation refuses the bit as `FlagsUnknownBits`, exactly as
  the shared Rust translator does. The G18 adapter that strips it is not ported.
- The two private probe cfgs (`g17p_aux_fb_small_probe`, `g17p_mcache_aperture_probe`)
  are off, as in ordinary builds: bits 30/31 are refused.
- Not ported: `UapiCommandParser` (headers, barriers, command counts; its five
  variants are named but never returned), compute translation, and drm.rs's own
  `GpuAddressSpace` (`user_range_contains` + VM walk), which is the callback.

C-only behaviour (Rust cannot express it): a NULL payload or attachment buffer
with a nonzero length is refused (`PAYLOAD_TRUNCATED` / `ATTACHMENT_PAYLOAD_SIZE`);
a caller-built attachment list with `count > 16` is refused as
`ATTACHMENT_COUNT` (Rust would panic slicing it); a NULL `covers` maps nothing.
`translate_render`'s caller supplies the render payload and parsed attachment
lists rather than a command buffer; drm.rs's constant `submit_application`
count `1` is not an output.

Observations from the port: `agxw_g17_uapi_render_load` ignores a payload's
tail, so it must not be used in place of the parser. `agxw_agx3_job.c`
`full_program` checks the window against `USER_START` (0x4000) where drm.rs
uses `DRIVER_BASE`; it does not matter for its window.

## Repeatable offline validation

```sh
python3 integration/agx-wddm-g17-translate/run.py   # -> build/g17-translate-e2e-NN/result.json
```

`--output DIR` overrides the receipt directory, `--linux` points at any clone
containing the commit, `--job-rev REV` reads `agxw_agx3_job.c` from git instead
of the working tree, `--no-mutants` skips step 7. It prints `PASS` or `FAIL`.

1. Extracts command.rs, render_desc.rs, render.rs, submission.rs (compiled
   unchanged; command.rs is `include!`d so two accessors can reach its private
   parsers; the only shim is `kernel::uapi`'s unused ADD3 flag) and drm.rs,
   resources/graphics_job.rs, resources/graphics_usc.rs (verbatim excerpts in
   `reference.rs`, compared line by line), each SHA-256 pinned. The drm.rs
   excerpts run on a shim queue (VM, CLPC, runtime recorder, errno). A second
   copy of command.rs replaces m5's render constants and
   `UapiRenderCommand::parse` with `g18/uapi/command.rs` lines 34-47, 65-67 and
   398-457 (SHA-256 pinned); `reference.rs` built with `--cfg uapi_layout`
   adds the exact-prior refusal between two drm.rs excerpts.
2. Builds both references (`uapi`, the one the C must equal, and `linux`,
   unchanged m5) with and without overflow checks; `replay.c` with the
   translator under ASan/UBSan; the translator alone with `-pedantic -Wvla
   -Wconversion -Wsign-conversion -ffreestanding` (imports limited to
   memcpy/memmove/stack protector); clang-cl `/W4 /WX` for aarch64 and x86-64
   Windows; aarch64 Windows `-fstack-usage` (every frame < 4096).
3. Compiles `agxw_agx3_job.c`'s `triangle_command`, `translate()` and every
   static function it reaches (extracted by name, stub `fail()`/`covers()`)
   into a shim, runs it, and checks its `triangle_parameters()` equals the
   verbatim Rust `triangle_parameters()`.
4. `cases.py` writes one deterministic case file (splitmix64, fixed seed) from
   the job shim's triangle: the triangle at nine payload lengths (240..1000,
   including Mesa's 320, the 336-byte exact-prior form, 448 and 528); the drm.rs
   admission set (1x/2x/4x x 17 sizes x 10 Z/S choices, each also one byte short
   per surface, plus envelope edges) at 448 bytes and again at Mesa's 320;
   the 336/448-byte exact-prior family; every barrier pair from twelve values;
   payload length/flag/tail sweeps over both layouts (a nonzero byte at every
   offset 256..559 for three flag states); single-field sweeps of three valid
   commands; boundaries; every pair of 43 named faults on two bases; in-range
   random commands; random bytes and bit flips.
5. Pass requires: C status and every output byte (including the logged
   sequence of `covers()` calls) equal to the `uapi` Rust for every case; both
   builds of each reference equal; Rust's staged status consistent with the
   verbatim drm.rs errno; every case with an expected status (triangle,
   admission and Mesa sets, random) gets it; every reachable status of every op
   produced; at least 9000 cases; and every `uapi`/`linux` difference inside a
   documented payload class (nonzero ts-copy words 0-1, nonzero prior words,
   flag bit 21, flag bit 25), with no submit the KMD admits that m5 refuses and
   no m5-admitted submit the KMD refuses outside the ts-copy class.
6. The triangle through `agxw_g17_translate_render` must equal job.c
   `translate()`'s parameters, controls and USC sizes; they are kept in
   `triangle/*.bin`.
6b. Stage 1 (`drivers/AppleAgxWddm/FAILURE-MODES-stage1-tib.md`, failure mode
   12): op `job` runs the `submit` path, then what the retained job does with
   its output: `apply_owned_state` / graphics_job.rs `from_memory` at the job
   E2E's placements, the TA and fragment records and USC state (C:
   `agxw_agx3_render.c`; Rust: render.rs unchanged), and the graphics_job.rs
   overrides for the generation (the encoders harness's transcription,
   imported from its `cases.py`). Cases: the triangle and the cube shape
   (`sample_size_B` 8) at generations 1-5, whose bytes must hash to
   `../agx-wddm-g17-job/stage1-linux-descriptors.json` (the job E2E's
   production descriptors are checked against the same file), and
   Honeykrisp's 320-byte cube payload at `sample_size_B` 8, 16 and 32 (tib 4,
   8, 16). Register 0x10051 and +0x1f38 must hold the tib, +0x1fac
   `0x800000300`. The bytes are kept in `stage1/*.bin`.
7. Mutation testing: 52 plausible porting mistakes (flag bit, tail and
   timestamp-copy/ray-query rules, prior offsets and refusal order, barrier
   rule, crossed high words, check order, `>=` for `>`, access kinds, stride
   units, tag mask, Z16 test, output side effects, ...) must each change a case.

`result.json` records the pinned hashes, excerpt checks, toolchain, commands,
frame sizes, job.c extraction, case counts by op/class/status, the SHA-256 of
every case's output, failures, unreachable variants and mutants; the case file
and engine outputs are kept gzipped with their hashes.

Last run (rustc 1.99.1, Apple clang 21.0.0, arm64 macOS): PASS, 15482 cases
(61928 engine comparisons, 5.4 MB of compared output; 6104 mutation, 2309
admission, 1909 boundary, 1892 pair, 1450 random, 1210 fuzz, 378 Mesa 320-byte,
144 barrier, 54 exact-prior, 32 triangle), 0 failures, 9/9 excerpts verbatim,
triangle equal to job.c `translate()`, 52/52 mutants killed. Against unchanged
m5: 14166 cases equal, 1316 differ, all classified (468 ts-copy words 0-1,
461 prior words, 322 flag bit 21, 361 flag bit 25); 146 submits m5 admits are
refused (all ts-copy class), none admitted that m5 refuses. By payload length:
320 bytes 3901 cases (3794 equal to m5; the 378 Mesa-shaped ones all equal),
336 bytes 338 (204 equal), 448 bytes 7813 (7315 equal; the 2309-case
admission set all equal).
