<!-- SPDX-License-Identifier: MIT -->
# Glass WHQL, Attestation Signing, HVCI, and Universal DCH Readiness

This document records the complete compliance audit of all **43 Glass driver
packages** (plus the `AicHal` HAL extension = **44 INF/INX packages**, plus the
`AppleTso` kernel service = **40 native ARM64 cross-build targets producing 49
PE binaries**) against Microsoft's **HVCI (Memory Integrity)**, **Universal DCH
(`InfVerif /w /h`)**, **Attestation Signing**, and **H2 2027 WHQL / WHCP**
requirements (`Glass#280`, `Glass#284`).

Failure modes are specified in
[`docs/FAILURE-MODES-signing-dch-hvci.md`](FAILURE-MODES-signing-dch-hvci.md)
and continuously gated by `tests/check-whql-hvci-readiness.py` (wired into
`.github/workflows/host-tests.yml`) and `tests/test_whql_hvci_readiness.py`.

---

## 1. Executive Summary

| Verification Layer | Scope | Baseline Before Audit | Current Status |
|---|---|---|---|
| **Kernel Source HVCI Scan** | 944 C/C++ files (`drivers/`, `common/`) | 3 RWX MDL bugs (`MdlMappingNoExecute`) + 30 missing `ExInitializeDriverRuntime(DrvRtPoolNxOptIn)` | **100% Clean (0 errors)** |
| **Build Script HVCI Flags** | 42 build scripts (`kmdf-build-common.sh` + standalone) | Missing `/DPOOL_NX_OPTIN=1` (2), cleared `/guard:cf` (1), missing `/merge:_guard_*` & explicit `/align:0x1000` / mitigations | **100% Clean (0 errors)** |
| **ARM64 PE Binary HVCI Verification** | 49 freshly built ARM64 `.sys`/`.dll` binaries (40/40 targets) | 30+ binaries emitted orphan `Characteristics == 0x0` sections; `AppleDisplayExtIdd.dll` lacked `GUARD_CF` | **49 / 49 PASS (0 RWX, 0 orphan sections, 100% `0x1000` alignment)** |
| **Universal DCH INF (`InfVerif /w /h`)** | 44 INF/INX packages (`43 .inx + 1 .inf`) | 6 INFs lacked `DefaultDestDir = 13`; 1 arbitrary `HKLM\SOFTWARE\NTASP\*` write | **44 / 44 PASS default gate; 40 / 44 PASS `--strict-whcp`** |

### Key Real Violations Fixed in This Audit

1. **Kernel RWX MDL Mappings (`FM-HVCI-SRC-4` — Driver Verifier HVCI `0xC4/0x2002`):**
   - `drivers/AppleAgxWddm/km/AppleAgxWddmMemoryCdd.c`: added `| MdlMappingNoExecute` to `MmGetSystemAddressForMdlSafe`.
   - `drivers/AppleAne/AppleAne.c`: added `| MdlMappingNoExecute` to `KernelMode` `MmMapLockedPagesSpecifyCache`.
   - `drivers/AppleAve/AppleAve.c`: added `| MdlMappingNoExecute` to `KernelMode` `MmMapLockedPagesSpecifyCache`.
