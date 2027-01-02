# Shared Windows wireless frontend components

`AppleWifiCommon` provides portable pure-C11/C17 helpers and thin Windows KMDF
wrappers shared across the Apple Silicon Wi-Fi and Bluetooth drivers for
regulatory domain handling, live-ADT MAC/BD_ADDR resolution, and dual-boot-safe
Bluetooth addressing.

## Components

- `WifiCountry.h`, `WifiCountry.c`: portable ISO-3166-1 alpha-2 regulatory
  domain helpers — country validation (`AppleWifiCountryIsValid`), byte/UTF-16
  parsing, Windows GeoID/LocaleName conversion, 802.11d Country IE parsing and
  BSSID-deduplicated consensus voting (`AppleWifiCountryVotes*`), 2.4/5/6 GHz
  channel-plan builders (`AppleWifiCountryBuildBandPlan`,
  `AppleWifiCountryBuild6GhzBandPlan`), and Centauri command-19 channel-list
  decoding (`AppleWifiCentauriParseChannelList`).
- `WifiCountryWin.h`: single source of truth for:
  - Portable MAC/BD_ADDR validation (rejecting zero, broadcast, multicast, and
    Broadcom dummy `93:76:00:...` / `43:xx:xx:00:76:93` placeholders) and
    live-ADT extraction (`AppleWifiAdtQueryWifiMac`, `AppleWifiAdtQueryBtMac`,
    `AppleWifiResolveMac`) preferring `/arm-io*/wlan` (or
    `/arm-io*/apcie*/pci-bridge*/{centauri-alpha,wlan}`) ->
    `/chosen/mac-address-wifi0` for Wi-Fi, and `/arm-io*/{bluetooth,bluetooth-pcie,bluetooth0}`
    (or `/arm-io*/apcie*/pci-bridge*/{bluetooth,bluetooth-pcie,centauri-beta}`)
    `local-mac-address`/`local-bd-address` -> `/chosen/mac-address-bluetooth0`
    for Bluetooth.
  - **Dual-boot-safe LAA BD_ADDR derivation (PR #468):**
    `AppleWifiBtDeriveWindowsAddr()` deterministically derives a Windows
    Bluetooth BD_ADDR from the factory live-ADT address so Windows and macOS do
    not share one controller BD_ADDR and clobber each other's multi-host
    peripheral link keys (e.g. AirPods / iCloud-synced devices). For factory
    IEEE OUIs (`Mac[0] & 0x02 == 0`), it sets the locally administered bit
    (`Mac[0] |= 0x02`); if the ADT address already carries the LAA bit, it
    flips bit 0 of the last octet (`Mac[5] ^= 0x01`). Wi-Fi MAC resolution
    keeps the factory address unchanged, and explicit 6-byte `REG_BINARY`
    registry overrides (`ProvisionedMacAddress` / `WifiAddress` /
    `BluetoothAddress`) are returned verbatim (failing closed if malformed) so
    users who manually sync macOS link keys can opt back into the factory
    address.
  - KMDF wrappers (`AppleWifiWinResolveDeviceMac`,
    `AppleWifiWinReadLiveAdtWifiMac`, `AppleWifiWinReadLiveAdtBtMac`,
    `AppleWifiWinQueryCountryValue`, `AppleWifiWinReadSystemCountry` reading
    `Control Panel\International\Geo\{Name,Nation}` and `LocaleName`).
- `WifiMacAdt.h`: public pure-C11 / KMDF entry point that defines
  `APPLE_WIFI_COMMON_MAC_ONLY 1` and includes `WifiCountryWin.h` for
  MAC/BD_ADDR-only consumers that do not link `WifiCountry.c`.

## Consumers

- [`drivers/AppleBcmWifi`](../AppleBcmWifi/README.md): links `WifiCountry.c`
  and includes `WifiCountry.h` + `WifiCountryWin.h`.
- [`drivers/AppleBcmBluetooth`](../AppleBcmBluetooth/README.md): includes
  `WifiCountryWin.h` with `APPLE_WIFI_COMMON_MAC_ONLY 1`.
- [`drivers/AppleCentauriWifi`](../AppleCentauriWifi/README.md): links
  `WifiCountry.c` and includes `WifiCountry.h` + `WifiCountryWin.h`.
- [`drivers/AppleCentauriBluetooth`](../AppleCentauriBluetooth/README.md):
  includes `WifiCountryWin.h` with `APPLE_WIFI_COMMON_MAC_ONLY 1`.

## Host tests

- `tests/WifiCountryTests.c`: country parsing, GeoID/LocaleName mapping,
  802.11d consensus voting, 2.4/5/6 GHz channel plans, and Centauri channel
  list decoding.
- `tests/WifiMacAdtTests.c`: live-ADT Wi-Fi/BT MAC extraction, Broadcom dummy
  rejection, LAA BD_ADDR derivation and already-LAA fallback, verbatim registry
  overrides, and Centauri N1 ADT layouts.

Run the ASan/UBSan host suites with:

```sh
drivers/AppleWifiCommon/tests/run-host-tests.sh
# or:
tools/driver test wifi-common
```
