# Internal ANS WinPE deployment lane

This is the minimal migration of the proven appended-WinPE ANS workflow. It
does not import the old multi-profile framework and does not change the Mu GPU
or wireless policy.

The base WIM must contain WinPE PowerShell, WMI, and Storage cmdlets because
the BCD repair uses `SetQualifiedPartitionDeviceElement` and verifies the
measured GPT disk and partition GUIDs before writing anything. The currently
archived common WIM at
`/path/to/Glass/build/winpe/common/...` does not
contain PowerShell and is intentionally rejected.

Build a host-only image from a suitable trusted base and sealed internal-boot
AppleNvme stage:

```sh
BASE_WINPE_WIM=/absolute/path/to/boot.wim \
APPLE_NVME_INTERNAL_STAGE=/absolute/path/to/internal-boot-stage \
tools/build-j414s-ans-internal-winpe.sh
```

The builder prints the exact `--winpe-image` and
`--winpe-image-sha256` launch arguments. WinPE loads AppleNvme from `X:` and
prints a disk/volume inventory, then enters `cmd.exe`. It never invokes the
write path automatically. Run `prepare-apple-nvme-internal-boot.cmd` without
`APPLY-CONFIRMED` first; the apply form remains an explicit operator action.
