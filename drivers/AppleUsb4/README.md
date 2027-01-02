# Apple USB4 / Thunderbolt Host Router Driver

ARM64 KMDF driver (`AppleUsb4.sys`, `DriverVer 01/01/2027,1.1.8.9`) and
host-tested portable cores for Apple Silicon's ACIO/USB4/Thunderbolt host
router, ASC v4 RTKit coprocessor, DART v2.x IOMMU, and Connection Manager
across M3–M6 SoCs.

## Why a Platform Driver Is Required

Windows' inbox USB4 stack expects a PCI-enumerated, specification-compatible
NHI. Apple's host router is SoC MMIO behind an Apple DART, uses generation-
specific ring and interrupt layouts, requires an RTKit coprocessor and PHY
bring-up, and consumes vendor-specific cable information. These differences
cannot be described by an INF alone.

## Hardware IDs and Supported SoCs

`AppleUsb4.inx` binds `\_SB.USB4` via:

- `ACPI\AURAUSB4`
- `ACPI\AURA8159`
- `ACPI\AURA6039`

SoC profiles are selected at runtime from Mu's CRC32-verified `'AUCT'` handoff
table (`AppleUsb4ProfileCore.h`, `AppleUsb4.c`). Unrecognized chip IDs **fail
closed** instead of silently aliasing to `T6031` or `T8142` PMGR/CIO-reset/LSTX
layouts.

| Chip ID | SoC | Profile | Notes |
| --- | --- | --- | --- |
| `0x8122` | Apple M3 (`T8122`) | `AppleUsb4ProfileT6031` | ACIO v1 layout |
| `0x6030` | Apple M3 Pro (`T6030`) | `AppleUsb4ProfileT6030` | ACIO v1 layout |
| `0x6031` | Apple M3 Max (`T6031`) | `AppleUsb4ProfileT6031` | ACIO v1 layout |
| `0x6034` | Apple M3 Max (`T6034`) | `AppleUsb4ProfileT6031` | Shares `T6031` profile |
| `0x8132` | Apple M4 (`T8132`) | `T8142` or `T6031` | Selected by `AURA_USBC_HW_DESC_FLAG_ACIO_V1` |
| `0x6040` | Apple M4 Pro (`T6040`) | `T8142` or `T6031` | Selected by `AURA_USBC_HW_DESC_FLAG_ACIO_V1` |
| `0x6041` | Apple M4 Max (`T6041`) | `T8142` or `T6031` | Selected by `AURA_USBC_HW_DESC_FLAG_ACIO_V1` |
| `0x8142` | Apple M5 (`T8142`) | `AppleUsb4ProfileT8142` | ACIO v2 / DART v2.4 |
| `0x6050` | Apple M5 Pro (`T6050`) | `AppleUsb4ProfileT6050` | Thunderbolt 5 / Gen 4 (80 Gbps), 256-slot `PORT_RID2SID` |
| `0x6051` | Apple M5 Max (`T6051`) | `AppleUsb4ProfileT6050` | Shares `T6050` profile |
| `0x8152` | Apple M6 (`T8152`) | `AppleUsb4ProfileT8152` | `0x20`-stride PMGR layout (ports 0, 1, 3) |

## Shipped Capabilities

Zero proprietary tunables or firmware blobs are compiled into the driver: every
ACIO, NHI, DART, PCIe-adapter, router-AP-FW, and router DROM payload is loaded
at runtime from Mu's `'AUCT'` handoff table extracted from live iBoot ADT.

- **KMDF / INF / ACIO / RTKit / DART / NHI / DROM:** Full driver binding
  (`AppleUsb4.inx`, `AppleUsb4.c`), PMGR power sequencing, CIO reset, AOP GPIO
  LSTX mux control, ASC v4 RTKit boot, `dart-acio` page tables, NHI control and
  data rings, interrupts, router DROM section loading (`AURA_USBC_SEC_ACIO_DROM`),
  and cooperation with [`AppleTypeC`](../AppleTypeC/README.md) (`\Device\AppleTypeC`)
  for cable detection and `PIPEHANDLER` switching.
- **USB4 v1 & v2 / Thunderbolt 5 (up to 80 Gbps):** Lane bonding and speed
  negotiation across Gen 2 (20 Gbps), Gen 3 (40 Gbps), and Gen 4 / Thunderbolt 5
  (80 Gbps: 40 Gbps/lane × 2 lanes via `APPLE_CABLE_GEN4`,
  `LANE_CS0_SUP_SPEED_GEN4`, and USB4 v2 Extended Encapsulation), plus Depth-1
  and Depth-2 router enumeration.
