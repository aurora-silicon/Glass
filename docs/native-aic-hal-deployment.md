# Native AIC HAL deployment runbook

Use two separate WinPE lanes. The live-HAL canary initializes the candidate as
WinPE's own HAL extension and never writes internal storage. Run it before any
internal deployment. The offline installer/recovery lane keeps its known-good
WinPE environment, loads only `AppleNvme.sys`, and replaces the offline
System32 DLL when needed.

## Invariants

- Pin the signed candidate, its SHA-256, the accepted installed preimage
  SHA-256 values, the known-good rollback HAL, read gate, WinPE WIM, BCD,
  Aura artifacts, and Mu artifacts.
- Keep `winpeshl.ini` on `cmd.exe /k`; every success and failure must remain
  visible. The installer must not reboot, shut down, or modify BCD.
- Load only AppleNvme, run `aurora-readgate.exe --locate-windows`, and require
  one measured GPT plus one Windows volume before any offline write.
- Repair `Control\OSExtensionDatabase\VEN_APPL&DEV_0008` in every selectable
  control set before replacing the DLL.
- Verify the copied target by exact SHA-256. Restore and verify the known-good
  baseline if a fresh copy or readback fails.
- WinPE's extracted `certutil.exe` can print `(null)` localization lines before
  the digest. Search the output with WinPE's available `find.exe` for the full
  expected 64-hex digest; never use the first output token as the hash and do
  not assume `findstr.exe` exists.
- Keep reboot as a separate host action; never make it an installer side effect.

## Build the RAM-only live-HAL canary

Build and sign the hardware candidate, then construct the canary:

```sh
AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace \
  tools/internal/driver/build-aic2-halext-macos.sh
tools/sign-aic2-halext-macos.sh
sh drivers/AppleAic/tests/run-host-tests.sh
tools/build-j414s-aic-hal-canary-winpe.sh
```

The builder starts from the exact hardware-proven v17 WinPE, exports only its
booted image, adds the signed DLL at
`Windows\System32\HalExtAppleInterruptController.dll`, binds the exact bare
module filename `HalExtAppleInterruptController.dll` under
`VEN_APPL&DEV_0008` in WinPE's own SYSTEM hive, and reads the WIM and completed
GPT/FAT image back. An NT path such as `\SystemRoot\System32\...` is not an
equivalent OSEDB value and must be rejected. The canary action writes only to
`X:`. Reaching its shell proves only that WinPE started and the payload is
present; loading the HAL must be proven independently from live kernel state.

The FAT image uses 32 MiB rather than 128 MiB of build slack, and the WIM
contains only the boot image. Aura sends checksum-free USB memory writes in
1 MiB chunks and emits progress only every 16 MiB; a canary upload must not
regress to one persisted event per 8 KiB.

## Boot the RAM-only canary

Reboot the current guest with a separate host action, then launch the exact
image and sealed Aura/Mu pair (`abg boot start` still names the Aura artifact
flag `--m1n1-artifacts`):

```sh
abg boot start --profile internal-storage-gpu-noacpi \
  --m1n1-artifacts /absolute/path/to/sealed-m1n1/artifacts \
  --mu-artifacts /absolute/path/to/sealed-mu/artifacts \
  --winpe-image /absolute/path/to/j414s-aic-hal-live-winpe-canary-v1.img \
  --winpe-image-sha256 IMAGE_SHA256
```

The held framebuffer must reach all of:

```text
AURORA_AIC_CANARY_HAL_PAYLOAD_PRESENT
AURORA_AIC_CANARY_NVME_LOAD_END rc=0
AURORA_AIC_CANARY_READ_GATE_END rc=0
AURORA_AIC_CANARY_GUEST_PASS
```

Then require all three host-side proofs:

```sh
abg windows call win_msi_halext --timeout 120
abg windows call win_msi_lines --timeout 120
abg windows debug aic-aliases --timeout 120
```

The loaded module must be `HalExtAppleInterruptController`, its map anchor must
match, every selected-controller callback must resolve exactly into that live
HAL image, its private data must be in the HAL image, its capability mask must
be the native AIC `0x72`, and the parsed alias snapshot must be present. On the
pinned Windows 26200 path, `KnownType=4` is intentional: the HAL preserves the
mature GICv3-shaped Unit-0 record after Windows has materialized fixed routing,
then replaces its complete function table and private data with AIC. Therefore
the enum alone is not a discriminator. An inbox GICv3 owner retains kernel
callbacks and typically capabilities `0x82b`; that is a failed canary even if
AppleNvme and the read gate pass. If progress stops, capture
`abg hv state --all --symbols` before continuing or rebooting. Do not deploy
the candidate to internal Windows unless both the guest and host gates pass.

## Build and verify the offline installer

Update the pinned hashes and candidate path in:

- `integration/hardware/m2-pro/ans-nvme/aic-hal-candidate-install.cmd`
- `tools/build-j414s-aic-hal-candidate-winpe.sh`

Then run:

```sh
sh drivers/AppleAic/tests/run-host-tests.sh
./tools/build-j414s-aic-hal-candidate-winpe.sh
```

The builder runs the complete native-AIC host tests, verifies Authenticode,
extracts every critical WIM member for byte comparison, mounts the completed
GPT/FAT image read-only, and prints the final image SHA-256.

## Boot the offline installer

First issue the hardware reboot when a live guest owns the proxy:

```sh
abg vdm reboot
```

Launch with exact artifact and image pins:

```sh
abg boot start --profile internal-storage-gpu-noacpi \
  --m1n1-artifacts /absolute/path/to/sealed-m1n1/artifacts \
  --mu-artifacts /absolute/path/to/sealed-mu/artifacts \
  --winpe-image /absolute/path/to/candidate-winpe.img \
  --winpe-image-sha256 IMAGE_SHA256
```

Verify the held result without a guest agent:

```sh
abg windows debug modules --timeout 120
abg windows debug pnp 'AppleNvme|NTAS2003|NVME' 500 --timeout 120
abg windows debug framebuffer aic-hal-install --timeout 120
```

Proceed only after the framebuffer reports
`AURORA_AIC_CANDIDATE_INSTALLED` (or exact idempotent
`AURORA_AIC_CANDIDATE_ALREADY_INSTALLED`) and the candidate SHA-256.

## Boot and validate Windows

Reboot only after the installer pass marker, then launch the same pinned Aura
and Mu artifacts without `--winpe-image`, retaining the
`internal-storage-gpu-noacpi` profile until native AIC passes sustained
hardware validation. Do not use the PowerShell agent. Require raw `ssh j414s`,
verify the live System32 HAL hash, and exercise login keyboard, trackpad,
Ethernet, multi-CPU load, idle, and repeated cold boots. Capture
`abg hv state --all --symbols` before disturbing any hang.

If the candidate prevents boot, use the known-good recovery WinPE plus
AppleNvme to replace the offline System32 HAL; do not alter the WinPE HAL or
the internal BCD.
