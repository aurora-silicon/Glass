# Apple Type-C (Ace3 SPMI / ATCPHY / USB2PHY / DP / USB4) Driver

ARM64 KMDF driver (`AppleTypeC.sys`, `DriverVer 01/02/2027,0.3.7.5`) for the
Apple Silicon USB-C PD, ATCPHY, USB2PHY, PIPEHANDLER, DisplayPort Alt-Mode, and
built-in HDMI (`dp2hdmi`) controller stack across M3–M6 SoCs.

## Hardware IDs and Supported SoCs

`AppleTypeC.inx` binds `\_SB.TYPC` via:

- `ACPI\AURAUSBC`
- `ACPI\AURA8158`
- `ACPI\AURA6038`

SoC profiles are selected at runtime from Mu's CRC32-verified `'AUCT'`
(`AURA_USBC_HANDOFF_MAGIC`) reserved-memory handoff table
(`AppleTypeCProfileCore.h`, `AppleTypeC.c`). Unrecognized chip IDs (including
M1/M2 I2C CD321x machines) **fail closed** instead of aliasing to another chip's
register map.

| Chip ID | SoC | Profile | SPMI Gen | Notes |
| --- | --- | --- | --- | --- |
| `0x8122` | Apple M3 (`T8122`) | `AppleTypeCProfileT8122` | Gen 3 | Standard ATCPHY |
| `0x6030` | Apple M3 Pro (`T6030`) | `AppleTypeCProfileT6030` | Gen 3 | T6030 compact `dpxbar` |
| `0x6031` | Apple M3 Max (`T6031`) | `AppleTypeCProfileT6031` | Gen 3 | Dual SPMI (`nub-spmi-a0/a1`), T6030 `dpxbar` |
| `0x6034` | Apple M3 Max (`T6034`) | `AppleTypeCProfileT6031` | Gen 3 | Shares `T6031` profile |
| `0x8132` | Apple M4 (`T8132`) | `AppleTypeCProfileT8132` | Gen 3 | T6030 `dpxbar`, shifted `USB2PHY_SIG` |
| `0x6040` | Apple M4 Pro (`T6040`) | `AppleTypeCProfileT6040` | Gen 3 | Shares `T6040/T6041` profile |
| `0x6041` | Apple M4 Max (`T6041`) | `AppleTypeCProfileT6040` | Gen 3 | Shares `T6040/T6041` profile |
| `0x8142` | Apple M5 (`T8142`) | `AppleTypeCProfileT8142` | Gen 4 | T8142 `dpxbar` & DP PHY (`AppleTypeCDpT8142.h`) |
| `0x6050` | Apple M5 Pro (`T6050`) | `AppleTypeCProfileT6050` | Gen 4 | T6050 combo-PHY backend (`AppleTypeCT6050Phy.h`) |
| `0x6051` | Apple M5 Max (`T6051`) | `AppleTypeCProfileT6050` | Gen 4 | Shares `T6050` combo-PHY profile |
| `0x8152` | Apple M6 (`T8152`) | `AppleTypeCProfileT8152` | Gen 4 | T8142-family `dpxbar` |

## Architecture and Runtime Behavior

- **Zero compiled-in tunables:** Every ATCPHY, USB2PHY, and DWC3 tunable (plus
  optional `AURA_USBC_ADT_HW_DESC` board metadata) is loaded at runtime from
  Mu's `'AUCT'` handoff table and live ADT (`common/adt/AppleAdtWin.h`).
- **Strict host-proxy isolation:** Only ports listed in `Hdr.GuestPortMask` are
  managed. Any Aura debug proxy port (`ProxyUsb4PortMask`) keeps Aura in charge
  of USB2PHY/DWC3/PIPE; optional hypervisor `AURAUSBP` HVC calls coordinate
  proxy USB2 reattach/detach.
- **Ace3 PD over SPMI:** Drives Apple Gen 3 (`nub-spmi-a0`/`a1`) and Gen 4
  (`nub-spmi-a0`) SPMI controllers directly to read Ace3 status/data/power
  registers, issue 4CC commands, and discover MagSafe 3 charge-only HPMs
  (`port-type 0x11`).
