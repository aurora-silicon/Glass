# AGBP native-page local segment

> [!NOTE]
> **Historical WDDM 2.1 / legacy AGBP design record.** Written when the driver
> targeted WDDM 2.1 (`0x6003`) on legacy `NTAS0024` AGBP adapters. On
> `unified-windows` HEAD (`DriverVer 0.1.999.0`), `AppleAgxWddm.sys` targets
> WDDM 2.4 (`0x9006`, opt-in WDDM 2.5 `0xA00B`), links unified display+render
> (PR #310/#311), ships `AgxwStartMode=2`, and uses **Pure Dynamic UMA** (zero
> static firmware VRAM carveout; Segment 1 aperture as `LocalBudgetGroup`, plus
> an optional reporting-only Segment 2 for `DedicatedVideoMemory`) as the
> default on unified M1–M6 adapters. The AGBP local Segment 2 design below
> still applies to legacy AGBP and optional local-pool configurations; see
> [`README.md`](README.md) and [`CONTRACT.md`](CONTRACT.md).

## Decision

Use a fixed VidMm memory segment over a disjoint part of the existing AGBP
reservation for the first native-backing iteration. This is the only route at
the driver's WDDM 2.1 interface that gives VidMm a stable physical resource
whose placements are guaranteed to satisfy AGX's 16-KiB UAT leaf contract.

The segment is not a new 1-GiB reserve. AGBP is already reserved by firmware
and required by the accepted driver. This iteration reassigns 256 MiB inside
that extent. Aperture residency and sparse shadows remain the eviction and
capacity fallback.

Do not invent an on-demand physical segment over arbitrary Windows pages.
Windows system memory is 4-KiB-granular, and WDDM 2.1 supplies no complete
placement-free/reuse notification protocol for a driver-created movable
segment. A dynamic design belongs behind the later WDDM MapMmu/UnmapMmu and
NotifyAlloc contracts, after the stable 2.1 driver is complete.

## Why 0.1.835 failed

The first local-segment boot stopped before LogonUI with
`VIDEO_MEMORY_MANAGEMENT_INTERNAL` `0x10E`, subtype `0xB`, and Arg3
`0xffffffffc01e0102` (`STATUS_GRAPHICS_ALLOCATION_BUSY`). The durable paging
record identifies the actual request and internal failure:

- operation 11 (`UPDATE_PAGE_TABLE`), CPU-virtual, level zero, flags zero;
- `hAllocation == NULL`, StartIndex zero, four PTEs, FirstPteVA `0x02000000`;
- four valid Segment0/NX entries naming consecutive PFNs
  `0x1035a9d4..0x1035a9d7`, one aligned 16-KiB physical run;
- internal `STATUS_INVALID_HANDLE`, detail 17 (`LEAF_4K`).

The driver admitted only the older handleless 16-PTE/64-KiB scheduler shape.
It rejected VidMm's valid four-PTE/native-page form, and the generic paging
boundary then mislabeled that semantic failure as `ALLOCATION_BUSY`. There was
no busy allocation: the request had no KMD allocation handle.

The correction accepts exactly the two observed scheduler forms. It validates
every source PTE field and byte address, but does not require the source PFNs
to coalesce. WDDM supplies the component 4-KiB entries for a larger GPU page
without promising physical contiguity. Both forms therefore replace the
source identity with the complete process-owned paging twin, then encode every
substituted group through the real UAT core. Exact count, flags, level,
allocation absence, process ownership, virtual-address geometry, twin bounds,
and uniform protection remain mandatory. Arbitrary handleless memory remains
rejected.

0.1.839 kept one invalid assumption from the 0.1.835 sample: its four source
PFNs happened to form an aligned 16-KiB run, so the first correction required
all future four-PTE sources to do the same. The completed .839 dump contains
the next request's first physical byte address, `0x100416e2000`. It is valid
and 4-KiB aligned, but sits at offset `0x2000` within a 16-KiB granule. The
source coalescing predicate therefore rejects it regardless of the other three
PTEs. Two cold boots failed before LogonUI with internal
`STATUS_INVALID_HANDLE`, and the zero valid-leaf count proves rejection before
substitution. 0.1.840 removes that one predicate and changes no segment,
allocation, transfer, or submission policy.

## WDDM contract

The segment topology follows Microsoft's documented contracts:

- A memory segment may represent firmware- or driver-reserved memory on an
  integrated GPU.
- A managed memory segment uses 4-KiB or 64-KiB pages. `Use64KBPages` requires
  every pageable allocation to have 64-KiB size and alignment.
- A CPU-visible physical segment publishes its GPU physical base and CPU
  translated physical address. `CommitLimit` applies only to apertures.
- `PopulatedFromSystemMemory` must remain clear when firmware reserved the
  memory and it is absent from the OS-reported system-memory total.
- `UPDATE_PAGE_TABLE.hAllocation` may be null for driver-handleless paging
  allocations. With GPU pages larger than 4 KiB, VidMm supplies the component
  4-KiB PTEs within each GPU page.

Relevant primary documentation:

- <https://learn.microsoft.com/windows-hardware/drivers/display/gpu-segments>
- <https://learn.microsoft.com/windows-hardware/drivers/display/gpu-virtual-address>
- <https://learn.microsoft.com/windows-hardware/drivers/display/support-for-64kb-pages>
- <https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_segmentflags>
- <https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_segmentdescriptor4>
- <https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_buildpagingbuffer_updatepagetable>

`PopulatedByReservedDDRByFirmware` names this resource more precisely, but it
is a WDDM 2.9 flag and is unavailable to the pinned 2.1 callback table. Its
absence does not invalidate the older segment contract.

## Asahi invariant

