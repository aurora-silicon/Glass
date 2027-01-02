# J813 primary recording and retained ownership

> [!NOTE]
> **Historical Nov 2026 bring-up record (superseded on `unified-windows`).**
> Written while `G17PrimaryWriteContract` and v6 submission were behind a
> closed activation gate. On `unified-windows` HEAD, `AppleAgxWddm.sys`
> (`0.1.999.0`, `AgxwStartMode=2`) ships unified display+render with v6
> submission, shared/direct-scanout primaries, GPU-composited DWM, and native
> Mesa `AuroraD3D11.dll` + ARM64X `AuroraD3D12.dll`. See
> [`drivers/AppleAgxWddm/README.md`](../../drivers/AppleAgxWddm/README.md) and
> [`drivers/AppleAgxWddm/CONTRACT.md`](../../drivers/AppleAgxWddm/CONTRACT.md).

This is production producer/miniport code behind a closed integration gate.
`G17PrimaryWriteContract` is initialized false and has no enabling start path or
registry switch. The advertised submit maximum remains v5. Existing G17R and
G14 operation therefore retain their previous protocol; unadvertised v6 fails
before job open. This component cannot enable DWM or primary scanout by itself.

The Mesa companion at `j813-primary-write-ownership/j813-g17-windows` records
clear/copy destinations at actual M5 dispatch emission and attachments at render
recording. The one-command split carries its own canonical write vector. Unknown
compute/meta, shader external stores, transform feedback, sparse and ambiguous
alias destinations refuse the negotiated mode. A later known operation does not
repair an incomplete declaration. No synthetic render, firmware packet or PFN
escape is introduced.

The v6 read vector also retains allocation-owned primary backing: texture/copy
sources cannot disappear while commands run. Its read leases can coexist with
DCP readers. Separate write-reference counts exclude DCP acquisition and require
zero display leases at GPU admission. Both vectors are revalidated before
publication, including ordinary pages that might have become primary mappings.
Each vector is bounded at16,384 native pages; six native1040-page panel surfaces
fit, including both read and write roles.

The real G17 pending queue and in-flight record own those leases. Genuine tagged
service retirement plus existing graphics/compute queue, stamp and outer-head
retirement is required before completed-write history advances or refs release.
Lost/ambiguous work moves its refs into an adapter quarantine; this is a failed
session, not successful cleanup. Allocation destruction already defers backing
free while `SubmissionReferenceCount` is nonzero. A new-mode DCP map refuses a
never-written surface independently of the older worker's hold-budget bypass.

Run the source-body workflow with:

```
python3 -I -B integration/j813-primary-ownership/run.py \
  --mesa /path/to/worktree/j813-g17-windows \
  --out build/primary-ownership/e2e-final-01
```

It executes unchanged extracted recording, serialization, allocation-reference,
miniport publish/service/drop and display-admission bodies with the actual ABI
validator. OS mapping/pool operations and firmware retirement inputs are modeled;
the trace and four omission mutants are retained. Command-emitter placement and
split metadata are source-bound; this is not a full Vulkan API/firmware replay.
Native KMD and ICD builds additionally compile the complete production sources.
The earlier `e2e-dev-03` has an error field despite its premature PASS label;
that mutation-runner bug was fixed, and that artifact is superseded.

Remaining integration is explicit: genuine standard primary provisioning/paging
with coherent backing, complete CPU/compatibility writer admission, the single
AURA8171 start/stop transaction routing GPU and DCP resources, correct capability
advertisement, and cadence/physical testing. Existing G17 primary allocation
guards, frozen `.23/.24/.25` packages, Mu image and live registrations are unchanged.