2. **Inert `POOL_NX_OPTIN=1` & Missing Runtime NX Opt-In (`FM-HVCI-SRC-2`):**
   - Added `ExInitializeDriverRuntime(DrvRtPoolNxOptIn);` at the entry of all **30 kernel `DriverEntry` functions** across **29 drivers** (`AppleAne` WDM fallback, `AppleAopAudio`, `AppleAopSensors`, `AppleBcmBluetooth`, `AppleBcmWifi`, `AppleCentauriBluetooth`, `AppleCentauriBus`, `AppleCentauriHfpAudio`, `AppleCentauriWifi`, `AppleDart`, `AppleDisplayExt`, `AppleIsp`, `AppleKbdBacklight`, `AppleMcaAudio`, `AppleMtpHid`, `AppleNvme`, `ApplePmp`, `AppleSdHost`, `AppleSdHostFilter`, `AppleSerial`, `AppleSmc`, `AppleSmcBattery`, `AppleSmcButtons`, `AppleSmcGpio`, `AppleSmcSensors`, `AppleSpi3Diag`, `AppleTypeC`, `AppleUsb4`, `AppleUsb4Net`, `AuroraUasp`). All **42 / 42** kernel `DriverEntry` entry points now initialize NX pool defaults at load time.
   - Added `/DPOOL_NX_OPTIN=1` to `tools/internal/driver/build-apple-nvme-macos.sh` and `tools/internal/driver/build-apple-centauri.py`.
3. **PE Binary & Linker HVCI Hardening (`FM-HVCI-PE-2..5`):**
   - Added explicit `/align:0x1000 /nxcompat /dynamicbase /highentropyva` and `/merge:_guard_check_icall_=.rdata /merge:_guard_dispatch_icall_=.rdata` to `tools/internal/driver/kmdf-build-common.sh`, `drivers/AppleAgxWddm/build-macos.sh`, `tools/internal/driver/build-apple-nvme-macos.sh`, and `tools/internal/driver/build-apple-centauri.py`.
   - Merged `memcmp_`/`memcpy_`/`memmove_`/`memset_`/`strlen_` into `.text` and `_guard_check_icall_`/`_guard_dispatch_icall_` into `.rdata` in `tools/internal/driver/build-aic2-halext-macos.sh`, eliminating all 7 orphan `Characteristics == 0x0` sections from `HalExtAppleInterruptController.dll` while preserving its zero-import contract.
   - Re-enabled compiler-side `/guard:cf` in `drivers/AppleDisplayExt/build-macos.sh` (removed `KMDF_GUARD_CF=`) and added `/guard:cf`, explicit `/align:0x1000 /nxcompat /dynamicbase /highentropyva`, and `BufferOverflowU.lib` (`_load_config_used` / GFIDS table) to UMDF `drivers/AppleDisplayExtIdd/build-macos.sh`.
4. **Universal DCH INF Fixes (`FM-DCH-INF-2`, `FM-DCH-INF-3`):**
   - Added `DefaultDestDir = 13` to `[DestinationDirs]` in `AppleCentauriBluetooth.inx`, `AppleCentauriBus.inx`, `AppleCentauriWifi.inx`, `AppleDisplayExtIdd.inx`, `AppleSdHost.inx`, and `AppleUsb4Net.inx`.
   - Migrated non-DCH `HKLM,"SOFTWARE\NTASP\AppleSdHost","PackageVersion"` in `drivers/AppleSdHost/AppleSdHost.inx` to device-relative `HKR,,"NtasiSdHostPackageVersion"` (eliminating a gratuitous InfVerif 1304 violation).

---

## 2. Complete 44-INF (+ `AppleTso`) Compliance Matrix

Every row below is derived directly from `tests/check-whql-hvci-readiness.py --pe-dir`
against a full 40/40 ARM64 cross-build of all Glass drivers. All 49 compiled PE
binaries have `SectionAlignment = 0x1000`, `NX_COMPAT (0x0100)`,
`DYNAMIC_BASE (0x0040)`, `HIGH_ENTROPY_VA (0x0020)`, **zero RWX sections**,
**zero `Characteristics == 0x0` sections**, and **zero `TSAWARE` on native
images**. All 44 INFs set `PnpLockdown = 1`.

