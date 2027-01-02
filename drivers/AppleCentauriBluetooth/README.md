# AppleCentauriBluetooth

Apple N1 (`centauri` / `t2026`) Windows 11 ARM64 Bluetooth transport driver
(`DriverVer = 0.2.5.1`, HWIDs `AURORA\N1BETA`, `PCI\VEN_106B&DEV_1903`, and
`PCI\VEN_106B&DEV_1181`): Beta ACIPC (15 native rings), native controller
startup and in-place HCI Reset, `AURORAN1\HCI` / `MS_BTHX_BTHMINI` BTHX
command/event + Classic/LE ACL transport, and SCO/eSCO voice bypass. Supports
M5 MacBook Air (`j813`/`j815`, `T8142`), M5 Pro/Max (`j714s`+,
`T6050`/`T6051`), and M6 MacBook Pro (`j804`, `T8152`, host-verified awaiting
physical HW sign-off).

Read [the Windows stack overview and prerequisites](../AppleCentauriCommon/WINDOWS.md)
before building or installing.

## Dual-boot-safe BD_ADDR provisioning (PR `#468`)

No manual registry provisioning is required:

- When `BluetoothAddress` is absent under the device's `Device Parameters` key,
  `AppleWifiWinResolveDeviceMac(..., IsBluetooth = TRUE)`
  ([`../AppleWifiCommon/WifiMacAdt.h`](../AppleWifiCommon/WifiMacAdt.h)) reads
  the factory Bluetooth address from the live Aura EL2 ADT
  (`/arm-io*/bluetooth*`, `pci-bridge*/{bluetooth*,centauri-beta}`, or
  `/chosen/mac-address-bluetooth0`) and applies `AppleWifiBtDeriveWindowsAddr()`:
  - For factory IEEE-assigned OUIs (bit `0x02` clear), sets the locally
    administered (LAA) bit (`Mac[0] |= 0x02`).
  - If an ADT entry already carries the LAA bit, flips `Mac[5] ^= 0x01`.
  This keeps Windows' controller BD_ADDR deterministic, unicast, and distinct
  from macOS so dual-booting does not clobber multi-host peripheral link keys
  (for example AirPods / iCloud-synced devices).
- An explicit 6-byte `REG_BINARY` `BluetoothAddress` override (display/network
  byte order) is used verbatim so users who manually sync macOS link keys can
  specify the factory address. If neither override nor live ADT yields a valid
  address, `BtPrepare` fails closed.

## Hardware and host verification status

- **`j813`/`j815` (`T8142`, Windows 11 ARM64 26100):** Radio startup, LE
  scanning, classic inquiry, LE mouse pairing, AirPods Classic Secure
  Connections + A2DP audio, adaptive idle polling (measured on J815 at
  17.6–17.7 looks/s idle with 19.4 ring-12 log entries/s and 1.8 scan reports/s,
  plus 8/8 radio restarts), and S0ix/S4 power management are verified on
  hardware. Turning the radio off and on in Windows Settings runs in-place
  `BtResetController()` (re-enabling `HostAwake`, Simple Pairing + Secure
  Connections `0x0c56`/`0x0c7a`, and voice routing `0xfe10`); that UI toggle
  path still needs dedicated hardware verification.
- **`j714s` (`T6050`):** Active bring-up (`#330`, canonical `ACPI\AURA8130` →
  `AURORA\N1BETA`).
- **`j804` (`T8152`):** Unified bring-up, host-verified awaiting physical
  hardware sign-off.
- `UnsupportedFrames` in `IOCTL_CEN_BT_DIAGNOSTIC` (`0xA20`, `\DosDevices\AppleCentauriBluetooth`)
  counts firmware debug messages on ring 12 and is not an error.

## Adaptive ring polling

Beta raises no PCIe interrupt for its rings (matching Linux `btcentauri`), so
`AppleCentauriBluetooth` polls them using `CenBtPollDelay()`
(`CentauriBluetoothHci.c`):

- **1 ms** (`FastTimer`, high-resolution) for 100 ms after any stack/controller
  packet (excluding scan reports and ring-12 firmware logs),
- **8 ms** while a Classic/LE or SCO link is active,
- **5 ms** when more than 4 scan reports arrive in one look, **20 ms** during
  lighter scanning, and **50 ms** when idle or with the display off (`BtSlowPoll`,
  rounded to Windows' clock tick).

While a voice (SCO/eSCO) link is active (`Hci.Sco.Up`), display-off throttling
is suspended so ring 9 (8 buffers, ~30 ms of voice) never overflows. Verified
both in the virtual-time host suite (`tests/e2e/centauri-bluetooth/looks.c` and
`run.py`) and on J815 hardware.

## Voice (SCO/eSCO) transport

At initial startup (`BtInitializeController`) and after every in-place Reset
(`BtResetController`), the driver routes voice over HCI (`0xfe10`), translates
extended HRB synchronous setup/accept commands (`0xfdc7`/`0xfdf8`) and 16-bit
transparent voice settings (`0x0063`), tracks the active voice link from
Synchronous Connection Complete (`0x2c`), and carries SCO/eSCO packets on rings
3 (TX) and 9 (RX). Because Windows BTHX does not pass voice packets over
`IOCTL_BTHX_*`, `AppleCentauriBluetooth` advertises `ScoSupportHCIBypass`
(`MaxScoChannels = 1`) and exposes kernel-only internal IOCTLs
(`IOCTL_CEN_BT_SCO_STATE`, `IOCTL_CEN_BT_SCO_WRITE`, `IOCTL_CEN_BT_SCO_READ` in
`CentauriBluetoothIoctl.h`) on `\Device\AppleCentauriBluetooth` for
[AppleCentauriHfpAudio](../AppleCentauriHfpAudio/README.md). Shipped in the
`wireless-centauri` SKU stack (`#150`/`#151`/`#334`) and verified by the host
suite `tests/e2e/centauri-bluetooth/` (`hci.c`, `looks.c`).

## Power management and recovery

- **Warm S0ix (`WarmSuspended`):** On non-Hibernate/non-Shutdown D3 (`BtExit`),
  pumps and `IoQueue` stop cleanly, stale SCO queues are cleared, and
  `WarmSuspended = TRUE` leaves the N1 live. On `BtEnter`, if
  `CenHealthy(&Bus)` confirms hardware stayed alive, `IoQueue` and timers resume
  in place; if power was lost or faulted, an initialized radio requests a bus
  reload (`CEN_RECOVERY_RESUME` / `CEN_RECOVERY_FAULT`).
- **Modern Standby SoC deep sleep (`BtStandbyQuiet`):** Registered via
  `CenRegisterStandby` after `BtEnter` completes; pauses timers and worker
  threads while `AppleCentauriBus` clamps the N1 across SoC sleep.
- **S4 Hibernate / Fast Startup & fault recovery:** On S4/Shutdown D3, `BtExit`
  stops the lease and purges pending BthMini reads; on resume (or on a runtime
  transport fault of an initialized radio), the bus restarts and reloads
  firmware (`BtAddSteps` falls back to `\Device\AppleCentauriBluetooth1`/`2` if
  a previous instance handle is still draining). Start diagnostics are written
  to `AppleCentauriBluetoothAddV1`, `PrepareV1`, and `D0V1`.

## Not implemented

- ISO / LE Audio (ring 11 ACL-prefixed packets are forwarded; ISO packets are
  not advertised or carried).
- Wake-on-Bluetooth.
