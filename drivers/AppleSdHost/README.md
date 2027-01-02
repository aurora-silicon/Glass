# Apple GL9755 SD host driver

SDPort miniport (`0.51.12.3`, `Class = SDHost`) and companion WDM upper filter
(`AppleSdHostFilter.sys`) for the PCIe Genesys Logic GL9755 SD card reader
(`PCI\VEN_17A0&DEV_9755`). It replaces inbox `sdbus.sys` while importing
`sdport.sys`.

## Why it exists

The GL9755 does not reliably answer 8- or 16-bit MMIO reads. Linux and the
relevant inbox compatibility path handle this controller by performing aligned
32-bit reads and extracting the requested field. The inbox path is gated to
ACPI-enumerated controllers and cannot be enabled for this PCI device, so a
replacement function driver is required.

`AppleSdHost` represents register width in the access API (`AppleSdHostCore`):
sub-word reads are implemented only as aligned 32-bit `SdPortReadRegisterUlong`
shift/mask operations, and sub-word writes remain width-specific where
unaffected. `check-access-width.py` audits the linked `AppleSdHost.sys` binary
to prevent sub-word read regressions.

## Status and capabilities

- **64-bit ADMA2 scatter/gather DMA (`AppleSdHostAdmaCore`, `AppleSdHostDartCore`):**
  Discovers the SDXC DART aperture, generation (`dart,t6000` on M1
  Pro/Max/Ultra and `dart,t8110` on M2–M5; fails closed to PIO on unsupported
  or `dart,gen3` DARTs), and stream ID from the live ADT
  (`ntasi_sd_dart_discover_from_adt`, overridable via
  `Parameters\NtasiSdHostDartMode`). Probes the DART transiently read-only,
  gates full-bypass enablement behind PCI Bus Master clear, advertises 128-bit
  SDHCI v4 64-bit ADMA2 (`ScatterGatherDma = 1`, `Address64Bit = 1`) only once
  bypass is proven, falls back cleanly to multi-block PIO (`AutoCmd12`,
  `MaximumBlockCount = 0xFFFF`) otherwise, and disables bypass on cleanup.
- **GL9755 vendor init & 50 MHz High Speed (`0x800` unlock, `AppleSdHostGliCore`):**
  - `AppleSdHostInitGliVendor()` unlocks the GL9755 PCIe extended-config
    write-protect bit at offset `0x800` (`WT_ENABLE`), programs inverted
    card-detect/write-protect polarity and clears `LFCLK`/`DMACLK` in `PECONF`
    (`0x44`) and `SCP_DIS` in SerDes (`0x70`), and re-locks `0x800` on every
    exit path.
  - `AppleSdHostProgramHighSpeedPll()` / `AppleSdHostSetVendorPll()` unlocks
    `0x800`, programs the 50 MHz vendor PLL (`PLL`/`PLLSSC`/`MISC` with 1 ms
    settle and readback verification), always re-locks `0x800`, and advertises
    High Speed (`SdBusSpeedSDR25`) only when the readback matches.
- **S4 hibernate/resume, PoFx safety & hotplug (`AppleSdHostFilter.c`, `AppleSdHost.c`):**
  - `AppleSdHost.inx` installs `AppleSdHostFilter.sys` (`%12%\AppleSdHostFilter.sys`)
    as `UpperFilters` (stripping any stale `LowerFilters` via `DelReg`) and sets
    `DisableRuntimePower = 0` and `ForceF0State = 0` under
    `Services\Sdhost\Parameters` so `sdport.sys` initializes PoFx state while
    keeping GL9755 in D0 for native hotplug.
  - `AppleSdHostFilter.sys` performs the START-only raw MSI group `0 → 1 → 0`
    workaround (leaving the translated MSI descriptor unchanged) and implements
    the S4 → S0 PoFx completion barrier (holding S4 → S0 until sdport's real D0
    completes, then issuing an intercepted synthetic `D3 → D0` `PoRequestPowerIrp`
    pair to clear `POP_FX_DEVICE` fast-resume state and prevent bugcheck `0x9F`
    without resetting the card).
  - `AppleSdHost.c` registers `\Callback\PowerState` (`PO_CB_SYSTEM_STATE_LOCK`)
    to run a serialized S4 cold-reset hardware restore (`AppleSdHostRunS4Restore`:
    GL9755 vendor init, DART bypass re-enable, ADMA2/High Speed re-gating) and
    latches `CARD_REMOVE` for fast unplug/replug debounce.
- **Command authorization & bounded polling:** Publishes `SdCmdFlags` and
  `SdAppCmdFlags` in `AppleSdHost.inx` for `sdstor.sys` child I/O, and uses
  fast bounded polling alongside `Parameters\NtasiSdHostPollIntervalMs`
  (default `1` ms, clamped `1..50` ms).
- **Remaining limits:** UHS-I 1.8 V signaling and SDR50/SDR104 tuning remain
  later work. All polls are bounded; a hang is a defect.

## Layout

- `AppleSdHost.c`, `.h`, `.inx`: Windows SDPORT integration, PCI PM D3hot → D0
  probe reset, live-ADT DART bypass, 50 MHz High Speed PLL, S4 restore,
  telemetry, and package definition.
- `AppleSdHostFilter.c`: WDM upper filter for START raw MSI group patching and
  the S4 → S0 PoFx completion barrier.
- `AppleSdHostCore.{c,h}`: width-safe register access, reset, capabilities,
  staged main/VDD2 rail power-up, command, and bounded-poll planning.
- `AppleSdHostAdmaCore.{c,h}`: 128-bit SDHCI v4 64-bit ADMA2 descriptor builder.
- `AppleSdHostDartCore.{c,h}`: live-ADT SDXC DART discovery and T6000/T8110
  bypass state machine (built on `common/dart/AppleDartCommon`).
- `AppleSdHostGliCore.{c,h}`: GL9755 `0x800` vendor init and PLL clock planner.
- `check-access-width.py`: linked-image sub-word read audit.
- `tests/`: portable core, DART/ADMA/GLI sanitizer suites, source/INF contract
  checks, and linked-image access-width verification.

## Build and test

```sh
tools/driver test sdhost
tools/driver build sdhost
tools/driver package sdhost
```

(`tools/driver test sdhost` runs `drivers/AppleSdHost/tests/run-host-tests.sh`,
including `run-dart-core-tests.sh` and `check-access-width.py` when
`build/apple-sdhost/AppleSdHost.sys` is present; `tools/driver build sdhost`
runs `drivers/AppleSdHost/build-macos.sh`.)
