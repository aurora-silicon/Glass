# AppleDisplayExtIdd

UMDF 2.33 / IddCx 1.10 Indirect Display Driver (`AppleDisplayExtIdd.dll`) that
exposes external USB-C DisplayPort and HDMI monitors managed by
[`AppleDisplayExt.sys`](../AppleDisplayExt/README.md) as native Windows 11
displays (Extend / Duplicate, SDR 8/10-bit, and HDR10).

## Overview

`AppleDisplayExtIdd.dll` bridges Windows DWM / DXGI swapchains to the kernel
`dcpext` driver:

- **DWM frame streaming:** Acquires D3D11/DXGI frames rendered by the GPU
  (`AppleAgxWddm.sys`) and submits them to `\\.\AppleDisplayExt\<port>` via
  `IOCTL_APPLE_DISPEXT_PRESENT_FRAME`, while watching hotplug and streaming
  state via overlapped `IOCTL_APPLE_DISPEXT_WAIT_EVENT`.
- **HDR10 & 10-bit color pipeline (`AppleDisplayExtIddHdrCore.h`):** Pure-C11
  (zero `libm`) color core implementing `dcpext` SDR/HDR10 color-mode selection,
  256-byte CTA-861 Rev 3 HDR10 EDID generation, ST 2084 PQ / `PQ(PQ)` / sRGB LUT
  synthesis, and ARM64 SIMD FP16 scRGB and `R10G10B10A2` -> DCP `W30R`
  (`X2R10G10B10`) and BGRA8 converters plus 10-bit aspect-fit scaling.
- **Zero-reboot live updates (`AppleDisplayPortLink.h`):** Wraps each open
  `AppleDisplayExt` port handle with `CM_Register_Notification` device-handle
  tracking and overlapped I/O cancellation (`L1`–`L17`), immediately releasing
  handles on `DEVICEQUERYREMOVE` / `DEVICEREMOVEPENDING` so updating
  `AppleDisplayExt.sys` never requires a reboot.

## Hardware / ACPI IDs & INF Contract

From `AppleDisplayExtIdd.inx`:

- **DriverVer:** `01/02/2027,0.1.30.1` (`PnpLockdown = 1`)
- **Class:** `Display` (`{4d36e968-e325-11ce-bfc1-08002be10318}`, `ClassVer = 2.0`)
- **Framework:** UMDF `2.33.0` (`WUDFRD.NT`), `UmdfExtensions = IddCx0102`, `UpperFilters = IndirectKmd`, `UmdfHostProcessSharing = ProcessSharingDisabled`
- **Hardware ID:** `ROOT\AppleDisplayExtIdd` (software-enumerated root devnode; pairs with any Apple Silicon SoC supported by `AppleDisplayExt.sys`)

## Architecture / Layout

- `AppleDisplayExtIdd.c`: UMDF 2.33 / IddCx 1.10 adapter, monitor arrival/departure, swapchain acquire/present threads, and D3D11/DXGI device setup.
- `AppleDisplayExtIddHdrCore.h`: Portable HDR10 EDID, color-mode, LUT, and SIMD pixel conversion core.
- `AppleDisplayPortLink.h`: PnP-removal-safe handle lifecycle and overlapped cancellation helper.
- `tests/AppleDisplayPortLinkTests.c`: Host test suite for `AppleDisplayPortLink.h` (`L1`–`L17`).
- `tests/AppleDisplayExtIddHdrTests.c`: Host test suite for `AppleDisplayExtIddHdrCore.h` (EDID, LUT accuracy, color mode selection, FP16/W30R conversion).

## Build, Package & Test

```sh
# Cross-build AppleDisplayExtIdd.dll and AppleDisplayExtIdd.inf:
tools/driver build display-ext-idd
# or: drivers/AppleDisplayExtIdd/build-macos.sh

# Build & stage package:
tools/driver package display-ext-idd

# Run host tests (port link tests with plain + ASan/UBSan):
tools/driver test display-ext-idd
# or: drivers/AppleDisplayExtIdd/tests/run-host-tests.sh

# Run standalone HDR core host test:
cc -std=c11 -O2 -Wall -Wextra -Werror -I drivers/AppleDisplayExtIdd \
  drivers/AppleDisplayExtIdd/tests/AppleDisplayExtIddHdrTests.c -lm \
  -o /tmp/idd-hdr-tests && /tmp/idd-hdr-tests
```

## Related Docs

- [`drivers/AppleDisplayExt/README.md`](../AppleDisplayExt/README.md) — Kernel `dcpext` driver backend
