# Apple ANS/NVMe storage driver

ARM64 StorPort miniport (`0.27.14.3`, `Class = SCSIAdapter`) for Apple's ANS
internal-storage coprocessor. ANS uses an ASC/RTKit firmware endpoint in front
of an Apple-modified NVMe controller; it is not a standard PCIe NVMe device.

> Internal-storage testing can destroy data. Use a backed-up installation until
> read/write, reset, sleep, hibernate, crash dump, and power-loss qualification
> has passed for the target hardware.

## Supported controller models and ACPI HWIDs

- **`ACPI\NTAS1000` (`AppleNvmeT8015`, `profile=t8015;sart=0`):** T8015
  conventional submission queues with 128-byte I/O entries and SART v0.
- **`ACPI\NTAS2002` (`AppleNvmeSart2`, `profile=modern;sart=2`):** M1 (`T8103`)
  linear tag-indexed submission queues, Apple NVMMU TCBs, 64-byte SQE / 16-byte
  CQE formats, and SART v2.
- **`ACPI\NTAS2003` (`AppleNvmeSart3`, `profile=modern;sart=3`):** M1 Pro
  through M5 (`T6000`–`T8142`), covering single-BAR linear NVMMU (`T603x`
  omitting `+0x24008`), ASCWrap-v6 split `nvme-secure-bar` (`T6040`/`T6041`/
  `T8142`), and SART v3.
- **`ACPI\NTAS2004` (`AppleNvmeSart4`, `profile=modern;sart=4`):** M5 Pro/Max
  (`T6050`/`T6051`) and M6 (`T8152`, `nvme-secure-reg-layout` + ASCWrap-v8)
  with SART v4 (widened stride: `CONFIG` `+0x00`, `PADDR` `+0x60`, `SIZE`
  `+0xc0`).

Per-SART `StartType` is sealed by `tools/internal/driver/build-apple-nvme-macos.sh`
(`3` DEMAND by default; `0` BOOT_START only when built with
`NTASI_APPLE_NVME_INTERNAL_BOOT=1` and `NTASI_APPLE_NVME_BOOT_SART`), while
`SPSVCINST_ASSOCSERVICE_NOCLOBBER_STARTTYPE` (`0x12`) preserves an existing
`Start=0` boot service across upgrades.

Generation, resources, queue model, SART layout, and interrupt routing are
platform data. `AppleNvme.c` also resolves ANS PMGR power-domain layouts
dynamically from the live ADT (`ResolveLiveAdtPmgrLayout`) and gates all
ASC/mailbox/NVMe/SART MMIO behind PMGR preflight proof (`PmgrDomainsActive`).
Unknown hardware fails closed.

## Status

- **Async interrupt-driven I/O (QD ≤ 64):** Normal Windows I/O runs in
  full-duplex StorPort mode (`StorSynchronizeFullDuplex`,
  `MultipleRequestPerLu = TRUE`, SPC-4 `CmdQue = 1`) with interrupt-driven
  completions and asynchronous tagged I/O up to **QD ≤ 64**
  (`APPLE_NVME_ASYNC_MAX_SLOTS = 64`), with atomic slot ownership and
  fail-closed stop/reset/restart transitions in `AppleNvmeAsyncCore.h`.
  Queue depth defaults to the controller profile's safe non-admin tag limit
  (`secure-bar` defaults conservatively to `1` and may be overridden via `qd=N`
  in `DriverParameter`, capped at 64). Crash-dump and hibernation paths remain
  half-duplex QD=1 polled (`MultipleRequestPerLu = FALSE`,
  `StorSynchronizeHalfDuplex`).
- **Modern Standby / SoC sleep (`AppleNvmeSleepCore.{c,h}`):** Participates in
  the SoC sleep gate (`include/AppleSocSleepGate.h`) as the ANS member. On
  runtime D3 (`SRB_FUNCTION_POWER` without a system power transition), flushes,
  quiesces, sends NVMe shutdown notification with `SHN = 3` while keeping
  `CC.EN` set, snapshots SART entries, leaves RTKit running / SART open, and
  votes ready (`AppleSocSleepMemberStopped`). On D0 return, revokes the vote
  and inspects the ASC run bit: if still running, re-initializes the controller;
  if Aura idled/powered off ANS, replays saved SART entries, re-enables mailbox
  receive, runs RTKit warm restart (`ntasi_ans_sleep_restart`), and restarts
  the controller without issuing a PMGR reset.
- **Warm handoff:** Adopts preserved coprocessor/SART state from firmware while
  constructing fresh controller queues.
- **Crash dump:** Source/build contracts are implemented (consumes the
  StorPort-provided dump region and avoids normal PnP allocation, telemetry,
  mapping, passive initialization, and destructive reset paths). Physical
  crash-dump qualification remains pending per target: verify Event 46 is
  absent, force a controlled bugcheck, and open the dump with matching symbols.
- **Host-tested:** Portable command, queue, PRP, block, SCSI policy, hibernate,
  async reset, SART, RTKit, sleep, and telemetry suites pass strict warnings
  and Clang ASan/UBSan. The ARM64 StorPort image builds at `/W4 /WX`.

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

- `AppleNvme.c`, `.h`, `.inx`: StorPort adapter, live-ADT PMGR discovery,
  async ISR/DPC completion path, and target integration.
- `AppleNvmeAsyncCore.h`: atomic async slot ownership and fail-closed
  stop/reset/restart policy.
- `AppleNvmeCore.{c,h}`, `AppleNvmeControllerCore.{c,h}`: controller commands,
  registers, queues, TCBs, and tag limits.
- `AppleNvmeBlockCore.{c,h}`, `AppleNvmePrpCore.{c,h}`,
  `AppleNvmeScsiPolicyCore.{c,h}`: block, scatter/gather, and SCSI policy logic.
- `AppleNvmeHibernateCore.{c,h}`, `AppleNvmeSleepCore.{c,h}`: S4 range
  sealing and Modern Standby SoC sleep park/warm-restart state machine.
- `AppleNvmeTelemetry.h`, `AppleNvmeStartTelemetry.layout.json`: start and
  failure telemetry record.
- `tests/`: strict-warning and Clang ASan/UBSan suites (10 test binaries
  covering controller, block, PRP, SCSI policy, hibernate, async reset,
  end-to-end ANS + sleep, start telemetry, and RTKit runtime).

## Build and test

```sh
tools/driver test nvme
tools/driver build nvme
tools/driver verify nvme -- build/apple-nvme-stage
```

(`tools/driver verify nvme` defaults to `build/apple-nvme-stage` when no stage
path is passed; stages are built with
`tools/internal/driver/stage-apple-nvme-windows.sh`.)

Core code is MIT-derived from Aura (inherited Asahi m1n1) and cross-checked
against Asahi Linux's Apple NVMe implementation.
