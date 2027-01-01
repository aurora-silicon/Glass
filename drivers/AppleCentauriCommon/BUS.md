# N1 exclusive bus backend

The Windows backend uses a dedicated ACPI-enumerated bus owner. Mu must grant
it the N1 host-controller resources instead of exposing that controller through
the generic PCI root. The driver must not rewrite bus numbers, BARs or MSI
capabilities belonging to `pci.sys`. Radio PDOs remain normal PnP devices and
receive the existing platform interface and a read-only PCI identity interface.

## Failure model written before implementation

- A missing, duplicate, overlapping, translated-to-another-address or wrong-size
  ACPI resource must fail before mapping or changing hardware. The ACPI ID is
  specific to J813 and this ownership contract. A registry switch cannot grant
  ownership. Mu must exclude the same controller from PCI/MCFG enumeration.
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

`AppleCentauriBus.sys` supplies the concrete KMDF bus and host operations.
It binds to `ACPI\AURA8130` and requires exactly six exclusive, untranslated
memory grants: ECAM `0x1cb0000000/0x200000`, DART `0x488000000/0x20000`, port
`0x488028000/0x4000`, PHY `0x48f010000/0x1000`, GPIO `0x39a000300/4`, and the
BAR window `0xb80000000/0x600000`. It publishes `AURORA\N1ALPHA` and
`AURORA\N1BETA` children after Control boot. Each child supplies the platform
lease interface and a cached read-only PCI identity header. A child reports no
PnP resources (no boot configuration, no requirements): its BAR lies inside
this device's exclusive BAR-window grant, and the PnP arbiter rejected a child
range there (N1-11/N1-12: Code 12, `0xC0000018`). The platform interface's
`BarStart`/`BarLength` name the sub-allocated BAR, which the radio maps. Both the parent
and child are referenced while a configuration interface is held.

Raw and translated lists may include opaque device-private metadata, with a
maximum of 24 total descriptors. The six memory grants must still be unique,
exclusive, read/write, and identical on both sides. Unknown descriptor types and
missing/duplicate ranges fail before firmware or MMIO access. The production
`BusPrepare` admission boundary is replayed by
`tests/e2e/centauri-bus-resources.py`; see the
[failure model and evidence](../../docs/j813-n1-resource-admission.md).

The driver searches `\SystemRoot\System32\drivers\aurora-firmware\apple\centauri\j813-ftab.bin`
(staged from `aurora-installer`'s `ESP:\vendorfw\firmware.tar` via
`tools/stage-aurora-vendorfw.ps1`) first and falls back to
`\SystemRoot\System32\drivers\AppleN1-25G76.ftab`.
The device key must provide `FirmwareSha256` as a 32-byte REG_BINARY matching
the authorized image. No firmware, hash default or identity is bundled.

The PCIe engine validates complete 64-bit BAR sizing, capability-list bounds,
bridge windows, and readback of BAR/MSI/BME programming. It does not use BME
clear alone to authorize frees. A stopped radio keeps its memory until the
global drain, which asserts PERST and records the link and port indicators in
`cen_pcie.advisory`. These are implemented protocols, not hardware-proven
quiescence claims. Each start writes `AppleCentauriBusStartV1` (12 ULONGs,
magic `CBS1`: phase, status, PCIe step, last wait value, advisory mask, GPIO
pad, lanes, core phase, core error, flags, handoff pad) to the device key.

When PERST is held on T8142 and Aura acknowledges a version 1 relink as
unavailable, the bus can ask AppleSmcGpio to reset N1. Install both drivers
together. The bus verifies the fixed resource map, root-port clamp and
inactive DART streams. AppleSmcGpio checks the board and the live ADT
`function-reset` provider before issuing the fixed pulse under its SMC lock.
The request is internal to the kernel and accepts no data. No extra pulse
occurs at firmware stage 4. The reset interrupts both radios while the
controller reloads. A failed reset or cold-ROM check stops the start.

`AppleCentauriBusResetV1` records seven ULONGs alongside the start record.
They are the magic `0x3152424e`, reset step, reset status, ROM read result,
ROM stage, start phase and start status. Step 0 means the reset path was
unused, 1 checks the port, 2 checks DMA, 3 calls the owner and 4 means the
pulse and settle completed. A ROM stage of `UINT32_MAX` is unavailable.
Use the recovery sequence and the matching start record to distinguish a
fresh result from a prior boot.

`tests/e2e/centauri-pcie.py` retains an ASan/UBSan executable, source snapshot
and JSONL writes for its scenarios. The `power` cases check the rules of L1-L7 at every write of a link power
register, on a root port and an endpoint with different timings. The model routes endpoint configuration
through the root secondary bus, as on J813 hardware. A failure after PERST
release verifies that a subsequent global drain reasserts reset without
reading a down endpoint. The shipped `dfeede0` core must fail the observed
J813 `0x804` case in the same model. `tests/e2e/centauri-port-trace.py`
compares the cycle's PORT/PHY/GPIO writes with the pinned Linux
`centauri_port.c`. The `irq` cases cover I1 and I3-I5: which writes the port
sees, a port that does not take one of them, and routing again after a cycle.
`tests/e2e/centauri-bus-resources.py` covers I2, and section L of
`tests/e2e/centauri-native/FAILURE-MODES.md` the radio's side (I6-I12).
Negative cases include an invalid 64-bit BAR mask and ignored bridge, BAR or
MSI programming. The Control/DART model separately covers 26 scenarios.
`tests/e2e/centauri-build.py` performs real-WDK compilation, link, receipt
and deterministic-artifact checks for all three `.sys` images, the library,
the Wi-Fi control utility, and their mandatory PE validation receipts.

The bus runs on J815 (T8142, Windows 11 ARM64 26100) and brings up both radios.
Mu must publish the exclusive ownership handoff before this driver can bind.
When a radio asks for it, the bus restarts itself and reloads the chip, once
per start, and after a fault at most three times per hour. A radio asks when it is started a
second time in one firmware load (a driver restart or update, or disabling and
enabling the device). On J815 restarting the Wi-Fi device reloaded the chip and
Wi-Fi was back online 11.5 s later, with Bluetooth reloaded alongside it.
Reloading after a firmware fault: on J815 a fault injected into Wi-Fi
(`AppleCentauriWifiTestFaultV1`) once hung the machine during the reload, with no
bugcheck; later builds reloaded the chip after both injected faults, one idle and
one during a download. A real firmware crash has not been tested. Suspend/resume
and recovery of quarantined allocations are not implemented. Do not install this
build on a generic PCI N1 root.
