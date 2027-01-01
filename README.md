<div align="center">

<img src="docs/assets/glass-logo.png" alt="Glass — Aurora Silicon Windows Logo" width="112" />

# Glass

**Open-source Windows 11 ARM64 drivers, `AicHal`, Borealis GPU stack, and bring-up tooling for Apple Silicon Macs** — part of the [Aurora Silicon](https://github.com/aurora-silicon) project.

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Branch: unified-windows](https://img.shields.io/badge/branch-unified--windows-2ea44f.svg)](https://github.com/aurora-silicon/Glass/tree/unified-windows)
[![Platform: Windows 11 ARM64](https://img.shields.io/badge/Windows%2011-ARM64-0078D6.svg)](#hardware-support)
[![macOS Firmware: 27.2 / 27.3](https://img.shields.io/badge/macOS%20firmware-27.2%20%2F%2027.3-555555.svg)](#external-firmware)
[![PRs Welcome](https://img.shields.io/badge/PRs-welcome-brightgreen.svg)](#contributing)

[Stack](#stack) · [Highlights](#highlights--benchmarks) · [Hardware Support](#hardware-support) · [Subsystem & Driver Matrix](docs/driver-unification.md) · [Architecture](#architecture) · [External Firmware](#external-firmware) · [Build & Test](#build-and-test) · [Contributing](#contributing)

</div>

> [!WARNING]
> Glass is experimental research software targeting the **macOS 27.2 / 27.3** firmware
> baselines (with runtime `26B123` / `26C60`–`26C62` GPU & DCP detection). It requires Windows Test Signing (`bcdedit /set testsigning on`) and
> can crash Windows, corrupt data, or leave a test machine needing recovery.
> Always use disposable installations and verified backups.

---

## Stack

Active Windows-on-Apple-Silicon development across Aurora Silicon lives on the
**`unified-windows`** branch. Legacy per-board branches (`j813-windows`,
`j516c-windows`, `j804-windows`) have been merged and retired; `aura`'s `main`,
`mesa`'s `aurora-wip`, and `speakerguardd`'s `main` track the Linux stack.

| Repository | Branch | Role |
| :--- | :--- | :--- |
| [`aurora-silicon/Glass`](https://github.com/aurora-silicon/Glass/tree/unified-windows) *(this repo)* | **`unified-windows`** | Windows 11 ARM64 kernel drivers, `AicHal`, Borealis GPU KMD/UMD, companion apps, and host test suites |
| [`aurora-silicon/aura`](https://github.com/aurora-silicon/aura/tree/unified-windows) | **`unified-windows`** | EL2 bootloader and Windows hypervisor (`FEAT_NV2`, M1 `SW-vEL2`, vGIC / GICv2m, hardware handoff, USB proxy) |
| [`aurora-silicon/mu`](https://github.com/aurora-silicon/mu/tree/unified-windows) | **`unified-windows`** | Project Mu UEFI firmware, AuroraBios setup/NVRAM/USB boot, AuroraCSM (x86/x86_64 CSM), and per-Mac ACPI tables |
| [`aurora-silicon/mesa`](https://github.com/aurora-silicon/mesa/tree/unified-windows) | **`unified-windows`** | Borealis user-mode GPU drivers: Vulkan 1.4 (`vulkan_asahi.dll`), ARM64X D3D12 (`AuroraD3D12.dll`), D3D11, and OpenGL |
| [`aurora-silicon/speakerguardd`](https://github.com/aurora-silicon/speakerguardd/tree/unified-windows) | **`unified-windows`** | Speaker protection & voicing engine (`sgv2-core`, `aurora-speaker-tuning`, Windows Audio APO `sgv2_apo.dll`, and `speakerguardd.exe` lease supervisor) |
| [`aurora-silicon/aurora-installer`](https://github.com/aurora-silicon/aurora-installer) | **`main`** | Extracts per-machine macOS vendor firmware (`ESP:\vendorfw\`) for Windows and Linux |

```sh
git clone -b unified-windows https://github.com/aurora-silicon/Glass.git
git clone -b unified-windows https://github.com/aurora-silicon/aura.git
git clone -b unified-windows https://github.com/aurora-silicon/mu.git
git clone -b unified-windows https://github.com/aurora-silicon/mesa.git
git clone -b unified-windows https://github.com/aurora-silicon/speakerguardd.git
git clone -b main            https://github.com/aurora-silicon/aurora-installer.git
```

---

## Highlights & Benchmarks

- **Borealis GPU Stack & Universal PMP:** Unified WDDM driver (`AppleAgxWddm` `0.1.974.0`, chunked UMA slab allocator, EL1 direct-WB cache clean, G17 firmware recovery, smooth brightness ramp `#139`, panel-off surface release `#200`/`#208`), universal M1–M6 Power Management Processor (`ApplePmp` `1.0.10.0`), and Mesa Borealis (Vulkan 1.4, ARM64X D3D12, D3D11, OpenGL) — hardware DWM, AppContainer/UWP apps, **120 Hz ProMotion HDR**, Mesh Shaders + Ray Query, G15C hardware `SOFT_FAULTS` & Gen9 depth compression, WDDM 2.4 Task Manager GPU temperature, and 4-port USB-C DP Alt-Mode + built-in HDMI 2.1 external displays & SIO v10 audio (`AppleDisplayExt` + `AppleDisplayExtIdd` + `AppleDpAudio`).
- **Unified M-Series Deep Sleep (S0ix, S4 Hibernate & Fast Startup):** Unified M1–M6 Modern Standby coordinator (`AppleCpuFreqPep` + Aura `HV_HVC_AURASLP` + SLC ways-off / retained-multicast + cluster power-gating + zero standby spin loops + HID lid/power buttons + keyboard backlight idle-off) and Windows S4 Hibernate / Fast Startup resume (`#185`/`#189`/`#200`/`#209`) — hardware-verified across consecutive S0ix cycles on `j813` (`10.63 W → 3.70 W`, `−65%`) and `j516c` (`26.46 W → 11.27 W`), plus S4 hibernate and Fast Startup resume on `j516c` and `j514s`.
- **UEFI Secure Boot, Measured Boot, SEP Attestation & Universal Touch ID:** Full Secure Boot (with AuroraBios toggle & CSM lockout policy) and Measured Boot across `aura`/`mu`, universal read-only `AppleSepAttest` (`ACPI\AURASEC0`) + `aurora-attest`, and universal M1–M6 ADT-driven Windows Hello Touch ID (`AppleMesaBio` `0.1.20.6` + `AppleMesaBioAdapter`, `ACPI\NTAS00B0`, live-verified on `j804`, `j516c`, and `j514s`).
- **Hyper-V & WSL2:** Nested virtualization on M3/M4/M5/M6 (`FEAT_NV2`) and **M1 (`SW-vEL2`)** with emulated GICv3 / GICv2m PCIe MSI and a persistent AuroraBios toggle.
- **AuroraBios & AuroraCSM:** Native HiDPI UEFI setup with ESP NVRAM, USB/PXE boot, and an x86/x86_64 BIOS & UEFI CSM powered by an AArch64 hardware-TSO JIT.
- **Haptic Force Touch & `AuroraControl`:** Native Windows 11 Haptic Precision Touchpad, Taptic Engine Force Touch, palm rejection, Fn/Globe HID TLC, DockChannel lost-data recovery (`#198`), and a companion control panel for trackpad, backlight, fans, thermals, DVFS, and 80% charge limit.
- **Daily-Driver I/O:** Async NVMe (with per-partition LBA fence & S4 dump hardening), Wi-Fi 6/7 (up to **400+ Mbps**) & Bluetooth (including Broadcom HFP voice audio `#187`), **40 Gbps USB4/TBIP Ethernet**, **USB4 Gen4 (Thunderbolt 5 80 Gbps)** probing (`#182`), Thunderbolt eGPU ReBAR, native **UASP USB storage (`AuroraUasp` `#183`)**, MagSafe 3 HPM5 (`#173`), protected speaker audio (`AppleAopAudio` / `AppleMcaAudio` + `speakerguardd` v2), GL9755 SD card reader (`AppleSdHost`), FaceTime camera with **ISP+ANE MLVNR denoising** (`#142`/`#197`/`#199`), Neural Engine, ADT-capped DVFS, and **automatic x86/x64/Prism hardware TSO (`AppleTso` `#213`)**.
- **MIT-Licensed & Host-Testable:** All Glass drivers are MIT-licensed, with **47 drivers exposing portable C11 host test suites** (`43` run in `tools/driver test all` + 4 standalone suites) runnable on Linux or macOS without a Mac or WDK.

### Benchmarks (Windows 11 ARM64)

| Mac Model | Board / SoC | Geekbench 7 CPU (SC / MC) | Geekbench 7 GPU (Vulkan) | GravityMark 1.89 Vulkan (`2560×1440`, 200k) |
| :--- | :--- | :--- | :--- | :--- |
| **MacBook Pro 16" (M3 Max, 16C / 40c G15C)** | `j516c` / `T6031` | **2,348 / 22,349** (`90.5%` of macOS, `9.52×` scaling) — [result](https://browser.geekbench.com/v7/cpu/1038053) | **109,188** (`108.6%` of macOS OpenCL, `109.2%` of RTX 4060) — [result](https://browser.geekbench.com/v7/gpu/515513) | **16,934** (**101.4 FPS**, Scene 3 `118.1 FPS`; `13.30 TFLOPS FP32` / `355.5 GB/s`) |
| **MacBook Air 13" (M5, 10C / 10c G17G)** | `j813` / `T8142` | **2,958 / 11,907** — [result](https://browser.geekbench.com/v7/cpu/1038891) | **44,295** (`~110.7%` of macOS M5 Metal) — [result](https://browser.geekbench.com/v7/gpu/515521) | **9,242** (**55.3 FPS**, `90.2%` of macOS M5 Air Metal) |

---

## Hardware Support

| Mac Model | Board | SoC / GPU | Status | Working Highlights |
| :--- | :--- | :--- | :--- | :--- |
| **MacBook Air 13" / 15" (M5)** | `j813` / `j815` | `T8142` / G17G | Primary | Native D3D12/D3D11/Vulkan GPU (`0.1.974.0`, G17 recovery), `ApplePmp`, DP Alt-Mode external display, Modern Standby S0ix + S4 Fast Startup resume, Secure Boot + SEP attestation, Hyper-V/WSL2, NVMe, Force Touch, N1 Wi-Fi 6/7 & BT, protected 6-ch AOP audio, USB4/eGPU & `AuroraUasp`, Camera (ISP+ANE MLVNR), NPU, Sensors, DVFS & auto-TSO |
| **MacBook Pro 16" (M3 Max)** | `j516c` | `T6031` / G15C | Primary | 120 Hz ProMotion HDR GPU (Mesh/Ray Query, G15C `SOFT_FAULTS`), `ApplePmp` dynamic floor, Modern Standby S0ix + S4 hibernation/Fast Startup, Secure Boot + SEP attestation, Windows Hello Touch ID (`AppleMesaBio`), FaceTime Camera (`AppleIsp`), 6-amp MCA speakers + CS42L84 jack + AOP 3-mic array, built-in HDMI 2.1 + 4-port DP/HDMI audio, Hyper-V/WSL2, NVMe, Force Touch, 350–400+ Mbps Wi-Fi & BT (+ HFP voice), 40 Gbps USB4Net/eGPU & `AuroraUasp`, GL9755 SDXC, Dual Fans, DVFS & auto-TSO |
| **MacBook Pro 14" (M3 Pro)** | `j514s` | `T6030` / G15S | Full desktop | `AppleAgxWddm` G15S GPU (native Mesa D3D11 default, D3D12, Vulkan 1.4, OpenGL/Zink; 120 Hz ProMotion internal display, G15S watchdog/TDR recovery `#303`, 4 GiB VRAM cap on <24 GiB Macs `#328`), built-in HDMI 2.1 (`#175`/`#277`) + USB-C DP Alt-Mode + SIO-DMA DP/HDMI audio (`#176`), `AppleAvd`/`AppleAve` hardware video decode/encode, `AppleIsp` camera, `AppleAne` NPU, `ApplePmp`, Modern Standby S0ix + S4 Hibernate/Fast Startup (`#189`/`#209`/`#327`), `AppleSepAttest`, Windows Hello Touch ID (`AppleMesaBio` `#242`), `AicHal`, NVMe, Force Touch MTP input, 6-amp `AppleMcaAudio` speakers with board-calibrated LR4 DSP (`#257`/`#363`) + CS42L84 jack (`#177`) + `AppleAopAudio` 3-mic array/broker (`#170`/`#350`), `AppleSdHost` GL9755 SDXC, USB-C/USB4 & `AuroraUasp` Quick Removal storage (`#183`/`#359`), Broadcom BCM4388 Wi-Fi/BT (+ HFP `#187`), SMC/Battery/80% charge limit/Sensors, DVFS & auto-TSO (`#213`) ([`targets/j514s/`](targets/j514s/README.md)) |
| **MacBook Pro 14" (M6)** | `j804` | `T8152` / G18G | Unified bring-up (host-verified) | Unified 4-tier `AppleAgxWddm` (`AURA8151`), `AppleNvme` (`NTAS2004`), `AicHal` (`T815AIC3`), `AppleMtpHid` (`NTAS0050`), `AppleTypeC`/`AppleUsb4`, `AppleCentauriBus` (`AURA8130`), `AppleIsp`, `AppleAne`/`AppleAvd`/`AppleAve` (live ADT), `AppleAopAudio` (`speakerguardd` v2), `AppleAopSensors`, `AppleMesaBio`, and `AppleCpuFreqPep`; awaiting physical HW test |
| **MacBook Air 13" (M1)** | `j313` | `T8103` / G13G | Active bring-up | Windows 11 desktop, native AIC1 + `SW-vEL2` Hyper-V/WSL2, G13G `AppleAgxWddm` + Direct DCP merged, NVMe, SPI3 keyboard/trackpad, BCM4378 Wi-Fi, USB-C xHCI, `AppleMcaAudio` + `speakerguardd` v2 interlock, SMC/Battery, DVFS & auto-TSO |
| **MacBook Pro 16" (M1 Pro)** | `j316s` | `T6000` / G13S | Driver bring-up | `AicHal`, `AppleNvme`, `AppleCpuFreqPep`, `AppleDart`, `AppleSpi3Diag` (`#116`), `AppleBcmWifi` BCM4387 (`#115`), `AppleMcaAudio` speakers/headphones (`#114`), and 120 Hz ProMotion `AppleAgxWddm`/`AppleDisplay` (`#117`/`#120`) merged in Glass; companion `aura`/`mu` PRs WIP |
| **MacBook Air 13" (M3)** | `j613` | `T8122` / G15G | Bring-up | `AicHal`/`AppleAic`, `AppleNvme` (`T8122`), `AppleSmcGpio` MTP reset pin, and `AppleMtpHid` WinPE relative mouse merged (`#154`) |
| **MacBook Pro 14" (M5)** | `j704` | `T8142` / G17G | Bring-up | Windows 11 boots from internal NVMe with keyboard/trackpad, BCM4388 Wi-Fi/BT, and GPU on locally modified or out-of-tree drivers (unmodified Glass drivers not yet tested); `AppleAgxWddm` J704 profile (`#129`) merged, pending HW sign-off; companion `mu` PR WIP |
| **MacBook Pro 14" (M5 Pro)** | `j714s` | `T6050` | Bring-up | Canonical `drivers/` via `tools/driver` (legacy target fork retired): `T6050` NVMe (`NTAS2004`), AIC3 CSRT + V2m MSI `[1824, 1856)`, binned `AppleCpuFreqPep`, `AppleTypeC` combo-PHY, and `AppleUsb4` Gen4 (TB5 80 Gbps) merged (`#181`/`#182`; [`targets/j714s/`](targets/j714s/windows/README.md)) |
| **Apple M4 Family (MBA 13", Mac mini, MBP 16" Pro/Max)** | `j713` / `j773g` / `j616s` / `j616c` | `T8132` / `T6040` / `T6041` (G16) | Bring-up (host-built) | Canonical Aura/Mu/Glass M4 bring-up merged (`#221`, `aura#1077`, `mu#93`): 42-bit vGIC/GICv2m + AIC3 CSRT, NVMe, Type-C/USB4, DCP/Display, AOP/ADMAC audio, PMP, 4 clean-sealed Mu FDs & Mesa G16 ready; awaiting physical M4 hardware boot |
| **MacBook Pro 14" (M2 Pro)** | `j414s` | `T6020` / G14S | Reference | Reference bring-up profile ([`targets/j414s/`](targets/j414s/)) |

> [!NOTE]
> Sibling Macs on the same SoC (such as M5 Pro/Max variants, M3 Max 14"
> `j514c`/`j514m`, M3 Pro 16" `j516s`, or non-pilot M4 boards like `j604`/`j715`/`j614s`/`j614c`)
> share silicon foundations but are untested unless listed above. A18 Pro Macs
> are not yet supported; Apple M4 family bring-up (`T8132`/`T6040`/`T6041`) is
> merged and host-verified, pending first physical M4 silicon boot.
>
> **Detailed Subsystem Status & Driver Unification Matrix:** See
> **[`docs/driver-unification.md`](docs/driver-unification.md)** for the
> single-source-of-truth matrix covering every subsystem, active driver binary,
> bring-up mechanism (ACPI / PCIe / CSRT / HVC / carrier), and remaining
> unification gaps across all supported Macs.

---

## Architecture

Apple Silicon Macs do not expose standard PC/SBSA ACPI, PCIe, or GPU interfaces.
Glass sits at the Windows 11 ARM64 OS boundary alongside `aura`, `mu`, `mesa`, and `speakerguardd`:

```mermaid
flowchart TB
    iboot["Apple iBoot (1TR custom boot object)"]
    aura["aura — EL2 Hypervisor (FEAT_NV2 / M1 SW-vEL2, vGIC, Hardware Handoff)"]
    mu["mu — Project Mu UEFI, AuroraBios, AuroraCSM, Per-Mac ACPI / CSRT"]
    win["Windows 11 ARM64 Kernel & User Mode"]

    subgraph glass["Glass (MIT)"]
        hal["AicHal · AppleCpuFreqPep · ApplePmp · AppleSepAttest · AppleMesaBio · AppleTso"]
        gfx["Borealis KMD — AppleAgxWddm (Unified Render + DCP) · AppleDisplayExt / Idd · AppleDpAudio"]
        io["AppleNvme · AppleMtpHid · AppleIsp · AppleAne · AppleAvd / AppleAve · AuroraUasp"]
        net["Wireless (Centauri* / Bcm*) · SMC / AOP / MCA · USB-C / USB4 / USB4Net · SDHost"]
        um["Borealis UMD (umd/) · Companion Apps (AuroraControl, AuroraFanControl)"]
    end

    mesa["mesa — Borealis UMDs (ARM64X D3D12, D3D11, Vulkan 1.4, OpenGL)"]
    sgv2["speakerguardd — Speaker Protection Supervisor & Windows APO (sgv2-core)"]

    iboot --> aura --> mu --> win
    win --- hal
    win --- gfx
    win --- io
    win --- net
    win --- um
    gfx <--> mesa
    io <--> sgv2
```

---

## External Firmware

No proprietary Apple firmware, calibration blobs, or Microsoft WDK binaries are
distributed in this repository. During installation,
[`aurora-installer`](https://github.com/aurora-silicon/aurora-installer) extracts
per-machine firmware onto `ESP:\vendorfw\`. On Windows 11, run
[`tools/stage-aurora-vendorfw.ps1`](tools/stage-aurora-vendorfw.ps1) as
Administrator to verify SHA-256 digests and stage into
`C:\Windows\System32\drivers\aurora-firmware\`:

```powershell
powershell -ExecutionPolicy Bypass -File tools\stage-aurora-vendorfw.ps1
```

| Driver | Staged Firmware / Calibration Path |
| :--- | :--- |
| `AppleIsp` | `aurora-firmware\apple\isp_2224_01XX.dat` (`j813`/`j804`) · `isp_1921_01XX.dat` (`j516c`) |
| `AppleAopSensors` | `aurora-firmware\apple\aop-als-cal.bin` · `<board>-aop-als-cal.bin` |
| `AppleCentauriBus` | `aurora-firmware\apple\centauri\<board>-ftab.bin` *(pass `-ProvisionCentauriHash`)* |
| `AppleMesaBio` | `aurora-firmware\apple\mesacal-<board>.bin` (e.g. `mesacal-j804.bin`, `mesacal-j516c.bin`, `mesacal-j514s.bin` via `_DSD` `"ntasp,board"`) · `msrk-<board>.bin` |
| `AppleBcmWifi` / `AppleBcmBluetooth` | `C:\NTASI\wireless\manifest.json` *(or `FirmwarePackagePath` registry value)* |
| `AppleMtpHid` | User-extracted `tpmtfw.bin` *(via device `FirmwarePath`)* |
| `AppleMcaAudio` / `speakerguardd` | `aurora-firmware\apple\audio-tuning\` *(per-Mac tuning bundle compiled at runtime by `speakerguardd`)* |

See [`LICENSES.md`](LICENSES.md) for the full firmware and provenance policy.

---

## Build and Test

### Prerequisites

- **Host tests (Linux or macOS):** `cc` / `clang` (with ASan/UBSan), `python3` (`>= 3.10`), and `git`.
- **ARM64 driver cross-build (macOS):** Homebrew `llvm` (`clang-cl`, `lld-link`), `zsh`, `osslsigncode`, and Microsoft **WDK + Windows SDK `10.0.26100.6584`** extracted locally.
- **Optional companion apps:** `.NET 10 SDK` for `apps/AuroraFanControl`.

### Portable Host Tests (No Mac or WDK Required)

```sh
# Kernel safety lint (HVCI / NX-pool & legacy-API bans)
python3 tests/check-kernel-safety.py

# Portable C11 driver host test suites (ASan/UBSan; 47 drivers testable, 43 in batch `all`)
tools/driver list
tools/driver test all

# Individual driver gates
drivers/AppleAgxWddm/tests/run-host-tests.sh
```

### Cross-Build ARM64 Drivers on macOS

Build the exact ARM64 driver set for any Apple Silicon Mac SKU in parallel
(see [`docs/mac-sku-profiles.md`](docs/mac-sku-profiles.md)):

```sh
tools/driver profile list
tools/driver profile show j516c

AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/driver profile build j516c --jobs 8
```

Or build an individual driver directly:

```sh
WDK_ROOT=/path/to/wdk-arm64-26100.6584/package/c \
SDK_ROOT=/path/to/windows-sdk-cpp-26100.6584/package/c \
SDK_LIB_ROOT=/path/to/windows-sdk-cpp-arm64-26100.6584/package/c \
OUT_DIR=/path/to/out \
  drivers/AppleAgxWddm/build-macos.sh
```

On the target Windows 11 ARM64 installation, enable Test Signing
(`bcdedit /set testsigning on`), trust your test certificate in
`LocalMachine\Root` and `LocalMachine\TrustedPublisher`, and install packages
with `pnputil /add-driver <driver>.inf /install`.

---

## Repository Layout

| Path | Purpose |
| :--- | :--- |
| [`drivers/`](drivers/) | 67 Windows ARM64 kernel drivers, `AicHal`, and portable C11 hardware cores (`64` in `tools/driver`, `39` macOS cross-buildable, `47` host-testable) |
| [`common/`](common/) | Shared cross-driver portable libraries (including `common/adt/` Device Tree walker) |
| [`include/`](include/) | Shared IOCTL and cross-driver ABI headers |
| [`drivers/AppleAgxWddm/`](drivers/AppleAgxWddm/) | Shared AGX display miniport and [native ARM64 D3D11 build and verification](integration/agx-native-d3d11/) |
| [`umd/`](umd/) | Optional Triton/DXVK D3D11 backend and diagnostic UMD |
| [`gpu/`](gpu/) | Borealis GPU build overlays (`honeykrisp`, `dxvk`, `vkd3d`, `vulkan-loader`) and test probes |
| [`apps/`](apps/) | Companion Windows apps (`AuroraControl`, `AuroraFanControl`, `AuroraFurMarkVK`) |
| [`auroradbg/`](auroradbg/) | `abg` build, boot, recovery, and guest-control CLI/service |
| [`targets/`](targets/) | Per-machine manifests and profiles (`j414s`, `j514s`, `j714s`) |
| [`integration/`](integration/) | Host/hardware integration and differential test harnesses |
| [`tests/`](tests/) | Repo-wide host contracts, platform test runner, and `check-kernel-safety.py` |
| [`tools/`](tools/) | Unified driver CLI (`tools/driver`), [Mac SKU build profiles](docs/mac-sku-profiles.md) (`tools/profiles/`), signing, packaging, and firmware staging |
| [`docs/`](docs/) | Architecture notes, subsystem guides, [`mac-sku-profiles.md`](docs/mac-sku-profiles.md), and [`driver-unification.md`](docs/driver-unification.md) |
| [`LICENSES/`](LICENSES/) | Full license texts (`MIT.txt`, `GPL-2.0-only.txt`, `Apache-2.0.txt`) |

---

## Contributing

Pull requests are welcome — target **`unified-windows`** on `Glass` (and on
`aura`, `mu`, `mesa`, and `speakerguardd` for cross-repo changes).

| Area | Entry Points | Current Focus |
| :--- | :--- | :--- |
| **Driver Unification** | [`docs/driver-unification.md`](docs/driver-unification.md) | `targets/j714s` and `targets/j804` carrier forks retired, `AppleAgxWddm.inx` consolidated onto `[AppleAgxWddm_Unified_Device]`, and Mu GPU publishers unified under `AuraGenericGpuDevice.c`; next: live `j804` HW sign-off, retiring remaining legacy per-SoC driver HIDs (`ACPI\AURAAGX0` / `NTAS0024`), ACPI-binding `AppleAvd`/`AppleAve`, and landing companion `j316s`/`j704`/`j613`/`j313` PRs |
| **Modern Standby Power & Sleep** | [`drivers/AppleCpuFreqPep/`](drivers/AppleCpuFreqPep/), [`drivers/ApplePmp/`](drivers/ApplePmp/), `aura` / `mu` | S0ix/S4/Fast Startup merged (`#164`/`#189`/`#200`, `aura#927`, `mu#79`); next: generalizing SoC sleep (`aura#1080`/`#1081` `winsleep=5`) & hibernation resume (`aura#1022`) across M1–M6, HW DRIPS (`CYC_OVRD`), and `ACPI000E` wake alarm |
| **Audio** | [`drivers/AppleMcaAudio/`](drivers/AppleMcaAudio/), [`drivers/AppleAopAudio/`](drivers/AppleAopAudio/), [`speakerguardd`](https://github.com/aurora-silicon/speakerguardd/tree/unified-windows) | Protected speakers, jacks & mics merged on `j813`/`j815` (`#57`/`#140`), `j313` (`#98`), `j316s` (`#114`), `j514s` (`#127`/`#170`/`#177`/`#257`/`#350`/`#363`), and `j516c` (`#219`/`mu#91`); Broadcom BT HFP merged (`#187`); next: Centauri N1 BT HFP (`#150`/`#151`) and M4 HW sign-off |
| **USB-C / USB4 & DP Alt-Mode** | [`drivers/AppleTypeC/`](drivers/AppleTypeC/), [`drivers/AppleUsb4/`](drivers/AppleUsb4/), [`drivers/AppleDisplayExt/`](drivers/AppleDisplayExt/) | T6050 Type-C & USB4 Gen4 (TB5 80 Gbps) merged (`#182`), 4-port HDMI 2.1 + SIO v10 DP/HDMI audio merged (`#175`/`#176`/`#219`), `AuroraUasp` merged (`#183`/`#359`); next: `j813` dual-port DP audio (`#134`), `AppleDisplayExtIdd` idle-D3D12 fix, and `j804`/`j313`/`j514s`/M4 parity |
| **Hardware Video (MFT / DXVA)** | [`drivers/AppleAvd/`](drivers/AppleAvd/), [`drivers/AppleAve/`](drivers/AppleAve/) | Media Foundation & DXVA decode/encode integration (`AppContainer` SDDL merged `#112`) and ACPI PnP migration |
| **Portable Core Host Tests** | `drivers/*/tests/run-host-tests.sh`, `tests/` | **No Mac or WDK required** — 47 host-testable drivers (`43` in `tools/driver test all`) run on any Linux or macOS host |

### PR Checklist

1. **Follow the unified model and do not break other devices:** Extend canonical drivers under `drivers/` (preferring runtime ADT/ACPI discovery over per-board forks or hardcoded single-Mac assumptions), explicitly gate silicon- or board-specific quirks, and verify changes do not regress other Apple Silicon Macs (see [`CONTRIBUTING.md`](CONTRIBUTING.md) and [`docs/driver-unification.md`](docs/driver-unification.md)).
2. **Meet provenance and licensing rules:** Include `SPDX-License-Identifier: MIT` on new files (no proprietary binaries, macOS symbols, personal paths, or leaked code).
3. **Run host checks:** Run `python3 tests/check-kernel-safety.py` and `tools/driver test all` (or the affected driver's `tests/run-host-tests.sh`).
4. **Document testing and blast radius:** Include **`Tested:`** and **`Risk: two-way`** (or **`Risk: one-way`**) lines in the PR description naming which Macs/SoCs can be affected.

---

## Security, Licensing & Legal

- **Security:** Report kernel-driver or firmware-parsing vulnerabilities privately via GitHub Security Advisories — see [`SECURITY.md`](SECURITY.md).
- **Licensing:** Glass drivers and original contributions are licensed under the **MIT License** (select files are dual-licensed `GPL-2.0-only OR MIT` or `BSD-2-Clause-Patent OR MIT`, usable under MIT; `auroradbg/native/vdm` is Apache-2.0). See [`LICENSE`](LICENSE) and [`LICENSES.md`](LICENSES.md).
- **Provenance:** Only cleanroom implementations, Asahi/Aurora Linux sources, upstream `aura`/Mu/Mesa work, public Arm/ACPI/UEFI/WDK specifications, and project-owned hardware traces are accepted.
- **Trademarks:** Glass and Borealis Drivers (Aurora Silicon) are independent experimental software, not affiliated with or endorsed by Apple Inc., Microsoft Corporation, Asahi Linux, or NT-for-ASi. Apple, Mac, MacBook Air, MacBook Pro, Apple Silicon, ProMotion, and FaceTime are trademarks of Apple Inc. Windows, Direct3D, and DirectX are trademarks of Microsoft Corporation.

Thanks to Asahi Linux, NT-for-ASi, Aura, Project Mu, TianoCore, Mesa, and all contributors.
