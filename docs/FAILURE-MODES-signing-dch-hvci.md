<!-- SPDX-License-Identifier: MIT -->
# Failure Modes: WHQL, Attestation Signing, HVCI, and Universal DCH Compliance

This document enumerates every concrete failure mode that breaks Microsoft
Hypervisor-Protected Code Integrity (HVCI / Memory Integrity), Windows Hardware
Quality Labs (WHQL / WHCP), Attestation Signing, or Universal DCH INF
validation (`InfVerif /w /h`) across the Glass ARM64 driver fleet (`Glass#280`,
`Glass#284`).

Following the repository failure-mode-first discipline, every rule below is
mapped directly to automated assertions in `tests/test_whql_hvci_readiness.py`
and enforced by `tests/check-whql-hvci-readiness.py`.

---

## 1. PE / Binary HVCI Failure Modes (`FM-HVCI-PE-*`)

### `FM-HVCI-PE-1`: Writable + Executable (`RWX`) PE Section
- **Mechanism:** Any PE section carrying both `IMAGE_SCN_MEM_WRITE` (`0x80000000`)
  and `IMAGE_SCN_MEM_EXECUTE` (`0x20000000`) violates HVCI W^X enforcement.
- **Runtime Symptom:** `ntoskrnl` / `ci.dll` refuses to load the driver under
  HVCI or raises bugcheck `0x139` / `0xFC` / Driver Verifier `0xC4`.
- **Gate:** Every section header in every ARM64 `.sys` and driver `.dll` must
  satisfy `(Characteristics & 0xA0000000) != 0xA0000000`.

### `FM-HVCI-PE-2`: Sub-Page PE Section Alignment (`SectionAlignment < 0x1000`)
- **Mechanism:** ARM64 Windows HVCI enforces page-granular EPT / Stage-2 memory
  permissions at 4 KiB (`0x1000`) boundaries. A driver linked with
  `SectionAlignment < 0x1000` (for example `/ALIGN:32` or `/ALIGN:512`) packs
  code and writable data onto the same 4 KiB page.
- **Runtime Symptom:** HVCI rejects the image at load time (`STATUS_INVALID_IMAGE_FORMAT`
  or Driver Verifier HVCI Code Integrity failure).
- **Gate:** `OptionalHeader.SectionAlignment >= 0x1000` (and power of two) on
  every PE binary, and all ARM64 build scripts explicitly pass `/align:0x1000`.

### `FM-HVCI-PE-3`: Missing Security `DllCharacteristics` or Forbidden `TSAWARE`
- **Mechanism:** Modern ARM64 Windows drivers must opt into DEP, ASLR, and
  64-bit high-entropy ASLR, while native kernel drivers must never advertise
  `IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE` (`0x8000`).
- **Required Bits:**
  - `IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA` (`0x0020`)
  - `IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE` (`0x0040`)
  - `IMAGE_DLLCHARACTERISTICS_NX_COMPAT` (`0x0100`)
- **Forbidden Bits (native kernel `.sys` / HAL ext):**
  - `IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE` (`0x8000`)
- **Gate:** Checked in PE headers (`--pe-dir`) and enforced via explicit linker
  flags (`/nxcompat /dynamicbase /highentropyva /tsaware:no`).

### `FM-HVCI-PE-4`: Control Flow Guard (`GUARD_CF`) Missing or Half-Enabled
- **Mechanism:**
  1. Omitting `/guard:cf` from kernel driver builds disables Control Flow Guard
     (`IMAGE_DLLCHARACTERISTICS_GUARD_CF` = `0x4000`), failing HLK HyperVisor
     Code Integrity Readiness checks.
  2. Linking with `/guard:cf` while omitting `/guard:cf` from `clang-cl`
     compilation flags (observed in `drivers/AppleDisplayExt/build-macos.sh`)
     sets `GUARD_CF` in the PE header from `wdfdriverentry.lib` while leaving
     driver-authored indirect call targets uninstrumented.
  3. Linking `/guard:cf` with `/nodefaultlib` without providing
     `_load_config_used` (e.g., omitting `BufferOverflowU.lib` in UMDF
     `drivers/AppleDisplayExtIdd/build-macos.sh`) sets `GUARD_CF` (`0x4000`)
     in `DllCharacteristics` while leaving `DataDirectory[10]` (`LOAD_CONFIG`)
     zeroed (`LoadConfigTableRVA == 0`, `LoadConfigTableSize == 0`), risking
     `STATUS_INVALID_IMAGE_FORMAT` in CFG-enabled `WUDFHost.exe` and failing
     BinSkim `BA2008` / WHQL CFG checks.
