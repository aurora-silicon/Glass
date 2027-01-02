# Apple SMC Shared Transport Library and Standalone Read-Only Diagnostic Driver

ARM64 KMDF read-only diagnostic driver (`AppleSmc.sys`, `DriverVer
07/29/2026,0.2.0.0`) plus the shared, host-tested SMC-over-RTKit protocol and
session cores for Apple Silicon's System Management Controller. This directory
serves two consumers:

- **`AppleSmc.sys`** (`ACPI\NTAS0032`): a standalone **read-only** diagnostic
  driver exposing `AppleSmcIoctl.h` (`GET_STATUS`, `READ_KEY`, `GET_KEY_INFO`,
  `GET_KEY_BY_INDEX`) on `GUID_DEVINTERFACE_APPLE_SMC`, staged on demand for
  isolated read-only bring-up checks.
- **[`../AppleSmcGpio`](../AppleSmcGpio/README.md)** (`ACPI\NTAS0052`): the
  shipping production M1–M6 SMC and GpioClx driver. It compiles
  `AppleSmcCore.c` and `AppleSmcSessionCore.c` from this directory (together
  with [`../AppleRtkit`](../AppleRtkit/README.md) `AppleAscCore.c` and
  `AppleRtkitCore.c`), while using its own `AppleSmcGpioHw.c` for MMIO binding
  (which adds 3-window ASCWrap-v8 post-office support on T8152/M6 alongside
  legacy 2-window ASCWrap-v4).

The two ACPI devices describe the same SMC mailbox hardware and are **mutually
exclusive**: exactly one may be published per firmware build. Shipping Mu
builds publish only `\_SB.SMCG` (`ACPI\NTAS0052`), and all production SMC
consumers (`AppleSmcBattery`, `AppleSmcButtons`, `AppleSmcSensors`,
`AppleCpuFreqPep`, `AppleTypeC`, `AppleMtpHid`, `AppleAgxWddm`) talk to
`AppleSmcGpio` through [`common/smc/AppleSmcClient.h`](../../common/smc/AppleSmcClient.h).

## Status

- **`AppleSmcCore.{c,h}` and `AppleSmcSessionCore.{c,h}`**: host-tested and
  **production-proven across M1–M6** as the shared transport engine compiled
  into `AppleSmcGpio.sys`.
- **`AppleSmc.sys` (`ACPI\NTAS0032`)**: cross-compiled, signed, and staged on
  demand by `tools/driver package smc-gpio` as an optional read-only diagnostic
  image; not used on shipping firmware profiles.

## Layered Modules

- **`AppleSmcCore.c/.h`** — message/key codec, ported from Aura (inherited
  Asahi m1n1) `src/smc.c` (MIT). Covers field masks, message types, ID
  sequencing, `INITIALIZE` / `WRITE_KEY` / `READ_KEY` / `GET_KEY_BY_INDEX` /
  `GET_KEY_INFO` builders, result parsing, and 4CC key encoding, cross-checked
  against Linux `drivers/mfd/macsmc.c`. Host-tested (`tests/AppleSmcCoreTests.c`).
- **`AppleSmcSessionCore.c/.h`** — the SMC-flavoured RTKit session:
  IOP INIT, HELLO `[11, 12]`, multi-message EPMAP with acknowledgements,
  system-endpoint starts, IOP/AP power-on, strict SRAM buffer validation
  (coprocessor buffers must lie inside the SRAM aperture), endpoint `0x20`
  start, `SMC_INITIALIZE` shared-memory capture, bounded command engine,
  live-update session takeover when the SMC was already booted (failure modes
  `A1`–`A11`), and SMC OSLog cool-down request parsing (`H1`–`H6`). Composes
  `../AppleRtkit/AppleAscCore` and `AppleRtkitCore`. Host-tested
  (`tests/AppleSmcSessionCoreTests.c`).
- **`AppleSmcHw.c/.h`** — 2-window ASCWrap-v4 KMDF MMIO binding used **only** by
  standalone `AppleSmc.sys` (`AppleSmcGpio.sys` compiles its own
  `AppleSmcGpioHw.c/.h`). Never stops or sleeps the coprocessor: the SMC is the
  system PMU.
- **`AppleSmc.c/.h` + `AppleSmcIoctl.h`** — the `ACPI\NTAS0032` KMDF driver:
  fail-closed `_CRS` check in `PrepareHardware`, session boot in `D0Entry`, and
  a power-managed sequential queue serving `IOCTL_APPLE_SMC_GET_STATUS`
  (`0x800`), `IOCTL_APPLE_SMC_READ_KEY` (`0x801`),
  `IOCTL_APPLE_SMC_GET_KEY_INFO` (`0x802`), and
  `IOCTL_APPLE_SMC_GET_KEY_BY_INDEX` (`0x803`) on `GUID_DEVINTERFACE_APPLE_SMC`.
  **There is no write IOCTL in `AppleSmc.sys`.**

## Build and Tests

Run the codec and session host test suites (strict C11 warnings + Clang
ASan/UBSan):

```sh
sh drivers/AppleSmc/tests/run-host-tests.sh
```

Cross-build or package on macOS:

```sh
drivers/AppleSmc/build-macos.sh        # ARM64 cross-build (AppleSmc.sys)
tools/driver package smc-gpio          # builds/signs AppleSmcGpio + AppleSmc packages
```

`AppleSmc.vcxproj` and `Build-Arm64.ps1` are the Windows WDK/MSBuild
equivalents.

## Provenance and License

`AppleSmcCore` and the session protocol are ported from the MIT-licensed Aura
(`src/smc.c`, `src/rtkit.c`, `proxyclient/aura/fw/smc.py`), cross-checked
against Linux `drivers/mfd/macsmc.c`. All code in this directory is MIT.
