# G17 shared aperture allocations — source audit before implementation

> [!NOTE]
> **Historical Nov 2026 bring-up record (superseded on `unified-windows`).**
> Written for the System-class `.23/.24` J813 bring-up INF (`AgxwG17NoUmd`,
> `AppleAgxWddmJ813.inf` — now deleted) before Display-class unified FULL mode,
> shared primaries, and native Mesa UMDs shipped. On `unified-windows` HEAD,
> `AppleAgxWddm.inx` (`0.1.999.0`, Display class) ships unified M1–M6
> display+render with shared and direct-scanout primaries, Pure Dynamic UMA,
> and native Mesa `AuroraD3D11.dll` + ARM64X `AuroraD3D12.dll`. See
> [`drivers/AppleAgxWddm/README.md`](../../drivers/AppleAgxWddm/README.md).

The full goal still needs normal DXGI/D3D/DWM use. Current J813 INF is System class with AgxwG17NoUmd placeholders. The render path explicitly refuses shareable, primary, direct-scanout, donor and adopted allocations in agxw_allocation_plan_restrict_aperture. This guard must not simply be removed. Physical metadata qualification, cold GPU behavior and shader semantics are separate prerequisites.

A narrow next memory milestone is a genuine shared, non-primary aperture allocation, using ordinary WDDM allocation/export/open/map/residency operations and device-scoped op4 metadata. No escape allocation or borrowed physical address is permitted. Primary/scanout/adoption and registration remain separate gates until their backing and presentation contracts are proved. Source base for the audit is cold-compute949b637.

Existing source evidence: AgxwOpenAllocationImpl acquires/relinquishes Dxgkrnl handle data, rejects cross-device VM-private opens, tracks allocation/device open counts under the memory lock, and publishes per-device handles. The aperture planner forces sparse backing so G17 does not require the absent G14 backing pool. A shareable extension must demonstrate that existing sparse shadow/residency paths are valid for cross-device and cross-process ownership; it cannot assume that changing the plan bit is sufficient.

Failures to address before code:

- Wrong adapter/device, zero/stale/recycled handles, VM-private export, malformed private sizes/flags or resource count; no metadata disclosure or partial object publication.
- Shared creation must never fall through to the unavailable native local/G14 backing pool. Invalid cache class, unsupported page alignment and unrepresentable4KiB PFNs must refuse without partial UAT state.
- Export/open/map in a second device must refer to the same actual allocation bytes. A successful handle open alone is not proof of shared backing or coherence.
- Creator device/process teardown while another opener, mapping, residency reference or in-flight GPU use remains must not free memory or allow physical-page reuse. Last-close, map/unmap and destroy races need explicit ownership evidence.
- Read-only opens must not acquire GPU/CPU write permission through a later mapping, submit or metadata alias. Check real WDDM permission flow, not only the OpenAllocation flag.
- WDDM paging movement, eviction, failed map/copy and partial rollback must preserve the shared object's content and prevent stale UAT mappings in every VM.
- CPU writes → GPU reads and GPU writes → CPU reads must obey cache/barrier rules for both devices. A private per-VM shadow must not silently split shared data.
- Cross-device submissions must respect the real all-queue completion/handoff protocol and retained graphics/compute state; no synthetic completion or unsafe scrub of a live shared allocation.
- Duplicate opens, allocation failure and PnP/TDR/device-loss paths must release only owned references, preserve diagnosable failures and avoid dangling callbacks.
- Do not enable primary, direct-scanout, donor/adoption, arbitrary resize or UMD registration incidentally. They require their own physical and presentation evidence.

Required end-to-end artifact: source-bound ordinary WDDM producer/consumer client, exact adapter/LUID and driver identity, complete handle/refcount lifecycle, shared byte pattern before/after genuine GPU work, read-only rejection, creator-destroy/consumer-survival, final-close behavior, complete fence/journal/TDR records and authentic shutdown. Model tests can reproduce ownership/transaction faults but cannot substitute for Windows or firmware execution. No implementation or hardware change is made by this document.

## Owning-source audit and bounded first milestone

