# Dynamic Multi-SoC DCP & Display Unification: Failure Model

Written before implementing Wave 5A dynamic multi-SoC board synthesis,
fail-closed NULL-board guards, dynamic direct timing fallback, and
de-hardcoded DCP TimingElements / ProMotion selection.

## Scope

1. Dynamic `asi_dcp_board_config` synthesis from `_CRS` display windows plus
   live Apple Device Tree (ADT) / SoC generation metadata (`AppleDisplayDirectCore`,
   `AppleDisplayDirectPlatform`, `AppleDisplay`).
2. Fail-closed `board == NULL` behavior across `AppleDisplayDirectCore` (`_ex`
   APIs), `AppleDisplayDirectSessionCore`, and `AppleDisplayDirectSessionPlatform`.
3. Dynamic reduced-blanking timing fallback (`asi_disp_select_direct_timing`)
   replacing the silent `asi_disp_timing_j813_fixed` (`2560x1664`) fallback.
4. De-hardcoded `3024x1964` / `3456x2234` target FPS, swap-timestamp, and
   `TimingElements` selection in `common/dcp/` and `common/display/`.

## Ways This Can Fail, and the Guard for Each

### 1. Dynamic Board Synthesis & Known-Board Regression

- **F1.1 — Verified board regression:** Any of the 7 verified static window
  families (`j813`, `j516c`, `j514s`, `j313`, `j804`, `j713`, `j614s`) or their
  target-type / framebuffer-length siblings (`j815`, `j704`, `j516s`, `j514c`,
  `j514m`, `j516m`, `j715`, `j604`, `j616s`, `j614c`, `j616c`) drifts by even
  one field from its verified configuration.
  - *Guard:* `asi_dcp_board_detect_from_windows()` and
    `asi_dcp_board_synthesize_from_windows()` always match the 7 verified static
    entries first and return exact byte-for-byte identical configs.
- **F1.2 — Malformed, missing, or overlapping `_CRS` windows:** Fewer or more
  than 7 windows, zero base or zero length, integer overflow (`start + length`),
  non-16-KiB alignment, oversized window (> 64 MiB), overlapping windows, or
  non-zero interrupt count in the normalized display inventory.
  - *Guard:* `asi_direct_resources_validate_dynamic()` validates every window
    and rejects all violations before synthesis; `asi_dcp_board_synthesize_from_windows()`
    zeroes `*out` and returns `false`.
- **F1.3 — Truncated `disp-3` window:** `disp-3` is too small to cover the
  resolved `asc_offset + 0x4000` (or `mailbox_offset + 0x4000` on ASCWrap v4),
  risking out-of-bounds MMIO mapping.
  - *Guard:* Synthesis checks `asc_offset + 0x4000 <= disp3.length` and (for
    non-postoffice) `mailbox_offset + 0x4000 <= disp3.length`, failing closed.
- **F1.4 — Explicitly refused or unrecognized SoC:** `T6032` (`0x6032`, M3
  Ultra) or an unknown chip ID / out-of-range `gpu_gen` without live ADT DART
  and ASC facts, or contradictory `chip_id` vs `gpu_gen`.
  - *Guard:* `0x6032` is unconditionally refused in both ADT parsing and board
    synthesis; unknown generations without complete ADT facts and mismatched
    `chip_id`/`gpu_gen` fail closed.
- **F1.5 — Ambiguous Gen 13 DART PTE & TTBR format (`T8020` vs `T6000`):** M1
  (`T8103`) uses 36-bit `T8020` PTEs (`[35:14]` + `DISABLE_SP`) and rejects
  TTBR roots `>= 64 GiB`, while M1 Pro/Max/Ultra (`T6000/6001/6002`) uses
  42-bit `T6000` PTEs (`[39:10]`) on T8020 MMIO registers with iBoot L1/L2
  DART roots in DRAM at `>= 0x100_0000_0000` (1 TiB, bit 40 set). Attaching a
  T6000 DART via `ntasi_dart_t8020_handoff_attach()` fails unconditionally with
  `ERR_RANGE`, and treating T6000 PTEs as T8020 corrupts 42-bit PAs.
  - *Guard:* Track `dart_t6000` explicitly in `asi_dcp_board_config`, provide
    `ntasi_dart_t6000_handoff_attach()` permitting 42-bit TTBR roots
    (`pa_width = 42`, rejecting `>= 4 TiB`), dispatch to it in probe collect,
    stream attach, and S2R resume, select `ntasi_dart_params_t6000` in probe
    walk/session/scanout, and fail closed on Gen 13 if neither `chip_id` nor
    ADT `dart_kind` disambiguates.
- **F1.8 — Live-update handover on dynamic boards (`T6050/T6051/T8140`):**
  During a driver live update, `J813AdoptHandover()` previously called
  `asi_dcp_board_lookup(In->BoardId)`, which returns `NULL` for
  `ASI_DCP_BOARD_DYNAMIC`, failing handover after the previous driver detached.
  - *Guard:* Route handover resolution through
    `asi_dcp_board_resolve_handover(In->BoardId, Family)`, which adopts
    `Family` when both `In->BoardId` and `Family->board_id` are
    `ASI_DCP_BOARD_DYNAMIC` and windows match identically, while rejecting
    cross-type or mismatched-window handovers.
- **F1.6 — ASCWrap v8 / Gen 18+ without post-office mailbox:** Synthesizing a
  Gen 18+ or `iop,ascwrap-v8` board without a valid 128-byte-aligned `[0x80, 0x4000]`
  post-office mailbox PA/length would map offset 0 of `disp-3` as a mailbox.
  - *Guard:* Require valid post-office mailbox PA/length from live ADT (`reg[2]`
    + `msgbox-*`) or `_CRS` hints, and never fall back to a hardcoded PA.
