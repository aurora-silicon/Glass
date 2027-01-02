# Apple N1 (Centauri) Windows 11 ARM64 stack

Complete Windows 11 ARM64 driver stack for the Apple N1 (`centauri` / `t2026`)
combo wireless chip across M5 and M6 N1 Macs (`T8142` `j813`/`j815`,
`T6050`/`T6051` `j714s`+, `T8152` `j804`, and future M6+ N1 SoCs).

All four kernel drivers (`AppleCentauriBus`, `AppleCentauriWifi`,
`AppleCentauriBluetooth`, `AppleCentauriHfpAudio`) compile and link against
WDK/SDK `10.0.26100.6584`, KMDF `1.33`, NetAdapterCx `2.5`, WiFiCx `1.0`, and
ACX with `ExInitializeDriverRuntime(DrvRtPoolNxOptIn)` and CFG/NX enabled. On
`j813`/`j815` (`T8142`) the stack runs as a shipping daily-driver solution with
native Windows WLAN Settings (WiFiCx), Bluetooth (LE, Classic Secure
Connections, A2DP, and SCO-bypass HFP voice), IRQ-driven Wi-Fi RX, Modern
Standby (S0ix + SoC deep sleep), and S4 Hibernate / Fast Startup resume. `j714s`
(`T6050`) is in active bring-up, and `j804` (`T8152`) is host-verified awaiting
physical hardware sign-off.

## Components in this repository

| Component | Version / HWIDs | Implementation |
| --- | --- | --- |
| `AppleCentauriCommon` (`Centauri.{c,h}`, `CentauriPlatformCore.{c,h}`, `CentauriPlatformWdf.{c,h}`, `CentauriPcieCore.{c,h}`) | Shared library (`AppleCentauriPlatform.lib`) | ACIPC `0x300` transport, versioned platform/interrupt interfaces, Control ROM/secondary/CCHI boot, Gen2 (`0x100..0x2ff`) and Gen3 (`0x300..0x3ff`) shared SID-0 DART domain, multi-SoC N1 validation, PCIe reset/drain/IRQ/L1SS engine, and explicit DMA quarantine. |
| `../AppleCentauriBus/` (`AppleCentauriBus.c`, `AppleCentauriBusAdt.h`, `AppleCentauriBus.inx`) | `0.2.14.1` · `ACPI\AURA8130` | Exclusive ACPI N1 bus owner, live-ADT 6-window `_CRS` and `/chosen/board-id` validation, `<board>-ftab.bin` SHA-256 authentication, EL2 relink and Gen3 DART `N1_TLBI_CALL` HVCs, `AppleSmcGpio` clamped reset, S0ix/SoC-sleep/S4 power management, and `AURORA\N1ALPHA` / `AURORA\N1BETA` PDO enumeration. |
| `../AppleCentauriWifi/` (`AppleCentauriWifi.c`, `CentauriWifiRadio.c`, `CentauriWifiCx.cpp`, `CentauriWifiWdi.cpp`, `CentauriWifiScanTlv.cpp`, `CentauriWifiCredential.c`, `CentauriWifiLocalEapol.c`, `CentauriWifiPowerSave.c`, `CentauriAwdl.c`, `AppleCentauriWifi.inx`) | `0.2.12.1` · `AURORA\N1ALPHA`, `PCI\VEN_106B&DEV_1902` | NetAdapterCx 2.5 + WiFiCx 1.0 extensible station (`nwifi.sys` 802.11 ↔ firmware 802.3 bridge), async WDI scan/connect/key-install, 2.4/5 GHz + opt-in 6 GHz (`WDI_BAND_ID_6000`), WPA2-PSK/Enterprise/Open + opt-in firmware WPA3-SAE with local EAPOL responder, interrupt-driven RX, opt-in firmware power save, and opt-in AWDL interface. |
| `../AppleCentauriWifi/CentauriWifiControl.c` & `CentauriWifiHelper.c` | User-mode ARM64 executables | `CentauriWifiControl.exe` (admin `status`, `scan`, `disconnect`; ABI 2, no credentials). `CentauriWifiHelper.exe` (optional LocalSystem service needed only for `WifiFirmwareHandshake = 1`). See [control integration](../../docs/j813-wifi-control-integration.md). |
| `../AppleCentauriBluetooth/` (`AppleCentauriBluetooth.c`, `CentauriBluetoothHci.c`, `CentauriBluetoothIoctl.h`, `AppleCentauriBluetooth.inx`) | `0.2.5.1` · `AURORA\N1BETA`, `PCI\VEN_106B&DEV_1903`, `DEV_1181` | Native 15-ring Beta transport, `AURORAN1\HCI` / `MS_BTHX_BTHMINI` child PDO, Classic/LE ACL routing, HRB command/event translation, Secure Connections, adaptive idle polling, warm S0ix/S4 support, and kernel-only `IOCTL_CEN_BT_SCO_*` voice bypass on rings 3/9. |
| `../AppleCentauriHfpAudio/` (`AppleCentauriHfpAudio.c`, `AppleCentauriHfpAcx.c`, `HfpScoCore.c`, `AppleCentauriHfpAudio.inx`) | `0.1.2.0` · `Root\AppleCentauriHfpAudio` | Root-enumerated ACX audio driver for Windows' HFP HCI bypass: 16 kHz mono render/capture circuits carrying wideband mSBC (reusing `AppleBcmBtHfpCore.c`) and narrowband CVSD (31-tap half-band filter) over `AppleCentauriBluetooth`. |
| `../AppleWifiCommon/` (`WifiMacAdt.h`, `WifiCountryWin.h`, `WifiCountry.{c,h}`) | Shared headers/source | Zero-touch live-ADT Wi-Fi MAC resolution, dual-boot-safe LAA Bluetooth BD_ADDR derivation (PR `#468`), and ISO-3166 country/regulatory channel plans. |

