# ABG CLI Reference

## Target lifecycle rule

**Never hard-reset or directly reboot a target that is running Windows.** The
normal lifecycle is a clean full shutdown:

```text
abg windows shutdown
```

`shutdown requested` only confirms command submission. Wait for ABG to report
`clean shutdown completed` after observing the guest's actual `SYSTEM_OFF`
boundary and recovering resident Aura.
Only then run `abg boot windows` again. `abg hv reboot` is for a target that is
already stopped/trapped at the hypervisor; `abg vdm reboot` is recovery of last
resort after normal proxy reconnection has genuinely failed.

## Global

```text
abg [--config PATH] [--no-autostart] [--json] [--compact] COMMAND
```

- **Default output: structured plaintext** (aligned key-value blocks, human-readable
  local timestamps + ages, deduplicated `hv state` stacks, normalized plaintext
  for `windows run`/`ps`/`recovery-*`, and concise error summaries).
- `--json`: emit formatted JSON (includes full CPU register dumps for `hv state`
  and full daemon tracebacks on error; required by scripts that parse JSON).
- `--compact`: emit compact single-line JSON (implies `--json`).
- `--no-autostart`: fail if the daemon is not already running.
- Exit `0`: success. Exit `1`: RPC/config/transport/validation error. Exit `2`:
  `boot wait`/`boot windows` ended without Windows readiness. Exit `130`:
  interrupted (`Ctrl-C`).
- Integers accept decimal or `0x`; call arguments parse as JSON, integer, then
  string. `--kw NAME=JSON` is repeatable.

## Service and logs

```text
abg status
abg service start|stop|methods
abg service install|uninstall|installed
abg logs [--lines N] [--stream]
abg events [--after ID] [--limit N] [--kind KIND ...] [--follow] [--timeout SEC]
```

- `logs`: combined build/boot/Aura/Mu/Windows/reset/fault events; default 100.
- `events --follow`: persisted raw event long-poll (emits newline-delimited
  JSON); no shell sleeps.

**Two different console streams — do not confuse them.** `m1n1.output` is the
boot launcher's PTY (Aura proxy/chainload progress, artifact selection, the
`Selected appended FAT ramdisk:` lines). `uart.output` is the target's vUART,
i.e. the **Mu firmware console** — every UEFI/DXE/BDS line lives here and
*only* here: `BootRamdiskHelperDxe:`, `[Bds]Booting`, `[Bds] Expand`,
`FSOpen:`, `AppleANS ...`. The `logs/boot-*.log` file on disk contains the
launcher PTY stream only, so grepping it for BDS or Mu driver output always
returns nothing — which reads as "the event did not happen" rather than as an
error. For firmware-phase evidence use `abg events` / `events.jsonl` and match
on `kind`, not the boot log.

Note also that `FSOpen: Open 'segmono_boot.ttf'`/`'segoe_slboot.ttf'` and
`[Bds] Connect ConIn failed` are emitted by the Windows Boot Manager whichever
volume it booted from; they do **not** indicate which device was selected. Use
the expanded device path (`[Bds] Expand ...`) for that.

- State/logs: `~/Library/Application Support/AuroraDbg/`; bounded rotation.
- If the daemon starts while the target CDC pair is absent, it adopts the
  unique proxy/vUART pair as soon as it enumerates; no daemon restart or
  hard-coded USB serial identifier is required.
- `service stop` refuses while managed `run_guest` is live; closing its
  controller would strand a paused guest. Cleanly shut Windows down and wait
  for Aura recovery first.

## Boot

```text
abg boot profiles
abg boot validate [FEATURES] [ARTIFACTS]
abg boot prepare [FEATURES] [ARTIFACTS] [--jobs N] [--force-build]
abg boot start [FEATURES] [ARTIFACTS]
abg boot run [FEATURES] [ARTIFACTS] [--jobs N] [--force-build]
abg boot windows [FEATURES] [ARTIFACTS] [--jobs N] [--force-build] [--timeout SEC] [--stream]
abg boot status
abg boot wait [--timeout SEC]
abg boot tail [--lines N]
```

- **Default Mu profile: `internal-storage`** (GPU + ANS DXE/ACPI/Block I/O/live
  OS handoff + wireless + XHC2). GPU cannot be disabled in any ABG profile.
