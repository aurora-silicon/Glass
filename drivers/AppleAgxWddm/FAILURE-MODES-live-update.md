# AppleAgxWddm: updating the running driver, failure modes

A new graphics driver could only take over after a restart: the GPU firmware
starts once per power-on, and the built-in screen's firmware (DCP) is adopted
from the boot loader once. With this change the leaving driver leaves both
running, writes down what only it knew, and the arriving driver goes on there.

What is handed over:

- the GPU session: both coprocessors running and held as for a SoC sleep, the
  kernel page tables, the firmware's memory, the shared job (queues, parameter
  buffer), the empty root and the page tables of client address spaces;
- the 128 MiB primary pool, and the 64 MiB of the two snapshot slots if they
  have memory of their own (`AgxwSnapshotSlotCache=1`);
- the screen session: RTKit, AFK and IOMFB state, DART arena, shared memory,
  cursor pages, and the messages that were already taken from the mailbox;
- both mailbox rings of the GPU, with what is in them.

The rest (locks, threads, timers, work items, callbacks, every client address
space and allocation) belongs to a driver image and is made anew.

The structures themselves are handed over, in the memory they are in. That is
only right if both drivers were built with the same layout, so the package says
which layout it speaks (`AgxwHandoverVersion`) before the old driver lets go.

## Before the old driver lets go

| # | Failure | Handling |
|---|---|---|
| U1 | The device is disabled, or the same package is installed again: the same image is loaded again, or nothing follows. | Refused as before (restart). Only a service `ImagePath` that differs from the running image's own is an update. |
| U2 | The new driver does not know the hand-over, or another layout. | Its INF writes `AgxwHandoverVersion`; anything but our own number is refused (restart). |
| U3 | A package without these values (an older one) is installed over a newer one: the newer one's values stay in the registry. | `AgxwHandoverImage` names the image the values belong to; it must be the one the service now points at. |
| U4 | The layout changed and nobody raised the number. | A host test keeps a fingerprint of every structure that is handed over next to the number; it fails until both are updated. The record also carries the sizes (U13). |
| U5 | The GPU or the screen is not in a state that can be handed over: faulted, lost, suspended, off, another chip family, a display session that crashed, was stopped or owes an answer, the panel dark, a frame path that closed itself. | Refused at query-remove: nothing was stopped yet. Everything the release will insist on and the stop does not bring about is asked here, because a release that fails comes after the stop: the picture then stands still until a restart. The desktop is still drawing at that moment, so its frames on the panel, a call on its way, work on the GPU and the vote for a SoC sleep are no reasons to refuse; the stop ends them and the release checks them again. |
| U6 | Query-remove was accepted and then cancelled. | Nothing was changed by the acceptance; cancel-remove drops the plan. |
| U7 | A stop for resource balancing (query-stop). | Refused as before: no update follows. |
| U8 | Driver Verifier watches this driver: it reports memory that outlives an unload. | Refused, a restart is needed. |
| U22 | The next driver would not be allowed to start: with `AgxwUnifiedPersist=0` or without `DcpSessionPersist` the permissions `AgxwUnifiedArm` and `Parameters\DcpSessionArm` are used up by a start. | The package writes missing ones again before this driver is asked. If they are not there all the same, refused (restart). |

## The old driver leaves

| # | Failure | Handling |
|---|---|---|
| U9 | Work is still running on the GPU, or its firmware is about to report. | The stop waits for the usual quiet state, bounded (2 s). If it does not come: the full stop as before, no record, restart. |
| U10 | The old driver still touches the hardware after it wrote the record. | The GPU session is held (every access is refused and counted); the screen session has no operations any more. The record is written last, after every thread, timer and callback is gone. A journal write that is still queued finds its lock taken for good and returns; the image and the state it reads stay. Only the interrupt routine goes on: both lines are level-high and the firmware reports by itself, so the old routine, then the new one, reads the mailboxes into memory and wakes nobody. The two routines never run together: Windows creates the new device only after the old one is removed, and disconnects its interrupts first. |
| U23 | A worker that reads the temperature or tells the PMP the GPU's state does not end during the stop (5 s). | It may still use the session: no hand-over, the full stop as before, restart. |
| U11 | A pointer into the old image stays in a structure. | Known ones are cleared by the function that owns the structure. Then every handed-over structure is searched for values inside the old image, the old adapter and the old render state: one hit, no record. |
| U12 | A message arrives between the two drivers. | The GPU's go into the two rings, which are handed over. The screen's: those already taken from the mailbox travel with the record, and the old routine adds later ones to it. The new driver takes over both in AddDevice, before Windows connects its interrupts. A message that no longer fits is counted, and then the start fails instead of going on without it. |
| U14 | The screen: a frame of the desktop is still being scanned out, or frames are still mapped. | The stop puts Windows' framebuffer back on the panel and proves it, then unmaps every frame, as before; if it cannot, no record. The picture stands still until the new driver draws. That frame needs time like any other, and Windows asks for the stop once: the stop waits for it, 1 s at most (`integration/j813-embedded-owner/QUIESCE-FAILURE-MODEL.md`, Q1-Q6). |
| U24 | A finished frame of the GPU was not reported to Windows yet when the stop closes the thread that reports it: nobody reports it any more, and the hold (U9) waits its 2 s for nothing. | The stop waits for the reports while that thread still runs, 1 s at most, then goes on as before. The second starts when the GPU's work is done, so a long frame does not use it up, and it comes on top of the 10 s the work itself may take. |
| U25 | The restored picture's completion wakes the flip worker of a driver that is stopping. The wake asks Windows for a DPC that has nothing to do; if Windows turns it down during the stop, the completion thread's end waits up to 50 s for it. | A stopping driver asks for none. Where a stop can be taken back (not on the M5), the way back wakes the flip worker once for what came in meanwhile. |
| U26 | The stop fails and the record of the hand-over does not say where. | It carries the stage of the stop next to the plan. |