- **USB2 / USB3 hot-plug parity (PR #462):**
  - Clock-safe USB2PHY quiesce/re-arm (`AppleTypeCUsb2Core.h`): keeps USB2PHY
    clocked in `RUN` mode while quiescing only `USB2PHY_SIG` host/VBUS
    signaling on idle/UFP so Windows `usbxhci.sys` does not hit 5 s Stop
    Endpoint timeouts or `HCRST` Code 10 resets, then re-arms signaling and
    pulses `USB2PHY_CTL_PORT_RESET` after ATCPHY/RCAL1 complete.
  - Clean SuperSpeed U3 disconnect (`AtcPhyForceUsb3Disconnect`): briefly wakes
    a selectively suspended U3 link onto `RxDetect` before parking
    `PIPEHANDLER` on `DUMMY`.
  - DWC3 USB3 PIPE3 soft reset (`Dwc3ResetUsb3Pipe`): maps the 4 KiB DWC3 global
    page discovered from live ADT `/arm-io/usb-drd{p}` and pulses
    `GUSB3PIPECTL.PHYSOFTRST` after `PIPEHANDLER` switches to USB3 host mode.
  - 50 ms settle tracking in `FastCheckPortLocked()` for prompt USB3/USB2
    commits after the 400 ms PD settle window.
- **DisplayPort Alt Mode, built-in HDMI, and USB4 DP tunneling:** Programs
  ATCPHY DP lanes, AUX power, and `dpxbar` (`T6030` and `T8142`/`T6050`
  crossbars), manages fixed built-in HDMI (`dp2hdmi`, port-type 6, with SMC
  power rails via `common/smc/AppleSmcClient.h`), notifies external display
  consumers on `\Callback\AuroraTypecDpEvent`, and coordinates USB4 teardown /
  DP tunnel state with [`AppleUsb4`](../AppleUsb4/README.md) (`\Device\AppleUsb4`,
  `IOCTL_APPLE_USB4_QUIESCE`).

## IOCTL Surface

Exposed on `\Device\AppleTypeC` (`\DosDevices\AppleTypeC` / `\\.\AppleTypeC`,
`FILE_DEVICE_UNKNOWN`, `METHOD_BUFFERED`, `FILE_ANY_ACCESS`), defined in
`AppleTypeCIoctl.h`:

| IOCTL | Function | Purpose |
| --- | --- | --- |
| `IOCTL_APPLE_TYPEC_GET_STATUS` | `0x801` | Read controller metadata, handoff validity, counters, and per-port snapshots (answered from context even while `Stopping`) |
| `IOCTL_APPLE_TYPEC_SET_MODE` | `0x802` | Override a port's ATCPHY mode (`AUTO`, `OFF`, `USB2`, `USB3`, `USB4`, `DP`) and optional orientation flip |
| `IOCTL_APPLE_TYPEC_SET_PIPE` | `0x803` | Switch `PIPEHANDLER` mux target (`DUMMY`, `USB3`, `USB4`), used by `AppleUsb4` during tunnel setup/teardown |
| `IOCTL_APPLE_TYPEC_SEND_CMD` | `0x804` | Send a 4CC command with optional payload to a port's Ace3 HPM |
| `IOCTL_APPLE_TYPEC_FORCE_POLL` | `0x805` | Trigger an immediate port re-poll |
| `IOCTL_APPLE_TYPEC_GET_MAGSAFE` | `0x806` | Query MagSafe 3 HPM status/PDO/RDO telemetry |
| `IOCTL_APPLE_TYPEC_DP_GET_STATE` | `0x810` | Read DisplayPort Alt Mode / `dp2hdmi` / USB4 DP tunnel state (v1 48 B, v2 64 B, v3 full struct; always answered from context) |
| `IOCTL_APPLE_TYPEC_DP_SET_RATE` | `0x811` | Program DP link rate (`0`, `1620`, `2700`, `5400`, `8100`, `10000`, `20000` Mbps) and optional `dpxbar` bring-up |
| `IOCTL_APPLE_TYPEC_DP_SET_DRIVE` | `0x812` | Program per-lane DP voltage swing and pre-emphasis presets |
| `IOCTL_APPLE_TYPEC_DP_XBAR_LINK` | `0x813` | Bring `dpxbar` link down (`0`), route+link up (`1`), or route-only (`2`) |
| `IOCTL_APPLE_TYPEC_DP_TUNNEL_NOTIFY` | `0x814` | Called by `AppleUsb4` when a USB4/Thunderbolt DP tunnel connects or tears down |

## Directory Layout

- `AppleTypeC.c`, `AppleTypeC.h`: multi-SoC KMDF driver (SPMI, Ace3 PD,
  ATCPHY, USB2PHY, PIPEHANDLER, `dpxbar`, `dp2hdmi`, power/sleep, IOCTLs).
- `AppleTypeC.inx`: Universal DCH INF (`ACPI\AURAUSBC`, `ACPI\AURA8158`,
  `ACPI\AURA6038`, `DriverVer 01/02/2027,0.3.7.5`).
- `AppleTypeCIoctl.h`: `'AUCT'` handoff ABI, `AURA_USBC_ADT_HW_DESC`,
  `AURA_USB4_PCIE_POLICY`, and all 11 IOCTL definitions.
- `AppleTypeCProfileCore.h`: portable, host-tested 11-SoC profile selector
  (fail-closed on unknown chips).
- `AppleTypeCUsb2Core.h`: portable, host-tested USB2PHY clock-state and
  host/quiesce signaling helpers.
- `AppleTypeCLinkLoss.h`: portable, host-tested Modern Standby PHY/PIPE link-loss
  detector.
- `AppleTypeCDpT8142.h`: T8142/T8122 DP Alt Mode PHY and `T6030`/`T8142`
  display crossbar helpers.
- `AppleTypeCT6050Phy.h`: T6050/T6051 combo-PHY USB2, USB3, CIO, and DP tunnel
  clock sequences.
- `AppleTypeCCore.c`, `AppleTypeCCore.h`: portable, host-tested TPS6598x/CD321x
  register/4CC codec, connection-state decoder, and Apple cable-info word.
- `AppleTypeCPhyCore.c`, `AppleTypeCPhyCore.h`, `AppleTypeCPortCore.h`:
  standalone portable ATCPHY/PIPE/policy reference models.
- `typec-status.c`: Win32 CLI (`typec-status.exe`) querying status, MagSafe,
  DP state, mode/pipe overrides, and 4CC commands.
- `build-macos.sh`: ARM64 KMDF + CLI cross-build (`KMDF_INTEGRITY_CHECK=1`).
- `AppleTypeC.vcxproj`, `Build-Arm64.ps1`: legacy WDK/MSBuild project files
  (note: `AppleTypeC.vcxproj` lists only 5 of the 14 `.c`/`.h` files in this
  directory — `AppleTypeC.c`, `AppleTypeCCore.c`, `AppleTypeC.h`,
  `AppleTypeCCore.h`, `AppleTypeCLinkLoss.h` — and is not used by the shipping
  cross-build).
- `tests/`: 5 freestanding host test suites (`AppleTypeCCoreTests.c`,
  `AppleTypeCLinkLossTests.c`, `AppleTypeCUsb2Tests.c`,
  `AppleTypeCProfileTests.c`, `AppleTypeCT6050DpTests.c`) and
  `run-host-tests.sh`.

## Hibernation (failure model written before the change)

On S4 resume iBoot and aura cold-boot the SoC, and Windows restores the
driver context from the image. KMDF sends D0Entry only; PrepareHardware does
not run again. What can go wrong:

- H1: the port context still says what the PHY did before the image was
  written (`ActivePhyMode`, `PipeState`, `DpAuxOn`, `DpXbarLinkUp`,
  `DpLinkRateMbps`, `DpActivePairs`). The forced re-apply in D0Entry then
  stops a DP link, turns off AUX and drops an xbar link that do not exist
  on reset hardware. It waits for acks that never come, and the xbar is
  left in a state the first-boot path never sees.
- H2: a stale `ActivePhyMode == USB4` makes the re-apply quiesce AppleUsb4
  and power off an ACIO PHY that iBoot already reset.
- H3: `ReconfigCount != 0` skips the USB2 power-cycle that the first
  configure does, so USB2 host bring-up runs on a PHY in its reset state
  without the settle delay.
- H4: `HpmAwake` stays TRUE, but the HPM was reset and must be woken again.
  D0Entry already wakes it every time, so this only needs clearing.
- H5: the reset must not run after plain sleep. With S2R the hardware may
  still hold the state the context describes, and resetting it would skip
  the DP/USB4 teardown that is still needed.
- H6: the reset must keep what the user set (`OverrideMode`,
  `ForceFlip`/`ForcedFlipped`), the mapped apertures and the handoff
  mapping. aura publishes the handoff again at the same ACPI-declared
  address.

The change: D0Exit records whether the system power action is
`PowerActionHibernate` (as AppleAopSensors does). D0Entry after such a D3
resets the per-port soft state, under the lock and before the forced
re-apply, to the values PrepareHardware leaves. It does not touch hardware.
Known gap: with hybrid sleep, a power loss resumes from the image after a
`PowerActionSleep` exit. That case keeps the old behaviour.

Cross-driver calls during sleep and hibernation (also written before the
change):

- Q1: AppleUsb4's poll work item sends `IOCTL_APPLE_TYPEC_GET_STATUS`
  synchronously, and its D0Exit flushes that work item. The default queue
  here was power-managed, so once this device is in D3 the request is held
  until the next D0. If AppleTypeC reaches D3 first (sibling ACPI devices
  have no fixed order), AppleUsb4's D0Exit waits forever, and sleep or
  hibernation hangs until the power watchdog fires (0x9F).
- Q2: the same applies to `IOCTL_APPLE_TYPEC_SET_PIPE` from AppleUsb4's
  port stop, and in the other direction to `IOCTL_APPLE_USB4_QUIESCE` from
  this driver.
- Q3: if the queue is not power-managed, a request can arrive while the
  device is out of D0, or before PrepareHardware has mapped anything. Every
  request that touches hardware must then see `Stopping` under the lock it
  runs under and fail with `STATUS_DEVICE_NOT_READY`.
- Q4: D0Exit sets `Stopping` without holding the locks. A request that was
  already past the check could still touch hardware after D0Exit returns.
  D0Exit therefore takes and releases both locks after setting it.

The change: the default queue is `PowerManaged = WdfFalse`. `Stopping`
starts TRUE in DeviceAdd. The telemetry IOCTLs (`GET_STATUS`,
`DP_GET_STATE`) read only the context and are always answered. Every other
IOCTL fails with `STATUS_DEVICE_NOT_READY` while `Stopping`. AppleUsb4 got
the same change for its queue.

## Sleep of the SoC (failure model)

In Modern Standby the whole SoC can lose its power while Windows keeps this
device in D0. Nothing calls D0Exit or D0Entry, and only the poll timer stops
with the display and starts again with it. What can go wrong:

- S1: the port context still says "USB3" while the PHY and the pipe handler
  are back at their reset values. The port controller reports the same plug as
  before, so the poll sees nothing to do and the USB3 link stays away until the
  plug is pulled. The USB2 side of the port is not affected.
- S2: in USB2 and off mode the driver powers the PHY core down itself. It reads
  the same as a lost one, so a check there would set the port up again on every
  poll. Only USB3 and DisplayPort ports are checked.
- S3: a sleep that kept the power must not touch a working link. The check goes
  by the registers, not by the sleep.
- S4: the loader may already have parked the pipe handler on the dummy PHY
  while the PHY core still looks set up. The multiplexer is therefore read as
  well when the driver had switched it to USB3.
- S5: the setup can fail. The port is then in "off" and is no longer checked;
  the normal retry with its pause goes on from there.
- S6: a DisplayPort link on the port is gone as well. `DpConnGen` counts up, so
  that the display driver sees an interruption.
- S7: a USB4 port also needs AppleUsb4 to start over. It is left as it was.

The change: each poll first asks whether a USB3 or DisplayPort port lost its
setup. If it did, the port state goes back to what PrepareHardware leaves and
the poll applies the mode again, as after a hibernation. The T6050 combo PHY,
the fixed HDMI port and a port shared with the loader are not checked.

## Build and Test

Run all five host test suites (strict C11 warnings + Clang ASan/UBSan):

```sh
sh drivers/AppleTypeC/tests/run-host-tests.sh
```

Cross-build `AppleTypeC.sys`, `AppleTypeC.inf`, and `typec-status.exe` on macOS:

```sh
drivers/AppleTypeC/build-macos.sh
# or via the unified helper:
tools/driver build typec
tools/driver test typec
```

## Provenance and License

`AppleTypeCCore.{c,h}` is ported from the MIT-licensed Aura (inherited Asahi
m1n1) `src/tps6598x.c`/`tps6598x.h`. ATCPHY, DP, crossbar, and T6050 combo-PHY
sequences follow Linux `drivers/phy/apple/atc.c`, `atc-t8122-dp.h`,
`usb-t6050/*`, and `drivers/mux/apple-display-crossbar.c`. All code in this
directory is MIT-licensed.
