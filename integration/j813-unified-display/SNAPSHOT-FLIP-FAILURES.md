# Standard-primary snapshot flips: failure list (fix (b), before code)

Written 2026-11-17, before any code for the fix. Scope: the J813 unified owner's
standard (CPU-written) primary on the DCP v3 path. Ruled design (b): the two
snapshot slots are each mapped into the scanout DART once. On every present,
the primary is recopied into the slot that is neither on screen nor pending,
and that slot is presented. D590 frees the other slot. No DART work per present.

## What today's code does (the defect)

DWM on WARP presents by blt into one shared primary. The address never
changes (Display.c:3874-3892). After each executed blt,
AgxwDisplayQueueFlipForBlt queues a flip of the same allocation, called from
Completion.c:4123, Submit.c:6888, Display.c:1233 and Display.c:3163. The flip
worker resolves it in AgxwDisplayGetOrMapSurface (Display.c:2788). That
function's 8-entry cache is keyed on (allocation, primary address)
(Display.c:2036-2071), and a hit skips MapScanout and
AgxwReferenceDisplayPhysicalPagesLocked. The standard snapshot copy
(AgxwStandardSnapshotAcquireLocked, Memory.c:12808) therefore runs only on a
miss, and a hit re-presents the old snapshot. The hit path resyncs only
FallbackBacked surfaces, and that resync writes into the one backing the panel
is scanning. Each cached surface also keeps its slot until it is evicted.
AgxwDisplayAllocationNeedsSnapshot (Memory.c:12797) has no caller.

## Failures

SF1. Stale re-present. A same-allocation flip after a blt shows the frame
     copied at the first map. Required: every present of a standard primary
     shows the primary's bytes as of that present.
SF2. Slots tied to allocations. With two slots, a third standard allocation
     (a three-buffer chain) gets STATUS_DEVICE_BUSY forever. Required: slots
     belong to the cache, not to allocations. Any number of standard primaries
     alternate over the two slots.
SF3. A copy into a slot the DCP may be scanning. Required: refill only a slot
     whose v3 token QuerySurfaceRetired reports retired. The scanout core's
     rule (ScanoutCore.c:257-268) is: retired, not current, and not the
     previous or target of a pending present. The slot must also not be the
     KMD's DisplayPendingPresent.Surface. Both checks apply. Otherwise
     STATUS_DEVICE_BUSY with nothing copied.
SF4. D590 late or never. With no free slot the present is refused BUSY:
     nothing is copied, nothing is released by time, and no third slot is
     taken. The current frame holds, and the next present after the D590
     proceeds. The 40 ms flip wait is unchanged.
SF5. DART work per present. Required: both slots are reserved and mapped in
     AgxwStartDisplayFlip, before publication: exactly 2 MapScanout for the
     unified owner's whole flip lifetime. A refill calls neither MapScanout
     nor UnmapScanout, and present does no DART work (ScanoutCore.c:204-256),
     so dart_moved is evaluated at those two maps and at the stop's two
     unmaps only.
SF6. A slot map fails at the flip start. The start fails before publication.
     A slot already mapped (never presented, so the core counts it retired)
     is unmapped on the failure path, and the start returns the map status.
SF7. Partial copy (a source span fails to map mid-copy). The slot is retired,
     so partial bytes are never presented. The present fails and the slot
     keeps its old generation.
SF8. Leases. A slot holds bytes, not an allocation. The refill takes no lease
     that outlives the copy. The view's display reference keeps the source
     valid during the copy, and the worker drops it after the present
     (Display.c:3140). No leak and no double release across many refills.
SF9. Destroyed allocation. A slot never references an allocation (its
     Allocation is NULL), so the destroy reaper passes it by and a destroy
     never unmaps a slot. A destroyed allocation is never read: the copy
     reads only the allocation being presented, whose view reference refuses
     DestroyPending.
SF10. Eviction. The 8-entry cache's LRU eviction never picks a slot. Only
     the stop teardown unmaps the slots, once each, after exact retirement.
SF11. A standard primary taking the ordinary cache-hit path. Required: the
     snapshot decision runs before the hit loop, so a standard primary never
     matches by (allocation, address).
SF12. Byte exactness. The slot holds exactly the primary's first length bytes
     (stride x height) at copy time; nothing from the previous owner remains
     within length.
SF13. Size mismatch. The flip start reserves both slots for the mode's
     stride x height rounded up to 64 KiB, as CreateAllocation sizes a
     primary (AgxwStandardSnapshotsReserve, Memory.c:1831). The primary's own
     reservation at CreateAllocation then finds slots large enough. A present
     whose length needs more pages than a slot holds is refused with
     STATUS_INVALID_PARAMETER and nothing copied.
SF14. Leases on display slots. A slot handed to the display (DisplayMapped)
     is never leased per allocation by the old acquire path. Each refill
     gets a new snapshot generation.
SF15. Locking. The refill runs under DeviceLock at PASSIVE in the flip worker,
     as the acquire does. QuerySurfaceRetired runs outside DeviceLock, as in
     AgxwDisplayEvictRetiredSurface.
SF16. Stop teardown. Slot surfaces are released by the existing teardown
     (flip finalize: unmap after exact retirement, then release pages; slot
     page references are not retained, so the release skips them). A
     restarted flip start maps the same two slots again.

## Accepted limits for the first armed run

SF17. The refill copies the primary (stride x height bytes; 17,039,360 at
     2560x1664) into a slot under DeviceLock, as the earlier lease path did
     on a cache miss, but now on every present. DeviceLock is held for the
     whole copy, plus the CPU-ready checks and the span maps it needs. Moving
     the copy out of the lock is a separate change: those checks and the
     aperture PFNs it maps are DeviceLock state. If the present rate
     disappoints on hardware, this is the first suspect. Where to read it:
     the escape diagnostics present_stage_map_{ticks,count,max_ticks}
     (AppleAgxWddmCaps.c:1292-1297, printed by `drivers/AppleAgxWddm/tools/agxw-memory-probe.c`:863),
     measured from dequeue to the DCP call (Display.c:2886-2890). On this
     path that span is the DeviceLock wait, the copy and two
     QuerySurfaceRetired calls; it is an upper bound on the copy, not a
     split.
SF18. An occluded present to a slot (the child in D3) is retired or dropped,
     never deferred. AgxwDisplayDeferOccludedFlip needs the surface's
     allocation, and a slot holds none. The next blt queues a new present.

## Evidence correction

FP9's first evidence (run-standard-scanout.py, standard-scanout-00) did not
exercise the real flip worker or its surface cache: its glue mapped and
unmapped a snapshot per present, which the driver never does. The acceptance
workflow for this fix drives the real AgxwDisplayGetOrMapSurface and flip
worker with a modelled DCP. It is written by another worker in its own
worktree, against this list.
