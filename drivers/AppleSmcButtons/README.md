# AppleSmcButtons — Power Button and Lid Switch Driver

ARM64 KMDF/VHF driver (`AppleSmcButtons.sys`, `ACPI\NTAS0054`, `DriverVer
01/01/2027,0.4.9.0`) that bridges Apple Silicon SMC power-button (`bHLD`) and
lid-switch (`MSLD`) state to Windows across M1–M6 Macs.

## Why an SMC Bridge Driver Is Needed

On Apple Silicon Macs, ACPI is hardware-reduced (`EFI_ACPI_6_4_HW_REDUCED_ACPI`,
no PM1 event block or `PNP0C0C` button). Power-button presses (Touch ID key on
MacBooks, chassis button on desktops) and laptop lid transitions are owned by
the System Management Controller (SMC).

`AppleSmcButtons` binds the resource-less companion devnode `\_SB.PBTN`
(`ACPI\NTAS0054`, empty `_CRS` enforced fail-closed in `PrepareHardware`) and
reads SMC keys through [`AppleSmcGpio`](../AppleSmcGpio/README.md)
(`ACPI\NTAS0052`) on `GUID_DEVINTERFACE_APPLE_SMC` via
[`common/smc/AppleSmcClient.h`](../../common/smc/AppleSmcClient.h) — never
claiming the SMC mailbox or SRAM a second time.

## Transport and SMC Polling

- **Protocol:** Issues `APPLE_SMC_DIAG_IOCTL` (`0x00480008`,
  `IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION`) with `APPLE_SMCGPIO_DIAG_GET_STATUS`,
  `APPLE_SMCGPIO_DIAG_GET_KEY_INFO`, and `APPLE_SMCGPIO_DIAG_READ_KEY`, served
  directly by `AppleSmcGpio`'s WDM `IRP_MJ_DEVICE_CONTROL` preprocess ahead of
  GpioClx.
- **Live-update safe:** Uses `common/smc/AppleSmcClient.h`
  (`AppleDeviceHandle.h`) so `AppleSmcButtons` releases its handle cleanly when
  `AppleSmcGpio` is updated while Windows runs and reopens on a later tick.
- **Authoritative key polling:**
  - Learns firmware widths via `GET_KEY_INFO` and polls **`bHLD`** (bit 0 =
    held) every `60 ms` with the display on (`250 ms` display-off or on keyless
    desktops), applying a `40 ms` release debounce (`APPLE_SMC_BUTTONS_DEBOUNCE_MS`).
    Each read also drains queued SMC notifications (`NotificationCount` /
    `LastNotification` are mirrored to device telemetry).
  - Polls **`MSLD`** (non-zero = lid closed) on startup, every ~`480 ms`
    (8 × 60 ms) while display-on, and every `250 ms` while display-off so
    lid-open wakes promptly.
  - On desktop/iMac SKUs where `bHLD` or `MSLD` is genuinely absent (SMC
    returns key-not-found), that key is cached absent for the link lifetime so
    the driver neither churns handles nor blocks Aura SoC sleep.

## Windows Exposure: VHF HID + Optional `GUID_DEVICE_LID`

`AppleSmcButtons.inx` installs `vhf` as a lower filter and creates one VHF HID
child (`SMCPWR-0`, 68-byte descriptor in `AppleSmcButtonsHidCore.c`) carrying
two top-level collections:

- **Report ID 1 (3-byte boot keyboard):** Used for `Win+L` lock and opt-in
  `Ctrl+Alt+Del` Secure Attention Sequence chords. Any asserted chord is
  unconditionally released on the very next poll tick (`ReleasePending`
  anti-stuck invariant) so modifiers can never jam input.
- **Report ID 2 (Generic Desktop System Control, Usage `0x80`):**
  - `0x01` System Power Down (default short power-button press → Windows
    power-button policy)
  - `0x02` System Sleep (lid close fallback when `GUID_DEVICE_LID` is inactive)
  - `0x04` System Wake Up (lid open fallback when `GUID_DEVICE_LID` is inactive)

### Configurable Device Parameters