- `FEATURES`:
  - `--profile NAME`: select an explicit ABG-approved sealed Mu v1 preset.
  - `--no-ans`: disable ANS while keeping GPU.
  - `--no-wireless`: disable wireless while keeping GPU.
  - `--no-xhc2`: hide the right-side XHC2 controller from Windows (and force
    right USB3 off).
  - `--usb3-left`: enable the complete measured ATCPHY direct-USB3 handoff on
    the left boot port (PIPE mux `0x08`). Mutually exclusive with `--usb4-left`.
  - `--usb4-left`: bring the left boot port up as a USB4/Thunderbolt tunnel
    (PIPE mux `0x11`). Mutually exclusive with `--usb3-left`.
  - `--no-usb3-right`: keep XHC2 visible but leave its USB3 PHY off (USB2
    isolation).
  - `--no-first-reboot`: skip the launcher's `[1/3]` target reboot and
    chainload straight onto resident Aura. Valid only when the target is
    already sitting at a fresh proxy prompt (e.g. right after
    `abg m1n1 eval 'p.reboot()'`).
  - `--gpu-initdata` (default: **on**) / `--no-gpu-initdata`: publish or
    suppress the exact measured AGX preboot initdata handoff. Must pass
    `--no-gpu-initdata` with `*-gpu-noacpi` recovery profiles.
- `ARTIFACTS`:
  - `--m1n1-artifacts DIR --mu-artifacts DIR`: atomic pair pinning exact sealed
    Aura and Mu artifact directories (specify both or neither; ABG never
    substitutes a newer artifact).
  - `--winpe-image PATH --winpe-image-sha256 HEX64`: atomic pair appending an
    exact WinPE GPT-partitioned FAT RAM disk image to the Mu payload. Fails
    closed on missing file, SHA-256 mismatch, or missing GPT `EFI PART`
    signature at LBA1.
- `prepare`: reuse source-fingerprint-matched artifacts; build only
  changed/missing components. `--force-build`: rebuild Mu and Aura
  unconditionally.
- `start`: validate/launch existing sealed artifacts. `run`: prepare then start.
- `windows`: prepare/start/report Aura -> Mu -> Windows -> guest ready (default
  `--timeout 900`). Readiness is declared as soon as either the guest SSH port
  responds (`ssh_ready_poll_seconds`, default `2.0`s) or the Windows serial
  agent emits `AGENT READY`. `--stream`: remain attached until exit/reset/fault.
- **Mu v1 USB3 PIPE-mask rule (`aurora.mu-firmware.v1`):** `Platform/Features.py`
  derives `BLD_*_NTASI_USB3_PIPE_SWITCH_PORT_MASK` solely from `xhc2` (`0x4`
  when XHC2 is visible, `0x2` when hidden) and cannot express a dual-port `0x6`
  mask. Therefore:
  - Right-only USB3 uses the default profile without `--usb3-left`.
  - Left-only USB3 requires `--no-xhc2 --usb3-left`.
  - Passing `--usb3-left` with visible XHC2 raises `ValueError` in
    `MuBuilder.resolve_profile` rather than launching a mismatched PIPE mask.
- Every armed direct-USB3 port must report one valid CD3217 STATUS +
  DATA_STATUS sample with plug present, Source/DFP, DATA_CONNECTION, and
  USB3_CONNECTION. USB4, Thunderbolt, DisplayPort, USB2-only, contradictory,
  or unreadable contracts fail before the PHY is armed. There is no direct
  USB3 fallback for a USB4 contract; that requires the ACIO/NHI router stack.
- Left-port acceptance requires Aura link-state/PHY success, Mu deferred PIPE
  completion for port 1, real Windows storage I/O, no xHCI/DWC3 fault, and
  clean `SYSTEM_OFF`.

Supervised left-port sequence:

```text
abg boot prepare --no-xhc2 --usb3-left
abg boot windows --no-xhc2 --usb3-left --timeout 900
abg windows debug xhci-left
abg windows debug uasp-module
abg windows shutdown
```

`prepare` must report both artifacts reused. Run `abg logs --stream` in a
second client when the complete Aura/Mu/Windows trace is required.

## Mu

```text
abg mu profiles
abg mu doctor
abg mu build [--profile NAME] [--no-ans] [--no-wireless] [--no-xhc2] [--force-build]
```

Native macOS only (`Tools/mu-build <device> --with/--without ...`); no backend
selector. Matching sealed `aurora.mu-firmware.v1` artifacts are reused;
`--force-build` is the only unconditional rebuild path. Build progress is live.
GPU remains on.

## Aura (`m1n1` CLI subcommand)