## Hardware lessons represented in source

- **ACIPC `0x300` contexts and doorbells:** Four independent 16-bit index
  arrays. Alpha uses 192 TR / 234 CR entries, a 16-MiB DMA window (32 MiB with
  `WifiRxLarge` or `WifiAwdl`), a reserved 5-MiB scratch region at `+8 MiB`,
  and shared-constant doorbells (`1` to `0x1004`/`0x1030`/`0x1050`); Alpha
  `mtr` messages after the first mirror `index[3][0]` at `index[3][8]`. Beta
  uses 22 TR / 1 CR entry, a 16-byte `mcr` completion footer, and per-ring
  producer-index doorbells at `0x1000 + id * 4`.
- **Wi-Fi datapath and security:** Ten-byte clientdata extension on data-ring
  opens; CR76/vector 192 for TX completions and CR15/vector 207 for RX. TR25
  normal TX carries preparation `4` in bits 17:15 and treats the completion
  cookie as the last entry in a coalesced batch. RX strips padding (or follows
  footer-bit-24 prefix offsets when `WifiRxExtendedPrefix = 1`) and translates
  between 802.3 and native 802.11 for `nwifi.sys`. Default joins use Windows'
  own supplicant over an EAPOL-only gate (TX on TR24) and install 16-byte CCMP
  keys with `AciSetMasterKey` (`0x30000`, op `5`, carrying BSSID, key type, and
  key index) before opening TR25 and the controlled port (`../AppleCentauriWifi/KEY-INSTALL.md`).
  Optional `WifiFirmwareHandshake = 1` + `WifiLocalEapol = 1` lets firmware run
  WPA3-SAE (including 6 GHz) while `CentauriWifiLocalEapol.c` satisfies Windows
  11 `WlanSvc`'s 4-way handshake locally.
- **Multi-SoC firmware profiles:** `T8142` Rev 92+ and `T8152` use `WifiJoinV2`
  (14-byte TLV 376, 22–26-byte RSNE, profile-27 TLV `0x104` scans); `T6050`
  defaults to 5-byte `startInterface` (`WifiStartTlv = 0`) and `WifiJoinMode = 5`,
  `T8152` to `WifiStartTlv = 386`, and `T8142` to `WifiStartTlv = 385`.
- **Bluetooth startup, translation, and voice:** Configures all 15 native rings.
  First BthMini Reset runs WriteBdAddr (`0xfc06`), InitDone (`0xff0b`),
  SetRandomSeed (`0xfe44`, 24 CNG random bytes), HCI Reset (`0x0c03`), voice
  routing (`0xfe10`), proprietary features (`0xffa3`, bit 9 = HRB), HostAwake
  (`0xfda0`), and Simple Pairing + Secure Connections (`0x0c56`/`0x0c7a`);
  subsequent Resets run in place (`BtResetController`). HRB commands (`0xff7b`,
  `0xfdc7`, `0xfdf8`) and connection types (`0xf0`/`0xf1`/`0xf2`) are normalized
  transparently; trailing vendor ACL/SCO records are stripped using HCI header
  lengths; LE scan reports fix up PHY bits and scan-response flags.

