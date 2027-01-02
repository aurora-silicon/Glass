# N1 WinPE startup helper

`ControlStartup.exe` performs the existing cold ROM/port-reset/runtime/expose
sequence once, checks the versioned control status after each transition, then
waits for a configured Wi-Fi radio and the standard Bluetooth local-radio query.
It does not scan, associate, store credentials, install packages or reset a
previously initialized radio. All mutating controls are issued once. Read-only
readiness polling is bounded at 30 seconds per transition; the driver's own
synchronous firmware-call deadlines still apply.

Build on Linux using the same ARM64 SDK/WDK headers as the drivers:

```sh
WDK_ROOT=/path/to/wdk/c SDK_ROOT=/path/to/sdk/c OUT_DIR=/path/to/out \
 tools/internal/n1/build-startup-linux.sh
```

`startup-winpe.cmd` (staged into WinPE as `X:\n1\startup.cmd`) is the RAM-only
integration entry point. It expects the qualified Control/Wifi/Bluetooth driver
packages, catalog installation scripts, standard Bluetooth inbox dependency and
LE Enumerator (`install-bthle.cmd`), diagnostic helpers and private signing
tools staged under `X:\mtp`, and this executable at `X:\n1\ControlStartup.exe`.
Those private/test artifacts are not redistributed by this source directory.
The command acquires `X:\n1\startup-attempt` before touching packages. A failed
attempt deliberately keeps that marker; recovery requires a new RAM boot.
Success/failure markers and stage output stay under `X:\n1`.

Launch it after the serial bootstrap and **before** `wpeinit` and the synchronous
USB network initialization in `startnet.cmd`. On the service-enabled image,
`wpeinit` can wait while radio startup needs to proceed independently:

```bat
start "" /b cmd.exe /c "X:\n1\startup.cmd > X:\n1\startup.log 2>&1"
wpeinit
```

The earlier pre-network ordering passed two cold boots on J714s. Both reached a ready Wi-Fi
radio, successful scan and standard Bluetooth local-radio discovery without
serial driver uploads or firmware initialization commands. The first also passed
private manual WPA2 association, DHCP, source-bound pings and DNS-based HTTP.
Both captures had zero bugcheck parameters. `startup-qualification.json` records
the results and original receipt hashes; `STARTUP-FAILURES.md` explains the
initial boot-order failure. This helper does not complete native Windows WLAN/WiFiCx,
automatic reconnect, suspend/resume or Bluetooth pairing/profile support.

Build `WifiDisconnect` (`WifiDisconnect.c`) for one administrative disconnect
request; it never retries or restarts the driver. Note that `build-startup-linux.sh`
still lists `WifiInspect` and `WifiScan` targets pointing at
`drivers/AppleCentauriWifi/CentauriWifiInspect.c`, which is **not present in
this repository**, so those two targets cannot currently be built from this
tree. The v14 Wi-Fi driver supports explicit disconnect/rescan/reconnect in the
same firmware session; see the
[driver qualification](../../../drivers/AppleCentauriWifi/README.md).
When staging a generic build INF, preserve the target-specific `WifiAddress`
and `WifiCountry` provisioning from the qualified package. A missing address
causes AddDevice phase 5 to refuse the device before transport initialization.

## Bluetooth scan diagnostics

Pass `BluetoothClassicScan` as the build script's argument to build the scanner.
It requests a new Classic inquiry through `BluetoothFindFirstDevice`, reports
results and errors, and never pairs or connects. It loads the matching system
`BluetoothApis.dll` provider (whose exports were inspected in the donor image),
with the documented `bthprops.cpl` entry point as fallback. These user-mode
components are absent from the original WinPE baseline and must be staged from
the matching Windows image; they are not redistributed here. An empty result is
not proof that over-the-air discovery works.

