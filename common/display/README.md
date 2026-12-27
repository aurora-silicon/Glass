# Apple display-only WDDM driver

WDDM display-only miniport for the Apple DCP scanout engine
(`ACPI\NTAS0070`). It owns panel timing, DCP takeover, scanout, and VSync-facing
DDIs; AGX render/compute ownership belongs to `AppleAgxWddm`.

## Status

- The ARM64 package builds, signs, installs, and starts on J414s.
- DCP protocol/runtime cores are linked directly from `drivers/AppleDcp`.
- Start takeover can reach `COMPLETE` and paint the initial framebuffer.
- Full-WDDM2 dxgkrnl rejects the older BasicDisplay/KMDOD `NOTSPECIFIED`
  target shape with `STATUS_GRAPHICS_INVALID_FREQUENCY`, even when it is the
  only target. The current target and monitor sets therefore publish the same
  explicit native timing accepted by WDDM2.
- The latest explicit-timing run reached successful VidPN cofunctionality but
  did not automatically commit a topology. Runtime telemetry records every
  DMM/commit/visibility/present boundary, and the bounded console topology
  probe supplies the exact internal-panel path for the next hardware gate.

## Diagnostics

Two versioned binary records separate start takeover from runtime DMM/Present
behavior:

- Start telemetry records resources, takeover gates, DCP progress, and whether
  the driver wrote initial pixels.
- Runtime telemetry records monitor/DMM calls, target-mode insertion,
  `CommitVidPn`, source visibility, executed presents, and drop reasons. Every
  group has a sampled bit so zero is never confused with “not observed.”

Decode them with:

```sh
tools/decode-apple-display-start-telemetry.py <start.bin>
tools/decode-apple-display-runtime-telemetry.py <runtime.bin>
```

## Architecture

- `AppleDisplay.c`, `.h`, `.inx`: KMDOD/WDDM lifecycle and DDI integration.
- DCP platform/resource/runtime files: target resources and takeover policy.
- portable display cores: EDID, modes, present, scanout, and telemetry.
- `drivers/AppleDcp`: shared DCP wire/runtime library, not another driver.
- `tests/`: mode, telemetry, resource, package, and source contracts.

The current panel contract is derived from target EDID/timing data. Product
identity belongs in target resources and support tables, not generic display
APIs.

## Release gates

Both experimental firmware-facing milestones are independent, fail-closed
`REG_DWORD` values in the driver software key's `Parameters` subkey:

- `Parameters\EnableDcpTakeover=1` enables DCP takeover.
- `Parameters\EnableBrightnessV1=1` permits the Windows brightness-v1
  interface, but only when takeover and dcpep are also active. Missing, zero,
  or malformed values keep it unavailable, so Monitor.sys cannot exercise
  brightness during the stable-desktop and fixed-120 qualification gates.

## Build and test

```sh
drivers/AppleDisplay/tests/run-host-tests.sh
tools/driver build display
tools/driver package display
tools/driver verify display
```

The next hardware acceptance step is to read both telemetry records before
changing DCP or present behavior.
