# J813 Wi-Fi control integration

> [!NOTE]
> **Historical bring-up record — largely superseded on `unified-windows`:**
> - **Control ABI 2:** The `connect` and key-staging controls, passphrase
>   prompt, `connect --stdin` credential pipe, and `BCrypt` dependency described
>   below were removed. `CentauriWifiControl.exe` now offers `status`, `scan`,
>   and `disconnect` only; connecting belongs to Windows WLAN Settings.
> - **Shipped native WiFiCx stack:** The "outstanding hardware work" in the
>   second half of this note is superseded. `AppleCentauriBus` /
>   `AppleCentauriWifi` / `AppleCentauriBluetooth` now ship native WiFiCx with
>   IRQ-driven RX (`#419`), 6 GHz + local EAPOL (`#330`), live-ADT multi-SoC
>   admission (`T8142`/`T6050`/`T6051`/`T8152`), per-board staged FTABs under
>   `aurora-firmware\apple\centauri\<board>-ftab.bin`, zero-touch live-ADT MAC
>   (`#421`) and dual-boot-safe LAA BD_ADDR (`#468`), S4 resume (`#380`), and
>   automated test/Partner Center catalog workflows (`tools/driver sign`,
>   `build-partner-center-cab.py`).
>
> See [`drivers/AppleCentauriWifi/README.md`](../drivers/AppleCentauriWifi/README.md)
> and [`docs/driver-unification.md`](driver-unification.md) for current
> status; what follows is preserved as the record of the initial protocol work.

## Public reference and scope

