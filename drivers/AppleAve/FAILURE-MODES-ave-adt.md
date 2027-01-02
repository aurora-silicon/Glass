# AppleAve Live-ADT Multi-SoC Discovery & Fail-Closed Failure Modes

Hardware facts cross-checked against real M1–M6 ADT dumps (`adt-collection`) and Linux `drivers/media/platform/apple/ave/` (`ave-drv.c`, `ave-layout.c`, `ave-fw.c`, `ave.h`) + `arch/arm64/boot/dts/apple/`.

## Verified SoC Support Matrix

| SoC | ChipId | Engines | Coproc Regs | DART | FW Layout / Policy | Status |
|---|---|---|---|---|---|---|
| M3 | `0x8122` | `ave` (1) | `6070` | `dart,t8110` (dual) | `26B123` (`CRC 0x918d70d3`), `MboxIdleOff=0x38`, `{17,17}` | Supported |
| M3 Pro | `0x6030` | `ave` (1) | `6070` | `dart,t8110` (dual) | `26B123`, `MboxIdleOff=0x38`, `3 fabric parents` | Supported |
| M3 Max | `0x6031` / `0x6034` | `ave0`, `ave1` (2) | `6070` | `dart,t8110` (dual) | `26B123` (`CRC 0xd9f7ebdf`), `MboxIdleOff=0x38` | Supported |
| M4 Pro | `0x6040` | `ave0` (1) | `v40` | `dart,t8110` (dual) | `9003.78.0` (`CRC 0x68d5f9f6`, `TextBootWordOff=0x4224`), `ps_fab0_soc +0x168`, `MboxIdleOff=0`, `{27,25}` | Supported |
| M4 Max | `0x6041` | `ave0` (1; `ave1` unverified PMGR) | `v40` | `dart,t8110` (dual) | `9003.78.0` (`CRC 0x9a080cad`, `TextBootWordOff=0x4224`), `ps_fab0_soc +0x168`, `MboxIdleOff=0`, `{27,25}` | Supported |
| M5 | `0x8142` | `ave` (1) | `v40` | `dart,t8110` (dual) | Strict `26A428` (`0x8a3784bd`) / `26B123` (`0x24eb4625` + `FrameControl`), `MboxIdleOff=0x118` | Supported (J813 exact parity) |
| M5 Pro / Max | `0x6050` | `ave0`, `ave1` (2; `ave1` optional on Pro) | `v40` | `dart,t8110` (dual) | Strict `26A428` (`0x87279429`) / `26C5035` (`0xc25b4ddb`), `pmgr[46]` (`0x2380600000`), `ps_fab0_soc +0x1A8` / `ps_fab2_soc +0x1B8`, `MboxIdleOff=0x118`, `{28,28}` | Supported |
| M6 | `0x8152` | `ave` (1) | `v40` | `dart,gen3` (single) | Stage-2 denied `__TEXT` -> `26B123`, PMGR2 PSD #51, `MboxIdleOff=0x118` | Supported |
| M1 (`0x8103`, `0x6000..0x6002`) | — | — | — | `dart,t8020`/`t6000` | Needs `6070.11.1` wire ABI (unsupported) | **Fail Closed** |
| M2 (`0x8112`, `0x6020..0x6022`) | — | — | — | `dart,t8110` | Needs `6070.11.1` wire ABI (unsupported) | **Fail Closed** |
| M3 Ultra (`0x6032`) | — | — | — | — | Multi-die unverified | **Fail Closed** |
| M4 (`0x8132`) | — | — | — | — | Not in Linux `ave_of_match` (unverified boot IDs/mbox idle) | **Fail Closed** |
| A18 Pro (`0x8140`), M5 Ultra (`0x6051`/`0x6052`), unknown | — | — | — | — | Unverified on Windows | **Fail Closed** |

## Enumerated Failure Modes

1. **AVE-F1 — Unsupported or Unknown Silicon Silently Aliases a Supported Profile:**
   - Any M1, M2, T6032, T8132, T8140, T6051, T6052, 0x0, or unknown `chip-id` must return `0u` / `NULL` engine profile -> `STATUS_NOT_SUPPORTED`.
