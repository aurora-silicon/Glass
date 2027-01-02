# Stage 1, tib_blocks per submit: failure modes

Written before the code (repo AGENTS.md). Driver 0.19.19.0, on top of
0.19.18.0 (refusal evidence). Design: side-session note
`j813-g17-step5-frame-params-design.md` sections 2, 3, 5 and 6; the cause is
in `j813-g17-4b-translate-gap.md`. Scope: the command check in
`core/agxw_agx3_job.c` (`translate_to`, `check_command`) and its evidence in
`core/agxw_agx3_job.h`. Nothing else in the driver changes.

## Why

The KMD runs one retained render job per boot. Every client submit is a
further generation. The check refuses a command whose width, height, layers,
`utile_config` or `tib_blocks` differ from the retained job's.

- Honeykrisp's offscreen cube (256x256 BGRA8, `sample_size_B` 8) translates
  to `tib_blocks` 4. The triangle that opens the job has `sample_size_B` 0,
  so the job retains `tib_blocks` 0. Boot 4b refused the cube for that
  reason alone (`ERR_TRANSLATE`); every other field accepted in the host
  replay.
- Any Honeykrisp pass with a colour attachment has `sample_size_B >= 8`, so
  no colour pass can follow a colourless one in the same job.

## What tib_blocks does in this KMD

- **It sizes no memory.** The target, TPC, deflake page, status pages, PB,
  USC pool and graph are sized at open from width, height, layers and the
  utile size (`target_object_bytes`, `agxw_g17_job_memory_plan`). Neither
  takes `tib_blocks`. The TIB is on-chip; Linux allocates nothing for it
  either.
- **It is encoded in three places, all in the fragment descriptor**
  (`core/agxw_agx3_render.c`):
  - register 0x10051 in the main fragment register list (:358);
  - +0x1f38 (:663);
  - +0x1fac = `tib << 33 | 0x300` (:674).
- **+0x1fac's tib bits never reach the firmware.** The tib bits are in the
  high word, and `encode_descriptors` then forces +0x1fb0 (that high word)
  to 8 (job.c, "fixed 256x256 reference controls"; Linux graphics_job.rs:247
  does the same). So the final bytes at +0x1fac are `0x300, 8` for any tib.
  Linux g18 application_runtime.rs:55 calls +0x1fb0 "bytes per sample". 8 is
  the formula's value only for tib 4 (4-byte-per-sample formats: BGRA8,
  RGBA8). For tib 0 it is above the formula, as on every triangle boot so
  far. For tib 8 or 16 it would be below it.
- **It is re-encoded on every generation that carries a command.**
  `agxw_g17_job_submit` copies `next_parameters` into `parameters`, runs
  `apply_owned_state`, zeroes the TA and fragment area, runs
  `encode_descriptors` and refreshes `descriptor_template`. A generation
  without a command (`command == NULL`) re-publishes the template, so it
  repeats the last command's tib.
- **The hand-off scrub and rebind never read it.** The scrub zeroes the
  descriptors and the template, re-encodes the deflake page from width and
  height, and sets `needs_command`. The next generation is refused until it
  brings its own command, and that command's tib is encoded.

## The change

1. `check_command` compares width, height, layers and `utile_config` only.
   It still records the retained and command `tib_blocks` in the evidence.
   Those four keep their sizing role; making them per submit is stage 2a.
2. `translate_to` refuses `tib_blocks > 4` (`AGXW_G17_JOB_TIB_BLOCKS_MAX`).
   It is the job's own check, run after the translator accepted and after
   the USC check. It runs at open and at every submit, so a job can never
   encode a tib above 4.
3. The cap refusal goes through the 0.19.18.0 evidence: `mismatch` =
   `TIB_BLOCKS` (5), mask bit 4, `retained[4]` = the job's current tib (0 at
   open), `command[4]` = the refused tib, `compared` = 0. The REFUSAL line
   (`agxw_g17_refusal_account`) then reads where[6:4] = 5 and detail =
   retained | command << 32, with no change to `core/agxw_agx3_refusal.c`.
   From 0.19.19.0 on, mismatch 5 can only come from the cap, because tib is
   no longer compared.
4. Each generation record names the tib it encoded (`tib_blocks`, which was
   the `reserved` word of `struct agxw_g17_job_generation`).

## Failure modes and the check for each

1. **The edit lets width, height, layers or utile through** (a loop bound or
   index off by one). Check: the job E2E refuses a width change and names
   width (mismatch 1, both values); the existing `wddm` "wide" case still
   refuses. Mutants: width dropped from the comparison, utile dropped from
   the comparison. Each must fail the stage-1 case.
2. **tib is still compared** (the edit is incomplete). Then the triangle
   after a cube is refused. Check: the E2E runs cube → triangle → cube in
   one job. Mutant: the old five-parameter loop.
3. **The cap is wrong.** `>= 4` refuses the cube; `> 5` or `> 8` admits a
   16-byte format with +0x1fb0 below the formula. Check: tib 4 is accepted;
   tib 5 (`sample_size_B` 10: ceil(10 x 32 x 32 / 2048)) and tib 8
   (`sample_size_B` 16) are refused. Mutants: `>= 4`, `> 8`, and the cap
   removed.
