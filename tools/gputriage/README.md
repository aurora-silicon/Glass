# gputriage — routine tools for "the screen went black again"

The tables below cover diagnostics, probing/benchmarking, and deployment/boot
scripts under `tools/gputriage/`. The deployment and hot-swap scripts change
the guest; use them only on the legacy `NTAS0024` lab configuration. See the
[native D3D11 guide](../../integration/agx-native-d3d11/) for unified adapters.

> [!WARNING]
> **Known `abg` plaintext-default breakage (`fb-capture.sh` & `hv-timer-diag.sh`):**
> Since `auroradbg` commit `0c1fe059`, `abg` emits structured plaintext by
> default and requires `--json` for JSON output. `fb-capture.sh` and
> `hv-timer-diag.sh` still invoke `abg` without `--json` and pipe the result
> into Python's `json.load(sys.stdin)`, so both scripts currently fail as-is.
> Use `abg fb /tmp/abgfb.png` for a PNG framebuffer capture, or invoke
> `abg --json hv call debug win_capture_framebuffer` /
> `abg --json hv eval ... | python3 tools/gputriage/hv-timer-diag-decode.py`
> manually until those scripts pass `--json`.

## Diagnostics & capture

| script | what it does |
|---|---|
| `gpu-triage.sh` | **Start here.** One pass over the whole display chain, naming the first broken link. `--fast` skips the probe rebuild and the hv capture. |
| `guest-ps.sh` | Runs PowerShell on the guest, quoting-safe via `-EncodedCommand`. |
| `agx-probe.sh` | Rebuilds + deploys the AGX diagnostics probe and reads the paging/CDD record. |
| `diag-delta.py` | Diffs two `agx-probe` `--paging-diagnostics` captures and computes per-second rates. |
| `pull-telemetry.sh` | Pulls an AppleDisplay/AGX `REG_BINARY` record (`runtime`, `start`, `srccensus`, `tgtcensus`) off the live devnode and decodes it locally. **Auto-discovery caveat:** without an explicit devnode argument, it matches only `InstanceId -like "ACPI\NTAS*"`; on unified adapters (e.g. `ACPI\AURAAGX0\0`), pass the devnode explicitly: `pull-telemetry.sh runtime 'ACPI\AURAAGX0\0'`. |
| `pull-all-logs.sh` | Pulls guest-side GPU/UMD/DXVK/compositor logs to the host and summarizes failures. |
| `fb-capture.sh` | Captures the inherited DCP scanout buffer via Aura hv and reports pixel content (currently requires `abg --json`; see warning above and Trap 2 below). |
| `check-compositor-health.sh` | Checks whether `dwm.exe` is alive or crash-looping (guarding against truncated per-restart DXVK logs). |
| `diag-interrupt-stall.sh` | Captures EL2 + guest CPU/MSI/HAL state when interrupt delivery wedges (`HalProcessorIdle` stall); run **before** rebooting. |
| `hv-timer-diag.sh` / `hv-timer-diag-decode.py` | Dumps and decodes Aura's per-CPU `native_aic_timer_diag` array for `0x101` (`CLOCK_WATCHDOG_TIMEOUT`) root-cause analysis (currently requires `abg --json`; see warning above). |
| `windows/start-gpu-boot-trace.cmd` | Guest-side one-shot early-boot DxgKrnl circular ETW trace for pre-SSH GPU resets. |

## Probing, selftests & benchmarks

| script / source | what it does |
|---|---|
| `d3d11-selftest.sh` | Cross-builds and runs userland D3D11/Vulkan flip/present/compute probes (`d3d11selftest/*.c`) without compositor interference. |
| `d3d11selftest/repeat-flip.ps1` | Runs 12 native-resolution D3D11 flip chains (`fspresent.exe`) in separate processes and records each result. |
| `edge-structured-probe.ps1` / `.html` | Starts one isolated Edge instance on the interactive desktop and records CDP, WebGL, WebGPU, and GPU-process evidence as JSON. |
| `alloc-pair-probe.sh` | Runs the interactive-session `AllocateCb` donor/adopter probe and correlates UMD verdicts with KMD counters. |
| `desktop-bench.sh` | Brackets a desktop workload between two `agx-probe` captures so counters are reported as rates/deltas. |
| `build-triangle-macos.sh` | Cross-builds the windowed D3D11 triangle benchmark for the guest. |
| `run-in-session.sh` | Launches a Windows binary in the interactive desktop session (avoiding Session 0 / SSH D3D11 failures) and returns its output. |
| `d3d11-format-probe.c`, `j316s-frame-check.cpp`, `j316s-render-check.cpp` | Standalone D3D11 format, windowed vsynced presentation, and D3D11/D2D1 render check probes. |

