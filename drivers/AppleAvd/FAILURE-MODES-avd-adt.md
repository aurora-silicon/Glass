# AppleAvd Live-ADT Multi-SoC Discovery & Fail-Closed Failure Modes

Hardware facts cross-checked against real M1–M6 ADT dumps (`adt-collection`) and Linux `drivers/media/platform/apple/avd/` (`avd-drv.c`, `avd-pm.c`, `avd-backend-queue.c`) + `arch/arm64/boot/dts/apple/`.

## Verified SoC Support Matrix

| SoC | ChipId | Backend / FW | DART | PMGR Bank / Offset | Status |
|---|---|---|---|---|---|
| M3 | `0x8122` | `avd_fw_v4_t0` (`0x01092000`) | `dart,t8110` | `pmgr[0] + 0x1F0` | Supported |
| M3 Pro | `0x6030` | `avd_fw_v4_t0` (`0x01092000`) | `dart,t8110` | `pmgr[0] + 0x490` | Supported |
| M3 Max | `0x6031` / `0x6034` | `avd_fw_v4_t0` (`0x01092000`) | `dart,t8110` | `pmgr[0] + 0x410` (+ 4 fabric parents) | Supported |
| M4 Pro | `0x6040` | `avd_fw_v5_t2` (`0x01094000`) | `dart,t8110` | `pmgr[0] + 0x170` (`ps_fab0_soc +0x168`, `HEVC_V5_HEADER`) | Supported |
| M4 Max | `0x6041` | `avd_fw_v5_t2` (`0x01094000`) | `dart,t8110` | `pmgr[0] + 0x170` (`ps_fab0_soc +0x168`, `HEVC_V5_HEADER \| NO_RECOVERY_RESET`) | Supported |
| M5 | `0x8142` | `avd_fw_v5_t2` (`0x01094000`) | `dart,t8110` | `pmgr[0] + 0x310` (`HEVC_V5_HEADER \| H264_MV_128`) | Supported (J813 exact parity) |
| M5 Pro / Max | `0x6050` | `avd_fw_v5_t2` (`0x01094000`) | `dart,t8110` | `pmgr[46] + 0x1D8` (`0x2380600000`, `ps_fab1_soc +0x1B0`, `HEVC_V5_HEADER \| H264_MV_128`) | Supported |
| M6 | `0x8152` | Kopsia Direct Host | `dart,gen3` | `pmgr2 PSD #50 (+0x3200)` | Supported |
| M1 (`0x8103`, `0x6000..0x6002`) | — | Needs `v2-t0`/`v3-t0` + `LSR` + `dart,t8020` | — | — | **Fail Closed** |
| M2 (`0x8112`, `0x6020..0x6022`) | — | Needs `v3-t1` + v3 ctrl offsets (`0x30/0x34/0x5c`) | — | — | **Fail Closed** |
| M3 Ultra (`0x6032`) | — | Dual-die unverified on Windows | — | — | **Fail Closed** |
| M4 (`0x8132`) | — | Needs `avd-fw-v5-t1` (`0x12000` IMEM/SRAM) | — | — | **Fail Closed** |
| A18 Pro (`0x8140`) | — | Needs `avd-fw-v5-t0` (7 FIFOs, sparse VP slots) | — | — | **Fail Closed** |
| M5 Ultra / unverified (`0x6051`, `0x6052`, unknown) | — | No verified ADT/DTS layout | — | — | **Fail Closed** |

## Enumerated Failure Modes

1. **AVD-F1 — Unsupported or Unknown Silicon Silently Aliases a Supported Profile:**
   - Any M1, M2, T8132, T8140, T6032, T6051, T6052, 0x0, or unknown `chip-id` must return `0u` / `APPLE_AVD_FAIL_UNSUPPORTED_SOC` -> `STATUS_NOT_SUPPORTED`.
2. **AVD-F2 — Incompatible DART Generation (`dart,gen3` on CM3 SoC or `dart,t8020`/`dart,t6000` on T8110 SoC):**
   - If `/arm-io/dart-avd*` advertises `dart,gen3` on a non-T8152 profile (where EL2 TLBI HVC contract is unverified), or `dart,t8020`/`dart,t6000` on a `dart,t8110` profile, or `dart,t8110` on T8152, resolution must fail closed with `APPLE_AVD_FAIL_DART_GEN_MISMATCH`.
3. **AVD-F3 — PMGR Generation Mismatch (`pmgr2` on PMGR1 SoC or `pmgr1` on T8152):**
   - A `pmgr2` ADT on a PMGR1 profile (or `pmgr1` on T8152 PSD #50) must never apply PMGR overrides and must fail closed with `APPLE_AVD_FAIL_PMGR_GEN_MISMATCH`.
4. **AVD-F4 — Multi-Bank PMGR Mis-Selection on T6050 (`pmgr[0]`/`pmgr[31]` vs `pmgr[46]`):**
   - T6050 places `ps_avd_sys` (`+0x1D8`) and enable-only fabric parent `ps_fab1_soc` (`+0x1B0`) inside `pmgr4` (`reg[46]`, `0x2380600000`), NOT `reg[0]` (`0x280600000`) and NOT `reg[31]` (`0x211150000`, CPU/ACC PMGR). Truncating PMGR banks or selecting the wrong bank writes to unrelated PMGR domains. `AppleAvdAdtCore` must select `reg[PmgrBankIndex]` directly from the raw `pmgr` `reg` property and fail closed (`APPLE_AVD_FAIL_PMGR_BANK_MISSING`) if the required bank is absent or untranslatable. Do not touch firmware-owned `ps_fab1_piogw` (`+0x1A0`).
5. **AVD-F5 — Shifted `/arm-io/ranges` Translation Regression:**
   - All sub-windows (`Code`, `Sram`, `Mbox`, `Ctrl`, `WrapCtrl`, `PioDma`), `DartBase`, and `PmgrBase` must translate dynamically from `/arm-io/ranges` rather than staying pinned to template constants.
6. **AVD-F6 — Unaligned, Undersized, or Overflowing Sub-Window Apertures:**
   - Unaligned AVD/DART addresses, aperture sizes `< APPLE_AVD_MIN_APERTURE_SIZE`, or sub-window offsets overflowing `uint64_t` / exceeding `AvdSize` must be rejected safely without corrupting profile bases.
7. **AVD-F7 — Bad `/arm-io/avd*` Compatible String:**
   - An `/arm-io/avd*` node carrying a non-`avd,*` compatible string must fail closed with `APPLE_AVD_FAIL_BAD_AVD_COMPAT`.
8. **AVD-F8 — J813 (`0x8142`) Exact Behavioral Parity:**
   - On `0x8142` (J813), every base, size, PMGR offset (`0x310`), DART size (`0x20000`), aperture (`0x01094000`), firmware (`v5-t2`), and quirk bitmask (`HEVC_V5_HEADER | H264_MV_128`) must remain 100% identical.
9. **AVD-F9 — Recovery Reset Hang on `APPLE_AVD_QUIRK_NO_RECOVERY_RESET` (T6041 M4 Max):**
   - On T6041 (and T8152), issuing a PMGR reset after a timeout hangs the fabric; `AvdResetAndRebootLocked` must honor `APPLE_AVD_QUIRK_NO_RECOVERY_RESET` for non-direct-host CM3 profiles as well by parking DART and failing closed without toggling PMGR reset.