| Driver | INF / INX | Setup Class | `DrvRtPoolNxOptIn` | Primary PE `DllChars` (`CFG` / `FI`) | DIRID Isolation | `HKLM` Entries | Strict WHCP Status |
|---|---|---|---|---|---|---|---|
| `AicHal` | `HalExtAppleInterruptController.inf` | Computer | n/a (HAL ext) | `0x0160` (`CFG=N`*, `FI=N`) | `11` (sanctioned HAL ext) | 1 sanctioned (`OSExtensionDatabase`) | **Sanctioned OS Exception** |
| `AppleAgxWddm` | `AppleAgxWddm.inx` | Display | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` (`DefaultDestDir=13`) | 3 remediation (Vulkan, RTC, DelReg) | **WHCP Remediation (3)** |
| `AppleAne` | `AppleAne.inx` | ComputeAcceleratorA | Yes (both entries) | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleAopAudio` | `AppleAopAudio.inx` | MEDIA | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleAopSensors` | `AppleAopSensors.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleAvd` | `AppleAvd.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 37 sanctioned (Hardware MFT: H.264/HEVC/VP9/AV1) | **Sanctioned Class Exception** |
| `AppleAve` | `AppleAve.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 19 sanctioned (Hardware MFT) | **Sanctioned Class Exception** |
| `AppleBcmBluetooth` | `AppleBcmBluetooth.inx` | Bluetooth | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleBcmBluetooth` | `AppleBcmBtHfpAudio.inx` | MEDIA | Yes (parent) | INF-only (raw PDO) | no-copy | 0 | **100% Clean** |
| `AppleBcmWifi` | `AppleBcmWifi.inx` | Net | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleCentauriBluetooth` | `AppleCentauriBluetooth.inx` | Bluetooth | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleCentauriBus` | `AppleCentauriBus.inx` | System | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleCentauriHfpAudio` | `AppleCentauriHfpAudio.inx` | MEDIA | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleCentauriWifi` | `AppleCentauriWifi.inx` | Net | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleCpuFreqPep` | `AppleCpuFreqPep.inx` | System (Primitive) | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `12` (boot-start Primitive PEP) | 0 | **WHCP Remediation (DIRID 12 / Non-PnP)** |
| `AppleDart` | `AppleDart.inx` | System | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleDisplayExt` | `AppleDisplayExt.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleDisplayExtIdd` | `AppleDisplayExtIdd.inx` | Display (UMDF) | n/a (UMDF) | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleDpAudio` | `AppleDpAudio.inx` | MEDIA | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleIsp` | `AppleIsp.inx` | Camera | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleJpeg` | `AppleJpeg.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 24 sanctioned (WIC COM decoder) | **Sanctioned Class Exception** |
| `AppleKbdBacklight` | `AppleKbdBacklight.inx` | System | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleMcaAudio` | `AppleMcaAudio.inx` | MEDIA | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleMesaBio` | `AppleMesaBio.inx` | Biometric | Yes | `0x4160` (`CFG=Y`, `FI=N`); Adapter `0x01e0` (`FI=Y`) | `13` + `11,WinBioPlugIns` (sanctioned) | 8 sanctioned (`WbioSrvc\Databases`) | **Sanctioned Class Exception** |
| `AppleMtpHid` | `AppleMtpHid.inx` | System | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleNvme` | `AppleNvme.inx` | SCSIAdapter | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` (even with `StartType=0`) | 0 | **100% Clean** |
| `ApplePmp` | `ApplePmp.inx` | System | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 4 remediation (`PowerSettings`) | **WHCP Remediation (4)** |
| `AppleProRes` | `AppleProRes.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleScaler` | `AppleScaler.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleSdHost` | `AppleSdHost.inx` | SDHost | Yes (both `.sys`) | `0x4160` (`CFG=Y`, `FI=N`) | `13` (miniport) + `12` (filter) | 2 remediation (`Sdhost\Parameters`) | **WHCP Remediation (DIRID 12 + 2 HKLM)** |
| `AppleSepAttest` | `AppleSepAttest.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleSerial` | `AppleSerial.inx` | Ports | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleSmc` | `AppleSmc.inx` | System | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleSmcBattery` | `AppleSmcBattery.inx` | Battery | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleSmcButtons` | `AppleSmcButtons.inx` | System | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleSmcGpio` | `AppleSmcGpio.inx` | System | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleSmcSensors` | `AppleSmcSensors.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleSpi3Diag` | `AppleSpi3Diag.inx` | System | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AppleTypeC` | `AppleTypeC.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleUsb4` | `AppleUsb4.inx` | System | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleUsb4Net` | `AppleUsb4Net.inx` | Net | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | `13` | 0 | **100% Clean** |
| `AppleXhciAffinity` | `AppleXhciAffinity.inx` | Extension | n/a | INF-only (Extension) | no-copy | 0 | **100% Clean** |
| `AuroraUasp` | `AuroraUasp.inx` | SCSIAdapter | Yes | `0x4160` (`CFG=Y`, `FI=N`) | `13` | 0 | **100% Clean** |
| `AuroraUsbBot` | `AuroraUsbBot.inx` | USB | n/a | INF-only (`Include`/`Needs`) | no-copy | 0 | **100% Clean** |
| *`AppleTso`* | *(non-INF service)* | *(kernel svc)* | Yes | `0x41e0` (`CFG=Y`, `FI=Y`) | n/a (no INF) | n/a | **HVCI-Clean (needs Primitive/PnP INF for WHCP)** |

*\* `HalExtAppleInterruptController.dll` is a zero-import Phase-0 HAL extension
loaded by `winload.efi` before `ntoskrnl` initializes Control Flow Guard
dispatch tables, so omitting `/guard:cf` is intentional and required.*

Companion user-mode DLLs:
- `AppleMesaBioAdapter.dll` (WinBio plug-in, verified in the 49-binary PE pass): `align=0x1000`, `DllChars=0x01e0` (`NX_COMPAT | DYNAMIC_BASE | HIGH_ENTROPY_VA | FORCE_INTEGRITY`), 0 RWX, 0 orphan sections.
- `AuroraVideoEncMft.dll` (AVE Media Foundation MFT, verified in the 49-binary PE pass): `align=0x1000`, `DllChars=0x0160`, 0 RWX, 0 orphan sections.
- `AuroraCameraMft.dll` (ISP Camera MFT, verified in the 49-binary PE pass): `align=0x1000`, `DllChars=0x0160`, 0 RWX, 0 orphan sections.
- `AuroraVideoDecMft.dll` (AVD Media Foundation Hardware Decoder MFT for H.264/HEVC/VP9/AV1, added after the 49-binary pass in `#456`/`#465`/`#467`): `drivers/AppleAvd/mft/build-macos.sh` explicitly passes `-mguard=cf`, `-Wl,--dynamicbase`, `-Wl,--high-entropy-va`, `-Wl,--nxcompat`, and `-Wl,--no-insert-timestamp` (re-run `--pe-dir` after cross-build to confirm PE headers).
- `AuroraJpegWic.dll` (JPEG WIC COM decoder, added to `AppleJpeg/build-macos.sh` in `#452`): `drivers/AppleJpeg/wic/build.sh` currently passes only `-Wl,--no-insert-timestamp` (omitting explicit `-Wl,--dynamicbase`, `-Wl,--high-entropy-va`, `-Wl,--nxcompat`, and `-mguard=cf`, relying on `llvm-mingw` linker defaults for ASLR/NX/HEVA and omitting CFG; tracked follow-up to add explicit mitigation flags and verify with `--pe-dir`).

