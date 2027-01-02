# Borealis Windows port — non-Mesa artifacts

Companion directory to the read-only Mesa reference worktree
(`$ASAHI/worktrees/mesa-agx-failclosed-g15-g17`) and its
scratch copies. The KMD UAPI and WDDM contract headers now live in
`drivers/AppleAgxWddm/core/` (`kmd_uapi.h`, `agxw_contract.h`; replacing the
deleted pre-Glass `src/kmd-uapi-core/` and `src/kmd-syncobj-core/` paths);
this directory holds artifacts that sit *alongside* Mesa source without being
Mesa source themselves.

*(Historical plan `docs/gpu/honeykrisp-h1-execution.md` was archived outside
Glass; see [`drivers/AppleAgxWddm/CONTRACT.md`](../../drivers/AppleAgxWddm/CONTRACT.md)
for the current KMD↔userspace contract.)*

## `overlay/`

The Windows `drm-uapi/` include overlay: a shadow include
directory that lets the *real, unmodified* MIT `asahi_drm.h` from the mesa
worktree compile on a host with no `<sys/ioctl.h>`/`<sys/ioccom.h>` (i.e.
Windows), by pre-defining `drm.h`'s own include guard and supplying its
symbols from `drivers/AppleAgxWddm/core/kmd_uapi.h`'s already-pinned
primitives. See `overlay/ntagx_drm_compat.h`'s header comment for the full
mechanism, and `overlay/overlay_smoke_test.c` for the cross-syntax-check.

