# Windows drivers

This directory holds **52** subdirectories: Windows ARM64 driver packages
(KMDF, WDM, StorPort, SDPort, WDDM, WiFiCx, ACX, WBF, HAL extension, and
user-mode codec/sensor/camera companions) alongside driver-scoped shared core
libraries (`AppleAic`, `AppleBcmCommon`, `AppleCentauriCommon`,
`AppleCodecCommon`, `AppleRtkit`, `AppleSpiHid`, `AppleTpmCrb`, and
`AppleWifiCommon`).

Cross-driver shared libraries also live at the repository root under
[`../common/`](../common/) (13 subdirectories: `acpi`, `adt`, `ane`, `audio`,
`dart`, `dcp`, `display`, `handover`, `i2c`, `pmgr`, `pnp`, `sio`, and `smc`).

## Entry points (`tools/driver`)

Use `tools/driver` as the single entry point for driver operations:

- `tools/driver list` — show supported `build`, `package`, `verify`, and `test`
  targets.
- `tools/driver build <name>` — cross-build a driver on macOS (or identify the
  `.vcxproj` for WDK-only drivers).
- `tools/driver package <name>` — assemble a staged/signed driver package where
  supported.
- `tools/driver verify <name>` — validate a staged driver package where
  supported.
- `tools/driver test <name>` (or `tools/driver test all`) — run a component's
  host test suite or the platform host suite (`tests/run-platform-host-tests.sh`).
- `tools/driver sign ...` — batch embed-sign PEs, generate `.cat` catalogs, and
  verify driver packages.
- `tools/driver profile ...` — list, inspect, or cross-build declarative Mac
  SKU driver profiles (`tools/driver profile list`,
  `tools/driver profile build <sku> --jobs 8`; see
  [`../docs/mac-sku-profiles.md`](../docs/mac-sku-profiles.md)).

### Coverage notes for `tools/driver list`

`tools/driver`'s `DRIVERS` build map covers 48 of the 52 subdirectories under
`drivers/` (49 names, because `centauri-wireless` and `centauri-platform` both
map to `AppleCentauriCommon`). The remaining **4** directories are not in
`DRIVERS`:

- `AppleAic` — omitted as a standalone entry in `tools/driver list`; its
  portable AIC/vGIC cores compile into `AicHal`, and its host suite runs via
  `tools/driver test aic-hal` (`drivers/AppleAic/tests/run-host-tests.sh`).
- `AppleCodecCommon` — shared media codec library with no `build` entry;
  exposed in `tools/driver list` as a `test`-only target (`codec-common`).
- `AppleTpmCrb` — portable TPM CRB core library (`AppleTpmCrbCore.{c,h}`,
  `host/`, `tests/`); not registered in `tools/driver list`.
- `AppleWifiCommon` — shared wireless library with no `build` entry; exposed in
  `tools/driver list` as a `test`-only target (`wifi-common`).

Conversely, `tools/driver list` also includes non-`drivers/` test entries for
`common/` libraries (`dcp`, `display`, `i2c`, `pmgr`, `pnp`, `sio`), bundle
targets (`bcm-wireless`, `centauri-wireless`, `centauri-platform`), and the
`usb4net` test alias alongside `usb4-net`.

## Documentation conventions

Driver READMEs are intentionally short. They describe the Windows-visible
contract, current status, supported hardware, safety constraints, and exact
build/test entry points. Stable implementation details belong beside the code;
hardware observations belong in target-specific integration documentation.
Investigation history is available from Git and should not be repeated here.

Status terms used by driver READMEs:

- **Built:** the Windows binary links with the supported ARM64 toolchain.
- **Host-tested:** portable logic passes the driver's host test suite.
- **Hardware-verified:** the stated behavior was observed on named hardware.
- **Planned:** the interface or code may exist, but the end-to-end path has not
  been demonstrated.

Target names such as `j414s` identify measured hardware. They belong in support
tables, target manifests, and target-specific tests—not in generic driver APIs
or implicit defaults.
