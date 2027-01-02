# Failure Modes — Wave 6A Unified Resource Parser Consolidation & `ACPI\AURA6034` Cleanup

Every failure mode below is documented before implementation and covered by
host / integration / cross-repo verification.

## 1. Unified Profile-Driven Resource Parsing (`core/agxw_unified_resources.{h,c}`)

- **RP1 — Window-count / ASC-shape / IRQ-cap drift**:
  - Single-ASC profiles (J313, J514s, J516c, T8112, T6000/1/2, T6020/1/2,
    T8122, T8132, T6040/1) accepting a 17th pool entry or > 2 IRQs, or
    misclassifying MMIO count (must be 2 MMIO + 7 Cacheable DRAM carveouts +
    7 display MMIO = 16 entries, 0..2 IRQs).
  - Dual-ASC non-post-office profiles (J813, J704, T8140, T6050/T6051)
    rejecting a valid 16-entry or 17-entry (optional WriteCombining GPU local
    pool) layout, or admitting 18 entries or > 3 IRQs.
  - G18+ post-office profiles (J804 T8152, M6 Pro/Max T606x, future G19+)
    admitting 16/17-entry lists or > 3 IRQs instead of requiring exactly 22
    memory descriptors (3 GPU MMIO + 6 Cacheable DRAM carveouts + 7 display
    MMIO + 6 subpage post-office/PSD MMIOs) and 0..3 IRQs.
- **RP2 — J813 / J704 DATA firmware-pair & RAM-overlap parity drift**:
  - Rejecting valid 25G76 `(0x134000, 0x130000)`, 26B123 `(0xc0000, 0xb4000)`,
    or 26C62 `(0xc0000, 0xb8000)` GFX/GFX1 `__DATA` pairs, or admitting a mixed
    pair (e.g. 26B123 GFX + 25G76 GFX1, which must fail with `-3`).
  - Calling `overlap()` on pinned MMIO/display ranges for pinned boards
    (must check OS RAM overlap strictly on DRAM carveouts + optional pool:
    6 calls for 16-entry J813, 7 calls for 17-entry J813, 7 calls for
    J516c/J514s/J313).
- **RP3 — Pinned single-ASC board contract drift (J313, J514s, J516c)**:
  - Admitting wrong pinned SGX/ASC MMIO bases or sizes, wrong display board
    windows, reordered display windows, wrong exact firmware segment sizes
    (`text`/`data`/`shared_ro`), or out-of-OAS DRAM (`[32 GiB, 1 TiB)` on
    40-bit J313 vs `[1 TiB, 4 TiB)` on 42-bit J514s/J516c).
- **RP4 — G18+ post-office & subpage validation drift (J804, T606x)**:
  - Hardcoding J804 PAs and breaking shifted non-J804 T8152 or M6 Pro/Max
    (T606x) `_CRS` vectors.
  - Admitting misaligned/undersized/oversized subpage post-office mailboxes
    (128 B aligned, `[0x80, 0x4000]`) or PSD windows (256 B aligned,
    `[0x100, 0x4000]`), undersized SGX (`< 16 MiB`), oversized DATA
    (`> 4 MiB`), zero base, pairwise overlap, or OS RAM overlap on any of the
    22 windows.
- **RP5 — T6050 / T6051 & generic multi-SoC drift**:
  - Rejecting valid shifted non-J813 16-entry or 17-entry (WC 32 MiB..1 GiB
    local pool) layouts on T6050/T6051, or admitting misaligned/wrong-flags/
    out-of-OAS/RAM-overlapping pools or carveouts on any M1–M6 multi-SoC
    profile.
- **RP6 — Partial output leakage on refusal**:
  - Leaving non-zero data in `out`, `local_pool_out`, `has_local_pool_out`,
    or `extra_out` when any validation check fails or an argument is invalid.
- **RP7 — Unified CM_RESOURCE_LIST walk parity**:
  - `agxw_unified_resource_walk_profile` diverging on device-private skipping,
    0..3 interrupt counting, `> 3` interrupt refusal, `partials > 64` cap,
    truncated buffer refusal, bad start (`0` or `> INT64_MAX`), or memory count
    bounds (`16..17` standard vs exact `22` post-office).

## 2. Board-Flag Retirement & Live-Update Handover Safety

- **BF1 — Unified expected-profile regression**:
  - Retiring `Adapter->IsJ516cUnified`, `Adapter->IsJ313Unified`, and
    `Adapter->IsJ804Unified` must preserve `AgxwUnifiedExpectedProfileId`
    returning `Adapter->UnifiedProfileId` for every admitted unified profile
    (all unified IDs are non-zero), falling back to `AGXW_PROFILE_J813` only
    when `UnifiedProfileId == 0` (legacy model fixtures) and `AGXW_PROFILE_G14`
    when `Adapter == NULL`.
- **BF2 — G18+ IRQ mailbox capability lockout**:
  - `AgxwIsG18gAdapter` gating on `AGXW_PROFILE_J804` instead of
    `agxw_profile_uses_post_office(Adapter->HardwareProfile)` locks out M6
    Pro/Max (`T606x`) and future G18+/G19+ SoCs from ASCWrap-v8 post-office
    IRQ draining.
- **BF3 — `AGXW_ADAPTER` offset / handover layout break**:
  - Removing the three legacy `BOOLEAN` flags kept all
    `_Static_assert(FIELD_OFFSET(AGXW_ADAPTER, ...))` intact and kept
    `AppleAgxWddmHandoverLayoutTests.py` passing (at Wave 6A: `version 3, 359
    definitions`; on `unified-windows` HEAD, `AGXW_HANDOVER_VERSION` is now
    `4` with `361` types in `tests/handover-layout.json`).

## 3. Orphan `ACPI\AURA6034` Removal & `DriverVer` Monotonicity

- **INF1 — Cross-repo `mu-glass-hwid` error**:
  - `AppleAgxWddm.inx` matching orphan `ACPI\AURA6034` (which Mu never
    publishes; T6034 uses `ACPI\AURAAGX0` + `_CID "AURA6031"` and resolves
    `chip-id = 0x6034` -> `AGXW_PROFILE_J516C` via live ADT) fails
    `tests/check-cross-repo-contracts.py`. Removing `ACPI\AURA6034` from
    `AppleAgxWddm.inx` and `AppleAgxWddmUnified.c` must restore `errors=0`
    while keeping T6034 live-ADT profile selection intact.
- **INF2 — Non-monotonic `DriverVer`**:
  - `AppleAgxWddm.inx` `DriverVer` advanced strictly monotonically from
    `01/01/2027,0.1.996.0` to `01/01/2027,0.1.997.0` in Wave 6A (and is now
    `01/01/2027,0.1.999.0` on `unified-windows` HEAD).
