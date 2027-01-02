# Apple SPI HID Portable Transport and Trackpad Cores

This directory holds the freestanding, WDK-free C11 portable modules for Apple
Silicon SPI-HID transport and trackpad HID translation. They are host-tested
under strict compiler warnings and Clang ASan/UBSan and linked directly into
two shipping ARM64 KMDF/VHF drivers:

- **[`../AppleSpi3Diag`](../AppleSpi3Diag/README.md)** (`ACPI\NTAS0001`,
  `DriverVer 0.25.1.2`): the shipping production driver for M1-generation SPI
  internal keyboards and trackpads (`J313` M1 MacBook Air and `J316s`/`J316c`
  M1 Pro/Max MacBook Pro), with interrupt-driven nub-GPIO readiness, SPI
  completion interrupts, and full Windows Precision Touchpad support. It
  compiles and links every `.c` module in this directory.
- **[`../AppleMtpHid`](../AppleMtpHid/README.md)** (`ACPI\NTAS0050`,
  `DriverVer 0.2.24.1`): the shipping DockChannel / T8152 SCM-over-RTKit driver
  for M2–M6 laptops. It compiles and links `AppleTrackpadPrecision.c` and
  `AppleTrackpadMouse.c` from this directory for its Precision Touchpad and
  WinPE mouse fallback paths.

## Modules

- **`AppleSpiProtocol.c` / `.h`**: Apple SPI-HID packet framing, message header
  encoding/decoding, and CRC-16 validation.
- **`AppleSpiController.c` / `.h`**: Asahi-derived polled/interrupt SPI
  controller FIFO state machine behind MMIO/time callbacks.
- **`AppleGpio.c` / `.h`**: Asahi-derived Apple GPIO pin read-modify-write,
  interrupt configuration, and SPI-HID reset sequence behind testable callbacks.
- **`AppleSpiTransport.c` / `.h`**: composes the packet and controller layers
  into the six-step SPI-HID discovery handshake (boot indication, CS timing,
  write status, device info, interface info, and keyboard/trackpad report
  descriptors).
- **`AppleHidReport.c` / `.h`**: walks short and long HID descriptor items to
  determine whether a hardware descriptor declares Report IDs so VHF can supply
  `HID_XFER_PACKET.reportId` accurately.
- **`AppleTrackpadPrecision.c` / `.h`**: full Windows Precision Touchpad
  collection (up to 5 contacts, sensor dimensions Report `0xD9`, dynamic HID
  descriptor builder, tap-to-click synthesis, palm rejection with
  disable-while-typing, and Windows 11 haptic touchpad feature reports
  `0x41`/`0x42`/`0x43`/`0x06`), supporting both SPI (`AppleSpi3Diag`) and
  DockChannel/SCM (`AppleMtpHid`) contact frames.
- **`AppleTrackpadMouse.c` / `.h`**: relative mouse pointer translator from
  Apple's 46-byte prefix + 30-byte finger records, retained for WinPE mouse
  fallback and calibration testing.

## Running the Host Tests

```sh
sh drivers/AppleSpiHid/tests/run-host-tests.sh
# or via the unified helper:
tools/driver test spi-hid
```

Builds and executes all 7 test suites (`AppleSpiProtocolTests.c`,
`AppleSpiControllerTests.c`, `AppleGpioTests.c`, `AppleHidReportTests.c`,
`AppleTrackpadMouseTests.c`, `AppleTrackpadPrecisionTests.c`,
`AppleSpiTransportTests.c`) with `-std=c11 -Wall -Wextra -Wpedantic
-Wconversion -Werror`, and repeats all 7 under Clang `-fsanitize=address,undefined`
when `clang` is available.

## License

This directory is MIT-licensed. Packet layout, CRC-16, controller, and GPIO
behavior implement documented Apple SPI-HID hardware protocols; the Precision
Touchpad collection follows Microsoft's public HID specification.
