# Apple N1 (Centauri) wireless — architecture

Targets: **Apple Silicon Macs with the Apple N1 combo wireless chip**, including
**M5 MacBook Air (`j813`/`j815`, `T8142`)**, **M5 Pro/Max MacBook Pro (`j714s`+,
`T6050`/`T6051`)**, and **M6 MacBook Pro (`j804`, `T8152`)** — plus future M6+
N1-capable SoCs (`0x8152..0x8fff`, `0x6050..0x6fff` in `CentauriPlatformCore.h`).
*(Note: `j704` MacBook Pro 14" M5 uses a Broadcom BCM4388 radio rather than N1.)*

**A note on the name.** Apple markets this part as **N1**. Machine-readable
artifacts — the ADT, firmware, and macOS drivers — call it `centauri`, `proxima`
or `t2026` instead, and the string "N1" appears in none of them. This driver
family follows the `AppleCentauri*` convention (`AppleCentauriBus`,
`AppleCentauriWifi`, `AppleCentauriBluetooth`, `AppleCentauriHfpAudio`, and
`AppleCentauriCommon`).

## 0. What is in this stack

`drivers/AppleCentauriCommon` is the shared kernel and portable core library
for the N1 wireless stack. It links into `AppleCentauriBus.sys` (via
`AppleCentauriPlatform.lib`), `AppleCentauriWifi.sys`, and
`AppleCentauriBluetooth.sys`.

### Files in `drivers/AppleCentauriCommon/`

| File | Contents |
|---|---|
| `Centauri.c` / `Centauri.h` | Shared ACIPC `0x300` transport client, `GUID_CENTAURI_PLATFORM_INTERFACE` / `GUID_CENTAURI_INTERRUPT_INTERFACE`, FIFO helpers, and fault diagnostics linked by Wi-Fi and Bluetooth. |
| `CentauriPlatformCore.c` / `.h` | Portable Control ROM/secondary/CCHI boot engine, Gen2 (`0x100..0x2ff`) and Gen3 (`0x300..0x3ff`) shared SID-0 DART domain owner, multi-SoC N1 chip/window admission, and radio leases. |
| `CentauriPlatformWdf.c` / `.h` | KMDF adapter exposing `CEN_PLATFORM_INTERFACE` and `CEN_INTERRUPT_INTERFACE` to radio child PDOs. |
| `CentauriPcieCore.c` / `.h` | Portable root-port reset/cycle engine, global PERST drain, MSI/IRQ routing, and optional PCIe L1/L1SS link power saving. |
| `tests/CentauriUnificationTests.c`, `tests/run-host-tests.sh` | Portable C11 ASan/UBSan host tests covering multi-SoC N1 chip IDs, Gen3 DART admission, root-port DID range, BT `106b:1181`, and fail-closed live-ADT `board-id`. |
| `README.md` | This architecture overview. |
| [`PROTOCOL.md`](PROTOCOL.md) | ACIPC `0x300` register maps, doorbells, exec/IPC stages, and ring inventory. |
| [`FIRMWARE.md`](FIRMWARE.md) | FTAB firmware container layout, sub-images, staging, and byte provenance policy. |
| [`BUS.md`](BUS.md) | Exclusive `ACPI\AURA8130` bus owner contract, failure models (sleep, recovery, IRQs, link power), and implementation evidence. |
| [`PLATFORM.md`](PLATFORM.md) | Control boot, Gen2/Gen3 DART domain admission, lease lifetimes, and offline model evidence. |
| [`WINDOWS.md`](WINDOWS.md) | Complete Windows 11 ARM64 stack overview, configuration, capabilities, build/test commands, and provenance. |

### Sibling drivers and related repo files

| Path | Role |
|---|---|
| `../AppleCentauriBus/` | Exclusive ACPI N1 bus owner (`ACPI\AURA8130`, `DriverVer = 0.2.14.1`), live-ADT 6-window validation (`AppleCentauriBusAdt.h`), FTAB authentication, S0ix/S4/Modern Standby SoC sleep, and child PDO enumeration (`AURORA\N1ALPHA`, `AURORA\N1BETA`). |
| [`../AppleCentauriWifi/README.md`](../AppleCentauriWifi/README.md) | WiFiCx extensible station + NetAdapterCx 2.5 Wi-Fi driver (`DriverVer = 0.2.12.1`, `AURORA\N1ALPHA`, `PCI\VEN_106B&DEV_1902`), `CentauriWifiControl.exe`, and `CentauriWifiHelper.exe`. |
| [`../AppleCentauriBluetooth/README.md`](../AppleCentauriBluetooth/README.md) | BTHX transport miniport (`DriverVer = 0.2.5.1`, `AURORA\N1BETA`, `PCI\VEN_106B&DEV_1903`, `PCI\VEN_106B&DEV_1181`) + SCO/eSCO voice bypass IOCTLs. |
| [`../AppleCentauriHfpAudio/README.md`](../AppleCentauriHfpAudio/README.md) | Root-enumerated ACX hands-free audio driver (`DriverVer = 0.1.2.0`, `Root\AppleCentauriHfpAudio`) carrying wideband mSBC (16 kHz) and narrowband CVSD voice over `AppleCentauriBluetooth`. |
| [`../AppleWifiCommon/WifiMacAdt.h`](../AppleWifiCommon/WifiMacAdt.h) | Shared zero-touch live-ADT Wi-Fi MAC, dual-boot-safe LAA Bluetooth BD_ADDR, and ISO-3166 regulatory country helpers. |
| [`../../docs/driver-unification.md`](../../docs/driver-unification.md) | Repo-wide subsystem and driver unification matrix. |
| [`../../docs/j813-n1-port-cycle.md`](../../docs/j813-n1-port-cycle.md), [`../../docs/j813-n1-resource-admission.md`](../../docs/j813-n1-resource-admission.md), [`../../docs/j813-n1-dart-v2.md`](../../docs/j813-n1-dart-v2.md) | Failure models and production replays for the PCIe port cycle, bus resource admission, and DART v2.2+ fault admission. |
| [`../../tools/stage-aurora-vendorfw.ps1`](../../tools/stage-aurora-vendorfw.ps1) | Verifies SHA-256 digests, stages `<board>-ftab.bin` into `C:\Windows\System32\drivers\aurora-firmware\apple\centauri\`, and provisions `FirmwareSha256` (`-ProvisionCentauriHash`). |
| [`../../tools/decode-centauri-bus-start.py`](../../tools/decode-centauri-bus-start.py) | Decodes `AppleCentauriBusStartV1` telemetry records. |
| `../../tools/internal/driver/build-apple-centauri.py`, `verify-apple-centauri.py` | Deterministic ARM64 WDK cross-build and PE/receipt verifier (`tools/driver build/verify centauri-wireless`). |
| `../../tests/e2e/centauri-*.py` | Offline ASan/UBSan and WDK E2E suites (platform, PCIe, port trace, bus resources/sleep/recovery, Bluetooth, Wi-Fi native replay, control, helper, build). |

**Summary:** The Apple N1 combo part (`centauri` / `t2026` / `proxima`) presents
three PCIe functions behind `apcie` port 0 and speaks **ACIPC v0x300**. It is
unrelated to the Broadcom BCM4378/4387/4388 chips driven by `AppleBcmWifi` and
`AppleBcmBluetooth` (though `AppleCentauriWifi` and `AppleCentauriBluetooth`
share `AppleWifiCommon`, and `AppleCentauriHfpAudio` reuses
`AppleBcmBluetooth`'s portable mSBC codec `AppleBcmBtHfpCore.c`).

## 1. Identity

Measured from Apple Device Trees (originally J813 `T8142`, verified across M5
and M6 N1 Macs) and live Windows bring-up:

| Fact | Value | Source |
|---|---|---|
| ADT node | `/arm-io/centauri`, `device_type = "centauri"` | ADT |
| Wi-Fi chipset string | `proxima` | ADT `/product:wifi-chipset` |
| Silicon part number | `t2026` | Transport descriptors; IPSW firmware path `t2026macG1` |
| Initial baseline FTAB (`bver`) | `256.2708120003000000.4385 \| 25.6.0.0 \| date:2026 7 11 \| chip_revision_b0` | J813 25G76 FTAB (macOS 27.2/27.3 ships newer Rev 92+ images) |
| BT feature flags | `bluetooth-le = 1`, `bluetooth-lea2 = 1` | ADT `/product` |

### 1.1 The three PCIe functions and Windows hardware IDs

All three functions sit under `/arm-io/apcie/pci-bridge0` (`device_type = "pcie-device"`):

| ADT node | Unit | Role | PCI IDs (Vendor `0x106B`) | Bus PDO HWID |
|---|---|---|---|---|
| `centauri-control` | `00000000` | Firmware boot, memory-swap handoff, CCHI | `106B:1900`, `106B:1901` | Owned directly by `AppleCentauriBus` (`ACPI\AURA8130`) |
| `centauri-alpha` | `00000001` | **Wi-Fi** | `106B:1902` | `AURORA\N1ALPHA` (also matches `PCI\VEN_106B&DEV_1902`) |
| `centauri-beta` | `00000002` | **Bluetooth** | `106B:1903`, `106B:1181` | `AURORA\N1BETA` (also matches `PCI\VEN_106B&DEV_1903`, `DEV_1181`) |

`AppleCentauriBus` (`ACPI\AURA8130`) exclusively owns the N1 host controller
resources granted by Mu, boots Control, and enumerates the two radio PDOs
(`AURORA\N1ALPHA` and `AURORA\N1BETA`) with `GUID_CENTAURI_PLATFORM_INTERFACE`,
optional `GUID_CENTAURI_INTERRUPT_INTERFACE` (Alpha), and a cached read-only
`BUS_INTERFACE_STANDARD` PCI header.

**MAC and Bluetooth addresses:** In the ADT, `centauri-alpha` / `/arm-io/wlan`
and `/arm-io/bluetooth` carry factory addresses from syscfg (`WMac` / `BMac`),
with `/chosen/mac-address-wifi0` and `/chosen/mac-address-bluetooth0` fallbacks.
Both `AppleCentauriWifi` and `AppleCentauriBluetooth` resolve their address
automatically at load time from the live Aura EL2 ADT via
[`AppleWifiCommon/WifiMacAdt.h`](../AppleWifiCommon/WifiMacAdt.h) (no manual
registry provisioning required):

- **Wi-Fi:** uses the factory ADT MAC unless an explicit `REG_BINARY`
  `WifiAddress` override is present.
- **Bluetooth:** derives a deterministic dual-boot-safe locally administered
  (LAA) BD_ADDR from the factory ADT MAC (`AppleWifiBtDeriveWindowsAddr`, PR
  `#468`) so Windows and macOS do not share a controller address and overwrite
  each other's multi-host peripheral link keys (e.g., AirPods). An explicit
  `REG_BINARY` `BluetoothAddress` override is used verbatim for users who
  manually sync macOS link keys.

### 1.2 The `/arm-io/centauri` policy node

Separate from the PCIe functions, `/arm-io/centauri` carries platform RF and
thermal properties:

| Property | Value / meaning |
|---|---|
| `wifi-antenna-sku-info` | `syscfg/WSKU` — antenna SKU |
| `wifi-rfem-info` | `syscfg/RFEM` — RF front-end module identity |
| `function-error_detect` | GPIO error/attention line (e.g. pin 45 on J813) |
| `function-sac` | `SACC` — slow adaptive clocking control |
| `wifi_power_bo_{2g,5g}_table` + `_temp_threshold` | Thermal power-backoff tables (threshold 65) |
| `wifi_duty_cycle_table` + `_temp_threshold` | Duty-cycle throttle (threshold 85) |
| `wifi_volt_{hi,lo}_threshold` | Voltage guard band |

These policy tables are not yet applied by `AppleCentauriWifi`; they remain
relevant for long-duration thermal/voltage management rather than bring-up.

## 2. Bus topology and multi-SoC DART admission

On Windows, Mu publishes `ACPI\AURA8130` with six exclusive, untranslated MMIO
grants (ECAM `0x200000`, DART `0x20000`, PORT `0x4000`, PHY `0x1000`, PERST
GPIO PAD `0x4`, and BAR window `0x600000`) plus an optional exclusive latched
edge interrupt for Alpha. `AppleCentauriBus` validates those six windows
dynamically against the live ADT (`drivers/AppleCentauriBus/AppleCentauriBusAdt.h`
and `AppleCentauriValidateCrsWindows()` in `CentauriPlatformCore.h`) across
N1-capable SoCs:

| SoC family | Example boards | Baseline DART / PORT / PHY / PAD / BAR (ECAM `0x1CB0000000`) | DART & APCIE notes |
|---|---|---|---|
| `T8142` (M5) | `j813`, `j815` | `0x488000000` / `0x488028000` / `0x48F010000` / `0x39A000300` / `0xB80000000` | Gen2 APCIE (`reg[8]`/`reg[10]`), Gen2 DART (`dart,t8110`, `0x100..0x2ff`). |
| `T6050` / `T6051` (M5 Pro/Max) | `j714s`, `j716s`, `j714c`, `j716c` | `0x410000000` / `0x410028000` / `0x417010000` / `0x29C000000..0x29C044000` / `0xB80000000` | Gen2 APCIE/DART; preserves `port+0x3000..0x3008` RID2SID entries across port cycles (`p->t6050`). |
| `T8152` (M6) | `j804` | `0x388000000` / `0x388028000` / `0x38F010000` / `0x31A000000..0x31A044000` / `0xB80000000` | Gen3 APCIE (`reg[10]`/`reg[12]`, `port+0x130=0x208`), **Gen3 DART (`0x300..0x3ff`)** with TLBI forwarded to Aura EL2 via `N1_TLBI_CALL`. |

Live ADT `/chosen/board-id` is required (1–255; fails closed if absent). Full
live-ADT 6-window discovery also admits future M6+ N1 SoCs without code edits.

### 2.1 Bridge control functions (J813 `T8142` ADT reference)

Under `/arm-io/apcie/pci-bridge0`, Apple defines platform callbacks:

| Property | Target (J813 example) | Meaning |
|---|---|---|
| `function-perst` | `gpio0` pin 192 | PERST# (discovered dynamically via phandle + pin in `AppleCentauriBusAdt.h`) |
| `function-clkreq` | `gpio0` pin 164 | CLKREQ# |
| `function-reset` / `function-warm_reset` | `smc-pmu` `pKW4` | Board reset (invoked on clamped recovery via `AppleSmcGpio`'s `IOCTL_INTERNAL_APPLE_SMC_N1_RESET`) |
| `function-pcie_port_control` | `apcie` `PrtC` | Port enable |
| `function-dart_request_sid` / `_release_sid` | `dart-apcie0` | Dynamic mapper declarations in ADT |

Although the ADT mappers omit fixed `reg` properties, live Linux and Windows
bring-up established that all three N1 PCIe functions (RIDs `0x100`, `0x101`,
`0x102`) map to **shared SID 0** on `dart-apcie0` (16 KiB pages, 42-bit PA,
bounded 256 MiB IOVA aperture at `0x20000000`). `CentauriPlatformCore.c` owns
that SID-0 domain directly (rather than reusing `AppleBcmCommon`'s T6020 ABI).

## 3. Transport: ACIPC v0x300

All three functions speak **ACIPC** version `0x300` over BAR0 MMIO plus shared
DMA context and transfer/completion rings. Register offsets, doorbells,
execution/IPC stages, and ring inventories for Control, Alpha, and Beta are
documented in [`PROTOCOL.md`](PROTOCOL.md).

## 4. Firmware

Apple packages all 34 `Wireless1,*` firmware components into a single FTAB
container (`Firmware/t2026macG1/Release/ftab.bin` in macOS restore archives).
No proprietary firmware is committed to this repository. On Windows,
[`aurora-installer`](https://github.com/aurora-silicon/aurora-installer)
extracts per-machine firmware to `ESP:\vendorfw\`, and
[`tools/stage-aurora-vendorfw.ps1`](../../tools/stage-aurora-vendorfw.ps1)
verifies and stages `<board>-ftab.bin` under
`C:\Windows\System32\drivers\aurora-firmware\apple\centauri\` while writing the
32-byte `FirmwareSha256` value to `ACPI\AURA8130`'s `Device Parameters` key.
Container layout and sub-images are documented in [`FIRMWARE.md`](FIRMWARE.md).

## 5. Mapping onto Windows

### 5.1 Bluetooth — `centauri-beta` → `AppleCentauriBluetooth` + `AppleCentauriHfpAudio`

Beta exposes 15 ACIPC rings (ids 1–15, doorbell `0x1000 + id * 4` carrying the
producer index):

| Ring | id | Footer (tx/rx) | Windows consumer |
|---|---|---|---|
| `hci-tx` / `hci-rx` | 1 / 7 | 260 / 260 | BTHX HCI command + event |
| `acl-tx` / `acl-rx` | 2 / 8 | 2592 / 2592 | BTHX Classic BR/EDR ACL data |
| `sco-tx` / `sco-rx` | 3 / 9 | 724 / 724 | SCO/eSCO voice via `IOCTL_CEN_BT_SCO_*` → `AppleCentauriHfpAudio` |
| `le-tx` / `le-rx` | 4 / 10 | 256 / 256 | BTHX LE ACL data (routed by handle) |
| `lea-tx` / `lea-rx` | 5 / 11 | 260 / 268 | Drained (ACL-prefixed packets forwarded; ISO unimplemented) |
| `lla-tx` | 6 | 1024 | Configured, unused |
| `debug-rx`, `lmp-rx`, `tsi-tx`/`rx` | 12–15 | 260–1304 | Receive rings drained and discarded |

`AppleCentauriBluetooth` publishes a static `AURORAN1\HCI` child PDO with
compatible ID `MS_BTHX_BTHMINI`, exposes `ScoSupportHCIBypass` (`1` SCO
channel), and serves voice packets to root-enumerated `AppleCentauriHfpAudio`
(`Root\AppleCentauriHfpAudio`).

### 5.2 Wi-Fi — `centauri-alpha` → `AppleCentauriWifi` (WiFiCx)

Alpha exposes 11 rings (doorbells `0x1004` control, `0x1030` data-tx, `0x1050`
data-rx, each written with constant `1`):

| Ring | id | Size | Doorbell | Role |
|---|---|---|---|---|
| `cmd-request` / `cmd-response` | 1 / 2 | 64 / 192 | `ringdb-control` | Synchronous/async ACI commands and replies |
| `events` / `management` | 3 / 4 | 96 / 192 | `ringdb-control` | Firmware events and scan beacon/probe frames |
| `hw_debug` / `fw_debug` | 5 / 6 | 16 / 128 | `ringdb-control` | Unused |
| `data-rx` / `data-rx-llw` | 12 / 13 | 2048 / 2048 | `ringdb-data-rx` | TR12/CR207 Ethernet RX (511 or 2047 buffers) |
| `monitor` | 14 | 256 | `ringdb-data-rx` | Unused |
| `eapol` | 24 | 2048 | `ringdb-data-tx` | TR24/CR192 EAPOL TX during unauthorized port gate |
| `data-tx` | 25 | 2048 | `ringdb-data-tx` | TR25/CR192 normal Ethernet TX once port is open |

`AppleCentauriWifi` implements a NetAdapterCx 2.5 + WiFiCx 1.0 extensible
station translating between native 802.11 (`nwifi.sys`) and the firmware's
802.3 Ethernet data rings, with hardware-encrypted WPA2-PSK/CCMP,
WPA2-Enterprise, open networks, opt-in WPA3-SAE + 6 GHz (`WifiFirmwareHandshake`
+ `WifiLocalEapol`), interrupt-driven RX, opt-in firmware power save, and opt-in
AWDL second-interface bring-up.

### 5.3 Shared components across the repository

| Component | Relationship |
|---|---|
| `drivers/AppleWifiCommon` | Shared zero-touch live-ADT MAC/LAA BD_ADDR resolver (`WifiMacAdt.h` / `WifiCountryWin.h`) and ISO-3166 country/channel tables (`WifiCountry.{c,h}`). |
| `common/adt/` & `common/smc/` | Live Aura EL2 ADT mapping (`AppleAdtWin.h`) and `AppleSmcGpio` reset client (`AppleSmcClient.h`). |
| `drivers/AppleBcmBluetooth/AppleBcmBtHfpCore.c` | Portable integer mSBC codec reused by `AppleCentauriHfpAudio`. |
| `tools/internal/driver/build-apple-centauri.py` | Deterministic ARM64 cross-build for `AppleCentauriBus`, `AppleCentauriWifi` (+ `CentauriWifiControl.exe`, `CentauriWifiHelper.exe`), `AppleCentauriBluetooth`, and `AppleCentauriPlatform.lib`. |
| `drivers/AppleCentauriHfpAudio/build-macos.sh` | ACX KMDF build for `AppleCentauriHfpAudio.sys` (also built via `tools/driver profile build` under the `wireless-centauri` trait). |

## 6. Hardware and verification status

| Layer / Target | State |
|---|---|
| **`j813` / `j815` (M5 MacBook Air, `T8142`)** | **Hardware-verified.** `AppleCentauriBus` (`0.2.14.1`), `AppleCentauriWifi` (`0.2.12.1`, WiFiCx, 290–390 Mbit/s WPA2-PSK, IRQ-driven RX, S0ix/S4/Fast Startup), `AppleCentauriBluetooth` (`0.2.5.1`, LE scan, classic inquiry, LE mouse, AirPods Secure Connections + A2DP, adaptive idle polling, S0ix/S4), and `AppleCentauriHfpAudio` (`0.1.2.0`, merged wideband mSBC/CVSD) ship in the `wireless-centauri` profile. |
| **`j714s`+ (M5 Pro/Max, `T6050`/`T6051`)** | **Active bring-up.** Canonical `ACPI\AURA8130` bus with `T6050` RID2SID cycle preservation, `WifiStartTlv=0` / `WifiJoinMode=5`, and N1 6 GHz Wi-Fi + BT merged (`#330`). |
| **`j804` (M6 MacBook Pro, `T8152`)** | **Unified bring-up (host-verified).** Gen3 APCIE/DART (`0x300..0x3ff`) + Aura EL2 `N1_TLBI_CALL`, live-ADT 6-window discovery, and `WifiStartTlv=386` merged; awaiting physical HW sign-off. |
| **Offline & host verification** | `drivers/AppleCentauriCommon/tests/run-host-tests.sh` (P0-41 multi-SoC/Gen3/fail-closed checks), `drivers/AppleCentauriWifi/tests/run-host-tests.sh`, `drivers/AppleCentauriHfpAudio/tests/run-host-tests.sh`, `drivers/AppleWifiCommon/tests/run-host-tests.sh`, plus `tests/e2e/centauri-*.py` (70 Control/DART scenarios, 43 PCIe scenarios, 22 build checks, native WiFiCx replay, and Bluetooth host replay). |
