# Architecture and safety model

## Ownership

There are two USB functions and exactly one owner per function:

```mermaid
flowchart LR
  CLI["abg CLI / agents"] --> RPC["JSON-RPC Unix socket"]
  RPC --> D["auroradbg daemon"]
  D -->|"direct state"| P["Aura proxy :121"]
  D -->|"guest state"| C["run_guest control adapter"]
  C --> HV["M1N1Proxy + ProxyUtils + HV"]
  HV --> X["dpush / win_push page-table writer"]
  D --> V["Mu console / Windows agent / KD :123"]
  D --> S["Guest SSH / SCP (preferred when up)"]
  D --> R["fixed-command VDM helper"]
```

The daemon never opens `:121` while an external `run_guest` or chainloader is
present. It never opens `:123` while legacy `ntasid` or the Mu UART `screen`
owns it. A managed boot closes the direct proxy, validates inputs, launches
with `--no-uart-log`, and lets the `run_guest` control adapter own proxy
traffic.

## Hypervisor state machine

```mermaid
stateDiagram-v2
  [*] --> Disconnected
  Disconnected --> DirectProxy: device appears and no owner
  DirectProxy --> Disconnected: device resets or boot starts
  Disconnected --> GuestRunning: managed run_guest starts
  GuestRunning --> GuestPaused: interrupt, fault, breakpoint, or reset hold
  GuestPaused --> GuestPaused: debug/p/u/hv call
  GuestPaused --> GuestRunning: continue
  GuestPaused --> Disconnected: reboot or exit
  Disconnected --> DirectProxy: resident proxy appears
  DirectProxy --> DirectProxy: verified latest Aura RAM-chainload
```

The control socket thread does not call Aura objects directly. It queues a
command and uses `HV.interrupt()`. Aura's hypervisor thread enters the
adapter's `run_shell`, executes the queued callable, serializes its value and
captured output, then remains paused until an explicit continue. Spontaneous
faults use the same path, so evidence can be collected before anything resumes.

Every public method remains reachable through discovery and generic calls:

- direct target: `iface`, `p`, and `u`;
- managed guest: `iface`, `p`, `u`, `hv`, `fault`, `storage`, `xfer`, and every
  callable loaded by the Windows debug module through the `debug` scope,
  including `win_push`.

Named CLI diagnostics are stable aliases over that generic surface, not a
reduced replacement for it.

## Transfer and execution transports

```mermaid
flowchart LR
  A["windows run / ps / pull (--transport auto)"] --> S1{"SSH reachable?"}
  S1 -->|yes| SH1["OpenSSH / SCP + SHA-256"]
  S1 -->|no| SER1["CRC-framed serial agent"]

  B["windows push (--transport auto)"] --> S2{"SSH reachable?"}
  S2 -->|yes| SH2["SCP + remote SHA-256"]
  S2 -->|no| C{"managed win_push?"}
  C -->|yes| P["guest pin -> win_push -> save -> SHA-256"]
  C -->|no| SER2["CRC-framed serial fragments -> unpack -> SHA-256"]
```

When the guest has networking up, `auto` prefers **SSH** across `windows run`,
`windows ps`, `windows push`, and `windows pull` (`SshTransport`), because the
vUART traps to the Aura hypervisor on every guest register access while SSH has
minimal overhead and no framing/chunking layer. Transient `SshUnavailable`
failures fall back to `serial` (or `proxy` -> `serial` for `push`) unless
`--transport ssh` was explicitly requested.

The `dpush`/`proxy` path pauses through the adapter and executes proxy calls on
the hypervisor thread. It resumes exactly once only when `auroradbg` created
the pause. A guest already stopped on a fault is never resumed as a transfer
side effect. Pulls use exclusive creation (`O_CREAT | O_EXCL`) and never
replace an existing local file.

## Boot outcomes and readiness

The public boot surface has one safe baseline: native Mu (`Tools/mu-build`)
with the **`internal-storage`** profile (GPU + ANS DXE/ACPI/Block I/O/live OS
handoff + wireless + XHC2). `--no-ans`, `--no-wireless`, and `--no-xhc2`
resolve to the corresponding GPU-on Mu v1 preset; no CLI or ordinary RPC path
can select a GPU-free image. In Mu v1 (`aurora.mu-firmware.v1`), the direct
USB3 PIPE mask is derived solely from `xhc2` (`0x4` with XHC2 visible, `0x2`
with XHC2 hidden), so `--usb3-left` with visible XHC2 fails closed instead of
launching a mismatched mask.

`boot windows` reuses source-matched sealed artifacts, builds changed
components natively, validates, launches, and waits on a condition for Windows
readiness or a terminal fault. `boot start` is reserved for already-sealed
artifacts.