- **Documented Exception:** Early-boot Phase-0 HAL extensions (`AicHal` /
  `HalExtAppleInterruptController.dll`) run before `ntoskrnl` initializes CFG
  dispatch tables and are zero-import images; they intentionally omit `/guard:cf`.
- **Gate:** Build-script audit rejects kernel driver scripts that omit or clear
  `/guard:cf`, and PE audit requires `GUARD_CF` (`0x4000`) on all kernel `.sys`
  images (and on UMDF `AppleDisplayExtIdd.dll`). Whenever `GUARD_CF` is set (or
  required), `inspect_pe_file()` enforces a valid section-mapped `LOAD_CONFIG`
  directory (`DataDirectory[10]`, size `>= 0x94`), `GuardFlags & 0x500 == 0x500`
  (`CF_INSTRUMENTED | CF_FUNCTION_TABLE_PRESENT`), and `GuardCFFunctionCount > 0`.

### `FM-HVCI-PE-5`: Orphan Zero-Characteristic (`Characteristics == 0x0`) Sections
- **Mechanism:** When `lld-link` links against Microsoft WDK ARM64 static
  libraries (`wdfdriverentry.lib`, `bufferoverflowfastfailk.lib`, `libcntpr.lib`)
  without merging MSVC ARM64 metadata helper sections (`_guard_check_icall_`,
  `_guard_dispatch_icall_`, `memcmp_`, `memcpy_`, `memmove_`, `memset_`,
  `strlen_`), `lld-link` emits standalone PE sections with `Characteristics == 0x0`
  (no read, write, execute, code, or data flags).
- **Runtime / Certification Symptom:** Malformed zero-permission PE sections
  waste 4 KiB pages per section and fail static PE integrity / BinSkim / HLK
  image header validation.
- **Gate:** PE audit rejects any section with `Characteristics == 0x0`; all
  shared and standalone ARM64 build scripts merge `_guard_check_icall_=.rdata`,
  `_guard_dispatch_icall_=.rdata`, and `mem*_/strlen_=.text`.

### `FM-HVCI-PE-6`: `FORCE_INTEGRITY` (`0x0080`) Policy Mismatch
- **Mechanism:** Setting `/INTEGRITYCHECK` (`IMAGE_DLLCHARACTERISTICS_FORCE_INTEGRITY`
  = `0x0080`) requires an embedded Authenticode signature on the PE image itself
  (catalog signing alone fails with `STATUS_INVALID_IMAGE_HASH`). Conversely,
  Protected Process / WinBio plug-ins such as `AppleMesaBioAdapter.dll` fail to
  load under `WbioSrvc` if `FORCE_INTEGRITY` is absent.
- **Gate:** PE audit reports `FORCE_INTEGRITY` per image, enforces its presence
  on WinBio plug-in DLLs (`AppleMesaBioAdapter.dll`), and documents exact
  per-driver status for Partner Center embed-signing readiness.

---

## 2. Kernel Source Code HVCI Failure Modes (`FM-HVCI-SRC-*`)

### `FM-HVCI-SRC-1`: Executable Kernel Pool Allocations
- **Mechanism:** Legacy `ExAllocatePool`, `ExAllocatePoolWithTag`,
  `ExAllocatePoolWithQuota`, `ExAllocatePoolWithQuotaTag`,
  `ExAllocatePoolWithTagPriority`, raw `NonPagedPool` (without `Nx`),
  `NonPagedPoolExecute`, `NonPagedPoolCacheAligned`, or
  `POOL_FLAG_NON_PAGED_EXECUTE` allocate executable kernel pool pages.
- **Runtime Symptom:** Instant Driver Verifier HVCI bugcheck `0xC4` (`0x2000` /
  `0x2001`) and WHQL HVCI test failure.
- **Gate:** Full-tree scan across `drivers/` and `common/` (excluding `tests/`)
  rejects all legacy pool allocators and executable pool constants after
  stripping C/C++ comments and string literals.

