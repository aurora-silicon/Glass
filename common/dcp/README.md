# Apple DCP portable cores

Shared, host-tested C library for Apple's Display Coprocessor protocols. This
directory is not an installable Windows driver: it has no DriverEntry, INF,
standalone binary, or ACPI binding. `AppleDisplay` links the required cores
directly and owns the display devnode.

## Components

- ASC/RTKit and AFK transport planning used by DCP firmware.
- iBoot endpoint codec and service-discovery messages.
- `dcpep` display-control protocol and runtime state.
- DART handoff/adoption validation.
- `dptx-port` codec retained for future Type-C/DisplayPort support.
- Current target timing/policy components, kept separate from generic codecs.

The portable code performs no WDK allocation or MMIO. Target firmware versions,
endpoint availability, timing, and hardware resources remain explicit inputs;
newer unmeasured firmware must not inherit an older target fixture silently.

## Status

The internal-panel DCP path is linked into `AppleDisplay.sys` and its package
pipeline runs these host tests before building. `dptx-port` remains independently
tested but is not yet part of the active internal-panel binary.

## Test

```sh
drivers/AppleDcp/tests/run-host-tests.sh
```

Protocol provenance and license boundaries are recorded in the source headers.
