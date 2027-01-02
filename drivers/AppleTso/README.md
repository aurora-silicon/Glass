# AppleTso

WDM ARM64 kernel driver (`AppleTso.sys`) and user-mode toolchain for Apple
Silicon hardware Total Store Order (TSO) control, ARM64 ISA system-register
auditing, and automatic refcounted hardware TSO + Windows 11 Prism barrier-free
x86/x64 emulation orchestration.

## Overview

Apple Silicon cores implementing `AIDR_EL1[9]` support toggling hardware x86
TSO memory ordering via `ACTLR_EL1[1]`. `AppleTso.sys` enables hardware TSO on
demand so x86/x64 applications running under Windows 11 Prism with the
`ARM64SINGLECORESPECIFIC` compatibility layer (or managed `BarriersOverride =
0x90010001`) execute without software load/store memory barriers while
preserving full x86-64 memory-model safety across multiple physical cores:

- **Refcounted TSO state machine (`AppleTsoState.h`):** Pure-C11 state machine
  tracking `ManualPin`, per-handle `HandleSessions` (automatically released by
  `IRP_MJ_CLEANUP` if a launcher crashes or is killed), and `AutoSessions` (up
  to `512` tracked PIDs detected via `AppCompatFlags\Layers`
  `ARM64SINGLECORESPECIFIC` or the kernel image-load watcher for Prism JIT DLLs
  `xtajit64se.dll`, `xtajit64.dll`, `xtajit.dll`, `xtajitse.dll`), with a
  fail-safe `AutoTableOverflow` latch that keeps TSO enabled if the PID table
  overflows.
- **Sleep-gate integration:** Participates in `include/AppleSocSleepGate.h` /
  power callbacks so `ACTLR_EL1.TSOEN` stays coherent across sleep/wake.
- **Non-PnP service driver:** `AppleTso` has **no `.inx` file**; `build-macos.sh`
  builds a standalone WDM `.sys` (`KMDF_MODEL = wdm`, `KMDF_INTEGRITY_CHECK = 1`).

## Supported SoCs

Works uniformly across all Apple Silicon SoCs implementing `AIDR_EL1[9]` and
`ACTLR_EL1[1]` (`M1` through `M6`).

## Device Surface & Layout

- **Device path (`include/AppleTsoIoctl.h`):** `\\.\AppleTso` (`FILE_DEVICE_APPLE_TSO = 0x8350`)
  - `IOCTL_APPLE_TSO_QUERY` (`0x800`): Per-CPU snapshot of `MIDR`, `MPIDR`, `AIDR`, `ACTLR`, `SCTLR`, and `ID_AA64{PFR,ISAR,MMFR}*`.
  - `IOCTL_APPLE_TSO_SET_TSO` (`0x801`): Manual override (`on`/`off`, optional CPU mask).
  - `IOCTL_APPLE_TSO_SESSION_ACQUIRE` (`0x802`) / `SESSION_RELEASE` (`0x803`): Unelevated (`GENERIC_READ`) handle-bound TSO session.
  - `IOCTL_APPLE_TSO_GET_STATE` (`0x804`): Refcount, transition, and watcher telemetry.
  - `IOCTL_APPLE_TSO_SET_CONFIG` (`0x805`): Admin-only (`FILE_WRITE_ACCESS`) toggle for the automatic process watcher.
- **Kernel files:** `AppleTso.c`, `AppleTsoState.h`.
- **User-mode tools (`tools/`):**
  - `tso-ctl.cpp`: Query ISA/status, toggle manual TSO or auto-watch (`query`, `status`, `on`, `off`, `auto <on|off>`, `wfi-check`, `pf`).
  - `tso-run.cpp`: Unelevated launcher that holds a handle-bound TSO session and starts an x86/x64 executable with `__COMPAT_LAYER=ARM64SINGLECORESPECIFIC` (also `--register` / `--unregister`).
  - `tso-litmus.cpp`: Native ARM64 and x64 Message Passing (MP) / Store Buffering (SB) litmus test.
  - `x64-tso-safety.cpp`: Multi-core x86-64 `LOCK` atomicity, Dekker/MFENCE, and MP safety verifier.
  - `prism-bench.cpp`: Native ARM64 vs x64-under-Prism benchmark suite.
- **Tests:** `tests/test_state.c`.

## Build & Test

```sh
# Cross-build AppleTso.sys on macOS:
tools/driver build tso
# or: drivers/AppleTso/build-macos.sh

# Run host state-machine & token-matcher tests (plain + Clang ASan/UBSan):
tools/driver test tso
# or: drivers/AppleTso/tests/run-host-tests.sh
```