### `FM-HVCI-SRC-2`: Missing `POOL_NX_OPTIN=1` or Missing `ExInitializeDriverRuntime(DrvRtPoolNxOptIn)`
- **Mechanism:** WDK header inline helpers still call legacy pool routines
  parameterized by `ExDefaultNonPagedPoolType`. Defining `/DPOOL_NX_OPTIN=1`
  without calling `ExInitializeDriverRuntime(DrvRtPoolNxOptIn)` in `DriverEntry`
  leaves `ExDefaultNonPagedPoolType == NonPagedPool` (executable) at runtime.
  Conversely, calling `ExInitializeDriverRuntime(DrvRtPoolNxOptIn)` without
  compiling with `/DPOOL_NX_OPTIN=1` turns the macro into a no-op.
- **Observed Baseline Defect:** 29 kernel drivers (30 `DriverEntry` entry
  points) omitted `ExInitializeDriverRuntime(DrvRtPoolNxOptIn)`, and two
  standalone build scripts (`build-apple-nvme-macos.sh`,
  `build-apple-centauri.py`) omitted `/DPOOL_NX_OPTIN=1`.
- **Gate:** Every kernel-mode `DriverEntry` across `drivers/` must call
  `ExInitializeDriverRuntime(DrvRtPoolNxOptIn)`, and every kernel build script
  must compile with `POOL_NX_OPTIN=1` (directly or via `kmdf-build-common.sh`).

### `FM-HVCI-SRC-3`: Executable Kernel MMIO Mappings
- **Mechanism:** `MmMapIoSpace(` maps MMIO regions RWX on ARM64;
  `MmMapIoSpaceEx` called with `PAGE_EXECUTE*` or without an explicit
  non-executable protection (`PAGE_READWRITE` / `PAGE_READONLY`) creates
  executable kernel mappings.
- **Gate:** Full-tree scan rejects every `MmMapIoSpace(` call and validates
  every `MmMapIoSpaceEx` call's protection expression has no `PAGE_EXECUTE*`
  and resolves to explicit non-executable protection.

### `FM-HVCI-SRC-4`: Executable Kernel MDL Mappings (Missing `MdlMappingNoExecute`)
- **Mechanism:** Calling `MmGetSystemAddressForMdlSafe(Mdl, Priority)` or
  `MmMapLockedPagesSpecifyCache(Mdl, KernelMode, ..., Priority)` without
  ORing `MdlMappingNoExecute` into `Priority` maps kernel system PTEs as
  writable AND executable (RWX) under HVCI.
- **Observed Baseline Defect:** Three real kernel sites omitted
  `MdlMappingNoExecute`:
  - `drivers/AppleAgxWddm/km/AppleAgxWddmMemoryCdd.c` (`MmGetSystemAddressForMdlSafe`)
  - `drivers/AppleAne/AppleAne.c` (`MmMapLockedPagesSpecifyCache(..., KernelMode, ...)`)
  - `drivers/AppleAve/AppleAve.c` (`MmMapLockedPagesSpecifyCache(..., KernelMode, ...)`)
- **Runtime Symptom:** Driver Verifier HVCI Code Integrity bugcheck `0xC4`
  (`0x2002` / `0x2005`) and WHQL HVCI test failure.
- **Gate:** Balanced-parenthesis call scanner across `drivers/` and `common/`
  requires `MdlMappingNoExecute` on every `MmGetSystemAddressForMdlSafe` call
  and every `KernelMode` `MmMapLockedPagesSpecifyCache` call (while allowing
  `UserMode` mappings where `MdlMappingNoExecute` does not apply).

### `FM-HVCI-SRC-5`: Unprotected Contiguous Allocators, Executable Page Re-Protection, and Writable Code Pragmas
- **Mechanism:**
  - `MmAllocateContiguousMemory(` lacks cache/protection control (must use
    `MmAllocateContiguousMemorySpecifyCache` or
    `MmAllocateContiguousMemorySpecifyCacheNode`).
  - `MmProtectMdlSystemAddress` with `PAGE_EXECUTE*` creates executable kernel
    memory at runtime.
  - `#pragma section` / `#pragma code_seg` declaring write+execute sections
    produces RWX segments.
- **Gate:** Full-tree source scan rejects `MmAllocateContiguousMemory(`,
  any `PAGE_EXECUTE*` token in kernel sources, any `MmProtectMdlSystemAddress`
  with execute protection, and any writable-executable `#pragma section`.

---

## 3. DCH / Universal INF (`InfVerif /w /h`) Failure Modes (`FM-DCH-INF-*`)

