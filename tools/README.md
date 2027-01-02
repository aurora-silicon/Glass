<!-- SPDX-License-Identifier: MIT -->
# Glass Tools

Host-side cross-build, signing, packaging, firmware extraction, hardware
bring-up diagnostics, telemetry decoding, and WinPE/ramdisk tooling for
`aurora-silicon/Glass`.

## Driver CLI & Mac SKU Profiles

- [`tools/driver`](driver) — unified driver entry point supporting:
  - `tools/driver list` — show supported `build`, `package`, `verify`, and `test` targets.
  - `tools/driver build <driver> [args...]` — cross-build one driver on macOS (or report WDK-only drivers).
  - `tools/driver package <driver> [args...]` — build and stage a driver package.
  - `tools/driver verify <driver> [args...]` — verify a staged driver package.
  - `tools/driver test <driver|all> [args...]` — run host tests (`all` runs `tests/run-platform-host-tests.sh`).
  - `tools/driver sign [args...]` — alias for `tools/internal/driver/batch-sign-and-catalog.py`.
  - `tools/driver profile {list,show,build,sign}` — list, inspect, cross-build, or batch-sign declarative Apple Silicon Mac SKU driver sets.
- [`tools/profiles/`](profiles/) — declarative catalog of **60 Apple Silicon Mac SKUs** across **21 SoC families** (`M1`–`M6` + `A18 Pro`) in `families.json` and `skus.json`. See [`docs/mac-sku-profiles.md`](../docs/mac-sku-profiles.md).

## Bring-Up Diagnostics & Hardware Validation Reports

- [`tools/glass-bringup-doctor.ps1`](glass-bringup-doctor.ps1) — unified multi-Mac (M1–M6) Windows 11 ARM64 bring-up diagnostic script (zero hardcoded Mac models, redacted by default, schema-v1 UTF-8 JSON output).
  - Checks SMBIOS/ACPI identity, memory/carveout budget, PnP problem devices, Display/GPU (`AppleAgxWddm` — including checking that the reported `oem*.inf` still exists under `%SystemRoot%\INF` so stale versions from offline driver removal are flagged as `WARN`), NVMe/storage dirty state & boot-start configuration, networking/Wi-Fi IRQ health, Audio/`AuroraSpeakerGuard`, platform subsystems (`AppleCpuFreqPep`, input, USB/Type-C, SMC, media codecs), and event-log stability/power states.
  - Parameters: `-OutJson <path>`, `-Strict`, `-AllowProblemIds <patterns[]>`, `-SummaryOnly`, `-EventWindowHours <1..720>` (default `24`), `-SinceBoot`, `-SystemDrive <drive>`, `-IncludeSerial`, `-GlassCommit`, `-AuraCommit`, `-MuCommit`, `-MesaCommit`, `-Notes`.
- [`tools/glass-hw-row.py`](glass-hw-row.py) — zero-dependency Python 3 defense-in-depth redactor, verdict recomputer, Markdown `**Tested:**` hardware-validation row/table renderer, and baseline-vs-candidate regression differ for `glass-bringup-doctor.ps1` JSON reports.
  - Key flags: `--baseline <json> --candidate <json>`, `--format {row,table,json}` (default `row`), `--out <path>`, `--strict`, `--reject-leaks`, `--ram-regression-mib <MiB>`, `--glass`, `--aura`, `--mu`, `--mesa`.

## Root Devnode Installer

- [`tools/root-devnode/`](root-devnode/) — idempotent zero-CRT Windows ARM64 SetupAPI root-device creator and driver binder (`ensure-root-devnode.c`, cross-built and signed on macOS by `build-macos.sh [--unsigned]` into `aurora-ensure-root-devnode.exe`).
  - Usage on Windows: `aurora-ensure-root-devnode.exe <ROOT\HardwareId> <InfPath> [Description]`.
  - Fails closed on enumeration or property-query errors so duplicate `ROOT\*` devnodes are never created, and rolls back newly created devnodes via `DIF_REMOVE` if `UpdateDriverForPlugAndPlayDevicesW` fails (pre-existing devnodes are left intact).

## Per-Mac Firmware & Calibration Extractors / Stagers

No proprietary Apple firmware or calibration data is shipped in this repository.
These tools extract machine-matched blobs locally on macOS or stage them on
Windows:

- [`tools/extract-j704-wireless-from-macos.py`](extract-j704-wireless-from-macos.py) — sudo-free macOS extractor for J704 (MacBook Pro M5, `Mac17,2`, `apple,linosa`) BCM4388 Wi-Fi + Bluetooth firmware, unit-specific RF calibration blobs, schema-2 `manifest.json`, `wireless-machine-config.json`, and `apply-wireless-config.ps1` (pure-byte writes, no macOS xattrs / `._*` AppleDouble files).
  - Flags: `--output DIR` (required), `--store-root DIR` (default `/usr/share/firmware`), `--device-root NT_PATH` (default `\??\C:\NTASI\wireless`), `--mac MAC`, `--factory-mac`, `--country ISO2`, `--antenna-sku SKU`.
- [`tools/validate-apple-bcm-wireless-firmware.py`](validate-apple-bcm-wireless-firmware.py) — validates a locally extracted schema-2 Apple Silicon BCM4388 wireless manifest and file SHA-256 digests (`[--root DIR] [--device-root NT_PATH] manifest`).
- [`tools/extract-j704-mesa-calibration.py`](extract-j704-mesa-calibration.py) — sudo-free macOS extractor reading `/System/Volumes/Hardware` factory data and live IODeviceTree to produce SEP SBIO-ready combined FDR3 DER records `msrk-j704.bin` and `mesacal-j704.bin` (`-o/--output DIR`, `[--factory-dir DIR]`).
- [`tools/stage-aurora-vendorfw.ps1`](stage-aurora-vendorfw.ps1) — Windows script verifying `vendorfw\firmware.tar` + `manifest.txt` (USTAR checksums, NTFS path safety, SHA-256 digests) and atomically staging into `C:\Windows\System32\drivers\aurora-firmware\` while preserving Touch ID / keep-list files.
  - Parameters: `-VendorFwDir`, `-EspVolumeGuid`, `-Destination`, `-VerifyOnly`, `-ProvisionCentauriHash`, `-AutoProvisionCentauriHash`, `-CentauriModel`, `-KeepList`.
- J414s wireless helpers: `make-j414s-wireless-device-manifest.py`, `stage-j414s-wireless-firmware.py`, `wireless_handoff_preflight.py`.

## Signing, Packaging, Partner Center CAB & PE Verification (`tools/internal/driver/`)

- [`tools/internal/driver/build-partner-center-cab.py`](internal/driver/build-partner-center-cab.py) — pure-Python MS-CAB v1.3 packager and verifier for Microsoft Partner Center ARM64 driver submissions (strict INF/PE/HVCI W^X checks, optional `--strip-test-sigs`, `--tier {tier1,all}`, `--sku`, `--symbols-zip`, `--ddf`, `--verify`, `--extract-dir`). See [`FAILURE-MODES-partner-center-cab.md`](internal/driver/FAILURE-MODES-partner-center-cab.md).
- [`tools/internal/driver/batch-sign-and-catalog.py`](internal/driver/batch-sign-and-catalog.py) — single-pass batched ARM64 signing and catalog generator (also invoked via `tools/driver sign` and `tools/driver profile sign`). Embed-signs PEs on macOS via parallel `osslsigncode`, builds `.cat` files in one WinPE QEMU (or local `makecat`) pass without ever exposing private keys to QEMU, signs `.cat` files on macOS, and verifies every package with `verify-catalog-hashes.py`.
- [`tools/internal/driver/verify-windows-arm64-pe.py`](internal/driver/verify-windows-arm64-pe.py) — ARM64 PE header gate (`--kind {console,native} --receipt PATH artifact`).
- [`tools/internal/driver/sku_profiles.py`](internal/driver/sku_profiles.py) — profile loader and parallel builder backing `tools/driver profile`.
- Per-driver build, package, QEMU catalog, and verification scripts wired into `tools/driver`.

## GPU Triage & One-Tree AGX Tooling

- [`tools/gputriage/`](gputriage/) — display/GPU triage, probing, Edge WebGL/WebGPU probes, D3D11 selftests, driver/UMD hot-swap scripts, and EL2 interrupt/timer diagnostics. See [`tools/gputriage/README.md`](gputriage/README.md).
- [`tools/one-tree/`](one-tree/) — reproducible J813 one-tree AGX package builder (`build-package.py`, `build-native-tools.py`, `check-libagx-set.py`, `PINS.json`, `KERNEL-IMPORTS.txt`) plus guest test executables:
  - [`tools/one-tree/offscreen-test/`](one-tree/offscreen-test/) — off-screen D3D11 verification test ([`README.md`](one-tree/offscreen-test/README.md), [`FAILURE-MODES.md`](one-tree/offscreen-test/FAILURE-MODES.md)).
  - [`tools/one-tree/gears-test/`](one-tree/gears-test/) — 3D involute gears D3D11 test ([`README.md`](one-tree/gears-test/README.md), [`FAILURE-MODES.md`](one-tree/gears-test/FAILURE-MODES.md)).

## Serial Agents, WinPE Recovery & N1 Bring-Up

- [`tools/serial/`](serial/) — Windows-side CRC-framed vUART guest agent (`aurora-agent.ps1`) and crash/self-update supervisor (`aurora-supervisor.ps1`) paired with `abg windows`.
- [`tools/winpe-serial/`](winpe-serial/) — HMAC-SHA256 authenticated native ARM64 WinPE recovery agent (`aurora-winpe-agent.c`, `build-agent-macos.sh`) paired with `abg windows recovery-*`. See [`tools/winpe-serial/README.md`](winpe-serial/README.md).
- [`tools/internal/n1/`](internal/n1/) — N1 WinPE startup helper (`ControlStartup.c`, `startup-winpe.cmd`) and Bluetooth/Wi-Fi diagnostic probes. See [`tools/internal/n1/README.md`](internal/n1/README.md).

## Readgate, Hotplug, Stress & Offline Decoders

- [`tools/readgate/`](readgate/) — Zig-built read-verification gate (`aurora_readgate.zig`, `build-readgate.sh`, `launch-v17.sh`, `check-daemon-fresh.py`, `pe-imports.py`, `repin-from-survey.py`, and `tests/`) producing both host and Windows ARM64 binaries.
- [`tools/hotplug/`](hotplug/) — xHCI `PORTSC` decoder and physical USB3 replug observer (`observe-hotplug.py`, `portsc.py`, `test_portsc.py`).
- [`tools/aic-ipi-stress/`](aic-ipi-stress/) — Windows ARM64 cross-CPU PTE shootdown stress utility for native AIC bring-up.
- **Offline REG_BINARY telemetry & snapshot decoders (`tools/decode-*.py`):**
  - `decode-apple-aop-audio-start-telemetry.py` (`AOST`)
  - `decode-apple-bcm-wifi-start-telemetry.py` (`ABWT`)
  - `decode-apple-display-direct-crashlog.py` (`AppleDisplayDirectCrashlogV1`)
  - `decode-apple-display-direct-probe.py` (`AppleDisplayDirectProbeV1`)
  - `decode-apple-display-direct-session.py` & `decode-apple-display-direct-session-v7.py` (`AppleDisplayDirectSessionV1`)
  - `decode-apple-display-mode-set-census.py` (`ADSC` / `ADTC`)
  - `decode-apple-display-runtime-telemetry.py` (`ADRT`)
  - `decode-apple-display-start-telemetry.py` (`ADST`)
  - `decode-apple-mca-render-snapshot.py` (MCA render snapshot)
  - `decode-apple-nvme-start-telemetry.py` (`apple_nvme_start_telemetry_v1`)
  - `decode-centauri-bus-start.py` (`AppleCentauriBusStartV1`)
- **Additional verification & codegen scripts:** `verify-j414s-av-adt.py`, `verify-j414s-gsiv-allocation.py`, `verify-offline-driverstore-hashes.py`, `gen-h17g-linux-tables.py`, `sign-aic2-halext-macos.sh`.

## WinPE & Appended FAT Ramdisk Builders

- [`tools/build-winpe-fat-ramdisk.sh`](build-winpe-fat-ramdisk.sh) — build a raw FAT WinPE image accepted by Mu's appended-ramdisk helper.
- [`tools/prepare-appended-fat-ramdisk.py`](prepare-appended-fat-ramdisk.py) — validate a FAT image and emit the Mu appended-ramdisk header.
- [`tools/wrap-fat-ramdisk-gpt.py`](wrap-fat-ramdisk-gpt.py) — wrap a flat FAT ramdisk in a GPT disk so Mu's `BootRamdiskHelperDxe` publishes `VirtualDisk/HD(1,GPT)`.
- [`tools/service-arm64-winpe-powershell-qemu.sh`](service-arm64-winpe-powershell-qemu.sh) — service an Arm64 ADK WinPE WIM with PowerShell/WMI inside a disposable QEMU guest.
- Specialized J414s WinPE builders: `build-j414s-aic-hal-{canary,candidate,recovery}-winpe.sh`, `build-j414s-ans-{audit,internal}-winpe.sh`, `build-j414s-apple-bcm-wifi-{candidate,disable,route-recovery}-winpe.sh`, `build-j414s-readgate-winpe.sh`, and `build-j414s-serial-recovery-winpe.sh`.