- **TMU synchronization:** HiFi Bi-Directional TMU enablement
  (`Usb4EnableLinkTmuHiFiBi`) across host, Depth-1, and Depth-2 routers,
  including the Gen 4 (80 Gbps) `TMU_ADP_CS_6.DTS` pulse lock sequence required
  for DP packet delivery and Barlow Ridge links.
- **USB3 tunneling:** Type-5 hop activation (`AppleUsb4TunnelCore.{c,h}`) and
  `IOCTL_APPLE_TYPEC_SET_PIPE` coordination with `AppleTypeC`.
- **PCIe / eGPU tunneling (`dart-apciec` IOMMU + Resizable BAR):**
  `AppleUsb4PcieCore.{c,h}` manages `dart-apciec` (identity, strict, bypass,
  and disabled modes; 3-level and 4-level 16 KiB page tables; `PORT_RID2SID`
  programming including T6050's 256-slot table), ECAM bus/bridge/endpoint
  enumeration, and PCIe Resizable BAR (Extended Capability `0x0015`) for eGPUs.
- **DisplayPort tunneling:** `AppleUsb4DpCore.{c,h}` builds Depth-1 (6-hop) and
  Depth-2 (9-hop) Video + AUX TX/RX tunnel plans, manages Apple
  `atc{p}-dpin{0..3}` adapters, implements USB4 Section 10.6 Bandwidth
  Allocation Mode and Apple's SSC recovery offset (`1500`), and notifies
  `AppleTypeC` via `IOCTL_APPLE_TYPEC_DP_TUNNEL_NOTIFY`.
- **XDomain & ThunderboltIP / USB4NET:** Full XDomain discovery protocol (XDP)
  and ThunderboltIP login/data-plane support on Ring 1, with deterministic
  per-machine `LocalDomainUuid` and locally-administered per-port Ethernet MAC
  derivation from live ADT (`AppleUsb4IdentityCore.h`). Exposes a kernel-mode
  direct-call data plane (`APPLE_USB4_NET_INTERFACE` via
  `IOCTL_APPLE_USB4_NET_GET_IFACE`) consumed by `AppleUsb4Net`.

**Not implemented:** USB4 CLx link low-power states (CL0s/CL1/CL2).

## IOCTL Surface

Exposed on `\Device\AppleUsb4` (`\DosDevices\AppleUsb4` / `\\.\AppleUsb4`,
`FILE_DEVICE_APPLE_USB4 = 0x8159`, `METHOD_BUFFERED`, `FILE_ANY_ACCESS`),
defined in `AppleUsb4Ioctl.h`:

- `IOCTL_APPLE_USB4_GET_STATUS` (`0x800`): cached controller, policy, per-port
  link, tunnel, `dart-apciec` IOMMU, and eGPU Resizable BAR telemetry.
- `IOCTL_APPLE_USB4_START` (`0x801`) / `IOCTL_APPLE_USB4_STOP` (`0x802`) /
  `IOCTL_APPLE_USB4_QUIESCE` (`0x806`): port lifecycle and `AppleTypeC` quiesce.
- `IOCTL_APPLE_USB4_CFG_READ` (`0x803`) / `IOCTL_APPLE_USB4_CFG_WRITE` (`0x804`):
  direct router/adapter/path/counter configuration-space access.
- `IOCTL_APPLE_USB4_PROBE_LINK` (`0x805`): on-demand link/topology re-probe.
- `IOCTL_APPLE_USB4_GET_NET_STATUS` (`0x807`) / `IOCTL_APPLE_USB4_NET_GET_IFACE`
  (`0x808`): ThunderboltIP telemetry and `AppleUsb4Net` direct-call binding.
- `IOCTL_APPLE_USB4_APCIEC_DIAG` (`0x809`): `apciec` root-port, LTSSM, ECAM,
  and Depth-2 PCIe diagnostics.
- `IOCTL_APPLE_USB4_DP_SET_ACTIVE` (`0x80A`) / `IOCTL_APPLE_USB4_GET_DP_STATUS`
  (`0x80B`) / `IOCTL_APPLE_USB4_DP_DIAG` (`0x80C`): DP IN activation, DP tunnel
  status, and TMU/hop/counter diagnostics.

## Directory Layout

- `AppleUsb4.c`, `AppleUsb4.h`, `AppleUsb4.inx`: KMDF host-router driver and
  Universal DCH INF (`DriverVer 01/01/2027,1.1.8.9`).
- `AppleUsb4Ioctl.h`: IOCTL codes, telemetry structs, and
  `APPLE_USB4_NET_INTERFACE`.
- `AppleUsb4ProfileCore.h`: portable 11-SoC profile selector.
- `AppleUsb4IdentityCore.h`: portable live-ADT XDomain UUID and per-port MAC
  derivation.
- `AppleUsb4NhiCore.c`, `.h`: NHI ring geometry, descriptors, doorbells, PDFs,
  and interrupt mapping.
- `AppleUsb4AcioCore.c`, `.h`: ACIO bring-up/teardown sequencing, power-domain
  remapping, and Apple cable-info encoding.
- `AppleUsb4RouterCore.c`, `.h`: router configuration channel and capability
  walk.
- `AppleUsb4TunnelCore.c`, `.h`: Type-5 hop and USB3/PCIe tunnel activation.
- `AppleUsb4PcieCore.c`, `.h`: `dart-apciec` IOMMU page-table engine, ECAM
  enumeration, `PORT_RID2SID`, and PCIe Resizable BAR core.
- `AppleUsb4DpCore.c`, `.h`: DP tunnel hop planner, NFC credit math, bandwidth
  allocation, `dpin` mapping, and TMU register packing.
- `usb4-status.c`: Win32 CLI (`usb4-status.exe`) for status, link/PCIe/DP/net
  diagnostics, and config-space access.
- `build-macos.sh`: ARM64 KMDF + CLI cross-build (`KMDF_INTEGRITY_CHECK=1`).
- `tests/`: 6 host test suites (`AppleUsb4NhiCoreTests.c`,
  `AppleUsb4AcioCoreTests.c`, `AppleUsb4RouterTunnelCoreTests.c`,
  `AppleUsb4PcieCoreTests.c`, `AppleUsb4DpCoreTests.c`,
  `AppleUsb4ProfileTests.c`) and `run-host-tests.sh`.

## Sleep and Hibernation (failure model written before the change)

- U1: after S4, iBoot cold-boots the SoC, but the restored context still
  says `Powered`, `CioResetDone`, `RtkitActive`, `NhiActive` and
  `DartActive`. The first poll after D0Entry calls `RtkitDrainMailbox` and
  reads NHI rings on an ACIO block whose CIO reset was never deasserted on
  this boot. Touching RC/MBOX/NHI before CIO_RESET is a synchronous external
  abort.
- U2: `IOCTL_APPLE_USB4_GET_STATUS` reads `ACIO_M3_STAT` and the DART params
  while `RtkitActive`/`DartActive` are set. It hits the same unpowered
  blocks if it is asked between D0Exit and the next D0Entry.
- U3: with ports still running at D0Exit, the NHI and DART keep doing DMA
  while the hibernation image is written.
- U4: the poll work item calls AppleTypeC synchronously
  (`QueryTypecStatus`), and so does port stop (`SetTypecPipeTarget`). If
  AppleTypeC already went to D3 with a power-managed queue, the work item
  flush in D0Exit never returns and sleep hangs. AppleTypeC's queue is no
  longer power-managed (see its README, Q1-Q4). This side needs the same
  change for `IOCTL_APPLE_USB4_QUIESCE`, which comes from AppleTypeC.
- U5: if this queue is not power-managed, start, stop, quiesce, link probe
  and config-space requests can arrive out of D0, or before PrepareHardware.
  Each must check `Stopping` under `Lock`.
- U6: D0Exit stopping a port must not leave `ManualOverride` set, or the
  poll would not start the port again after resume.

The change:
- D0Exit for a sleep or hibernate D3 sets `Stopping`, stops the timer and
  flushes the poll work. Then, under `Lock`, it runs `AcioStopPort` (the
  same path a cable unplug takes) on every port not in `OFF`, while the
  hardware is still powered.
- On D0Entry every port is in `OFF`, and the poll brings USB4 back up from
  AppleTypeC's status the way it does at first boot.
- `Stopping` starts TRUE in DeviceAdd. The default queue is not
  power-managed. Requests that touch hardware fail with
  `STATUS_DEVICE_NOT_READY` while `Stopping`, and `GET_STATUS` answers from
  the cached values.

## Build and Test

Run all six host test suites (strict C11 warnings + Clang ASan/UBSan):

```sh
sh drivers/AppleUsb4/tests/run-host-tests.sh
```

Cross-build `AppleUsb4.sys`, `AppleUsb4.inf`, and `usb4-status.exe` on macOS:

```sh
drivers/AppleUsb4/build-macos.sh
# or via the unified helper:
tools/driver build usb4
tools/driver test usb4
```

Code is MIT-licensed.