The CLI retains the literal subcommand name `m1n1` for compatibility with
Aura's EL2 proxy/chainloader interface:

```text
abg m1n1 status|connect|disconnect|methods|doctor|artifact|chainload
abg m1n1 build [--jobs N] [--no-init] [--validate-only] [--force-build]
abg m1n1 read ADDRESS SIZE
abg m1n1 write ADDRESS HEX_BYTES
abg m1n1 eval 'PYTHON'
abg m1n1 call {iface|p|u} METHOD [ARG ...] [--kw NAME=JSON ...] [--timeout SEC]
```

- `methods`: callable names/signatures. `chainload`: verified latest artifact +
  reconnect.
- `build`: reuses a source-fingerprint-matched sealed artifact by default;
  `--force-build` rebuilds unconditionally. `--validate-only` validates without
  producing a new artifact.
- `write`: hex with optional spaces. `eval`: trusted local-development escape
  hatch.

## Framebuffer capture

```text
abg fb [OUTPUT] [--label LABEL] [--base ADDR] [--width N] [--height N] [--stride N] [--timeout SEC]
```

Captures the guest framebuffer through `hv.call` (`debug.win_capture_framebuffer`)
and encodes the returned P6 PPM to a PNG using only the Python standard library.
Defaults: `OUTPUT=/tmp/abgfb.png`, `--label abg`, `--timeout 300`. Requires the
hypervisor to be attached to a guest.

## USB4 / Type5 ACIO ladder

```text
abg usb4 preflight
abg usb4 status [--port N]
abg usb4 abort [--port N]
abg usb4 ladder [--port N] [--stop STOP] [--flipped|--no-flipped] [--thunderbolt|--no-thunderbolt]
```

- Bounded agent-safe USB4/Type5 ACIO bring-up ladder over the direct Aura proxy.
  Defaults: `--port 1`, `--stop preflight`.
- `preflight`: strictly read-only pre-power sample; mutates nothing and enables
  no clock gates.
- `status`: bounded Type5 phase/error telemetry snapshot (`run_id`, phase, error
  code/name, config counts, router state).
- `abort`: fixed-order DMA-safe teardown (`rings stopped -> DART unmapped ->
  Fact(0) -> ACIO powered down -> PHY on DUMMY`). Safe from any stop.
- `ladder`: walks ordered stops `preflight`, `resources`, `state5`, `phy`,
  `state7`, `control`, `router`, `tunnel`. Deliberately **never commits the
  PIPE mux** (`0x11` is unreachable by construction).
- `--flipped`/`--no-flipped` and `--thunderbolt`/`--no-thunderbolt` default to
  unset (`None`), meaning the ladder uses the **measured** CD3217 orientation
  and transport contract. When supplied, they act as assertions: any
  contradiction against the measured CD3217 state is refused.

## Hypervisor

```text
abg hv status|methods|break|continue|exit|reboot
abg hv stack [--frame FRAME]
abg hv state [--all] [--symbols|--no-symbols] [--max-frames N] [--timeout SEC]
abg hv eval 'PYTHON' [--timeout SEC]
abg hv call {iface|p|u|hv|fault|debug|storage|xfer} METHOD [ARG ...] [--kw NAME=JSON ...] [--timeout SEC]
abg hv gdb start [--socket PATH]
abg hv gdb stop
```

Calls execute on the managed HV thread, never by shell-text injection. Against
a running guest, `methods`, `call`, `eval`, `stack`, `state`, and GDB-control
calls use a temporary pause and resume exactly once. Only `hv break`
intentionally leaves the guest paused; a pre-existing fault pause is always
preserved. `storage` exposes the read-only Windows xHCI/DWC3/UASP inspection
helpers and boot-storage guard status.

`hv state` (`--all` is the default) captures every active guest CPU while
preserving the existing pause state. It temporarily pauses a running guest,
switches through each active CPU, records the full register context, exception
state, DAIF masks, and a bounded frame-pointer backtrace (`--max-frames 16`),
then restores the originally selected CPU. With `--symbols` (the default),
guest PCs and backtrace addresses are resolved through Windows public symbols
(labelled as corroboration); `--no-symbols` keeps the capture raw. In default
plaintext mode, `hv state` renders a compact CPU table plus deduplicated stacks;
pass `--json` to see full per-CPU register dumps. The command is read-only and
never resumes, reboots, or recovers a pre-existing paused guest.

## Windows