Meson wiring (`-I` ordering: `overlay/` first, then
`drivers/AppleAgxWddm/core`, then the mesa worktree's `include/`) keeps this
directory Mesa-independent so it can be exercised standalone on this host.

## D3DKMT external memory

The `d3dkmt` build applies patch 0035 on top of the source-pinned Mesa tree and
advertises `VK_KHR_external_memory_win32`. Both opaque handle forms alias the
original dxgkrnl allocation: `OPAQUE_WIN32` uses an owning NT handle minted by
`D3DKMTShareObjects`, while `OPAQUE_WIN32_KMT` retains the non-owning
`hGlobalShare` identifier. Shared allocations are one-allocation resources
(`CreateResource | CreateShared`), and import uses `OpenResource*`; it never
creates or copies replacement backing. Foreign resource shapes, named imports,
mixed NT/KMT export requests, keyed-mutex resources, and non-D3DKMT builds fail
closed.

Patch 0050 adds the narrower same-process present path used by Aurora's D3D11
UMD. A private DXVK interop method tags the already-validated local D3DKMT
allocation handle and imports it as `OPAQUE_WIN32_KMT`. Honeykrisp makes the
allocation resident and creates only its BO/GPU-VA wrapper; the record is
marked borrowed, so teardown never calls `D3DKMTDestroyAllocation2`. The tag
is accepted only for the exact KMT/allocation-only shape and is rejected by
the public handle-properties path. Conventional NT/global-share imports remain
unchanged.

## D3DKMT GPU-VA reservations

Patch 0036 keeps AGX's native 16 KiB bind/page-table contract unchanged while
aligning the outer `D3DDDI_RESERVEGPUVIRTUALADDRESS` envelope inward to the
Windows-required 64 KiB granularity. The complete 64 KiB block containing the
fixed firmware carve-out is omitted. This rule lives in the portable D3DKMT
core and is exercised by the regular and ASan/UBSan host suites.

Set `NTAGX_ENUM_LOG=1` to print the two `D3DKMTEnumAdapters2` results and each
candidate's complete `KMTQAITYPE_UMDRIVERPRIVATE` identity/parser result. The
switch is diagnostics-only; adapter filtering remains fail-closed and silent
by default.

## D3DKMT GPU-VA update context

Patch 0041 keeps all AGX ownership in `AppleAgxWddm` and fixes the first
post-device-open mapping boundary. `D3DKMTUpdateGpuVirtualAddress` is issued
against one ordinary WDDM virtual-addressing context plus its own monitored
fence; it no longer passes a null context or aliases the paging-queue fence.
Update N waits for fence N, completion signals N+1, and the winsys waits for
N+1 before returning so Honeykrisp retains DRM VM_BIND's synchronous contract.
This context is created only after the fixed VA reservations and USC window
exist and is destroyed before the D3DKMT device.

Patch 0044 gives those process-global reservations an exact adapter-LUID lease.
Patch 0045 extends that ownership boundary to the D3DKMT device itself: a
physical-device winsys and its logical-device winsyses retain one dxgkrnl
device/VM/root while keeping their paging queues, contexts, and fences private.
The physical-device winsys and every logical-device winsys reuse one reservation
set, and the last reference releases it. Partial release failures retain their
range bits and are repaired transactionally by the next acquire, so logical
device creation cannot collide with enumeration or create an ABA hole.

Patch 0046 closes that ownership chain on every successful Vulkan teardown.
`agx_close_device` now recognizes the D3DKMT ops and invokes the ordered winsys
close instead of passing the winsys pointer to `CloseHandle`.  Queue contexts,
the VA context, paging queues, the shared device lease, and the adapter are
therefore released while their UMD bookkeeping is still live, rather than being
left to dxgkrnl's process-exit cleanup.

## Fragment attachment cache ranges

Patch 0047 snapshots the exact image planes used as color/depth/stencil render
targets into each VDM control stream and emits them through
`DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS`. These records give firmware the concrete
ranges needed for render-to-compute cache management, including Vulkan's
image-to-buffer readback path. The submit splitter counts only hardware
commands and keeps synthetic attachment records in the same ioctl as the VDM
command they describe.

Patch 0048 makes the existing `AGX_MESA_DEBUG=nopreamble` diagnostic apply to
internal Honeykrisp meta shaders as its name promises. The default compiler
path is unchanged; this provides a bounded A/B for promoted texture state in
IMG2BUF without maintaining a special binary.

Patch 0049 adds an `ASAHI_MESA_DEBUG=resource`-gated record of the exact
fragment attachment ranges carried by a VDM stream. It is silent in normal
operation and makes live cache-transition evidence reproducible.

Patch 0057 completes that per-command write set for outputs that do not come
from image stores. A VDM stream records whether a draw actually enabled
occlusion counting and, when it did, publishes the exact device query-table BO
range named by `isp_oclqry_base`. Fragment and compute timestamp writes publish
their retained eight-byte user DVA as well. Exceeding the firmware attachment
limit fails the submission instead of silently dropping an output range; the
KMD therefore never has to guess an allocation length or expose stale CPU bytes
after a successful fence.

Patch 0058 extends the same exact publication contract to general shader
writes. Honeykrisp classifies NIR writes before descriptor lowering, snapshots
push-descriptor ranges into each command stream, and resolves ordinary storage
buffer, storage-image, and storage-texel descriptor ranges when the queue is
submitted. Vertex, fragment, and compute write sets are kept separately,
deduplicated, and bounded by the kernel's attachment limit. Transform-feedback
ranges are included in the vertex set. Potential writes whose target cannot be
enumerated exactly -- including raw/global/bindless addressing, dynamic storage
offsets, update-after-bind descriptors, and tracker overflow -- clear the
versioned completeness declaration. The Windows KMD may run such a submission
only while every relevant allocation is directly GPU-backed; if fallback
shadow pages exist, it completes the packet as a fault before firmware
publication. Thus direct/native leaves keep the zero-copy fast path while no
fragmented GPU write is reported coherent from an incomplete write set.

Patch 0059 consumes Aurora's private linear-primary record before generic image
initialization and permits the exact packed BGRA row stride only for that
strictly validated scanout shape. Normal AIL image alignment remains unchanged,
and malformed or non-linear requests fail rather than silently selecting a
different layout.

Patch 0060 makes executable-heap classification a checked production invariant
at the D3DKMT boundary. Each bind rebuilds a caller-local USC window from the
independent device shader base and requires the winsys policy copy to agree.
Immediately before `D3DKMTUpdateGpuVirtualAddress`, under the winsys lock, the
fully materialized operation array is regenerated and compared with the
original binds. A USC mapping below the first legal production heap, a W+X
mapping, or any policy/operation disagreement fails with `EIO` before entering
dxgkrnl. The first invariant failure in a process is also emitted to stderr and
the debugger and is best-effort appended to
`C:\ProgramData\AuroraSilicon\honeykrisp-gpuva-guard.log`.

Patch 0061 closes the WDDM CPU-write ownership transition for native AGX
executables. D3DKMT executable BOs are created write-back, then each exact
pool, preamble, linked-shader, and command-staging upload range is published
with `D3DKMTInvalidateCache` before its GPU VA is consumed. Linux, virtio, and
the legacy private Windows winsys keep no-op backend hooks, so their existing
coherency models and binary behavior are unchanged.

Patch 0062 points Honeykrisp's dynamic BG/EOT USC shader record at the
compiler-declared `main_offset`, matching the Gallium and precompiled-program
paths. This prevents an aligned zero prefix in the executable allocation from
being mistaken for the main meta-shader entry.

Patch 0063 adds the `NTAGX_BG_EOT_LOG=1` discriminator for that dynamic
compiler path. It reports compiler metadata and hashes/nonzero counts for both
the source binary and its own executable-pool mapping after the WDDM cache
handoff, without mapping physical memory or changing normal behavior.

Patch 0064 replaces timing-sensitive per-upload publication as the submission
authority with contract v3's bounded CPU-read set. Each D3DKMT submit includes
the just-written DMA header/command buffer and a sorted, coalesced whole-BO
range for every live CPU mapping or shareable allocation. This uniformly
covers shaders, pools, descriptors, ordinary and device-address buffer reads,
textures, indirect inputs, and events; overflow fails before the first KMT
call. The KMD resolves the exact current UAT backing, cleans direct cached
pages, gathers fragmented shadow pages, and retains their allocation generation
through completion. Existing `D3DKMTInvalidateCache` calls remain an eager
optimization, not the correctness boundary.

Patch 0065 makes the AGX debug-build disassembler honor the exact shader byte
count its public wrapper already receives. Its generated instruction decoder
previously copied a full sixteen-byte lookahead from every instruction pointer,
including a shorter final span at a mapping boundary; this was captured as a
repeatable LogonUI access violation at the vector load in
`_disassemble_instr`. The decoder now zero-pads only a private lookahead,
rejects encodings longer than the real remaining bytes, and handles a final
one-byte fragment without reading past it. Complete instruction streams and
release rendering stay byte-identical.

Patch 0066 fixes the contract-v3 staging declaration itself. The DMA header
and command payload occupy only part of a native page, but v3 read ranges are
16 KiB bindable envelopes. Publishing the byte-exact payload made Honeykrisp
reject every small submit before `D3DKMTSubmitCommand`. The D3DKMT winsys now
publishes the staging BO's complete aligned allocation while keeping the exact
payload length for the copy and eager cache handoff.

Patch 0067 keeps USC-heap addresses absolute when building the declared CPU
read set. `agx_va::addr` already includes `shader_base` for both the main and
USC heaps; adding the base again made every CPU-mapped executable range name
an unmapped VA, which the KMD correctly rejected with
`STATUS_CONFLICTING_ADDRESSES` before AGX transport. The same correction is
applied to fault-address BO lookup so diagnostics report the real executable.

Patch 0068 removes the shared manual-reset event from D3DKMT CPU waits.
Microsoft documents asynchronous event signaling but no cancellation API, so
an event can remain armed after a caller-side timeout and a later completion
can wake an unrelated waiter. Infinite waits now use D3DKMT's synchronous
NULL-event form, while finite waits poll the contract-required CPU-visible
monitored-fence mappings with the original bounded deadline. Missing mappings
and inconsistent successful waits fail closed. The portable wait predicate is
covered by strict and sanitizer-enabled eight-thread host tests.

Patch 0051 keeps AGX shader compilation fail-safe when backend-specific NIR
violates the iadd/imad immediate-shift domain.  Valid shifts 0 through 4 keep
the single-instruction fast path; larger or nonconstant shifts use the general
BFI lowering before iadd/imad, preserving arithmetic without a release-build
packer abort in a system process.

Patch 0052 makes the native UVS boundary type-correct. ST_VARY stores a
32-bit component, so a 16-bit mediump producer is converted according to the
logical store-output type before native lowering; already-32-bit output values
retain the zero-cost path. This prevents valid system shaders from reaching
the ST_VARY packer with an impossible 16-bit source register.

## Patches `0069–0094` (shared resources, UMA budget, sync/fences, G13 & M5)

Subsequent patches in `patches/` extend the Windows D3DKMT port through
unified M1–M6 hardware bring-up:

- **Shared, borrowed, and donor BOs (`0069–0073`):** `0069` logs kernel
  refusals on borrowed local imports; `0070` opens runtime-labeled shared
  resources; `0071` accepts larger opened allocations on Win32 import; `0072`
  marks Aurora tight-linear scanout donor BOs; `0073` distinguishes truly
  shared from shareable D3DKMT BOs.
- **Memory budget and dynamic UMA (`0074–0075`, `0090`):** `0074` and `0075`
  sized the sysmem heap to the legacy 1 GiB AGBP carveout and advertised
  `VK_EXT_memory_budget`; `0090` restores full dynamic UMA heap sizing and
  memory budget on Windows once Pure Dynamic UMA replaced the fixed carveout.
- **Stability, compiler, and VA-fence fixes (`0076–0082`):** `0076` guards
  failed `agx_bo_create` in `hk_CreateEvent`; `0077` enables
  `vertexPipelineStoresAndAtomics` for FL 11_1; `0078` stops AGX packing
  asserts from aborting the host process; `0079` narrows 32-bit sources on
  f16 ALU ops; `0080` waits synchronously on GPUVA fences; `0081` propagates
  geometry-heap allocation failures; `0082` compile-gates Windows forensics.
- **Submit read-set caching and authoritative empty-submit sync (`0083–0089`):**
  `0083` caches D3DKMT submit read-set membership; `0084`–`0089` make empty
  and signal-only submits authoritative on CPU/binary/timeline syncs, trace
  queue timeline gaps, validate external output fences, and remove the
  disproven real-submit retire poison.
- **G13 ordering, own-timestamps, and M5 ray-tracing gating (`0091–0094`):**
  `0091`–`0092` order G13 prior render/compute work, drain bridge waits, and
  track read pages; `0093` skips kernel render-timestamp stamping when
  `hk_own_timestamps` is active; `0094` gates native M5 acceleration-structure
  state on advertised ray-tracing features.
