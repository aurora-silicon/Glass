<!-- SPDX-License-Identifier: MIT -->
# Mac SKU Build Profiles

Glass ships declarative Apple Silicon Mac SKU profiles under
[`tools/profiles/`](../tools/profiles/) so users and automation can inspect or
cross-build the exact ARM64 driver set for any Apple Silicon Mac in a single
command.

## Quick Start

```sh
# List all Apple Silicon Mac SKU profiles (M1–M6 + A18 Pro)
tools/driver profile list
tools/driver profile list --soc M5
tools/driver profile list --soc T6031 --json

# Inspect a specific Mac SKU (case-insensitive board ID or alias)
tools/driver profile show j516c
tools/driver profile show mbp16-m3max --json
tools/driver profile show j813

# Preview the exact cross-build plan (no WDK required)
tools/driver profile build j516c --dry-run --jobs 8

# Cross-build the complete ARM64 driver set in parallel on macOS
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/driver profile build j516c --jobs 8

# Cross-build into a custom output directory or rebuild a subset
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/driver profile build j813 --jobs 8 --out build/my-j813

AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/driver profile build j813 --only centauri-hfp-audio,dp-audio,usb4-net,uasp --jobs 4

# Batch embed-sign PEs, generate .cat catalogs (single WinPE QEMU or local makecat pass),
# and verify every built driver package for a SKU (or across arbitrary directories)
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/driver profile sign j813 --build-root build/profiles/j813 --output-dir build/signed-j813

AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/driver sign --packages-dir build/my-drivers --output-dir build/signed-drivers
```

### Build Outputs, Signing & Failure Handling

- Outputs land in `build/profiles/<sku>/<driver>/` (or `<--out>/<driver>/`),
  isolated per driver so parallel builds never collide.
- Per-driver logs are captured in `<out>/logs/<driver>.log`.
- A machine-readable receipt with per-driver timings and artifact SHA-256
  digests is written to `<out>/profile-build-summary.json`.
- Builds fail fast on the first failing driver by default; pass `--keep-going`
  to finish all remaining drivers.
- **`tools/driver profile sign <sku>`** and **`tools/driver sign`** wrap
  `tools/internal/driver/batch-sign-and-catalog.py`: they embed-sign all PE
  binaries on macOS via `osslsigncode`, generate unsigned `.cat` catalogs in a
  single WinPE QEMU pass (or `--backend local-makecat`) without ever copying
  private keys into the guest image, sign the `.cat` files on macOS, and verify
  catalog hashes via `verify-catalog-hashes.py` (pass `--only <slugs>` or
  `--backend plan-only` to inspect the plan).
- An ARM64 **`llvm-mingw` toolchain** is required for **all M2–M6 SKUs**
  (laptops, desktops, and M3/M4 iMacs) via the `media-accel` trait — `avd`
  (`AuroraVideoDecMft.dll`), `ave` (`AuroraVideoEncMft.dll`), and `jpeg`
  (`AuroraJpegWic.dll`) — as well as all laptop SKUs via `mesa-bio`
  (`AppleMesaBioAdapter.dll`) and optionally `isp` (`AuroraCameraMft.dll` when
  `aarch64-w64-mingw32-clang` is present). Configure `AURORA_LLVM_MINGW_BIN`
  or `MINGW_SYSROOT` (defaulting to
  `$AURORA_ASAHI_WORKSPACE/deps/llvm-mingw-20261104/opt/aarch64-w64-mingw32`).

## Declarative Inheritance Schema

Profiles live in two JSON files with zero driver-list duplication:

