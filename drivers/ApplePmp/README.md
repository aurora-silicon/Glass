# ApplePmp

Universal Apple M-series Power Management Processor (PMP) KMDF 1.33 driver (`1.0.19.1`).

## Windows-Visible Contract

- **ACPI binding:** `ACPI\AURAPMP0` (`\_SB.PMP0`, published by Mu `AuraPmpPublisher` from live ADT with a CRC32-authenticated `'PMPH'` reserved-memory handoff blob; `LoadOrderGroup = System Bus Extender`).
- **Windows power modes:** `ApplePmp.inx` seeds `Best power efficiency` and `Best performance` default power-scheme values with `REG_DWORD_NOCLOBBER` so Windows Settings exposes the Power mode selector on ARM64 without overriding existing settings.
- **Device interface:** `GUID_DEVINTERFACE_APPLE_PMP` (`ApplePmpIoctl.h`), exposing:
  - `IOCTL_APPLE_PMP_QUERY_STATUS` — runtime status, RPC/allocator counters, AGX/floor state, DART fault info, and PTD words.
  - `IOCTL_APPLE_PMP_AGX_HANDSHAKE` and `IOCTL_APPLE_PMP_SET_GPU_BUSY` — consumed asynchronously by `AppleAgxWddm` for AGX handshake and GPU busy floor hints.
  - `IOCTL_APPLE_PMP_SET_FLOOR_OVERRIDE` — auto/raise/drop memory floor override.
  - `IOCTL_APPLE_PMP_QUERY_FAST_DIE` — non-blocking read-only query of PMP per-cluster thermal-effort ticks.
  - `IOCTL_APPLE_PMP_QUERY_TEMPS` — returns every sensor of the ADT's `temp-sensor` table (per CPU core, GPU, and die) from the firmware's records in SRAM, read-only. `tools/pmp-temps.cpp` prints them once, or `pmp-temps INTERVAL_MS SECONDS` as CSV. `TempSensors` under `Telemetry` is the number found (`0`: none yet), `TempSearches` the passes without a result.
  - `IOCTL_APPLE_PMP_PMC_CTL` — query/raise/restore PMC voter rail floors where PMC voter/rail windows are mapped (`T6050`/`T6051`).
- **Update while Windows runs:** `pnputil /add-driver ApplePmp.inf /install` needs no restart. The PMP goes on by itself; the old driver leaves a record of the session (volatile key `HKLM\SYSTEM\CurrentControlSet\Services\ApplePmp\Handover`, which only SYSTEM may open) and the new one deletes the key and goes on with the session. `HandoverResult` under `Telemetry` is what the last start found: `0` PMP halted, booted; `1` taken over; `2` already running, left alone; `3` and up: a restart is needed (`ApplePmpHandover.h` has the list and the failure modes). The first update from `1.0.15.0` or older still needs a restart, because those leave no record.
- **Telemetry:** Writes live runtime counters (`ChipId`, `Running`, `Ready`, `Crashed`, `RpcCount`, `FloorAdmitted`, `FloorConfirmCount`, `DispDvfsWord`, `TempSensors`, `TempSearches`, `HandoverResult`, plus `PmcMapped`/`PmcPmpEnabled`/`PmcRaised`/`PmcFloor0..4`/`PmcState0..4`/`PmcEnable0..3` when PMC windows are mapped) under `HKLM\SYSTEM\CurrentControlSet\Services\ApplePmp\Telemetry`.

## Status & Supported Hardware

- **Hardware-verified:** `j516c` (`T6031` M3 Max — dynamic CPU/GPU memory floor `52.6 → 132.5 GB/s`, `DISP_INT=VMAX`, S0ix & S4 resume) and `j813` (`T8142` M5 — T8110 DART, boot-device pre-seed, `AppleAgxWddm` handshake, S0ix).
- **Built / universal profiles (`ApplePmpProtocol.c`):** Includes SoC profiles for M1 (`T8103` PMPv1), M1 Pro/Max/Ultra (`T6000`/`T6001`/`T6002`), M2 (`T8112`), M2 Pro/Max/Ultra (`T6020`/`T6021`/`T6022`), M3 (`T8122`), M3 Pro/Max/Ultra (`T6030`/`T6031`/`T6034`/`T6032`), M4 (`T8132`), M4 Pro/Max (`T6040`/`T6041`), `T8140`, M5 (`T8142`), M5 Pro/Max (`T6050`/`T6051`), and M6 (`T8152`), with T8020/T6000/T8110 (3- and 4-level) DARTs, dynamic PTD SRAM report controller, and MCC/SLC mcache quota init.
- **Address discovery:** ASC, mailbox, SRAM, PTD, DART, PMGR, and PIO apertures come dynamically from the `'PMPH'` live-ADT handoff blob (`ApplePmpHandoff.h`). The single fixed-address exception in `ApplePmp.c` is on `T6050`/`T6051` (M5 Pro/Max), where the driver maps the SoC PMC voter and rail windows (`T6050_PMC_VOTERS_PA = 0x286700000` / `0x14000`, `T6050_PMC_RAILS_PA = 0x286806000` / `0x3000`) to enable PMP agent 0 in `PMC_RAIL_ENABLE[0..3]` (left at 0 by iBoot) and service `IOCTL_APPLE_PMP_PMC_CTL`.

## Safety Constraints

- Once the PMP ASC CPU is released, it cannot be booted again without a hardware reset. A new driver either goes on with the session of the last one or asks for a restart; it never touches live SRAM or DMA without a record that matches the PMP's own page tables.
- Pre-seeds active boot devices (`DISP`/`DISPINT` default domain and `ANS`) in PTD SRAM before releasing PMP so active displays do not drop to `VMIN`.
- Uses a non-power-managed IOCTL queue (`PowerManaged = WdfFalse`) with an atomic stopping guard so peer drivers tearing down in D3 cannot deadlock during shutdown/S4.

## Build and Test

Host tests (strict warnings + Clang ASan/UBSan):

```sh
tools/driver test pmp   # 12 simulated configs across 8 chips (3 live handovers each)
tools/driver test pnp   # common/pnp peer handle release/reopen contract
```

ARM64 Windows driver build from macOS:

```sh
tools/driver build pmp
# or directly:
WDK_ROOT=/path/to/wdk-arm64-26100.6584/package/c \
SDK_ROOT=/path/to/windows-sdk-cpp-26100.6584/package/c \
OUT_DIR=/path/to/out \
  drivers/ApplePmp/build-macos.sh
```
