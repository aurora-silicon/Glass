# Apple AGX WDDM miniport

Unified WDDM 2.4 display+render miniport (`AppleAgxWddm.sys`, with opt-in
WDDM 2.5 under `ASI_J416S_PANEL == 2`) for Apple Silicon AGX GPUs (`G13`–`G18`,
M1–M6). It binds the canonical unified ACPI HID `ACPI\AURAAGX0` (with
SoC-specific `ACPI\AURA*` `_CID`s) as well as the legacy `ACPI\NTAS0024` (+
`ACPI\NTAS6000`–`NTAS6022`) compatibility path on J414s/J416s and J316s,
linking [`common/display/`](../../common/display/) and
[`common/dcp/`](../../common/dcp/) directly so one WDDM adapter owns both AGX
render/compute and internal-panel DCP scanout.

## Status

- Builds cleanly with `/W4 /WX` for ARM64 and ships with Mesa Borealis UMDs
  (native `AuroraD3D11.dll` default, ARM64X `AuroraD3D12.dll`,
  `vulkan_asahi.dll`, and OpenGL/Zink).
- Hardware-verified with full DWM composition, 120 Hz ProMotion HDR, hardware
  MPO3 video overlay plane, dynamic VidMm GPU memory allocation as default, and
  zero-reboot live driver updates (`AgxwHandoverVersion`).
- Consolidates G13–G18 resource parsing into profile-driven parsers
  (`core/agxw_unified_resources.{c,h}`) with live-ADT dynamic multi-SoC display
  board synthesis (`common/display/`).

## Ownership model

`AppleAgxWddm` is the sole production owner of AGX power, firmware, UAT/ASIDs,
allocations, queues, render/compute submission, and internal-panel DCP scanout
(via linked `common/display/` and `common/dcp/` libraries). The standalone
`AppleDisplay.sys` (`ACPI\NTAS0070`) and `AppleAgxGpu` (`ACPI\NTAS0023`)
drivers have been retired; remaining shared legacy cores compiled by this
miniport live under `legacy-cores/`. External USB-C DP Alt-Mode and built-in
HDMI displays are handled separately by `AppleDisplayExt` +
`AppleDisplayExtIdd` + `AppleDpAudio`.

## DDI contract

The miniport pins the WDDM 2.4 interface layout (`AGXW_DDI_INTERFACE_VERSION`
`0x9006`, with opt-in WDDM 2.5 `0xA00B` under `ASI_J416S_PANEL == 2` for
`HdrARGB10ScanoutSupport`) and implements device/context, allocation, paging,
GPUVA submission, MPO3 composition/video overlays (which require WDDM >= 2.1),
render/compute translation, queue, completion, live-update handover, and
capability paths. The memory model remains WDDM 2.0 GpuMmu.

User contexts use final GPU virtual addresses. Paging retains the legacy no-op
patch callback required by the observed dxgkrnl sequence. Unsupported recovery
features are reported as unsupported capabilities rather than success stubs.

## Layout

- `CONTRACT.md`: kernel/userspace ABI.
- `core/`: WDK-free contracts, unified resource parsers, memory, VM/UAT, paging,
  queue, render/compute, AGX3 firmware/job/SKSM, scanout, and handover logic.
- `legacy-cores/`: retained portable AGX cores compiled into `AppleAgxWddm.sys`
  (host-tested via `tests/test_j414s_gpu_recovery_contract.py`).
- `km/`: WDDM lifecycle and DDI bindings.
- `tests/`: host suites and source/package contract checks.
- `AppleAgxWddm.inx`, `.cdf`, `build-macos.sh`: package definition and build.

## Build and test

```sh
drivers/AppleAgxWddm/tests/run-host-tests.sh
drivers/AppleAgxWddm/build-macos.sh
tools/driver package agx-wddm
tools/driver verify agx-wddm
```

The UMD/ICD payload must remain a catalogued package member. HVCI compatibility
is not established.

## Primary surface diagnostics

Build the ARM64 probe with `drivers/AppleAgxWddm/tools/build-memory-probe-macos.sh`.
On Windows, run `agxw-memory-probe.exe --primary-diagnostics` before creating a
flip swap chain, while the surface is held, and again after the process exits.
Save each result with the driver revision and the board ID.

- `PRIMARY_POOL` reports the pool used for display surfaces. Check the page
  size, leased pages, largest free run, snapshot reservations and failed
  lease count. On a machine with `ready=0`, also inspect `BACKING_POOL`.
- `PRIMARY_ALLOC` counts live allocations and open references separately.
  `PRIMARY_PINS` identifies display, submission and read references.
  `pending_retire` counts allocations awaiting destruction.
- `PRIMARY_LIFECYCLE` and `ALLOC_DDI_ERRORS` record cumulative activity.
  Compare idle samples across repeated process exits. The compositor can
  keep its own buffers open, so an idle pool can still have leases.

The short report requires diagnostics v143. Older v142 probes can still
request the original 14,496-byte record. Use `--paging-diagnostics` with the
new probe to read either version. A v142 report omits primary counters.
