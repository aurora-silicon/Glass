# AuroraFurMarkVK

Native ARM64 Vulkan 1.3 procedural furry torus-knot GPU and thermal stress
benchmark (`AuroraFurMarkVK.c`) for Apple Silicon Macs running Windows 11.

## Overview

`AuroraFurMarkVK` exercises the native Vulkan stack (`AppleAgxWddm` / Honeykrisp
ICD) with a real-time 3D volumetric raymarching fragment shader while monitoring
Apple Silicon thermal, power, and frequency telemetry:

- **Procedural raymarcher:** Uses `furmark_knot.vert` and `furmark_knot.frag`,
  embedded as precompiled SPIR-V arrays in `furmark_knot_spv.h`.
- **WSI & offscreen rendering:** Dynamically loads `vulkan-1.dll`
  (`VK_NO_PROTOTYPES`) and supports Win32/DXGI swapchain presentation
  (`IMMEDIATE` default, `--vsync` FIFO, `--mailbox` MAILBOX) as well as
  `--offscreen` rendering with pixel-output verification proving genuine GPU
  shader execution.
- **Built-in SMC thermal guard & live telemetry:** Polls
  [`AppleSmcGpio`](../../drivers/AppleSmcGpio/README.md) (`TVD0` die, `Tg04`
  GPU, `Tp00` P-core, `Ts0P`/`Ts1P` skin, `PSTR` package watts),
  [`AppleCpuFreqPep`](../../drivers/AppleCpuFreqPep/README.md)
  (`\\.\AuroraCpuFreq`), and `AppleAgxWddm` GPU clock/thermal/effort telemetry,
  with pre-flight cooldown and fanless thermal guard protection.

## Layout

- `AuroraFurMarkVK.c`: Vulkan 1.3 renderer, WSI/offscreen loop, pixel check, and SMC/PEP/GPU telemetry client.
- `furmark_knot.vert`, `furmark_knot.frag`: GLSL shaders.
- `furmark_knot_spv.h`: Precompiled SPIR-V bytecode (`kFurMarkVertSpv`, `kFurMarkFragSpv`).

## CLI Options

```text
AuroraFurMarkVK.exe [--width <px>] [--height <px>] [--duration <sec>]
                    [--quality <normal|high|extreme>]
                    [--offscreen] [--vsync | --mailbox]
                    [--cool-wait] [--no-smc-guard]
```

Defaults: `--width 1024 --height 600 --duration 15.0` (IMMEDIATE present mode,
SMC thermal guard enabled).

## Build

`apps/AuroraFurMarkVK/` has no dedicated build script; cross-compile on macOS
with `llvm-mingw` and Vulkan SDK headers:

```sh
aarch64-w64-mingw32-clang -O2 -Wall -Wextra \
  -I/path/to/vulkan-headers/include \
  -Iinclude \
  apps/AuroraFurMarkVK/AuroraFurMarkVK.c \
  -lsetupapi -lgdi32 -luser32 -lm \
  -o build/AuroraFurMarkVK.exe
```

## Related Docs

- [`drivers/AppleAgxWddm/README.md`](../../drivers/AppleAgxWddm/README.md) — Unified Apple Silicon GPU + Display WDDM driver
- [`drivers/AppleCpuFreqPep/README.md`](../../drivers/AppleCpuFreqPep/README.md) — CPU frequency & thermal PEP telemetry
- [`drivers/AppleSmcGpio/README.md`](../../drivers/AppleSmcGpio/README.md) — SMC sensor & power telemetry provider
