# Apple DCP Portable Cores (`common/dcp/`)

Shared, host-tested C library for Apple's Display Coprocessor (DCP) protocols.
This directory is not an installable Windows driver: it has no `DriverEntry`,
INF, standalone binary, or ACPI binding. [`common/display/`](../display/) and
[`drivers/AppleAgxWddm/`](../../drivers/AppleAgxWddm/) (for internal panels)
and [`drivers/AppleDisplayExt/`](../../drivers/AppleDisplayExt/) (for external
USB-C DP Alt-Mode / HDMI displays) link the required cores directly.

## Components

- ASC/RTKit and AFK transport planning used by DCP firmware.
- iBoot endpoint codec and service-discovery messages.
- `dcpep` display-control protocol, DCP v13.5 colour/HDR (`AppleDcpV13Color.h`),
  and runtime state.
- IOMFB v26 / v27 codecs and NV12/P010 video-plane descriptors.
- DART handoff/adoption validation.
- `dptx-port` and external display bridge (`AppleDcpExtBridge.h`) codecs for
  Type-C/DisplayPort and HDMI outputs.

The portable code performs no WDK allocation or MMIO. Target firmware versions,
endpoint availability, timing, and hardware resources remain explicit inputs;
newer unmeasured firmware must not inherit an older target fixture silently.

## Test

```sh
common/dcp/tests/run-host-tests.sh
# or via the unified CLI:
tools/driver test dcp
```

Protocol provenance and license boundaries are recorded in the source headers.
