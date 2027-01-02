# Licensing and provenance policy

This project combines ideas and, eventually, selected code from multiple
upstreams. A repository-level license is not permission to ignore a more
specific file header.

## Inspected upstreams

| Upstream | Pinned revision | Repository-level license | Important qualification |
| --- | --- | --- | --- |
| Asahi `m1n1` | local `a9d3198e84350eb9857b9b78e8fd7a75e266b4f7` | MIT | Preserve existing file notices and local patch provenance. |
| NT-for-ASi `m1n1_windows` | `b79122508fb45d448eb144153c3ea400b4e3c8b3` | MIT | New files use MIT, BSD-2-Clause-Patent-or-MIT, and MIT-or-BSD-3-Clause forms. Preserve the exact SPDX expression per file. |
| NT-for-ASi Apple Silicon Project Mu | `bfe3e9d24e983b57749a3159acba077ef4f79f07` | BSD-2-Clause at top level | `AppleDartIoMmuDxe`, `AppleEmbeddedGpioControllerDxe`, `AppleSiliconPciPlatformDxe`, and `AppleUsbTypeCBringupDxe` contain conjunctive GPL obligations; Mu/Tiano submodules carry their own licenses. Audit the exact FD composition. |
| Asahi U-Boot | `3b233f59d0b6b57eae5add46a6fa7787ea11388e` | GPL-2.0+ project | Keep U-Boot as a separate firmware artifact; do not copy its implementation into permissive or proprietary components without review. |
| Linux/Asahi drivers | per future source lock | GPL-2.0 family | Hardware behavior is a reference. Reimplement cleanly when the destination license is incompatible. |
| Microsoft Windows ISO/WDK | exact Microsoft distribution terms | Proprietary | Do not redistribute Microsoft binaries through this source tree. Record hashes and obtain media/tools from Microsoft. |
| Asahi `macvdmtool` | `b22ae518be4a8024fa82fd4309ce1510c2025aec` | Apache-2.0 | `auroradbg/native/vdm/apple_hpm_lib.h` is adapted from `AppleHPMLib.h`; `hpm_recover_reboot.cpp` derives the fixed HPM operation from `main.cpp`. Retain `auroradbg/native/vdm/NOTICE` and `LICENSES/Apache-2.0.txt`. |
| Asahi `avd-fw` | open-source MIT AVD CM3 firmware (`avd-fw-v5-t2.bin`, `avd-fw-v4-t0.bin`) | MIT | `drivers/AppleAvd/avd_fw_v5_t2.h` (T8142 / M5) and `drivers/AppleAvd/avd_fw_v4_t0.h` (T6031 / M3 Max) embed the open-source MIT Cortex-M3 queue firmware (Copyright The Asahi Linux Contributors). Retain MIT notice and `LICENSES/MIT.txt`. |
| Asahi Linux DCP (`apple-dcp`) | MIT / dual-licensed protocol headers | MIT | `common/dcp/AppleDcpIomfb*Core.{c,h}` and DCP test references retain `Copyright 2021 Alyssa Rosenzweig` and `Copyright The Asahi Linux Contributors` under MIT (`LICENSES/MIT.txt`). |
| Asahi `asahi-audio` | `f5b118a8a2fb150b145cb667b4738cdab0304eb0` (`v4.2`) | MIT | `drivers/AppleMcaAudio/AppleMcaSpeakerDspCore.{c,h}` fits fixed-point biquad voicing cascades and woofer dynamics parameters from the MIT-licensed `v4.2` UMIK-1 speaker calibrations (`firs/{j314,j316,j415}`, `Copyright The Asahi Linux Contributors`, MIT). Post-`v4.2` GPL-2.0 revisions are not used. |
| Asahi `speakersafetyd` | `813c6c24439bbe32c7fa9025b133d3bd9cf84c38` | MIT | `drivers/AppleMcaAudio/AppleSpeakerSafetyCore.{c,h}` ports the thermal model and carries the speaker constants of `conf/apple/{j314,j316}.conf` (`Copyright The Asahi Linux Contributors`, MIT). Later GPL-2.0 revisions are not used. |
| `chadmed/bankstown` | `8e6f96f06d0e51c2a1dc513cf2fdf57ab32a2a64` | MIT | `drivers/AppleMcaAudio/AppleMcaSpeakerDspCore.{c,h}` ports the psychoacoustic bass harmonic enhancement algorithm (`src/lib.rs`, `Copyright 2023 James Calligeros`, MIT) into pure integer fixed-point C11. |
| Aurora Silicon `camera-denoise` | `f783f6916b753726221c7dc55e79c1adc1ac574d` | MIT | `drivers/AppleIsp/effects/noise-filter.*` is adapted from `src/cpu/denoise_cpu.c` and `framing.*` from `src/framing/framing.*`. |
| YuNet face detection model (OpenCV Zoo) | `face_detection_yunet_2023mar.onnx`, SHA-256 `8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4` | MIT | `drivers/AppleIsp/effects/face-model.h` holds its weights (`Copyright (c) 2020 Shiqi Yu`). Retain `drivers/AppleIsp/effects/LICENSE.yunet`. |
| Turing Software `virtio-win-mesa` (`triton`) | `7432d34c2bc10c602d72b1ad4058cde98549f98c` (`neptune`) | MIT | `umd/vendor/triton/` vendors the portable Triton D3D10/D3D11 UMD frontend (`Copyright 2026 Turing Software LLC`, MIT). Retain `umd/vendor/triton/PROVENANCE.txt` and `LICENSES/MIT.txt`. |
| Microsoft `ArduinoHidForWindows` | `deb7e5e20d96bab5571ee2629d634375002f5513` | MIT | `drivers/AppleKbdBacklight/AppleKbdBacklightLampArray.c` copies the 292-byte HID LampArray report descriptor from `src/LampArrayReportDescriptor.h` byte for byte (`Copyright (c) Microsoft Corporation`, MIT). The parser and state machine around it are our own. Retain the notice and `LICENSES/MIT.txt`. |
| External GPU port build recipes (`gpu/`) | Mesa (`honeykrisp-port`), DXVK (`dxvk-port`), vkd3d-proton (`vkd3d-port`), Khronos Vulkan-Loader (`vulkan-loader-port`) | MIT / zlib / LGPL-2.1 / Apache-2.0 | `gpu/` contains Aurora's MIT-licensed Windows build harnesses, overlays, and patches applied to external upstream checkouts at build time. Observe each upstream project's license when distributing compiled binaries. |