4. **The cap refuses without evidence, or names the wrong parameter or
   value.** Check: `job->refusal` has mismatch 5, mask 0x10, both values and
   `compared` 0; `agxw_g17_refusal_account` gives the REFUSAL line where[6:4]
   = 5 and detail = retained | command << 32; the record holds the same.
   Mutant: the cap without evidence.
5. **A refusal writes something.** Check: after each refusal the doorbell
   count, generation count, generation number, `succeeded`, the trace's
   failed stage, the graph's TA and fragment bytes and the generation
   records are unchanged, and the next good submit retires.
6. **A tib change inside one job has never run on either OS.** Linux
   re-encodes every frame and keys its target cache on [w, h, layers,
   utile_w, utile_h], never on tib, so a Linux tib change also only
   re-encodes. Whether the 25G76 firmware keeps any per-job TIB state
   between frames is unknown. Not provable offline. Hardware fallback:
   reboot and run the cube as the boot's first process, so the job opens at
   tib 4, which 0.19.18.0 already accepts.
7. **A generation encodes a stale tib.** For example, `parameters` keeps the
   open's tib, or the template is not refreshed after a tib change. Check:
   the firmware model reads register 0x10051 and +0x1f38 at every draw
   doorbell, requires the generation's own tib, and requires every other
   descriptor byte to equal generation 1's (with the tib sites set to that
   generation's value). A command-less generation after a tib change must
   repeat the last tib. Mutant: `parameters.tib_blocks` kept across a
   command.
8. **Re-encoding after a hand-off.** After the scrub and rebind, the next
   generation must bring its own command, and its tib must be encoded.
   Check: an E2E sequence triangle (0) → cube (4) → triangle (0) on VM A,
   then a scrub and rebind, then cube (4) → triangle (0) on VM B. Each
   generation's sites are checked as in 7. The first B generation without a
   command is refused.
9. **tib 0 → 4 → 0 inside one job.** Same as 2, 7 and 8. Both directions
   run in the E2E: 4 → 0 → 4 (the coordinator's order) and 0 → 4 → 0 (with
   the hand-off).
10. **The deflake page and the prewarm pool.** Neither depends on tib.
    - The deflake page holds width and height words only
      (`agxw_g17_initialize_deflake(page, width, height)`). The scrub
      re-encodes it from `parameters.width/height`, which stay equal.
    - The prewarm plan is `agxw_g17_job_memory_plan(width, height, layers,
      utile_w, utile_h)`, matched on exact (purpose, bytes). A cube-opened
      job asks for exactly what a triangle-opened one asks for, so it hits
      the pool.
    Check: the model verifies the deflake page against the open's at every
    generation, and the cube open's allocation sequence equals
    `agxw_g17_job_memory_plan` for the prewarm geometry.
11. **Open at tib > 4.** Before, 0.19.18.0 opened such a job and encoded
    +0x1fb0 = 8 below the formula. Now it is refused at open with the same
    evidence (site OPEN, retained 0). This includes MSAA, whose drm.rs
    adjustment sets tib = samples << 16 (2x 0x20000, 4x 0x40000). MSAA has
    never run on Windows, and a 2x/4x job could not have submitted a second
    generation anyway (the cap and the sample bits of `utile_config`).
    Check: the E2E refuses an open with tib 8, with evidence and no
    allocation.
12. **The KMD's cube encoding differs from Linux's.** For example, a field
    elsewhere depends on tib, or the C computes tib differently for a given
    `sample_size_B`. Check: the translate harness runs the cube payload
    (Honeykrisp's, `sample_size_B` 8, 16 and 32) and the triangle payload
    through the unchanged Linux Rust and through the C, from payload to the
    final TA (0x9c0) and fragment (0x2240) bytes. They must be equal byte
    for byte. The Rust bytes for the job E2E's own payloads, placements and
    generations are pinned, and the job E2E's production descriptors must
    hash to the same values.
13. **The cube reaches checks that were never reached.** With the tib
    refusal gone, the cube now reaches the translator's `covers()` checks
    on the client's PTE bits (VDM, scissor, depth bias, programs). Those
    are UNKNOWN on Windows binds. Not provable offline; a refusal there is
    journaled by 0.19.18.0 with the refused range.
14. **Decoders read mismatch 5 as "differs from the retained job".**
    `decode-ddi-journal.py` prints `mismatch tib_blocks` with both values.
    From 0.19.19.0 that means "above 4": the command value is above 4 and
    `compared` is 0. No decoder change. A 0.19.18.0 record whose only
    mismatch was tib (for example boot 4b's cube, 0 → 4) replays as accepted
    on 0.19.19.0 code. That is the intended change, not a replay fault.

## Out of scope (stage 2 and later)

Width, height and utile per submit (2a/2b); 16-byte formats (tib 8, needs a
probe of +0x1fb0 = 16); MSAA; journaling one line per tib change in
`km/AppleAgxWddmUnifiedRender.c` *(formerly `km/AppleAgxWddmG17Render.c`; the
generation record carries the tib; the WDDM path does not persist generation
records)*.
