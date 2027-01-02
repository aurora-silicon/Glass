# J813 G17 compute submits: C port and differential E2E

On M5 every copy, fill and clear outside a render pass is a COMPUTE job. So
are clear-only passes and the WSI present copy. The WDDM KMD must turn
Honeykrisp's `drm_asahi_cmd_compute` into the queue-12 job the public Linux
M5 backend (J813, GPU G17G, firmware 25G76) builds.

`drivers/AppleAgxWddm/core/agxw_agx3_compute.{h,c}` *(formerly `agxw_g17_compute.{h,c}`)* is a WDK-free C11 port of
aurora-silicon/linux `e50ba38b24140fc0751b811ea093c8f843bcec76`
`drivers/gpu/drm/asahi/m5` (GPL-2.0-only OR MIT; MIT option). It includes only
`<stdint.h>`, `<stddef.h>`, `<string.h>` and project headers. It allocates
nothing, has no VLAs or recursion, and reads and writes every field
byte-by-byte little-endian.
`drivers/AppleAgxWddm/FAILURE-MODES-g17-compute.md` (written before the C)
lists the 67 ways a compute submit can go wrong and the check for each.

## C API

| C | Rust |
|---|---|
| `agxw_g17_parse_compute_command` | `UapiComputeCommand::parse`, asahi_drm.h layout (`g18/uapi/command.rs:476-513`) |
| `agxw_g17_translate_compute_command` | `command.rs:1114-1199` `translate_compute_command` |
| `agxw_g17_admit_compute` | `drm.rs:273-298`: flags/sampler/timestamps, then `stream_bytes > 48` |
| `agxw_g17_translate_compute` | drm.rs compute path: parse, G17 prior refusal, admission, translate |
| `agxw_g17_build_compute_registers`, `_encode_compute_registers`, `_encode_compute_descriptor` | `compute.rs` |
| `agxw_g17_compute_encode_descriptor_object` | `M5ApplicationCompute::encode_descriptor` |
| `agxw_g17_compute_prepare_entry`, `_prepare_kick` | `prepare_entry`, `prepare_kick` |
| `agxw_g17_compute_install_check`, `_install_encode` | `M5ApplicationCompute::new` before / after its allocations |
| `agxw_g17_compute_counters`, `_installed`, `_stage_next`, `_publish_dispatch`, `_read_completion`, `_complete` | `counters`, `installed`, `prepare_next_dispatch`, `publish_dispatch`, `completion`, `complete` |
| `agxw_g17_compute_session_admit` | `live_boot.rs:449-455` and `resources.rs:501-503` |
| `agxw_g17_compute_install_record_ready`, `_outer_record` | `resources.rs:531-554` (publish_application_compute's owner gate and record) |

Statuses:
- Translation statuses are `enum agxw_g17_translate_status`, which names every `UapiTranslateError`.
- The submit path adds `AGXW_G17_TRANSLATE_PRIOR_REFUSED`, `AGXW_G17_COMPUTE_PROFILE_REFUSED` and `AGXW_G17_COMPUTE_STREAM_REFUSED`, all ENOTSUPP in drm.rs; every translation status is EINVAL.
- compute.rs refusals are `enum agxw_g17_compute_status`.
- Owner functions return the errno Rust returns (`AGXW_G17_COMPUTE_EINVAL/EBUSY/ENOTSUPP`).

The firmware objects (descriptor, graph, entry ring, list, signals) are
caller-owned CPU views at their documented sizes. Queue 12's registration
(`FirmwareDataView::queue_registration`) is an input. The GPU address space is
the render translator's `struct agxw_g17_translate_space`. Worst-case stack is
1088 bytes (`agxw_g17_compute_install_encode`, aarch64 Windows `-O2`).

## Deliberate differences and C-only behaviour

- **Payload layout.** The payload is parsed as Mesa sends it (asahi_drm.h), not
  at m5's 88-byte offsets. m5 reads `scs_layout`/`prior_*` at 0x40/0x48/0x50,
  inside `ts_end_copies`, and puts the G18 suffix behind flag bit 2, which is
  `DRM_ASAHI_COMPUTE_AS_BUILD` in the header. A nonzero `prior_vdm`/`prior_cdm`
  is refused (G17 advertises no EXACT_PRIOR_BARRIERS), as in the render port.
- **Storage overflow.** A compute storage within 0x24000 of 2^64 is refused
  before writing. Kernel Rust panics on that unchecked add.
- **NULL and oversized inputs.** A NULL payload with a length is refused, and
  so is an attachment list above 16 entries (Rust would panic slicing it).
- **Left to the KMD.** Kernel mapping and alias checks (`EFAULT`), the
  retired-graphics gate, the VM handoff, the outer ring producer, the doorbell
  and the polling are the KMD's (see below).

## Repeatable offline validation

```sh
python3 integration/agx-wddm-g17-compute/run.py   # -> build/g17-compute-e2e-NN/result.json
```

Options: `--linux` points at any clone containing the commit, `--output DIR`
overrides the receipt directory, `--no-mutants` skips step 6. It prints `PASS`
or `FAIL`.

1. **Sources.** Extracts the pinned Linux files (SHA-256 checked).
   - command.rs, compute.rs, channel.rs, sksm.rs, submission.rs, completion.rs, render_desc.rs, render.rs and resources/application_compute.rs are compiled **unchanged**. command.rs is `include!`d so accessors reach its private parsers.
   - application_compute.rs runs on shims for what a host cannot build: `kernel::prelude`, the device, `mmu` with two page tables so the alias check compares real translations, `MappedObject` with the real offset, width and alignment checks, the job's three accessors, and the queue registration.
   - drm.rs, live_boot.rs, resources.rs and graphics_usc.rs supply six verbatim excerpts, compared line by line with the pinned files.
   - A second copy of command.rs replaces m5's compute constants and parser with g18/uapi/command.rs lines 48-64 and 476-513 (SHA-256 pinned).
2. **Builds.**
   - Both references (`uapi`, which the C must equal, and `linux`, unchanged m5), each with and without overflow checks.
   - `replay.c` with the port under ASan/UBSan.
   - The port alone with `-pedantic -Wvla -Wconversion -Wsign-conversion -ffreestanding`; imports are limited to memset/memcpy and the translate/sksm units.
   - clang-cl `/W4 /WX` for aarch64 and x86-64 Windows, and aarch64 Windows `-fstack-usage` (every frame < 4 KiB).
3. **Cases.** `cases.py` writes one deterministic case file (splitmix64, fixed seed):
   - Honeykrisp's real stream shapes (below), each also with the flags Mesa sets for advertised features, a timestamp, and the 152-byte exact-prior form.
   - A parse sweep: every length 0..300; a set byte at every offset 0..279 for three flag states; suffix forms; random payloads.
   - Translate: window, flag, alignment, coverage, sampler, helper, add3 and attachment cases, plus random commands.
   - Submit: stream lengths 0..96 and the edges, every flag bit, each admission field, check order, and random.
   - 2000 bit-flipped or truncated Honeykrisp payloads.
   - compute.rs registers and descriptors, including every overflow edge.
   - The session gate grid.
   - Owner sequences: install, firmware acknowledgement, the install record, dispatch, completion and later generations. They include the SKSM first-use (255/256/257) and pointer-ring (426/427/428) bounds with dirtied slots, every `installed()` term, every `complete_at` condition, install refusals and random sequences.
4. **Comparison.** Every case's status and output bytes (including the logged `covers()` calls and the five firmware objects' nonzero bytes after each sequence) must equal the `uapi` Rust.
   - Both builds of each reference must agree.
   - Families with a fixed answer must get it, and every listed status of every op must be produced.
   - Every `uapi`/`linux` difference must fall in a documented payload class.
   - On the submit path, the KMD may admit what m5 refuses only in class `scs_0x80`, and refuse what m5 admits only in class `m5_scs_prior_0x40_0x58`.
   - Mesa's 128-byte payloads outside every class must equal unchanged m5.
