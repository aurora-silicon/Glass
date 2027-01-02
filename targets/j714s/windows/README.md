# M5 Pro J714s Windows Bring-Up

The MacBook Pro 14-inch (M5 Pro, `j714s` / `T6050`, `Mac17,9`, Board-ID `0x08`)
uses the canonical unified driver tree under [`drivers/`](../../../drivers/),
built through [`tools/driver`](../../../tools/driver). The historical per-target
driver fork under `targets/j714s/windows/drivers/` has been retired after
porting its remaining T6050 deltas (AIC3 V2m MSI bank `[1824, 1856)` in
`AppleAic` / `AicHal` and the `AppleSerial` WDF `PendingReadLock` cancel-race
fix) into canonical `drivers/`.

Machine metadata, CPU bin layout, NVMe/SART4 parameters, Mu firmware descriptor,
and a historical bring-up driver list live in
[`targets/j714s/target.json`](../target.json) (schema `aurora.target.j714s.v1`,
not loaded by `abg`). The canonical buildable SKU driver set lives in
[`tools/profiles/`](../../../tools/profiles/) — note that `target.json` has
drifted from `tools/profiles/families.json`: `target.json` still lists
`AppleMcaAudio` even though `t6050` uses `audio-aop` (`AppleAopAudio` without
`AppleMcaAudio`), and omits `AppleJpeg`, `AppleProRes`, and `AppleScaler`
(included via `media-accel` in `tools/profiles/`).

## Build

All J714s drivers are built from canonical `drivers/` using
[`tools/driver`](../../../tools/driver) against the pinned ARM64 WDK/SDK
(`10.0.26100.6584`, KMDF `1.33`, NetAdapterCx `2.5`). Set
`AURORA_ASAHI_WORKSPACE` (or `WDK_ROOT` and `SDK_ROOT`), then run:

```sh
# Full 34-driver J714s SKU profile (recommended; inspect with `python3 tools/driver profile show j714s`):
python3 tools/driver profile build j714s --jobs 8

# Or minimal 11-target baseline subset:
OUT_DIR=/path/to/output targets/j714s/windows/build.sh all
```

You can also invoke `python3 tools/driver build <target>` and
`python3 tools/driver test all` directly from the repository root (see
`python3 tools/driver list` for all supported build, package, verify, and host
test targets).

These builds are unsigned unless packaged with `tools/driver package <target>`.
No proprietary firmware, signing keys, Windows images, or private network
configurations are included in this repository.

## Canonical T6050 Support & Qualification Notes

- **Interrupts (`AicHal` / `AppleAic`):** Canonical AIC3 CSRT (`t6050` /
  `t6050-j714s` profiles, `nr_irq = 3104`, 4 aliases) plus the T6050 PCIe V2m
  MSI bank `[1824, 1856)` (`msi-address = 0xfffff000`).
- **Storage (`AppleNvme`):** Canonical `ACPI\NTAS2004` ANS2 + SART4 driver.
- **Input, Power & SMC (`AppleMtpHid`, `AppleSmc*`, `AppleKbdBacklight`, `AppleCpuFreqPep`):**
  Canonical `ACPI\NTAS0050`–`NTAS0054` drivers and binned T6050
  `AppleCpuFreqPep` DVFS support.
- **USB-C / USB4 (`AppleTypeC`, `AppleUsb4`):** Canonical T6050 combo-PHY and
  USB4 Gen4 (Thunderbolt 5, 80 Gbps) support.
- **Wireless (`AppleCentauriBus`, `AppleCentauriWifi`, `AppleCentauriBluetooth`):**
  Canonical N1 drivers under `drivers/AppleCentauri*`. Redacted N1 bring-up
  receipt hashes from the initial J714s qualification run are retained in
  [`n1-qualification.json`](n1-qualification.json).
- **Display & GPU (`AppleAgxWddm`):** Canonical `ACPI\AURA6050` / `AURA6051` /
  `AURA6052` and generic `ACPI\AURAAGX0` bindings share the consolidated
  `[AppleAgxWddm_Unified_Device]` INF section with live-ADT profile selection.