### Note on `/INTEGRITYCHECK` (`FORCE_INTEGRITY = 0x0080`)

Seventeen kernel `.sys` drivers (16 INF-packaged drivers plus `AppleTso.sys`)
plus `AppleMesaBioAdapter.dll` currently set
`IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY (0x0080)`. The remaining 24 kernel
`.sys` drivers omit `0x0080` so local unsigned or catalog-only developer builds
continue to function without breaking existing verification harnesses. Standard
WHQL/HVCI certification does not require `FORCE_INTEGRITY` on general PnP
drivers (it is mandatory for ELAM drivers and Protected Process / WinBio
plug-ins like `AppleMesaBioAdapter.dll`). Because `tools/driver sign` and
Microsoft Partner Center both embed-sign every `.sys` binary, enabling
`KMDF_INTEGRITY_CHECK=1` fleet-wide is a single-line toggle in
`tools/internal/driver/kmdf-build-common.sh` if desired for release builds.

---

## 3. Classification of Documented Exceptions & `InfVerif` Rule Mapping

### 3.1 Microsoft-Sanctioned OS / Class Exceptions (5 INFs)

These exceptions follow Microsoft's own Windows 11 26100 inbox contracts and
class-specific InfVerif allowances:

1. **`drivers/AicHal/HalExtAppleInterruptController.inf`**
   - `AIC.CopyFiles = 11` and `HKLM\SYSTEM\CurrentControlSet\Control\OSExtensionDatabase\VEN_APPL&DEV_0008\HALExtension`.
   - Matches inbox Windows 26100 HAL Extension INFs verbatim (`[SignatureAttributes.HalExt] HalExt=true`). `winload.efi` resolves the bare DLL filename strictly under `%SystemRoot%\System32\`.
   - Requires the Microsoft **HAL Extension** signing channel (separate from standard PnP WHQL / Attestation signing; test-signed locally with `OEM_HAL_Extension_Test_Cert_2017.pfx`).
2. **`drivers/AppleMesaBio/AppleMesaBio.inx`**
   - `AdapterCopyFiles = 11,WinBioPlugIns` and 8 `HKLM\SYSTEM\CurrentControlSet\Services\WbioSrvc\Databases\{...}` entries.
   - Matches Microsoft's WBDI `Class=Biometric` INF specification (`WbioSrvc` loads plug-in DLLs only from `%SystemRoot%\System32\WinBioPlugIns\`). The kernel driver `AppleMesaBio.sys` runs from DIRID `13`.
3. **`drivers/AppleAvd/AppleAvd.inx`**
   - 37 `HKLM` entries under `SOFTWARE\Microsoft\Windows Media Foundation\HardwareMFT`, `SOFTWARE\Classes\CLSID\{A5D81420-...}` (H.264, HEVC, VP9 `#465`, and AV1 `#467`), and `SOFTWARE\Classes\MediaFoundation\Transforms\...`, with `InprocServer32` pointing directly into the DriverStore (`%13%\AuroraVideoDecMft.dll`).
   - Verified byte-for-byte against `DllRegisterServer` by `tests/test_avd_mft_inf.py`. Same optional `AddComServer` migration path as `AppleAve`.
