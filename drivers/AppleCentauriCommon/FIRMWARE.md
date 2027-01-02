# Centauri firmware container (FTAB) — characterization

The firmware payload for the Apple N1 wireless part (`centauri`, Apple `t2026`):
where it lives, how the container is laid out, what its sub-images are, how
Windows stages and authenticates it, and the provenance policy applied to the
bytes.

**Summary:** Apple packages all 34 `Wireless1,*` firmware components declared in
an N1 Mac's restore manifest into **one file**,
`Firmware/t2026macG1/Release/ftab.bin` (a direct zip entry in the IPSW, ~32 MB).
It is an Apple FTAB container holding RTKit OS (`rkos`), Wi-Fi/Bluetooth ACIPC
firmware (`aciw`/`acib`), MAC/PHY/regulatory sub-images, a nested chip-side load
map (`2ftb`), and assert/log catalogs (`_osl`, `_wfa`). No Apple firmware bytes
ever enter this repository; `AppleCentauriBus` loads the user's staged
`<board>-ftab.bin` and verifies its SHA-256 digest before ROM DMA.

## 1. Staging and authentication on Windows

On target Apple Silicon Macs, [`aurora-installer`](https://github.com/aurora-silicon/aurora-installer)
extracts per-machine vendor firmware onto `ESP:\vendorfw\`. On Windows 11, run
[`tools/stage-aurora-vendorfw.ps1`](../../tools/stage-aurora-vendorfw.ps1) as
Administrator to verify digests, stage the FTAB into
`C:\Windows\System32\drivers\aurora-firmware\apple\centauri\<board>-ftab.bin`,
and write the 32-byte `REG_BINARY` `FirmwareSha256` value under
`ACPI\AURA8130`'s `Device Parameters` key:

```powershell
powershell -ExecutionPolicy Bypass -File tools\stage-aurora-vendorfw.ps1 -ProvisionCentauriHash
```

At device start (`AppleCentauriBus.c`), the bus driver:
1. Reads the live ADT `/chosen/board-id` (failing closed if absent or out of
   range) and `target-type` (e.g. `j813`, `j815`, `j714s`, `j804`).
2. Reads the required 32-byte `FirmwareSha256` from the `ACPI\AURA8130` device
   key (there is no default hash in the driver or INF).
3. Searches `\SystemRoot\System32\drivers\aurora-firmware\apple\centauri\<target-type>-ftab.bin`
   first, then SoC-family candidate paths (`j815`/`j813`/`AppleN1-25G76.ftab` on
   `T8142`; `j714s`/`j716s`/`j714c`/`j716c`/`k114*`/`k116*-ftab.bin` on
   `T6050`/`T6051`; `j804-ftab.bin` on `T8152`), authenticating SHA-256 via CNG
   (`BCryptHash`) inside the candidate loop so multi-board images pick the
   matching file.
4. Bounds the image to `0x30..64 MiB`, holds it immutable through
   `cen_core_boot()`, parses the `"Rev a.b.c"` version string (exposed to
   `AppleCentauriWifi` via `CEN_PLATFORM_INTERFACE.FirmwareRevision`; Rev `92+`
   selects `WifiJoinV2` / profile-27 scans), and hands the container and
   expanded `2ftb` regions (`mswc`, `msww`, `mswb`, and optional `cras`) to the
   Control function.

## 2. Policy on the bytes

Identical to `tools/stage-j414s-wireless-firmware.py` and `LICENSES.md`:
**Apple firmware bytes never enter git (`/build/` is gitignored in `.gitignore`);
only tags, sizes, and hashes are ever printed or committed.**

Nothing in this project decrypts, re-signs, or redistributes Centauri firmware.
The container bytes must come from the user's own macOS installation.

## 3. Provenance and baseline characterization sample

The structural measurements in §4–§5 below were taken from the initial J813
macOS `26.6.1` (`25G76`) IPSW baseline (`j813ap` build identity). Newer macOS
`27.2` / `27.3` N1 images (for example Rev `92.4.10` on `j815`, `j714s`, and
`j804`) use the same `rkosftab` container structure and `2ftb` load-map format.

In the `j813ap` build identity, all 34 `Wireless1,*` manifest components point
to `Firmware/t2026macG1/Release/ftab.bin`:

```
Wireless1,ACIBT           Wireless1,ACIBTLPEM        Wireless1,ACIBTManuf
Wireless1,ACIWIFI         Wireless1,ACIWiFiTxManuf   Wireless1,BTSecondary
Wireless1,BTSecondaryManuf                           Wireless1,CoexRealTimeArbiter
Wireless1,CCPUApplicationFirmware                    Wireless1,PhyBlueTooth
Wireless1,PhyBlueTooth5G  Wireless1,PhyBlueTooth5GManuf
Wireless1,PhyBlueToothLPM Wireless1,PhyBlueToothManuf
Wireless1,PhyBluetooth5GTrim                         Wireless1,PhyBluetoothTrim
Wireless1,RTKitOS         Wireless1,RTKitOSLPEM      Wireless1,ScanBTLPEM
Wireless1,ScanBTManuf     Wireless1,ScanBluetooth    Wireless1,ScanWifi
Wireless1,ScanWifiManuf   Wireless1,WiFiRx           Wireless1,WiFiRxManuf
Wireless1,WiFiTx          Wireless1,WiFiTxManuf      Wireless1,WifiRegData
Wireless1,Wifi2GLMAC      Wireless1,Wifi2GLMACManuf  Wireless1,Wifi2GLPhy
Wireless1,Wifi2GLPhyManuf Wireless1,Wifi2GLPhyTrim   Wireless1,Wifi5GLMAC
Wireless1,Wifi5GLMACManuf Wireless1,Wifi5GLPhy       Wireless1,Wifi5GLPhyManuf
Wireless1,Wifi5GLPhyTrim
```

Contrast `j704` (MacBook Pro 14" M5, `Mac17,2`) — the same `T8142` SoC — which
ships a Broadcom BCM4388 (`14E4:4434` Wi-Fi, `14E4:5F72` Bluetooth) instead of
N1.

Baseline `25G76` sample:

| Field | Value |
|---|---|
| Member | `Firmware/t2026macG1/Release/ftab.bin` |
| Size | 34,108,536 bytes |
| SHA-256 | `97b6ad3fd20772f1193319957e5a10a4fd469e4921c2061abaacd8c7d90ce1f4` |
| Build banner (`bver`) | `256.2708120003000000.4385 \| 25.6.0.0 \| date:2026 7 11 \| chip_revision_b0` |

## 4. Container layout

Verified in `CentauriPlatformCore.c` (`find()`, `secondary()`, `cen_core_boot()`):

```
0x00  u32     0x19006000       version-ish word
0x04  u32     1
0x08  16 B    zero
0x20  char[4] "rkos"           owner tag
0x24  char[4] "ftab"           magic
0x28  u32     N                entry count (81 in the 25G76 baseline; core bounds 1..256)
0x2c  u32     zero
0x30  entry[] 16 bytes each:   char tag[4]; u32 offset; u32 size; u32 pad
```

Payload data begins immediately after the directory (`0x30 + 16 × N`, e.g.
`0x540` for 81 entries). `CentauriPlatformCore.c` validates the `rkosftab` magic,
header bounds, unique non-overlapping tags, and size limits before starting ROM
DMA.

## 5. Sub-images (25G76 baseline, 81 entries)

### 5.1 Coprocessor OS and ACIPC firmware

| Tag | Baseline size | Meaning |
|---|---|---|
| `rkos` | 0xDCD40 | RTKit OS — the Centauri coprocessor's operating system |
| `rkol` | 0xCDD20 | RTKit OS, LPEM (low-power engine) variant |
| `aciw` | 0x276CC0 | ACI Wi-Fi firmware |
| `acib` | 0x1E3220 | ACI Bluetooth firmware |
| `acim` | 0x1E3220 | ACI Bluetooth, manufacturing |
| `awma` | 0x276CC0 | ACI Wi-Fi Tx, manufacturing |

The part runs Apple's RTKit OS internally (modeled elsewhere in
`drivers/AppleRtkit`), while exposing ACIPC over PCIe to the host.

### 5.2 Wi-Fi MAC and PHY

`w2lp`/`w5lp` (2 GHz / 5 GHz lower MAC PHY), `w2pp`/`w5pp` (PHY),
`wftp`/`wfrp` (Tx/Rx PHY), `scaw` (scan), each with a `*m` manufacturing twin
(`w2lm`, `w5lm`, `w2pm`, `w5pm`, `wftm`, `wfrm`, `swfm`) and `w2pt`/`w5pt` trim
variants.

### 5.3 Bluetooth PHY

`phyb` (PHY), `bt5p` (5 GHz PHY), `btse` (secondary), `scab` (scan), with
`pbtm`/`bt5m`/`btsm`/`sbtm` manufacturing twins, `pbtt`/`bt5t` trim variants,
and `lpbt`/`pbtl`/`sbtl` low-power variants.

### 5.4 Tables and metadata

| Tag(s) | Count | Meaning |
|---|---|---|
| `P002`–`P031` | 18 | ACI regulatory power tables (`0xCAFECAFE` magic, version `9.0`). |
| `W000`–`W004` | 5 | 248-byte regulatory descriptors, referenced by tag from `wfrd`. |
| `wfrd` | 1 | Wi-Fi regulatory data index (`Wireless1,WifiRegData`). |
| `R000`–`R004` | 5 | Binary tables, purpose not decoded. |
| `S000`–`S003` | 4 | `__SRM_nn` descriptor tables, purpose not decoded. |
| `C000`–`C004` | 5 | Binary calibration tables, purpose not decoded. |
| `crta` | 1 | Coexistence real-time arbiter (`Wireless1,CoexRealTimeArbiter`). |
| `bver` | 1 | ASCII build banner (§3). |
| `ccaf` | 1 | 32 bytes of `CCAF_` filler (`CCPUApplicationFirmware`, unpopulated on Mac). |

### 5.5 Nested containers

Three entries are structured containers:

- **`2ftb`** — nested FTAB (34 entries in the baseline) whose `offset`/`size`
  fields define the expanded secondary DMA buffer layout (`CentauriPlatformCore.c`
  allocates the expanded buffer, copies the `2ftb` header, and hands `mswc`,
  `msww`, and `mswb` to Control, Alpha, and Beta via PCI config `0xF88..0xF90`;
  it also locates the optional `cras` region for opt-in crash capture via
  `cen_core_crash()`). Regions include `msww` (2 MiB), `mswb` (1.5 MiB), `mswc`
  (3 MiB), `cras`, and per-band/task regions.
- **`_osl`** — nested FTAB holding one `rkos` entry: the RTKit OS log
  format-string catalog (`CoProcBinaryLogger`).
- **`_wfa` / `_wma`** — XML property lists (~3.2 MiB each): the Wi-Fi
  firmware's assert and log symbol catalog (6,926 entries across `UMAC`,
  `LMAC2G`, `LMAC5G`, `TX`, `PHY5G`, `PHY2G`, `SCAN`, and `RX` in the baseline).

## 6. Status summary

| Item | State |
|---|---|
| Container layout, entry validation, `2ftb` expansion | **Implemented and verified on silicon** in `CentauriPlatformCore.c` and `AppleCentauriBus.c` (plus 70 offline scenarios in `tests/e2e/centauri-platform.py`). |
| Per-board staging and SHA-256 authentication | **Implemented** via `tools/stage-aurora-vendorfw.ps1 -ProvisionCentauriHash` and CNG `BCryptHash` in `AppleCentauriBus.c`. |
| Firmware loading and boot | **Hardware-verified** on `T8142` (`j813`/`j815`) and `T6050` (`j714s`), including macOS `27.2`/`27.3` Rev `92+` images; host-verified on `T8152` (`j804`). |
| Tag decoding | Core OS/ACIPC/load-map/regulatory/log tags identified; `R`, `S`, `C` auxiliary tables remain undecoded (passed through intact inside the signed FTAB). |
