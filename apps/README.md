# Companion Windows Applications (`apps/`)

User-mode Windows ARM64 companion applications, system controls, and hardware
verification benchmarks built for Apple Silicon Macs running Windows.

| Application | Stack | Purpose | Build / Test |
| --- | --- | --- | --- |
| [`AuroraControl/`](AuroraControl/README.md) | Native ARM64 Win32 C (`llvm-mingw`) | System control panel: auto & manual keyboard backlight, SMC thermals/power/battery/fans/charge limit, CPU cluster frequencies, Force Touch trackpad & haptics, Fn-row mode | `apps/AuroraControl/build-macos.sh`; `apps/AuroraControl/tests/run-host-tests.sh` |
| [`AuroraFanControl/`](AuroraFanControl/README.md) | `.NET 10` / Avalonia 11 C# | Cross-platform desktop fan, thermal, power, battery, throttle, and charge-limit monitor/controller (`AppleSmcGpio` on Windows, `AppleSMC` IOKit on macOS) + `--smcdump` probe | `dotnet publish -c Release -r win-arm64` / `dotnet run` |
| [`AuroraFurMarkVK/`](AuroraFurMarkVK/README.md) | Native ARM64 Vulkan 1.3 C | Procedural 3D furry torus-knot GPU & thermal stress benchmark with built-in Apple SMC temperature/wattage guard and live CPU/GPU clock telemetry | Cross-compile `AuroraFurMarkVK.c` with `aarch64-w64-mingw32-clang` + Vulkan headers |

## Host Tests

Host tests under `apps/*/tests/run-host-tests.sh` (currently `AuroraControl`'s
`KbdAutoLightCore` suite) run automatically as part of:

```sh
tools/driver test all
# or: tests/run-platform-host-tests.sh
```
