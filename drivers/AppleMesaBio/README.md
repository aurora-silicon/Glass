# Apple Touch ID biometric driver

Windows Biometric Framework (WBDI) KMDF 1.33 driver (`0.1.26.3` in
`AppleMesaBio.inx`, binding `ACPI\NTAS00B0` and `ROOT\AppleMesaBio`) and
WinBio plug-in adapter set (`AppleMesaBioAdapter.dll`) for Apple Touch ID. The
kernel package ships the universal M1–M6 EL2-handoff backend (`AppleMesaBioJ804`,
`MESA_BIO_ENABLE_J804=1`), a hardware-independent stub backend for WBDI
bring-up (`MESA_BIO_ENABLE_J804=0`), and an optional standalone SEP backend
(`AppleMesaBioSep`, `MESA_BIO_ENABLE_SEP=1`) that compiles against `touchid/`.

## Status

- WBDI structures, capture-result codec, template index, enrollment state,
  presence/wake behavior, deletion policy, J804 protocol/ACPI `_DSD` parsers,
  SoC sleep decisions, and stub backend are host-tested.
- SoC sleep participation is **enabled by default** whenever Aura advertises
  standby sleep (`HV_AURA_CAP_STANDBY_SLEEP` via `AppleSocSleepShouldEnable()`
  in `AppleMesaBioSleep.c`, PR #410), and can be overridden with the `SocSleep`
  DWORD in the driver key (`0` off, `1` on).
- ARM64 kernel backends compile and link at `/W4 /WX` with `/INTEGRITYCHECK`.
- Universal Apple Silicon M1–M6 Touch ID support via EL2 handoff flags
  (`MESA_J804_FLAG_SENSOR_R3`, `MESA_J804_FLAG_SPI_MODE2`,
  `MESA_J804_FLAG_COLD_BOOT`, `MESA_J804_FLAG_SEPOS13`) and per-board
  calibration (`mesacal-<board>.bin` / `msrk-<board>.bin` under
  `%SystemRoot%\System32\drivers\aurora-firmware\apple\`):
  - `AppleMesaBioJ804.c` queries ACPI `_DSD` `"ntasp,board"` first (preserving
    full 5-character board names such as `j516c`, `j514s`, `j616c`) before
    falling back to the 4-character EL2 handoff `board_tag` (e.g. `j813`,
    `j704`, `j804`), failing closed if absent.
  - Supports both Mesa R3 (`0x3352`, SPI Mode 1 or Mode 2, Variant5 and Sepos13
    / M1 cold-boot SEP) and Mesa V3 (`0x3356`, SPI Mode 2, nonce session + MSRK).
  - For J704 (MacBook Pro M5 / `Mac17,2`, Mesa V3), run
    `tools/extract-j704-mesa-calibration.py` on macOS (sudo-free, PR #449) to
    validate live J704 Mesa V3 identity, verify/reseal standalone IMG4 factory
    records against `seal-*` and `trustobject-*` into combined FDR3 DER wire
    format (`comb { fdrd, secb }`), and emit `msrk-j704.bin` and
    `mesacal-j704.bin`.
- Live Windows Hello enrollment, unlock after restart, and finger removal/re-add
  are hardware-verified on J813 (M5, V3), J514s (M3 Pro, R3), J516c (M3 Max,
  R3), and J804 (M6, V3). Multi-finger/multi-account and M1 cold-boot
  qualification are ongoing.
- `AppleMesaBioAdapter.dll` (ARM64 WinBio Sensor/Engine/Storage plug-ins with
  `/INTEGRITYCHECK`) is cross-compiled on macOS via `llvm-mingw` and its ABI is
  verified against the Windows SDK headers.

## Security model

Template and identity operations are enclave-first, index-second. A failed
enclave operation never produces a successful match or removes only the local
record. Presence indicates a touch, never an authentication result. Wake is
advertised only when the active backend supports presence callbacks.

### Host state and its protection

Templates stay in the Secure Enclave. To restore them after a restart, the
J804-family backend keeps this under `%SystemRoot%\ServiceState\AppleMesaBio`:
the identity keybag (`keybag.bin`), the master, owner and user catacombs, the
lockout state, the WinBio index, and saved copies of xART records before a
guarded rewrite. The folder has a protected DACL with a single SYSTEM
full-control ACE. Every write goes to a write-through temp file that is then
renamed over the target.

The 32-byte identity-keybag secret is stored in `keybag.bin` **in plaintext**.
While Windows runs, only the SYSTEM ACL protects it. Offline, nothing protects
it unless the system volume is encrypted (BitLocker). Sealing it to the machine
(DPAPI-NG or the TPM) is open work.

### xART writes

Enrolment and catacomb persistence write to the xART store shared with
macOS, so guarded writes are on by default. When `Parameters\XartGuardLevel` is
unset (or `0xFFFFFFFF`), warm-attach M2–M6 boards default to guard level `1`
(the minimum on Variant5; `2` also blocks root writes), keeping every record
another OS created read-only, while M1 cold-boot SEP boards (`T8103`/`T6000`/
`T6001`) default to `0` (matching Aurora Linux `profile.rs`). The one exception
at level `1`, matching Linux `xart_guard`, covers existing keybag policy
records: one rewrite per boot while a keybag is created or designated, and up
to three during keybag set-up. Each one is backed up before it is written.
`Parameters\XartWrites` is the master switch (absent or non-zero enables
guarded writes; `0` makes the store strictly read-only, and the INF writes `1`
without clobbering), and setting `Parameters\XartReadOnly` to `1` also forces
strictly read-only mode (enrolment then fails).

The adapters' bring-up trace is compiled in only with `-DMESA_ADAPTER_TRACE`.

The simulated-finger control surface is privileged and is refused by the
hardware backends. It exists only to exercise WBDI match, retry, lockout,
enrollment, and wake flows before hardware is available.

### SoC sleep

Where Aura advertises standby sleep (`HV_AURA_CAP_STANDBY_SLEEP`), the driver
participates by default; the DWORD `SocSleep` in the driver key overrides Aura
(`0` turns it off, `1` forces it on). While the display is off and no enrolment
or post-S4 re-attach is open, it puts a waiting match capture aside, switches
the sensor off, waits until the enclave's mailbox stays empty, and gives its
vote to the gate in `include/AppleSocSleepGate.h`. When the display comes on,
or a request needs the enclave, it takes the vote back, calibrates the sensor
again, and starts the capture that was put aside. Touch does not wake the
machine meanwhile.

Aura must be built with `WINDOWS_TOUCHID=1` to put the enclave to sleep. The
device key value `AppleMesaBioSleepV1` counts what happened.

## Hardware gates and open limitations

- **Per-Mac calibration staging:** Factory calibration (`mesacal-<board>.bin`,
  and `msrk-<board>.bin` on Mesa V3 boards) is unit-specific and never stored in
  this repository; it must be extracted from the machine's own macOS
  installation (e.g. via `tools/extract-j704-mesa-calibration.py` on J704) and
  staged under `%SystemRoot%\System32\drivers\aurora-firmware\apple\`.
- **Keybag sealing:** Sealing `keybag.bin` to the machine with DPAPI-NG or the
  TPM remains open work.
- **Optional standalone `AppleMesaBioSep` backend (`MESA_BIO_ENABLE_SEP=1`):**
  Not shipped in the default package; the shipping universal `AppleMesaBioJ804`
  backend receives its `dart-sep` SID 0 DMA arena, `J8XART` HVC, SPI2, and Mesa
  GPIO routing through Aura's EL2 handoff. Any future standalone non-handoff
  use of `AppleMesaBioSep` still requires explicit `dart-sep` DMA policy and
  direct platform interrupt/GPIO ownership.
- **Enhanced Sign-in Security (ESS):** Requires a Microsoft-signed VTL1
  secure-device package and is outside the current driver.

## Layout

- `AppleMesaBio.c`, `.h`, `.inx`, `.vcxproj`: WBDI/KMDF package and request
  dispatch.
- `AppleMesaBioBackend.h`, `AppleMesaBioProtocol.h`, `AppleMesaBioWbdi.h`:
  backend vtable, wire protocol constants, and pinned WBDI ABI.
- `AppleMesaBioCore.c`, `.h`: portable capture, identity, index, and enrollment
  state.
- `AppleMesaBioJ804.c`, `.h`: universal M1–M6 EL2-handoff SEP/Mesa backend
  (ACPI `_DSD` `"ntasp,board"` / `board_tag` firmware lookup, R3/V3 SPI2
  sensor, SBIO/mailbox).
- `AppleMesaBioJ804Proto.c`, `.h`: portable handoff, SBIO, and ACPI `_DSD`
  protocol codecs.
- `AppleMesaBioJ804Keystore.c`: `%SystemRoot%\ServiceState\AppleMesaBio`
  SYSTEM-ACL atomic keystore and catacomb persistence.
- `AppleMesaBioJ804Xart.c`, `.h`: guarded xART store access over `J8XART` HVC.
- `AppleMesaBioSleepCore.c`, `.h`: portable SoC sleep state-machine decisions.
- `AppleMesaBioSleep.c`: `AppleSocSleepGate` integration, display-state
  callback, and timers.
- `AppleMesaBioStub.c`: hardware-independent stub backend.
- `AppleMesaBioSep.c`, `.h`, `AppleMesaBioPlat.c`, `.h`: optional standalone
  `touchid/` SEP/SBIO and platform glue (`MESA_BIO_ENABLE_SEP=1`).
- `adapters/`: `AdapterCommon.c`, `SensorAdapter.c`, `EngineAdapter.c`,
  `StorageAdapter.c`, `AppleMesaBioAdapter.{h,def,vcxproj}`.
- `tests/`: `AppleMesaBioCoreTests.c`, `AppleMesaBioJ804Tests.c`,
  `AppleMesaBioSleepCoreTests.c`, `WbdiAbiCheck.c`, `run-host-tests.sh`.
- `build-macos.sh`, `build.sh`, `Build-Arm64.ps1`: macOS cross-build and
  Windows build scripts.

## Build and test

```sh
drivers/AppleMesaBio/tests/run-host-tests.sh
drivers/AppleMesaBio/build-macos.sh
# or:
tools/driver build mesa-bio
```

Root-enumerated stub testing must never be confused with hardware or biometric
security qualification.