4. **`drivers/AppleAve/AppleAve.inx`**
   - 19 `HKLM` entries under `SOFTWARE\Microsoft\Windows Media Foundation\HardwareMFT`, `SOFTWARE\Classes\CLSID\{...}`, and `SOFTWARE\Classes\MediaFoundation\Transforms\...`, with `InprocServer32` pointing directly into the DriverStore (`%13%\AuroraVideoEncMft.dll`).
   - Verified byte-for-byte against `DllRegisterServer` by `tests/test_ave_mft_inf.py`. For strictest Windows 11 Driver Package Isolation (`InfVerif /h` without MFT waiver), the COM entries can optionally be migrated to the declarative `AddComServer` INF directive.
5. **`drivers/AppleJpeg/AppleJpeg.inx`**
   - 24 `HKLM` entries under `SOFTWARE\Classes\CLSID\{8C1F6A52-3D0B-4E57-9F16-2A7C4B90D3E8}` (`InprocServer32` pointing directly into the DriverStore `%13%\AuroraJpegWic.dll`, pixel formats, and JPEG SOI signature pattern) and `CATID_WICBitmapDecoders` (`SOFTWARE\Classes\CLSID\{7ED96837-96F0-4812-B211-F13C24117ED3}\Instance\{8C1F6A52-3D0B-4E57-9F16-2A7C4B90D3E8}`).
   - Verified byte-for-byte against `DllRegisterServer` by `tests/test_jpeg_wic_inf.py`. Same optional `AddComServer` migration path for strictest Driver Isolation.