Asahi requires a 16-KiB Linux kernel page size, rounds GEM objects to
`UAT_PGSZ`, maps the object's SG table directly, and rejects physical pages
that violate `UAT_PGMSK`. It has no allocation-shadow repair path because the
system allocator already returns native physical granules.

Windows cannot reproduce that with arbitrary 4-KiB system PFNs. The equivalent
is to let VidMm place ordinary BOs in a real segment backed by reserved,
native-aligned physical memory, then feed those placements directly to the UAT.

## Physical ownership and reserve size

AGBP v1 contains 65,536 16-KiB pages. The pilot partition is:

| Owner | Size |
| --- | ---: |
| KMD cached | 512 MiB |
| unowned 64-KiB alignment gap | 0-48 KiB |
| VidMm local | 256 MiB |
| KMD noncached/DCP tail | about 256 MiB |

The local base is 64-KiB aligned. KMD never permanently maps this range, its
bitmap never leases it, and its cached/noncached mappings cover only their
disjoint partitions. Paging transfers create one bounded temporary WC mapping
over the exact local range and remove it before returning.

The 256-MiB pilot is a correctness gate, not a final sizing claim. It adds no
reservation and keeps the measured DCP/noncached reserve intact. Capacity
misses must fall back to the aperture. After hardware telemetry reports local
working-set high water, eviction rate, and KMD/DCP peaks, AGBP v2 can publish a
right-sized boot-time partition. Removing the reserve entirely is not a
contract-correct WDDM 2.1 option because Windows' 4-KiB allocator cannot supply
AGX-native leaves on demand.

## Allocation and paging path

The initial class is the default write-combined private Honeykrisp BO:
VM-private, non-shareable, non-primary, non-scanout, non-donor, non-adopted,
and without reserved flags. It prefers local and supports local plus aperture.
Explicit writeback, shared/imported, display, page-table, and scheduler objects
stay aperture-only.

Allocations are 64-KiB aligned and rounded. For a local PTE, the driver checks
the segment-relative range, adds the fixed local physical base, and runs the
unchanged allocation-leaf transaction. Four adjacent AGX leaves represent one
VidMm placement. A local placement producing any allocation shadow or mixed
group is an iteration failure, not a supported fallback inside that placement.

VidMm may evict local allocations to the aperture or system memory. Transfers
validate the allocation-relative span, refuse a source retained by an active
submission, and copy through temporary mappings. Ordinary WC moves require
ordering barriers but no cache clean. The aperture sparse-shadow path remains
available after eviction.

## Remove retention census as well as copies

Native residency must remove both costs:

1. no 4-KiB-to-16-KiB shadow allocation or copy for a local leaf;
2. no submit-time scan to rediscover whether a local physical page owns a
   shadow.

The fresh 0.1.837 WinUI bracket shows why the second condition is mandatory.
No shadow copy-in occurred, yet 22 read-retention misses walked 238,811 native
pages (10,855 pages per miss) to find shadow owners. Final synchronization
visited only 23,460 direct pages in the same bracket.

The staged fix is a process-owned native interval ledger, published in the
same page-table transaction that commits a local leaf:

- key: process generation plus GPU-VA interval;
- value: allocation identity/generation, local placement generation, and WC
  class;
- map: insert or coalesce only after the encoded PTE transaction commits;
- unmap/remap: split or remove in the same mutation epoch before old identity
  can be reused;
- allocation/process teardown: remove all owned intervals before the lifetime
  authority is released.

A declared read range fully covered by current local intervals needs no shadow
lifetime retain and skips the UAT/physical-owner census in O(log n + intervals).
Unlike the existing broad direct-range certificate, this proof does not depend
on the adapter-wide shadow generation: the local physical partition is
disjoint from every KMD shadow pool, so a cross-process shadow publication
cannot acquire a local PFN. A mixed or aperture range takes the unchanged exact
retention path. Hardware acceptance requires local-range retention-walk pages
to remain zero, not merely fewer.

This interval ledger is the second stage after the local segment boots. It is
not folded into the paging-shape correction because it changes a separate
lifetime proof and needs an independent hardware iteration.

## Expected elimination and gates

The 0.1.834 architectural baseline copied 927,432,704 bytes into allocation
shadows over 1,227 submits. The matched acceptance limit is at most
92,743,270 copied bytes: at least 834,689,434 bytes eliminated, or more than
90%. Local-direct leaf coverage must exceed 95%. A perfect native hit rate for
the eligible class contributes zero copy-in, zero copy-out, and zero
shadow-owner census pages for those leaves; aperture fallback remains visible
in separate counters.

Hardware gates, one architectural change per iteration:

1. Enable Segment 2 with the four-PTE prerequisite. The new request is only
   emitted when VidMm sees the segment, so separating these two halves would
   not exercise the correction. QuerySegment must report two non-overlapping
   segments;
   LogonUI, DWM, Start, Search, Control Center, cursor, and Steam must remain
   live for the bounded two-minute gate with zero TDR, poison, verifier error,
   or failed present/completion.
2. Require local native-leaf counters to grow while local-shadow, mixed-range,
   range-reject, and busy-reject counters stay zero.
3. Force local pressure and verify byte-exact local-to-aperture/system eviction
   and restoration with D3D11, D3D12, and Vulkan readback. Shared/imported and
   display allocations must remain aperture-only.
4. Land the native interval ledger separately. On fully local declared ranges,
   retention visits and shadow-owner lookups must stay zero across cold and
   warm submits.
5. Run matched captures and enforce the copy threshold above without submit,
   idle-DPC, materialization, or residency regression.
6. Repeat device restart/TDR recovery, sleep/resume, and cold boot before
   retiring sparse shadows for any allocation class.