2. **AVE-F2 — Incompatible DART Generation (`dart,gen3` on T8110 SoC or `dart,t8020`/`dart,t6000` on any SoC):**
   - `/arm-io/dart-ave*` compatible must match `desc->ExpectedDartGen` when present. Any mismatch (e.g., `dart,gen3` on a non-T8152 chip or `dart,t8020`/`dart,t6000` on an M3/M4/M5 chip) must fail closed with `APPLE_AVE_FAIL_DART_GEN_MISMATCH`.
3. **AVE-F3 — PMGR Generation Mismatch & Multi-Bank Resolution Past Bank 16 (`T6050` `pmgr[46]`):**
   - `T6050` places `ps_venc0_sys` (`+0x1C0`, enable-only fabric parent `ps_fab0_soc +0x1A8`) and `ps_venc1_sys` (`+0x1F0`, enable-only fabric parent `ps_fab2_soc +0x1B8`) in `pmgr4` (`reg[46]`, `0x2380600000`), NOT `reg[0]` (`0x280600000`) and NOT `reg[31]` (`0x211150000`, CPU/ACC PMGR). `AppleAveAdtCore` must carry explicit `PmgrBankIndex`, fail closed (`APPLE_AVE_FAIL_PMGR_BANK_MISSING`) when a required non-zero bank cannot be translated, never fall back to `pmgr[0]` when `PmgrBankIndex > 0`, and fail closed on `pmgr1`/`pmgr2` mismatch even when `ValidMask == 0`.
4. **AVE-F4 — Scattered `SocId == 0x8152u / 0x8142u / 0x6030u / 0x6031u` Conditionals:**
   - All per-SoC behavior (`TextStage2Denied`, `FwLayoutPolicy`, `RequireKnownLayout`, `TextBootWordOff`, `MboxIdleOff`, `EngineCount`) must be driven strictly by declarative profile fields and pure-C helpers (`AppleAveAdtResolveFwLayout`), eliminating every raw `SocId` branch in `AppleAve.c`.
5. **AVE-F5 — `MboxIdleOff == 0` Clobbering Mailbox Register +0x0:**
   - On `T6040` / `T6041`, `MboxIdleOff == 0u` (no SVE idle clear register); writing `AveWrite32(Mbox, 0u, 0u)` would clobber mailbox offset 0. Boot code must skip idle clearing whenever `MboxIdleOff == 0u`.
6. **AVE-F6 — Unknown / Corrupted Firmware Image on Strict-CRC SoCs (`T8142`, `T6050`, `T6040`/`T6041`):**
   - On strict-policy profiles (`RequireKnownLayout == 1`), an unrecognized `__TEXT` CRC must resolve to `APPLE_AVE_LAYOUT_UNKNOWN` and fail closed (`STATUS_NOT_SUPPORTED`) before powering on or booting the coprocessor.
7. **AVE-F7 — Single-DART Preservation on Gen3 (`T8152`):**
   - Even if `/arm-io/dart-ave` lists a second `reg[]` entry on `T8152`, `Dart1Base` must remain `0ULL` so the single-DART Gen3 path never maps a spurious second DART.
8. **AVE-F8 — Optional Second Engine (`ave1`) on Pro vs Max SKUs (`T6031`, `T6050`):**
   - `T6050` M5 Pro (`k114s`/`k116s`) has only `ave0`, whereas `T6050` M5 Max (`j716c`) has `ave0` + `ave1`. Skipping `ave1` when its ADT segments are absent must leave `ave0` healthy without failing `PrepareHardware`.
9. **AVE-F9 — J813 (`0x8142`) Exact Behavioral Parity:**
   - On `0x8142` (J813), every MMIO base, PMGR domain (`0x298, 0x8000..0x8020`), dual DART (`0x281080000`, `0x2810A0000`), `MboxIdleOff = 0x118`, `CandPairs`, strict CRC policy (`26A428` + `26B123` `FrameControl`), and KMDF/LPAC contract must remain 100% identical.
