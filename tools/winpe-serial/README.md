# Authenticated J414s WinPE serial recovery

This recovery image loads the exact immutable `AppleSerial` package used by
full Windows, opens `COM1`, and starts a native ARM64 command server. It works
with a plain WinPE image through `cmd.exe`; if WinPE-PowerShell is installed,
the same server also accepts PowerShell scripts.

The channel is designed for a noisy Aura vUART rather than a reliable terminal:

- every command and response frame is authenticated with HMAC-SHA256 using a
  per-image 256-bit key and a fresh boot nonce;
- requests are base64, bounded to 64 KiB, ordered, chunked, and acknowledged;
- stdout and stderr use distinct authenticated streaming frames;
- children run in a kill-on-close job with a 120-second default deadline and a
  16 MiB combined-output limit;
- one command executes at a time, sequence reuse fails closed, and an exact
  completed retry returns its authenticated terminal result without executing
  twice;
- overlong, malformed, unauthenticated, stale-session, and unknown frames are
  discarded or rejected before command execution.

The key is intentionally not accepted on the command line and is never logged.
Anyone who can read the sealed RAM image can recover the key, so this protects
the live physical serial control path; it is not a substitute for controlling
access to build artifacts.

## Build

Generate a new key with owner-only permissions, then build the separate image:

```sh
umask 077
openssl rand -hex 32 > /secure/path/j414s-winpe-recovery.key
WINDOWS_SETUP_TREE=/path/to/windows-arm64-setup-tree \
AURORA_WINPE_SERIAL_KEY_FILE=/secure/path/j414s-winpe-recovery.key \
  ./tools/build-j414s-serial-recovery-winpe.sh
```

`WINDOWS_SETUP_TREE` (pointing to an extracted Windows ARM64 setup tree used by
`tools/build-winpe-fat-ramdisk.sh`) and `AURORA_WINPE_SERIAL_KEY_FILE` are both
required.

The builder verifies the signed `build/apple-serial-stage` package, cross-builds
and audits the ARM64 server, injects only the new recovery shell and sealed
assets, reads every asset back from the WIM byte-for-byte, and creates a pinned
RAM-disk image. It neither invokes QEMU nor contacts hardware. Set
`BASE_WINPE_DIR`, `BASE_WINPE_WIM`, `WINPE_BOOT_BCD`, or `APPLE_SERIAL_STAGE`
only when deliberately selecting another pinned input.

The current hardware-proven v17 base does not contain PowerShell. Its manifest
therefore reports `powershell=0`, and `recovery-run` is the available shell.
Supplying a properly PowerShell-serviced ARM64 WIM enables `recovery-ps`
automatically without changing the agent.

## Use through ABG

Boot the resulting RAM disk through the existing hash-pinned `--winpe-image`
flow. Once `abg windows status` reports `winpe_recovery_ready_at`, use the
daemon-owned vUART; do not open the serial device in a second process:

```sh
abg windows recovery-info \
  --key-file build/j414s-serial-recovery-winpe-v1/aurora-winpe-recovery.key
abg windows recovery-run "drvload X:\\package\\AppleNvme.inf" \
  --key-file build/j414s-serial-recovery-winpe-v1/aurora-winpe-recovery.key
abg windows recovery-run "diskpart /s X:\\my-read-only-audit.txt" \
  --key-file build/j414s-serial-recovery-winpe-v1/aurora-winpe-recovery.key
```

Command authorization is deliberately explicit: normal `abg windows run/ps`
does not fall through to recovery mode, and recovery commands require the
owner-only key path on every call.
