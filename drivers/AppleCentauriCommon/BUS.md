# N1 exclusive bus backend

The Windows backend uses a dedicated ACPI-enumerated bus owner
(`AppleCentauriBus.sys`, `DriverVer = 0.2.14.1`, `ACPI\AURA8130`). Mu grants it
the N1 host-controller resources exclusively instead of exposing that controller
through the generic PCI root. The driver never rewrites bus numbers, BARs, or
MSI capabilities belonging to `pci.sys`. Radio PDOs (`AURORA\N1ALPHA` and
`AURORA\N1BETA`) remain normal PnP devices and receive
`GUID_CENTAURI_PLATFORM_INTERFACE`, optional `GUID_CENTAURI_INTERRUPT_INTERFACE`
(Alpha), and a read-only cached PCI identity interface.

## Failure model written before implementation

- A missing, duplicate, overlapping, translated-to-another-address or wrong-size
  ACPI resource must fail before mapping or changing hardware. `ACPI\AURA8130`
  is the canonical exclusive-ownership ACPI ID across N1 Macs; a registry switch
  cannot grant ownership. Mu must exclude the same controller from PCI/MCFG
  enumeration.
- Firmware must be read from the fixed system-driver path, bounded to 64 MiB,
  checked against the provisioned SHA-256, and held immutable through boot.
  Missing or mismatched provenance must fail before hardware startup.
- Allocation must preserve the original kernel allocation token, ensure the
  physical address is 16-KiB aligned and below the DART PA limit (the CPU VA
  needs only natural alignment; Windows maps contiguous memory at 4 KiB),
  and free only through the core's confirmed-drain path.
- A cyclic/invalid capability list, incorrect root/endpoint identity, disabled
  bridge window or BAR outside the granted aperture must prevent startup.
  Both halves of a 64-bit BAR's sizing mask must be validated, and assigned
  BARs, bridge windows, MSI addresses and bus-master enable require readback.
  A failed cycle after releasing PERST must not leave software claiming that
  reset is still asserted; a subsequent global drain must assert it again.
- The measured Linux port sequence must cease endpoint configuration accesses
  while the link is down, retain DMA allocations, restore bridge windows before
  endpoint configuration and check the waits that sequence requires (GPIO
  readback, PHY handshakes, port RUN, LTSSM L0, endpoint identity). A timeout
  there must stop the sequence and retain affected memory. Waits that Linux
  does not require are recorded, not required; see
  [the J813 port cycle note](../../docs/j813-n1-port-cycle.md).
- Clearing BME or seeing Transactions Pending clear alone is not a DMA-drain
  certificate. Stopping one radio therefore clears its BME and MSI enable, waits
  for its pending transactions and still reports failure, so its memory stays
  pinned until the global drain. The radio gets no function reset: its firmware
  is still running, Linux sends none when it stops a radio, and on J815 the
  function did not identify 100 ms after one. Global drain uses asserted PERST
  (GPIO readback) with the root port's command register and secondary bus
  cleared (readback). Link-down indicators are evidence only: on J813 hardware
  `PORT+0x804` bit 2 did not clear in time. No silent fallback or sleep-only
  reclamation is permitted.
- Child PDOs must be bound before publishing the platform interface. Removal
  must stop new queries, retain outstanding interface users, and keep MMIO and
  DMA resources pinned when the provider cannot stop safely.
  Each configuration-interface reference must retain its child context as
  well as the parent bus. Identity reads must not race a bridge reset or touch
  a removed MMIO aperture; the radio consumers need only a cached PCI header.
- A build is not a boot. Offline register traces and actual WDK compile/link
  evidence are required before any Aura -> Mu -> Windows hardware attempt.

Linux reference: `centauri_port.c`, `centauri_pci.c` and `centauri_ipc.c` at
`78828af3d92757f15a2fae3eeac3ed1e31d17970`. The port register sequence is a
behavioral reference; Windows resource and PnP ownership are implemented here.

