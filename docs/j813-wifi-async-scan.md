# J813 asynchronous scan and management data

> [!NOTE]
> **Historical design slice — superseded by the shipped WiFiCx N1 driver:**
> This note records the initial asynchronous scan engine and WDI TLV boundary
> built *before* native WiFiCx enablement. On current `unified-windows`:
> - `AppleCentauriWifi.inx` (`0.2.12.1`) ships a native **WiFiCx** adapter
>   binding `AURORA\N1ALPHA` and `PCI\VEN_106B&DEV_1902`, with Windows WLAN
>   Settings integration, local EAPOL WPA2/WPA3, and hardware-verified N1
>   connectivity on `j813` and `j714s`.
> - `CentauriWifiScanTlv.cpp` now accepts `WDI_SCAN_TYPE_AUTO`,
>   `WDI_SCAN_TYPE_ACTIVE_ONLY` (including directed SSID lists up to
>   `CEN_SCAN_SSID_MAX`), and `WDI_SCAN_TYPE_PASSIVE_ONLY`, while still
>   refusing custom vendor IEs.
> - Band IDs are explicitly translated from ACI band numbers `0`/`1`/`2` to
>   `WDI_BAND_ID_2400` (2.4 GHz), `WDI_BAND_ID_5000` (5 GHz), and
>   `WDI_BAND_ID_6000` (6 GHz) in `WifiScanEncodeWindowsBss()`.

## Failure model, recorded before implementation

This slice implements a real asynchronous scan engine and the Windows scan
message boundary. It does not enable a native WiFiCx adapter or change the
production INF. Authentication, key installation, radio off/on and port reset
remain separate prerequisites for native Windows Wi-Fi.