## Platform contract

`GUID_CENTAURI_PLATFORM_INTERFACE` (128 bytes, version 1, `Centauri.h`) is
registered by `AppleCentauriBus` on `AURORA\N1ALPHA` and `AURORA\N1BETA`, along
with `GUID_CENTAURI_INTERRUPT_INTERFACE` on Alpha. See [`BUS.md`](BUS.md) and
[`PLATFORM.md`](PLATFORM.md) for the exact contracts:

1. Validate live-ADT 6-window `_CRS` grants, N1-capable chip ID, live-ADT
   `/chosen/board-id`, and SHA-256-authenticated `<board>-ftab.bin`.
2. Own Control ROM/preboot/boot, secondary `2ftb` expansion, `mswc`/`mswb`/`msww`
   memory-swap handoffs, CCHI init, and shared SID-0 DART tables (Gen2 or Gen3).
3. `Acquire` grants an exclusive radio lease (`exec = 2`, `IPC = 0`).
   `Allocate` returns 16-KiB-aligned PA/IOVA memory (`MmNonCached` for DART
   tables, `MmCached` for dma-coherent endpoint buffers) owned independently of
   the radio's WDF tree.
4. `Quiesce` / `Free` / `Release` enforce fail-closed DMA containment: stopping
   a single radio retains its pages until global PERST drain.
5. `RequestRecovery` requests a rate-limited bus restart (max 3 faults/hour;
   `REUSE` and `RESUME` do not consume the fault budget); `RegisterStandby`
   coordinates Modern Standby SoC deep sleep clamping; `FirmwareRevision`
   reports parsed `"Rev a.b.c"`.

`AppleBcmCommon/AppleDartClientAbi.h` uses a Broadcom-specific two-function
RID/SID contract and is deliberately not reused by the N1 stack.

## Configuration and capabilities

- **Firmware:** Stage per-machine `<board>-ftab.bin` and `FirmwareSha256` on
  `ACPI\AURA8130` via
  [`tools/stage-aurora-vendorfw.ps1`](../../tools/stage-aurora-vendorfw.ps1)
  `-ProvisionCentauriHash`.
- **Zero-touch MAC, BD_ADDR, and country:** No manual registry setup is needed
  under normal operation:
  - `WifiAddress` (`REG_BINARY`, 6 bytes): optional override; otherwise resolved
    from live Aura EL2 ADT (`/arm-io*/wlan`, `centauri-alpha`, or
    `/chosen/mac-address-wifi0`).
  - `WifiCountry` (`REG_BINARY` 2/3 bytes or `REG_SZ` 2 ASCII letters):
    optional pin; otherwise resolved from Windows Geo/Locale, firmware cmd 10
    (`getCountryCode`), and 802.11d beacon Country IE consensus.
  - `BluetoothAddress` (`REG_BINARY`, 6 bytes display/network order): optional
    verbatim override (for users syncing macOS link keys); otherwise derived as
    a deterministic dual-boot-safe LAA BD_ADDR from live ADT
    (`/arm-io*/bluetooth*` or `/chosen/mac-address-bluetooth0`, PR `#468`).
- **Wi-Fi capabilities & limits:** Native Windows WLAN Settings (WiFiCx) with
  2.4/5 GHz WPA2-PSK/CCMP, WPA2-Enterprise (802.1X/CCMP), Open networks, HE/EHT
  up to 160 MHz, interrupt-driven RX, dynamic link-rate reporting (ceiling
  5.76 Gbit/s), S0ix/S4/Fast Startup, opt-in firmware power save
  (`WifiPowerSave`), opt-in 2047 RX buffers (`WifiRxLarge`), opt-in AWDL
  (`WifiAwdl`), and opt-in WPA3-SAE + 6 GHz (`WifiFirmwareHandshake` +
  `WifiLocalEapol` + `CentauriWifiHelper.exe`). Not implemented: 6 GHz in
  default keyless mode, GCMP/Suite-B, MLO, fast roaming (802.11r), TKIP group
  keys, and WoWLAN. See [`../AppleCentauriWifi/README.md`](../AppleCentauriWifi/README.md).
