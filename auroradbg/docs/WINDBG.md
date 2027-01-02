# Headless WinDbg in QEMU

This adds a simple way to debug a Windows kernel or driver without opening a
WinDbg window.

There are two small pieces:

1. A Windows VM runs `kd.exe`, Microsoft's console version of the DbgEng
   engine.
2. `abg` starts that VM and connects its COM1 to either the real Mac Windows
   serial debugger port or a second Windows QEMU VM.

The KD stream is binary. `abg` passes it byte-for-byte and never treats it as
text.

## Prepare the debugger VM

Use a disposable copy or overlay of a Windows ARM64 disk. Boot it once and
install [WinDbg from Microsoft](https://aka.ms/windbg/download):

```powershell
winget install --id Microsoft.WinDbg --exact
```

Then copy `Tools/windows/aurora-windbg-agent.ps1` and
`Tools/windows/install-windbg-agent.ps1` (paths relative to `auroradbg/`, i.e.
`auroradbg/Tools/windows/...`) into the debugger VM and run this as
an administrator. For the normal Windows `virt` machine, use TCP control:

```powershell
.\install-windbg-agent.ps1 -Source .\aurora-windbg-agent.ps1 -ControlSerial '' -InstallWinDbg
```

The installer creates a startup task named `AuroraWinDbgAgent`. It listens on
TCP port 5959 for control messages. The actual kernel debugger traffic uses the
VM's emulated `COM1`; keeping JSON control separate prevents it from mixing
with binary KD traffic.

Serial control is available with `--control-transport serial` when the
debugger VM really exposes a second Windows COM port as `COM2`. The standard
ARM64 `virt` machine exposes COM1 but not a usable COM2, so TCP is the safe
default. TCP mode needs QEMU user networking; stock Homebrew QEMU provides it.

## Prepare a Windows target

Run this in the target Windows VM, or on the physical Windows install when
using the Mac target. These are Microsoft's normal serial KD settings (see
the [DbgSettings documentation](https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/bcdedit--dbgsettings)):

```text
bcdedit /debug on
bcdedit /dbgsettings serial debugport:1 baudrate:115200
```

Restart Windows after changing BCD. Port `1` means `COM1`.

For a QEMU target, use a separate overlay so a crash or a bad driver cannot
damage the base disk:

```sh
qemu-img create -f qcow2 -F qcow2 -b windows-base.qcow2 windows-target.qcow2
qemu-img create -f qcow2 -F qcow2 -b windows-base.qcow2 windows-debugger.qcow2
```

The two overlays must not be the same file.

## Start a QEMU target and a QEMU debugger

Give `abg` the debugger disk, target disk, and the ARM64 UEFI firmware:

```sh
abg windbg start \
  --target qemu \
  --debugger-disk /path/windows-debugger.qcow2 \
  --target-disk /path/windows-target.qcow2 \
  --debugger-firmware /path/edk2-aarch64-code.fd \
  --target-firmware /path/edk2-aarch64-code.fd \
  --qemu /opt/homebrew/bin/qemu-system-aarch64 \
  --control-transport tcp \
  --memory 4G --smp 2
```

`abg` starts the target first, creates a private Unix socket for its COM1,
then starts the debugger VM and connects its COM1 to that socket. When the
Windows-side agent is ready, the command returns `state: ready`.

### `abg windbg start` options

| Flag | Default | Purpose |
|---|---|---|
| `--target {mac,qemu}` | `mac` | Debug the physical Mac vUART (`mac`) or a second QEMU VM (`qemu`). |
| `--debugger-disk PATH` | *(required)* | QCOW2/raw disk image for the Windows debugger VM. |
| `--debugger-firmware PATH` | *(required)* | ARM64 UEFI firmware (`edk2-aarch64-code.fd`) for the debugger VM. |
| `--target-disk PATH` | — | Disk image for the QEMU target VM (`--target qemu`). |
| `--target-firmware PATH` | — | ARM64 UEFI firmware for the QEMU target VM (`--target qemu`). |
| `--qemu PATH` | *(auto)* | QEMU binary (`qemu-system-aarch64`) for the debugger VM. |
| `--target-qemu PATH` | *(same as `--qemu`)* | Separate QEMU binary override for the QEMU target VM. |
| `--accel {hvf,tcg}` | `hvf` | QEMU accelerator. |
| `--kernel-irqchip {auto,on,off}` | `auto` | HVF GIC setting (`auto` selects `off` for the patched Asahi QEMU build). |
| `--memory SIZE` | `4G` | RAM for both VMs unless overridden by `--target-memory`. |
| `--target-memory SIZE` | *(same as `--memory`)* | RAM override for the QEMU target VM. |
| `--smp N` | `2` | vCPUs for both VMs unless overridden by `--target-smp`. |
| `--target-smp N` | *(same as `--smp`)* | vCPU override for the QEMU target VM. |
| `--kd-port PORT` | `50000` | Loopback TCP port for the Mac vUART KD bridge (`--target mac`). |
| `--control-port PORT` | `50001` | Host loopback TCP port forwarded to `--guest-control-port` (`--control-transport tcp`). |
| `--guest-control-port PORT` | `5959` | TCP port where `aurora-windbg-agent.ps1` listens inside the debugger VM. |
| `--control-transport {serial,tcp}` | `tcp` | Debugger-agent control channel (`tcp` is the standard ARM64 `virt` path). |
| `--control-socket PATH` | *(auto)* | Unix socket path when using `--control-transport serial`. |
| `--target-socket PATH` | *(auto)* | Unix socket path connecting target and debugger COM1 (`--target qemu`). |
| `--symbols PATH` | — | Symbol search path passed to `kd.exe`. |
| `--agent-timeout SEC` | `180` | Seconds to wait for the debugger VM agent to report ready. |
| `--qemu-arg ARG` | `[]` | Repeatable extra argument appended to the QEMU command line. |

## Debug

```sh
abg windbg status
abg windbg exec 'lm' [--timeout 120]
abg windbg exec '!analyze -v'
abg windbg break
abg windbg continue
abg windbg events [--limit 100] --wait 2
```

Commands are sent to `kd.exe`. Output arrives as debugger events, so a long
command such as `!analyze -v` may still be producing output after the command
request is accepted. `events` shows that output.

When finished:

```sh
abg windbg stop
```

QEMU logs and the session description are kept below the ABG state directory,
normally `~/Library/Application Support/AuroraDbg/windbg/`. The physical Mac
path also records the raw KD capture below its `logs/` directory.

## Debug the physical Mac Windows target

Boot Windows on the Mac with kernel debugging enabled, then start only the
debugger VM:

```sh
abg windbg start \
  --target mac \
  --debugger-disk /path/windows-debugger.qcow2 \
  --debugger-firmware /path/edk2-aarch64-code.fd \
  --qemu /opt/homebrew/bin/qemu-system-aarch64 \
  --control-transport tcp
```

In this mode `abg` temporarily changes the existing Windows vUART into an
exclusive raw KD bridge. Normal `abg windows ...` serial-agent commands are
unavailable until `abg windbg stop` returns the vUART to agent mode.

## Common problems

* `debugger control agent did not listen`: the debugger VM did not boot, the
  startup task is missing, or Windows firewall is blocking TCP 5959.
* `kd.exe was not found`: install WinDbg or the Windows SDK Debugging Tools in
  the debugger VM.
* `KD socket already exists`: a previous run left a stale QEMU socket. Check
  `abg windbg status`, then remove only the path named by the status output.
* No kernel prompt: confirm the target has `/debug on`, `debugport:1`, and
  `baudrate:115200`, and that the debugger VM's COM1 is wired by `abg`.