### `FM-DCH-INF-1`: Missing `PnpLockdown = 1` (InfVerif Error 1324)
- **Mechanism:** Universal/DCH driver packages must set `PnpLockdown = 1` in
  `[Version]` so SetupAPI locks installed binaries against tampering.
- **Gate:** Every `.inx`/`.inf` under `drivers/` must specify `PnpLockdown = 1`.

### `FM-DCH-INF-2`: Non-Isolated Destination Directories / Non-`%13%` Service Binaries (InfVerif Isolation / Errors 1330, 2084)
- **Mechanism:**
  - Every INF that copies files (`CopyFiles`) must declare `[DestinationDirs]`
    with `DefaultDestDir = 13` (DriverStore isolation), and every copied file
    and `ServiceBinary` must reference DIRID `13` (`%13%\...`).
  - INF-only packages with no `CopyFiles` (raw-PDO MEDIA registration,
    Extension INF, inbox `Include`/`Needs` redirect) legitimately omit
    `[DestinationDirs]`, `[SourceDisksNames]`, and `[SourceDisksFiles]`.
- **Documented Exceptions (Explicitly Allowlisted & Ratcheted):**
  1. `drivers/AicHal/HalExtAppleInterruptController.inf`: `AIC.CopyFiles = 11`
     (Microsoft Windows 26100 HAL Extension loader requires `%SystemRoot%\System32\`).
  2. `drivers/AppleMesaBio/AppleMesaBio.inx`: `AdapterCopyFiles = 11,WinBioPlugIns`
     (Microsoft WBDI specification requires `WbioSrvc` plug-in DLLs in
     `%SystemRoot%\System32\WinBioPlugIns\`; kernel `AppleMesaBio.sys` uses DIRID 13).
  3. `drivers/AppleCpuFreqPep/AppleCpuFreqPep.inx`: `DefaultDestDir = 12` and
     `ServiceBinary = %12%\AppleCpuFreqPep.sys` (boot-start `StartType = 0`
     Primitive PEP; pinned by `Install-AppleCpuFreqPep.ps1` and
     `tests/e2e/cpufreq-pep-safety.py`).
  4. `drivers/AppleSdHost/AppleSdHost.inx`: `AppleSdHostFilter_CopyFiles = 12`
     and `ServiceBinary = %12%\AppleSdHostFilter.sys` (shared device upper
     filter kept at stable image path to prevent live-upgrade `0xC000038E`
     while `AppleSdHost.sys` and `DefaultDestDir` use DIRID 13; pinned by
     `drivers/AppleSdHost/tests/run-host-tests.sh`).
- **Gate:** Any other non-13 DIRID, missing `DefaultDestDir = 13` on a
  file-copying INF, or non-`%13%` `ServiceBinary` fails hard.

### `FM-DCH-INF-3`: Unclassified Absolute Registry Writes (`HKLM`/`HKCR`/`HKCU`/`HKU`, InfVerif Errors 1304, 1308)
- **Mechanism:** Universal DCH INFs must isolate registry state under `HKR`.
  Writing or deleting keys under `HKLM` violates InfVerif Error 1304 (and
  `DelReg` on `HKLM` additionally violates Error 1308) unless covered by a
  class-specific Microsoft exception.
- **Classification Enforced by Checker:**
  - **Microsoft-sanctioned class exceptions (allowed in default mode):**
    - `AicHal`: `HKLM\SYSTEM\CurrentControlSet\Control\OSExtensionDatabase\VEN_APPL&DEV_0008`
    - `AppleMesaBio`: `HKLM\SYSTEM\CurrentControlSet\Services\WbioSrvc\Databases\{...}`
    - `AppleAvd`: Media Foundation Hardware MFT decoder registration (`HardwareMFT`,
      `SOFTWARE\Classes\CLSID\{A5D81420-...}`, `SOFTWARE\Classes\MediaFoundation\Transforms\...`)
    - `AppleAve`: Media Foundation Hardware MFT encoder registration (`HardwareMFT`,
      `SOFTWARE\Classes\CLSID\{...}`, `SOFTWARE\Classes\MediaFoundation\Transforms\...`)
    - `AppleJpeg`: Microsoft WIC COM JPEG decoder registration
      (`SOFTWARE\Classes\CLSID\{8C1F6A52-3D0B-4E57-9F16-2A7C4B90D3E8}` and
      `CATID_WICBitmapDecoders` `{7ED96837-96F0-4812-B211-F13C24117ED3}\Instance\{8C1F6A52-...}`)
  - **Known WHCP remediation waivers (tracked, allowlisted in default mode,
    rejected in `--strict-whcp` mode):**
    - `AppleAgxWddm`: `SOFTWARE\Khronos\Vulkan\Drivers` (legacy fallback beside
      DCH `HKR,,VulkanDriverName`), `Control\TimeZoneInformation\RealTimeIsUniversal`,
      `DelReg` of obsolete `Control\GraphicsDrivers\DisableAutoAcpiPostDeivce`
    - `ApplePmp`: `Control\Power\PowerSettings\...\DefaultPowerSchemeValues\...`
    - `AppleSdHost`: `Services\Sdhost\Parameters\{DisableRuntimePower,ForceF0State}`
  - **Forbidden everywhere (fixed immediately, never allowlisted):**
    - Arbitrary vendor `HKLM\SOFTWARE\...` breadcrumbs such as
      `HKLM,"SOFTWARE\NTASP\AppleSdHost","PackageVersion"` (migrated to `HKR`).
- **Gate:** Any new or unclassified `HKLM`/`HKCR`/`HKCU`/`HKU` entry in any INF
  fails immediately; `--strict-whcp` fails on every remaining WHCP remediation
  item so the exact WHQL submission gap is machine-measurable.

### `FM-DCH-INF-4`: Structural INF, `AddService`, `SourceDisks`, `CoInstallers`, and Path Errors
- **Mechanism:**
  - Missing or invalid `DriverVer` (`MM/DD/YYYY,a.b.c.d` or `$DRIVERVER$` stamp).
  - Missing `CatalogFile` (or `CatalogFile.NT...`).
  - Missing `Class` or malformed `ClassGuid`.
  - Missing ARM64 target architecture decoration (`NTarm64` / `NT$ARCH$`) in
    `[Manufacturer]` models (or `[DefaultInstall.NT$ARCH$]` for Primitive INFs).
  - Invalid `AddService` flags (unresolvable `%token%` or reserved bits outside
    SetupAPI `SPSVCINST_*` bitmask `0x00001FFF`).
  - `CopyFiles` referencing a section that does not exist, or copying a file
    missing from `[SourceDisksFiles]` (InfVerif Error 2084), or declaring
    `[SourceDisksFiles]` without `[SourceDisksNames]`, or orphaned files in
    `[SourceDisksFiles]` not referenced by any `CopyFiles`.
  - Presence of legacy `CoInstallers` sections or `AddReg` co-installer hooks
    (InfVerif Errors 1301 / 1307, banned in Universal DCH).
  - Hardcoded Win32 OS paths (`C:\Windows`, `C:\Program Files`, etc.).
- **Gate:** All structural invariants checked across all 44 INF/INX files.

---

## 4. Checker and CI Harness Failure Modes (`FM-CHK-*`)

### `FM-CHK-1`: Comment and Quoted-String False Positives
- **Mechanism:** Naive regexes fire on documentation comments naming banned APIs
  (`MmMapIoSpace`, `NonPagedPool`) or truncate INF lines at `;` inside quoted
  SDDL strings (`"D:P(A;;GA;;;SY)..."`).
- **Gate:** Dedicated parser tests verify C/C++ comment/string stripping
  preserves line numbers and INF parsing preserves `;` inside quotes and `\`
  line continuations.

### `FM-CHK-2`: Stale Waiver / Allowlist Drift
- **Mechanism:** If an allowlisted driver exception is later fixed in source or
  INF, a silent waiver masks regressions if that defect is reintroduced later.
- **Gate:** The checker verifies every allowlisted waiver matches at least one
  present file/entry (ratchet check) and fails if a stale waiver remains.

### `FM-CHK-3`: Empty `--pe-dir` False Green
- **Mechanism:** Running `--pe-dir` against a misconfigured or empty build
  directory could silently inspect zero binaries and exit 0.
- **Gate:** `--pe-dir` fails closed (exit non-zero) if zero `.sys`/`.dll`
  binaries are discovered.

### `FM-CHK-4`: Malformed or Non-ARM64 PE Input
- **Mechanism:** Corrupt, truncated, x64, or PE32 binaries could crash the
  parser with an unhandled `struct.error` or slip past HVCI checks.
- **Gate:** PE inspector validates DOS/PE signatures, PE32+ magic (`0x20B`),
  `IMAGE_FILE_MACHINE_ARM64` (`0xAA64`), section bounds, and returns structured
  findings instead of crashing.