## External runtime firmware and calibration files

Proprietary Apple firmware, per-machine sensor calibration blobs, and Apple
compiler outputs are never committed to this repository. `aurora-installer`
extracts per-machine/per-model firmware into `ESP:\vendorfw\firmware.tar` +
`ESP:\vendorfw\manifest.txt`, and `tools/stage-aurora-vendorfw.ps1` verifies
every SHA-256 digest and stages files into
`C:\Windows\System32\drivers\aurora-firmware\` at runtime:

- **Apple ISP (`AppleIsp`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\isp_2224_01XX.dat` (`j813`/`j804` IMX958), `isp_2226_02XX.dat` (`j815`/`j714s`), `isp_2226_01XX.dat` (`j704`), and `isp_1921_01XX.dat` (`j516c`/`j514s` IMX558), with in-driver clean-room H17 stride fixup where required.
- **Apple AOP Ambient Light (`AppleAopSensors`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\aop-als-cal.bin` and `<board>-aop-als-cal.bin` (user-extracted per-machine VD6286 `CalibrationData`).
- **Apple N1 Wireless (`AppleCentauriBus`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\centauri\<board>-ftab.bin` (for example `j813-ftab.bin`, `j815-ftab.bin`, `j714s-ftab.bin`, `j804-ftab.bin`, verified against device-key `FirmwareSha256`; legacy fallback `AppleN1-25G76.ftab`).
- **Apple Touch ID (`AppleMesaBio`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\mesacal-<board>.bin` and `msrk-<board>.bin` (user-extracted per-machine factory calibration and sensor root key; J704 FDR3 extraction via `tools/extract-j704-mesa-calibration.py`).
- **Speaker tuning (`AppleMcaAudio` / `AppleAopAudio` / `speakerguardd`)**: `C:\Windows\System32\drivers\aurora-firmware\apple\audio-tuning\` (user-extracted per-Mac speaker tuning bundle compiled at runtime by `speakerguardd`).
- **Apple ANE test harness (`AppleAne/tools/ane-test.c`)**: user-compiled `.hwx` + aux sections supplied via `--fixture-dir <dir>` at runtime.
- **Broadcom wireless (`AppleBcmWifi`, `AppleBcmBluetooth`)**: user-extracted firmware staged under `C:\NTASI\wireless\` (`manifest.json`; registry `FirmwarePackagePath` uses NT object-manager syntax such as `\??\C:\NTASI\wireless`; J704 extraction via `tools/extract-j704-wireless-from-macos.py`).
- **Apple MTP trackpad (`AppleMtpHid`)**: user-extracted `tpmtfw.bin` staged outside source control (`FirmwarePath`).

Per-file `SPDX-License-Identifier` headers and `PROVENANCE.txt`/`NOTICE` files
are authoritative throughout this repository. All Glass Windows drivers
(including Borealis GPU drivers) are licensed under MIT (or dual-licensed with
MIT). This document is an engineering policy, not legal advice.

## Required provenance for every imported or adapted change

Each patch must record:

- upstream repository URL and exact commit;
- original file path and SPDX header;
- whether code was copied, adapted, or cleanly reimplemented from documented
  behavior;
- destination file and license;
- retained copyrights/notices;
- any generated inputs, including ACPI source and platform data;
- reviewer conclusion on license compatibility.

Do not copy GPL Linux or GPL-conjunctive Project Mu driver code into Aura,
Windows drivers, or another differently licensed component. Register layouts,
public bindings, and observed behavior can guide a clean implementation, but
the clean-room boundary must be documented.

The NT-for-ASi vGIC implementation declares a permissive license but says it
was inspired by Linux KVM. Before copying it into a permissive component,
perform a provenance/diff review. If that standard cannot be met,
implement the GICv3 behavior from Arm specifications and target traces without
consulting or line-copying KVM.

## Binary distribution gate

Before distributing an Aura payload, Project Mu FD, U-Boot image, Windows
driver, or combined bundle:

1. generate an inventory of every linked object and embedded data file;
2. map each item to its source commit, license, and notice;
3. satisfy corresponding-source and notice obligations;
4. exclude Microsoft installation files and Apple proprietary firmware unless
   redistribution rights are established;
5. publish artifact hashes separately from third-party binaries when possible.

No current document claims that a combined distributable firmware image has
passed this gate.