### 3.2 Tracked WHCP Remediation Items (4 INFs — 13 `--strict-whcp` Findings)

These 4 INFs intentionally retain live hardware workarounds today so existing
Macs do not regress. Running `python3 tests/check-whql-hvci-readiness.py --strict-whcp`
enumerates all 13 items deterministically:

1. **`drivers/AppleAgxWddm/AppleAgxWddm.inx` (3 items — InfVerif 1304 & 1308):**
   - `HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation\RealTimeIsUniversal = 1` (**InfVerif 1304**): workaround for Apple Silicon's UTC SPMI RTC. **WHQL fix:** move to the Windows installer / OS provisioning package (`.ppkg`).
   - `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` (**InfVerif 1304**): legacy fallback alongside the DCH-compliant `HKR,,VulkanDriverName = "%13%\asahi_d3dkmt_icd.json"`. **WHQL fix:** drop the `HKLM` fallback once Khronos Loader D3DKMT discovery is validated across all workloads.
   - `DelReg` `HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\DisableAutoAcpiPostDeivce` (**InfVerif 1304 / 1308**): cleanup for an obsolete typo key on legacy upgrades. **WHQL fix:** remove `AppleAgxWddm_ObsoletePostPolicy` once legacy J414s systems have migrated.
2. **`drivers/ApplePmp/ApplePmp.inx` (4 items — InfVerif 1304):**
   - `HKLM\SYSTEM\CurrentControlSet\Control\Power\PowerSettings\...\DefaultPowerSchemeValues\...` enables the Windows Settings "Power mode" slider on ARM64.
   - **WHQL fix:** replace raw `HKLM` `AddReg` writes with the declarative INF `AddPowerSetting` directive or an OS provisioning package (`.ppkg`).
3. **`drivers/AppleCpuFreqPep/AppleCpuFreqPep.inx` (2 items — InfVerif Driver Isolation + H2 2027 non-PnP policy):**
   - Boot-start (`StartType = 0`, `LoadOrderGroup = Base`) Primitive INF (`[DefaultInstall.NT$ARCH$]`) using `DefaultDestDir = 12` and `ServiceBinary = %12%\AppleCpuFreqPep.sys`, pinned by `Install-AppleCpuFreqPep.ps1` and `tests/e2e/cpufreq-pep-safety.py`.
   - **WHQL fix:** migrate `AppleCpuFreqPep` to an ACPI-enumerated PnP device (`ACPI\AURAPEP0`) or DIRID `13` Primitive INF (updating `Install-AppleCpuFreqPep.ps1` to resolve the DriverStore `ImagePath`), noting Microsoft's H2 2027 deprecation of attestation signing for non-PnP software drivers.
4. **`drivers/AppleSdHost/AppleSdHost.inx` (4 items — InfVerif Isolation & 1304):**
   - `AppleSdHostFilter_CopyFiles = 12` and `ServiceBinary = %12%\AppleSdHostFilter.sys` (pinned by `drivers/AppleSdHost/tests/run-host-tests.sh` to prevent live-upgrade `0xC000038E` reload conflicts on J414s; `AppleSdHost.sys` and `DefaultDestDir` already use DIRID `13`). **WHQL fix:** migrate the upper filter to DIRID `13` and allow PnP to schedule a reboot on live upgrade.
   - `HKLM\SYSTEM\CurrentControlSet\Services\Sdhost\Parameters\{DisableRuntimePower,ForceF0State}` (**InfVerif 1304**): overrides inbox `sdport.sys` runtime power flags (`Glass#273`, `Glass#189`). **WHQL fix:** move configuration out of the INF into the installer or seek WHCP errata.

