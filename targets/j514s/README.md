# J514s target

J514s is the 14-inch MacBook Pro with the M3 Pro (Mac15,6, T6030). Windows
runs as the guest of Aura with Mu as its firmware, booted over USB-C DFU.

## Status

Legend: ✅ works on hardware · 🟡 partial · ❌ not yet (see also the
[top-level hardware support matrix](../../README.md#hardware-support)).

| Subsystem | State |
|---|---|
| Boot and internal NVMe | ✅ `AppleNvme` (SART3); Windows boots from the internal disk |
| CPU and interrupts | ✅ `AicHal` with AIC3 and the T6030 MSI bank |
| CPU frequency & power | ✅ `AppleCpuFreqPep` (ADT P-state ladder), `ApplePmp`, and `AppleTso` automatic x86/x64/Prism hardware TSO (`#213`) |
| Internal & external display | ✅ 120 Hz ProMotion internal display (`AppleAgxWddm`), built-in HDMI 2.1 (`#175`/`#277`), and USB-C DP Alt-Mode (`AppleDisplayExt` / `AppleDisplayExtIdd`) |
| GPU acceleration | ✅ `AppleAgxWddm` (G15S; native Mesa D3D11 default, D3D12, Vulkan 1.4; G15S watchdog recovery `#303`, <24 GiB VRAM cap & UMA reclaim `#328`) |
| Hardware video & imaging | ✅ `AppleAvd` hardware decode (H.264/HEVC/VP9/AV1 via `AuroraVideoDecMft.dll`), `AppleAve` hardware encode (HEVC) via Media Foundation, `AppleJpeg` (WIC hardware JPEG decode), `AppleProRes` (Media Foundation decode), and `AppleScaler` |
| Camera & NPU | ✅ `AppleIsp` FaceTime camera and `AppleAne` Neural Engine |
| Keyboard and trackpad | ✅ `AppleMtpHid` (keyboard, Force Touch trackpad) & `AppleKbdBacklight` |
| Audio | ✅ 6-amp `AppleMcaAudio` speakers with board-calibrated 2-way LR4 DSP (`#257`/`#363`) & `speakerguardd` v2, CS42L84 3.5 mm jack (`#177`), `AppleAopAudio` 3-mic array/broker (`#170`/`#350`), SIO-DMA DP/HDMI audio (`#176`), and Bluetooth HFP voice (`#187`) |
| USB-C, USB4 & storage | ✅ `AppleTypeC` (`#192`), `AppleUsb4`, inbox xHCI, and `AuroraUasp` Quick Removal USB storage (`#183`/`#359`) |
| Wi-Fi & Bluetooth | ✅ `AppleBcmWifi` and `AppleBcmBluetooth` (BCM4388, including HFP voice `#187` and S4 resume `#209`) |
| Battery, sensors & security | ✅ `AppleSmcBattery` / `AppleSmcSensors` / `AppleAopSensors` (`#188`), SMC 80% charge limit (`#286`), and `AppleSepAttest` read-only SEP attestation |
| Touch ID | ✅ Windows Hello Touch ID (`AppleMesaBio` + `AppleMesaBioAdapter`, `ACPI\NTAS00B0`, S4 re-attach `#242`) |
| Lid, sleep & hibernate | ✅ Modern Standby (S0ix), S4 Hibernate, and Fast Startup resume (`#189`/`#209`/`#327`) |
| SD card reader | ✅ `AppleSdHost` (Genesys Logic GL9755; 50 MHz High Speed, 64-bit ADMA2 via `dart-apcie1`, hotplug MSI) |

| Path | What |
|---|---|
| `target.json` | board-specific `aurora.target.j514s.v1` manifest (hardware metadata, Mu/Aura profile hints, and a 24-driver bring-up baseline; **not** `aurora.target.v2` and not loaded by `abg` — see [`targets/README.md`](../README.md)). For the full 36-driver `j514s` SKU profile (adding `ApplePmp`, `AppleDisplayExt`, `AppleDisplayExtIdd`, `AppleDpAudio`, `AuroraUasp`, `AppleMesaBio`, `AppleDart`, `AppleAopAudio`, `AppleSepAttest`, `AppleJpeg`, `AppleProRes`, and `AppleScaler`), run `python3 tools/driver profile show j514s` |
| `tools/prepare-disk-macos.sh` | from macOS: shrink APFS, create WINESP/WINDOWS/WINSRC, stage `install.wim`, drivers and `winpe/` on WINSRC (dry run unless `--apply`) |
| `tools/build-winpe.sh` | the installer RAMdisk: `boot.wim` with the AIC HAL extension, AppleNvme and `aurora-j514s-install.cmd`, a test-signing BCD, then `tools/build-winpe-fat-ramdisk.sh` for the FAT/GPT image and its appended form |
| `tools/generate-catalogs-qemu.sh` | driver catalogs from one throwaway QEMU WinPE pass |
| `tools/boot.sh` | the DFU boot runner: `--winpe` to install, `--internal` to boot the installed system |
| `winpe/` | WinPE shell, installer, first-boot `SetupComplete.cmd` and `unattend.xml` |

## The answer file is for bring-up only

`winpe/unattend.xml` makes an install that needs no input at all:

- it skips the network-account requirement (`BypassNRO`) and the OOBE pages;
- it creates a local administrator, `Aurora`, with an **empty password**;
- it signs that account in automatically for the first 99 boots.

That is what lets a J514s go from DFU to a desktop unattended, and it was
needed while OOBE had no working keyboard or trackpad. It also means anyone
with the machine in hand is an administrator. Windows refuses network and
remote sign-in to accounts with an empty password (`LimitBlankPasswordUse`),
so the exposure is local, but do not keep this configuration on a machine
you use for anything else. `SetupComplete.cmd` additionally trusts the
Aurora and WDK test certificates, and the BCD runs with test signing.

To install without it, delete `winpe/unattend.xml` from the kit before
running `prepare-disk-macos.sh`, and `aurora/unattend.xml` from WINSRC if an
earlier run staged it. The installer copies the answer file only when it is
there, and Windows then runs its normal OOBE, which asks for the account and
its password.

To keep an existing install but end the exposure, from an elevated prompt:

```bat
net user Aurora *
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v AutoAdminLogon /t REG_SZ /d 0 /f
```
