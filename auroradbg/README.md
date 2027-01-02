# abg

`abg` is Aurora's single-owner build, boot, debug, recovery, and Windows guest
control service. The daemon owns serial endpoints; CLI processes communicate
over its Unix socket and never probe around another owner.

## Setup

Requires **Python >= 3.11** (`pyproject.toml`). If your default `python3` is
older, pass `PYTHON=python3.12` (or another 3.11+ interpreter) to `bootstrap.sh`.

```sh
cd /path/to/workspace
./Glass/auroradbg/Tools/bootstrap.sh
printf 'AURORADBG_TARGET=j414s\n' >> .env
./Glass/auroradbg/.venv/bin/abg status
```

The ignored workspace `.env` is suitable for local defaults. `Config` reads
only three keys from `.env` (explicit process environment variables take
precedence):

- `AURORADBG_TARGET` — required board target name (e.g. `j414s`). Without
  `AURORADBG_TARGET`, a target argument, or `target` in `config.toml`, `abg`
  refuses to start; board selection is never inferred.
- `AURORADBG_SSH_HOST` — SSH host alias for the Windows guest (defaults to
  `target`).
- `AURORADBG_SERIAL_AGENT` — set to `0`, `false`, or `no` when the guest's
  serial agent/driver is intentionally disabled; serial agent calls then fail
  immediately instead of waiting out the per-request idle timeout, and boot
  readiness relies on SSH polling.

Process environment overrides also include `AURORADBG_SSH` (`0`/`false`/`no`
disables SSH transport, pinning operations to serial/proxy),
`AURORADBG_USB4_BOOTKC` (optional BootKC override; auto-discovered when unset),
and `PYTHON` (interpreter override).

`bootstrap.sh` creates `Glass/auroradbg/.venv`. When launching managed helpers,
`Config.defaults()` looks for Python in `<workspace>/auroradbg/.venv/bin/python`,
then `<workspace>/m1n1/.venv/bin/python`, then `sys.executable` (unless
overridden via `PYTHON` or `python` in `config.toml`). Note that `drivers`
still defaults to `<workspace>/AuroraSilicon` in `config.py`; if your checkout
is named `Glass`, set `drivers` in `~/.config/auroradbg/config.toml`:

```toml
[auroradbg]
workspace = "/path/to/workspace"
drivers = "/path/to/workspace/Glass"
target = "j414s"
ssh_host = "j414s"
ssh_enabled = true
ssh_connect_timeout = 5
ssh_ready_poll_seconds = 2.0
serial_agent_enabled = true
proxy_device = "/dev/cu.usbmodem<interface-1>"
vuart_device = "/dev/cu.usbmodem<interface-3>"
```

The first request starts the user daemon. `abg service stop` drains and exits;
`abg service install` installs the per-user LaunchAgent.

## Common commands

```sh
abg status
abg events --follow --timeout 60

# Aura EL2 hypervisor / bootloader commands (legacy CLI subcommand name `m1n1`)
abg m1n1 methods
abg m1n1 call p read32 0x23b100000
abg m1n1 doctor
abg m1n1 build

abg mu doctor
abg mu profiles
abg mu build

abg boot prepare
abg boot validate
abg boot windows
abg boot windows --usb4-left --no-first-reboot
abg boot windows --no-gpu-initdata
abg boot windows --winpe-image ./recovery.img --winpe-image-sha256 <64-hex>
abg boot status
abg boot tail

abg fb /tmp/abgfb.png
abg hv status
abg hv stack
abg hv state --all

abg usb4 preflight
abg usb4 status --port 1
abg usb4 ladder --port 1 --stop router
abg usb4 abort --port 1

abg windows diagnostics
abg windows ping
abg windows run 'whoami /all'
abg windows ps 'Get-Date'
abg windows push local.bin 'C:\Glass\local.bin'
abg windows pull 'C:\Windows\MEMORY.DMP' ./evidence/MEMORY.DMP
abg windows recovery-info --key-file ./aurora-winpe-recovery.key
abg windows recovery-run 'drvload X:\package\AppleNvme.inf' --key-file ./aurora-winpe-recovery.key
abg windows shutdown

abg vdm probe
abg vdm reboot
```

All commands emit **structured plaintext by default** (since `0c1fe059`),
including compact aligned status blocks, deduplicated `hv state` stacks, and
concise error summaries. Pass `--json` for formatted JSON (required by scripts
that parse JSON output, and to include full register dumps or daemon tracebacks)
or `--compact` for single-line JSON (`--compact` implies `--json`). The dense
command contract is in [`docs/REFERENCE.md`](docs/REFERENCE.md).

## Build and boot model

