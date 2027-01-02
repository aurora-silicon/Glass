# Primary pool and bounded CPU producers (activation closed)

> [!NOTE]
> **Historical Nov 2026 bring-up record (superseded on `unified-windows`).**
> Written before unified FULL activation and Wave 5C dynamic primary-pool
> sizing. On `unified-windows` HEAD, `AppleAgxWddm.sys` (`0.1.999.0`) activates
> unified FULL mode (`AgxwStartMode=2`) with dynamic `G17PrimaryPool` /
> `VideoShare` sizing, `MmWriteCombined` pool coherency, Pure Dynamic UMA, and
> full GPU-composited DWM. See
> [`drivers/AppleAgxWddm/README.md`](../../drivers/AppleAgxWddm/README.md).

This extends the frozen producer/lease checkpoint without changing its archives
or components. The new pool is128MiB in32 Windows-owned noncached chunks,
provisioned at PASSIVE before adapter publication. It is distinct from AGBP and
ordinary G17 shadow pages. Per-surface creation leases existing pages and builds
real allocation-owned fallback records/MDLs; no physical allocation occurs in
CreateAllocation. Seven1040-page native panel surfaces fit; an eighth refuses.
Pool pages remain owned for the session, while retired allocation leases can be
zeroed and reused. GPU/DCP refs prohibit reuse, including unexpected direct
record teardown. Current start does not invoke the initializer or open the gate.

The initial CPU compatibility subset is canonical color fill and a bounded
GPUVA copy through the actual J813 profile-aware UAT reader. The actual CDD
entry retains existing geometry/format checks and source mapping budget, then
requires all GPU queues (including retained owner slots) retired and no primary
GPU/DCP/read-mapping references. DeviceLock spans the explicit CPU active flag,
all writes and final publication. CPU completion is separate from GPU history.
Partial failure poisons that allocation for later producers/display. No legacy
alias/nonzero overwrite heuristic or source-alias write is used. CPU-visible
software primaries, resident-offset CDD and non-GPUVA copy sources remain refused.

Mutating leaf transactions now refuse a DCP-retained allocation before commit;
exact unchanged replay keeps its existing path. Ordinary primary paging TRANSFER
is refused before any map because the inherited path copies stale VidMm bytes,
not canonical primary content. Virtual transfer/fill require native-local and
cannot enter this aperture-primary shape. Implementing genuine ordinary paging
migration remains required before a general primary contract can be advertised.

Repeat the actual-source workflow with:

```
python3 -I -B integration/j813-primary-ownership/run-provision.py \
  --out build/primary-provisioning/e2e-final-01
```

It executes the actual pool initializer, complete fallback provision/destruction,
CPU begin/row/end, real UAT mapper/walker/DMA copy and leaf admission bodies.
Windows allocation/PFN/locking effects and firmware retirement inputs are modeled.
The complete CDD/CreateAllocation/transaction call placement is source-bound;
this is not execution of the entire Windows DDI or physical scanout. Explicit
allocation counters check the modeled lifetime; macOS ASan has no leak detector.
Four omission mutants prove DCP admission, queue retirement, failed-write poison
and zeroed-reuse checks are consequential. Earlier dev01 stopped on unsupported
ASan leak detection; dev03 on extractor ambiguity; dev06 on a stale mutation
witness label after a stronger earlier negative. Their evidence is preserved.

Remaining before activation: ordinary primary migration, actual runtime primary
producer compatibility, the unified G17/DCP start/stop transaction and complete
backend resource routing, capability advertisement and truthful cadence. The
new pool/CPU code does not enable FULL, install an INF, change firmware, or claim
DWM acceleration. Frozen .23/.24/.25 and AppleDisplay0.8.6/0.8.7 packages remain
unchanged.
