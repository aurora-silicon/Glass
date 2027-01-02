# Glass Integration Suites & Bring-Up Records

This directory holds offline host/QEMU integration harnesses, Windows packaging/catalog assets, differential porting suites against Linux/Mesa, and archived Nov 2026 J813 bring-up design records.

At top level, [`j813_boot_replay.py`](j813_boot_replay.py) is a shared helper that extracts the production AGX3 boot path for host replays.

## (A) Active production harnesses & assets (9)

| Directory | Role |
| --- | --- |
| [`agx-native-d3d11/`](agx-native-d3d11/README.md) | Native Mesa D3D11 (`AuroraD3D11.dll`) paging and readback integration tests (Glass default D3D11 UMD). |
| [`j813-unified-power/`](j813-unified-power/README.md) | Unified AGX3/DCP stop, SoC sleep, and live-update handover (`HasDisplay=0/1`, v4) host E2E suite. |
| [`hardware/`](hardware/m2-pro/ans-nvme/README.md) | Target catalog `.cdf`/`.cmd`/`.ini`/ASL assets and WinPE recovery/install scripts (`hardware/m2-pro/`). |
| [`qemu/`](qemu/) | QEMU WinPE catalog-signing and offline ANS NVMe/wireless deployment helpers (`qemu/nvme/`, `qemu/wireless/`). |
| [`agx-wddm-multi-gpu/`](agx-wddm-multi-gpu/) | Multi-SoC AGX WDDM and RTKit host replay verification (`e2e_verify.py`, `rtkit-replay.py`). |
| [`agx-wddm-g18/`](agx-wddm-g18/) | G18G (`T8152` / M6) generator and differential verification against `reference.rs`. |
| [`adt-cross-device/`](adt-cross-device/) | Cross-device live-ADT parser and resource agreement verification (`e2e_verify.py`). |
| [`agx-wddm-g17-first-command/`](agx-wddm-g17-first-command/FAILURE-MODES.md) | Host E2E verifying first-command session opening and refusal handling. |
| [`agx-wddm-g17-helper-page/`](agx-wddm-g17-helper-page/FAILURE-MODES.md) | Host E2E verifying shader helper-page presence and UPDATE hold-bypass rules. |

## (B) Active differential & porting test suites (15)

| Directory | Role |
| --- | --- |
| [`agx-wddm-g17/`](agx-wddm-g17/README.md) | AGX3/G17 initialization graph generators (`generate*.py`) and 42-bit kernel UAT differential replay vs Linux `reference.rs`. |
| [`agx-wddm-g17-boot/`](agx-wddm-g17-boot/README.md) | Dual-ASC AGX3 firmware startup, wait-budget, cold restart, SoC sleep, and multi-SoC handover replay (`core/agxw_agx3_boot.c`). |
| [`agx-wddm-g17-compute/`](agx-wddm-g17-compute/README.md) | Compute translator and descriptor differential E2E vs Linux (`core/agxw_agx3_compute.{h,c}`). |
| [`agx-wddm-g17-compute-km/`](agx-wddm-g17-compute-km/README.md) | Compute kernel-mode wiring and TDR E2E against the firmware model. |
| [`agx-wddm-g17-encoders/`](agx-wddm-g17-encoders/README.md) | Render and SKSM descriptor encoders differential E2E vs Linux (`core/agxw_agx3_{render,sksm}.{h,c}`). |
| [`agx-wddm-g17-job/`](agx-wddm-g17-job/README.md) | Render job execution, stage-1 TIB, and triangle bundle replay (`core/agxw_agx3_job.c`). |
| [`agx-wddm-g17-paging/`](agx-wddm-g17-paging/README.md) | Production `DxgkDdiBuildPagingBuffer` QEMU TCG replay (`km/AppleAgxWddmPaging.c`). |
| [`agx-wddm-g17-params/`](agx-wddm-g17-params/README.md) | 616-byte `AGXW_ESC_GET_PARAMS` differential E2E vs Linux (`core/agxw_agx3_params.{h,c}`). |
| [`agx-wddm-g17-pmc/`](agx-wddm-g17-pmc/FAILURE-MODEL.md) | PMC memory/fabric floor replay (`core/agxw_agx3_pmc.c`). |
| [`agx-wddm-g17-refusal/`](agx-wddm-g17-refusal/) | Render refusal evidence E2E and offline `replay-refusal.py` tool (`core/agxw_agx3_refusal.c`). |
| [`agx-wddm-g17-render-start/`](agx-wddm-g17-render-start/FAILURE-MODEL.md) | G17 render start replay and `decode-ddi-journal.py` decoder. |
| [`agx-wddm-g17-ring/`](agx-wddm-g17-ring/README.md) | Generation-ring wrap E2E beyond 64 render generations. |
| [`agx-wddm-g17-translate/`](agx-wddm-g17-translate/README.md) | Render-command translator differential E2E vs Linux (`core/agxw_agx3_translate.{h,c}`). |
| [`agx-wddm-g17-va/`](agx-wddm-g17-va/README.md) | 42-bit client GPU-VA layout differential E2E vs Linux. |
| [`j813-paging-model/`](j813-paging-model/FAILURE-MODES.md) | Kernel memory model, refused-fence, flips, SetRootPageTable, and boot-2 paging verification suites. |

