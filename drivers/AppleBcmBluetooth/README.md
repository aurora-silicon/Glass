# Apple Broadcom Bluetooth transport

ARM64 KMDF 1.33 / ACX 1.1 transport (`0.37.17.5` in `AppleBcmBluetooth.inx`,
with companion `AppleBcmBtHfpAudio.inx` `0.37.4.0`) for Apple PCIe Broadcom
Bluetooth functions:

- `PCI\VEN_14E4&DEV_5F69` — Apple BCM4378 Bluetooth (M1 / M2 base) -> child PDO `APPLEBCM\BCM4378_HCI`
- `PCI\VEN_14E4&DEV_5F71` — Apple BCM4387 Bluetooth (M1 Pro/Max, M2) -> child PDO `APPLEBCM\BCM4387_HCI`
- `PCI\VEN_14E4&DEV_5F72` — Apple BCM4388 Bluetooth (M2 Pro/Max, M3 Pro/Max, M4, M5 J704) -> child PDO `APPLEBCM\BCM4388_HCI`
- `PCI\VEN_14E4&DEV_5F72&SUBSYS_00021B36` — synthetic QEMU test transport (`SyntheticTransport = 1`)

It exposes an `MS_BTHX_BTHMINI` child to the Windows Bluetooth stack,
implements the five `IOCTL_BTHX_*` transport operations over Broadcom
converged-IPC rings, and bridges Windows' Hands-Free Profile SCO-bypass DDI
(`bthhfenum.sys`) to dynamic ACX 1.1 audio circuits.

The protocol, ring topology, OTP selection, calibration/PTB commands, and
firmware boot sequence are clean-room adaptations of Asahi Linux's
`hci_bcm4377` driver.

## Status

