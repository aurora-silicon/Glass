# gputriage — routine tools for "the screen went black again"

Read-only. Nothing here reboots, restarts a devnode, or touches DCP state.

| script | what it does |
|---|---|
| `gpu-triage.sh` | **start here.** One pass over the whole display chain, naming the first broken link. `--fast` skips the probe rebuild and the hv capture. |
| `guest-ps.sh` | Runs PowerShell on the guest, quoting-safe. |
| `pull-telemetry.sh` | Pulls an AppleDisplay REG_BINARY record off the live devnode and decodes it locally. |
| `agx-probe.sh` | Rebuilds + deploys the AGX diagnostics probe and reads the paging/CDD record. |
| `fb-capture.sh` | Captures the real DCP scanout buffer via Aura hv and says whether it has any pixels. |
| `d3d11selftest/repeat-flip.ps1` | Runs 12 native-resolution D3D11 flip chains in separate processes and records each result. |
| `edge-structured-probe.ps1` | Starts one isolated Edge instance on the interactive desktop and records CDP, WebGL, WebGPU and GPU-process evidence as JSON. |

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

**2. A healthy-looking Windows says nothing about what the panel shows.**
Windows will happily report an OK adapter, a committed VidPn, a visible source
and a running DWM at the right resolution while the buffer the panel actually
scans out is all zeros. `fb-capture.sh` is the only ground truth. An all-zero
buffer means nothing ever reached the primary — look at the present path, not at
scanout geometry, timing or backlight.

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

## Deploying a driver so it binds on the next boot

`deploy-agx.sh <stage-dir>` does install → purge → prove-Best-Ranked, and
deliberately stops there. Two rules it enforces:

- **Deploy with the GPU absent.** `pnputil /install` auto-restarts the devnode,
  which races the driver's own start and cancels it (`STATUS_CANCELLED`) — that
  looks exactly like a driver bug. Boot `internal-storage-gpu-noacpi
  --no-gpu-initdata` first; the script refuses to run against a live GPU node.
- **Delete older packages, don't just outrank them.** Windows binds the Best
  Ranked match at enumeration. A leftover equal-or-higher-version package wins
  silently, and you then measure the OLD driver and conclude your fix did
  nothing.

Then cold boot — never `/restart-device`.

## Building the package

    QEMU=/opt/homebrew/bin/qemu-system-aarch64 \
    AURORA_ASAHI_WORKSPACE=~/Developer/Asahi/windows-on-apple-silicon \
      zsh tools/internal/driver/build-apple-agx-wddm-package.sh

`QEMU` needs the override because the script defaults to a path under the Asahi
workspace that does not exist; the catalog is signed inside a throwaway WinPE VM.

The package also gates on the Honeykrisp D3DKMT ICD carrying the current patch
set. If it complains about a missing patch number, rebuild the ICD — and build
it from a detached worktree at the required Mesa pin, because the working
`mesa/` checkout sits on an active branch with uncommitted work:

    git -C mesa worktree add --detach /tmp/mesa-pin <pin>
    MESA_SOURCE=/tmp/mesa-pin TOOLCHAINS=~/Toolchains \
      zsh gpu/honeykrisp-port/build-windows.sh arm64 d3dkmt
