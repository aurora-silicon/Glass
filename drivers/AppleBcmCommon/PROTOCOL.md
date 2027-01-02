# Apple Broadcom wireless protocol baseline and shared library

This directory records the hardware-facing ABI and shared helper library used
by Apple's PCIe Broadcom wireless drivers ([`AppleBcmWifi`](../AppleBcmWifi/README.md)
and [`AppleBcmBluetooth`](../AppleBcmBluetooth/README.md)). It intentionally
contains no Apple firmware.

## Supported PCIe Device IDs

| Chip | Wi-Fi PCI ID (fn0) | Bluetooth PCI ID (fn1) | Typical Apple Silicon targets |
| --- | --- | --- | --- |
| BCM4378 | `14e4:4425` | `14e4:5f69` | M1 (`T8103`), M2 base (`T8112`) |
| BCM4387 | `14e4:4433` | `14e4:5f71` | M1 Pro/Max (`T6000`/`T6001`), M2 (`T8112`) |
| BCM4388 | `14e4:4434` | `14e4:5f72` | M2 Pro/Max (`T6020`/`T6021`), M3 Pro/Max (`T6030`/`T6031`), M4, M5 J704 (`T8142`) |

Wi-Fi firmware uses the Broadcom PCIe `msgbuf` protocol; Bluetooth uses
Broadcom's converged-IPC context and HCI/ACL/SCO rings (including PCIe HCI SCO
routing for HFP SCO-bypass ACX audio).

## Shared Components in `drivers/AppleBcmCommon/`

- `AppleBcmDartAdt.h`: portable live-ADT `/arm-io/dart-apcie0` inspection and
  DART policy resolver shared by both drivers:
  - `dart,t8020` (`T8103` M1): 36-bit PA, direct bypass (Wi-Fi SID 0, BT SID 1), `PAGE_WRITECOMBINE` BARs.
  - `dart,t6000` (`T6000`/`T6001`/`T6002` M1 Pro/Max/Ultra): 42-bit PA, direct bypass (Wi-Fi & BT SID 1), `PAGE_WRITECOMBINE` BARs.
  - `dart,t8110` (`T8112` M2 through `T8142` J704): `AppleDart.sys` client ownership, `PAGE_NOCACHE` BARs, never direct T8020 bypass.
- `AppleBcmDartClient.c`, `.h` & `AppleDartClientAbi.c`, `.h`: `AppleDart.sys`
  client contract, arena allocation, and DMA mapping helpers.
- `AppleBcmRing.c`, `.h`: portable ring-buffer math shared with Bluetooth and
  host tests.
- `AppleBcmMsiDiag.c`, `.h` & `AppleBcmInterruptDiag.c`, `.h`: shared five-gate
  MSI and interrupt diagnostics.
- `tests/run-host-tests.sh`: portable ASan/UBSan host tests
  (`AppleBcmRingTests.c`, `AppleBcmMsiDiagTests.c`).

## Provenance and Firmware Packaging Policy

Protocol facts were independently expressed from Asahi Linux commit
`d30d4d31a58b1b8bffbfe343d434445127cd5216` (`bits/080-wifi`):

- `drivers/net/wireless/broadcom/brcm80211/brcmfmac/{pcie,msgbuf,commonring}.*`
  (ISC)
- `drivers/bluetooth/hci_bcm4377.c` (MIT or GPL-2.0-only)
- `arch/arm64/boot/dts/apple/t6020-j414s.dts` and included platform DTS files

`AppleBcm*Core` code is portable C with no Linux or Windows dependency. Host
tests are the executable protocol contract used by both the Windows drivers
and the QEMU device model. Hardware packages must accept user-extracted
firmware, NVRAM, CLM, PTB, and calibration blobs, record their SHA-256 hashes,
and supply NT object-manager paths (`\??\...`) for kernel `ZwCreateFile`
loading (see `tools/extract-j704-wireless-from-macos.py` for J704 and
`tools/validate-apple-bcm-wireless-firmware.py` for schema-2 validation); this
repository does not redistribute proprietary Apple blobs.