## Deployment, hot-swap, signing & boot helpers

| script | what it does |
|---|---|
| `verify-artifacts.sh` | Content-verifies a staged `AppleAgxWddm` directory (backend selection, package membership, markers) before deployment. |
| `check-driver-imports.sh` | Fails if a built `AppleAgxWddm.sys` introduces a kernel import absent from the last known-loading build. |
| `make-catalog-on-guest.sh` | Runs `MakeCat` on the Windows guest to produce `AppleAgxWddm.cat` when QEMU WinPE cataloging is unavailable. |
| `deploy-agx.sh` | Safe offline-devnode driver deployment (`install -> purge -> prove Best Ranked`); refuses to run while the GPU devnode is live. |
| `hotswap-agx.sh` | Disables the GPU devnode, installs + purges packages, and re-enables PnP without a full reboot. |
| `hotswap-umd.sh` | Stages new user-mode DLLs to a scratch directory, repoints UMD registrations, and restarts the compositor without touching the KMD devnode. |
| `repoint-registrations.sh` | Updates `AppleAgxWddm` DriverStore registrations to point at the currently installed package. |
| `set-agx-tunable.sh` | Reads or writes one `AppleAgxWddm` `PLUGPLAY_REGKEY_DRIVER` DWORD tunable. |
| `set-dcp-mode.sh` | Selects the DCP client path (`iboot` vs direct) for the next boot. |
| `reboot-into.sh` | Cleanly shuts down the guest, cold-boots a named `abg` profile, and waits for SSH. |
| `run-step.sh` | Wrapper that executes a build/deploy/boot step and gates strictly on its exit code. |

## D3D11 swap-chain lifetime

Put `repeat-flip.ps1` and the ARM64 `fspresent.exe` built by
`d3d11-selftest.sh` in the same folder. From the interactive Windows desktop run

    powershell -NoProfile -ExecutionPolicy Bypass -File .\repeat-flip.ps1

Each launch uses a borderless window at the primary display's native resolution.
The log records the probe hash, adapter, swap-chain results and present counts.
Check for 60 presents on every launch. A successful blt fallback after a failed
flip still fails this test, even when the probe exits with code zero.

## Edge WebGL and WebGPU probe

Copy `edge-structured-probe.ps1` and `edge-structured-probe.html` to the same
directory on Windows, then invoke the script from an administrator shell:

    powershell -NoProfile -ExecutionPolicy Bypass -File .\edge-structured-probe.ps1 -Mode Default

The controller creates a unique scheduled task so Edge runs on the logged-in
user's interactive desktop. It starts Edge with a new temporary profile and a
random loopback CDP port. Cleanup stops only processes descended from that
isolated browser instance. It never stops or changes the user's existing Edge
session.

Each invocation runs one mode and writes a new directory under
`C:\aurora\edge-probes`. Start with `Default`. The comparison modes are:

| comparison | first run | second run | changed selector |
|---|---|---|---|
| ANGLE hardware | `Default` | `AngleD3D11` | `--use-angle=d3d11` |
| ANGLE software control | `Default` | `AngleSwiftShader` | `--use-angle=swiftshader` |
| WebGPU D3D11 | `WebGpuUnsafe` | `WebGpuD3D11` | `--use-webgpu-adapter=d3d11` |
| WebGPU compatibility | `WebGpuUnsafe` | `WebGpuCompat` | `--force-webgpu-compat` |
| WebGPU software control | `WebGpuUnsafe` | `WebGpuSwiftShader` | `--use-webgpu-adapter=swiftshader` |

`Default` does not force ANGLE or enable unsafe WebGPU. `WebGpuUnsafe` adds
only `--enable-unsafe-webgpu` and is the baseline for the three WebGPU adapter
comparisons. Run the modes separately. Do not combine their flags by hand.

