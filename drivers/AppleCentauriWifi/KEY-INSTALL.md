# Key install, port authorization, and local EAPOL offload

Status: **hardware-verified on `j813`/`j815` (`T8142`, Windows 11 ARM64 26100)**
for default keyless WPA2-PSK/CCMP (joins, DHCP, internet traffic at 290–390
Mbit/s), with multi-SoC `T6050`/`T8152` support and `WifiLocalEapol` WPA3/6 GHz
offload merged (`DriverVer = 0.2.12.1`).

This document covers both security paths handled by `CxAddCipherKeys`
(`CentauriWifiCx.cpp`):

1. **Default keyless mode (`WifiFirmwareHandshake = 0`):** Windows' supplicant
   runs the 4-way handshake (or 802.1X EAP) over TR24 and delivers CCMP keys via
   `WDI_SET_ADD_CIPHER_KEYS`. `WifiKeyInstall` sends `AciSetMasterKey`
   (`0x30000`, op `5`) to program hardware CCMP tables, then `WifiPortOpen`
   opens TR25 and authorizes the controlled port once the pairwise key lands.
2. **Firmware-handshake mode (`WifiFirmwareHandshake = 1`):** The firmware runs
   SAE (WPA3 / 6 GHz), PSK-SHA256, or WPA2-PSK itself and already owns the
   hardware keys.
   - With **`WifiLocalEapol = 1`** (`CentauriWifiLocalEapol.c`): because Windows
     11 `WlanSvc` ignores `PortAuthorized = TRUE` on `WDI_AUTH_ALGO_RSNA_PSK`
     and disconnects after 5 s waiting for M1, the driver runs a local
     `DISPATCH_LEVEL`-safe WPA2-PSK 4-way responder over `W->Rx`/`W->Tx` (never
     transmitting on TR24/TR25). `CxAddCipherKeys` **accepts** Windows'
     resulting CCMP keys (counting `KeyInstalled`/`PairwiseInstalled` **without**
     calling `WifiKeyInstall`, so firmware's real hardware keys are never
     overwritten), calls `WifiLocalEapolReset(W)`, and calls `WifiPortOpen(W)`.
   - With **`WifiLocalEapol = 0`** (or when `LocalEapol` is inactive while the
     port is not open): `CxAddCipherKeys` refuses key messages with
     `STATUS_INVALID_DEVICE_STATE`.

Command numbers and layouts follow the Centauri ACI protocol (anchor-verified
against `0x20000 -> AciConnect` and live hardware).

## Component summary

| File | Responsibility |
|---|---|
| `CentauriWifiWdi.h` | `CEN_WDI_KEY_DESC` holds `KeyPresent` and `Key[32]` on the caller's stack only (scrubbed after install). |
| `CentauriWifiWdi.cpp` | `KeyBlobFor()` mirrors `KeyDataLength()` so length and copy never disagree. Copies 16-byte CCMP keys into `Key[]`; scrubs all WDK parser key blobs before cleanup. |
| `CentauriWifiRadio.c` | `WifiKeyInstall` flushes pre-key EAPOL on TR24 (up to 100 ms before pairwise install) and sends `AciSetMasterKey` **`0x30000`** (op `5`). `WifiPortOpen` opens TR25, settles, sets `HostAuthorized = TRUE` / `Gate.HostAuthStatus = STATUS_SUCCESS`, opens `Port` to `CenPortOpen`, and sends post-open country/power-save/roam-scan-off commands. `WifiPrivacyProbe` sends read-only `AciGetPrivacyConfig` **`0x31`** (fallback **`0x70031`**) once at start. |
| `CentauriWifiLocalEapol.c` / `.h` | Pure-C99 SHA-1 / HMAC-SHA1 / PRF-384 / AES-128-KW local 4-way responder for `WifiFirmwareHandshake = 1` + `WifiLocalEapol = 1`; mirrors exact beacon RSN + RSNXE IEs in M3 and scrubs PMK/ANonce/temporaries on M3 or reset. |
| `CentauriWifiCx.cpp` | `CxAddCipherKeys` validates CCMP-128 keys, accepts BIP / BIP-GMAC-256 IGTK entries as no-ops, installs via `WifiKeyInstall` (default mode) or counts without overwriting firmware keys (`JoinKeyed` + `LocalEapol`), opens the port on pairwise install, and scrubs descriptors and WDI request buffers. |
| `CentauriWifi.h`, `AppleCentauriWifi.c` | `WIFI_PORT_DIAG`, 41-slot `AppleCentauriWifiPortV1` (`CWG1`), and 8-slot `AppleCentauriWifiEapolV1` (`CWE1`). |

## Wire format (`CentauriWifiRadio.c`)

ACI command frame header (24 bytes): length at `+0x10`, sequence at `+0x12`,
command ID at `+0x14`, payload at `+0x18`.

**`AciSetMasterKey` (`0x30000`)** — 64-byte (`0x40`) payload, 88-byte (`0x58`)
total message:

```
payload+0x00..0x05  u8[6]  AP BSSID (Key->Peer if pairwise & PeerPresent, else W->JoinBssid)
payload+0x06        u8     key_type (1 = pairwise PTK, 2 = group GTK)
payload+0x07        u8     key_index (0 for pairwise, 1..3 for group)
payload+0x08..0x09  u16    key_op = 5 (CEN_SET_KEY_OP_DIRECT; firmware uses negotiated CCMP-128)
payload+0x0a..0x0b  u16    key_len = 16
payload+0x0c..0x1b  u8[16] raw CCMP-128 key bytes
payload+0x1c..0x3f  u8[36] zero
```

Direct-install op `5` programs the firmware's hardware CCMP tables and enables
TR25 hardware encryption on the peer; no separate `AciHostAuthorization` (`0x10`)
command is sent.

**`AciGetPrivacyConfig` (`0x31` / `0x70031`)** — no payload. Read-only; sent
once at device start (`WifiPrivacyProbe`). An unanswered probe returns
`STATUS_IO_TIMEOUT` without faulting the session.

## Pairwise, group, and management keys

- **Pairwise (PTK):** `key_type = 1`, `key_index = 0`, peer BSSID verified
  against `W->Cx.Bssid`. Before sending the command while `Port == CenPortEapolOnly`,
  `WifiKeyInstall` drains queued/in-flight TR24 EAPOL frames for up to 100 ms so
  plaintext M4 transmits before hardware encryption engages.
- **Group (GTK):** `key_type = 2`, `key_index = 1..3`. A group key alone (or a
  group key arriving before the pairwise key) is installed but **never** opens
  the controlled port; `WifiPortOpen` requires `PairwiseInstalled > 0` (or
  `JoinKeyed` / `CEN_JOIN_AKM_OPEN`).
- **Management (IGTK):** `WDI_CIPHER_ALGO_BIP` and `WDI_CIPHER_ALGO_BIP_GMAC_256`
  are accepted as counted no-ops in `CxAddCipherKeys` (without opening the port
  alone).
- **Re-key:** Arrives with `Port == CenPortOpen`, installs the new key via
  `AciSetMasterKey` (default mode) or counts it (`JoinKeyed` + `LocalEapol`),
  and skips `WifiPortOpen` since TR25 and the port are already open.

### Diagnostics (`AppleCentauriWifiPortV1` & `AppleCentauriWifiEapolV1`)

- **`AppleCentauriWifiPortV1` (`CWG1`, 41 DWORDs):**
  - **slot 26** = overall `WDI_SET_ADD_CIPHER_KEYS` result (`NTSTATUS`).
  - **slots 37–38** = `AciGetPrivacyConfig` opcode that answered (`0x31`,
    `0x70031`, or `0`) and its status (persists across associations).
  - **slot 39** = `Gate.HostAuthStatus` (`STATUS_SUCCESS` once `WifiPortOpen`
    authorizes the port).
  - **slot 40** = count of successful key installs for this association.
  - A firmware that never answers `AciSetMasterKey` triggers a 1.5 s command
    timeout (`AppleCentauriWifiFaultV1`, slot 26 = `STATUS_IO_TIMEOUT`) and
    bus firmware reload.
- **`AppleCentauriWifiEapolV1` (`CWE1`, 8 DWORDs, written when `LocalEapol` runs):**
  counts `M1Sent`/`M2Seen`/`M2BadMic`/`M3Sent`, beacon/RSN lengths, and
  `LocalEapol` state + `M4Seen`.

## Safety invariants preserved

- `KeyEverInstalled` is latched **before** the first key byte or firmware-join
  secret reaches the bus (even if the command later fails): once set, this start
  never captures firmware memory in `AppleCentauriBusCrashV1`.
- Key material is scrubbed with `RtlSecureZeroMemory` at every boundary:
  - WDK parser allocations (`ScrubKeys` in `CentauriWifiWdi.cpp`),
  - `CxAddCipherKeys` stack descriptors and the WDI request buffer beyond
    `WDI_MESSAGE_HEADER` (`CxScrubRequest`),
  - `WifiKeyInstall` stack payload and the DMA command slot once the firmware
    fetches the command (`WifiCommandScrub` wipes all command slots on clean
    stop after `FirmwareHandshake`),
  - `CentauriWifiLocalEapol.c` scrubs PMK, ANonce, key-wrap temporaries, and
    clears `W->Tx`/`W->Rx` FIFOs in `WifiLocalEapolReset` so synthetic M4 never
    leaks onto TR25.
- `WDI_SET_DELETE_CIPHER_KEYS` remains a counted no-op (the firmware's delete
  opcode is unrecovered; stale keys are benign whereas guessing an opcode is
  not).
- In default mode (`WifiFirmwareHandshake = 0`), the credential helper IOCTLs
  (`0xA15`/`0xA16`) complete with `STATUS_INVALID_DEVICE_REQUEST`.
- `AciPrivacyConfig` (write) is deliberately never sent.

## Remaining verification notes

- WPA2-PSK/CCMP is verified on `j813`/`j815`; WPA2-Enterprise and periodic
  re-keys have had less dedicated live hardware exercise.
- EAPOL on TR24 shares the TR25 descriptor/completion contract; a malformed TR24
  completion stops CR192 draining (counted in `AppleCentauriWifiPortV1` slot 18).