Boot monitoring distinguishes `hv-panic`, `guest-exception`, `reset-hold`,
`windows`, `launcher-exited`, and an ordinary in-progress state. It does not
block inside a ping while faults accumulate. Windows readiness can be signaled
by either of two paths:

- **SSH readiness polling (`_monitor_guest_ssh_ready`):** polls TCP reachability
  of the configured guest SSH endpoint every `ssh_ready_poll_seconds` (default
  `2.0`s) while a boot is active and publishes `boot.ready.ssh`. This is the
  readiness signal that survives when `AURORADBG_SERIAL_AGENT=0` disables the
  guest serial agent.
- **vUART serial agent (`SerialAgentManager`):** records Mu/Windows console
  text continuously and recognizes `AGENT READY` without polling when the
  serial agent is enabled.

A separate passive liveness monitor (`_monitor_hv_bugchecks`) checks SSH TCP
reachability without interrupting a running guest; fault-driven pauses remain
preserved and explicit. Bugcheck classification accepts only the debugger's
explicit active record, stop banner, or corroborated multi-CPU halt signature;
mentions of `win_bugcheck()` in its startup help are not faults.

## Serial modes

The vUART has mutually exclusive modes:

- `agent`: CRC-framed, paced, retryable commands; idempotent staged file push
  (disabled fast-fail when `AURORADBG_SERIAL_AGENT=0`);
- `winpe-recovery`: explicit HMAC-SHA256 authenticated command channel for
  `abg windows recovery-*` requiring `--key-file` on every call;
- `kd`: transparent binary TCP bridge on loopback; and
- console data, which is always drained and logged when it is not a protocol
  response.

Switching to KD is explicit. Agent requests are rejected until KD stops.
Target-to-host KD bytes are always captured before forwarding; note that
`abg windows kd decode` shells out to `<drivers>/tools/win-kd.py`, which is not
currently present in the `Glass` repository, so decoding requires an external
decoder script until one is added.

Transport retries keep the same sequence ID. The v3 guest caches a bounded set
of completed replies and replays them, preventing a lost response from running
an otherwise non-idempotent command twice. A partial response has its own idle
deadline, and each new agent session synchronizes the guest wall clock before
diagnostic timestamps are collected.

## Recovery policy

No generic debugging RPC silently invokes VDM. Boot is the one managed recovery
boundary: when resident Aura has a recorded protocol failure, it may invoke the
fixed normal `reboot` request, wait for installed Aura to publish the
connection event, and then chainload. `vdm reboot` remains a distinct operator
CLI action. Boot startup refuses to steal an unmanaged `run_guest` session. A
managed `SYSTEM_OFF` hold is event-driven: the hypervisor reboots, resident
Aura is detected, and the verified latest Aura artifact is chainloaded before
the service returns to direct proxy ownership. VDM is reserved for an unusable
resident proxy after normal recovery has failed; ABG may use the
protocol-compatible legacy socket only as an explicitly reported migration
backend.

The integrated helper's first boot-recovery attempt is `recover-reboot`. Its
only target-side action is the same normal reboot. If the local HPM controller
was inherited already wedged in DBMa, the helper tries to leave DBMa and may
issue exactly one local `Gaid` reset before re-unlocking and retrying that
normal reboot. It cannot select serial, debug-USB, DFU, or Recovery Mode. A
second boot-recovery attempt is plain `reboot`, so a single boot-recovery cycle
cannot loop local controller resets. The legacy migration helper remains plain
`reboot` only. Helper IPC and reconnect waits use at most five-second poll
slices, and the number and total duration of recovery attempts are bounded.

## Preload and quarantined boot-storage hooks

The Aura `run_guest` preload (`m1n1_plugin.py`) installs the wireless PCIe/DART
handoff, optional AGX preboot initdata handoff, USB handoff, side-effect-filtered
Windows kernel readers (`windows_debug_preload.py`), and the hypervisor control
adapter (`hv_control.py`).

`WindowsStorageHandoff` (`windows_storage.py`) is instantiated by
`m1n1_plugin.py` **only for read-only diagnostics** (`status()`,
`controllers()`, `left_controller()`, `uasp_module()`). Its mutating
`install()` hooks (Storport ForwardIo guard, exact-image-guarded UASPStor
Full64 DMA hypercall, and xHCI `HCCPARAMS1` static-stream masking) are
**intentionally quarantined** in `m1n1_plugin.py` and are not installed during
normal boot. Even when `WindowsStorageHandoff.install()` is invoked explicitly,
`XHCI_STREAM_GUARD_LABELS` hooks **only** the `left / boot` xHCI alias (`XHC1`)
and leaves `right` (`XHC2`) native, stopping boot on any image identity or
applicability mismatch instead of patching an unknown Windows image.

The service journal persists boot outcomes, target transitions, connection
changes, and PTY/vUART output as bounded JSONL. CLI followers use a condition
variable and long polling; lifecycle orchestration never depends on guessed
sleep intervals.
