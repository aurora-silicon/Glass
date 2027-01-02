# Apple Display Shared Cores (`common/display/`)

Shared, host-tested C library implementing internal-panel DCP takeover,
multi-SoC live-ADT display board synthesis, VidPN mode/EDID management,
present/scanout tracking, and live-update session handover for Apple Silicon
Macs.

This directory is **not** a standalone installable Windows driver: the legacy
standalone `AppleDisplay.sys` / `ACPI\NTAS0070` driver shell was retired in
`#310`/`#311` (and Mu `#149`). `drivers/AppleAgxWddm/` compiles and links these
cores alongside [`common/dcp/`](../dcp/) into the single unified
`AppleAgxWddm.sys` display+render WDDM miniport.

## Diagnostics

Two versioned binary telemetry records remain emitted by the embedded display
layer inside `AppleAgxWddm.sys`:

- **Start telemetry (`AppleDisplayStartTelemetryV1`):** resources, takeover
  gates, DCP progress, and initial scanout handoff.
- **Runtime telemetry (`AppleDisplayRuntimeTelemetryV1`):** monitor/DMM calls,
  target-mode insertion, `CommitVidPn`, source visibility, executed presents,
  and drop reasons.

Decode them with:

```sh
tools/decode-apple-display-start-telemetry.py <start.bin>
tools/decode-apple-display-runtime-telemetry.py <runtime.bin>
```

## Architecture

- `AppleDisplay.c`, `AppleDisplayLibrary.h`: embedded display lifecycle and
  WDDM/DMM integration linked by `AppleAgxWddm.sys`.
- `AppleDisplayDirectCore.{c,h}`, `AppleDisplayDirectSession*.{c,h}`:
  live-ADT multi-SoC board synthesis (`M1`–`M6`), DCP RTKit/AFK/IOMFB session
  state machine, and zero-reboot live-update handover.
- Portable cores: EDID, modes, present/MPO3 video plane, scanout, and
  telemetry.
- [`common/dcp/`](../dcp/): shared DCP wire/runtime library.
- `tests/`: mode, telemetry, resource, dynamic multi-SoC, and live-update
  handover host suites.

## Test

```sh
common/display/tests/run-host-tests.sh
# or via the unified CLI:
tools/driver test display
```
