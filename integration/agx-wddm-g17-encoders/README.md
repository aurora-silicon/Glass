# J813 G17 job encoders: C port and differential E2E

The Windows WDDM driver needs the same job records as the public Linux M5
backend (J813, GPU G17G, firmware 25G76). These two WDK-free C11 units port
the pure encoders of aurora-silicon/linux `e50ba38b24140fc0751b811ea093c8f843bcec76`,
`drivers/gpu/drm/asahi/m5/` (GPL-2.0-only OR MIT; MIT option):

| C | Rust |
|---|---|
| `drivers/AppleAgxWddm/core/agxw_agx3_render.{h,c}` | `render_desc.rs`, `render.rs`, `render_target.rs` |
| `drivers/AppleAgxWddm/core/agxw_agx3_sksm.{h,c}` | `channel.rs`, `sksm.rs`, `submission.rs`, `completion.rs` |

They use only `<stdint.h>`, `<stddef.h>` and `<string.h>` (`memset`/`memcpy`),
allocate nothing, have no VLAs, and store every field byte-by-byte little-endian.
Structs keep the Rust field sets and order with fixed-width types; constants,
register lists, record offsets and refusals are the Rust ones.

## C API

- `agxw_g17_source_rsrc8` fills the G17P source profile.
- G17P layer (`render_desc.rs`): `agxw_g17_desc_build_ta_registers` (73),
  `agxw_g17_desc_build_fragment_registers` (89), `agxw_g17_desc_partial_{store,resume,load}_registers`
  (16/23/10), `agxw_g17_desc_build_{ta,fragment}_descriptor_base`.
- M5 layer (`render.rs`): `agxw_g17_build_ta_registers` (82),
  `agxw_g17_build_fragment_registers` (90), `agxw_g17_build_partial_{store,resume,load}_registers`
  (18/25/12), `agxw_g17_build_ta_descriptor_base` (0x9c0-byte TA record),
  `agxw_g17_build_fragment_descriptor_base` (0x2240-byte fragment record),
  `agxw_g17_apply_usc_submission_state`, `agxw_g17_parameter_buffer_metrics_record`,
  `agxw_g17_initial_parameter_buffer_descriptor`.
- `render_target.rs`: `agxw_g17_render_target_layout`, `agxw_g17_initialize_deflake`.
- `agxw_g17_encode_channel_config[_for]` (tag 15, 0x86 bytes),
  `agxw_g17_prepare_sksm_entry` (0x200-byte entry, ring offset, next queue state),
  `agxw_g17_encode_sksm_add_kicks[_for]` (tag 14, 21 bytes),
  `agxw_g17_encode_channel_state_reset` (0xc0 bytes),
  `agxw_g17_graphics_pointer_head`, `agxw_g17_graphics_pair_complete_at`,
  `agxw_g17_compute_complete_at`.

Functions return 0 or a status naming the Rust error variant
(`enum agxw_g17_render_status`, `agxw_g17_channel_status`, `agxw_g17_sksm_status`;
`AGXW_G17_RENDER_TARGET_REFUSED` is `None`). Worst-case stack is about 4.7 KiB
(fragment record: 2.6 KiB frame plus 2 KiB for its register builder, aarch64
Windows `-O2`); the receipt records the frame sizes.

## What changed in translation (nothing was left out)

None of the seven files uses a Linux-only type, so all of their public items are
ported. Representation changes:

- `u128 signalled` becomes `uint64_t signalled[2]` (little-endian words).
- `usize` (render-target layout) becomes `uint64_t`, matching 64-bit Linux and
  Windows; checked additions and multiplications are kept.
- `Option<T>` becomes a `has_` flag in structs and a nullable pointer for
  `encode_channel_config_for`'s arguments; slices become pointer plus count;
  values returned by Rust become caller-provided outputs; `bool` becomes
  `uint8_t` (nonzero encodes 1).
- Where Rust returns no value on `Err`, the C leaves the output unchanged.
  Where Rust has already written the caller's buffer before refusing (G17P TA
  descriptor with a bad deflake address, G17P fragment descriptor with bad
  geometry: both zero-fill first), the C writes the same bytes.

Behaviour that cannot be identical:

