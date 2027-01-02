# Apple SPI3 Internal Keyboard and Precision Touchpad Driver

Production ARM64 KMDF/VHF driver (`AppleSpi3Diag.sys`, `ACPI\NTAS0001`,
`DriverVer 12/27/2026,0.25.1.2`) for M1-generation Apple Silicon SPI internal
keyboards and trackpads. It links the portable transport, controller, GPIO, HID,
and Windows Precision Touchpad cores in [`../AppleSpiHid`](../AppleSpiHid/README.md)
and the shared Fn-row translator in [`../AppleMtpHid`](../AppleMtpHid/README.md).

## Supported Boards (Unified via ACPI `_CRS`)

`AppleSpi3Diag.inx` binds `ACPI\NTAS0001` with `vhf` as a lower filter.
`AppleSpi3Diag.c` selects the board profile automatically from the translated
ACPI `_CRS` memory bases:

- **J316s / J316c (`T6000`, M1 Pro / M1 Max MacBook Pro):** SPI3
  `0x39b10c000`, AP GPIO `0x39b028000` (pin `194` enable), NUB GPIO
  `0x2921f0000` (pin `6` ready, AIC interrupt group `6`), 24 MHz reference clock
  (8 MHz SPI bus).
- **J313 (`T8103`, M1 MacBook Air):** SPI3 `0x23510c000`, AP GPIO `0x23c100000`
  (pin `195` enable), NUB GPIO `0x23d1f0000` (pin `13` ready, AIC interrupt
  group `6`), 120 MHz reference clock (8 MHz SPI bus), plus shared PMGR/GPIO
  range declarations via `include/AppleJ313SharedResources.h`.

## Capabilities and Architecture

- **Interrupt-driven SPI + GPIO transport:** Uses the nub-GPIO level-low
  interrupt for peripheral readiness and a separate SPI-controller completion
  interrupt for steady-state transfers (retaining bounded polling only during
  early D0 discovery before KMDF enables interrupts). Drains up to 8 queued HID
  reports per interrupt pass and tolerates up to 8 consecutive transient read
  errors before disabling input.
- **Precision Touchpad & WinPE mouse fallback:** Publishes a synthetic Windows
  Precision Touchpad collection (`../AppleSpiHid/AppleTrackpadPrecision.{c,h}`)
  with geometry query (`0xD9`), feature reports, tap-to-click, palm rejection,
  and disable-while-typing, keeping keyboard and trackpad failures independent.
- **Fn-row, modifier remapping, & keyboard backlight:**
  - Links `../AppleMtpHid/AppleKeyboardFn.c` to translate top-row F1–F12 media,
    brightness, Task View, Search, and volume keys plus Fn navigation chords
    (see [FN-KEYS-FAILURE-MODES.md](FN-KEYS-FAILURE-MODES.md)).
  - Wires F5/F6 (in media mode) to
    [`AppleKbdBacklight`](../AppleKbdBacklight/README.md)
    (`GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT`) in steps of `16`
    (`IOCTL_APPLE_KBL_GET_BRIGHTNESS` / `IOCTL_APPLE_KBL_SET_BRIGHTNESS`) and
    sends `IOCTL_APPLE_KBL_ACTIVITY` (throttled to ~1/s) using
    `common/pnp/AppleDeviceHandle.h` so `AppleKbdBacklight` can be updated live.
  - Service parameters (`Parameters\` in `AppleSpi3Diag.inx`, preserved across
    upgrades):
    - `FnMode` (DWORD, default `1`): `0` = raw F1–F12 always, `1` =
      media/brightness first (`Fn+F1..F12` for F-keys), `2` = F-keys first.
    - `SwapOptCmd` (DWORD, default `1`): `1` = Windows layout (Command→Alt,
      Option→Win), `0` = Mac physical layout.
    - `SwapFnCtrl` (DWORD, default `0`): `0` = normal, `1` = swap Fn and Left
      Control.
- **User-mode keyboard configuration IOCTLs (`AppleSpi3KbdIoctl.h`):** Exposes
  `GUID_DEVINTERFACE_APPLE_SPI3_KBD` and symbolic link
  `\DosDevices\AppleSpi3Kbd` (`APPLE_SPI3_KBD_DEVICE_TYPE = 0x8A32`):
  - `IOCTL_APPLE_SPI3_GET_KBD_CONFIG` (`0x800`): read active `FnMode`,
    `SwapOptCmd`, and `SwapFnCtrl`.
  - `IOCTL_APPLE_SPI3_SET_KBD_CONFIG` (`0x801`): update `FnMode`, `SwapOptCmd`,
    and `SwapFnCtrl` at runtime.

## Release Requirement

Production and development builds compile the same controller, transport, HID,
and VHF code. `build-macos.sh` builds production images with
`/DAPPLE_SPI3_ENABLE_DIAGNOSTICS=0` to strip driver diagnostic logging without
changing SPI traffic; development builds retain bounded startup/error logging.

## Directory Layout

- `AppleSpi3Diag.c`, `.h`, `.inx`: KMDF/VHF driver, board profile selection,
  interrupt handlers, backlight worker, IOCTL queue, and INF (`DriverVer
  12/27/2026,0.25.1.2`).
- `AppleSpi3KbdIoctl.h`: user-mode `GET_KBD_CONFIG` / `SET_KBD_CONFIG` IOCTL
  contract.
- `FN-KEYS-FAILURE-MODES.md`: top-row Fn translation and backlight failure
  model (`K1`–`K9`).
- `build-macos.sh`: ARM64 cross-build on macOS (links `../AppleSpiHid/*.c` and
  `../AppleMtpHid/AppleKeyboardFn.c`).
- `AppleSpi3Diag.vcxproj`, `Build-Arm64.ps1`: Windows WDK/MSBuild equivalents.

## Build and Tests

Cross-build `AppleSpi3Diag.sys` and `AppleSpi3Diag.inf` on macOS:

```sh
drivers/AppleSpi3Diag/build-macos.sh
# or via the unified helper:
tools/driver build spi3-diag
```

From a Windows 11 WDK developer shell (do not deploy x64 builds to ARM64
targets):

```powershell
powershell -ExecutionPolicy Bypass -File .\Build-Arm64.ps1
```

Run host tests covering all linked portable cores (`AppleSpiHid` transport,
controller, GPIO, HID, mouse, Precision Touchpad, plus `AppleKeyboardFn`):

```sh
sh drivers/AppleSpiHid/tests/run-host-tests.sh
sh drivers/AppleMtpHid/tests/run-host-tests.sh
```

Register behavior follows documented Apple SPI and GPIO hardware contracts; the
Precision Touchpad collection follows Microsoft's public contract. This
directory is MIT-licensed.