5. **Receipt.** `result.json` records:
   - the pinned hashes and the excerpt check;
   - the toolchain, flags and frame sizes;
   - case counts by op and family, and status counts;
   - the Mesa-shape answers and the divergence classes;
   - failures and mutants.

   The case file and every engine's output are kept gzipped with their SHA-256s.
6. **Mutants.** 72 plausible porting mistakes must each change a case: parser offsets and checks, flag and tail rules, check order, `>=` for `>`, access kinds, register pairs and the swapped secondary offsets, descriptor fields, scheduler-record zeroing, channel-config roles, item order, first-use bounds, completion stamp, session gates and record words.

## Honeykrisp shapes and the KMD's answer

M5 Mesa (`mesa-wt/j813-g17-windows`) sends one COMPUTE header and a 128-byte
payload, with no attachments. Each dispatch record is 44 bytes, plus one
4-byte terminator per stream. The harness submits each shape and records the
answer:

| Stream | Bytes | Answer |
|---|---|---|
| fill, update (bulk only), copy buffer (1 region), copy image raw (1 layer), image-to-buffer (WSI present copy), buffer-to-image (1 region), clear colour (1 level), one deferred clear, empty pass (colour only), one vkd3d zero fill | 48 | OK |
| host-read flush-only stream | 8 | OK (no native evidence) |
| indirect launch, local / groups | 32 / 44 | OK (no native evidence) |
| update or copy with a tail, two deferred clears, empty pass colour+depth, D/S clear, two merged transfers, vkd3d fill batch of 2 | 92 | Stream (ENOTSUPP) |
| three regions or levels, empty pass colour+depth+stencil | 136 | Stream |
| raw copy of 6 layers, buffer-to-image 9 levels, vkd3d batch of 3..8 | 268 / 400 / 136..356 | Stream |
| linked stream (reports the 16 KiB root) | 16384 | Stream |
| any of the above with USES_MATRIX, NO_QUERY_ACCESS, AS_BUILD or a timestamp | | Profile (ENOTSUPP) |
| 152-byte exact-prior form, prior set | | Prior (ENOTSUPP) |
| native ray query (200 bytes, aux/intersection words set) | | Parse(PayloadTail) (EINVAL) |

