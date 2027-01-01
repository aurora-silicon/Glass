# Failure Modes — Wave 5C Multi-SoC Unification (AppleAgxWddm + AppleAne)

Every failure mode below is written before implementation and covered by
host / integration tests.

## 1. Dynamic `G17PrimaryPool` Sizing (`agxw_compute_g17_primary_pool_pages`)

- **P1 — Pro/Max 16" starvation**: `T6050`/`T6051` (M5 Pro/Max 16" `3456x2234`)
  or `T6040`/`T6041` (M4 Pro/Max) falling into a 128 MiB default instead of
  scaling to 384 MiB (`24576` 16 KiB pages).
- **P2 — J813 / J313 regression & U20 live-update break**: J813 (`2560x1664`,
  `gpu_gen=17`, `0x8142`, 16 GiB) deviating from `8192` pages (128 MiB,
  32 chunks) would reject U20 chunk handover from `0.1.994.0`; J313
  (`2560x1600`, `gpu_gen=13`, `0x8103`, 8 GiB) exceeding `4096` pages (64 MiB)
  would over-commit contiguous NonPaged RAM on 8 GiB machines.
- **P3 — 14" Pro/Max & G18 regression**: J514s (`3024x1964`, `0x6030`, 18 GiB)
  dropping below `24576` pages (384 MiB), or J804 (`3024x1964`, `gpu_gen=18`,
  `0x8152`, 16 GiB) dropping below `16384` pages (256 MiB).
- **P4 — 4.5K / 5K / 6K display starvation**: `4480x2520`, `5120x2880`, and
  `6016x3384` panels failing to scale up into the 320–384 MiB range.
- **P5 — High-RAM headroom**: >= 24 GiB and >= 32 GiB Macs failing to scale
  above the 16 GiB baseline for external-display / multi-swapchain workloads.
- **P6 — Unknown display or RAM inputs**: `width == 0 || height == 0` (desktop
  Mac mini / Studio or unprobed display) or `ram_bytes == 0` starving Pro/Max
  or G18+ Macs or returning `0`.
- **P7 — Overflow / chunk misalignment / handover ceiling breach**: Huge bogus
  dimensions overflowing `uint64_t`, returning a non-multiple of
  `AGXW_G17_PRIMARY_CHUNK_PAGES` (`256`), or exceeding
  `AGXW_G17_PRIMARY_PAGES_DESKTOP_MAX` (`24576`, preserving
  `AGXW_G17_PRIMARY_CHUNKS_MAX` in `handover-layout.json`).
- **P8 — 8 GiB low-RAM ceiling**: Low-RAM Macs (`<= 10 GiB` OS RAM) trying to
  allocate more than 192 MiB (`12288` pages) of contiguous NonPaged memory.
- **P9 — Non-monotonicity**: Larger display pixel area or larger system RAM
  producing a smaller primary pool for the same SoC tier and generation.

### 1b. U20 Live-Update Primary Pool Handover (`agxw_plan_g17_primary_pool_handover`, `agxw_g17_primary_pool_handle_alloc_oom`)

- **H1 — Exact-match handover regression**: Same-size handover (`hc == desktop`
  or `hc == desktop + video`) failing to adopt all `hc` chunks and `givenSlots`.
- **H2 — Live-update growth leak (`hc < desired_total`)**: Upgrading from a
  smaller pool (`0.1.994.0` `hc = 32` or `48`) to a dynamically larger pool
  (`48/64/96` desktop chunks on 24/32 GiB J813, J815, J704, or T6050)
  rejecting handover on exact-equality mismatch and permanently leaking
  128–192 MiB + own-slot WC chunks.
- **H3 — Live-update shrink/downgrade orphan (`hc > desired_total`)**:
  Downgrading or disabling VideoPlane when `hc > desired_total` dropping tail
  handed-over chunks instead of adopting all `hc <= AGXW_G17_PRIMARY_CHUNKS_MAX`
  chunks into `TotalChunks`/`TotalPages`.
- **H4 — Out-of-bounds handover count**: `hc == 0` or `hc > max_total_chunks`
  overflowing `pool->Raw[]` instead of refusing adoption.
- **H5 — Video-share growth OOM**: OOM at `chunk >= desktop_chunks` freeing
  handed-over chunks or orphaning handed-over chunks when `given_count > desktop_chunks`.
