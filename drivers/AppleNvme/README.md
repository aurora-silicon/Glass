# Apple ANS/NVMe storage driver

ARM64 StorPort driver for Apple's ANS internal-storage coprocessor. ANS uses an
ASC/RTKit firmware endpoint in front of an Apple-modified NVMe controller; it
is not a standard PCIe NVMe device.

> Internal-storage testing can destroy data. Use a backed-up installation until
> read/write, reset, sleep, hibernate, crash dump, and power-loss qualification
> has passed for the target hardware.

## Supported controller models

- T8015: conventional submission queues with 128-byte I/O entries.
- T8103 and later ANS2/ANS3: linear tag-indexed submission queues, Apple NVMMU
  TCBs, and 64-byte SQE/16-byte CQE formats.
- SART v0/v2/v3 runtime allocation without disturbing firmware-owned entries.

Generation, resources, queue model, SART layout, and interrupt routing are
platform data. Unknown hardware fails closed.

## Status

- Portable command, queue, PRP, block, SART, RTKit, adoption, and concurrency
  logic is host-tested with sanitizers.
- The ARM64 StorPort image builds at `/W4 /WX` and the Mu firmware driver uses
  the shared contracts.
- Warm handoff adopts the preserved coprocessor/SART state but constructs fresh
  controller queues.
- Crash-dump source/build contracts are implemented: dump mode consumes the
  StorPort-provided region and avoids normal PnP allocation, telemetry, mapping,
  passive initialization, and destructive reset paths.
- Physical crash-dump qualification remains pending: verify Event 46 is absent,
  force a controlled bugcheck, and open the resulting dump with matching
  symbols.

## Hibernation bounds

S4 is opt-in. On a backed-up test installation, append
`hiber=1;hiber_ranges=FIRST-LAST` to the existing device `DriverParameter`.
Use decimal, inclusive logical block addresses for the one verified Windows
partition. Derive them from the boot disk's partition offset, size and logical
sector size. Check alignment and partition boundaries against firmware. Never
reuse a range from a different disk. A restart loads the new policy.

The live adapter seals the range for the polled hibernate and resume copies.
Ordinary Windows I/O keeps its existing policy, including access to the EFI
system partition. The legacy `write_ranges` setting restricts live writes too.
Do not combine it or `readonly=1` with `hiber_ranges`. Conflicting, repeated or
invalid S4 ranges disable hibernation in the published dump context without
affecting live I/O or crash-dump metadata. A hibernation copy without a valid
write range refuses to start.

Use the same compatible firmware, memory layout and boot options on both
sides of an S4 cycle. Verify boot time, continued process identities, resume
events, disk errors and device operation. A platform power-off alone does
not establish that Windows resumed. Revert the setting on a failed test and
restart with the original policy before returning the machine to service.

On the J813 with Windows 11 build 26200, Hyper-V, and VBS enabled, the scoped
range eliminated the disk event 51 warnings and completed consecutive S4
hibernate/resume cycles to the same Windows session without storage errors
when paired with the corresponding Aura S4 resume and `AppleCentauriBus`
cold-handoff fixes. Keep S4 opt-in and validate a backed-up installation
whenever changing firmware, boot layout, or storage policy.

## Layout

- `AppleNvme.c`, `.h`, `.inx`: StorPort adapter and target integration.
- `AppleNvmeCore.c`, `.h`: controller commands, registers, queues, and TCBs.
- `AppleNvmeBlockCore.c`, `AppleNvmePrpCore.c`: block and scatter/gather logic.
- RTKit/SART/adoption cores: coprocessor lifecycle and warm handoff.
- `AppleNvmeTelemetry.h`: start and failure evidence.
- `tests/`: normal, sanitizer, race, ABI, dump, and package contracts.

The Windows path remains serialized/polling with one acknowledged completion;
fully concurrent tags and interrupt-driven completion are later performance
work. Physical write semantics remain part of the qualification boundary.

## Build and test

```sh
drivers/AppleNvme/tests/run-host-tests.sh
tools/driver build nvme
tools/driver verify nvme -- build/apple-nvme-readonly-stage
```

Core code is MIT-derived from Aura (inherited Asahi m1n1) and cross-checked against Asahi's maintained
Apple NVMe implementation.
