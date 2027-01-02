# Apple debug UART serial driver

ARM64 KMDF 1.33 driver (`0.2.1.2`, `Class = Ports`) for the Apple/Samsung
S5L8900-lineage debug UART published as `ACPI\APPL8900` across Apple Silicon
SoCs. It exposes the device as a standard Windows COM port (`\\.\COM1`,
configured via `PortName = "COM1"` in `AppleSerial.inx`) through
`GUID_DEVINTERFACE_COMPORT` and the standard `SERIAL_*` IOCTL contract.

This driver does not provide early kernel debugging or EMS/SAC. Those paths
use ACPI DBG2 and kernel transports before this PnP driver loads.

## Status

- Standard COM-port publication, baud configuration, synchronous TX, FIFO RX,
  timeouts, cancel-safe pending reads (serialized under `PendingReadLock`),
  statistics, software flow control, and `WAIT_ON_MASK` are built.
- **`WAIT_ON_MASK`:** `IOCTL_SERIAL_GET_WAIT_MASK`, `IOCTL_SERIAL_SET_WAIT_MASK`
  (completing any pending wait with `0`), and `IOCTL_SERIAL_WAIT_ON_MASK` are
  implemented in `AppleSerial.c` using a manual WDF queue (`WaitMaskQueue`,
  serialized under `WaitMaskLock`, at most one waiter queued at a time) and
  signaled via `AppleSerialCompleteWaitOnMask()` on `SERIAL_EV_RXCHAR` (RX
  ISR/DPC and RX poll timer) and `SERIAL_EV_TXEMPTY` (after TX).
- **RX interrupt & S0ix display-off poll gating:** RX uses the interrupt when
  assigned and a bounded periodic poll timer (`Parameters\RxPollIntervalMs`,
  default `20` ms in `AppleSerial.inx`, `0` disables polling) so correctness
  does not depend on an unaliased high AIC line. In `PrepareHardware`, the
  driver registers `PoRegisterPowerSettingCallback()` for
  `GUID_CONSOLE_DISPLAY_STATE`: when the console display turns off (Modern
  Standby / S0ix), `RxPollTimer` is stopped so periodic polling does not block
  idle entry, and restarted when the display turns back on.
- The portable UART register, queue, pending-read, `hv_xfer` protocol, and
  standalone IOCTL layout contracts are host-tested with sanitizers.
- Hardware line control remains fixed to 8-N-1. Hardware handshaking (modem
  control lines), parity, break control (`IOCTL_SERIAL_SET_BREAK_ON`/`OFF`
  return `STATUS_NOT_SUPPORTED`), `IOCTL_SERIAL_XOFF_COUNTER`, and TX
  interrupts are not implemented.

## Architecture

- `AppleSerial.c`, `.h`, `.inx`: KMDF device, COM-port publication, I/O,
  `WAIT_ON_MASK`, S0ix display-state poll gating, power, ISR, and polling
  integration.
- `AppleSerialCore.c`, `.h`: portable UART register and request-state logic.
- `AppleHvXfer.c`, `.h`: optional Windows endpoint for Aura's bulk transfer
  channel.
- `AppleHvXferCore.c`, `.h`, `AppleHvXferIoctl.h`: portable transfer protocol
  and public IOCTL definitions.
- `tests/`: UART core tests, `hv_xfer` simulation, standalone IOCTL ABI checks,
  sub-word doorbell guard, and optional Aura ABI parity check.

The UART MMIO base and optional interrupt are always taken from ACPI `_CRS`.
No SoC-specific addresses appear in the driver. Register behavior follows
Aura, Project Mu, and Asahi Linux's `apple,s5l-uart` implementation.

The `hv_xfer` feature is inert until explicitly attached to a doorbell supplied
for the current boot via `IOCTL_APPLE_HVXFER_ATTACH`. Its protocol is
documented in Aura's `docs/hv-bulk-xfer.md`.

## Build and test

```sh
tools/driver test serial
tools/driver build serial
tools/driver package serial
tools/driver verify serial
```

The host suite (`drivers/AppleSerial/tests/run-host-tests.sh`) runs strict-
warning and Clang ASan/UBSan builds, verifies `AppleHvXferIoctl.h` standalone
layout and 4/8-byte doorbell access constraints, and runs the `hv_xfer` ABI
parity check when a sibling Aura checkout is present.