## The new driver arrives

| # | Failure | Handling |
|---|---|---|
| U13 | A damaged, foreign or cut record; a record used twice; one from before a restart. | Magic, version, size, checksum, the size of every structure. The key is volatile and is deleted before the record is used. The record names a kernel address, so it counts only in a key that the system made and nobody else may open (`common/handover/AppleHandoverKey.h`, K1-K6). |
| U15 | No record: the old driver failed or does not know this. | As before: `STATUS_PNP_REBOOT_REQUIRED`. The firmware is never started a second time. |
| U16 | The hardware is not where the record says: the power was cut in between (hibernation with no driver), another board table. | GPU: the boot loader's pages tell (as after a wake), and the register windows and interrupts must be the same; if not, no adoption, restart. Screen: the page table roots of the three DART streams must be the ones the session uses. |
| U17 | The GPU was taken over, the screen was not (or the other way round). | One record for both, checked completely before anything is changed; each half compares the hardware with what it was given before it touches it. A failure ends the start with a restart request: the picture stands still until then, the context is kept, and its interrupt routine goes on reading so that no line stays up, but throws away what it reads and wakes nobody. |
| U18 | Options that shaped the job (parameter buffer size, doorbell form) differ in the new driver. | The job keeps the ones it was built with. |
| U19 | A client page table of the old driver is still in the translation cache. | The root is retracted to the empty root before the hold; the first table that is used again flushes. |
| U20 | Memory lost on each update. | The old driver's own adapter, render state and pool list stay (its image is pinned until the restart by a reference on the driver object, which is no handle: the unload still takes the object's name away, and the next package's image has a path of its own, so it loads beside it); the large parts (pool, snapshot slots, tables, job, firmware memory) are used again. The pool and the slots only if no surface is leased from it any more; otherwise they stay behind and the new driver allocates its own. |
| U21 | The new driver is updated once more. | It leaves the same way; nothing refers to the first driver. |

`query-remove` is accepted only when U1-U5, U8 and U22 pass; everything else ends in
the restart that was needed before this change.

## Handover v4 update (dual-ASC AGX3 multi-SoC & `HasDisplay=0`)

`AGXW_HANDOVER_VERSION` is now `4` (`core/agxw_handover.h`, `AppleAgxWddm.inx`,
361 tracked types in `tests/handover-layout.json`):

- **Dual-ASC AGX3 multi-SoC eligibility:** Live update handover is no longer
  locked to base M5 (`T8142` / J813). All dual-ASC AGX3 Macs (`T8142` M5,
  `T6050`/`T6051` M5 Pro/Max, `T8140` A18 Pro) are eligible via the
  `supports_handover` capability bit on `g_agx3_boot_ops` (with single-ASC
  unified owners excluded in `AgxwG17SessionHandoverReadyLocked`), while
  `slept != 0` remains fail-closed on SoCs whose `soc_restart()` is not yet
  generalized.
- **Desktop / DisplayExt-only Macs (`HasDisplay=0`):** `AGXW_HANDOVER_RECORD`
  carries `uint32_t HasDisplay` (`km/AppleAgxWddmHandover.h`), latched from
  `AppleDisplayDirectOwnerActive()` at `AgxwHandoverQuery` (`km/AppleAgxWddmHandover.c`).
  When `HasDisplay == 0` (no built-in Direct DCP owner, e.g. Mac mini / Mac
  Studio using `AppleDisplayExt` + `AppleDisplayExtIdd`), Query, Hold, Save,
  Claim, Accept, and Free skip the `Display` Direct DCP handover state instead
  of refusing live update.
- **Power Stack reconciliation & dynamic primary pool:** Hold reports GPU idle
  to `AppleMemoryFloorGpu` and clears cross-driver `memory_floor` pointers
  before release; Adopt re-attaches `AppleMemoryFloorGpu` and syncs the LPM
  power cap while preserving `boot.power_target_*`. Dynamic `G17PrimaryPool`
  and `VideoShare` chunk sizing and `MmWriteCombined` pool coherency are
  covered by `tests/handover-layout.json` and exercised in
  `integration/agx-wddm-g17-boot/replay.c` and `integration/j813-unified-power/e2e.c`.
