# Apple Broadcom Wi-Fi transport

ARM64 KMDF 1.33 / WiFiCx 1.2 (`NetAdapterCx` 2.5) driver (`0.151.10.4` in
`AppleBcmWifi.inx`) for Apple PCIe Broadcom Wi-Fi functions:

- `PCI\VEN_14E4&DEV_4425` — Apple BCM4378 Wi-Fi (M1 / M2 base)
- `PCI\VEN_14E4&DEV_4433` — Apple BCM4387 Wi-Fi (M1 Pro/Max, M2)
- `PCI\VEN_14E4&DEV_4434` — Apple BCM4388 Wi-Fi (M2 Pro/Max, M3 Pro/Max, M4, M5 J704)
- `PCI\VEN_14E4&DEV_4434&SUBSYS_00011B36` — synthetic QEMU test transport (`SyntheticTransport = 1`)

The portable core implements the Broadcom `msgbuf` transport, backplane
discovery, signed firmware-package validation, scan handling, and the
WiFiCx/WDI control and data path.

## Status

| Area | State |
| --- | --- |
| Synthetic QEMU transport | Implemented and retained as the test transport (`SyntheticTransport = 1`). |
| Physical PCIe bring-up, EROM walk, `sys_mem`, signed firmware boot, and backplane/TCM handoff | Hardware-verified on Broadcom PCIe Macs (BCM4388 on J414s/J514s/J516c/J704; BCM4378/BCM4387 variant & INF bindings merged). |
| WiFiCx adapter, scan, roaming, and 802.11 data path | Hardware-verified (350–400+ Mbps WAN on BCM4388, S4 trap/resume recovery, `StartType = 3` demand-start service with `netvwifibus.inf` and `NativeWifiNdiReg`). |
| Security (Open, WPA2-PSK, WPA2/WPA3-Enterprise) | Implemented and active at the WDI boundary: Open, WPA2-PSK (firmware supplicant and Windows host RSN 4-way handshake over `0x888E` EAPOL with serialized `WDI_SET_ADD_CIPHER_KEYS` PTK/GTK/IGTK, plus mixed-mode WPA2 TKIP group cipher), WPA2-Enterprise (`WDI_AUTH_ALGO_RSNA`), and WPA3-Enterprise 128-bit (`WDI_AUTH_ALGO_WPA3_ENT`). Core WPA3-SAE offload builders exist in `AppleBcmWifiCore.c`, while WDI `SAEAuthenticationSupported` remains `FALSE` (WPA3 transition APs associate on WPA2-PSK; GCMP is not advertised). |
| Regulatory domain & 6 GHz helpers | Shared `AppleWifiCommon/WifiCountry.c` (`WifiCountry` registry override -> Windows Geo/Locale -> firmware default / 802.11d consensus) and 6 GHz band helpers (`WDI_BAND_ID_6000`). |
| Zero-touch MAC provisioning | Resolved via `AppleWifiCommon/WifiCountryWin.h`: explicit `ProvisionedMacAddress` `REG_BINARY` override -> live Aura EL2 ADT (`/arm-io/wlan` or `/chosen/mac-address-wifi0`) -> fail closed. |
| Live-ADT DART policy | Shared `AppleBcmCommon/AppleBcmDartAdt.h` inspects live `/arm-io/dart-apcie0`: `dart,t8020` (T8103 M1, SID 0) and `dart,t6000` (M1 Pro/Max/Ultra, SID 1) use direct bypass + `PAGE_WRITECOMBINE` BARs; `dart,t8110` (M2–M5, including M2 T8112 BCM4378/4387) uses `AppleDart.sys` + `PAGE_NOCACHE` (never direct T8020 bypass). Optional `DartBypass` registry override is verified against live ADT. |

## Safety, ownership, and firmware staging

An unsupported PCIe MMIO access can stop the entire guest. All BAR and
backplane accesses therefore pass through bounded planners in
`AppleBcmWifiHardware.c` and `AppleBcmWifiCore.c` (see also
[`FAILURE-MODES-WINDOW-LOCK.md`](FAILURE-MODES-WINDOW-LOCK.md)); callers fail
closed when the translated resource, core state, or RAM geometry is not proven.

The driver does not embed target BAR addresses, firmware, calibration data, or
another machine's OTP identity. Firmware packages must match the live device
and pass the shared manifest/SHA-256 validation contract.

- **NT object-manager paths required:** `AppleBcmWifi.inx` writes
  `ManifestPath = \??\C:\NTASI\wireless\manifest.json` under the **device
  hardware key** (`PLUGPLAY_REGKEY_DEVICE`, `[Physical_Install.NT.HW]`). Both
  `ManifestPath` and every `"path"` entry inside `manifest.json` must be NT
  object-manager paths (`\??\...`), because `AppleBcmWifiLoadManifest()` passes
  them directly to `ZwCreateFile` without DOS-to-NT translation.
- **Per-machine extractors & validators:**
  - J704 (MacBook Pro M5 / `Mac17,2`, BCM4388): run
    `tools/extract-j704-wireless-from-macos.py` on macOS (sudo-free, PR #447)
    to emit a validated schema-2 `manifest.json`,
    `wireless-machine-config.json`, and `apply-wireless-config.ps1`.
  - J414s (M2 Pro, BCM4388): `tools/make-j414s-wireless-device-manifest.py`
    emits device-form NT paths.
  - Validate offline bundles with
    `tools/validate-apple-bcm-wireless-firmware.py`.

## Layout

- `AppleBcmWifi.c`, `.h`, `.inx`, `.vcxproj`: KMDF/WiFiCx device, NDI bind
  registration, MAC/country provisioning, and package integration.
- `AppleBcmWifiHardware.c`, `.h`: physical PCIe resource, DART, and MMIO path.
- `AppleBcmWifiCore.c`, `.h`: portable transport, EROM, ring, security, and
  IOVAR logic.
- `AppleBcmWifiSignedBoot.c`, `.h`: signed firmware image validation.
- `AppleBcmWifiScanCore.c`, `.h`: scan result handling.
- `AppleBcmWifiWdi.c`, `.h`, `AppleBcmWifiWdiAlloc.cpp`: WiFiCx/WDI command,
  key-management, and TLV allocation surface.
- `AppleBcmWifiTelemetry.h`: versioned start telemetry (`ABWT`,
  `AppleBcmWifiStartTelemetryV1`, currently **v76**,
  `APPLE_BCM_WIFI_TELEMETRY_VERSION 76u`).
- `FAILURE-MODES-WINDOW-LOCK.md`: BAR0 window-lock failure modes.
- `tests/`: portable contract, ADT MAC, backplane, manifest, OTP, protocol,
  ring-math, scan, SHA-256, signed-boot, TCM, telemetry, and window tests.
- Shared dependencies: [`../AppleBcmCommon/PROTOCOL.md`](../AppleBcmCommon/PROTOCOL.md)
  (live-ADT DART policy, `AppleDart.sys` client ABI, MSI/interrupt diagnostics)
  and [`../AppleWifiCommon/README.md`](../AppleWifiCommon/README.md) (country
  domain & live-ADT MAC resolution).

Decode start telemetry with:

```sh
tools/decode-apple-bcm-wifi-start-telemetry.py <telemetry.bin>
```

## Build and test

```sh
OUT_DIR=/path/to/scratch tools/driver build bcm-wifi
tools/driver package bcm-wireless
drivers/AppleBcmWifi/tests/run-host-tests.sh
```

No Apple firmware is stored in this repository. Target-specific packaging and
calibration notes live under `integration/hardware/`.