- Three inputs make kernel Rust (`CONFIG_RUST_OVERFLOW_CHECKS`) panic: TA
  `sampler_count == u32::MAX`, a G17P fragment main program of 1 or 2
  registers, and `graphics_pointer_head(g)` for `g >= 0x55555555`. The C wraps
  exactly like a release build. None is reachable from the M5 submission path
  (no samplers, fixed 90-register program, generation at most 0xffffff).
- `M5DataMaster` cannot hold other values in Rust; the C enum parameter is
  encoded verbatim, so callers must pass one of the three enumerators.
- `M5RenderBuildError::SharedRegisterLayout` is ported but unreachable: the
  M5 layer rewrites fixed G17P lists.

Not part of these encoders (they stay with the caller, and the harness only
reproduces them as test input in `cases.py`): `graphics_job.rs` overrides and
generation restamps, `graphics_queues.rs` queue-graph overrides, item-ring
first-use checks and outer records, `command.rs` UAPI translation and the
`drm.rs` adjustments.

## Repeatable offline validation

```sh
python3 integration/agx-wddm-g17-encoders/run.py --output build/g17-encoders-e2e-01
```

`--linux` points at any clone containing the commit (default: the local
validation worktree, read only through `git show`); `--no-mutants` skips step 7.
It prints `PASS` or `FAIL` and writes `result.json`:

1. Extracts the seven files with `git show e50ba38b:drivers/gpu/drm/asahi/m5/<file>`,
   checks each SHA-256 against `REFERENCE_SHA`, and compiles them unchanged as
   `crate::m5::*` inside `reference.rs` (no shims were needed). The wrapper
   builds every struct with an exhaustive literal, so a field-set change fails
   the build. It is compiled twice, with and without overflow checks.
2. Builds `replay.c` with the encoders under `clang -std=c11 -Wall -Wextra -Werror
   -fsanitize=address,undefined`; builds the encoders alone with `-pedantic
   -Wvla -Wconversion -Wsign-conversion -ffreestanding` and allows only
   `memset`/`memcpy`/`bzero` and stack-protector imports; syntax-checks them in
   clang-cl mode (`/std:c11 /W4 /WX`) for aarch64 and x86-64 Windows.
3. `cases.py` writes one deterministic case file (splitmix64, fixed seed) read
   by all three engines; each engine must consume every key.
4. Cases: the first job (256x256 native triangle; `triangle_parameters()`,
   the spec 5.1 UAPI values through `command.rs`, the `drm.rs` adjustments,
   one valid 2026-09-12 placement, context 5): the TA and fragment records with
   the `graphics_job.rs` overrides, install and runtime tag-15 records for TA and
   fragment, both kicks, both SKSM entries and the queue 10/11 state resets, for
   generations 1-5, 255-257, 425-427 and 0xffffff, plus pointer heads and the
   completion predicate; 220 in-range random cases and 120 fault-injected cases
   per encoder; every pair of named faults per encoder (refusal order);
   completion-predicate boundaries; and the ten panic ("wrap") cases.
5. Pass requires: C output equal to the release Rust build for every case and
   buffer (including buffers on refusal); the overflow-checked build equal on
   every case except the wrap cases, where it must panic; every in-range random
   case accepted; every reachable refusal variant produced; at least 9000 cases
   and 200 in-range cases per op.
6. Independent anchors: Python's `source_rsrc8` transcription equals the
   reference output; 132 spec section 2.4 values (TA `+0x38 = 79`, SKSM headers
   `0x1000_2800_0000_0004`/`0x1000_2c00_0000_0004`, tag-15 sentinels, ...);
   the item-ring identity `(ph(g-1) + i) % 0x500` and producer `ph(g)`.
7. Mutation testing: 20 plausible porting mistakes (register order, a boundary,
   sign extension, refusal order, side effects, u128 word, ring size, ...) are
   applied to copies of the C; each must change at least one case.

`result.json` holds the source hashes of both sides, toolchain versions,
commands, case counts by op/class/status, the SHA-256 of every case's output,
failures, anchors, mutants and frame sizes. `first-job/*.bin` holds the first-job
records (identical on both sides) for later comparison against Windows output;
the case file and engine outputs are kept gzipped with their hashes.

Last run (rustc 1.99.1, Apple clang 21.0.0, arm64 macOS): PASS, 9762 cases
(6160 in-range random, 2520 fault, 936 refusal-order pairs, 88 first-job
profile, 48 edge, 10 wrap), 0 failures, 132 anchors, 20/20 mutants killed.