- **Bluetooth & HFP capabilities & limits:** BTHX HCI/Classic ACL/LE ACL,
  Secure Connections, A2DP audio, adaptive idle polling, in-place HCI Reset,
  warm S0ix and S4/Modern Standby reload, and SCO/eSCO voice bypass paired with
  `AppleCentauriHfpAudio` (wideband 16 kHz mSBC and narrowband CVSD). Not
  implemented: ISO / LE Audio, wake-on-Bluetooth. See
  [`../AppleCentauriBluetooth/README.md`](../AppleCentauriBluetooth/README.md)
  and [`../AppleCentauriHfpAudio/README.md`](../AppleCentauriHfpAudio/README.md).

## Build, verify, and test

The host cross-build targets WDK/SDK `10.0.26100.6584` and KMDF `1.33` using
`clang-cl` and `lld-link`:

```sh
export AURORA_ASAHI_WORKSPACE=/absolute/path/to/asahi-workspace

# Build and verify AppleCentauriBus, AppleCentauriWifi (+ Control/Helper EXEs),
# AppleCentauriBluetooth, and AppleCentauriPlatform.lib
tools/driver build centauri-wireless --out build/centauri-candidate
tools/driver verify centauri-wireless --out build/centauri-candidate

# Build AppleCentauriHfpAudio (or build the full SKU set via tools/driver profile build)
drivers/AppleCentauriHfpAudio/build-macos.sh
tools/driver profile build j813 --jobs 8

# Real-WDK build E2E (22 checks) and offline Control/DART model (70 scenarios)
tools/driver test centauri-wireless --out build/centauri-e2e
tools/driver test centauri-platform --out build/centauri-platform-e2e

# Portable C11 ASan/UBSan host suites (no WDK required)
drivers/AppleCentauriCommon/tests/run-host-tests.sh
drivers/AppleCentauriWifi/tests/run-host-tests.sh
drivers/AppleCentauriHfpAudio/tests/run-host-tests.sh
drivers/AppleWifiCommon/tests/run-host-tests.sh
```

Output directories passed to `--out` must not already exist. `build-receipt.json`
records fingerprinted sources, headers, tools, libraries, and PE validation
receipts; outputs are unsigned until signed and cataloged for target deployment
(see [`docs/mac-sku-profiles.md`](../../docs/mac-sku-profiles.md)). Native
MSBuild remains unverified.

## Provenance

All Glass Windows driver files carry MIT SPDX headers (`SPDX-License-Identifier:
MIT`). The Aurora Linux Centauri drivers were consulted to identify wire fields
and hardware sequences; implementations were written independently for Windows
KMDF, NetAdapterCx, WiFiCx, BTHX, and ACX. No Apple firmware, decompiled
binary, capture, key, credential, Windows library, or Microsoft sample source is
redistributed.

Initial bring-up reference snapshot:

| Repository / file | Revision or SHA-256 |
| --- | --- |
| `https://github.com/aurora-silicon/Glass.git` | `2abcfda2c53baa825236c3733208f28e623775df`, initial J813 research baseline |
| `https://github.com/aurora-silicon/linux.git` | `5166f70674ecfde15685090f0672c5eea23b7ace` (and `78828af3d92757f15a2fae3eeac3ed1e31d17970`), j813 / t6050 Centauri references |
| Linux `drivers/bluetooth/btcentauri.c` (GPL-2.0-only) | `a4ef409d9418a6451f98c600d17e4c8b7e807b8f2804789123d75e9fb7ed98fe` |
| Linux `drivers/net/wireless/apple/centauri/centauri_wifi.c` (GPL-2.0-only) | `83dcbd3ff09d39d1a8eff61c33dc7a8de09a3d7407d2ee77e2638e7a3171e259` |
| Linux `drivers/net/wireless/apple/centauri/centauri_ipc.c` (GPL-2.0-only) | `a74d36556bf7e891927344e15bbc8cec7d4156453acc554540d07b84358c8842` |

Microsoft API references used for the Windows boundary:

- [BTHX HCI read/write context](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/bthxddi/ns-bthxddi-_bthx_hci_read_write_context)
- [Bluetooth transport headers](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/bthxddi/)
- [NetAdapterCx queue lifecycle](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/transmit-and-receive-queues)
- [Receiving packets and returning ownership](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/receiving-network-data-with-net-rings)
- [Queue cancellation](https://learn.microsoft.com/en-us/windows-hardware/drivers/netcx/canceling-network-data-with-net-rings)
- [WifiCx adapter creation](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wificx/nc-wificx-evt_wifi_device_create_adapter)
