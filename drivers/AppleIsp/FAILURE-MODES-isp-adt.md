# AppleIsp Live-ADT Multi-SoC Discovery & Fail-Closed Failure Modes

Hardware facts cross-checked against real M1–M6 ADT dumps (`adt-collection`) and Linux `drivers/media/platform/apple/isp/` (`isp-drv.c`) + existing Windows backends (`AppleIsp.c`, `AppleIspDirect.c`, `AppleIspT6031.c`, `AppleIspT6050.c`, `AppleIspT8142.c`, `AppleIspT8152.c`).

## Verified SoC Support Matrix

| SoC | ChipId | ADT `/arm-io/isp*` Compatible | ADT `/arm-io/dart-isp*` Compatible | Backend Route | Status |
|---|---|---|---|---|---|
| M2 Pro (J414s) | `0x6020` | `isp,h13-generic` | `dart,t8110` | `LEGACY_T6020` (exact 8-window `_CRS` via `ntasi_isp_t6020_legacy_allowed`) | Supported |
| M3 Pro | `0x6030` | `isp,t8101` / `isp,h13-generic` | `dart,t8110` | `DIRECT_T6030` (`>=9` `_CRS` windows) | Supported |
| M3 Max | `0x6031` / `0x6034` | `isp,h13-generic` | `dart,t8110` | `DIRECT_T6031` / `DIRECT_T6034` (`>=9` `_CRS` windows) | Supported |
| M5 (J813 / J815 / J704) | `0x8142` | `isp,isp-generic-ex` | `dart,t8110` | `DIRECT_T8142` (resource-less or matching `_CRS[0]`) | Supported (J813 exact parity) |
| M5 Pro / Max (J714s) | `0x6050` | `isp,isp-generic-ex` | `dart,t8110` | `DIRECT_T6050` (`AppleIspT6050.c`, resource-less or matching `_CRS[0] == 0x580000000`) | Supported (J714s parity) |
| M6 (J804) | `0x8152` | `iop-isp,ascwrap-v8` | `dart,gen3` | `T8152` (`16` `_CRS` windows) | Supported |
| M1 (`0x8103`, `0x6000..0x6002`) | — | `isp,h13-generic` / none | `dart,t8020` / `dart,t6000` | — | **Fail Closed** |
| M2 non-T6020 (`0x8112`, `0x6021`, `0x6022`) | — | `isp,h13-generic` / none | `dart,t8110` | — | **Fail Closed** |
| M3 base (`0x8122`), M3 Ultra (`0x6032`) | — | `isp,h13-generic` / none | `dart,t8110` | — | **Fail Closed** |
| M4 family (`0x8132`, `0x6040`, `0x6041`) | — | `isp,isp-generic-1` | `dart,t8110` | Unverified `ISP_GEN_T6040` DSID/heap/sensor | **Fail Closed** |
| A18 Pro (`0x8140`), M5 Ultra (`0x6051`, `0x6052`) | — | `isp,isp-generic-ex` | `dart,t8110` | Unverified DSID/heap/PMGR/setfile | **Fail Closed** |
| Desktop / Headless Mac (no `/arm-io/isp*` node) | any | absent | absent | — | **Fail Closed** |

## Enumerated Failure Modes

1. **ISP-F1 — Unsupported M1–M6 SoC Matches Legacy `_CRS` PA Detection Without Checking Live ADT:**
   - Previously `AppleIspT6030Detect`, `AppleIspT6031Detect`, and `AppleIspT8142Detect` accepted a matching `_CRS[0]` physical base without verifying live ADT `chip-id`. An unsupported SoC with a colliding or spoofed `_CRS[0]` must fail closed (`APPLE_ISP_ADT_FAIL_UNSUPPORTED_SOC` -> `STATUS_NOT_SUPPORTED`).