- **H6 — Desktop growth OOM after handover**: OOM at `given_count <= chunk < desktop_chunks`
  when `given_count >= min_desktop_chunks` failing `StartDevice` instead of
  freeing only `[given_count, chunk)` and gracefully falling back to
  `given_count` desktop chunks (`VideoShare = 0`).
- **H7 — Undersized handover or NULL handed-over slot**: OOM when
  `given_count < min_desktop_chunks` or `failed_chunk < given_count` falsely
  falling back instead of failing closed.
- **H8 — `TotalPages` / bitmap / `VideoShare` drift**: `TotalPages` diverging
  from `TotalChunks * 256` after shrink-adopt or OOM fallback.

## 2. Zero-Initialized `adapter->Identity` (`agxw_adapter_identity_init_unprobed`)

- **I1 — Bogus J414s/T6020 stamp on early failure**: `AddDevice` stamping
  `0x6020` / `G14` / `'S'` / `0x10` causes `KMTQAITYPE_UMDRIVERPRIVATE` to
  misreport J414s on another Mac when `StartDevice` fails early.
- **I2 — Invalid wire envelope before probe**: Leaving `magic`, `version`,
  `struct_size`, `contract_version`, or `submit_private_max_version` zeroed
  would produce a malformed ABI header before `StartDevice` and break
  `agxw_g17_params_identity_fill` / legacy measured-identity updates.
- **I3 — Pre-probe branding leakage or crash**: `agxw_gpu_architecture` or
  `agxw_adapter_name` crashing or reporting `G14S` on an unprobed identity
  (must report `L"AGX"` and `L"Apple Silicon AGX GPU"`).
- **I4 — Post-probe population**: `agxw_g17_params_identity_fill` populating an
  unprobed identity must leave a valid complete identity (`magic='AGXW'`,
  `params_blob_size=616`, measured `chip_id`/`gpu_generation`/`gpu_variant`).

## 3. Generalized `gpu_gen >= 18` Post-Office Mailbox (`agxw_unified_has_post_office_mailbox`)

- **M1 — Board-flag lockout**: Gating post-office forwarding on `IsJ804Unified`
  prevents M6 Pro/Max (`T606x`) and future G18+/G19+ SoCs from forwarding
  their `_CRS` post-office mailbox window.
- **M2 — False positive on G13–G17**: `gpu_gen < 18` must never treat extra
  resource memory as a post-office mailbox.
- **M3 — Malformed extra mailbox window**: `gpu_gen >= 18` with `NULL` extra
  resources, zero base, length `< 0x80` or `> 0x4000`, or non-128-byte
  alignment must report no post-office mailbox.
- **M4 — Valid G18+ resolution**: Valid `gpu_gen >= 18` extra `_CRS` window
  `[5]` must be admitted and resolve cleanly via
  `asi_dcp_resolve_mailbox_from_windows` for both J804 and shifted M6 Pro/Max
  addresses.

## 4. `AppleAne` ADT-First De-Pinning (`AppleAneAdtResolveProfileSoc`)

- **A1 — Hardcoded `_CRS` address pinning**: `AneHwConfigureFromResourcesEx`
  setting `dev->Profile` / `ProfilePinned` from hardcoded physical bases
  overrides live ADT discovery.
- **A2 — Unknown silicon leak**: Unsupported M1–M6 SoCs (`0x8103`, `0x8112`,
  `0x8122`, `0x8132`, `0x6040`, `0x6041`, `0x6050`, `0x6051`, `0x6060`,
  `0x9999`) with live ADT present must fail closed (`0` ->
  `STATUS_NOT_SUPPORTED`) even if `_CRS` engine base equals T8142
  (`0x420000000`) or `ane-type` is `0x210`.
- **A3 — Shifted MMIO bases**: Supported SoCs (`0x6030`, `0x6031`, `0x6034`,
  `0x8142`, `0x8152`) with shifted/relocated `_CRS` or ADT `/arm-io/ranges`
  must still select the exact live-ADT profile and MMIO bases.
- **A4 — Legacy `_CRS` fallback only when live ADT is unavailable**: When live
  ADT cannot be read (`adtAvailable == 0`), legacy `_CRS` bases resolve known
  SoCs while unknown bases fail closed (`0`).
- **A5 — J813 (`T8142`) exact parity**: Live ADT `0x8142` + `ane-type=0x210` +
  `_CRS 0x420000000` resolves identically to `g_ProfileT8142`.
- **A6 — Explicit unknown ADT `ane-type`**: Live ADT available with
  `chip-id == 0` and unknown `ane-type` fails closed instead of falling back to
  `_CRS`.