- **F1.7 — Inconsistent or truncated live ADT:** Missing `/arm-io/disp0`,
  `/arm-io/dcp`, `/arm-io/dart-disp0`, or `/arm-io/dart-dcp`; disagreeing DART
  compatibles between `dart-dcp` and `dart-disp0`; out-of-range SIDs (`> 15` on
  T8020/T6000, `> 255` on T8110/Gen3, or `sid_scanout == sid_piodma`); or
  misaligned `vm-base`.
  - *Guard:* `asi_dcp_dynamic_hints_from_adt()` and
    `asi_dcp_board_synthesize_from_windows()` validate every required node,
    alignment, and cross-node invariant and fail closed on any violation.

### 2. Fail-Closed `NULL` Board Handling

- **F2.1 — Silent J813 masquerading via `board_or_default(NULL)`:** Passing
  `NULL` to any `*_ex` function in `AppleDisplayDirectCore` (`resources_validate_ex`,
  `root_slot_ex`, `arena_check_ex`, `probe_offset_allowed_ex`, `probe_init_ex`,
  `probe_collect_ex`) previously treated an unidentified Mac as J813 (wrong
  MMIO offsets, wrong SIDs 0/16/23, wrong DART format).
  - *Guard:* `board == NULL` fails closed in every `_ex` entrypoint
    (`ASI_DIRECT_ERR_ARGUMENT`, `UINT32_MAX`, `false`, zero MMIO reads).
    Legacy non-`_ex` J813 wrappers explicitly pass `&asi_dcp_board_j813`.
- **F2.2 — Silent J813 fallback in session core / platform:** `NULL` board in
  `asi_direct_gate_check_probe_ex`, `asi_direct_crashlog_locate_ex`,
  `J813sOpen`, `J813sInvalidate*`, `J813sDartErrors`, `AppleDisplayDirectOwnerResume`,
  and `AppleDisplayDirectScanoutCaps` fails closed with an explicit error status.

### 3. Dynamic Direct Timing Selection

- **F3.1 — Silent `2560x1664` J813 timing on non-laptop panels:** When
  `OwnerBoard == NULL` (or a dynamic board has `panel_width == 0`) and the
  active framebuffer does not match the 5 known laptop geometries, previously
  `AppleDisplay.c` returned `asi_disp_timing_j813_fixed()` (`2560x1664`).
  - *Guard:* `asi_disp_select_direct_timing()` routes unknown geometries to
    `asi_disp_timing_mu_rb(post_width, post_height, refresh_hz, out)` and fails
    closed (`ASI_DISP_ERR_RANGE`) on zero or out-of-range dimensions.

### 4. De-Hardcoded ProMotion / TimingElements Policy (`common/dcp/`)

- **F4.1 — Hardcoded `3024x1964` / `3456x2234` in `TimingModes` target FPS:**
  Panels such as iMac 4.5K (`4480x2520`) or future 120 Hz external/internal
  panels could not dynamically derive target FPS from firmware-advertised modes.
  - *Guard:* `asi_dcp_target_fps_from_modes()` inspects all valid advertised
    `TimingModes` matching `(width, height)` and selects 120 Hz when advertised
    and requested, 60 Hz when advertised, or the advertised native rate.
- **F4.2 — Hardcoded `3024x1964` / `3456x2234` in DCPEP swap timestamps:**
  Non-MBP 120 Hz panels were excluded while zero geometry was unchecked.
  - *Guard:* Swap timestamp eligibility keys on valid non-zero geometry and
    `refresh_hz == 120u` (or `SelectedMode.use_swap_timestamps` from parsed
    `TimingElements`), keeping 14"/16" MBP 120 Hz identical and 60 Hz clear.
- **F4.3 — Binary `panel_16` switch in `AppleDcpIomfbCore`:** `iomfb_cb_prop_end`
  could only parse `3456x2234` or `3024x1964`, dropping `TimingElements` for
  iMac 4.5K (`4480x2520`), Studio (`5120x2880`), 4K (`3840x2160`), and Air
  panels, while `struct asi_dcp_iomfb_client` size is pinned inside `AGXW_ADAPTER`.
  - *Guard:* Pack `uint16_t active_width, active_height` into the existing
    4-byte alignment padding after `enum asi_dcp_iomfb_fw fw` (zero struct size
    change!), expose `asi_dcp_iomfb_client_set_active_size()`, parse for the
    active size when set, and fall back to `(0, 0)` when a default parse finds
    no `3024x1964` entries. Remove the `3024x1964`/`3456x2234` literal whitelist
    in `AppleDisplayIomfbModeCore.c` while preserving exact `h_active == width &&
    v_active == height` validation.

## Verification

- Host + ASan/UBSan tests in `common/display/tests/run-host-tests.sh` and
  `common/dcp/tests/run-host-tests.sh` cover every failure mode above,
  including full binary ADT synthesis and T6000/T8112/T6020/T8122/T8140/T6050/T6051/T8152
  scenarios plus negative fail-closed checks.
- `drivers/AppleAgxWddm/tests/run-host-tests.sh`,
  `drivers/AppleAgxWddm/tests/AppleAgxWddmHandoverLayoutTests.py`,
  `tests/check-kernel-safety.py`, `tests/check-cross-repo-contracts.py`, and
  ARM64 WDK `AppleAgxWddm` build verify full cross-driver ABI & safety parity.
