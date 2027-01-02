# AppleUsb4Net

NDIS 6.30 Ethernet miniport driver (`AppleUsb4Net.sys`) and root-device
installer (`install-usb4net.exe`) implementing USB4 / ThunderboltIP
(`USB4NET`) point-to-point networking over
[`AppleUsb4.sys`](../AppleUsb4/README.md) at up to 80 Gbps (Thunderbolt 5
Gen4; natively interoperable with macOS Thunderbolt Bridge and Linux
`thunderbolt-net`).

## Overview

- **Direct kernel binding (`AppleUsb4NetBinding.h`):** Attaches to
  `\Device\AppleUsb4` via
  [`common/pnp/AppleDeviceHandle.h`](../../common/pnp/AppleDeviceHandle.h) and
  obtains the direct-call kernel interface (`APPLE_USB4_NET_INTERFACE`) via
  `IOCTL_APPLE_USB4_NET_GET_IFACE`, pushing the NDIS-cached MAC address so
  `TBIP_LOGIN_RESPONSE` stays aligned.
- **Zero-reboot live updates & lock-free packet path:** Protects function
  pointers into `AppleUsb4.sys` with `EX_RUNDOWN_REF` so TX/RX calls execute up
  to `DISPATCH_LEVEL`, while `Usb4NetBindingLetGo` drains in-flight calls and
  closes the handle immediately on `DEVICEQUERYREMOVE` so `AppleUsb4.sys` can
  be updated live without rebooting (`N1`–`N11` failure modes in
  `AppleUsb4NetBinding.h`).
- **Data path (`AppleUsb4Net.c`):** Transfers Ethernet frames (`MTU = 1500`)
  directly across `AppleUsb4`'s ACIO NHI Data Ring 1 (`64 KiB` super-buffers,
  512-slot RX pool, batch RX up to 64 NBLs) with `USB4NET_LINK_WATCH` recovery
  if `AppleUsb4` restarts while the display is off.

## Hardware / ACPI IDs & INF Contract

From `AppleUsb4Net.inx`:

- **DriverVer:** `01/01/2027,1.0.0.6` (`PnpLockdown = 1`, `KMDF_INTEGRITY_CHECK = 1`)
- **Class / StartType:** `Net` (`{4d36e972-e325-11ce-bfc1-08002be10318}`) / `StartType = 3` (`LoadOrderGroup = NDIS`, WDM + `ndis.lib`)
- **Hardware ID:** `ROOT\AURORA_USB4NET` (software-enumerated root devnode; pairs with any M3–M6 Mac running `AppleUsb4.sys`)
- **NDIS Media:** `IF_TYPE_ETHERNET_CSMACD` (`6`), `NdisMedium802_3`, `Characteristics = 0x81` (`NCF_VIRTUAL | NCF_HAS_UI`)

## Architecture / Layout

- `AppleUsb4Net.c`: NDIS 6.30 miniport registration, OID/link management, RX/TX rings, and link-watch worker.
- `AppleUsb4NetBinding.h`: Rundown-protected kernel binding and link-watch logic.
- `install-usb4net.c`: CLI helper (`install-usb4net.exe`) that creates the `ROOT\AURORA_USB4NET` devnode and installs `AppleUsb4Net.inf`.
- `tests/AppleUsb4NetBindingTests.c`: Multi-threaded host test suite running `AppleUsb4NetBinding.h` against `common/pnp/tests/SimulatedPnp.h`.

## Build & Test

```sh
# Cross-build AppleUsb4Net.sys, AppleUsb4Net.inf, and install-usb4net.exe:
tools/driver build usb4-net
# or: drivers/AppleUsb4Net/build-macos.sh

# Run host tests (plain + Clang ASan/UBSan + ThreadSanitizer):
tools/driver test usb4-net
# (also aliased as: tools/driver test usb4net)
# or: drivers/AppleUsb4Net/tests/run-host-tests.sh
```

## Related Docs

- [`drivers/AppleUsb4/README.md`](../AppleUsb4/README.md) — Underlying USB4 / Thunderbolt connection manager and NHI transport
- [`common/README.md`](../../common/README.md) — Shared `common/pnp` live-update handle helper
