# ApplePmp

Universal Apple M-series Power Management Processor (PMP) KMDF 1.33 driver (`1.0.16.0`).

## Windows-Visible Contract

- **ACPI binding:** `ACPI\AURAPMP0` (`\_SB.PMP0`, published by Mu `AuraPmpPublisher` from live ADT with a CRC32-authenticated `'PMPH'` reserved-memory handoff blob).
- **Device interface:** `GUID_DEVINTERFACE_APPLE_PMP` (`ApplePmpIoctl.h`), consumed asynchronously by `AppleAgxWddm` for AGX handshake (`AGX_HANDSHAKE`) and GPU busy floor hints (`SET_GPU_BUSY`).
- **Die temperatures:** `IOCTL_APPLE_PMP_QUERY_TEMPS` returns every sensor of the ADT's `temp-sensor` table (per CPU core, GPU and die) from the firmware's records in SRAM, read only. `tools/pmp-temps.cpp` prints them once, or `pmp-temps INTERVAL_MS SECONDS` as CSV. `TempSensors` under `Telemetry` is the number found (0: none yet), `TempSearches` the passes without a result.
- **Update while Windows runs:** `pnputil /add-driver ApplePmp.inf /install` needs no restart. The PMP goes on by itself; the old driver leaves a record of the session (volatile key `HKLM\SYSTEM\CurrentControlSet\Services\ApplePmp\Handover`, which only SYSTEM may open) and the new one deletes the key and goes on with the session. `HandoverResult` under `Telemetry` is what the last start found: 0 PMP halted, booted; 1 taken over; 2 already running, left alone; 3 and up: a restart is needed (`ApplePmpHandover.h` has the list and the failure modes). The first update from `1.0.15.0` or older still needs the restart, because those leave no record.
- **Telemetry:** Writes live runtime counters (`ChipId`, `Running`, `Ready`, `Crashed`, `RpcCount`, `FloorAdmitted`, `FloorConfirmCount`, `DispDvfsWord`) under `HKLM\SYSTEM\CurrentControlSet\Services\ApplePmp\Telemetry`.

## Status & Supported Hardware

- **Hardware-verified:** `j516c` (`T6031` M3 Max — dynamic CPU/GPU memory floor `52.6 → 132.5 GB/s`, `DISP_INT=VMAX`, S0ix & S4 resume) and `j813` (`T8142` M5 — T8110 DART, boot-device pre-seed, `AppleAgxWddm` handshake, S0ix).
- **Built / universal scaffolding:** Works dynamically from live ADT across M1–M6 (T8020 / T6000 / T8110 3- and 4-level DARTs, dynamic PTD SRAM report controller, MCC/SLC mcache quota init) with zero hardcoded board addresses.

## Safety Constraints

- Once the PMP ASC CPU is released, it cannot be booted again without a hardware reset. A new driver either goes on with the session of the last one or asks for a restart; it never touches live SRAM or DMA without a record that matches the PMP's own page tables.
- Pre-seeds active boot devices (`DISP`/`DISPINT` default domain and `ANS`) in PTD SRAM before releasing PMP so active displays do not drop to `VMIN`.
- Uses a non-power-managed IOCTL queue (`PowerManaged = WdfFalse`) with an atomic stopping guard so peer drivers tearing down in D3 cannot deadlock during shutdown/S4.

## Tests

`tools/driver test pmp` compares a driver that stays with one that is replaced three times on simulated PMPs of eight chips; `tools/driver test pnp` covers the handle the graphics driver lets go of.

## Build

```sh
WDK_ROOT=/path/to/wdk-arm64-26100.6584/package/c \
SDK_ROOT=/path/to/windows-sdk-cpp-26100.6584/package/c \
OUT_DIR=/path/to/out \
  drivers/ApplePmp/build-macos.sh
```
