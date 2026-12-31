# Apple MTP/DockChannel HID driver

ARM64 KMDF/VHF driver for built-in input devices transported by Apple's MTP
coprocessor over DockChannel (`ACPI\NTAS0050`). The current target exposes the
keyboard, multitouch surface, and actuator through this path rather than SPI.

## Status

- MTP/DockChannel handoff, STM-first enable, keyboard creation, and actuator
  enable are hardware-verified on J414s.
- The trackpad path translates Apple contact frames into a synthetic Windows
  Precision Touchpad collection. Version 0.2.4 restores J414s' Asahi-compatible
  four-byte power-method-1 reset while retaining M5's nine-byte method 2. It
  also preserves the board installer's firmware path across driver upgrades;
  this is hardware-verified with `MTP-01-2` and its Precision Touchpad child
  started on J414s.
- Keyboard and actuator children remain independent when multitouch firmware,
  dimensions, or translation fails.

No Apple firmware is committed. The installer or user must extract the
machine-specific Multitouch CBOR container, place it on the Windows volume,
and set the driver's `Parameters\\FirmwarePath` value when the generic
`\\SystemRoot\\System32\\drivers\\tpmtfw.bin` name is not used. Package
upgrades do not overwrite an existing machine-specific value. The driver parses
the container as a bounded `HIDF` v1 image, stages it only in the resource
supplied for that boot, and uses it only by the multitouch endpoint.

## Platform contract

ACPI supplies DockChannel IRQ/config/data resources, the platform interrupt,
optional firmware staging memory, and ordered GPIO connections for AFE/STM
reset. The driver uses translated resources and resolves the exact firmware
names `afe-reset` and `stm-reset` the same way Asahi does; opaque INIT token
values are echoed to firmware but are not treated as stable board IDs. It does
not contain target MMIO addresses or derive physical pins from names.

Before Windows starts the device, firmware or Aura must leave MTP/DART and the
ASC running, release DockChannel ownership, preserve pending INIT messages, and
retain the firmware-staging mapping.

The package depends on Windows' inbox VHF/HID components (`vhf.sys` and
`mshidkmdf.sys`). A full Windows installation binds the VHF children through
`hidvhf.inf`. Setup's WinPE does not perform that child install, so the driver
detects an otherwise unconfigured child, writes the same minimal service/class
binding, and re-reports it once; an already bound child is never changed.

### Method 2 without an MTP GPIO connection

On J704 the trackpad can stop at `WaitReady` after a successful firmware
upload. Mu describes the AFE reset pin in `SMCG._DSD` but omits the MTP
`GpioIo` connection. With a working AppleSmcGpio driver, set the DWORD
`SmcAfeReset` to `1` under
`HKLM\SYSTEM\CurrentControlSet\Services\AppleMtpHid\Parameters` and cold boot
to allow the existing method-2 reset sequence to use the SMC in this case.
AppleSmcGpio rejects a request without a valid board-provided AFE pin.
The setting does not override a working GPIO connection.

Check `Parameters\MtDiag` for successful `GpioSmcWrites`, `ReadyObserved`
and `VhfCreated`. If SMC is unavailable during bootstrap, the trackpad
can still fail to start. Keep another input device available when testing
because the keyboard shares this driver. Delete the value and cold boot
to restore the default behavior.

## Architecture

- `AppleMtpHidDriver.c`, `.h`, `.inx`: KMDF resources, VHF children, power,
  timers, and settings.
- `AppleMtpProtocol.c`, `.h`: MTP framing, command lanes, endpoints, and
  bootstrap.
- Portable cores cover stream reassembly, HID extraction, trackpad geometry,
  contact translation, and bounded request ownership.
- `AppleMtpSleepCore.c`, `.h`: the MTP's side of a SoC sleep (AP idle notice,
  HOST_STATE, and the way back), in the order Linux uses on T8142.
- `tests/`: protocol, parser, HID, PTP, and source-contract tests.

On DockChannel machines whose Aura is set up to sleep the SoC in Modern Standby,
the driver tells the MTP that the host sleeps, for the SoC sleep gate
(`include/AppleSocSleepGate.h`). This happens only when the display is off, every
other role is down, and there was no input for 5 seconds. A key or a touch, or
30 seconds without a SoC sleep, brings the MTP back. The driver-key DWORD
`SocSleep` overrides Aura: 0 turns it off, 1 on. Counters are published as
`AppleMtpSleepV1` on the device key.

## Build and test

```sh
drivers/AppleMtpHid/tests/run-host-tests.sh
drivers/AppleMtpHid/build-macos.sh
tools/driver package mtp-hid
tools/driver verify mtp-hid
```

Transport formats follow Aura and Asahi; the Windows-visible collection follows
Microsoft's Precision Touchpad contract.