The source base is949b637. `agxw_pte_prot_from_dxgk` already derives GPU write permission from the real VidMm `DXGK_PTE.ReadOnly`; the mixed-permission16KiB validation rejects mismatched subpages. The stored OpenAllocation.ReadOnly field is not by itself a missing-permission bug. Microsoft's DXGK_PTE contract makes this field authoritative for the page mapping: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dukmdt/ns-d3dukmdt-_dxgk_pte . Tests must exercise the actual encoding, not add an invented CPU/kernel handle permission mechanism.

`AgxwSubmitG17Locked` bypasses generic G14 synchronization; `AgxwG17RenderSubmitLocked` rejects any ShadowLive because no G17 shadow publisher/retirement copy-out is wired. Current frozen Mesa4ce396e builds a broad v3 complete read set including all mapped/shareable BOs, but no caller declares the write set complete. Reusing that as a write set and copying every shadow back can overwrite unrelated legitimate CPU writes. Copy-in while prior queue work still owns a shadow can overwrite GPU results. A real future shared-shadow feature needs an accurate write/dirty ownership contract, transaction references, all-queue ordering and copy-out before the reported fence; no existing read-set flag substitutes for these obligations.

The first implementation therefore admits only shared non-primary aperture allocations whose live VidMm source groups can be encoded directly as16KiB UAT leaves. A plan bit records this restricted policy. It must refuse a fragmented or mixed-protection shared group during pure preflight, before any shadow lease/copy/lookup/counter or PTE mutation. Valid mappings use the actual VidMm PFNs; no private shadow or physical-address escape is introduced. G17's ShadowLive guard remains intact for every unsupported case. G13/G14 allocation plans remain unchanged. Primary, scanout, donor, adoption and VM-private export remain refused. This is a limited usable sharing milestone, not general fragmented sharing or DWM qualification.