## Sleep and hibernation (failure model written before the change)

Windows sends the radios D3, then this bus D3, then (on resume or an aborted
hibernation) this bus D0, then the radios D0. After S4 iBoot has cold-booted
the N1: Aura's handoff brought the link up again, the ROM is at stage 0, the
DART is reset. Memory, including every DMA page the core handed out, comes
back exactly as it was written to the image.

- S1. The bus D3 frees the core (provider stop: leases abandoned, DART
  disabled, every slot page released) while the radios still hold their
  context and window pages. Their D0 then writes rings into freed pool.
  The bus D3 must not release any page a radio still holds.
- S2. The N1 firmware accepts one IPC start per function per load
  (`Acquire` comment, `CEN_RECOVERY_REUSE`). A radio that starts its rings
  again on the same load never completes, warm or cold. The only way back
  is the owner reloading the firmware: a bus restart that re-enumerates both
  radios.
- S3. A radio D0 that touches the endpoint while PERST is asserted or the
  link is down (BAR or configuration access) can fault the CPU. Radio D0
  after D3 must not touch the endpoint at all.
- S4. The function-0 (Control) firmware keeps DMA running into its buffers
  while the image is written, so the image holds pages that changed under
  it. The bus D3 must clamp the whole N1 (PERST plus root port) the way
  release does, after the radios have quieted their functions. A radio that
  stops on its own leaves the core failed (quarantined); the Control firmware
  runs on, so the clamp must not depend on a healthy core. Seen on J815, before
  a hibernation or a shutdown: a D3 with the core in that state had no clamp.
  `tests/e2e/centauri-bus-sleep.py` runs the D3 and D0 callbacks.
- S5. The restart is spent against the crash-recovery budget (three per
  hour); a user who hibernates three times in an hour keeps Wi-Fi off. The
  resume restart must not count against that budget, and it is still at
  most one per start.
- S6. `WdfDeviceSetFailed` from inside this device's own `D0Entry` runs
  against a PnP state machine that is still completing the power-up. The
  restart is queued from a work item after `D0Entry` returns.
- S7. A raw `N1_RELINK_CALL` HVC (no capability probe, not on the boot CPU)
  sent from D0. Aura serves N1 calls on the boot CPU only, and old images
  answer INVALID. The relink belongs to prepare (`Relink`, probed and
  pinned), which the restart runs.
- S8. Resume after the first start failed: there is nothing to reload. The
  start fails in prepare then, and WDF releases such a device without ever
  calling D0 or D3. A D0 without a D3 before it still reports not-ready if the
  core is not ready, without a restart loop.
- S9. The clamp in D3 fails (PERST readback): the bus records it and still
  requests the restart on D0; release then retries the drain and keeps the
  pages pinned if it fails again (the existing rule above).
- S10. One radio is stopped (Bluetooth disabled in Device Manager), the other
  one runs, and the system goes through a warm D3. The core is failed since
  that stop, but the chip is up. A D0 that reports not-ready takes the running
  radio away until the next start of Windows. D3 therefore leaves the chip up
  as for a healthy core, and D0 looks at the chip: alive means go on, anything
  else means one reload.

## Restart budget (failure model written before the change)

The bus restarts itself at most three times per hour, so that a radio whose
firmware keeps failing does not reload the chip for ever.

- B1. Somebody switches a radio off and on, or updates its driver, and that is
  counted like a crash. Seen on J815: the fourth time within an hour left Wi-Fi
  with problem 10. The same for a radio that asks after a wake-up (S5).
- B2. Not counting those must not open a way around the limit. Every restart
  that nobody asked for comes with FAULT, START or TEST, and a reason the bus
  does not know counts too. A restart that is not counted must not push the
  time of a counted one out of the record. A radio that had failed before a
  sleep, was refused and asks again after it asks with FAULT, not RESUME:
  otherwise every wake-up reloads the chip, and the other radio with it. A
  Bluetooth that never worked does not ask at all: it would use up the limit
  and take Wi-Fi down for nothing.