All DWORD parameters live under the devnode's `Device Parameters` key
(`PLUGPLAY_REGKEY_DEVICE`):

| Parameter | Default | Effect |
| --- | --- | --- |
| `PowerButtonMode` | `0` | `0`: short press emits HID System Power Down (Windows power policy); `1`: short press emits `Win+L` lock chord and suppresses HID System Sleep/Wake lid reports. |
| `EnableLongPress` | `0` | When `1`, holding the power button ≥ `3000 ms` (`APPLE_SMC_BUTTONS_LONGPRESS_MS`) sends `Ctrl+Alt+Del` once (off by default to avoid unexpected SAS desktop switches). |
| `LidSwitch` | `0` | Read in `EvtDeviceAdd`. When `1`, registers `GUID_DEVICE_LID` and serves `IOCTL_GET_SYS_BUTTON_CAPS`, `IOCTL_GET_SYS_BUTTON_EVENT` (parked on a non-power-managed manual queue), and `IOCTL_QUERY_LID` so Windows applies the Control Panel lid-close action. Once Power Manager has requested an event (`LidEventRequests > 0`), duplicate HID System Sleep/Wake lid reports are suppressed. |
| `LockOnLidClose` | `0` | When `1`, sends a `Win+L` lock chord on lid open→closed transition. |

## Modern Standby and SoC Sleep Integration

- Subscribes to `GUID_CONSOLE_DISPLAY_STATE` and opens Aura's SoC sleep gate
  (`include/AppleSocSleepGate.h`). When the display is off and button/lid state
  is settled (`ntasi_smcbtn_poll_settled`), polling yields to gate look events
  so the SoC can sleep cleanly.
- If a power-button press ends a SoC sleep (`APPLE_SOC_SLEEP_WAKE_BUTTON`), the
  driver wakes the display via `PoSetSystemState` and filters that wake press
  (`ntasi_smcbtn_wake_filter`) so releasing the button does not immediately put
  the machine back to sleep.
- Runtime telemetry DWORDs (`SmcConnected`, `PowerPressCount`, `LidKnown`,
  `LidClosed`, `LidOpen`, `LidTransitions`, `LidPollCount`, `LidSwitchActive`,
  `LidCapsQueries`, `LidEventRequests`, `LidEventsDelivered`, `WakePresses`,
  etc.) are published under `Device Parameters`.

## Layout

- `AppleSmcButtons.c`, `.h`, `.inx`: KMDF PnP/power, empty-`_CRS` enforcement,
  `GUID_DEVICE_LID` queues/IOCTLs, display-state and SoC sleep-gate callbacks.
- `AppleSmcButtonsHw.c`: VHF HID child (`SMCPWR-0`), debounce/long-press/CAD
  handling, poll thread, and telemetry publication.
- `AppleSmcButtonsLink.c`, `.h`: `AppleSmcClient` transport to `AppleSmcGpio`
  (`GET_STATUS`, `GET_KEY_INFO`, `READ_KEY` for `bHLD` and `MSLD`).
- `AppleSmcButtonsCore.c`, `.h`: host-tested `bHLD`/`MSLD`/lid/wake/key-probe
  state machines.
- `AppleSmcButtonsHidCore.c`, `.h`: host-tested 68-byte HID descriptor and
  keyboard/System Control report packers.
- `build-macos.sh`, `AppleSmcButtons.vcxproj`: ARM64 cross-build (VHF-linked)
  and WDK/MSBuild project.
- `tests/`: `AppleSmcButtonsCoreTests.c`, `AppleSmcButtonsHidCoreTests.c`, and
  `run-host-tests.sh`.

## Build and Test

```sh
sh drivers/AppleSmcButtons/tests/run-host-tests.sh
drivers/AppleSmcButtons/build-macos.sh
tools/driver build smc-buttons
tools/driver test smc-buttons
```

Dual-licensed `GPL-2.0-only OR MIT`; event/key semantics cross-checked against
Asahi Linux `drivers/input/misc/macsmc-input.c` and `drivers/mfd/macsmc.c`.
