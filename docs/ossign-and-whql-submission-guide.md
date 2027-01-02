<!-- SPDX-License-Identifier: MIT -->
# OSSign, Microsoft Partner Center Attestation, and WHQL/HLK Submission Guide

This runbook documents the end-to-end process for obtaining production
Microsoft-signed Windows 11 ARM64 driver packages for Aurora Silicon Glass
(addressing `Glass#280` and `Glass#284`), enabling end users to run Windows on
Apple Silicon with **Test Signing OFF** and **UEFI Secure Boot ON**, while
preparing cleanly for Microsoft's **H2 2027 WHQL/HLK** certification transition.

---

## 1. Signing Architecture & Timeline Overview

Today, development builds are test-signed with WDK OEM test certificates
(`OEM_Test_Cert_2017.pfx`, expiring January 2027), which forces users to keep
`bcdedit /set testsigning on` and Secure Boot disabled.

Production Microsoft signing proceeds in two phases:

| Phase | Target Window | Mechanism | Goal |
| --- | --- | --- | --- |
| **Phase 1** | Q1–Q2 2027 | **Microsoft Hardware Dev Center Attestation Signing** (via [OSSign](https://ossign.org) or an organization EV certificate) | Sign **Tier-1** boot/core drivers first so Windows 11 ARM64 boots and runs cleanly with Secure Boot ON and Test Signing OFF |
| **Phase 2** | Before H2 2027 | **Microsoft WHQL / HLK Certification** (`.hlkx` + `.dvl.xml`) | Satisfy Microsoft's H2 2027 policy change transitioning Attestation Signing to test-only and requiring WHQL for production kernel drivers |

---

## 2. OSSign Application Package (`Glass#280`)

[OSSign](https://ossign.org) provides free Microsoft Hardware Developer Program
driver signing (primarily Attestation Signing, and WHQL in select cases) for
qualifying open-source projects.

### 2.1 Eligibility Checklist

| OSSign Requirement | Glass Status | Evidence / Reference |
| --- | --- | --- |
| Open-source license | **Met** | `MIT` license (`LICENSE` at repository root; `SPDX-License-Identifier: MIT` across tooling and drivers) |
| >= 6 months account, org, and project activity | **Eligible Feb 3, 2027** | `aurora-silicon/Glass` created **August 3, 2026** -> 6-month milestone reached **February 3, 2027** |
| Public build pipeline linking every release artifact to source | **Met** | [`.github/workflows/release-drivers-arm64.yml`](../.github/workflows/release-drivers-arm64.yml) builds unsigned ARM64 drivers on GitHub-hosted `windows-latest` with pinned WDK/SDK `10.0.26100.6584` and LLVM `19.1.7`, runs Microsoft `infverif.exe /u /w`, packs a deterministic `.cab`, verifies extraction via Windows `expand.exe`, and publishes SLSA provenance via `actions/attest-build-provenance@v2` *(standalone Glass CI skips `agx-wddm` and `mesa-bio`, which require sibling Mesa UMDs / ARM64 `llvm-mingw`, leaving 11 of 12 Tier-1 packages in standalone Tier-1 CI CABs)* |
| Verifiable artifact provenance | **Met** | Every release publishes `glass-<tier>-arm64.cab`, `SUBMISSION-MANIFEST.json` (git SHA, clean flag, WDK version, per-driver versions/HIDs/PE HVCI flags/SHA-256s), `SHA256SUMS.txt`, `infverif-reports/`, `toolchain-digests.txt`, and GitHub SLSA attestation |
| OSSign intake queue | **Monitor** | Applications are periodically paused during backlog sweeps; prepare a tagged `v*` release using `release-drivers-arm64.yml` so the application is submission-ready the day intake opens |

### 2.2 Verifying Public Build Provenance (For OSSign Reviewers)

Any reviewer can cryptographically verify that a published CAB was built
directly from an exact `aurora-silicon/Glass` commit on GitHub-hosted CI:

```sh
# 1. Verify GitHub SLSA Build Level 3 attestation against the repository
gh attestation verify glass-tier1-arm64.cab -R aurora-silicon/Glass

# 2. Verify every CFDATA checksum, decompression, and 1:1 SHA-256 parity with SUBMISSION-MANIFEST.json
python3 tools/internal/driver/build-partner-center-cab.py \
  --verify glass-tier1-arm64.cab \
  --manifest SUBMISSION-MANIFEST.json

# 3. Verify native Windows Cabinet.dll extraction
expand.exe -D glass-tier1-arm64.cab
```

### 2.3 Ready-to-Submit OSSign Application Summary

Include the following facts when submitting to OSSign once intake opens after
February 3, 2027:

- **Project & Repository:** `https://github.com/aurora-silicon/Glass`
- **License:** MIT (`https://github.com/aurora-silicon/Glass/blob/unified-windows/LICENSE`)
- **Repository Creation Date:** August 3, 2026 (>= 6 months active as of February 3, 2027)
- **Public Reproducible CI Workflow:** `.github/workflows/release-drivers-arm64.yml` (pinned WDK/SDK `10.0.26100.6584`, pinned LLVM `19.1.7`, Microsoft `infverif.exe /u /w`, `actions/attest-build-provenance@v2`)
- **Initial Scope (Tier-1):** 12 critical boot/core Windows 11 ARM64 drivers (`AppleNvme`, `AppleMtpHid`, `AppleCpuFreqPep`, `AppleAgxWddm`, `AppleCentauriBus`, `AppleCentauriWifi`, `AppleCentauriBluetooth`, `AppleSmcGpio`, `AppleSmcBattery`, `AppleSmcSensors`, `AppleSmcButtons`, `AppleAopAudio`), starting with Wave 1A (`AppleNvme`, `AppleMtpHid`, `AppleCpuFreqPep`, `AppleSmcGpio`)
- **Signing Target:** Windows 11, version 24H2+ ARM64 (`26100+`), DCH/Universal (`PnpLockdown = 1`, HVCI-clean PE headers)

---

## 3. Tiered Submission Order (`Glass#284`)

Rather than submitting 30+ drivers in a single initial batch, submit in staged
tiers so users reach **Secure Boot ON + Test Signing OFF** as fast as possible.

Inspect the exact resolved package lists at any time:

```sh
python3 tools/internal/driver/build-partner-center-cab.py --list-tiers --tier tier1
python3 tools/internal/driver/build-partner-center-cab.py --list-tiers --tier tier1 --sku j813
python3 tools/internal/driver/build-partner-center-cab.py --list-tiers --tier all --sku j813
```

### 3.1 Tier-1 Critical Boot & Core Drivers (12 Packages)

| Wave | Driver Package | Hardware Role | INF Class | Primary Hardware ID(s) | Notes |
| --- | --- | --- | --- | --- | --- |
| **1A** | `AppleNvme` | Internal Apple ANS NVMe SSD | `SCSIAdapter` | `ACPI\NTAS1000`, `NTAS2002..2004` | **Boot-critical**; default CI builds seal `StartType = 3` with `0x00000012` (`SPSVCINST_ASSOCSERVICE_NOCLOBBER_STARTTYPE`), which safely preserves `Start = 0` on existing internal-boot upgrades without triggering `0x7B` on unused SART generations. For fresh internal-boot WinPE images, build with `NTASI_APPLE_NVME_INTERNAL_BOOT=1` and `NTASI_APPLE_NVME_BOOT_SART=sart2\|sart3\|sart4` (or dispatch `release-drivers-arm64.yml` with `nvme_boot_sart`) so only the target SART generation is stamped `StartType = 0` |
| **1A** | `AppleMtpHid` | Built-in keyboard & Force Touch trackpad (M2–M6) | `System` (VHF) | `ACPI\NTAS0050` | **Core usability**; prevents needing external USB input at sign-in |
| **1A** | `AppleCpuFreqPep` | CPU P-state frequency & power management PEP | `System` (Primitive) | *(Primitive INF — `PoFxRegisterPlugin`)* | **Boot-start** (`StartType = 0`); unlocks full CPU clocks and thermal/power management |
| **1A** | `AppleSmcGpio` | Apple SMC mailbox & GPIO hub | `System` | `ACPI\NTAS0052` | Transport hub required by `AppleSmcBattery`, `AppleSmcSensors`, `AppleSmcButtons`, fan thermal watchdog, and MTP AFE reset |
| **1B** | `AppleCentauriBus` | Apple N1 wireless platform bus (M5/M6) | `System` | `ACPI\AURA8130` | Enumerates `AURORA\N1ALPHA` (Wi-Fi) and `AURORA\N1BETA` (Bluetooth) PDOs |
| **1B** | `AppleCentauriWifi` | Apple N1 Wi-Fi 7 (WiFiCx / NetAdapterCx) | `Net` | `PCI\VEN_106B&DEV_1902`, `AURORA\N1ALPHA` | Native Windows WLAN connectivity |
| **1B** | `AppleCentauriBluetooth` | Apple N1 Bluetooth HCI transport | `Bluetooth` | `PCI\VEN_106B&DEV_1903`, `DEV_1181`, `AURORA\N1BETA` | Native Windows Bluetooth transport |
| **1B** | `AppleSmcBattery` | Battery charge, AC status, charge limit | `Battery` | `ACPI\NTAS0053` | Taskbar battery reporting & power state |
| **1B** | `AppleSmcSensors` | SMC WMI thermal & platform telemetry hub | `System` | `ACPI\AURA8155` | 8 WMI thermal zones & platform telemetry |
| **1B** | `AppleSmcButtons` | Power / Touch ID button & lid switch HID collection | `System` (VHF) | `ACPI\NTAS0054` | Hardware power button (`bHLD`) & lid switch (`MSLD` / `GUID_DEVICE_LID`) |
| **1C** | `AppleAgxWddm` | Apple AGX GPU & DCP display WDDM miniport | `Display` | `ACPI\AURAAGX0`, `AURA6xxx`/`AURA8xxx`, `NTAS0024` | Requires staging the companion Mesa ARM64 UMD DLLs (`AuroraD3D11.dll`, `AuroraD3D12*.dll`, `vulkan_asahi.dll`) referenced in `[SourceDisksFiles]` before CAB packing; skipped in standalone Glass CI runs unless sibling Mesa UMD artifacts are staged |
| **1C** | `AppleAopAudio` | AOP internal speakers, headphone jack & mic array | `MEDIA` (ACX) | `ACPI\NTAS0081`, `ACPI\AURA8157` | ACX audio driver (speakers gated by `speakerguardd` protection lease) |

### 3.2 Tier-2 Full Platform Drivers (`--tier all`)

Once Tier-1 is Microsoft-signed, expand to `--tier all` (resolved per SKU via
`tools/profiles/skus.json` and `tools/profiles/families.json`):

- **Broadcom wireless (M1–M4, J704):** `AppleDart`, `AppleBcmWifi`, `AppleBcmBluetooth`
- **USB-C / USB4 / Storage:** `AppleTypeC`, `AppleUsb4`, `AppleUsb4Net`, `AuroraUasp`, `AppleSdHost`
- **External Display & Audio:** `AppleDisplayExt`, `AppleDisplayExtIdd`, `AppleDpAudio`, `AppleMcaAudio`, `AppleCentauriHfpAudio`
- **Media, Camera, NPU & Platform:** `AppleAne`, `AppleAvd`, `AppleAve`, `AppleIsp`, `AppleJpeg`, `AppleProRes`, `AppleScaler`, `AppleAopSensors`, `ApplePmp`, `AppleSepAttest`, `AppleMesaBio`, `AppleKbdBacklight`, `AppleSerial`, `AppleSpi3Diag`

> **Standalone CI toolchain note:** In `.github/workflows/release-drivers-arm64.yml`,
> standalone Glass CI runs skip `agx-wddm` (requires sibling Mesa UMD DLLs) and
> `mesa-bio` (requires an ARM64 `llvm-mingw` sysroot). Building `--tier all`
> additionally includes `avd` (`AuroraVideoDecMft.dll`), `ave`
> (`AuroraVideoEncMft.dll`), `jpeg` (`AuroraJpegWic.dll`), and optional `isp`
> (`AuroraCameraMft.dll`), all of which require an ARM64 `llvm-mingw` toolchain
> (`AURORA_LLVM_MINGW_BIN` / `MINGW_SYSROOT`) not currently installed on the
> standalone `windows-latest` job. Until `llvm-mingw` is provisioned in
> `release-drivers-arm64.yml`, run `--tier all` via local cross-build with
> `llvm-mingw` installed.

### 3.3 Special Case: `AicHal` (`HalExtAppleInterruptController.dll`)

`AicHal` declares `[SignatureAttributes.HalExt] HalExt=true`. HAL extensions
are validated by `winload.efi` against Microsoft's **HAL Extension** EKU and
cannot be signed through standard self-serve Attestation Signing — they require
a Microsoft Partner Center HAL Extension signing request. Systems booting via
Aura EL2's virtual GICv3 path do not require a custom HAL extension; native AIC
HAL deployments must track HAL Extension signing separately from Tier-1.

---

## 4. Microsoft Hardware Dev Center Attestation Signing Runbook

### Step 1: Produce Clean Unsigned ARM64 Driver Packages

Preferred path (reproducible public CI for OSSign): trigger
**Actions -> Release ARM64 Drivers (Partner Center CAB + SLSA)**
(`.github/workflows/release-drivers-arm64.yml`) or push a release tag `v*`.

Local cross-build alternative (macOS or Windows):

```sh
# Build a SKU profile without OEM test signing
KMDF_SIGN=none AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/driver profile build j813 --jobs 8 --out build/release-j813
```

### Step 2: Run Microsoft `infverif.exe /u /w`

Every `.inf` MUST pass Universal + WHQL INF verification with zero errors before
Partner Center submission (run automatically by `release-drivers-arm64.yml` on
`windows-latest`):

```powershell
& "$env:WDK_ROOT\tools\10.0.26100.0\x64\infverif.exe" /u /w path\to\Driver.inf
```

See [`docs/signing-and-hvci-readiness.md`](signing-and-hvci-readiness.md) (§3.1
and §3.2) for the exact classification of the 5 Microsoft-sanctioned OS/class
exceptions (`AicHal`, `AppleMesaBio`, `AppleAvd`, `AppleAve`, `AppleJpeg`) and
the 4 INFs with 13 tracked `--strict-whcp` / `InfVerif` remediation items
(`AppleAgxWddm`, `ApplePmp`, `AppleCpuFreqPep`, `AppleSdHost`) that must be
closed before strict WHQL certification.

### Step 3: Validate & Pack the Partner Center `.cab`

`tools/internal/driver/build-partner-center-cab.py` uses pure Python 3 stdlib
(macOS, Linux, and Windows) and enforces all pre-submission invariants:

- Every `[SourceDisksFiles]` file exists, is non-empty, and matches canonical casing
- Zero private keys (`.pfx`/`.p12`/`.key`/`.pem`) or build junk (`.pdb`/`.obj`/`.tmp`/`.cat`/`.cdf`) enter the `.cab`
- `[Version]` has `Signature = "$WINDOWS NT$"`, `PnpLockdown = 1`, valid `DriverVer` (`MM/DD/YYYY,a.b.c.d`), and bare `CatalogFile`
- Every PE binary is ARM64 PE32+ (`0xAA64`) with HVCI hygiene (`NX_COMPAT`, `DYNAMIC_BASE`, `SectionAlignment >= 0x1000`, zero `RWX` sections, no `TERMINAL_SERVER_AWARE` on `.sys`)
- Inner PEs carry **zero** OEM test signatures (`--strip-test-sigs` strips staged copies cleanly via `osslsigncode` or pure-Python PE stripping without modifying source files)

```sh
# Pack from a directory of built packages (e.g. Tier-1)
python3 tools/internal/driver/build-partner-center-cab.py \
  --packages-root build/release-j813 \
  --tier tier1 \
  --sku j813 \
  --strip-test-sigs \
  --compression mszip \
  --ddf out/glass-tier1-arm64.ddf \
  --symbols-zip out/glass-tier1-arm64-symbols.zip \
  --out out/glass-tier1-arm64.cab

# Self-verify MSCF v1.3 headers, every CFDATA checksum, decompression, and manifest SHA-256s
python3 tools/internal/driver/build-partner-center-cab.py \
  --verify out/glass-tier1-arm64.cab \
  --manifest out/SUBMISSION-MANIFEST.json
```

Optional parity check on Windows using inbox `expand.exe` (or rebuild with
`makecab.exe /F out\glass-tier1-arm64.ddf`):

```powershell
expand.exe -D out\glass-tier1-arm64.cab
expand.exe -F:* out\glass-tier1-arm64.cab C:\Temp\cab-verify
```

### Step 4: EV-Sign the Outer `.cab` Only

Microsoft Hardware Dev Center requires the **outer `.cab` archive** to be
signed with the submitting organization's **EV Code Signing certificate** (or
Azure Trusted Signing account linked to Partner Center). Do **not** test-sign
inner `.sys`/`.dll` files.

> **OSSign path:** Stop after Step 3 (from a tagged public GitHub Release with
> SLSA provenance). OSSign downloads the unsigned `.cab` directly from GitHub,
> verifies provenance, applies their EV signature, and submits to Partner Center.

Direct Partner Center maintainer path (Windows with EV hardware token / HSM):

```powershell
signtool.exe sign /v /fd SHA256 `
  /sha1 <EV_CERT_THUMBPRINT> `
  /tr http://timestamp.digicert.com /td SHA256 `
  out\glass-tier1-arm64.cab

signtool.exe verify /v /pa out\glass-tier1-arm64.cab
```

### Step 5: Upload to Microsoft Partner Center

1. Sign in to **Microsoft Partner Center** -> **Hardware** -> **Drivers**.
2. Click **Submit new hardware**.
3. Enter a descriptive product name (for example, `Aurora Silicon Glass ARM64 Tier-1 v0.x.y`).
4. Upload the EV-signed `glass-tier1-arm64.cab` under **Initial package**.
5. Under **Requested signatures**, select:
   - `Windows 11, version 24H2 ARM64` (and newer active ARM64 releases as listed)
   - Certification type: **Attestation signing** (until Phase 2 WHQL)
6. Submit and wait for Microsoft's signing pipeline (typically 5–30 minutes).

### Step 6: Download & Verify Microsoft-Signed Outputs

Download the signed ZIP from Partner Center (`Signed files`). Each driver
directory now contains a Microsoft-signed `<DriverName>.cat`, Microsoft-signed
`<DriverName>.sys` (and any signed `.dll`), and the original `.inf`.

Verify EVERY signed driver before publishing to users:

```powershell
# Verify embedded Authenticode signature on kernel binaries (/kp = kernel-mode policy)
signtool.exe verify /kp /v /pa AppleNvme\AppleNvme.sys

# Verify catalog signature and INF hash binding
signtool.exe verify /kp /v /c AppleNvme\AppleNvme.cat AppleNvme\AppleNvme.inf
```

Confirm the signer chain displays **Microsoft Windows Hardware Compatibility
Publisher** (or **Microsoft Windows Third Party Component CA**), then test
live installation on an Apple Silicon Windows 11 ARM64 target with:

1. `bcdedit /set testsigning off`
2. Real UEFI Secure Boot enabled
3. `pnputil /add-driver <DriverName>.inf /install`
4. Reboot and verify `Device Manager` / `driverquery /si` shows `IsSigned = TRUE`
   with zero Code 52 (`STATUS_INVALID_IMAGE_HASH`) errors.

---

## 5. H2 2027 Microsoft WHQL / HLK Transition Plan (`Glass#280`)

Microsoft announced that starting in **H2 2027**, **Attestation Signing** will
be restricted to development/testing workflows and **production kernel driver
distribution will require WHQL / HLK certification** (see Microsoft Hardware
Dev Center blog: *"Driver certification requirements are changing: Attestation
signing for testing, WHQL for production"*).

### 5.1 HLK Playlist Mapping by Glass Driver Family

| Driver Family | Glass Drivers | Applicable Windows HLK Playlists & Tests | Key Hardware / Harness Requirements |
| --- | --- | --- | --- |
| **Storage / NVMe** | `AppleNvme`, `AuroraUasp` | `Device.Storage.Controller`, `Device.Storage.NVMe` — Disk Verification, Flush/Trim, Sleep/Hibernate/FastStartup, `DF - PNP / Chaos`, `HVCI Code Integrity Readiness`, `Static Tools Logo Test` (`.dvl.xml`) | Dedicated test partition or secondary NVMe/USB UASP disk; S0ix/hibernate transitions via Aura EL2 |
| **HID / Input** | `AppleMtpHid`, `AppleSmcButtons`, `AppleSmcSensors` | `Device.Input.PrecisionTouchpad`, `Device.Input.HID` — HID Logo, VHF Virtual HID compliance, Precision Touchpad geometry/contact/palm tests, `DF - PNP / Fuzz`, `HVCI` | Live MacBook M2–M6 target (e.g. J813/J516c) for MTP touch & button reports |
| **WDDM / GPU & Display** | `AppleAgxWddm`, `AppleDisplayExt`, `AppleDisplayExtIdd` | `Device.Graphics.WDDM` — WDDM 2.x/3.x Core, VidMM/VidSch, TDR recovery, D3D11/D3D12 conformance, MultiMon/Display Mode-Set, `HVCI`, `InfVerif /w` | Requires co-packaged Mesa ARM64 UMD DLLs (`AuroraD3D11.dll`, `AuroraD3D12*.dll`, `vulkan_asahi.dll`) + external DP/USB-C monitor for `AppleDisplayExt` |
| **Wi-Fi (WiFiCx) & Bluetooth** | `AppleCentauriBus`, `AppleCentauriWifi`, `AppleCentauriBluetooth`, `AppleBcmWifi`, `AppleBcmBluetooth` | `Device.Network.WLAN.WiFiCx`, `NetAdapterCx`, `Device.BusController.Bluetooth` — WiFiCx Functional/L2/WPA2-WPA3/Roam, NDISTest 6.5, Bluetooth HCI Transport, `DF - PNP`, `HVCI` | Isolated 2.4/5/6 GHz AP testbed + BT peer device in HLK lab |
| **Audio (ACX / KS)** | `AppleAopAudio`, `AppleMcaAudio`, `AppleDpAudio`, `AppleCentauriHfpAudio` | `Device.Audio` — ACX / UAA Logo, KS Position Accuracy, Audio Fidelity/Glitch, Power State D0/D3 transitions, `HVCI` | Loopback / mic capture + protected `speakerguardd` audio validation |
| **PEP / System / SMC / USB4** | `AppleCpuFreqPep`, `AppleSmcGpio`, `AppleSmcBattery`, `ApplePmp`, `AppleTypeC`, `AppleUsb4`, `AppleUsb4Net` | `System.Fundamentals`, `Device.DevFund`, `Device.Power.Battery`, `Device.BusController.GPIO`, `Device.BusController.USB4` — `DF - Reliability`, Modern Standby, Battery Miniport, GPIOClx, USB4/TBT hotplug, `HVCI` | Live MacBook target with AC adapter cycling (battery) and USB4/DisplayPort dock (Type-C/USB4) |

### 5.2 Mapping Existing Glass Gates Onto WHQL / HLK Requirements

Much of the hardest WHQL groundwork is already enforced in Glass CI:

| WHQL / HLK Requirement | Existing Glass Gate | Status |
| --- | --- | --- |
| **HVCI — zero RWX MMIO, NX pool opt-in, build flags & Universal DCH INFs** | `tests/check-whql-hvci-readiness.py` (`#455`/`#458`: scans all 944 C/C++ files, 42 `DriverEntry` points, 42 build scripts, and 44 INFs) + `tests/check-kernel-safety.py` (full-tree RWX `MmMapIoSpace(` scan across `drivers/` and `common/`, plus strict legacy-pool / `DrvRtPoolNxOptIn` enforcement on 10 guarded directories / 8 driver entry points) | **Automated in CI (`host-tests.yml`)** |
| **HVCI — PE section & flag hygiene** | `tools/internal/driver/build-partner-center-cab.py` and `tests/check-whql-hvci-readiness.py --pe-dir` enforce `IMAGE_FILE_MACHINE_ARM64`, `NX_COMPAT`, `DYNAMIC_BASE`, `SectionAlignment >= 0x1000`, zero `RWX` sections, zero orphan `0x0` sections, and no `TSAWARE` on `.sys` | **Automated in CI / CAB build** |
| **Universal / DCH INF compliance** | `tests/check-whql-hvci-readiness.py` (default + `--strict-whcp` tracking 13 remediation items across `AppleAgxWddm`, `ApplePmp`, `AppleCpuFreqPep`, and `AppleSdHost`) + `infverif.exe /u /w` in `.github/workflows/release-drivers-arm64.yml` + `PnpLockdown = 1` and `DriverVer` validation in `build-partner-center-cab.py` | **Automated in CI** |
| **Reproducible source-to-binary traceability** | `.github/workflows/release-drivers-arm64.yml` + `SUBMISSION-MANIFEST.json` + `actions/attest-build-provenance@v2` | **Automated in CI** |
| **Cross-repo ACPI/HID parity** | `tests/check-cross-repo-contracts.py` (`mu` ACPI HIDs <-> `Glass` INFs <-> `tools/profiles/`) | **Automated in CI** |
| **Static Tools Logo Test (`.dvl.xml`)** | Microsoft CodeQL (`windows_driver_recommended`) + Static Driver Verifier (SDV) | **Planned (Q1–Q2 2027)** |
| **`/integritycheck` on all kernel `.sys` images** | Enabled on **17** kernel `.sys` drivers (`AppleAne`, `AppleAopSensors`, `AppleAvd`, `AppleAve`, `AppleCpuFreqPep`, `AppleDisplayExt`, `AppleDpAudio`, `AppleIsp`, `AppleJpeg`, `AppleProRes`, `AppleScaler`, `AppleSepAttest`, `AppleSmcSensors`, `AppleTso`, `AppleTypeC`, `AppleUsb4`, `AppleUsb4Net`) plus `AppleMesaBioAdapter.dll`; remaining 24 kernel `.sys` drivers omit `0x0080` for local unsigned developer builds (see [`docs/signing-and-hvci-readiness.md`](signing-and-hvci-readiness.md)) | **In progress (17/41 `.sys` + `AppleMesaBioAdapter.dll`)** |
| **Physical ARM64 HLK Controller + Client runs** | Windows Server HLK 24H2 Controller + Apple Silicon ARM64 HLK Client (J813 / J516c / J414s) generating `.hlkx` packages | **Planned (Q2–Q3 2027)** |

### 5.3 Concrete Milestones Before H2 2027

1. **Q1 2027 (Feb–Mar):** Submit Tier-1 Wave 1A/1B/1C for Attestation Signing
   via OSSign (after Feb 3, 2027 6-month milestone) using tagged releases from
   `release-drivers-arm64.yml` (11/12 Tier-1 packages in standalone CI, plus
   `AppleAgxWddm` once companion Mesa UMD DLLs are staged). Optionally enable
   `KMDF_INTEGRITY_CHECK=1` (`/integritycheck`) for the remaining Tier-1 `.sys`
   release builds if desired alongside the 17 kernel `.sys` drivers +
   `AppleMesaBioAdapter.dll` already enabling it.
2. **Q2 2027 (Apr–Jun):** Add a GitHub Actions CodeQL driver-verification job
   generating `.dvl.xml` logs for Tier-1 drivers; bring up a reproducible
   Windows HLK 24H2 Controller VM paired with a J813/J516c ARM64 HLK Client and
   run baseline `DevFund` + `HVCI` + `Storage`/`HID` playlists.
3. **Q3 2027 (Jul–Sep):** Close any HLK playlist errata on Tier-1 drivers
   (NVMe, MTP HID, CPU PEP, SMC, N1/Broadcom Wi-Fi/BT, AGX WDDM, AOP Audio) and
   submit initial WHQL `.hlkx` packages to Partner Center well ahead of the
   H2 2027 attestation enforcement cutoff.

---

## 6. Common Submission Failures & Fixes

| Symptom / Error | Root Cause | Fix |
| --- | --- | --- |
| `missing [SourceDisksFiles] member 'AuroraD3D11.dll'` | `AppleAgxWddm.inf` references Mesa user-mode DLLs not staged alongside `AppleAgxWddm.sys` | Build/download matching ARM64 Mesa UMD artifacts (`AuroraD3D11.dll`, `AuroraD3D12*.dll`, `vulkan_asahi.dll`) into the `AppleAgxWddm/` directory before running `build-partner-center-cab.py` |
| `OEM test certificate detected` | Driver `.sys` was built with `KMDF_SIGN=optional/required` and still has an embedded `OEM_Test_Cert_2017.pfx` Authenticode signature | Rebuild with `KMDF_SIGN=none` or pass `--strip-test-sigs` to `build-partner-center-cab.py` |
| `PnpLockdown must be 1` | INF omits `PnpLockdown = 1` in `[Version]` | Add `PnpLockdown = 1` under `[Version]` and re-verify with `infverif.exe /u /w` |
| `HVCI violation: RWX section(s) forbidden` | Linker emitted a writable+executable section or `SectionAlignment < 0x1000` | Link with `/section:.text,ERP /section:.rdata,RP /section:.data,RWP /section:.pdata,RP /guard:cf /dynamicbase /nxcompat` |
| Partner Center rejects CAB signature | Outer `.cab` was not signed with an EV certificate, or timestamp was omitted | Re-sign only the outer `.cab` with `signtool.exe sign /fd SHA256 /tr <TSA> /td SHA256` using the Partner Center EV cert |
| Windows refuses to update installed driver after re-signing | `DriverVer` did not increase monotonically | Bump `[Version] DriverVer` before rebuilding and resubmitting |