VidMm may legitimately convert64KiB PTE tables to4KiB mappings (https://learn.microsoft.com/en-us/windows-hardware/drivers/display/support-for-64kb-pages). The driver must retain that limitation visibly: it cannot promise all shared allocations will stay representable. The existing never-fail paging wrapper may quarantine a process after a refused update; that must remain a reported failed hardware run, never a silently successful shared migration.

One actual G17 job graph exists. A retired graph/context transfers only at a later VM creation. The intended physical client uses an owning NT resource handle, successful producer GPU retirement, explicit producer device destruction, then consumer device creation/import. It must prove the NT resource retains bytes/lifetime and the actual job handoff. Two concurrent independent GPU job graphs are not supported by this milestone. Global KMT handles are non-owning and cannot substitute for the NT handle. All shareable allocations must remain resource-owned, as the ordinary D3DKMT contract requires: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/nf-d3dkmthk-d3dkmtcreateallocation .

Pre-code cases:
1. Existing private, primary, scanout, donor/adopt and G13/G14 planning outcomes remain unchanged.
2. Shared non-primary resource-owned allocation in its existing declared WB/WC class gains aperture-only/direct-only policy; no native-local or preallocated G14 pool.
3. A shareable request with no resource, a VM-private/export combination, malformed flags/size/alignment or unsupported cache class refuses before publication.
4. Two devices/processes open the same shared allocation through actual AcquireHandleData/ReleaseHandleData; distinct device-specific handles resolve to the same immutable identity and bytes.
5. Direct aligned contiguous source PFNs map in both VMs to the same physical pages at different valid user VAs, with exact per-VM permission/cache records.
6. Read-only source PTEs become read-only UAT entries; write-only+read-only and mixed4KiB permission groups refuse without changing either VM.
7. Fragmented/misaligned/mixed physical source groups for a direct-only shared allocation refuse before fallback allocation, copy, alias publication, counters or PTE changes. Repeat refusal is bounded and does not leak leases.
8. A multi-leaf update with a late invalid shared leaf leaves every earlier leaf unchanged; canonical VidMm copy and hardware twin/registry agree.
9. Rebind, eviction/unmap, delayed old-generation mapping and map-after-destroy preserve exact allocation identity and leave no stale alias.
10. Creator close/destroy while consumer open or NT owner exists must retain allocation backing. Final close and pending-destroy reaping occur exactly once only after all open/read/submission references disappear.
11. Wrong adapter, device, stale/recycled handle, failed acquisition or allocation failure produces no metadata disclosure or partially published handle/refcount.
12. CPU source→producer GPU writes a phase-specific shared pattern; producer fence succeeds; consumer imports the actual same allocation and GPU copies into its own private readback; every word and fence/journal/handoff fact must match. No CPU shared copy or forged CDM substitutes for either GPU step.
13. Read-only import/protection rejection must use documented WDDM rights and avoid deliberate GPU fault injection. If the current public API cannot express a safe physical negative, report that subcase unqualified rather than claim it from text.
14. Submit/fence/device-loss/timeout and partial construction cleanup preserve unknown GPU ownership and fail. They never announce successful cleanup from process termination.
15. Every physical run requires exact adapter/LUID/driver/ICD/client identity, fresh output/activation, natural child/wtrun0, complete capture, contiguous journal, exact fences and zero inflight/fault, plus retained clean shutdown.

Host models exercise actual production allocation/open/paging/UAT/destruction bodies with clearly stated kernel/firmware assumptions. Physical NT resource ownership, Windows eviction sequences and GPU coherence remain hardware gates even when those models pass. The ordinary direct-ICD Vulkan external-memory path is already present in frozen Mesa; no runtime/INF/registration change is allowed to manufacture support.

Cache-class refinement before code: the frozen HK maps HOST_CACHED to AGX_BO_WRITEBACK (hk_device_memory.c415); rejecting all shared WB would make this milestone unusable for its normal client. Preserve the immutable existing Plan.cached and direct-binding cache record. Do not create a second cache alias or override VidMm attributes. Actual cross-device coherence must still pass producer/consumer bytes and fences.

## Public paging boundary refinement before integration change

Replay-02 exercised the whole DDI and exposed that detail197 was outside `AgxwUpdateDroppableLocked`'s explicit whitelist. The public wrapper returned ALLOCATION_BUSY; the existing Windows26100 paging contract records that this can bugcheck. Add only the new pure input/representability refusal to the existing guarded-client quarantine path. Do not broaden system/directory/state-corruption refusal handling.

The pure allocation transaction must publish no successful prefix, shadow lease or copy. After its refusal, the existing public drop transaction deliberately invalidates **all** touched canonical/hardware leaves and removes their direct provenance, increments dropped-bind state and refuses later submission. Thus public-DII tests must require exact whole-span invalidation rather than preserve old bindings. The other VM's aliases must remain unchanged. Repeated refusal must remain bounded and lease-free. Mixed permissions already use this established invalidation path. Physical acceptance must reject any dropped update even if BuildPagingBuffer returned SUCCESS.

## Physical client contract before implementation

The client uses the frozen ICD's ordinary Vulkan1.1 `VK_KHR_external_memory_win32` path. It requires both IMPORTABLE and EXPORTABLE opaque NT handle support and exact standard LUID. Opaque imports preserve the producer's exact allocationSize/memoryTypeIndex and use matching buffer usage/size; the owning NT handle remains open across producer destruction and consumer import, then is closed exactly once. Vulkan imports do not consume that NT handle (https://docs.vulkan.org/refpages/latest/refpages/source/VkImportMemoryWin32HandleInfoKHR.html). KMT global handles are forbidden.

Producer creates private source and an exportable shared destination, maps both only as their creator, writes independent source pattern and destination poison, and executes one real vkCmdCopyBuffer. It emits a transfer→host read barrier and an explicit local→EXTERNAL ownership release, waits its real fence, checks every shared destination/source word and exports complete byte artifacts. The shared memory remains retained by the NT handle while all producer resources and its VkDevice are destroyed. Consumer is created only afterward, imports that same NT memory, creates a separate private readback, never maps the imported shared allocation, acquires EXTERNAL→local ownership, and executes a second real GPU copy into private readback. Its fence and every word must match. The queue transfer follows the external-memory ownership contract (https://docs.vulkan.org/spec/latest/chapters/synchronization.html).

Additional failures: unsupported/import-only/export-only handle type; dedicated allocation requirements; mismatched size/type/buffer requirements; duplicate/null NT export handle; failed export/import; early handle close; producer lifetime retained accidentally by an extra VkDevice or import; missing release/acquire; consumer source CPU-copy shortcut; incomplete byte dump; failed/timeout submit or wait. Unknown GPU ownership must retain resources and fail, not destroy active objects. Partial creation before submission cleans only successfully owned handles; a failed consumer still releases the retained NT handle when ownership is known. The model must execute this actual workload body with modeled Vulkan/KMT objects and validate ordered create/export/retire/destroy/import/acquire/copy/retire/close, inject failures, and emit source-bound artifacts. It cannot attest Windows handle security, VidMm placement, GPU cache behavior, or firmware execution.

NT-handle close failure is an uncertain ownership outcome even after both GPU devices are destroyed. The client must keep `cleanup_complete=0` through its final exit, must not retry an unproven handle, and must not report successful cleanup merely because its GPU fences retired. Add this modeled failure before finalizing the close path.

Independent review found an artifact false-positive: separate control and API lists allowed producer WaitForFences/DeviceWaitIdle pairs to move after producer destruction while both lists remained individually ordered. Before oracle revision, require one exact interleaved transcript: create boundaries enclose real CreateDevice; all construction precedes input/barriers; copy recording precedes End/Submit/Wait; successful Wait precedes OUTPUT/DUMP; DeviceWaitIdle follows output and precedes destruction; phase2 CreateDevice follows completed phase1 destruction. The exact saved reorder counterexample and early consumer-create pairs must fail through the complete artifact checker, without changing any actual workload behavior.

## Separate Vulkan instances before external-boundary revision

The owning definition of VK_QUEUE_FAMILY_EXTERNAL is a queue outside the resource's current VkInstance (https://docs.vulkan.org/refpages/latest/refpages/source/VK_QUEUE_FAMILY_EXTERNAL.html). The original same-instance/two-device client did not establish that boundary. Before revising it, require distinct sequential producer and consumer instances; close the producer device **and instance** before consumer instance creation. Keep only the owning NT resource handle across that interval. The consumer must independently reproduce the exact valid LUID/node/vendor/device/name identity and equal deviceUUID/driverUUID. Failure to create/enumerate/identify a consumer cleans only its own known instance and the retained NT owner; partial instance failure with unknown destruction capability must remain visible retention. Each instance's memory/external-buffer capabilities are queried afresh, and the imported size/type remains the producer's exact values. Model begin/end callbacks represent the owning Windows-facing instance adapter; the actual workload must call them in this order, and missing producer instance destruction or identity refusal must prevent a pass. Add full interleaved artifact negatives for early consumer instance creation, missing instance destruction and mismatched UUIDs. No KMD change is required.


## V2 client correction, recorded before code

Frozen34b801/v1 performs a producer mapped shared-output read after EXTERNAL release but before a matching acquire. The [owning synchronization specification](https://docs.vulkan.org/spec/latest/chapters/synchronization.html#synchronization-queue-transfers) does not establish defined resource contents in that interval; release may itself access backing memory. Preserve v1 and withhold its client qualification. This does not implicate or change the KMD.

V2 must retain exactly two real GPU copies/submissions/fence waits and separate instances, NT owner, UUID/LUID checks and full teardown. Before producer submit, verify every source and shared poison word and log both exact hashes. After release retirement, inspect only the private source for unchanged bytes; never read/hash/dump the released shared mapping. Require every consumer destination word after EXTERNAL acquire and copy, with one phase2 artifact and exact transcript. Producer output artifacts/claims must be rejected, not ignored. No dummy GPU operation or additional submit is permitted.

Failure coverage: model memory becomes inaccessible to host reads immediately after producer release retirement, and remains so until modeled consumer acquire/GPU execution. The actual production client body must pass with this prohibition; a targeted injected post-release host read must fail under ASan. Source/poison corruption before submit must refuse without a submission; skipped first copy, skipped second copy, wrong consumer data, missing acquire/release, extra submit, missing/extra producer artifact, failed consumer dump, and incomplete fence/lifetime/identity must fail. Existing retained-ownership failures and mutations remain. Modeling this rule is not physical cache-coherence proof.

Native client build, oracle, model and new v2 package must bind a clean followup commit. Keep every drivers/ source byte and version unchanged, retain the exact v1 KMD binary/INF and its build receipt with explicit older source commit plus byte-identical current driver-input proof; do not relabel a v1 binary as rebuilt from the client-only commit. Frozen package v1 remains immutable.