J813 uses Apple N1, called Centauri/Proxima by its machine interfaces. This is
not a MediaTek MT79xx port. The public Linux reference is
[`linux` commit efa93c24e38da07318b5eb79c8a7ac562125effc](https://github.com/aurora-silicon/linux/tree/efa93c24e38da07318b5eb79c8a7ac562125effc/drivers/net/wireless/apple/centauri),
whose availability was verified through GitHub before this work. The previous
Windows protocol reference 78828af3d92757f15a2fae3eeac3ed1e31d17970 is also
public in that repository. No Apple firmware or proprietary source is added.

The existing Windows Alpha driver implements the Linux-derived command/data
rings, scans and WPA2-PSK/CCMP association. This change completes its explicit
administrator control application and real ARM64 build. It does not claim
WifiCx or Windows WLAN Settings integration, or hardware qualification.

## Failure model (before implementation)

- An unbuilt console source is not a usable association path. Build a real
  ARM64 console PE, inspect imports/entry point, and include it in the same
  immutable build receipt and reproducibility checks as the drivers.
- Do not link a user application to kernel imports or borrow a kernel CRT.
  Use Windows user-mode APIs and the SDK's user-mode import/security libraries.
- Invalid action/selection, failed opens, short IOCTL results, invalid ABI,
  malformed BSS lengths/counts, and cryptographic failures must exit nonzero.
  No connect IOCTL may follow those failures.
- A passphrase must not enter argv, environment, saved profiles, logs or a
  status reply. Require an interactive console, disable echo, restore mode on
  every normal/error path and control signal, clear passphrase/PMK copies.
- Bind association to the exact selected scan BSSID/SSID; never invent MAC,
  country, firmware, regulatory policy, or a successful connection status.
- A successful association is not proof of DHCP or network traffic. State
  that distinction and keep the normal NetAdapterCx IP-stack path in use.
- Artifact/host-source/library tampering and missing build dependencies must
  fail verification; a failed compile must not retain a success receipt.
- The hardware gate remains real exclusive N1 handoff, Control firmware boot,
  DART ownership, radio PDO acquisition, and authenticated firmware inputs.
  Do not relax any of those checks merely to expose an adapter.

Validation will execute the actual control source against a bounded Windows
API transport fixture, plus the real SDK compile/link/receipt pipeline. The
fixture is not a radio emulator or a claim that physical association works.
Hardware acceptance still requires scan, join, DHCP and bidirectional traffic
with retained firmware/driver/image identities.

## Build and control path

Set `AURORA_ASAHI_WORKSPACE` to the existing workspace containing the pinned
WDK/SDK packages, or set `WDK_ROOT` and `SDK_ROOT` explicitly. Then:

```sh
python3 tools/driver build centauri-wireless --out build/centauri-candidate
python3 tools/driver verify centauri-wireless --out build/centauri-candidate
python3 tests/e2e/centauri-control.py --out build/centauri-control-e2e
python3 tests/e2e/centauri-build.py --out build/centauri-build-e2e
```

The build produces three drivers and INFs, the platform library, and
`AppleCentauriWifi/CentauriWifiControl.exe`. Receipt schema 4 hashes all of
them, their source, the actual included headers and the compiler/linker/import
libraries. A utility compile or verification failure fails the entire build.
The console PE imports only Kernel32, Shell32 and BCrypt. Its explicit entry
initializes the SDK security cookie before calling protected application
code; the two compiler-emitted memory routines are local byte-copy/fill code.
No kernel CRT, VCRuntime redistributable or firmware is bundled.

On a separately qualified/provisioned Windows installation, run from an
administrator console:

```bat
CentauriWifiControl.exe status
CentauriWifiControl.exe scan
CentauriWifiControl.exe connect
```

`connect` performs a fresh scan, asks for one result number, and obtains an
8–63 byte printable ASCII WPA2 passphrase with echo disabled. It derives the
PMK using BCrypt PBKDF2-HMAC-SHA1/4096 with the exact SSID bytes and submits
the selected BSSID/SSID through the existing buffered IOCTL. There is no
stored network profile. The kernel reports success only after its existing
ConnectComplete check. An accepted command is not DHCP or traffic proof.

`status` reports link/driver state and TX/RX counters. `disconnect` uses the
existing deauthentication path. The current radio driver deliberately permits
one association per fresh platform epoch: reconnect/suspend/resume are not
newly enabled by the utility. Do not restart a quarantined driver to guess
that DMA ownership has been cleared.

## Exact runtime admission and outstanding hardware work

The normal working display/input boot uses `n1=disabled` and Mu's
`internal-storage-windows` profile. That combination cannot expose this bus.
The next Wi-Fi hardware candidate needs **both** Aura `n1=j813-v1` and a
hash-bound Mu `internal-storage-windows-n1` image, retaining the fixed MTP
reservation. Merely changing the Windows INF cannot grant ownership.

1. Aura must complete its cold N1 preparation, publish the 128-byte `NW1H`
   record, and leave a trained link, Control BAR0 at bus `0x80000000`, ROM
   stage 0, endpoint bus mastering off, SID0 disabled and TTBR0 clear. Failed
   or partial preparation requires a fresh reset; no record means no handoff.
2. Mu's N1-enabled profile validates the record and current state using the
   guarded `N1RD32` service before admitting `ACPI\AURA8130`. It must publish
   exactly the six exclusive ranges in [BUS.md](../drivers/AppleCentauriCommon/BUS.md)
   and no competing generic PCI root/MCFG. The base profile intentionally
   withholds this device. This check is independent of successful MTP/input.
3. `AppleCentauriBus::BusPrepare` refuses wrong/translated/duplicate resources,
   then reads `\SystemRoot\System32\drivers\AppleN1-25G76.ftab` and the bus
   device key's 32-byte REG_BINARY `FirmwareSha256`. Supply an authorized,
   device-compatible image and its independently verified digest; none is
   shipped by this repository. The digest is checked before PCI/DART boot.
4. `cen_core_boot` owns DART, ROM descriptor/firmware, the PCIe bridge cycle,
   secondary FTAB and `mswc/mswb/msww`, then CCHI hello and both radios'
   exec=2/IPC=0 states. Only success creates `AURORA\N1ALPHA`/`N1BETA` PDOs.
   A Windows PnP start does not substitute for the missing electrical/DMA
   qualification of this sequence.
5. Before Alpha starts, its actual device key needs REG_BINARY `WifiAddress`
   (the device's 6-byte unicast MAC) and `WifiCountry` (two correct uppercase
   ASCII country bytes). These are required inputs, not defaults. The driver
   acquires its PDO-bound platform lease and DART-backed context/window,
   opens Alpha command/data rings, configures that identity/country, then
   publishes readiness. A generic PCI N1 driver cannot supply this lease.
6. The resulting NetAdapterCx adapter accepts normal Windows IP traffic after
   the control utility's successful join. Capture `ipconfig /all`, the chosen
   interface's route/address, DHCP outcome and bidirectional traffic through
   that interface with changing driver counters. Do not infer network success
   from an unrelated connected Ethernet or Wi-Fi interface.

The package remains unsigned. Its `.cat` files are not generated here, and
catalog generation/signing plus the target's driver-signing policy must be
handled by the existing authorized Windows deployment workflow. Thus these
are build-ready artifacts, not a claimed installable production package.
No disk, registry, service or device is modified by these build/test commands.

After the first admitted hardware attempt, fix observed Control/DART/PCIe
or Windows PnP failures before adding recovery. Subsequent substantial work
is a real WifiCx/WDI surface (scan/connect/key/link indications through the
Windows WLAN stack) and proven reconnect/power epochs. Those must reuse the
actual radio protocols, not publish successful no-op OIDs.
