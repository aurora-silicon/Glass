# AppleCentauriWifi

Apple N1 (`centauri` / `t2026`) Windows 11 ARM64 Wi-Fi kernel driver
(`DriverVer = 0.2.12.1`, HWIDs `AURORA\N1ALPHA` and `PCI\VEN_106B&DEV_1902`):
Alpha ACIPC, a WiFiCx 1.0 extensible station over the firmware's Ethernet-framed
packet DMA (802.11 ↔ 802.3 bridge for `nwifi.sys`), and NetAdapterCx 2.5 packet
queues. Supports M5 MacBook Air (`j813`/`j815`, `T8142`), M5 Pro/Max
(`j714s`+, `T6050`/`T6051`), and M6 MacBook Pro (`j804`, `T8152`, host-verified
awaiting physical HW sign-off).

Read [the Windows stack overview and prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or installing. The same build produces ARM64 user-mode
`CentauriWifiControl.exe` (administrator `status`, `scan`, and `disconnect`,
ABI 2) and `CentauriWifiHelper.exe` (optional service for `WifiFirmwareHandshake = 1`).

## Zero-touch identity and regulatory country

No manual registry provisioning is required under normal operation:

- **`WifiAddress` (optional `REG_BINARY`, 6 bytes):** Explicit override under
  the device's `Device Parameters` key. When absent, `AppleWifiWinResolveDeviceMac`
  ([`../AppleWifiCommon/WifiMacAdt.h`](../AppleWifiCommon/WifiMacAdt.h))
  reads the factory Wi-Fi MAC from the live Aura EL2 ADT (`/arm-io*/wlan`,
  `pci-bridge*/{centauri-alpha,wlan}`, or `/chosen/mac-address-wifi0`) and fails
  closed if neither is valid.
- **`WifiCountry` (optional `REG_BINARY` 2/3 bytes or `REG_SZ` 2 ASCII letters,
  e.g. `"US"`, `"DE"`, `"JP"`):** Pins the regulatory domain. When absent, the
  driver resolves Windows system Geo (`Name`/`Nation`) or `LocaleName`, falls
  back to firmware `getCountryCode` (cmd 10), and updates dynamically from
  802.11d beacon Country IE consensus after idle scans, refreshing the active
  channel list via firmware `getChannelList` (cmd 19).

## Connection, key installation, and hardware status

Connecting belongs to Windows WLAN Settings. In the default keyless mode
(`WifiFirmwareHandshake = 0`):

- The connect command (`0x20000`) runs with RXC L2 rule 0 disabled (cmd `0x33`,
  TLV 345) so incoming EAPOL frames reach the host. The association is reported
  to Windows as unauthorized and Windows' own supplicant runs the WPA2 4-way
  handshake (or 802.1X EAP) through an EAPOL-only port gate (`0x888E`, TX on
  TR24). No control IOCTL accepts network credentials in this mode.
- `WDI_SET_ADD_CIPHER_KEYS` validates 16-byte CCMP keys (and accepts
  BIP/BIP-GMAC-256 IGTK entries as a no-op). Each valid CCMP key is sent to the
  firmware via `AciSetMasterKey` (`0x30000`, op `5`, carrying the AP BSSID, key
  type `1=PTK`/`2=GTK`, key index, and 16-byte key) after flushing any pending
  pre-key EAPOL frame on TR24. Once this association's pairwise key lands,
  `WifiPortOpen` opens TR25 and authorizes the controlled port (a group key
  alone never opens it). Re-keys use the same command.
- Key bytes live only in bounded stack buffers and the command's DMA slot, each
  scrubbed with `RtlSecureZeroMemory` once consumed. Progress is recorded under
  `Device Parameters` as `AppleCentauriWifiConnectV2` and
  `AppleCentauriWifiPortV1`. See [KEY-INSTALL.md](KEY-INSTALL.md) for the exact
  wire layout and both default and `WifiLocalEapol` modes.

**Hardware status:**
- **`j813`/`j815` (`T8142`, Windows 11 ARM64 26100):** Primary hardware-verified
  target — WPA2-PSK/CCMP joins and carries traffic at 290–390 Mbit/s, with
  interrupt-driven RX (`#419`), S0ix/Modern Standby SoC sleep, and S4/Fast
  Startup resume.
- **`j714s` (`T6050`):** Active bring-up (`#330`, defaults to `WifiStartTlv = 0`
  and `WifiJoinMode = 5`, with 6 GHz + local EAPOL offload merged).
- **`j804` (`T8152`):** Unified bring-up (`WifiStartTlv = 386`, `WifiJoinV2`
  profile-27 scans and 14-byte TLV 376 joins), host-verified awaiting physical
  HW sign-off.
- Implemented but less exercised on hardware: open networks, hidden-network
  directed probes (TLV 258 on Rev 92+ / `T8152`), scan cancellation, and
  WPA2-Enterprise.

The scan backend supports nonblocking begin/step/cancel, directed SSID probes,
passive-only scans, Rev 92+ / `T8152` profile-27 TLV `0x104` channel-list
chunks, and 6 GHz RNR-guided + rotating PSC passive scanning (under
`WifiFirmwareHandshake = 1`), retaining bounded raw beacon/probe frames for the
WDK scan TLV encoder (`CentauriWifiScanTlv.cpp`). The `CentauriWifiControl.exe`
`scan` command remains synchronous and rejects scans while connected.
*(Historical note: [docs/j813-wifi-async-scan.md](../../docs/j813-wifi-async-scan.md)
documents the initial pre-WiFiCx 3-chunk async scan bring-up before WiFiCx,
directed/passive scans, profile-27 TLV `0x104`, and 6 GHz `WDI_BAND_ID_6000`
landed.)*

## Multi-SoC behavior, throughput, and tunables (`0.2.12.1`)

Default runtime behavior:
- After every join, sends `0x20016` (firmware roam and background scans off;
  without it the radio leaves the channel for seconds).
- Delivers RX completions with footer bit 24 at their prefix offset (`+2`) and
  skips malformed RX completions (reposting known buffers) instead of stalling
  CR207.
- Answers periodic background scans on a healthy link (`> -72 dBm`) and
  manual/background scans on a busy link (`>= 50 frames/s` within
  `WifiBusyScanDeferMs`) from cached BSS entries to avoid off-channel stalls.
- Polls firmware link status (cmd 20) and station rates (`0xB0001`, TLVs
  `0xF901` / `0xF920`) every 2 s and reports them to NetAdapterCx and WiFiCx.
- Advertises HE/EHT and 160 MHz to WiFiCx (falling back to HT/VHT if refused),
  plus 6 GHz (`WDI_BAND_ID_6000`, HE/EHT up to 160 MHz) when
  `WifiFirmwareHandshake = 1`.
- Selects `WifiJoinV2` (14-byte TLV 376, 22–26-byte RSNE, profile-27 TLV
  `0x104` scans) automatically on `T8152` and any firmware reporting `Rev 92+`
  via `CEN_PLATFORM_INTERFACE.FirmwareRevision`.

### Core `WIFI_TUNE` registry DWORDs (`Device Parameters`)

Read at device start in `WifiTuneLoad()`; effective values are written back as
`AppleCentauriWifiTuneV1` (`{CWU2, 17 values in order, registry bitmask}`):

| Value | Default | Meaning |
|---|---|---|
| `WifiRoamScanOff` | 1 | Send `0x20016` after each join |
| `WifiBusyScanDeferMs` | 2000 | Answer manual/background scans from cache after a busy 500 ms window (0–60000; 0 = always scan) |
| `WifiRxExtendedPrefix` | 1 | Deliver footer-bit-24 RX frames at prefix offset (0 = drop) |
| `WifiRxBadSkip` | 1 | Skip a malformed RX completion and repost its buffer (0 = stop draining) |
| `WifiDataPollUs` | 250 | Data timer period while traffic is active (50–2000 µs) |
| `WifiDataIdleUs` | 1000 | Data timer period when idle (100–20000 µs) |
| `WifiDataHoldMs` | 20 | How long the active period outlasts the last activity (1–1000 ms) |
| `WifiDoorbellMinUs` | 0 | >0: coalesce data doorbells to one per interval (0–2000 µs; Alpha plist `min_interval_usec` = 1000) |
| `WifiTxInflightMax` | 0 | >0: cap TR25 in-flight frames (0–254; Linux uses 64) |
| `WifiLinkStatsMs` | 2000 | Link status/rate query period (0–60000 ms; 0 = static 866.7/144.4 Mbit/s estimate) |
| `WifiEnterprise` | 1 | Advertise and join RSNA (802.1X)/CCMP (turned off automatically when `WifiFirmwareHandshake = 1`) |
| `WifiEnterpriseFwAkm` | 3 | Firmware AKM byte (connect `+0x47`) for 802.1X (1–255; unmeasured on hardware — try 4 or 5 if refused) |
| `WifiPhyExtended` | 1 | Advertise HE/EHT and 160 MHz (and 6 GHz when `WifiFirmwareHandshake = 1`) to WiFiCx |
| `WifiFirmwareHandshake` | 0 | 1: firmware runs SAE/PSK-SHA256/WPA2-PSK handshake (enables WPA3 and 6 GHz `WDI_BAND_ID_6000`; requires `CentauriWifiHelper`, disables `WifiEnterprise`) |
| `WifiPowerSave` | 0 | 1: firmware may doze on an idle link (disabled automatically when `WifiAwdl = 2`) |
| `WifiAwdl` | 0 | 1: allocate 32 MiB window + AWDL rings; 2: also start AWDL interface (turns `WifiPowerSave` off; resets to 1 after a firmware fault) |
| `WifiRxLarge` | 0 | 1: 2047 receive buffers in 32 MiB shared memory instead of 511 in 16 MiB |

### Additional SoC / diagnostic registry DWORDs (`Device Parameters`)

Also read by `WifiTuneLoad()` from the same `Device Parameters` key (outside
`AppleCentauriWifiTuneV1`):

| Value | Default | Valid range / meaning |
|---|---|---|
| `WifiTxTid` | `0` | `0–7`: QoS TID written into bits `29:27` of the TR25 TX descriptor metadata word. |
| `WifiPowerSaveMode` | `3` | `0–3`: Parsed into `PowerSaveOffMode` (reserved diagnostic field; `CentauriWifiPowerSave.c` currently uses `CEN_PS_MODE_AWAKE = 3`). |
| `WifiStartTlv` | SoC-dependent (`0` on `T6050`, `386` on `T8152`, `385` on `T8142`/other) | `0`, `385`, or `386`: TLV tag appended to `AciStartInterface` (cmd 2); `0` sends the 5-byte `T6050` payload with no TLV. |
| `WifiJoinMode` | SoC-dependent (`5` on `T6050`, `0` on `T8142`/`T8152`/other) | `0–5`: `join_mode` byte carried in TLV 304 of `AciConnect` (`0x20000`). |
| `WifiFwAkmOverride` | `0` | `0–15`: Diagnostic firmware AKM override under `WifiFirmwareHandshake = 1` (`4` forces PSK when PMK + WPA2-CCMP are available; `8` suppresses setting `payload[0x46] = CEN_FW_AUTH_SAE`). |
| `WifiLocalEapol` | `0` | `0–1`: Enables `CentauriWifiLocalEapol.c` under `WifiFirmwareHandshake = 1` so Windows 11 `WlanSvc` completes its local WPA2-PSK 4-way handshake instead of dropping the link after 5 s (see [WPA3 and 6 GHz](#wpa3-and-6-ghz-firmware-handshake-and-local-eapol) below). |

`AppleCentauriWifiPerfV1` (24 DWORDs, `CWP2`, every 10 s while connected) and
`AppleCentauriWifiDiagV1` (22 DWORDs, `CWX2`) record RX/TX counts, doorbells,
link rates/channel/RSSI, cached scans, and timer/queue depths.

## Interrupts and polling

Without a bus interrupt, the driver polls rings from `WifiTimer` (1 ms) and
`WifiDataTimer` (250 µs active / 1 ms idle; 25 ms passive poll and paused
`DataTimer` when the display is off). When `AppleCentauriBus` supplies an
interrupt via `GUID_CENTAURI_INTERRUPT_INTERFACE`
([BUS.md](../AppleCentauriCommon/BUS.md#wi-fi-interrupts-failure-model-written-before-the-change),
merged in PR `#419`), `WifiInterrupt` services completions directly,
`WifiDataTimer` runs only to flush deferred doorbells, and `WifiTimer` drops to
a 100 ms safety pass whenever no scan/join/EAPOL/backlog work is active.

No configuration is required. The slow cadence begins only after the first live
interrupt arrives, and three safety passes that discover unannounced work with
no interrupt in between fall back to polling for the remainder of that start.
`AppleCentauriWifiInterruptV1` (7 DWORDs, `CWI1`) records interrupt status and
counts. Covered by `tests/e2e/centauri-native` (section L of
[`FAILURE-MODES.md`](../../tests/e2e/centauri-native/FAILURE-MODES.md)).

**Not available through this driver:** 6 GHz in default keyless mode (6 GHz
mandates WPA3-SAE/PMF and requires `WifiFirmwareHandshake = 1`); GCMP/Suite-B;
MLO; fast roaming (802.11r — Windows roams by disconnect and reconnect);
networks with a TKIP group key; and WoWLAN. In default keyless mode
(`WifiFirmwareHandshake = 0`), WPA3-SAE-only, MFPR (PMF-required), and
PSK-SHA256-only networks are refused (IGTKs are accepted as no-ops on transition
networks).

## Firmware power save

Command 7 lets the firmware doze between beacons (`0`) or stay awake (`3`). By
default (`WifiPowerSave = 0`) the radio stays awake. With `WifiPowerSave = 1`,
portable `CentauriWifiPowerSave.c` keeps the radio awake for 400 ms after each
exchange and 2 s after a burst, dozing otherwise (and ending holds before warm
standby). `AppleCentauriWifiPowerSaveV1` (9 DWORDs, `CWE1`) records mode,
commands, wakeups, and awake time. Host-tested by `tests/run-host-tests.sh`
and section M of `tests/e2e/centauri-native/FAILURE-MODES.md`.

## Receive buffers

By default the 16 MiB DMA window holds 511 RX buffers. With `WifiRxLarge = 1`,
the driver requests a 32 MiB DMA window and posts 2047 RX buffers (falling back
to 511 if 32 MiB cannot be allocated). `AppleCentauriWifiRxFillV1` (6 DWORDs,
`CWB1`) tracks peak fill and half/full counts.

## The firmware's second interface (AWDL)

With `WifiAwdl = 1`, the driver requests a 32 MiB window (2047 shared RX
buffers), queries AWDL start defaults (cmd 8 on interface 1), and opens
completion rings 18, 78, and 79 (vectors 210, 194, 195). With `WifiAwdl = 2`,
it also starts the interface with a random local address (`CentauriAwdl.c`,
cmds 1/2/12, TR31, 3.15 s refresh), pauses AWDL during scans, 2.4 GHz joins,
and standby, and automatically resets `WifiAwdl` back to `1` if a firmware
fault occurs after touching AWDL. Telemetry is recorded in
`AppleCentauriWifiAwdlV1` (29 DWORDs, `CWA2`); covered by section N of
`tests/e2e/centauri-native/FAILURE-MODES.md`.

## WPA3 and 6 GHz: firmware handshake and local EAPOL

WiFiCx supports SAE only with host-driven authentication frames, which the N1
firmware protocol does not expose. Instead, the N1 firmware runs SAE (including
**6 GHz**, `WDI_BAND_ID_6000`, HE/EHT up to 160 MHz, TLV 316 `0x44`),
PSK-SHA256, or WPA2-PSK internally when `WifiFirmwareHandshake = 1`:

1. Keep RXC L2 rule 0 enabled so firmware consumes over-the-air EAPOL and runs
   SAE / PMF / 4-way handshake itself.
2. When Windows connects, the driver asks the `CentauriWifiHelper` service for
   that single network's saved profile credential (`IOCTL_CEN_WIFI_CREDENTIAL_WAIT`
   / `SET`, available only when `WifiFirmwareHandshake = 1`). Credentials are
   never logged and are wiped on both sides when the join ends.
3. Advertise `WDI_BAND_ID_6000` (when `WifiPhyExtended = 1`) and include up to
   5–15 6 GHz channels per scan (prioritizing RNR-discovered co-located AP
   channels and rotating the 15 6 GHz PSC channels passively inside Windows' 4 s
   scan budget). WPA3-only, PMF-required, and PSK-SHA256-only networks are
   presented to Windows as WPA2-Personal (`WDI_AUTH_ALGO_RSNA_PSK`).
4. **Local EAPOL responder (`WifiLocalEapol = 1`, `CentauriWifiLocalEapol.c`):**
   On Windows 11, `WlanSvc` ignores `PortAuthorized = TRUE` for
   `WDI_AUTH_ALGO_RSNA_PSK` and tears down the link after 5 s waiting for
   EAPOL-Key M1. With `WifiLocalEapol = 1`, once the firmware's own SAE/PSK join
   completes, `CentauriWifiLocalEapol.c` runs a pure-C99, `DISPATCH_LEVEL`-safe
   local WPA2-PSK 4-way exchange over `W->Rx`/`W->Tx` (never transmitting on
   TR24/TR25), mirroring the AP beacon's exact RSN + RSNXE IEs in M3.
   `CxAddCipherKeys` then validates Windows' CCMP keys without sending
   `AciSetMasterKey` (preserving the firmware's real hardware keys), wipes
   `LocalEapol` state, and opens the controlled port cleanly. Telemetry is
   written to `AppleCentauriWifiEapolV1` (8 DWORDs, `CWE1`) alongside
   `AppleCentauriWifiCredentialV1` (10 DWORDs, `CWK1`).

To enable, copy `CentauriWifiHelper.exe` to an administrator-only directory and
register the service:

```powershell
sc.exe create CentauriWifiHelper binPath= "C:\Program Files\Glass\CentauriWifiHelper.exe" start= auto depend= Wlansvc
sc.exe start CentauriWifiHelper
```

Set `WifiFirmwareHandshake = 1` (and `WifiLocalEapol = 1` on Windows 11) under
the Wi-Fi device's `Device Parameters` key and restart the device. Setting
`WifiFirmwareHandshake = 0` and restarting restores default keyless mode.

Limits in firmware-handshake mode:
- Windows Settings displays WPA3 networks as WPA2; wrong passwords look like
  generic connection failures.
- WPA2-Enterprise is disabled (`WifiEnterprise` is forced off because firmware
  retains EAPOL).
- `CentauriWifiHelper` runs as LocalSystem and sees all-users profiles only
  (wait timeout 3 s; pre-add with `netsh wlan add profile` if needed); raw
  256-bit-key-only profiles cannot be used for SAE.
- Downgrade protection: once an SAE-only AP is seen, weaker WPA2 copies of the
  same SSID are refused (tracks first 64 heard SAE-only names plus the last 16
  joined).

## Power management and driver restarts

- **Warm S0ix (`WarmSuspended`):** On non-Hibernate/non-Shutdown D3 (`WifiExit`),
  timers and interrupts stop, AWDL stops, power-save holds end, and the N1 stays
  live. On `WifiEnter`, if `CenHealthy(&Bus)` confirms the chip stayed up,
  interrupts and timers resume in place; otherwise the driver requests a bus
  reload (`CEN_RECOVERY_RESUME` or `CEN_RECOVERY_FAULT`).
- **Modern Standby SoC deep sleep (`WifiStandbyQuiet`):** Registered with
  `AppleCentauriBus` via `CenRegisterStandby` after start completes; pauses
  AWDL, interrupts, timers, and workers and drains backpressured TX rings while
  the bus clamps N1 across SoC sleep.
- **S4 / Fast Startup & driver restarts:** The N1 firmware accepts one IPC start
  per load. Restarting, updating, disabling/enabling the Wi-Fi device, or
  resuming from S4/clamped standby triggers an `AppleCentauriBus` reload (once
  per start; fault reloads capped at 3/hour; `REUSE` and `RESUME` do not count
  against the fault budget). On J815, Wi-Fi returns ~11.5 s after a restart;
  later builds also reloaded cleanly after idle and download faults injected via
  `AppleCentauriWifiTestFaultV1` (see [BUS.md](../AppleCentauriCommon/BUS.md)).