## Kernel-mode wiring

Wired in driver 0.19.20.0: `agxw_g17_job_check_compute`,
`agxw_g17_job_submit_compute` and the compute phases of
`agxw_g17_job_service` in `core/agxw_agx3_job.c`, the routing in
`km/AppleAgxWddmUnifiedRender.c` *(formerly `km/AppleAgxWddmG17Render.c`)*. Its failure modes are section N of
`FAILURE-MODES-g17-compute.md`; its E2E is `integration/agx-wddm-g17-compute-km`.
The hooks as planned (line numbers from before the wiring), in the order a
compute submit needs them:

1. **`km/AppleAgxWddmUnifiedRender.c` *(formerly `AppleAgxWddmG17Render.c`)* `AgxwG17RenderSubmitLocked`.**
   - Route by type instead of refusing every `cmd_type != RENDER`.
   - For `NTASI_KMD_UAPI_CMD_COMPUTE`, keep the same framing (one header, `size == CmdbufSize - 8`, `agxw_g17_single_command_barriers`).
   - Refuse compute while `vm->Job == NULL`: Linux needs a retired render first (`live_boot.rs:449`; `agxw_g17_compute_session_admit` returns ENOTSUPP).
   - Store the command type with the pending payload (`AGXW_G17R_PENDING_SUBMIT`), so the queue keeps one generation in flight across render and compute, in fence order.
   - Map PRIOR/PROFILE/STREAM to STATUS_NOT_SUPPORTED and translate statuses to STATUS_INVALID_PARAMETER, and record them in the journal (new reasons beside `AGXW_G17_REASON_CMD_TYPE`).
   - The refused fence follows the render refusal path.