## (C) Historical Nov 2026 J813 bring-up records & superseded candidates (18)

> [!NOTE]
> The directories below preserve engineering history and intermediate milestone
> candidates from the Nov 2026 J813 bring-up (pre-FULL closures, retired
> standalone `AppleDisplay.sys` / `ACPI\AURA8180` / `ACPI\AURA8170` splits, and
> Triton-as-primary milestones). On `unified-windows` HEAD, `AppleAgxWddm.sys`
> (`0.1.999.0`, `AgxwStartMode=2`) ships unified display+render across M1–M6
> with native Mesa `AuroraD3D11.dll` + ARM64X `AuroraD3D12.dll` as default.

| Directory | Historical milestone |
| --- | --- |
| [`agx-wddm-profile/`](agx-wddm-profile/README.md) | Early inert J813 diagnostic profile slice (`CAPS_PROBE` only; "J813 FULL must remain refused"). |
| [`agx-wddm-query-allocation/`](agx-wddm-query-allocation/README.md) | Candidate `0.19.22.0` introducing `AGXW_ESC_QUERY_ALLOCATION` (op 4). |
| [`agx-wddm-g17-first-compute/`](agx-wddm-g17-first-compute/README.md) | Candidate `0.19.23.0` cold compute owner before graphics render. |
| [`agx-wddm-g17-shared-aperture/`](agx-wddm-g17-shared-aperture/README.md) | Candidate `0.19.24.0` shared non-primary direct-aperture milestone. |
| [`agx-wddm-g17-target-lifecycle/`](agx-wddm-g17-target-lifecycle/README.md) | Candidate `0.19.25.0` retained target geometry lifecycle. |
| [`agx-runtime-bridge/`](agx-runtime-bridge/README.md) | Offline J813 runtime-device bridge candidate. |
| [`j813-display-record-flush/`](j813-display-record-flush/README.md) | `0.20.3.0` owner display-record registry flush check. |
| [`j813-embedded-owner/`](j813-embedded-owner/README.md) | Reversible embedded J813 display resource ownership and quiesce milestone. |
| [`j813-native-triton/`](j813-native-triton/README.md) | `0.19.23.1` offline registered Triton D3D11 UMD candidate. |
| [`j813-no-producer/`](j813-no-producer/) | Pre-lift no-producer submit/present refusal harness. |
| [`j813-present-recopy/`](j813-present-recopy/) | Early J813 present recopy/slicer bring-up harness. |
| [`j813-primary-ownership/`](j813-primary-ownership/README.md) | Pre-activation v6 primary write-set ownership, 128 MiB pool, and bounded CPU producer gate. |
| [`j813-primary-runtime/`](j813-primary-runtime/README.md) | Triton primary resource reopen and standard-linear create candidate. |
| [`j813-primary-scanout/`](j813-primary-scanout/README.md) | `0.8.7.0` standalone external scanout v3 backend candidate. |
| [`j813-umd-rebuild/`](j813-umd-rebuild/FAILURE-MODEL.md) | Nov 2026 Triton/DXVK/Mesa deterministic rebuild & audit failure model. |
| [`j813-umd-timestamps/`](j813-umd-timestamps/) | Mesa `AGXW_ESC_GET_TIME` consumer check. |
| [`j813-unified-display/`](j813-unified-display/README.md) | Nov 2026 unified J813 resource/embedded-owner milestone ("FULL closed"). |
| [`triton-foreground/`](triton-foreground/README.md) | Triton foreground and backend lifecycle bring-up suite. |