- B3. After three faults the limit refuses the radio, and off and on is all the
  user can do. That has to work.
- B4. Two requests in one start, in any order, give one restart.
- B5. A record of another size or type, or one from before this change, must
  not refuse a restart by itself.

`tests/e2e/centauri-bus-recovery.py` runs the function that decides.

## Wi-Fi interrupts (failure model written before the change)

The N1 raises MSIs, but without an interrupt resource there is nobody to take
them: the function's MSI address is a page of ordinary memory and the Wi-Fi
driver finds its work by looking at the rings from timers, about 2,000 times a
second, idle or not. With an interrupt in the bus device's resources the port
turns every vector of the Wi-Fi function into that one interrupt line, the bus
passes it on, and the timers only stay as a slow safety net.

- I1. Firmware that describes no interrupt (every Mu so far). The device must
  start and behave exactly as before: MSIs go to the memory page, the radio
  polls.
- I2. More than one interrupt, a level-triggered, shared or message-signalled
  one. The port gives an edge and nothing in this driver can lower a level
  line. Refuse the resources before any hardware access.
- I3. The port does not take the routing (a register reads back differently).
  Wi-Fi without interrupts is better than no Wi-Fi: record it, put the MSI
  address back to the memory page and tell the radio there is no interrupt.
- I4. Every port cycle clears the routing registers, and the firmware boot
  cycles the port. The routing belongs to the function's prepare step, which
  runs after the cycle, each time.
- I5. The other function's vectors. Bluetooth keeps its memory page, so it
  never raises the line. Routing by function, not by port.
- I6. The interrupt arrives while the radio driver is going away: its callback
  must not run after unregistering returns, and must not run before it has
  registered. One spin lock around pointer and call.
- I7. The line fires before the radio has started its rings, or after it was
  quieted for standby. The callback must not touch the device then.
- I8. Old bus with a new radio driver, or the other way round. A field
  appended to the platform interface covers only the first: WDF refuses a
  requester with a smaller buffer than the registered interface, so an older
  Bluetooth or Wi-Fi driver would not start at all. The interrupt has an
  interface of its own that nobody has to ask for, and the platform interface
  stays as it is (`C_ASSERT` in `Centauri.h`).
- I9. An interrupt is lost, or the line never works (a hypervisor that does
  not pass it on). The safety poll must still find the work, and a radio that
  keeps finding work without interrupts must go back to polling at the old
  rate by itself.
- I10. Work that arrives between "ring looked empty" and "interrupt wanted
  again", or a request to poll that arrives while the poll is running, must
  not wait for the next safety poll.
- I11. An interrupt per packet under load. The callback compares ring indices
  and wakes a queue only if NetAdapterCx asked for that; the long poll is
  started only for what the packet queues cannot take themselves.
- I12. A packet queue that stopped because a ring was full while completions
  were already in: their interrupt found nobody waiting. Arming the queue has
  to look again, and must not turn into a loop while the ring is still full or
  Windows has no buffers to give.
- I13. The bus is stopped and started on the same device object: the interrupt
  object belongs to one start and must not be used after its release.

## Link power saving (failure model written before the change)

An idle PCIe link can rest in L1 and its substates L1.1 and L1.2, where the
reference clock stops as well. Without it both ends stay awake all the time.
The bus driver owns the root port, so nothing else in Windows can turn it on:
`pci.sys` and the power plan's link setting never see this link.

- L1. The endpoint enters L1 before its firmware can handle it, or a radio is
  in the middle of its start. Power saving goes on only after Control has
  booted, all functions are prepared and no radio holds a lease yet; every
  start begins with it off.
- L2. One end uses a state the other does not have, or timings too short for
  it. Only what both capability registers offer is used. The common mode
  restore time and the power-on time are the larger of both sides, and the
  L1.2 threshold covers the whole way there and back, as Linux computes it. A
  power-on time in the reserved scale, or no latency reporting from function 0
  to the root port, rules L1.2 out.
