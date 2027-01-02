# AIC HAL extension

Windows ARM64 HAL extension (`1.0.0.9`) for native Apple Interrupt Controller
(AIC1 / AIC2 / AIC3) targets. Portable AIC1/AIC2/AIC3, Fast-IPI, line-state,
and dynamic kernel-resolution logic lives in [`../AppleAic`](../AppleAic);
this directory is the loadable Windows adapter and packaging project.

## Windows-visible contract

- **Binary & INF:** Produces `HalExtAppleInterruptController.dll` (and
  `HalExtAppleInterruptController.inf`, `Class=Computer`, `PnpLockdown=1`,
  `SignatureAttributes.HalExt` `HalExt=true`) for Windows installation
  compatibility; the repository component is named `AicHal`.
- **ACPI binding:** Matches `ACPI\APPL0008` (CSRT resource group `APPL:0008` /
  subvendor `NTAS`) and registers `HALExtension` =
  `HalExtAppleInterruptController.dll` under
  `HKLM\SYSTEM\CurrentControlSet\Control\OSExtensionDatabase\VEN_APPL&DEV_0008`.
- **Published-GSIV aliases:** Translates CSRT `ALI2` tail entries between
  Windows-legal GICv3 SPI GSIVs (`[32, 1020)`) and physical AIC lines above
  the carrier window.
- **Kernel resolution:** Matches five pinned ARM64 `ntoskrnl.exe` identities
  (`26100.1`, `26200.8037`, `26200.9168`, `26300.9457`, and `26100.10248`) first
  and falls back to dynamic PE/instruction-pattern resolution
  (`../AppleAic/nt_kernel_resolve.c`) for newer Windows Updates, failing closed
  (leaving the carrier controller active) if resolution is absent or ambiguous.
  See [`../../docs/native-aic-kernel-resolution.md`](../../docs/native-aic-kernel-resolution.md)
  and [`../../docs/native-aic-hal-deployment.md`](../../docs/native-aic-hal-deployment.md).

## Supported hardware

- **AIC1:** `T8103` (M1, 896 IRQs, MSI bank `[704, 736)`).
- **AIC2:** `T6000`/`T6001` (M1 Pro/Max), `T6002` (M1 Ultra, dual-die),
  `T8112` (M2), `T6020`/`T6021` (M2 Pro/Max), and `T6022` (M2 Ultra, dual-die).
- **AIC3:** `T8122` (M3), `T6030` (M3 Pro), `T6031`/`T6034` (M3 Max), `T6032`
  (M3 Ultra, dual-die), `T8132` (M4), `T6040`/`T6041` (M4 Pro/Max), `T8142`
  (M5), `T6050`/`T6051` (M5 Pro/Max), and `T8152` (M6).
- **Multi-die & SMP:** Supports up to 64 CPUs (`NTASI_AIC_MAX_CPUS`) and
  multi-die layouts (`nr_die > 1`, flat IRQ space up to `8 * 4096`), registering
  secondary-die pin ranges during deferred carrier handoff and preserving
  `Aff1` cluster+die bits in Apple Fast-IPI requests.

## Layout

- `HalExtAppleInterruptController.c`, `.h`, `.def`, `.rc`: Windows HAL
  extension, deferred GICv3 carrier handoff, Fast-IPI / timer-bridge dispatch,
  and pinned/dynamic kernel resolution glue.
- `HalExtAppleInterruptController.inf`, `.cdf`, `.vcxproj`: Windows packaging
  and WDK project files.

## Build and test

Build from macOS (invokes `tools/internal/driver/build-aic2-halext-macos.sh`,
linking `HalExtAppleInterruptController.c` with `aic{1,2,3}_layout.c`,
`aic_native.c`, `aic2_ipi.c`, `aic_target.c`, and `nt_kernel_resolve.c`):

```sh
tools/driver build aic-hal
```

Run the portable host test suite (delegates to
`drivers/AppleAic/tests/run-host-tests.sh`, including strict warnings and Clang
ASan/UBSan):

```sh
tools/driver test aic-hal
```