1. [`tools/profiles/families.json`](../tools/profiles/families.json) defines:
   - **`base`**: universal drivers common to every Apple Silicon Mac (`aic-hal`,
     `nvme`, `agx-wddm`, `pmp`, `cpufreq-pep`, `tso`, `smc-gpio`, `smc-sensors`,
     `smc-buttons`, `sep-attest`, `serial`, `display-ext`, `display-ext-idd`,
     `dp-audio`, `uasp`).
   - **`form_factors`**: chassis-specific defaults (`laptop` adds `smc-battery`,
     `kbd-backlight`, `mesa-bio`; `imac` and `desktop` omit battery, Touch ID,
     and internal input).
   - **`traits`**: reusable hardware capability groups (`wireless-bcm`,
     `wireless-centauri`, `wireless-none`, `input-spi3`, `input-mtp`,
     `audio-mca`, `audio-mca-aop`, `audio-aop`, `camera-sensors`, `usb4`,
     `sdxc`, `media-accel`).
   - **`soc_families`**: SoC-level defaults (`t8103` through `t8152`, including
     `t8140` A18 Pro) and paired Aura EL2 build hints.
2. [`tools/profiles/skus.json`](../tools/profiles/skus.json) maps each Mac
   board ID (`j313`, `j414s`, `j516c`, `j616c`, `j700`, `j704`, `j773g`,
   `j804`, `j813`, `j873g`, etc.) to its `family`, `form_factor`, `status`,
   optional `traits` / `exclude_traits` / `exclude_drivers` overrides, aliases,
   and paired `mu_target`.

### Windows installer plan

Run `tools/driver profile show --json -- j813` to inspect a resolved plan.
Version 1 uses `installer_plan_version` and four ordered lists of driver IDs.
The installer stages `installer_storage_drivers` and `installer_halext_drivers`
separately for WinPE, installs `installer_oobe_drivers` during setup and defers
`installer_post_setup_drivers` until after setup. The storage binding comes
from `nvme_storage_service`, `nvme_storage_id` and `nvme_boot_sart`.

Edit `installer_driver_stages` in `families.json` to change placement. Each
selected driver must occur in exactly one stage. The signer and installer
both expand each ID through `installer_packages`. A normal ID yields one
package directory. The `installer_package_groups` entry for
`centauri-wireless` yields the bus, Wi-Fi and Bluetooth packages in order.
The separate HFP driver has its own stage assignment.

### Notable Per-SKU Hardware Splits

- **Same SoC, different wireless:** `j813` / `j815` (M5 MacBook Air, `T8142`)
  use Apple N1 (`centauri-wireless` + `centauri-hfp-audio`), while `j704` (M5
  MacBook Pro 14", same `T8142`) overrides to Broadcom BCM4388 (`dart`,
  `bcm-wifi`, `bcm-bluetooth`) plus `sdhost`.
- **MacBook Neo (`j700`, A18 Pro / `T8140`):** Uses a MediaTek wireless radio
  (no Broadcom or Centauri Glass driver yet), has no USB4 or keyboard backlight,
  and inherits AOP audio, MTP input, and Touch ID.
- **Desktops & iMacs:** Mac mini, Mac Studio, Mac Pro, and M1/M3/M4 iMacs
  (`j456`/`j457`, `j433`/`j434`, `j623`/`j624`) omit battery, Touch ID, and
  internal keyboard/trackpad; Mac Studio includes `sdhost` (front SDXC slot);
  M3 and M4 iMacs include `isp` and `aop-sensors` via `imac_traits` (M1 iMacs
  omit them).
- **Canonical SMC hub:** Every SKU uses `smc-gpio` (`ACPI\NTAS0052`) and never
  the mutually-exclusive read-only diagnostic `smc` (`ACPI\NTAS0032`).

## Adding a New Mac SKU

Add one ~7-line entry to [`tools/profiles/skus.json`](../tools/profiles/skus.json)
(and a new SoC family in `families.json` only if it introduces a new die):

```json
{
  "sku": "j999s",
  "name": "MacBook Pro (14-inch, Example)",
  "family": "t8152",
  "form_factor": "laptop",
  "status": "untested",
  "traits": ["sdxc"],
  "mu_target": "j999s",
  "aliases": ["mbp14-example"]
}
```

Then validate the catalog:

```sh
python3 -m pytest tests/test_mac_sku_profiles.py
tools/driver profile show j999s
tools/driver profile build j999s --dry-run
```