The public protocol reference is
[`aurora-silicon/linux` commit efa93c24e38da07318b5eb79c8a7ac562125effc](https://github.com/aurora-silicon/linux/blob/efa93c24e38da07318b5eb79c8a7ac562125effc/drivers/net/wireless/apple/centauri/centauri_wifi.c),
specifically its three-chunk scan recipe. It uses command
65551 with the existing 14-byte request, command 65537 to stop, channel event
0x80000030 and completion event 0x80000005. The public Linux scan admission
allows an existing connection, and its data drain continues while scanning.
No new firmware command or guessed scan-mode field is introduced.

- A scan step must not sleep waiting for a command or event. Exactly one
  command owns the sequence at a time. A stale/wrong reply cannot advance it.
  A valid acknowledgement followed by an unrelated reply in the same drain
  must retain the valid acknowledgement. A failed terminal event must not
  be treated as successful completion.
- Reject a second scan and a concurrent connection command before publishing
  anything. Preserve the current connection and data queues during a scan;
  an actual firmware disconnect remains authoritative.
  An explicit disconnect request must first reject an active scan, before
  changing link state, clearing queues or overwriting its command ownership.
  The old blocking IOCTL holds the bus lock and prevents queue notifications
  from the timer. It must reject connected scans; only a future asynchronous
  owner that releases the lock and notifies queues outside it may use the
  engine while connected. Ring draining alone is not end-to-end traffic proof.
- Bound command acknowledgement, each scan chunk, total scan duration and
  cancellation drain. Failed stop or ambiguous completion must
  quarantine the session instead of declaring clean cancellation/reuse.
  A caller deadline followed by an acknowledged stop and terminal event may
  return a clean timeout, but must never return success. A poisoned session
  must reject a new scan before publishing any command.
- Cancellation during command acknowledgement must not overwrite that
  command. Wait for its acknowledgement before sending the known stop
  command. Completion requires both the stop acknowledgement and terminal
  scan event where a stop was published.
- Retain only complete, bounded beacon/probe frames from the current scan.
  Validate the 802.11 management header and every information-element span;
  reject oversized/truncated frames without fabricating SSIDs, security or
  capabilities. Own the retained bytes after the receive slot is reposted.
- Bound cache entries and memory. Keep the host monotonic clock for deadlines
  and KeQuerySystemTime separately for WDI HostTimeStamp,
  preserve the AP timestamp in the frame, distinguish beacon from probe,
  and identify cache exhaustion in the final result. Never treat a partial
  frame as complete.
- A Windows message must have the exact expected header and a bounded TLV
  body. Use the pinned WDK parser/generator rather than handwritten TLV
  structs. Reject unsupported directed/active-only/passive-only/custom-IE
  or dwell requests without transmitting a substitute scan. The supported
  initial subset is wildcard AUTO using the public recipe and a bounded
  caller deadline. No native capability is advertised for this subset.
- Preserve port/transaction identities, separate unsolicited BSS indications
  from task completion, and generate a terminal status matching the actual
  engine result. Never synthesize association/key/radio success.
- Cancellation of the legacy blocking IOCTL must drive the same engine stop
  path. D0 exit must not leave a scan able to publish after DMA teardown.
- A production replay must execute the real WDK ARM64 TLV library and the
  real ACI scan/receive path. It must cover successful connected scanning,
  slot reuse, malformed frames/messages, stale replies, command errors,
  cancellation phases, deadlines and recovery refusal after ambiguity.
  Preserve the exact messages, command/event transcript, hashes and result.

## Validation boundary

Offline replay proves the parser, command sequence, bounded ownership and
generated message contract. It is not Windows WLAN service, RF, regulatory,
throughput or hardware qualification. The normal CLI stays available and
the existing Ethernet binding remains unchanged.

## Implemented contract

`WifiScanBegin`, `WifiScanStep` and `WifiScanCancel` implement the existing
three-chunk firmware scan with one acknowledged command at a time. A chunk
has an eight-second budget; command acknowledgement and stop drain have a
1.5-second bound. The total caller budget is 1–30000 ms, followed by bounded
stop drain if needed. Missing acknowledgement, missing terminal event, a
failed event or conflicting terminal events poison the session. A fresh
platform lease is then required. A missing lease is an error even if no
previous transport error was recorded.

The owner serializes these functions and `WifiPoll` with `Bus.Lock`. It must
release the lock between steps, arrange polling and packet queue notifications
outside the lock, cancel and drain before teardown, and copy BSS records before
starting another scan. The existing blocking CLI adapter uses the same engine
and observes request cancellation, but refuses connected scans because its
lock lifetime cannot maintain packet queue notifications. It does not change
the association or disconnect commands.

The cache owns at most 64 complete frames, at most 1928 bytes per frame. It
records frame type, monotonic arrival time, Windows system time, RSSI, BSSID
and revision. It retains the latest frame for each BSSID rather than a history
of both frame types. Cache exhaustion is reported as an unsuccessful complete
result. An actual disconnect event still changes link state. Association
event status and arrival time are recorded, without synthesizing native
association or key-install indications.

`WifiScanBeginWindows` parses a bounded WDI message with the installed WDK
`WificxTLVGenParse.lib`. The admitted subset is one wildcard scan, wildcard
BSSID/SSID, AUTO mode, no explicit channel list or custom IEs, no caller dwell
override, and a bounded maximum scan time. Unsupported requests fail before
any ACI command. `WifiScanEncodeWindowsBss` emits a WDK-generated unsolicited
BSS indication with the complete retained frame and system-time timestamp;
the completion encoder preserves the task port and transaction ID and reports
the engine's actual result. Band IDs 0/1 are the current internal 2.4/5 GHz
identifiers; a future native capability declaration must use the same binding.

No WifiCx device registration, native INF, radio reset, auth/key handling,
Windows Settings connection flow, or bidirectional WLAN task dispatcher is
enabled by this change. Those remain required before exposing a native adapter.

## Repeatable evidence

Run from the repository root with the pinned WDK/SDK dependencies installed:

```sh
export AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace
python3 tests/e2e/centauri-scan/run.py --out build/scan-replay-new
python3 tools/driver build centauri-wireless --out build/scan-native-new
python3 tools/driver verify centauri-wireless --out build/scan-native-new
python3 tests/e2e/centauri-control.py --out build/scan-control-new
python3 tests/e2e/centauri-build.py --out build/scan-package-new
```

The replay compiles the production radio and TLV boundary against actual WDK
headers and executes the real ARM64 TLV library under QEMU TCG. Only the OS
time, pool allocator, DMA/MMIO transport and packet-queue endpoints are modeled.
It does not model success by replacing the parser, scan engine, ACI formatting,
frame parser or indication generator. The fixture maps normal RAM explicitly
because the installed WDK library uses unaligned accesses; its stack-cookie
push/pop helpers come from the installed `libcntpr.lib`. The fixture's fatal
exception hook, stack-probe shim and OS allocator are test-only.

`result.json` binds sources, tool/dependency inputs, commands, executable and
raw replay image. `console.log` contains assertions; separate binary artifacts
preserve generated requests, ACI commands/events, BSS indications and completion
messages. Failure-first replays caught overwritten acknowledgements, poisoned
session reuse, failed terminal events treated as success, and missing-lease
success. The independent control replay retains the existing 19 CLI checks;
the build replay verifies reproducible artifacts and 14 failure/tamper cases.