`boot prepare` fingerprints all three source trees, reuses matching sealed
artifacts, and builds only changed or missing Aura/Mu components. It does not
touch hardware. `--force-build` explicitly discards the cache decision.

The selected `targets/<target>/target.json` (`aurora.target.v2`) supplies
builder paths, artifact roots, default Mu profile, USB/MMIO topology, and boot
runner. Generic builders receive the target explicitly and seal it into their
manifests. Legacy J414s script and manifest names remain readable during
migration.

`boot windows` prepares, launches, streams state with elapsed timestamps, and
succeeds once the guest becomes reachable via **SSH readiness polling** (every
`ssh_ready_poll_seconds`, default `2.0`s) or the Windows serial agent announces
`AGENT READY`. Useful boot flags include `--gpu-initdata` (default on) /
`--no-gpu-initdata`, `--usb4-left` (mutually exclusive with `--usb3-left`),
`--no-first-reboot` (skip `[1/3]` target reboot when already at a fresh proxy
prompt), and `--winpe-image` + `--winpe-image-sha256` (atomic hash-pinned GPT
FAT RAM disk pair).

The daemon keeps the `run_guest` PTY, Aura control socket, and vUART under one
owner. Events and boot logs are retained under
`~/Library/Application Support/AuroraDbg/logs` with bounded rotation.

The current J414s default Mu profile is `internal-storage`. Feature flags select
explicit sealed Mu v1 presets; every safe profile retains the mandatory GPU
resource contract.

## USB safety

Direct USB3 (`--usb3-left`) and routed USB4 (`--usb4-left`) are different
transports and different PIPE mux values (`0x08` vs `0x11`). They cannot own
the same port in one run.

Before arming direct USB3, the preload measures CD3217 STATUS/DATA_STATUS and
requires an attached Source/DFP USB3 contract. USB4, Thunderbolt, DisplayPort,
USB2-only, disconnected, and unreadable links fail before PHY programming.
USB port numbers, Windows aliases, and router adapters come from target data.

The bounded `abg usb4 ladder` never commits the PIPE mux (`0x11` is unreachable
by construction). An in-boot commit is a separate explicit opt-in and must match
a Mu artifact sealed to preserve that routed port.

## Windows and debugger transports

- `auto` prefers **SSH** whenever the guest is reachable over SSH:
  - `windows run` / `windows ps`: `ssh` -> `serial`
  - `windows push`: `ssh` -> `proxy` (managed `win_push` / `dpush`) -> `serial`
  - `windows pull`: `ssh` -> `serial`
- `ssh` runs commands via OpenSSH (`BatchMode=yes`) and transfers files via
  `scp` with SHA-256 verification. Pass `--transport serial` (or `proxy` for
  `push`) to override `auto`, or set `AURORADBG_SSH=0` / `ssh_enabled = false`.
- `serial` is CRC-framed over the vUART and retries by request identity;
  `windows recovery-*` uses the separate HMAC-SHA256 authenticated WinPE
  recovery protocol with `--key-file`.
- `proxy` uses the managed hypervisor `win_push` page-table transfer path.
- Host pulls use exclusive creation (`O_CREAT | O_EXCL`) and never overwrite
  existing evidence.

Managed hypervisor calls interrupt through Aura's supported API and execute on
the paused HV thread. No command text is injected into a REPL.

Debugger and capture options:

- `abg fb [OUTPUT]` — capture the guest framebuffer to a PNG (default
  `/tmp/abgfb.png`) using only the Python standard library
- `abg hv gdb start` — Aura EL1/EL2 GDB server
- `abg windows kd start --port 50000` — exclusive raw vUART KD bridge
- `abg windbg start` — headless DbgEng client in a Windows QEMU debugger VM
  (see [`docs/WINDBG.md`](docs/WINDBG.md))

KD and the framed Windows agent cannot share a byte stream; `abg` enforces
exclusive ownership.

## Recovery

VDM recovery is intentionally explicit because it resets hardware. The
privileged helper accepts only `nop`, `reboot`, and (on the integrated helper)
internal `recover-reboot`; it never runs a shell or accepts a caller-supplied
executable path.

```sh
make -C native/vdm
sudo make -C native/vdm install
```

Managed Windows shutdown waits for an OS-originated PSCI `SYSTEM_OFF` boundary,
performs recovery, and chainloads the latest verified Aura artifact. A fault or
failed recovery remains a nonzero outcome.

## Verification policy

Unit and native-helper tests are offline. A boot, proxy probe, Windows command,
file transfer, or VDM action occurs only after the matching CLI command is
explicitly issued. See [`docs/architecture.md`](docs/architecture.md) for
ownership and state rules.