| Area | State |
| --- | --- |
| Synthetic QEMU transport | Implemented and used for transport testing (`SyntheticTransport = 1`). |
| Hardware variant table (`BCM4378`, `BCM4387`, `BCM4388`) | All three PCIe variants have complete entries in `AppleBcmBtVariantTable[]` (`AppleBcmBluetoothCore.c`: OTP offsets `0x4120`/`0x413c`/`0x415c`, BAR2 offsets, backplane windows, BCM4387 subsystem-control bit-19 erratum, calibration modes, LE quirks). Unknown PCI device IDs fail closed. |
| Physical boot, live-ADT DART policy, and BTHX transport | Hardware-verified on BCM4388 Macs (J414s/J514s/J516c/J704), with `StartType = 3` demand-start service, MSI + bounded completion-ring poll fallback, and warm-restart RTI retention. |
| HCI command, event, and ACL paths | Hardware-verified and host-tested. |
| HFP SCO-bypass ACX 1.1 voice audio | Implemented and hardware-verified: advertises `ScoSupportHCIBypass` (`APPLE_BCM_BT_BTHMINI_SCO_SUPPORT = 2`, 1 SCO channel), configures PCIe HCI SCO routing (`0xFC1C` `Write_SCO_PCM_Int_Param` = `0x01`, patching `0x043D`/`0x043E` data paths to `0x00`), and creates dynamic ACX 1.1 raw circuit child PDOs (`APPLEBCM\BCM4388_HFP_AUDIO`, matched by `AppleBcmBtHfpAudio.inx`, `Class = MEDIA`) supporting full-duplex Capture mic + Render call speaker with 16 kHz Wideband Speech (mSBC / hardware-transcoded Linear PCM) and 8 kHz Narrowband Speech (CVSD). |
| Dual-boot-safe LAA BD_ADDR provisioning (PR #468) | Resolved via `AppleWifiCommon/WifiCountryWin.h` (`AppleWifiWinResolveDeviceMac`): explicit 6-byte `BluetoothAddress` `REG_BINARY` override is used verbatim; otherwise live Aura EL2 ADT (`/arm-io/bluetooth` or `/chosen/mac-address-bluetooth0`) is passed through `AppleWifiBtDeriveWindowsAddr()` (`Mac[0] |= 0x02`, or `Mac[5] ^= 0x01` if already LAA) so Windows and macOS do not overwrite each other's multi-host peripheral link keys (e.g. AirPods). Broadcom VSC `0xFC01` is issued whenever the controller's active BD_ADDR differs from the resolved target. |
| Live-ADT DART bypass | Shared `AppleBcmCommon/AppleBcmDartAdt.h` inspects `/arm-io/dart-apcie0`: `dart,t8020` (M1, SID 1) and `dart,t6000` (M1 Pro/Max/Ultra, SID 1) use direct bypass + `PAGE_WRITECOMBINE` BARs; `dart,t8110` (M2–M5, including M2 T8112 BCM4378/4387) uses `AppleDart.sys` + `PAGE_NOCACHE`. |

Physical bring-up requires an OTP-matched firmware, PTB, and calibration
package. No Apple firmware or per-machine calibration is stored here.

## Safety, shared-device rules, and firmware staging

Bluetooth is function 1 of the same PCIe device as Wi-Fi. The driver never
issues a secondary-bus, chip-wide, or shared-link reset. Function reset is
scoped to fn1 and configuration space is restored before memory decoding is
used again.

Every MMIO access is range-planned against translated BAR resources before it
is issued. Unknown variants, unproven apertures, and invalid manifest data are
rejected. The physical path requests MSI (`MSISupported = 1`) and falls back to
a bounded completion-ring poll when MSI delivery is unavailable.

- **NT object-manager directory path required:** `AppleBcmBluetooth.inx` writes
  `FirmwarePackagePath = \??\C:\NTASI\wireless` under the **driver software
  key** (`PLUGPLAY_REGKEY_DRIVER`, `[Physical_Install.NT]`), not the `.HW` key.
  It is a directory path (the driver appends `\manifest.json`) and **must** use
  an NT object-manager prefix (`\??\...` or `\Device\...`) because
  `ZwCreateFile` cannot open Win32 `C:\...` paths directly.
- **Per-machine extraction & validation:** run
  `tools/extract-j704-wireless-from-macos.py` on macOS (sudo-free, PR #447) for
  J704 (`Mac17,2` M5 BCM4388), and validate bundles with
  `tools/validate-apple-bcm-wireless-firmware.py`.

## Layout

- `AppleBcmBluetooth.c`, `.h`, `.inx`, `.vcxproj`: KMDF device, physical
  bring-up, BTHX child PDO, queues, BD_ADDR provisioning, and interrupt
  integration.
- `AppleBcmBluetoothCore.c`, `.h`: converged-IPC, `AppleBcmBtVariantTable[]`,
  HCI, ring, and access-planner logic.
- `AppleBcmBtHfpCore.c`, `.h`: portable fixed-point mSBC/CVSD codec, SCO packet
  framing, HCI setup snooping/patching, and full-duplex PCM ring pipeline.
- `AppleBcmBtHfpAcx.c`, `.h`, `AppleBcmBtHfpAudio.inx`: `bthhfenum.sys`
  SCO-bypass DDI bridge and `MEDIA`-class ACX 1.1 raw PDO setup INF
  (`APPLEBCM\BCM4388_HFP_AUDIO`).
- `AppleBcmBluetoothOtp.c`, `.h`: OTP parsing and firmware selection.
- `AppleBcmBluetoothManifest.c`, `.h`: package parsing and SHA-256 validation.
- `AppleBcmBluetoothTelemetry.c`, `.h`, `AppleBcmBluetoothTelemetry.layout.json`:
  versioned start and BTHX telemetry (`APPLE_BCM_BT_TELEMETRY_VERSION 17u`).
- `AppleBcmBluetoothDart.h`: shared `AppleBcmCommon` DART client integration.
- `tests/`: portable transport, BAR-access, BTHX, HFP/SCO/mSBC, manifest, OTP,
  physical, and telemetry host tests.
- Shared dependencies: [`../AppleBcmCommon/PROTOCOL.md`](../AppleBcmCommon/PROTOCOL.md)
  and [`../AppleWifiCommon/README.md`](../AppleWifiCommon/README.md).

## Build and test

```sh
tools/driver build bcm-bluetooth
tools/driver package bcm-wireless
drivers/AppleBcmBluetooth/tests/run-host-tests.sh
```

Target-specific wireless packaging lives under `integration/hardware/` and is
validated by `tools/validate-apple-bcm-wireless-firmware.py`.