```text
abg windows status|ping|agent|bluetooth|diagnostics|shutdown
abg windows agent-update [LOCAL]
abg windows run 'CMD.EXE COMMAND LINE' [--transport auto|ssh|serial]
abg windows ps [--slow] 'POWERSHELL' [--transport auto|ssh|serial]
abg windows push LOCAL REMOTE [--transport auto|ssh|proxy|serial]
abg windows pull REMOTE LOCAL [--transport auto|ssh|serial]
abg windows recovery-ping --key-file PATH [--timeout SEC]
abg windows recovery-info --key-file PATH [--timeout SEC]
abg windows recovery-run 'CMD.EXE COMMAND LINE' --key-file PATH [--timeout SEC]
abg windows recovery-ps 'POWERSHELL' --key-file PATH [--timeout SEC]
abg windows debug NAME [ARG ...] [--kw NAME=JSON ...] [--timeout SEC]
abg windows call METHOD [ARG ...] [--kw NAME=JSON ...] [--timeout SEC]
```

- Quote the complete guest command as one host argument.
- **`auto` transport order (SSH-first):**
  - `run` / `ps`: `ssh` (when reachable) -> `serial`.
  - `push`: `ssh` -> `proxy` (`win_push` / `dpush`, when available) -> `serial`.
  - `pull`: `ssh` -> `serial`.
  - Explicit `--transport ssh` fails if SSH is unreachable instead of falling
    back; `--transport serial` (or `proxy` for `push`) pins the transport.
    Configure SSH via `AURORADBG_SSH_HOST` / `ssh_host` (default: `target`) and
    `AURORADBG_SSH=0` / `ssh_enabled = false`.
- **Serial agent channel:** admits one request at a time. Concurrent commands
  fail immediately with the active request ID instead of queueing. `RUN` and
  normal `PS` are guest-bounded; `ps --slow` selects the separately bounded
  long form (`PSL`). After an acknowledged timeout, ABG rejects new work until
  the late completion, probes with `PING`, and publishes `windows.recovered`
  when usable again. When `AURORADBG_SERIAL_AGENT=0` (`serial_agent_enabled =
  false`), serial agent requests fail fast instead of waiting out timeouts.
- `ping` and `agent` are single short serial probes; they never inherit long
  command retry deadlines.
- `agent-update` stages the replacement (preferring SSH, falling back to
  serial), syntax-checks it, verifies its SHA-256, atomically promotes it,
  restarts it under the rollback supervisor, and waits for the new READY event.
  `LOCAL` defaults to `<drivers>/tools/serial/aurora-agent.ps1` (in `Glass`;
  `Config.defaults()` defaults `drivers` to `<workspace>/AuroraSilicon` unless
  overridden in `config.toml`). This is the supported agent deployment path; a
  plain file push never activates an agent.
- `windows status` exposes `active_request`, `blocked_request`,
  `recovery_active`, and `winpe_recovery_ready_at`; no client-side sleeps or
  manual serial recovery are needed.
- `shutdown`: preferred Windows exit path. Sends `shutdown.exe /s /f /t 0` over
  serial and streams submission, `SYSTEM_OFF`, recovery, and chainload
  progress. Success is returned only after resident Aura is recovered and the
  latest Aura image is chainloaded. A bugcheck, exception, recovery failure, or
  chainload failure exits nonzero.
- Pull refuses overwrite (`O_CREAT | O_EXCL`). Serial push negotiates `PUT=2`:
  current agents replay identical lost chunks idempotently; older bounded
  agents use overwrite-safe small parts and an atomic verified join. ABG
  verifies the final SHA-256 on all transports (`ssh`, `proxy`, `serial`). Do
  not open a raw KD bridge or write bespoke transfer scripts for file
  deployment.
- Proxy push requires guest `INFO ... BOUNDED=1`; old inline agents are
  rejected before allocation. Upgrade with `abg windows agent-update`. Proxy
  allocation/save use bounded `PSL`, never unbounded `PS`.
- **Authenticated WinPE recovery (`recovery-*`):** speaks the HMAC-SHA256
  authenticated native WinPE agent protocol (`tools/winpe-serial/README.md`)
  over the daemon-owned vUART. `--key-file` is required on every call; default
  timeouts are `30`s (`recovery-ping`, `recovery-info`) and `150`s
  (`recovery-run`, `recovery-ps`). Normal `windows run`/`ps` never fall through
  to recovery mode.