[Microsoft's API documentation](https://learn.microsoft.com/en-us/windows/win32/api/bluetoothapis/nf-bluetoothapis-bluetoothfindfirstdevice)
distinguishes this Classic enumeration API from the WinRT APIs required for BLE.
Build `BluetoothLeScan` for a ten-second passive advertisement observation using
the standard WinRT watcher. It prints the failing operation/HRESULT, watcher
state, report count, addresses, RSSI and available local names. It never pairs
or connects. A separate deadline thread terminates only this probe process after
45 seconds if an API call blocks; this is not a controller reset or recovery.
Build `BluetoothDiagnosticInspect` for the administrator-only,
read-only N1 transport counters; compare those before and after each scanner.
Build `BluetoothRuntimeLoad` (`BluetoothRuntimeLoad.c`) for an isolated,
read-only WinPE loader and WinRT activation probe: under a 15-second
self-termination guard it checks `deviceassociation.dll`,
`Microsoft.Bluetooth.Service.dll` (verifying ordinal 100 without invoking any
service entry point), 8 Bluetooth/Foundation WinRT activation factories, and
`WinTypes.dll` `RoGetMetaDataFile`.
For `BluetoothLeScan`, set `BLE_EXTENDED=1` when running
`build-startup-linux.sh` to compile with `/DBLUETOOTH_SCAN_EXTENDED=1` (enabling
the watcher's extended-advertisement option), or set `BLE_WAIT_TRACE=1` to build
an opt-in probe that captures its own waiting thread's
control context after 15 seconds. It resumes that thread before printing or
reading a bounded frame-pointer chain within its own stack. This is a
non-atomic diagnostic snapshot, not a guaranteed stack unwind. The normal probe
does not suspend threads or collect module/stack information.

Build `BluetoothTrace` for an opt-in ETW capture around the BLE probe. It enables
the matching donor's GAP/WinRT TraceLogging providers and warning-level WPP
providers, runs the scanner with a 55-second child deadline, then stops its own
session and decodes the bounded RAM trace. It refuses an existing session of the
same name. Output details are limited to 2,048 events; the final count includes
all events. WPP events without decoding metadata include a raw prefix. Keep
these private because trace properties may contain peer identifiers. Capture
overhead is unmeasured; this tool is never enabled by the startup helper or the
production transport.
Use `--read-existing` to decode its existing RAM trace without enabling providers
or running another scan.

The first hardware scan candidate (v29, 2026-10-07) completed automatic startup
and exposed one standard local Bluetooth radio with no transport fault. Classic
discovery returned 1753 and BLE returned `0x80040154`; neither sent any HCI scan
command. The WinPE image lacked `bthserv` entirely. The matching Windows donor
registers the internal `Microsoft.Bluetooth.Core.Interface.GapAdvertisementWatcher`
under that service, so DLLs and the public watcher activation class alone are
insufficient. A separate image restores the service, its broker and matching
COM proxy registrations without replacing existing services or security policy.
On v30, `wpeinit` remained running before the batch reached N1. Invoking the
unchanged one-attempt startup script independently completed initialization;
`bthserv` reached RUNNING with zero service error. The standard Classic inquiry
returned one real nearby device in 5,453 ms, ending with `ERROR_NO_MORE_ITEMS`.
The original BLE probe then blocked without returning, so the following driver
counter query never ran. No bugcheck was captured. This establishes that Classic
discovery reached a real peer; it does not qualify BLE, repeated discovery,
pairing, or the service-enabled image's automatic boot path.

`WinpeRuntimeInspect` uses read-only SCM and process-snapshot APIs to report
service states/errors and process names, IDs and thread counts. It was used on
v30 to distinguish the waiting `wpeinit` process from the initially unstarted
Bluetooth service. It does not collect command lines, start services or stop
processes. The cause of the `wpeinit` wait remains unknown.

On v31, launching N1 before `wpeinit` completed automatic radio startup. Two
Classic inquiries each found one peer; the transport recorded two inquiry
commands and two successful replies, with no fault or FIFO backpressure. The
second inquiry followed a timed-out BLE probe, so the timeout did not prevent
continued Classic discovery. BLE reached `Start()` but sent no LE scan command.
The opt-in frame snapshot places the wait in COM/RPC while obtaining
`IGapRssiFilterConfigurationStatics`. `bthserv.dll` references a separate
`Microsoft.Bluetooth.Service.dll`; that module and its direct
`deviceassociation.dll` dependency were absent from the tested image. A new
candidate adds those matching donor components. It remains untested, and BLE
discovery/pairing remain unqualified.

On v32 that module loaded inside `bthserv`, and an isolated loader probe resolved
its ordinal-100 export without calling it. BLE still blocked. PnP exposed the
missing `BTH\MS_BTHLE` inbox driver (Code 28); installing the matching LE
Enumerator package in RAM reached Started. Neither that install nor a clean
user-mode `bthserv` stop/start cleared the BLE wait. The controller received no
LE scan commands, the transport stayed ready without a fault, and bugcheck
parameters remained zero. A subsequent donor comparison found eight additional
classes registered to the same service absent from our core-only activation set.
The v33 candidate restored all 17 donor service classes and preinstalled the
LE Enumerator. Automatic startup passed, and the BLE watcher started and stopped
successfully. The controller accepted legacy scan parameters and enable/disable
commands; enabling the watcher's extended-advertisement option still selected
legacy HCI scanning. Classic discovery continued to find a nearby peer.

On v34, an isolated transport diagnostic captured 229 legacy LE advertising
events, including a valid-length report with a 19-byte payload. The application
recorded zero callback entries, rather than a failure while reading callback
properties. Transport fault/backpressure counters and bugcheck parameters stayed
zero. The diagnostic event snapshots have unmeasured overhead and remain outside
the production driver. The v35 image restores the production driver and adds
matching WinRT metadata/resolver files absent from WinPE; whether these affect
callback delivery is still a hypothesis awaiting hardware evidence.

On v35, metadata alone did not restore callbacks. Correcting the loader probe
to use `WinTypes.dll`, and supplying `rometadata.dll`'s forwarded-export target
`romd_arm64.dll`, made metadata lookup succeed; BLE still returned zero callbacks
after restarting `bthserv`. A bounded ETW capture instead found repeated
`REGDB_E_CLASSNOTREG` failures while constructing advertisement event arguments.
The failing section-vector unmarshal needs `GapAdvertisementSectionProxy`,
CLSID `{7EB885F2-6277-4257-932E-4C4C65C1240A}`. The donor registers this under
`InProcHandler32`; the earlier packaging filter only selected `InprocServer32`.
Restoring that single donor registration in RAM produced 108 and then 123 BLE
callbacks, with zero callback errors. Classic discovery afterward found one
peer, and transport fault/backpressure counters and bugcheck parameters were
zero. That run qualified the live registration fix only.

`complete-bluetooth-com.py` creates a new WinPE SOFTWARE hive using matching
donor COM classes from both handler types and their interface registrations.
It refuses conflicting existing registrations, preserves both inputs and
verifies copied trees after committing the output. On the v21 baseline it
preserved 546 registrations and added only the missing section proxy. The v24
cold candidate uses that hive and the callback-counting scanner, without the
experimental WinMetadata/resolver additions.

On v36 that minimal image delivered 132 BLE callbacks without metadata additions.
Automatic startup separately stopped when the redundant `pnputil /restart-device`
returned 3010. Read-only inspection showed the control PCI device already Started,
owner binding count 1, phase 3, and no ROM/runtime/reset/expose attempt. Invoking
the firmware helper for the first time from that verified cold state succeeded;
this was not a retry of a firmware command. The next startup revision removes
the redundant restart and waits up to 30 seconds for the read-only cold-owner
contract before issuing its unchanged one-shot firmware sequence.

The v37 and v38 cold boots both completed automatic startup without frontend
uploads or manual firmware commands. BLE delivered 107/116 callbacks on v37
and 129 on v38, with zero callback errors; Classic discovery found a peer on
both. The final transport samples were ready, with no fault or FIFO backpressure.
These are discovery/startup results, not pairing, profile, throughput or
power-transition qualification.

The N1 transport now applies M2's extended-advertising PHY field correction and
Linux N1's legacy scan-response flag correction to the host-owned event copy.
Host parser boundary checks passed under ASan/UBSan. The passing BLE hardware
scans used legacy reports, so the extended-report corrections remain unexercised
on hardware.
Linux N1 also resets its firmware duplicate filter before a filtered scan;
that separate repeated-discovery behavior is not yet ported to this transport.