- L3. Wrong order. Substates are changed only with L1 off; L1 goes on at the
  root port first and off at the endpoint first.
- L4. The port cycle or the clamp starts while the link sleeps, or the root
  port keeps substates on after PERST has cleared them at the endpoint: the
  link would wait for a clock request that never comes. The clamp switches
  power saving off at both ends before it touches anything else. If that does
  not read back, the clamp goes on (PERST is what certifies the drain) and
  records it in `cen_pcie.advisory`.
- L5. A register does not take the value. Everything is switched off again,
  latency reporting included, and the radios run as without power saving. It
  never fails a start. The switch for latency reporting exists in function 0
  only and stands for the whole chip; the radios' functions offer it as well,
  but theirs is reserved and reads 0 (seen on the MacBook Air 15" M5). The
  driver must not ask for it there, or it never switches power saving on.
- L6. A radio's function reset clears its share. The link idles only while
  every function allows it, so the drain of one radio sets that function's
  share again.
- L7. The firmware does not tolerate it. It is off unless the administrator
  sets `AppleCentauriBusLinkPower` to 1 on the device key; 0 and a restart of
  the device bring the old behaviour back. `AppleCentauriBusLinkPowerV1` keeps
  what was found and set.

Linux reference: `drivers/pci/pcie/aspm.c` with the `powersupersave` policy.

## Implementation and evidence

`AppleCentauriBus.sys` (`DriverVer = 0.2.14.1`) supplies the concrete KMDF bus
and host operations. It binds to `ACPI\AURA8130` across N1-capable Apple Silicon
SoCs (`T8142`, `T6050`/`T6051`, `T8152`, and future M6+ N1 chips) and requires
exactly six exclusive, untranslated `CM_RESOURCE_MEMORY_READ_WRITE` grants by
size: ECAM (`0x200000`), DART (`0x20000`), PORT (`0x4000`), PHY (`0x1000`),
PERST GPIO PAD (`0x4`), and the BAR window (`0x600000`), plus at most one
exclusive latched edge `CmResourceTypeInterrupt` (routed to Alpha) and optional
opaque `CmResourceTypeDevicePrivate` metadata (total 6–24 descriptors).

`AppleCentauriBusAdt.h` + `AppleCentauriValidateCrsWindows()` (`CentauriPlatformCore.h`)
validate the six `_CRS` bases against the live Aura EL2 ADT first (exact match
against `/arm-io/apcie`, `/arm-io/dart-apcie0` (`>= 0x20000`),
`pci-bridge0/function-perst`, and PCIe ranges; Gen2 uses `apcie` `reg[8]`/`reg[10]`,
Gen3 `apcie,t8152`/`apcie,gen3`/`dart,gen3` uses `reg[10]`/`reg[12]`). When full
live-ADT window discovery is unavailable, exact SoC baselines cover `T8142`
(`0x1cb0000000`, `0x488000000`, `0x488028000`, `0x48f010000`, `0x39a000300`,
`0xb80000000`), `T8152` (`0x1cb0000000`, `0x388000000`, `0x388028000`,
`0x38f010000`, PAD in `0x31a000000..0x31a044000`, `0xb80000000`), and
`T6050`/`T6051` (`0x1cb0000000`, `0x410000000`, `0x410028000`, `0x417010000`,
PAD in `0x29c000000..0x29c044000`, `0xb80000000`), followed by a chip-only
structural fallback for N1-capable SoCs. Unknown descriptor types and
missing/duplicate/spoofed ranges fail before firmware or MMIO access. The
admission boundary is replayed by `tests/e2e/centauri-bus-resources.py` (see
[the historical J813 resource admission note](../../docs/j813-n1-resource-admission.md)).

After Control boot, the bus publishes `AURORA\N1ALPHA` and `AURORA\N1BETA`
children. Each child supplies `GUID_CENTAURI_PLATFORM_INTERFACE` (128 bytes,
version 1) and a cached read-only `BUS_INTERFACE_STANDARD` PCI identity header;
`AURORA\N1ALPHA` also supplies `GUID_CENTAURI_INTERRUPT_INTERFACE`. A child
reports no PnP resources because its BAR lies inside the parent's exclusive
BAR-window grant (PnP arbitration rejects child sub-ranges with Code 12,
`0xC0000018`); the radio maps `Platform.BarStart`/`BarLength` instead. Both
parent and child are referenced while a configuration interface is held.

**Firmware loading and live-ADT board ID:** `LoadFirmware()` requires a valid
live ADT `/chosen/board-id` (`1..0xff`, failing closed if absent) and a 32-byte
`REG_BINARY` `FirmwareSha256` on the device key (provisioned via
[`tools/stage-aurora-vendorfw.ps1`](../../tools/stage-aurora-vendorfw.ps1)
`-ProvisionCentauriHash`). It tries
`\SystemRoot\System32\drivers\aurora-firmware\apple\centauri\<target-type>-ftab.bin`
first (from live ADT `target-type`), then SoC candidate fallbacks
(`j815`/`j813`/`AppleN1-25G76.ftab` on `T8142`; `j804-ftab.bin` on `T8152`;
`j714s`/`j716s`/`j714c`/`j716c`/`k114*`/`k116*-ftab.bin` on `T6050`/`T6051`),
verifying SHA-256 via CNG `BCryptHash` inside the loop. No firmware or hash
default is bundled.

**PCIe, Gen3 DART, and SoC-specific handling:** `CentauriPcieCore.c` accepts
Apple root-port DIDs `0x1000..0x10ff` (vendor `0x106b`) and BT function 2 IDs
`106b:1903` and `106b:1181`. On `T6050`/`T6051` (`p->t6050`), `cen_pcie_cycle()`
restores `port+0x3000..0x3008` RID2SID entries (`0x80000100 + i`); on `T8152`
(`p->t8152`), it selects `port+0x130 = 0x208` and sets `CEN_CORE_PROFILE_GEN3`,
forwarding Gen3 DART TLB invalidations (`CEN_DART_GEN3_TLBI_REG = 0x20000`) to
Aura EL2 via `N1_TLBI_CALL` on the boot CPU. For link power saving, L1.2
programs default 3.145 ms LTR limits (`0x10031003`) in function 0's LTR
extended capability (`0x18 + 0x04`) after PERST.

**Clamped reset recovery:** When PERST is held on an N1-capable SoC and Aura
acknowledges a version 1 relink as unavailable (for example under Hyper-V/NV2),
`ResetHeld()` verifies the clamped root port and inactive DART streams and asks
`AppleSmcGpio` to pulse the board's N1 reset via internal
`IOCTL_INTERNAL_APPLE_SMC_N1_RESET` (which validates the board and live ADT
`function-reset` provider under its SMC lock). No extra pulse occurs at firmware
stage 4.

**Sleep, Modern Standby SoC deep sleep, and S4 / Fast Startup:**
- **Warm S0ix (`WarmSuspended`):** On non-Hibernate/non-Shutdown D3, `BusD0Exit`
  leaves the N1 powered and sets `WarmSuspended = TRUE` (`BusMark 0x16`). On D0,
  `BusD0Entry` verifies liveness (`BusHardwarePowerLost`); if alive it resumes
  in place (`BusMark 0x15`), otherwise it quiets warm radios via `StandbyQuiet`
  and queues `ResumeWork` to reload the chip (`CEN_RECOVERY_RESUME`).
- **Modern Standby SoC deep sleep (`StandbyClamped`):** `AppleCentauriBus`
  subscribes to `AppleCpuFreqPep`'s `APPLE_SOC_SLEEP_GATE` callback and
  `GUID_CONSOLE_DISPLAY_STATE`. When the display is off during an active sleep
  epoch, `BusStandbyWork` invokes both radios' `RegisterStandby` callbacks, runs
  `cen_core_standby_quiesce()` (clamps N1 and disables DART SID0, `BusMark 0x17`),
  and queues `ResumeWork` when display turns on or the epoch ends (`BusMark 0x18`).
- **S4 Hibernate / Fast Startup (`Suspended` + `BusLiveColdHandoff`):** On
  `PowerActionHibernate` or `PowerActionShutdownOff` D3, `BusD0Exit` clamps the
  whole N1 (`BusMark 0x12`) and marks `Suspended = TRUE`; D0 queues `ResumeWork`
  without spending the 3/hour fault budget. During post-S4 teardown in
  `BusRelease`, `BusLiveColdHandoff()` checks whether Aura already handed off a
  fresh cold-ROM link (PERST# released, link up, BME clear, Control stage 0,
  DART SID0 disabled) and preserves it (`BusMark 0x29`) so teardown does not
  re-clamp the freshly cold-booted endpoint under Hyper-V/NV2.

**Diagnostics written to `ACPI\AURA8130`'s device key:**
- `AppleCentauriBusStartV1` (12 ULONGs, magic `CBS1`, decoded by
  [`tools/decode-centauri-bus-start.py`](../../tools/decode-centauri-bus-start.py)):
  phase, status, PCIe step, last wait value, advisory mask, GPIO pad, lanes,
  core phase, core error, flags (clamped/link_up/failed/drain/recovery/relinked/cold/irq),
  handoff pad.
- `AppleCentauriBusResetV1` (7 ULONGs, magic `0x3152424E`): reset step (0–4),
  reset status, ROM read result, ROM stage, start phase, start status.
- `AppleCentauriBusSnapV1` (`CBN1`), `AppleCentauriBusRelinkV1` (`CBR1`),
  `AppleCentauriBusBootV1` (`CBB1` on boot failure), `AppleCentauriBusStopV1`
  (`CBT1` teardown trail), `AppleCentauriBusRecoveryV1` (`CBY1` recovery budget
  and timestamps), `AppleCentauriBusCrashV1` (`CBC1`; firmware bytes captured
  only with admin opt-in `AppleCentauriBusCaptureCrash = 1` and never after a
  Wi-Fi key was installed), and `AppleCentauriBusLinkPowerV1` (`CBL1`).

**Verification and hardware status:**
- Offline & host suites: `tests/e2e/centauri-pcie.py` (**43** scenarios,
  including L1/L1SS power, IRQ routing, relink, owner reset, and legacy
  `dfeede0` regression), `tests/e2e/centauri-platform.py` (**70** Control/DART
  scenarios), `tests/e2e/centauri-port-trace.py`,
  `tests/e2e/centauri-bus-resources.py`, `tests/e2e/centauri-bus-sleep.py`,
  `tests/e2e/centauri-bus-recovery.py`,
  `drivers/AppleCentauriCommon/tests/run-host-tests.sh` (multi-SoC/Gen3/fail-closed
  unit checks), and `tests/e2e/centauri-build.py` (**22** real-WDK build,
  determinism, and PE verification checks).
- Hardware: shipping daily-driver bus on `j813`/`j815` (`T8142`, Windows 11
  ARM64 26100) with Wi-Fi, Bluetooth, HFP, IRQ routing, S0ix, Modern Standby
  SoC sleep, S4/Fast Startup resume, and radio restart reloads (Wi-Fi back
  online ~11.5 s after restart; later builds also reloaded cleanly after idle
  and download injected faults via `AppleCentauriWifiTestFaultV1`, though an
  earlier build hung once and real firmware crashes remain untested). Active
  bring-up on `j714s` (`T6050`); host-verified on `j804` (`T8152`, awaiting
  physical HW sign-off). Reclaiming quarantined per-radio allocations without a
  whole-bus reload remains deliberately unsupported by design. Do not install
  this driver on a generic PCI N1 root.
