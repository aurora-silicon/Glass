# Unified preflight resource walk: failure list (before cases and code)

Written 2026-11-17 after boot 158 (key on). Windows bound the package to
ACPI\AURA8171, and the unarmed start was refused with refusal 5
(REFUSE_RESOURCES), status 0xC0000182 (STATUS_DEVICE_CONFIGURATION_ERROR),
resource_count 0, instead of NOT_ARMED.

Cause: Windows' ACPI driver hands over ONE full list (InterfaceType 15,
bus 0, version 1 rev 1) of 32 partial descriptors. Each of the 16 Memory
entries (type 3, share 1) is followed by one DevicePrivate entry (type 129,
share 1, flags 0x6000). `km/AppleAgxWddmUnified.c` *(formerly `km/AppleAgxWddmJ813.c:165`)* required list->Count ==
16 and refused before reading a descriptor. The firmware's _CRS is right:
16 QWordMemory entries, no interrupt. The split driver's path
(`km/AppleAgxWddmUnifiedGpu.c`, formerly `km/AppleAgxWddmG17.c:432`) skips device-private entries.

Fixtures, copied unchanged from run-268-boot158-allocread/lists (SHA256SUMS.txt
beside them): fixtures/boot158/aura8171-translated.bin, aura8171-raw.bin
(identical) and aura8171-bootconfig.bin (the private entries' share byte is
0). These are raw CM_RESOURCE_LIST bytes as Windows keeps them: a 20-byte
header, then 20-byte partial descriptors.

## Failures

RW1. The real list is refused because a device-private entry is counted as a
     resource. Required: device-private entries (type 129) are skipped
     wherever they are, and exactly 16 Memory entries remain.
RW2. A memory entry is read at its raw position. Required: range i is the
     i-th MEMORY descriptor, never descriptor i of the raw list. Every
     consumer after the walk uses the filtered positions.
RW3. Any other descriptor type is admitted (interrupt 2, port 1, DMA 4,
     MemoryLarge 7, connection 132, ...). Required: refused with the
     resource refusal, as before.
RW4. 15 or 17 memory entries admitted, or a 17th entry written past the
     16-slot array. Required: the walk stops at 16 and refuses anything
     else.
RW5. More than one full list, or a byte length shorter than the declared
     descriptor count. Required: "one full list" kept; the walk never reads
     past the bytes the list declares.
RW6. The shape check loosened while fixing the count: zero, negative or
     unaligned starts, wrong cacheable flags, wrong order, or overlap with
     OS RAM admitted. Required: agxw_unified_resources still checks all
     of that on the 16 filtered entries, unchanged.
RW7. Private entries in other places (first, two in a row, last) refused,
     or one of them shifting the memory order. Required: skipped wherever
     they appear; the memory order is that of the memory entries.
RW8. The share byte (1 in Translated and Raw, 0 in BootConfig) decides
     anything. Required: the walk ignores it.
RW9. The km's view of the descriptor layout differs from the core's
     (padding, a 24-byte descriptor). Required: the km asserts at compile
     time that sizeof(CM_PARTIAL_RESOURCE_DESCRIPTOR) == 20, the list header
     is 20 bytes, Memory.Start sits at offset 4 and Memory.Length at 12, and
     the type values are 3 and 129.
RW10. Past the resource check, the unarmed start must reach NOT_ARMED. V2's
     image: 60 bytes, status 0, refusal 1, reasons 1/1/1, resource_count
     16, gate version 0. V1: blocked 7, status 0, 16 resources.
RW11. A later consumer re-reads the raw list. Checked by reading every
     reader of TranslatedResourceList (see the commit message).
RW12. Mu or the AML changes to suit the driver. They do not change: the
     _CRS is right.

## Cases (mu-unified workflow, the actual preflight on the real bytes)

real-translated, real-bootconfig: the 16 ranges with the exact starts,
lengths and cacheable flags, and the NOT_ARMED V1 and V2 images.
unified: the canned 16-entry list with no private entries, still admitted.
memory-15, memory-17: refused. private-first, private-pair, private-last:
admitted, same 16 ranges. non-memory (an interrupt among the entries) and
memory-large (type 7): refused.

## Mutants

walk-count-16: the walk requires 16 raw descriptors (the old rule).
walk-raw-index: the walk stores memory entry i at raw index i.
Both must make the real-translated case fail.

## What runs on hardware for the first time

Everything in AgxwUnifiedPreflight after the old count check
(`AppleAgxWddmUnified.c`, formerly `AppleAgxWddmJ813.c:165`) has never run on hardware: the descriptor walk,
agxw_unified_resources on real addresses, the RAM-overlap test against
MmGetPhysicalMemoryRanges, AppleDisplayLibrarySetDirectResourceInventory, the
arm reads, the admission, and the V1 and V2 records with resources. Its
first run is the next key-on boot.
