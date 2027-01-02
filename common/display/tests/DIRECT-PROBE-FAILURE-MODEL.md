# J813 read-only DCP probe: failure model

> [!NOTE]
> **File renames & unification note:** Originally written before
> `AppleDisplayJ813ProbeCore.c` and standalone `AppleDisplay.sys`. Those files
> are now `common/display/AppleDisplayDirectCore.{c,h}` and
> `common/display/tests/AppleDisplayDirectCoreTests.c`, and standalone
> `AppleDisplay.sys` has been retired into `AppleAgxWddm.sys` (built with
> `/DAPPLE_DISPLAY_DIRECT_SESSION=1` in `drivers/AppleAgxWddm/build-macos.sh`).

Written before `AppleDisplayDirectCore.{c,h}` *(originally `AppleDisplayJ813ProbeCore.c`)* and its display hook.

## What the probe is for

The first J813 hardware step of the standalone AppleDisplay route. AppleDisplay
binds to the Mu device ACPI\AURA8180 (J813 DCP windows, no interrupts). When
the one-shot arm value is present it reads, without writing any device
register or page table:

- DCP ASC CPU_CONTROL (+0x44) and CPU_STATUS (+0x48): is iBoot's DCP still
  running (Linux refuses to adopt unless CPU_CONTROL.RUN is set);
- mailbox A2I/I2A CONTROL (+0x110/+0x114): FIFO full/empty only;
- both display DARTs: PARAMS1/3/4, and TCR/TTBR of streams 0 and 16 (disp0
  DART, scanout and PIODMA) and 23 (DCP DART);
- every valid mapping of those streams (IOVA, PA, length), whether any
  mapped PA lies in Windows RAM, and the boot framebuffer found as the one
  large run mapped identically for DCP (23) and scanout (0).

It records the result as REG_BINARY AppleDisplayDirectProbeV1 and then fails
StartDevice before AcquirePostDisplayOwnership, so BasicDisplay keeps the
panel exactly as today.

## Ways it could fail, and the guard for each

1. Wrong machine or resources: anything but the exact seven J813 windows and
   zero interrupts is refused before any mapping (resource contract test).
2. A read with side effects. Mailbox SEND/RECV registers pop or push
   messages; DART TLB and error registers act on access or write. Only the
   listed CONTROL/STATUS/PARAMS/TCR/TTBR offsets are ever read, from a fixed
   table; nothing is written. The replay test fails on any other offset.
3. The probe runs again on a PnP restart or reboot. The arm value is deleted
   before the first MMIO access; an unarmed start records only the inventory.
4. The probe takes the display from BasicDisplay. It must return before
   DxgkCbAcquirePostDisplayOwnership; the hook fails StartDevice with
   STATUS_DEVICE_CONFIGURATION_ERROR in every probe outcome.
5. Malformed or hostile tables: loops are impossible in a fixed two-level
   walk (the AppleDartInheritedLookupCore root-then-leaf walk), but a PTE may
   point anywhere. Table and page PAs must be 16-KiB
   aligned and inside the DART's PA width; the walk visits at most 2048 root
   entries per stream and maps each table read-only, one at a time.
6. Four-level or remapping streams. The walker only understands the
   three-level T8110 format the J414s work measured. Raw TCR/TTBR are recorded
   first; such streams are reported, not walked.
7. Too many runs for the record. The run list is bounded; the record says it
   was truncated and still carries per-stream totals.
8. A table page that Windows cannot map (not passed through by Aura). The map
   callback fails, the stream records ERR_MAP, the rest still runs. The G17
   probe already read iBoot carve-outs outside Windows RAM under Aura, so this
   is not expected.
9. DCP memory inside Windows RAM. That is the finding that would make any
   later adoption unsafe; it is counted per stream, never acted on.
10. Framebuffer discovery ambiguity: zero or several qualifying common runs
    are recorded as such, never guessed.
11. Registry write failure: StartDevice still fails; the status is in the
    start telemetry.
12. Time: everything runs at PASSIVE inside StartDevice and is bounded by the
    walk limits (at most 3 x 2048 table maps).

## Tests

`common/display/tests/AppleDisplayDirectCoreTests.c` *(formerly
`tests/AppleDisplayJ813ProbeCoreTests.c`)* replays the probe against a scripted
register file and synthetic page tables: a running DCP with a framebuffer run
shared by streams 23 and 0, a run inside "Windows RAM", a four-level stream, an
invalid TTBR, a misaligned PTE, a map failure, run-list overflow, a register
read error, and an attempt to read any offset outside the allowed table. The
hardware run and the decoded registry record are the end-to-end check.