2. **`core/agxw_agx3_job.c`: a new `agxw_g17_job_submit_compute(job, payload, bytes, tag)`**, next to `agxw_g17_job_submit` (1922):
   1. Run `agxw_g17_translate_compute` with job.c's `translate_covers` (676, static today) and the window (USC_EXEC_BASE, DRIVER_BASE, USER_END).
   2. Call `agxw_g17_compute_session_admit` with the job's state, then check that graphics retired (the same test `agxw_g17_job_submit` applies before a render).
   3. On first use, allocate and map the five queue-12 kernel objects through `map_kernel` (371): DESC with a DESC_LOW alias, ENTRY with an ENTRY_LOW alias, SIGNALS, GRAPH and LIST, at the protections in `agxw_agx3_compute.h`. Then read queue 12's registration as `read_registration` (1314) does for 10/11 (REGISTRATION + 12 * 0x28 and SCHEDULER_POINTERS + 12 * 8), and call `agxw_g17_compute_install_check` and `agxw_g17_compute_install_encode` with owner = {`j->compute.va`, `j->context`, JOB_HIGH + 0x1c000}.
   4. For later generations, call `agxw_g17_compute_stage_next`.
   5. Publish: `agxw_g17_compute_install_record_ready` plus `agxw_g17_compute_outer_record(0, ..)` for the install, and `agxw_g17_compute_publish_dispatch` plus `_outer_record(1, g)` for each dispatch. Both go through a variant of `publish_record_range` (1377) that writes the compute record and advances `j->outer_head`; the outer ring is shared with render. Clear graphics stamp bit 12 before the dispatch publish, then ring the same doorbell.
3. **`agxw_g17_job_service` (2059):**
   - Add a compute phase. The install is retired when the outer heads equal `outer_head` and counters are [1,1,1] with `agxw_g17_compute_installed` (within 1 s).
   - Then publish the dispatch. It is retired when the outer heads equal `outer_head` and `agxw_g17_compute_complete(g)` holds (within 10 s). That needs the compute stamp bit 12 from `drain_reports`, which boot.h already separates.
   - Any fault, report or timeout faults the job (device lost), as Linux quarantines.
4. **Handoff and scrub.** `agxw_g17_job_rebind`/`_scrub` already alias and zero `j->compute` (it is in `user_objects`). The queue-12 objects are boot-lifetime and name the same context. The KM must not create a second owner (Linux refuses with ENOTSUPP).
5. **Caps.** Keep advertising neither COMPUTE_RESOURCES, NO_QUERY_ACCESS, COMPUTE_MATRIX, BOUNDED_AS_BUILD nor EXACT_PRIOR_BARRIERS (`agxw_agx3_params.c` advertises SOFT_FAULTS only today). Any of them makes Mesa send what this admission refuses.

## Last run

rustc 1.99.1, Apple clang 21.0.0, arm64 macOS. PASS:
- 9,463 cases: 2,797 submit, 2,621 parse, 1,325 translate, 1,176 session, 600 descriptor, 528 owner, 416 registers.
- 3.9 MB of compared output; C equal to the `uapi` Rust in every case. Both builds of each reference agree.
- 6/6 excerpts verbatim; 72/72 mutants killed.
- Against unchanged m5: 7,901 equal and 1,562 differing, all classified (486 flag bit 2, 372 flag bit 19, 385 m5 scs/prior words, 164 scs_layout at 0x80, 155 prior at 0x88). 15 submits are admitted only by the KMD (scs_layout class), and 52 are refused only by the KMD (m5 scs/prior class, words Mesa leaves zero).
- Case file SHA-256 `ea532a9b7b6368acdf2072bff83dd32c1d752826a53e3ab815603fbfb00e6ff0`; C and `uapi` output SHA-256 `25bc82c74d7d40d973f0401f6be9b7866bef038ad52af3cfa91ecf18bb378f70`.
- A second run reproduced both hashes.
