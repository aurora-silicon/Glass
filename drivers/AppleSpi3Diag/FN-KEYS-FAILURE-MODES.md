<!-- SPDX-License-Identifier: MIT -->
# Top-row keys and Fn on the SPI keyboard: failure modes (written before the code)

## Facts

- The M1-generation (J313 / J316s / J316c) internal SPI keyboard's HID
  descriptor (read on macOS, 90 bytes) is Report ID 1, 10 bytes: modifiers,
  reserved, 6 keys, then byte 9 = Consumer Eject (bit 0) + vendor
  `0x00FF:0x0003` Fn (bit 1).
- That is the layout `drivers/AppleMtpHid/AppleKeyboardFn.c` translates for
  `AppleMtpHid`, so `AppleSpi3Diag` links it unchanged:
  - Appends both the Consumer Control collection (Report ID `0x53`, 47 bytes:
    F1/F2 display brightness, F3 Task View, F4 Search, F7–F9 media, F10–F12
    mute/volume) and the Globe/Fn collection (Report ID `0x54`, 27 bytes).
  - `Fn+F-key` gives F1–F12 (or vice versa under `FnMode=2`);
    `Fn+arrows/Backspace/Return` give Home/End/PgUp/PgDn/Delete/Insert.
  - **F5/F6 keyboard backlight wiring:** Wired to `AppleKbdBacklight`
    (`GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT`) via `AppleSpi3EvtKblWorkItem`
    (commit `e255ab59`): F5/F6 step brightness by `APPLE_SPI3_KBL_STEP_SIZE`
    (`16`) via `IOCTL_APPLE_KBL_GET_BRIGHTNESS` /
    `IOCTL_APPLE_KBL_SET_BRIGHTNESS`, and keyboard/trackpad input sends
    `IOCTL_APPLE_KBL_ACTIVITY` (throttled to ~1 s) for `IdleOffSeconds`. The
    handle uses `common/pnp/AppleDeviceHandle.h` so live updates of
    `AppleKbdBacklight` recover cleanly; if `AppleKbdBacklight` is absent or
    stopped, F5/F6 fail quietly without affecting keyboard input.
  - `FnMode`, `SwapOptCmd`, and `SwapFnCtrl` can be configured via `Parameters\`
    registry DWORDs (defaults `1`, `1`, `0`) or at runtime through
    `AppleSpi3KbdIoctl.h` (`IOCTL_APPLE_SPI3_GET_KBD_CONFIG` /
    `IOCTL_APPLE_SPI3_SET_KBD_CONFIG`).
- Without this layer, `AppleSpi3Diag` passes F1–F12 through raw and the
  brightness/media keys do nothing.

## Failure modes

- **K1** the keyboard's descriptor lacks the Apple Fn item: translation stays
  off (gate: Report ID 1 and the exact Fn item bytes), keys pass through as
  before; logged (`stage=keyboard-fn active=0`).
- **K2** the appended Consumer/Globe collections break the keyboard VHF child
  (descriptor rejected): keyboard dead. Guard for testing: install with a
  confirm-or-roll-back step.
- **K3** a translated key sticks (Fn released before the F-key): the core
  latches per key at press time and releases on key-up (same code as
  AppleMtpHid).
- **K4** consumer usages arrive but Windows ignores them (brightness needs a
  brightness-capable display path): volume/media still work.
- **K5** a report that is not Report ID 1 / 10 bytes: passed through
  unchanged.
- **K6** `Parameters\FnMode` missing or malformed: media-first (`1`) is used,
  the same value and default as AppleMtpHid.
- **K7** keyboard and trackpad restart together on install (same device):
  input stops for a few seconds; expected.
- **K8** the Consumer report submit fails: counted in `SubmitErrors`; the
  keyboard report itself is unaffected.
- **K9** the appended descriptor does not fit the buffer (for example after
  the shared core grows): the Fn layer stays off and keys pass through;
  `APPLE_SPI3_KEYBOARD_DESCRIPTOR_MAX` leaves 128 bytes over
  `APPLE_SPI_HID_DESCRIPTOR_MAX` (covering the 47-byte Consumer and 27-byte
  Globe collections).