The loopback page records secure-context state, separate WebGL 1 and WebGL 2
creation and context-loss events, renderer strings, and a clear/readPixels
result. Its WebGPU record covers API exposure, adapter and device creation,
device loss, and one bounded queue submission. `browser-version.json` and
`system-info.json` contain the unflattened CDP results. `process-lifecycle.json`
contains the command line and observed lifetime of each process in the isolated
Edge tree, with GPU-process records broken out.

This probe identifies the boundary at which Edge rejects acceleration. It does
not add a D3D12 UMD, make Dawn select Vulkan on Windows, or prove a transient
GPU-process crash that happens outside the short collection window.

## The chain, in causal order

    devnode started -> DMM committed a VidPn -> source visible ->
    presents reach the DDI -> presents EXECUTE -> pixels land in the primary ->
    DCP scans that buffer out

Each step is measured by a different tool, so read them in order and stop at the
first one that is wrong — everything after it is a consequence, not a clue.

## Two traps these scripts exist to prevent

**1. A stale probe prints uninitialized stack as "all counters zero."**
The miniport returns the big `agxw_paging_diagnostics` record only when the
caller passes its exact `sizeof`; any other size gets the 48-byte adapter
identity instead. A probe built against an older contract therefore reports a
perfectly healthy GPU as having done nothing at all. `agx-probe.sh` rebuilds
from the current header and hard-fails when the returned `version`/`size` do not
match the tree. Never read a counter that did not pass that check.

**2. A healthy-looking Windows says nothing about what the panel shows — and direct scanout changes which buffer is ground truth.**
Windows will happily report an OK adapter, a committed VidPn, a visible source,
and a running DWM at the right resolution while nothing reaches the panel.
However, `fb-capture.sh` (and `abg fb`) reads the **inherited framebuffer**,
which is ground truth **only on the `DIAGNOSTIC_CPU` path (`mode=1`)**. Under
`AGXW_DISPLAY_SCANOUT_DIRECT_V3` (`mode=2`), DCP scans out the WDDM primary
directly instead, so the inherited framebuffer holds stale pre-takeover content
and proves nothing about what is on screen (see `fb-capture.sh:44-50`). Check
`tools/gputriage/agx-probe.sh | grep DISPLAY_SCANOUT` first: on `mode=1`, an
all-zero capture means nothing reached the primary (look at the present path);
on `mode=2`, inspect `CDD_VA_CONTENT byte_or` / `nonzero_pages` to verify what
the compositor actually wrote.

## Quoting

Windows OpenSSH hands the remote command to `cmd.exe`, which mangles quotes,
backslashes and semicolons — registry paths like `ACPI\NTAS0024\0` are exactly
the shape that breaks, usually by silently producing no output. `guest-ps.sh`
ships the script as UTF-16LE base64 to `powershell -EncodedCommand`, which has
no shell in the path at all. Use it for anything non-trivial.

## Environment

- `AURORA_GUEST` — ssh host (default `j414s`)
- `AURORA_GUEST_TIMEOUT` — per-command timeout, seconds (default 120)
- `AURORA_TRIAGE_OUT` — where pulled records land (default `build/gputriage`)
- `AURORA_ASAHI_WORKSPACE` — needed to cross-build the probe
- `AGX_WDDM_D3D11_BACKEND` — D3D11 UMD backend (`native` default for `AuroraD3D11.dll`, or `triton` for `AuroraD3D11Triton.dll`)

## Deploying a driver so it binds on the next boot

`deploy-agx.sh <stage-dir>` does install → purge → prove-Best-Ranked, and
deliberately stops there. Two rules it enforces:

- **Deploy with the GPU absent.** `pnputil /install` auto-restarts the devnode,
  which races the driver's own start and cancels it (`STATUS_CANCELLED`) — that
  looks exactly like a driver bug. Boot
  `abg boot run --profile internal-storage-gpu-noacpi --no-gpu-initdata` first;
  the script refuses to run against a live GPU node.
- **Delete older packages, don't just outrank them.** Windows binds the Best
  Ranked match at enumeration. A leftover equal-or-higher-version package wins
  silently, and you then measure the OLD driver and conclude your fix did
  nothing.

Then cold boot — never `/restart-device`.

## Building the package

Follow the [shared AGX build and verification steps](../../integration/agx-native-d3d11/).
Run `bash tools/gputriage/verify-artifacts.sh build/apple-agx-wddm-stage`
before deployment. This checks the selected backend, package membership and
content markers. Keep the signed catalog verification from the package build.