### 3.3 Non-`C:\Windows` SystemRoot References (Compliant)

- `drivers/AuroraUasp/AuroraUasp.inx`: `HKR,,EventMessageFile,0x00020000,"%%SystemRoot%%\System32\iologmsg.dll"` matches Microsoft's inbox `storahci.inf` / `storvsc.inf` `REG_EXPAND_SZ` event-log pattern.
- `drivers/AppleMtpHid/AppleMtpHid.inx`: `HKR,"Parameters","FirmwarePath",0x00000002,"\SystemRoot\System32\drivers\tpmtfw.bin"` is a kernel NT object-manager path (`FLG_ADDREG_NOCLOBBER`) pointing to user-extracted out-of-tree board firmware.

---

## 4. Readiness Against Microsoft's H2 2027 WHQL / WHCP & OSSign Policy (`Glass#280`, `Glass#284`)

Microsoft announced that starting in **H2 2027**:
1. **Production drivers shipping to retail users require HLK testing and WHCP (WHQL) certification** — attestation signing is restricted to pre-release testing and Windows Insider validation, and is no longer enabled by default for new Hardware Developer Program accounts.
2. **Non-PnP software drivers** are being deprecated from attestation signing (H2 2027 for new partners; H1 2028 for existing partners).

### Recommended Certification & Signing Phasing

| Phase | Target Drivers | Code / INF Status Today | Remaining External Prerequisites |
|---|---|---|---|
| **Phase 1: Boot, Storage, Input, Core PnP** | `AppleNvme`, `AppleMtpHid`, `AppleSpi3Diag`, `AppleSmc*` (5), `AppleKbdBacklight`, `AppleDart`, `AppleSerial`, `AuroraUasp`, `AppleTypeC`, `AppleUsb4`, `AppleUsb4Net`, `AppleCentauri*` (4), `AppleBcm*` (3) | **100% HVCI & `--strict-whcp` DCH clean** | Partner Center / OSSign account + reproducible public ARM64 build pipeline + HLK test runs on target Apple Silicon hardware |
| **Phase 2: Display, Audio, Camera, Biometric, Media** | `AppleDisplayExt`, `AppleDisplayExtIdd`, `AppleDpAudio`, `AppleAopAudio`, `AppleAopSensors`, `AppleMcaAudio`, `AppleIsp`, `AppleAne`, `AppleAvd`, `AppleAve`, `AppleJpeg`, `AppleProRes`, `AppleScaler`, `AppleSepAttest`, `AppleMesaBio` | **100% HVCI clean**; 11/15 100% `--strict-whcp` clean (`AppleAvd`, `AppleAve`, `AppleJpeg`, and `AppleMesaBio` use sanctioned class exceptions) | HLK class suites (Audio / Camera / WBDI / Display) + WHQL submission |
| **Phase 3: Remaining 4 Remediation INFs + HAL Ext** | `AppleAgxWddm`, `ApplePmp`, `AppleCpuFreqPep`, `AppleSdHost`, `AicHal`, `AppleTso` | **100% HVCI clean**; 13 tracked INF remediation items across 4 INFs | Resolve the 13 `--strict-whcp` INF items above; wrap `AppleTso` in a PnP/Primitive INF if shipped; submit `AicHal` through Microsoft's HAL Extension signing program |

---

## 5. Verification Commands

```bash
# 1. Source, build-script, and Universal DCH INF audit (default CI gate)
python3 tests/check-whql-hvci-readiness.py

# 2. Strict WHCP mode (lists the exact 13 remaining pre-WHQL INF remediation items)
python3 tests/check-whql-hvci-readiness.py --strict-whcp

# 3. Full PE binary HVCI verification on freshly cross-compiled ARM64 drivers
python3 tests/check-whql-hvci-readiness.py --pe-dir /path/to/built/arm64/drivers

# 4. Run checker failure-mode test suite
pytest tests/test_whql_hvci_readiness.py
```
