# AppleCentauriWifi

N1 (J813, J815) Windows kernel driver: Alpha ACIPC, a WiFiCx extensible station over
the firmware's Ethernet-framed packet DMA, and NetAdapterCx packet queues.

Read [the source-port status and platform prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or attempting installation. The same build produces an ARM64
`CentauriWifiControl.exe` for administrator `status`, `scan` and `disconnect`.

Connecting belongs to Windows. The connect request sent to the firmware is
keyless (N1-NATIVE-DRIVER-SPEC.md section 3.2), so the firmware runs no
handshake; the association is reported to Windows as unauthorized and
Windows' own supplicant runs the WPA2 4-way handshake through an EAPOL-only
port gate (ethertype 0x888e, EAPOL transmitted on TR24). In this default mode no
control accepts network credentials ([the other mode](#wpa3-the-firmware-runs-the-handshake)
does). `WDI_SET_ADD_CIPHER_KEYS` is validated
and then installed: a 16-byte CCMP key becomes `AciSetMasterKey` (0x30000) to
the firmware, the pairwise key landing opens the port and sends
`AciHostAuthorization` (0x10) (a group key alone never opens it), and re-keys
use the same command. Key bytes live
only in two stack buffers and the command's DMA slot, each scrubbed with
`RtlSecureZeroMemory` when the command returns. Progress is
recorded in the device key as `AppleCentauriWifiConnectV2` and
`AppleCentauriWifiPortV1` (slot meanings in `AppleCentauriWifi.c`; slots 37-40
report the privacy probe, host authorization and key-install count). See
[KEY-INSTALL.md](KEY-INSTALL.md) for the exact bytes.

On J815 (T8142, Windows 11 ARM64 26100) WPA2-PSK networks join and carry
internet traffic at a link rate of 290-390 Mbit/s. Implemented but not tried on
hardware: open networks (a separate join case without keys), hidden networks
(directed probes with the SSID in the scan request), stopping a running scan
and WPA2-Enterprise.

The scan backend has nonblocking begin/step/cancel operations and retains
bounded raw beacon/probe frames for the real WDK scan TLV encoder. The
`scan` control remains synchronous and rejects scans while connected. See
[the scan contract and replay](../../docs/j813-wifi-async-scan.md).

## Throughput, security modes and tunables (0.2.2.0)

Behaviour taken from the Linux reference (`centauri_wifi.c`) and now on by
default: after every join the driver sends `0x20016` (firmware roam and
background scans off; without it the radio leaves the channel for seconds,
Linux measured 72% ping loss); RX completions with footer bit 24 are delivered
from the prefix offset at +2 instead of dropped; a malformed RX completion is
skipped and its buffer reposted instead of stalling CR207. New: a Windows
manual/background scan while the link carries at least 50 frames/s is answered
from the last scan (indicated as cached) instead of taking the radio off
channel; the firmware's link status (20) and station rates (`0xb0001`) are
read every 2 s and reported as the NetAdapterCx link speed and in a WDI
link-state indication; WPA2-Enterprise (RSNA 802.1X / CCMP) is advertised and
joined with the same keyless join (Windows runs EAP and the 4-way handshake);
HE/EHT and 160 MHz are advertised to WiFiCx, falling back to the HT/VHT tables
if WiFiCx refuses them.

Every change has a REG_DWORD under the device's `Device Parameters` key (the
key holding `WifiAddress`), read at device start; the values in effect are
written back as `AppleCentauriWifiTuneV1` = {CWU2, the 17 values below in
order, mask of values taken from the registry}.

| Value | Default | Meaning |
|---|---|---|
| `WifiRoamScanOff` | 1 | send `0x20016` after each join |
| `WifiBusyScanDeferMs` | 2000 | answer scans from the cache this long after a busy 500 ms window; 0 = always scan |
| `WifiRxExtendedPrefix` | 1 | deliver footer-bit-24 RX frames (0 = drop, the 0.2.1.1 behaviour) |
| `WifiRxBadSkip` | 1 | skip a malformed RX completion (0 = stop draining, the 0.2.1.1 behaviour) |
| `WifiDataPollUs` | 250 | data timer period while traffic is active (50-2000) |
| `WifiDataIdleUs` | 1000 | data timer period when idle (100-20000) |
| `WifiDataHoldMs` | 20 | how long the active period outlasts the last activity (1-1000) |
| `WifiDoorbellMinUs` | 0 | >0: at most one data doorbell per interval (Alpha plist `min_interval_usec` = 1000) |
| `WifiTxInflightMax` | 0 | >0: cap on TR25 frames posted and not completed (Linux uses 64) |
| `WifiLinkStatsMs` | 2000 | link status/rate query period; 0 = the static 866.7/144.4 Mbit/s estimate |
| `WifiEnterprise` | 1 | advertise and join RSNA (802.1X)/CCMP |
| `WifiEnterpriseFwAkm` | 3 | firmware AKM byte (connect +0x47) for 802.1X; not in any reference (PSK is 4, PSK-SHA256 6, SAE 8), try 4 or 5 if association is refused |
| `WifiPhyExtended` | 1 | advertise HE/EHT and 160 MHz to WiFiCx |
| `WifiFirmwareHandshake` | 0 | 1: the firmware runs the handshake (WPA3, see below); turns `WifiEnterprise` off |
| `WifiPowerSave` | 0 | 1: the firmware may doze while the link is idle (see below); 0 = the radio stays awake |
| `WifiAwdl` | 0 | 1: memory and rings for the firmware's second interface (see below); 2: also starts it, and turns `WifiPowerSave` off |
| `WifiRxLarge` | 0 | 1: 2047 receive buffers instead of 511, in 32 MiB of shared memory (see below) |

`AppleCentauriWifiPerfV1` (24 DWORDs, every 10 s while connected): CWP2; RX
delivered, dropped, bad, bad skipped, footer-24 delivered, footer-24 dropped;
TX submitted, completed, failed, in-flight-cap stops; doorbells rung,
deferred; `0x20016` status (~0 = not sent); link status and rate query
statuses, queries, failures (bit 31 = queries turned off); TX kbit/s, RX
kbit/s, width MHz | primary channel << 16 | band << 24, RSSI; scans answered
from the cache; WDI auth algorithm (7 = RSNA-PSK, 6 = RSNA).

## Interrupts and polling

The driver finds its work by looking at the rings. Without an interrupt it does
that from two timers, a poll every millisecond and the data timer above, about
2,000 times a second even when nothing happens. If the bus has an interrupt for
the Wi-Fi function
([when it has one](../AppleCentauriCommon/BUS.md#wi-fi-interrupts-failure-model-written-before-the-change)),
the interrupt says when to look, the data timer runs only for a deferred
doorbell, and the poll drops to ten safety passes a second. While something
needs the poll step by step (a scan, a connect, the 4-way handshake, a rest in
a ring) it runs every millisecond as before.

Nothing has to be configured, and a line that does not work costs no packets:
the slow poll starts only after the first real interrupt, and three safety
passes that find work nobody announced, with no interrupt in between, put the
driver back to polling until the next start.

`AppleCentauriWifiInterruptV1` (7 DWORDs, written with the record above): CWI1;
the bus has the interrupt | live << 8 | given up << 16; interrupts; poll passes;
data timer passes; safety passes that found unannounced work, in all and since
the last interrupt. The counts run from the time the device was added.

The rig in `tests/e2e/centauri-native` runs its whole suite with and without
the interrupt, and section L of its `FAILURE-MODES.md` covers lost, late and
missing ones. **Not run on hardware yet.**

Not available through this driver: 6 GHz; GCMP/Suite-B; MLO; fast roaming
(Windows roams by disconnect and connect); networks with a TKIP group key. By
default also WPA3-SAE, networks that require PMF and networks that offer only
PSK-SHA256: an IGTK that Windows hands over is accepted and ignored, and such
networks are refused. They need the mode below.

## Firmware power save

Command 7 lets the firmware doze between beacons (0) or keeps the radio awake
(3). By default the driver sends 3, because dozing delays replies and slows bulk
transfers. With `WifiPowerSave` = 1 it changes between the two: awake for 400 ms
after each exchange, and for 2 s after a burst, again and again while the
traffic keeps up; dozing otherwise, also without a link. **Off by default**: its
effect on power is not measured.

`CentauriWifiPowerSave.c` makes the choice. It is portable C without locks, timers
or commands of its own. The driver reports the frames of the open port to it, and
the next pass of the poll wakes the radio or ends a hold. No command is sent
during a scan, a join or a handshake. A command that the firmware refuses is tried
three times on a link, one that it does not answer once; neither ends the session.
Before a sleep that keeps the firmware running, a hold is ended.

`AppleCentauriWifiPowerSaveV1` (9 DWORDs, written with the records above when the
value is 1): CWE1; the mode the firmware has (0 dozing, 3 awake, 255 not known) |
given up on this link << 8; status of the last command; commands; failures;
exchanges and bursts that woke the radio; ms it was kept awake, of ms since the
radio started.

`tests/run-host-tests.sh` checks the rules and their limits, then compares random
traffic, link changes and slow or failing commands with a second implementation,
ms by ms. Section M of the rig's `FAILURE-MODES.md` covers the driver around it.

## Receive buffers

The firmware puts each received frame in a buffer the driver gave it. With none left it
drops what it hears. By default there are 511 of them, all that fits in the 16 MiB of
shared memory next to the firmware's own part: room for about 6 ms at 1 Gbit/s. With
`WifiRxLarge` = 1 the driver asks the bus for 32 MiB and gives the firmware 2047 (the
Linux driver does the same). If the bus cannot give 32 MiB, the driver starts with 511.

`AppleCentauriWifiRxFillV1` (6 DWORDs, every 10 s while connected) tells whether that
matters: CWB1; buffers; window in MiB; the most that waited for the driver at once;
looks with half or more of them waiting; looks with all of them waiting. The counts are
since the start of the radio.

**Off by default and not run on hardware yet.**

## The firmware's second interface

The firmware can run a second interface, AWDL, next to the station. The driver can
start it and keep it running, as a master without peers; it does not exchange data
over it yet, and Windows does not see it. The station ignores the second interface's
events, management frames and data frames.

With `WifiAwdl` = 1 the driver prepares what the interface needs. It asks the bus for 32 MiB of
shared memory instead of 16, moves the receive buffers to the second half and has
2047 of them instead of 511 (both interfaces share them). Then it asks the
firmware for the interface's start values (command 8). If the answer names a
number of peers, the driver opens three more completion rings: 18 (receive), 78
(transmit) and 79 (other events). Entries on them are taken and counted, and the
buffers go back. A bad index on one of these rings is counted and the ring left
alone; it does not disturb Wi-Fi.

**Off by default and not run on hardware yet.** Without the value the firmware
sees the same memory, rings and buffers as before. If the bus cannot give 32 MiB,
the driver starts as it does without the value. Each of the three rings adds
100 ms to the start; a firmware that does not answer the question adds 1.5 s and
gets no rings.

With `WifiAwdl` = 2 the driver also starts the interface. **Nearby devices can see
it on the air.** Its address is random and local, a new one at each start of the
device. The driver sends the address (command 1) and the start values (2), opens
transmit ring 31, and sends the channel sequence, a constant and the templates of
the frames that the firmware sends by itself (12). Every 3.15 s it sends the
election, periods, templates and constant again. `CentauriAwdl.c` builds the bytes;
it is portable C without locks or commands of its own.

- **Channels:** the interface has 16 time slots. A station in the 2.4 GHz band gives
  them its channel. One on the lower channel of a 5 GHz pair gives them that channel,
  except one slot on channel 6. Otherwise they are on 6 and 149, with four left free.
- **The station comes first:** while the interface runs a scan does not complete and
  misses channels 1 and 11, and a join on a 2.4 GHz channel outside the sequence is
  refused. So the driver stops it before a scan and before a join on 2.4 GHz, and
  starts it again afterwards. During a join on 5 GHz and a handshake nothing is sent.
  A command that the firmware refuses is counted and does no harm. After one that it
  does not answer, or a refused address or start, the interface is stopped and left
  alone until the next start of the device.
- **Sleep:** the interface is stopped before a sleep that keeps the firmware running
  and before the bus goes quiet, and started again afterwards.
- **A firmware fault** after the driver began to start the interface sets `WifiAwdl`
  to 1, so the restart comes up without it. Set it to 2 again to go on.
- **Known limit:** the sequence does not follow a channel switch by the access point
  until the next join.

`AppleCentauriWifiAwdlV1` (29 DWORDs, written at the start and with the records
above when the value is not 0; with 2 also without a link, at the first start of the
interface, every 10 s while it runs and when it is given up): CWA2; window in MiB |
rings open << 8; receive buffers; entries of ring 18; malformed ones of it; entries
of ring 78; of ring 79; looks at one of these rings that found an index outside it;
peers the firmware can have | its answer (0 not asked, 1 answered, 2 refused, 3 none)
<< 8; the interface (0 off, 1 runs, 2 given up) | its master channel << 8 | its
starts << 16; rounds of the refresh; commands refused; status of the last command
that failed; events of the interface: synchronization, the state in the last of
them, election, peers, all others; management frames it received; how many of these
this Mac sent itself; how many others sent (the rest could not be read); the first
four frames that are not from others; the first four that are. Such a frame is noted
as size | kind << 16 (0 synchronization, 3 master indication) | flags << 24: 1
readable, 2 from the interface's own address, 4 from the station's, 8 not where its
header says. The kind of an unreadable one is the first byte behind its header, 0xff
if there is none. No address is recorded.

Rounds without refusals only show that the firmware takes the commands. When the
interface works, the synchronization events go up all the time, also without a peer,
and the frames of others when another device nearby uses AWDL. The first run on the
chip (2026-12-28) received about 11 management frames a second with no such device
known, so the firmware probably hands up this Mac's own frames as well: that is why
the two are counted apart, and why code that reads these frames has to drop its own
address first. Whether this Mac's own frames go out only another device can tell.

Section N of the rig's `FAILURE-MODES.md` covers all of this.

## WPA3: the firmware runs the handshake

Off by default, and **not tried on hardware yet**. WiFiCx supports SAE only with
the handshake in Windows, where the driver relays authentication frames; the
firmware protocol for that is not known. The firmware can run SAE itself, as it
does under Linux, but needs the network's password, which Windows never gives a
driver. With `WifiFirmwareHandshake` = 1:

1. The firmware keeps the EAPOL frames and runs SAE (WPA3), PSK-SHA256 or
   WPA2-PSK, whichever is the strongest the network offers, and protects
   management frames where the network can.
2. When Windows connects, the driver asks the `CentauriWifiHelper` service for
   the password of that one network. The service runs as LocalSystem, reads the
   saved profile of that network only and answers through two controls that do
   not exist in the default mode. The password is never logged or recorded, and
   both sides wipe it when the join is over.
3. Networks that Windows could not join as they are (WPA3 only, PMF required,
   PSK-SHA256 only) are shown to it as WPA2-Personal, and a completed join is
   reported with the port already authorized. Whether Windows accepts that on
   real hardware is the open question.

To try it, copy `CentauriWifiHelper.exe` to a folder that only administrators
can write to, then as administrator:

```
sc.exe create CentauriWifiHelper binPath= "C:\Program Files\AuroraSilicon\CentauriWifiHelper.exe" start= auto depend= Wlansvc
sc.exe start CentauriWifiHelper
```

set the value in the device's `Device Parameters` key and restart the device.
Value 0 (or no value) and another restart bring the default back; the service
then sleeps.

Limits:

- Windows' settings show a WPA3 network as WPA2. A wrong password looks like any
  other failed connection.
- WPA2-Enterprise does not work in this mode: Windows gets no EAPOL frames.
- The service sees profiles for all users, not those that belong to one user.
  Windows may save a new network's profile only after the first connection; the
  service looks for it for 3 s. If the first connection fails, add the profile
  first (`netsh wlan add profile`).
- A profile that holds the 256-bit key instead of a password cannot be used for
  SAE.
- Once an access point has been heard that offers only SAE, a WPA2 one of the
  same name is refused until the driver starts again. Otherwise a copy of the
  network could collect a handshake to guess the password from. The driver
  remembers the first 64 such names it hears, and apart from them the last 16
  it joined. If invented names filled the 64 first, a WPA3-only network that was
  not joined yet is protected only while it is among the last 64 access points
  heard.

`AppleCentauriWifiCredentialV1` (10 DWORDs, after each such join): CWK1;
questions asked; taken by the service; answers accepted; answers refused;
timeouts; status of the last question; Win32 error of the last answer; firmware
key management of the last join (8 SAE, 6 PSK-SHA256, 4 PSK); ports opened.
Counts and codes only.

## Restarting the driver

The radio firmware starts once per firmware load. When this driver is
restarted or updated, or the device is disabled and enabled, it finds the
firmware already started and asks `AppleCentauriBus` to reload the chip. Both
radios drop for a few seconds; on J815 Wi-Fi was back online 11.5 s after a
restart. The bus reloads the chip once per start and at most three times per
hour. Reloading after a firmware fault is not proven: on J815 an injected fault
hung the machine (see [bus ownership](../AppleCentauriCommon/BUS.md)).
