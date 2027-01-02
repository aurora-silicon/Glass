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
| [`aurora-silicon/mu`](https://github.com/aurora-silicon/mu/tree/unified-windows) | **`unified-windows`** | Project Mu UEFI firmware, AuroraBios setup/NVRAM/USB boot, AuroraCSM (x86/x86_64 CSM), and live-ADT / per-Mac ACPI tables |
| [`aurora-silicon/mesa`](https://github.com/aurora-silicon/mesa/tree/unified-windows) | **`unified-windows`** | Borealis user-mode GPU drivers: Vulkan 1.4 (`vulkan_asahi.dll`), ARM64X D3D12 (`AuroraD3D12.dll`), native D3D11 (`AuroraD3D11.dll`), and OpenGL |
| [`aurora-silicon/speakerguardd`](https://github.com/aurora-silicon/speakerguardd/tree/unified-windows) | **`unified-windows`** | Speaker protection & voicing engine (`sgv2-core`, `aurora-speaker-tuning`, Windows Audio APO `sgv2_apo.dll`, and `speakerguardd.exe` lease supervisor) |
| [`aurora-silicon/aurora-installer`](https://github.com/aurora-silicon/aurora-installer/tree/unified-windows) | **`unified-windows`** *(and `main`)* | Stages Glass driver plans and extracts per-machine macOS vendor firmware (`ESP:\vendorfw\`) for Windows and Linux |

```sh
git clone -b unified-windows https://github.com/aurora-silicon/Glass.git
git clone -b unified-windows https://github.com/aurora-silicon/aura.git
git clone -b unified-windows https://github.com/aurora-silicon/mu.git
git clone -b unified-windows https://github.com/aurora-silicon/mesa.git
git clone -b unified-windows https://github.com/aurora-silicon/speakerguardd.git
git clone -b unified-windows https://github.com/aurora-silicon/aurora-installer.git
```

---

## Highlights & Benchmarks

- **Unified Borealis GPU, Display & PMP Stack (M1–M6):** Unified WDDM display+render miniport (`AppleAgxWddm` `0.1.999.0`) linking shared `common/display/` and `common/dcp/` cores (standalone `AppleDisplay.sys` and `AppleAgxGpu` retired) with consolidated G13–G18 profile-driven resource parsers (`#444`), live-ADT multi-SoC display/DCP board synthesis (`#442`), **native Mesa D3D11 as default (`#369`)** alongside ARM64X D3D12, Vulkan 1.4, and OpenGL/Zink, **dynamic VidMm GPU memory allocation as default** (Mu build flag `NTASI_J813_GPU_LOCAL_POOL=FALSE` recovering ~1 GiB RAM on 16 GiB `j813`: `14.59 / 16.00 GiB` usable with full D3D11/D3D12/Vulkan), hardware MPO3 video overlay plane (`#426`), **120 Hz ProMotion HDR**, J416s opt-in 10-bit/HDR/Display P3 & G14S runtime bridge (`#429`/`#430`/`#443`), J714s G17S + 4-level DART DCP (`#330`), universal M1–M6 `ApplePmp` (`1.0.19.1`, fast-die auto-discovery & Windows Settings Power Modes `#431`/`#432`), and 4-port USB-C DP Alt-Mode (up to 4K144 HDR10/10-bit `#330`) + built-in HDMI 2.1 external displays & SIO v10 audio (`AppleDisplayExt` + `AppleDisplayExtIdd` `0.1.30.1` unified overlapped `IDD_PORT_LINK` `#370`/`#463` + `AppleDpAudio`).
- **Unified M-Series Power, Deep Sleep, Boot-Safe Packaging & Zero-Reboot Live Updates:**
  - Unified M1–M6 boot-start Power Engine Plug-in (`AppleCpuFreqPep` `1.0.0.1`) packaged with an architecture-decorated **Primitive Driver INF (`AppleCpuFreqPep.inx`) and idempotent `Install-AppleCpuFreqPep.ps1`** (`#446`), replacing per-Mac PEP service hacks while preserving operator overrides; integrates live-ADT memory/fabric speed floors, Low Power Mode energy budgeting (`#433`–`#437`), and **default-enabled Modern Standby SoC sleep (`#410`)** + S4 Hibernate / Fast Startup resume (`10.63 W → 3.70 W`, `−65%` on `j813`; `26.46 W → 11.27 W` on `j516c`).
  - **Boot-critical `AppleNvme` `NOCLOBBER` (`0x00000012`) packaging contract (`#446`):** `AppleNvmeSart2`/`Sart3`/`Sart4` combine `SPSVCINST_ASSOCSERVICE | SPSVCINST_NOCLOBBER_STARTTYPE` and `FLG_ADDREG_NOCLOBBER` `DriverParameter` preservation (`#304`), so upgrading an internal-boot Mac with a standard package preserves `Start=0` and operator parameters without risking `0x7B INACCESSIBLE_BOOT_DEVICE`.
  - **Zero-reboot live driver updates:** Non-boot-critical subsystems support seamless live updates without restarting Windows, including `AppleAgxWddm` + `common/display/` GPU/DCP handover (`#428`), `AppleDisplayExt` + `AppleDisplayExtIdd` (`#370`), `AppleSmcGpio` (`#427`), `ApplePmp` (`#367`), `AppleAopAudio` (`#366`), and `AppleUsb4Net` (`#373`).
- **Unified Media, Camera & Neural Engines (M1–M6):** Live-ADT discovery and fail-closed profiles across `AppleAvd` (`0.2.3.0`, multi-SoC M3–M6 video decode including `T6050` `#445`, **hardware Media Foundation decoder MFT `AuroraVideoDecMft.dll` supporting H.264, HEVC, VP9, and AV1 with film grain** `#456`/`#465`/`#467`, sandbox DACL & multi-client isolation `#454`, 4 GiB DART IOVA arena & Gen3 42-bit PTEs `#464`, and `MmAllocatePagesForMdlEx` large DMA buffers `#474`), `AppleAve` (single/dual-engine M3–M6 video encode + MFT/browser integration `#335`/`#338`/`#445`), `AppleIsp` (FaceTime HD camera across M2 Pro–M6 including `T6050` ISP17c `#330`/`#445` and `T8152` 16-window `_CRS` `#457`, Desk View dewarp `#263`/`#399`, camera plugin `#267`, and ANE MLVNR denoising), `AppleJpeg` (`0.3.1.0`, `ACPI\AURAJPG0` + **`AuroraJpegWic.dll` Windows Imaging Component hardware JPEG decoder** `#264`/`#397`/`#414`/`#452`), `AppleProRes` (`ACPI\AURAPRS0` + standalone-built `AuroraProResDec.dll` MFT under `drivers/AppleProRes/mft/` `#376`/`#414`), `AppleScaler` (`ACPI\AURASCL0` `#265`/`#414`), and `AppleAne` (`ACPI\AURAANE0` Neural Engine across M3/M5/M5 Pro/Max/M6 including `T6050`/`T6051` `#440`/`#330`).
- **UEFI Secure Boot, Measured Boot, Emulated TPM 2.0 CRB, SEP Attestation & Universal Touch ID:** Full Secure Boot (with AuroraBios toggle & CSM lockout policy) and Measured Boot across `aura`/`mu`, shared TPM 2.0 CRB wire contract & host transport (`AppleTpmCrb` `#340`/`#347`/`#349` paired with Mu `TPM2`/`MSFT0101` `#125`), universal read-only `AppleSepAttest` (`ACPI\AURASEC0`) + `aurora-attest`, and universal M1–M6 ADT-driven Windows Hello Touch ID (`AppleMesaBio` `0.1.26.3` + `AppleMesaBioAdapter`, `ACPI\NTAS00B0`, live-verified on `j813`, `j516c`, and `j514s`; host-verified on `j804`, plus J704 macOS FDR3 calibration extractor `tools/extract-j704-mesa-calibration.py` `#449`).
- **Hyper-V, WSL2, AuroraBios & AuroraCSM:** Nested virtualization on M2–M6 (`FEAT_NV2`) and **M1 (`SW-vEL2`)** with emulated GICv3 / GICv2m PCIe MSI, dual-die Ultra Aff2 Fast-IPI & >32-CPU masks (`#421`), native HiDPI AuroraBios setup with ESP NVRAM & USB/PXE boot, and AuroraCSM (x86/x86_64 BIOS & UEFI CSM powered by an AArch64 hardware-TSO JIT).
- **Daily-Driver I/O & Wireless:** Async NVMe (16 KiB RTKit buffer alignment `#408`, per-partition LBA fence, S4 dump hardening), Apple N1 Wi-Fi 6/7 (interrupt-driven RX `#419`, 6 GHz + local EAPOL `#330`, zero-touch live-ADT MAC `#421`) & Bluetooth (`0.2.5.1`) + **wideband N1 HFP audio (`AppleCentauriHfpAudio` `#334`)**, Broadcom Wi-Fi (up to **400+ Mbps**) & BT (`0.37.17.5`) HFP (`#187`) with **dual-boot-safe LAA BD_ADDR derivation from live ADT across both Broadcom and N1 (`#468`)** and J704 wireless extractor (`#447`), **40 Gbps USB4Net**, USB-C USB2/USB3 switch parity (`#462`), & **USB4 Gen4 (Thunderbolt 5 80 Gbps) PCIe/DP tunneling (`#182`/`#330`)**, Thunderbolt eGPU ReBAR, native **UASP USB storage (`AuroraUasp` `#183`/`#359`/`#402`)**, Haptic Force Touch (`AppleMtpHid` drag guard `#394`), auto keyboard backlight (`#392`), `AuroraControl`, protected speaker audio (`AppleAopAudio` / `AppleMcaAudio` + `speakerguardd` v2), GL9755 SDXC (`AppleSdHost` S4 hotplug `#412`), and automatic x86/x64/Prism hardware TSO (`AppleTso` `#213`).
- **MIT-Licensed, Host-Testable, HVCI/WHQL-Ready & Contract-Guarded:** All Glass drivers are MIT-licensed, with **53 unique portable C11 host test suites** (54 invocations in `tools/driver test all`) runnable on Linux or macOS without a Mac or WDK, guarded by automated kernel safety lint (`tests/check-kernel-safety.py`), fleet-wide HVCI & Universal DCH readiness checks (`tests/check-whql-hvci-readiness.py` `#455`/`#458`), cross-repo contract parity (`tests/check-cross-repo-contracts.py --strict-repos --strict-cross-repo`), Partner Center CAB packaging & ARM64 release CI ([`.github/workflows/release-drivers-arm64.yml`](.github/workflows/release-drivers-arm64.yml) `#450`, [`docs/signing-and-hvci-readiness.md`](docs/signing-and-hvci-readiness.md), [`docs/ossign-and-whql-submission-guide.md`](docs/ossign-and-whql-submission-guide.md)), and the multi-Mac bring-up doctor (`tools/glass-bringup-doctor.ps1` `#459`).

### Benchmarks (Windows 11 ARM64)

| Mac Model | Board / SoC | Geekbench 7 CPU (SC / MC) | Geekbench 7 GPU (Vulkan) | GravityMark 1.89 Vulkan (`2560×1440`, 200k) |
| :--- | :--- | :--- | :--- | :--- |
| **MacBook Pro 16" (M3 Max, 16C / 40c G15C)** | `j516c` / `T6031` | **2,348 / 22,349** (`90.5%` of macOS, `9.52×` scaling) — [result](https://browser.geekbench.com/v7/cpu/1038053) | **109,188** (`108.6%` of macOS OpenCL, `109.2%` of RTX 4060) — [result](https://browser.geekbench.com/v7/gpu/515513) | **16,934** (**101.4 FPS**, Scene 3 `118.1 FPS`; `13.30 TFLOPS FP32` / `355.5 GB/s`) |
| **MacBook Air 13" (M5, 10C / 10c G17G)** | `j813` / `T8142` | **2,958 / 11,907** — [result](https://browser.geekbench.com/v7/cpu/1038891) | **44,295** (`~110.7%` of macOS M5 Metal) — [result](https://browser.geekbench.com/v7/gpu/515521) | **9,242** (**55.3 FPS**, `90.2%` of macOS M5 Air Metal) |

---

## Hardware Support

| Mac Model | Board | SoC / GPU | Status | Working Highlights |
| :--- | :--- | :--- | :--- | :--- |
| **MacBook Air 13" / 15" (M5)** | `j813` / `j815` | `T8142` / G17G | Primary | Native Mesa D3D11/D3D12/Vulkan GPU (`AppleAgxWddm` `0.1.999.0`, dynamic VidMm default via Mu flag `NTASI_J813_GPU_LOCAL_POOL=FALSE` recovering ~1 GiB RAM: `14.59/16.00 GiB` visible, MPO3 video plane, zero-reboot live updates), `ApplePmp` `1.0.19.1`, DP Alt-Mode external display (`IDD_PORT_LINK`), unified `AppleCpuFreqPep` (LPM energy budget + default SoC sleep + S4 Fast Startup), Secure Boot + SEP attestation, Windows Hello Touch ID (`AppleMesaBio`), Hyper-V/WSL2, boot-safe `AppleNvme`, Force Touch, N1 Wi-Fi 6/7 (IRQ-driven) + BT (dual-boot LAA BD_ADDR `#468`) + wideband HFP (`#334`), protected 6-ch AOP audio, USB4/eGPU & `AuroraUasp`, Camera (Desk View + ISP+ANE MLVNR), `AppleJpeg` WIC (`AuroraJpegWic.dll`), `AppleAvd` (`AuroraVideoDecMft.dll` H.264/HEVC/VP9/AV1) / `AppleAve` / `AppleProRes` / `AppleScaler`, NPU, Sensors & auto-TSO |
| **MacBook Pro 16" (M3 Max)** | `j516c` | `T6031` / G15C | Primary | 120 Hz ProMotion HDR GPU (native Mesa D3D11 default, D3D12, Vulkan 1.4, Mesh/Ray Query, G15C `SOFT_FAULTS`), `ApplePmp` fast-die & Power Modes, unified `AppleCpuFreqPep`, Modern Standby S0ix + S4 hibernation/Fast Startup, Secure Boot + SEP attestation, Windows Hello Touch ID (`AppleMesaBio`), FaceTime Camera (`AppleIsp`), 6-amp MCA speakers (16" model `#391`) + CS42L84 jack + AOP 3-mic array, built-in HDMI 2.1 + 4-port DP/HDMI audio, Hyper-V/WSL2, NVMe, Force Touch, 350–400+ Mbps Wi-Fi & BT (+ HFP voice), 40 Gbps USB4Net/eGPU & `AuroraUasp`, GL9755 SDXC (`#412`), Dual Fans, DVFS & auto-TSO |
| **MacBook Pro 14" (M3 Pro)** | `j514s` | `T6030` / G15S | Full desktop | `AppleAgxWddm` G15S GPU (native Mesa D3D11 default, D3D12, Vulkan 1.4, OpenGL/Zink; 120 Hz ProMotion internal display, G15S watchdog/TDR recovery `#303`, 4 GiB VRAM cap on <24 GiB Macs `#328`), built-in HDMI 2.1 (`#175`/`#277`) + USB-C DP Alt-Mode + SIO-DMA DP/HDMI audio (`#176`), `AppleAvd`/`AppleAve` hardware video decode/encode, `AppleIsp` camera, `AppleAne` NPU, `ApplePmp`, unified `AppleCpuFreqPep`, Modern Standby S0ix + S4 Hibernate/Fast Startup (`#189`/`#209`/`#327`), `AppleSepAttest`, Windows Hello Touch ID (`AppleMesaBio` `#242`), `AicHal`, NVMe, Force Touch MTP input, 6-amp `AppleMcaAudio` speakers with board-calibrated LR4 DSP (`#257`/`#363`) + CS42L84 jack (`#177`) + `AppleAopAudio` 3-mic array/broker (`#170`/`#350`/`#407`), `AppleSdHost` GL9755 SDXC, USB-C/USB4 & `AuroraUasp` Quick Removal storage (`#183`/`#359`/`#402`), Broadcom BCM4388 Wi-Fi/BT (+ HFP `#187`), SMC/Battery/80% charge limit/Sensors, DVFS & auto-TSO (`#213`) ([`targets/j514s/`](targets/j514s/README.md)) |
| **MacBook Pro 14" (M5 Pro)** | `j714s` | `T6050` / G17S | Active bring-up | Full canonical J714s stack merged (`#330`, `mu#121`, `aura#1131`): `AppleAgxWddm` G17S GPU + 4-level DART DCP internal display, 4K144 HDR10/10-bit DP Alt-Mode + DP audio, 3-port TB5 (80 Gbps) PCIe/USB4, N1 6 GHz Wi-Fi + BT, `ApplePmp`, `AppleSmc*`, unified `AppleCpuFreqPep`, `AppleAopAudio`, `AppleIsp` (ISP17c T6050), `AppleAne` (`T6050`/`T6051`), `AppleAvd`/`AppleAve` (`pmgr[46]`), `AppleSdHost`, `AppleNvme` (`NTAS2004`), and AIC3 CSRT + V2m MSI `[1824, 1856)` ([`targets/j714s/`](targets/j714s/windows/README.md)) |
| **MacBook Pro 14" / 16" (M2 Pro)** | `j414s` / `j416s` | `T6020` / G14S | Active bring-up / Reference | `AppleAgxWddm` G14S runtime bridge (`#443`), J416s opt-in 10-bit/HDR/Display P3 scanout on DCP 13.5 (`#430`), display pin rebind fix (`#429`), NVMe (`NTAS2003`), AIC2, MTP input, `AppleMcaAudio`/`AppleAopAudio` (`mu#138`), USB ownership (`mu#139`), `AppleSdHost`, `AppleIsp`, SMC/Battery/Sensors ([`targets/j414s/`](targets/j414s/)) |
| **MacBook Pro 14" (M6)** | `j804` | `T8152` / G18G | Unified bring-up (host-verified) | Unified 4-tier `AppleAgxWddm` (`AURAAGX0` / `_CID` `AURA8151`), `AppleNvme` (`NTAS2004`), `AicHal` (`T815AIC3`), `AppleMtpHid` (`NTAS0050`), `AppleTypeC`/`AppleUsb4`, `AppleCentauriBus` (`AURA8130`), `AppleIsp`, `AppleAne`/`AppleAvd`/`AppleAve` (live ADT), `AppleAopAudio` (`speakerguardd` v2), `AppleAopSensors`, `AppleMesaBio`, and unified `AppleCpuFreqPep`; awaiting physical HW sign-off |
| **MacBook Air 13" (M1)** | `j313` | `T8103` / G13G | Active bring-up | Windows 11 desktop, native AIC1 + `SW-vEL2` Hyper-V/WSL2, G13G `AppleAgxWddm` + live-ADT DCP merged, NVMe (`NTAS2002`), SPI3 keyboard/trackpad, BCM4378 Wi-Fi, USB-C xHCI, `AppleMcaAudio` shared resources (`#122`/`mu#64`) + `speakerguardd` v2 interlock, SMC/Battery, unified `AppleCpuFreqPep` & auto-TSO |
| **MacBook Pro 16" (M1 Pro)** | `j316s` | `T6000` / G13S | Driver bring-up | `AicHal`, `AppleNvme`, `AppleCpuFreqPep`, `AppleDart` (T6000 42-bit DART attach `#442`), `AppleSpi3Diag` (`#116`), `AppleBcmWifi` BCM4387 (`#115`), `AppleMcaAudio` live-ADT shared GPIO/PMGR & amp counts (`#114`/`#441`), and 120 Hz ProMotion `AppleAgxWddm` (`#117`/`#120`/`#442`) merged in Glass; companion `aura`/`mu` PRs WIP |
| **MacBook Pro 16" (M1 Max)** | `j316c` | `T6001` / G13C | Active bring-up | Merged and run on this Mac: Windows 11 desktop from the internal SSD (`mu#128`), board tables (`mu#129`), `aura` T6001 support (`aura#871`/`aura#908`), SPI3 keyboard/trackpad with Fn layer (`#107`). Runs on this Mac with development builds, not all merged yet: `AppleAgxWddm` desktop at 120 Hz on macOS 27.2 firmware, BCM4387 Wi-Fi/BT, headphone jack, USB3 hot-plug, built-in HDMI at 4K60 with audio, SD card read. Open: GPU and Wi-Fi handoff in `aura`, one repeatable Geekbench 7 Vulkan timeout. Speakers are kept off; camera, sleep and Thunderbolt do not work yet or are untested |
| **Apple M4 Family (MBA 13", Mac mini, MBP 16" Pro/Max)** | `j713` / `j773g` / `j616s` / `j616c` | `T8132` / `T6040` / `T6041` (G16) | Bring-up (host-built) | Canonical Aura/Mu/Glass M4 stack merged (`#221`, `aura#1077`/`#1162`, `mu#93`/`#137`): 42-bit vGIC/GICv2m + AIC3 CSRT, `j713` PCIe & input handoff, NVMe, Type-C/USB4, unified `AppleAgxWddm` + live-ADT dynamic DCP (`#442`), `AppleAvd`/`AppleAve` (`T6040`/`T6041` `#445`), AOP/ADMAC audio, PMP, unified `AppleCpuFreqPep`, & Mesa G16 ready; awaiting physical M4 hardware verification |
| **MacBook Air 13" (M3)** | `j613` | `T8122` / G15G | Bring-up | `AicHal`/`AppleAic`, `AppleNvme` (`T8122`), `AppleAvd`/`AppleAve` (`T8122` `#445`), `AppleSmcGpio` MTP reset pin, and `AppleMtpHid` WinPE relative mouse merged (`#154`) |
| **MacBook Pro 14" (M5)** | `j704` | `T8142` / G17G | Bring-up | `AppleNvme` 16 KiB RTKit buffer alignment & table-driven board quirks (`#408`), `AppleAgxWddm` J704 profile (`#129`), `AppleIsp` T8142, Broadcom BCM4388 Wi-Fi/BT (+ macOS wireless extractor `#447`), Touch ID FDR3 extractor (`#449`), and `AppleSdHost` merged in Glass; full unmodified stack pending HW sign-off |

> [!NOTE]
> Sibling Macs on the same SoC (such as M5 Max variants `j714c`/`j716c`, M3 Max 14"
> `j514c`/`j514m`, M3 Pro 16" `j516s`, M3 Ultra `j575d`, or non-pilot M4 boards like `j604`/`j715`/`j614s`/`j614c`)
> share silicon foundations and declarative SKU build profiles under [`tools/profiles/`](tools/profiles/),
> but are untested unless listed above. A18 Pro Macs (`j700`) have SKU profile scaffolding only.
>
> **Detailed Subsystem Status & Driver Unification Matrix:** See
> **[`docs/driver-unification.md`](docs/driver-unification.md)** for the
> single-source-of-truth matrix covering every subsystem, active driver binary,
> bring-up mechanism (ACPI / PCIe / CSRT / HVC / Primitive INF), retired legacy
> shells, and remaining unification gaps across all supported Macs.

---

## Architecture

Apple Silicon Macs do not expose standard PC/SBSA ACPI, PCIe, or GPU interfaces.
Glass sits at the Windows 11 ARM64 OS boundary alongside `aura`, `mu`, `mesa`, and `speakerguardd`:

```mermaid
flowchart TB
    iboot["Apple iBoot (1TR custom boot object)"]
    aura["aura — EL2 Hypervisor (FEAT_NV2 / M1 SW-vEL2, vGIC, Hardware Handoff)"]
    mu["mu — Project Mu UEFI, AuroraBios, AuroraCSM, Live-ADT / Per-Mac ACPI & CSRT"]
    win["Windows 11 ARM64 Kernel & User Mode"]

    subgraph glass["Glass (MIT)"]
        hal["AicHal · AppleCpuFreqPep (Primitive INF) · ApplePmp · AppleSepAttest · AppleTpmCrb · AppleMesaBio · AppleTso"]
        gfx["Borealis KMD — AppleAgxWddm (Unified Render + common/display & common/dcp) · AppleDisplayExt / Idd · AppleDpAudio"]
        io["AppleNvme (NOCLOBBER) · AppleMtpHid · AppleIsp · AppleAne · AppleAvd / AppleAve · AppleJpeg (WIC) / ProRes / Scaler · AuroraUasp"]
        net["Wireless (Centauri* + HFP / Bcm*) · SMC / AOP / MCA · USB-C / USB4 / USB4Net · SDHost"]
        um["Borealis UMD (umd/) · WIC / MFT Plugins · Companion Apps (AuroraControl, AuroraFanControl)"]
    end

    mesa["mesa — Borealis UMDs (ARM64X D3D12, Native D3D11, Vulkan 1.4, OpenGL)"]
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
| `AppleIsp` | `aurora-firmware\apple\isp_2224_01XX.dat` (`j813`/`j804`) · `isp_2226_02XX.dat` (`j815`/`j714s`) · `isp_2226_01XX.dat` (`j704`) · `isp_1921_01XX.dat` (`j516c`/`j514s`) |
| `AppleAopSensors` | `aurora-firmware\apple\aop-als-cal.bin` · `<board>-aop-als-cal.bin` |
| `AppleCentauriBus` | `aurora-firmware\apple\centauri\<board>-ftab.bin` *(pass `-ProvisionCentauriHash`)* |
| `AppleMesaBio` | `aurora-firmware\apple\mesacal-<board>.bin` (e.g. `mesacal-j813.bin`, `mesacal-j516c.bin`, `mesacal-j514s.bin`, `mesacal-j704.bin`, `mesacal-j804.bin` via `_DSD` `"ntasp,board"`) · `msrk-<board>.bin` *(J704 FDR3 extractor: `tools/extract-j704-mesa-calibration.py` `#449`)* |
| `AppleBcmWifi` / `AppleBcmBluetooth` | `C:\NTASI\wireless\manifest.json` *(registry `FirmwarePackagePath` must use NT object-manager syntax starting with `\??\` or `\Device\`, e.g. `\??\C:\NTASI\wireless`; J704 extractor: `tools/extract-j704-wireless-from-macos.py` `#447`)* |
| `AppleMtpHid` | User-extracted `tpmtfw.bin` *(via device `FirmwarePath`)* |
| `AppleMcaAudio` / `speakerguardd` | `aurora-firmware\apple\audio-tuning\` *(per-Mac tuning bundle compiled at runtime by `speakerguardd`)* |

See [`LICENSES.md`](LICENSES.md) for the full firmware and provenance policy.

---

## Build and Test

### Prerequisites

- **Host tests (Linux or macOS):** `cc` / `clang` (with ASan/UBSan), `python3` (`>= 3.10`), and `git`.
- **ARM64 driver cross-build (macOS):** Homebrew `llvm` (`clang-cl`, `lld-link`), `zsh`, `osslsigncode`, and Microsoft **WDK + Windows SDK `10.0.26100.6584`** extracted locally.
- **Optional companion apps:** `.NET 10 SDK` for `apps/AuroraFanControl`.

### Portable Host Tests & Architectural Guardrails (No Mac or WDK Required)

```sh
# Kernel safety lint (HVCI / NX-pool & legacy-API bans)
python3 tests/check-kernel-safety.py

# Fleet-wide HVCI, build-script, and Universal DCH INF readiness gate
python3 tests/check-whql-hvci-readiness.py

# Standalone Glass contract parity (profiles, .inx HWIDs, ADT map sizes, T8142 lockout ratchet)
python3 tests/check-cross-repo-contracts.py

# Full cross-repo parity against sibling Mu and Aura checkouts (zero drift enforced)
python3 tests/check-cross-repo-contracts.py --strict-repos --strict-cross-repo \
  --mu-root /path/to/mu --aura-root /path/to/aura

# Portable C11 host test suites (ASan/UBSan; 53 unique suites / 54 invocations across drivers/, common/, and apps/)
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

On the target Windows 11 ARM64 installation:
- Enable Test Signing (`bcdedit /set testsigning on`) and trust your test certificate in `LocalMachine\Root` and `LocalMachine\TrustedPublisher`.
- Install PnP packages with `pnputil /add-driver <driver>.inf /install` (for `AppleCpuFreqPep`, run `drivers\AppleCpuFreqPep\Install-AppleCpuFreqPep.ps1` to migrate any legacy per-board PEP service keys onto the unified Primitive INF).
- Run `powershell -ExecutionPolicy Bypass -File tools\glass-bringup-doctor.ps1` on any Apple Silicon Mac to capture a redacted multi-subsystem health report.

---

## Repository Layout

| Path | Purpose |
| :--- | :--- |
| [`drivers/`](drivers/) | 52 Windows ARM64 kernel drivers, `AicHal`, and portable hardware cores (`59` targets in `tools/driver`, `41` macOS cross-buildable, `53` unique host suites / `54` invocations in `tools/driver test all`) |
| [`common/`](common/) | 13 shared cross-driver portable libraries (`acpi/`, `adt/`, `ane/`, `audio/`, `dart/`, `dcp/`, `display/`, `handover/`, `i2c/`, `pmgr/`, `pnp/`, `sio/`, `smc/`) |
| [`include/`](include/) | Shared IOCTL and cross-driver ABI headers |
| [`drivers/AppleAgxWddm/`](drivers/AppleAgxWddm/) | Unified AGX/DCP WDDM display+render miniport and [native ARM64 D3D11 build and verification](integration/agx-native-d3d11/) |
| [`umd/`](umd/) | Optional Triton/DXVK D3D11 backend and diagnostic UMD |
| [`gpu/`](gpu/) | Borealis GPU build overlays (`honeykrisp`, `dxvk`, `vkd3d`, `vulkan-loader`) and test probes |
| [`apps/`](apps/) | Companion Windows apps (`AuroraControl`, `AuroraFanControl`, `AuroraFurMarkVK`) |
| [`auroradbg/`](auroradbg/) | `abg` build, boot, recovery, and guest-control CLI/service |
| [`targets/`](targets/) | Per-machine manifests and profiles (`j414s`, `j514s`, `j714s`) |
| [`integration/`](integration/) | Host/hardware integration and differential test harnesses |
| [`tests/`](tests/) | Repo-wide host contracts (`check-cross-repo-contracts.py`, `check-kernel-safety.py`, `check-whql-hvci-readiness.py`), E2E suites, and platform test runner |
| [`tools/`](tools/) | Unified driver CLI (`tools/driver`), [Mac SKU build profiles](docs/mac-sku-profiles.md) (`tools/profiles/`), signing/packaging & Partner Center CAB builder, `glass-bringup-doctor.ps1`, J704 extractors, `root-devnode/`, and firmware staging |
| [`docs/`](docs/) | Architecture notes, subsystem guides, [`mac-sku-profiles.md`](docs/mac-sku-profiles.md), [`driver-unification.md`](docs/driver-unification.md), [`signing-and-hvci-readiness.md`](docs/signing-and-hvci-readiness.md), and [`ossign-and-whql-submission-guide.md`](docs/ossign-and-whql-submission-guide.md) |
| [`LICENSES/`](LICENSES/) | Full license texts (`MIT.txt`, `GPL-2.0-only.txt`, `Apache-2.0.txt`) |

---

## Contributing

Pull requests are welcome — target **`unified-windows`** on `Glass` (and on
`aura`, `mu`, `mesa`, and `speakerguardd` for cross-repo changes).

| Area | Entry Points | Current Focus |
| :--- | :--- | :--- |
| **Driver Unification** | [`docs/driver-unification.md`](docs/driver-unification.md) | Standalone `AppleDisplay.sys` (`NTAS0070`), `AppleAgxGpu` (`NTAS0023`), `AppleLidAngle` (`NTAS0082`), `AppleUart` (`NTAS0022`), and legacy KMDF scaffolds retired (`#305`–`#314`, Mu `#149`); unified `AppleAgxWddm` parsers (`#444`), dynamic DCP (`#442`), live-ADT media/ISP (`#445`), and Primitive INF `AppleCpuFreqPep` (`#446`) landed; next: live `j804`/M4/`j316s` HW sign-off and migrating remaining legacy `NTAS0024` M1/M2 boots onto `ACPI\AURAAGX0` |
| **Modern Standby, Power & Live Updates** | [`drivers/AppleCpuFreqPep/`](drivers/AppleCpuFreqPep/), [`drivers/ApplePmp/`](drivers/ApplePmp/), `aura` / `mu` | Default-enabled SoC sleep (`#410`), LPM energy budget & PMP power modes (`#431`–`#437`), Primitive INF `AppleCpuFreqPep` (`#446`), and zero-reboot live updates (`#366`/`#367`/`#370`/`#373`/`#427`/`#428`) landed; next: cross-SoC HW DRIPS (`CYC_OVRD`) and `ACPI000E` wake alarm |
| **Audio & Wireless** | [`drivers/AppleMcaAudio/`](drivers/AppleMcaAudio/), [`drivers/AppleAopAudio/`](drivers/AppleAopAudio/), [`drivers/AppleCentauriHfpAudio/`](drivers/AppleCentauriHfpAudio/), [`speakerguardd`](https://github.com/aurora-silicon/speakerguardd/tree/unified-windows) | Protected speakers/jacks/mics across `j813`/`j815`, `j714s` (`#330`), `j516c`, `j514s`, `j313` (`#122`), and `j316s` (`#441`), plus Broadcom BT HFP (`#187`) and Centauri N1 wideband HFP (`#334`) merged; next: M4 & `j804` HW sign-off |
| **USB-C / USB4 & External Display** | [`drivers/AppleTypeC/`](drivers/AppleTypeC/), [`drivers/AppleUsb4/`](drivers/AppleUsb4/), [`drivers/AppleDisplayExt/`](drivers/AppleDisplayExt/), [`drivers/AppleDisplayExtIdd/`](drivers/AppleDisplayExtIdd/) | T6050 3-port TB5 PCIe & 4K144 HDR10/10-bit DP Alt-Mode (`#330`), `IDD_PORT_LINK` live updates (`#370`), unified Mu `AuraDcpExtAcpiPublisher` (`mu#144`), and `AuroraUasp` (`#359`/`#402`) merged; next: `j804`/`j313`/M4 parity |
| **Media & Image Acceleration** | [`drivers/AppleAvd/`](drivers/AppleAvd/), [`drivers/AppleAve/`](drivers/AppleAve/), [`drivers/AppleJpeg/`](drivers/AppleJpeg/), [`drivers/AppleProRes/`](drivers/AppleProRes/) | Live-ADT M3–M6 `AppleAvd` (`0.2.3.0`) + **`AuroraVideoDecMft.dll` H.264/HEVC/VP9/AV1 hardware decoder MFT** (`#454`/`#456`/`#464`/`#465`/`#467`/`#474`), `AppleAve` + encoder MFT (`#335`/`#445`), `AppleJpeg` (`0.3.1.0`) WIC `AuroraJpegWic.dll` (`#397`/`#452`), `AppleProRes` (with standalone-built `AuroraProResDec.dll` under `drivers/AppleProRes/mft/` `#376`), and `AppleScaler` (`#265`) merged; next: M1/M2 AVD/AVE expansion and ProRes MFT INF integration |
| **Portable Core Host Tests & Contracts** | `drivers/*/tests/run-host-tests.sh`, `common/*/tests/`, `tests/` | **No Mac or WDK required** — 53 unique host suites (54 invocations in `tools/driver test all`), `tests/check-kernel-safety.py`, `tests/check-whql-hvci-readiness.py`, and `tests/check-cross-repo-contracts.py` run on any Linux or macOS host |

### PR Checklist

1. **Follow the unified model and do not break other devices:** Extend canonical drivers under `drivers/` and shared libraries under `common/` (preferring runtime ADT/ACPI discovery over per-board forks or hardcoded single-Mac assumptions), explicitly gate silicon- or board-specific quirks, and verify changes do not regress other Apple Silicon Macs (see [`CONTRIBUTING.md`](CONTRIBUTING.md) and [`docs/driver-unification.md`](docs/driver-unification.md)).
2. **Meet provenance and licensing rules:** Include `SPDX-License-Identifier: MIT` on new files (no proprietary binaries, macOS symbols, personal paths, or leaked code).
3. **Run host checks:** Run `python3 tests/check-kernel-safety.py`, `python3 tests/check-whql-hvci-readiness.py`, `python3 tests/check-cross-repo-contracts.py`, and `tools/driver test all` (or the affected driver's `tests/run-host-tests.sh`).
4. **Document testing and blast radius:** Include **`Tested:`** and **`Risk: two-way`** (or **`Risk: one-way`**) lines in the PR description naming which Macs/SoCs can be affected.

---

## Security, Licensing & Legal

- **Security:** Report kernel-driver or firmware-parsing vulnerabilities privately via GitHub Security Advisories — see [`SECURITY.md`](SECURITY.md).
- **Licensing:** Glass drivers and original contributions are licensed under the **MIT License** (select files are dual-licensed `GPL-2.0-only OR MIT` or `BSD-2-Clause-Patent OR MIT`, usable under MIT; `auroradbg/native/vdm` is Apache-2.0). See [`LICENSE`](LICENSE) and [`LICENSES.md`](LICENSES.md).
- **Provenance:** Only cleanroom implementations, Asahi/Aurora Linux sources, upstream `aura`/Mu/Mesa work, public Arm/ACPI/UEFI/WDK specifications, and project-owned hardware traces are accepted.
- **Trademarks:** Glass and Borealis Drivers (Aurora Silicon) are independent experimental software, not affiliated with or endorsed by Apple Inc., Microsoft Corporation, Asahi Linux, or NT-for-ASi. Apple, Mac, MacBook Air, MacBook Pro, Apple Silicon, ProMotion, and FaceTime are trademarks of Apple Inc. Windows, Direct3D, and DirectX are trademarks of Microsoft Corporation.

Thanks to Asahi Linux, NT-for-ASi, Aura, Project Mu, TianoCore, Mesa, and all contributors.