2. **ISP-F2 — Desktop / Headless Chassis Missing `/arm-io/isp*` Node:**
   - On Mac mini / Mac Studio / Mac Pro ADTs with no `/arm-io/isp` or `/arm-io/isp0` node (even on a supported chip family such as `0x8152` J873g or `0x6031` desktop), live-ADT discovery must fail closed (`APPLE_ISP_ADT_FAIL_NO_ISP_NODE` -> `STATUS_NOT_SUPPORTED`) instead of mapping non-existent ISP MMIO.
3. **ISP-F3 — Incompatible DART Generation (`dart,gen3` on non-T8152 or `dart,t8020`/`dart,t6000` on any backend):**
   - `T8152` requires `dart,gen3`; all other supported backends require `dart,t8110`. Any mismatch (including `dart,gen3` on an unverified future SoC or `dart,t8020`/`dart,t6000` on M1) must fail closed (`APPLE_ISP_ADT_FAIL_DART_GEN_MISMATCH`).
4. **ISP-F4 — Incompatible `/arm-io/isp*` Compatible String:**
   - `0x8152` requires `iop-isp,ascwrap-v8`; `0x8142` and `0x6050` require `isp,isp-generic-ex`; `0x6030` requires `isp,t8101` or `isp,h13-generic`; `0x6031`/`0x6034`/`0x6020` require `isp,h13-generic`. Any mismatch must fail closed (`APPLE_ISP_ADT_FAIL_COMPAT_MISMATCH`).
5. **ISP-F5 — `_CRS` Physical Base or Window-Count Conflict Against Live ADT:**
   - On `T6030`/`T6031`/`T6034`, `<9` `_CRS` memory windows or a `_CRS[0]` base conflicting with live-ADT translated `IspCoprocPa` must fail closed (`APPLE_ISP_ADT_FAIL_CRS_MISMATCH`).
   - On `T8152`, `crsMemCount != 16` must fail closed (`APPLE_ISP_ADT_FAIL_CRS_MISMATCH`).
   - On `T8142` and `T6050`, a non-empty `_CRS` whose `_CRS[0]` disagrees with live-ADT `IspCoprocPa` (or canonical default `0x4a0000000` / `0x580000000`) must fail closed (`APPLE_ISP_ADT_FAIL_CRS_MISMATCH`), while resource-less `ACPI\AURAISP0` (`crsMemCount == 0`) succeeds when live ADT confirms `0x8142` / `0x6050` + `isp,isp-generic-ex` + `dart,t8110`.
6. **ISP-F6 — Legacy T6020 (`ntasi_isp_t6020_legacy_allowed`) Preservation:**
   - Legacy `0x6020` J414s must continue enforcing the exact 8-window `_CRS` signature and minimum lengths via `ntasi_isp_t6020_legacy_allowed`, failing closed on any short/extra/mismatched window or non-`0x6020` chip ID.
7. **ISP-F7 — Resource-Less Boot Without Live ADT Must Fail Closed:**
   - When live ADT is unavailable (`adtAvailable == 0` or `chipId == 0`) and `_CRS` provides 0 memory windows, resolution MUST fail closed rather than guessing `T8142` or `T6050`.
8. **ISP-F8 — Live-ADT Shifted `/arm-io/ranges` Translation for T8142 / T6050 MMIO/DART/DAPF:**
   - `AppleIspAdtQueryMmio` must dynamically translate `/arm-io/isp*` `reg[]`, `/arm-io/dart-isp*` `reg[0..2]` + `reg[5]` (DAPF), and `/arm-io/pmgr` through `/arm-io/ranges` so shifted ranges resolve without hardcoded constants, while rejecting unaligned/undersized windows safely.
9. **ISP-F9 — J813 (`0x8142` FaceTime Camera) Exact Parity:**
   - On `0x8142` (J813), `DIRECT_T8142` must resolve identically whether enumerated resource-less (`ACPI\AURAISP0`) or with J813 `_CRS`, yielding exact addresses (`Coproc=0x4a0000000`, `Pmgr=0x380700000`, `Dart[0..2]=0x4a28c0000/0x4a28e0000/0x4a2900000`, `Dapf=0x4a28d0000`) and zero behavioral change for Desk View, 60 fps, ANE MLVNR, and setfile selection.