- **Registered diagnostics (`27` entries in `DIAGNOSTICS`; inspect live
  availability with `abg windows diagnostics`):**
  - *Fault (`fault`):* `snapshot` (always available without symbols), `bugcheck`
    (reports the PSCI reset/`x21` register-window hint as `suspected`; does not
    claim to have read `KiBugCheckData`).
  - *Kernel & process (`debug`):* `modules`, `threads`, `pnp`, `irq`,
    `processes`, `process`, `cmdline`, `usermods`, `vadmods`, `trap`,
    `exception`, `cpu-states`, `exception-frame`, `framebuffer`.
  - *Platform & I/O (`debug`):* `usb-darts`, `ans` (guarded ANS liveness + SART
    inventory; resolves `/arm-io/ans` and `/arm-io/sart-ans` or `/arm-io/sart`
    **dynamically from the live ADT**, falling back to T602x bases only if the
    ADT is unreachable and explicitly printing `aperture_source`),
    `wireless-dart`, `msi`, `irq-arbiter`, `aic-aliases`.
  - *Storage & xHCI (`storage`):* `usb3`, `xhci-left` (reports connected
    left-controller ports with decoded `high-speed-usb2`, `superspeed-usb3`, or
    `superspeed-plus` negotiation plus xHCI HSE and DWC3 bus-error state),
    `xhc2`, `storage`, `uasp-module` (confirms whether `UASPStor.sys` loaded).
- Kernel diagnostics break into Aura, read the guest, and resume exactly once.
  They do not use PowerShell/WMI. A pre-existing fault remains paused.
- The managed reader catalog is shipped inside ABG (`windows_kernel_readers.py`
  loaded through `windows_debug_preload.py`). Diagnostics do not depend on an
  old driver checkout or any deleted `tools/m1n1-windows-debug.py`.
- `call`: raw managed `debug` scope.

## Windows KD

```text
abg windows kd start [--host HOST] [--port PORT]
abg windows kd status|stop
abg windows kd decode [CAPTURE]
```

Default `127.0.0.1:50000`. KD exclusively owns vUART until stopped. Raw traffic
is captured before forwarding.

> **Known limitation (`kd decode`):** `abg windows kd decode` invokes
> `<drivers>/tools/win-kd.py`, which is **not present in the `Glass`
> repository**. Until a decoder script is supplied at that path, `kd decode`
> will fail with a missing-file error; raw capture files remain saved under
> `~/Library/Application Support/AuroraDbg/logs/`.

## Headless WinDbg

For a full DbgEng session inside a Windows debugger VM, read
[`docs/WINDBG.md`](WINDBG.md). The short form is:

```sh
abg windbg start --target qemu \
  --debugger-disk windows-debugger.qcow2 \
  --target-disk windows-target.qcow2 \
  --debugger-firmware edk2-aarch64-code.fd
abg windbg exec 'lm'
abg windbg events --wait 2
abg windbg stop
```

The debugger VM's Windows-side `aurora-windbg-agent.ps1` launches Microsoft's
headless `kd.exe`/DbgEng client. QEMU COM1 carries KD bytes; a separate local
TCP port carries JSON control messages by default (serial `COM2` is an
explicit alternative). The same debugger VM can attach to the physical Mac
target with `--target mac`.

## VDM

```text
abg vdm status
abg vdm probe
abg vdm reboot
```

`probe` is non-rebooting. `reboot` requests only a normal physical-target
reboot; explicit operator last resort only. ABG never asks VDM for serial,
debug-USB, DFU, or Recovery Mode. Installed Aura owns serial startup. Agents
never call `vdmctl` or invoke VDM recovery themselves. Managed boot recovery
owns proxy retry, fixed-command VDM fallback, event-driven reconnection, and
Aura chainload. The explicit `abg vdm` commands are operator diagnostics only.

Managed boot's integrated first fallback may use the internal `recover-reboot`
command. It still requests only a normal target reboot; when the local HPM
controller is inherited wedged in DBMa, it permits at most one local controller
reset before retrying. It never selects serial, debug-USB, DFU, or Recovery
Mode. The second bounded fallback and the legacy migration backend use plain
`reboot`. All helper and reconnect waits are polled in five-second-or-shorter
slices.

## Agent patterns

```sh
abg status
abg --compact status
abg boot windows --timeout 900
abg boot windows --stream
abg logs --lines 200
abg logs --stream
abg events --after "$last_id" --follow --timeout 30
abg windows debug pnp '"PCI|USB|ACPI"' 500
abg fb /tmp/abgfb.png
```
