<!-- SPDX-License-Identifier: MIT -->
# AppleAgxWddm — kernel↔userspace contract, **v3** (binding for task #11)

> [!NOTE]
> **Current HEAD alignment (`origin/unified-windows`, `DriverVer 0.1.999.0`).**
> This document started as the pre-implementation ABI contract for task #11
> (Honeykrisp winsys) and task #9 (D3D11 UMD). The normative ABI sections below
> have been reconciled against `core/agxw_contract.h`, `AppleAgxWddm.inx`, and
> `km/`: `AppleAgxWddm.sys` is now the shipped unified WDDM 2.4 (`0x9006`,
> opt-in WDDM 2.5 `0xA00B`) display+render miniport (`DisplaySupported = 1`,
> `HybridDiscrete = FALSE`; `AppleDisplay.sys` and `AppleAgxGpu` are retired),
> announces `params_blob_size = 616` (`AGXW_PARAMS_GLOBAL_G17_SIZE`) across
> G13, G14, and unified adapters, accepts `submit_private` up to v5/v6,
> exposes `AGXW_ESC_OP_COUNT = 8` escapes, `AGXW_SEGMENT_COUNT = 2` segments,
> `AGXW_NODE_COUNT = 5` nodes, registers `AgxwPatch` as a no-op/CDD-status
> callback, and ships native `AuroraD3D11.dll` + ARM64X `AuroraD3D12.dll` (no
> WoW64 DLL). Early bring-up rationale in §10–§11 and §13 is preserved as
> historical design context; `core/agxw_contract.h` is always the
> machine-checked source of truth.

> ## Changes in v3 (2026-08-20) and later additive extensions
>
> The 48-byte adapter identity publishes `submit_private_max_version` in its
> former reserved tail. Subsequent additive extensions (preserving
> `AGXW_CONTRACT_VERSION = 3` under the tail-growth/append-only rules of §9)
> added `submit_private` v5 (separate `clean_ranges` + `HOST_WRITES_RELEASED`,
> Vulkan default) and v6 (bounded `primary_write_ranges` + granular shadow
> sync flags; reported as `submit_private_max_version = 6` on unified
> adapters, G13, and J414s with the runtime-device bridge), standardized
> `params_blob_size = 616` across G13/G14/unified adapters, added allocation
> flag bits 9–11, escape ops 5 and 7 (`AGXW_ESC_OP_COUNT = 8`), and high-bit
> capability/admission policy flags (`AGXW_IDENTITY_FEAT_*`, bits 54–63).
> Version-3 and version-4 submissions share one per-context FIFO, so ordinary
> Honeykrisp traffic and dependency-free D3D12 slices cannot overtake a
> deferred version-4 wait packet.

> ## Changes in v2 (2026-08-05) — read these first if you built against v1
>
> Task #11's D3DKMT port validated v1 in the strongest way available: all 23
> ioctls map, only the two escapes are used, and `grep GEM_CREATE` over the
> backend returns nothing. It also found one defect and answered two open
> questions.
>
> | Change | Action for you |
> | --- | --- |
> | **§3.5 `GEM_BIND_OBJECT` redesigned.** `AGXW_ALLOC_TIMESTAMP` is deleted and its bit retired; timestamp binding is now `AGXW_VAPROT_TIMESTAMP` in `DriverProtection` on `MapGpuVirtualAddress`. **Still no third escape.** | Delete the interim identity mapping; bind via the VA path. |
> | **§3.4 `fixed_va` removed.** Confirmed dead on Windows. | Nothing — the shape is gone. |
> | **§6.4 shared-syncobj reset.** Not a bug today; the rule to adopt *now* is that an exported syncobj may never be reset. | Use absolute timeline values on anything created `Shared = 1`. |
> | **§4.9 handle density, new.** D3DKMT handles are sparse and ~2³⁰; never an index or a loop bound. | Nothing — your `bo->uapi_handle` split is the documented pattern. |
> | `AGXW_CONTRACT_VERSION` **1 → 2** | Recompile against `core/agxw_contract.h`. A stale v1 flag now fails validation loudly. |
>
> Still outstanding and owed to you: the Stage 2 result on whether
> `ReserveGpuVirtualAddress` honours `BaseAddress` as mandatory (§11 item 2). I
> have no hardware this run, so it is **untested**. Your isolating it to
> `d3dkmt_reserve()` means it stays cheap either way.

**Status:** living ABI specification backed by shipped, hardware-verified code
in `drivers/AppleAgxWddm/core/agxw_contract.h` and `km/` (originally drafted as
the pre-implementation design contract for tasks #9 and #11).

**Audience:** Mesa Borealis / Honeykrisp winsys (D3DKMT), native `AuroraD3D11.dll`,
ARM64X `AuroraD3D12.dll`, and optional Triton D3D11 UMD (`umd/`).

**Provenance discipline used throughout:**
- **MEASURED** — read out of a pinned header or source file on this host, cited `file:line`.
- **DECIDED** — my design choice; stable unless this document is revised.
- **ASSUMED** — depends on dxgkrnl behaviour I cannot observe without hardware. Flagged individually with what would falsify it.

**Pinned inputs (MEASURED):**

| Input | Version | Path |
| --- | --- | --- |
| WDK | 26100.6584 | `/path/to/asahi-workspace/build/deps/wdk-arm64-26100.6584/package/c/Include/10.0.26100.0` |
| Windows SDK | 26100.6584 | `.../windows-sdk-cpp-26100.6584/package/c/Include/10.0.26100.0` |
| De-facto historical contract | `drivers/AppleAgxWddm/core/kmd_uapi.h` *(migrated from retired `drivers/AppleAgxGpu/cores/kmd-uapi-core/kmd_uapi.h`)* | mirrors Mesa `asahi_drm.h` @ `47c7d2f27d3` |

---

## 0. TL;DR — answers to the seven questions

| # | Question | Answer |
| --- | --- | --- |
| 1 | Adapter identity | Normal dxgkrnl-managed unified WDDM 2.4 (opt-in 2.5) display+render adapter. `D3DKMTEnumAdapters2` / `OpenAdapterFromLuid` work. `RenderSupported=1`, `DisplaySupported=1` on unified/FULL adapters with internal DCP (`HybridDiscrete=FALSE`; `AppleDisplay.sys` and `AppleAgxGpu` are retired). Identity blob via `KMTQAITYPE_UMDRIVERPRIVATE`. |
| 2 | Allocation model | `pPrivateDriverData` = `AGXW_ALLOC_PRIVATE` (§3, flags bits 0–2, 4–9, 11; bit 3 retired; bit 10 `LINEAR_TIGHT` reserved). AGX `WRITEBACK`/`VM_PRIVATE` live here. **`LOW_VA`, `EXEC` and `TIMESTAMP` do *not*** — all three are mapping properties (§3.3, §3.5). Standard allocations, shared primaries, direct-scanout primaries, and NV12/P010 video planes are supported. |
| 3 | **GPU VA regime** | **(a) — WDDM 2.0 GpuMmu.** Userspace keeps `agx_va_alloc()`. `ReserveGpuVirtualAddress` honours `BaseAddress` and `Minimum/MaximumAddress`; `MapGpuVirtualAddress` is per-range (offset+size); `UpdateGpuVirtualAddress` is the batched VM_BIND analogue. Full detail §4. |
| 4 | Context/queue | One `D3DKMTCreateDevice` per AGX VM. `CreateContextVirtual` per AGX queue. `AGXW_NODE_COUNT = 5` (node 0 = 3D/Compute; nodes 1–4 = Video Decode, Video Encode, Copy, Video Processing telemetry engines). `usc_exec_base` in context `pPrivateDriverData`. §5. |
| 5 | **Sync** | Monitored fences. `WaitForSynchronizationObjectFromCpu` takes the fence+value array. **`FenceValueCPUVirtualAddress` is available** for lock-free reads. `D3DKMTShareObjects` works. §6. |
| 6 | Submission | `SubmitCommand` with `Commands` = a GPU VA written by userspace. AGX cmdbuf blob passed **verbatim** in `Commands` after `AGXW_DMA_HEADER`; `pPrivateDriverData` is `AGXW_SUBMIT_PRIVATE` (up to v5/v6). User contexts use final GPU VAs (no patching; `AgxwPatch` is registered solely as the required paging/CDD no-op callback). §7. |
| 7 | Escapes | `AGXW_ESC_OP_COUNT = 8`: `GET_PARAMS` (0, 616-byte payload), `GET_TIME` (1), `GET_POOL` (2), reserved (3), `QUERY_ALLOCATION` (4), `G13_PRESENT_FB` (5), retired `G13_PERF` (6), `VIDEO_COMPLETE` (7). Header struct in §8. Object creation, binding, and GPU submission go through real WDDM. |

**Answer 3 and 5 are DECIDED and shipped.**

**D3D UMD questions are answered in §12.** Private-data sizes are **pinned and
asserted** (§12.1); GPU VAs are valid at **record time** (§12.2); segments
(`AGXW_SEGMENT_COUNT = 2`: Aperture + Local/UMA) expose direct CPU visibility
where applicable (§12.3). Both Vulkan and D3D bottom out in one allocator and
one handle namespace — mechanism in **§12.7**.

---

## 1. Why the translation looks the way it does

The retired `drivers/AppleAgxGpu` ioctl surface was the original de-facto
contract (its header now lives at `core/kmd_uapi.h`). It was a
byte-exact mirror of Asahi's `asahi_drm.h` (11 ioctls) plus a Windows extension
(12 more: 9 syncobj, `GEM_CLOSE`/`GEM_MMAP`/`GEM_MUNMAP`), all reached through
`DeviceIoControl` on `\\.\AGXKMD` with `CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800+id,
METHOD_BUFFERED, FILE_ANY_ACCESS)` (MEASURED, `kmd_uapi.h:1019-1028`).

The whole point of this exercise is **allocator unification**: one kernel
interface, one GPU VA regime, one handle namespace, so that D3D primaries and
shared surfaces can cross into Vulkan. A contract that pushed the load-bearing
operations through `D3DKMTEscape` would rebuild the split we are removing. So
the rule applied is:

> **Escape only where WDDM has no equivalent. Everything with a WDDM equivalent
> uses it, even where the escape would be less work.**

Mapping, ioctl by ioctl:

| AGXKMD ioctl | WDDM equivalent | Notes |
| --- | --- | --- |
| `GET_PARAMS` (0) | **Escape** `AGXW_ESC_GET_PARAMS` | No WDDM equivalent for the 616-byte device-config blob (592-byte prefix + 24-byte tail). §8. |
| `GET_TIME` (1) | **Escape** `AGXW_ESC_GET_TIME` | Ditto. §8. |
| `VM_CREATE` (2) | `D3DKMTCreateDevice` | 1 device = 1 VM = 1 UAT context = 1 ASID. §5.1. |
| `VM_DESTROY` (3) | `D3DKMTDestroyDevice` | |
| `VM_BIND` (4) | `D3DKMTMapGpuVirtualAddress` / `FreeGpuVirtualAddress` / **`UpdateGpuVirtualAddress`** (batch) | §4.4. |
| `GEM_CREATE` (5) | `D3DKMTCreateAllocation2` | §3. |
| `GEM_MMAP_OFFSET` (6) | *(gone)* | Was a no-op token anyway (MEASURED: `ioctl_gem.c:320-377` returns a deliberately meaningless 0x1000-strided value). |
| `GEM_MMAP` (21) | `D3DKMTLock2` / `D3DKMTUnlock2` | §3.4. |
| `GEM_MUNMAP` (22) | `D3DKMTUnlock2` | |
| `GEM_CLOSE` (20) | `D3DKMTDestroyAllocation2` | |
| `GEM_BIND_OBJECT` (7) | `D3DKMTMapGpuVirtualAddress` + `AGXW_VAPROT_TIMESTAMP` | Timestamp objects. **Revised in v2**, §3.5. |
| `QUEUE_CREATE` (8) | `D3DKMTCreateContextVirtual` | §5.2. |
| `QUEUE_DESTROY` (9) | `D3DKMTDestroyContext` | |
| `SUBMIT` (10) | `D3DKMTSubmitCommand` | §7. |
| `SYNCOBJ_*` (11-19) | Monitored fences | §6. Nine DRM ops → six D3DKMT calls; the mapping is exact except `TRANSFER`, §6.5. |

**Net: zero escapes for anything that allocates, binds, submits, or synchronises.**
The full escape table (`AGXW_ESC_OP_COUNT = 8`, including `GET_POOL`,
`QUERY_ALLOCATION`, `G13_PRESENT_FB`, and `VIDEO_COMPLETE`) is documented in §8.

---

## 2. Adapter identity

### 2.1 How you find it

A **normal, fully dxgkrnl-managed WDDM adapter**. `AppleAgxWddm.sys` calls
`DxgkInitialize` (`dispmprt.h:3146`) with a `DRIVER_INITIALIZATION_DATA`
(`dispmprt.h:2690-3043`), so dxgkrnl enumerates it exactly like any GPU:

- `D3DKMTEnumAdapters2` lists it. **DECIDED.**
- `D3DKMTOpenAdapterFromLuid` opens it. **DECIDED.**
- `D3DKMTOpenAdapterFromDeviceName` works on its `GUID_DEVINTERFACE_DISPLAY_ADAPTER` interface path.
- DXGI enumerates it (`IDXGIFactory::EnumAdapters`) once a UMD is registered.

**Do not** enumerate by matching a description string. Match on the identity
blob in §2.3.

### 2.2 Adapter type

MEASURED, `d3dkmthk.h` `_D3DKMT_ADAPTERTYPE` and `km/AppleAgxWddmCaps.c:252,327`:

```
RenderSupported   = 1
DisplaySupported  = 1     /* 1 on unified/FULL adapters with internal DCP; 0 on render-only / DisplayExt-only */
SoftwareDevice    = 0
PostDevice        = 1     /* acquires POST display ownership when internal DCP is active */
ComputeOnly       = 0     /* we do render too */
HybridIntegrated  = 0
HybridDiscrete    = 0     /* caps->HybridDiscrete = FALSE; single unified adapter */
```

Standalone `AppleDisplay.sys` (`ACPI\NTAS0070`) and `AppleAgxGpu`
(`ACPI\NTAS0023`) are retired (PR #310 / PR #311 / PR #305). `AppleAgxWddm.sys`
links `common/display/` and `common/dcp/` directly, owns POST display
ownership, VidPN, flips, MPO3, and VSync on laptops/internal-panel Macs, and
sets `caps->HybridDiscrete = FALSE` (no `AuroraDList.dll` / hybrid-discrete
split; `AppleAgxWddm.inx` deletes obsolete `RenderOnlyAdapter` and
`UserModeDListDriverName` keys on legacy upgrades). On desktop /
DisplayExt-only Macs without an internal panel, external outputs are driven
separately by `AppleDisplayExt` + `AppleDisplayExtIdd`.

### 2.3 VendorId / DeviceId — read this carefully

There is **no PCI function**. The adapter is ACPI-enumerated
(`ACPI\AURAAGX0` + SoC-specific `ACPI\AURA*` `_CID`s, legacy `ACPI\NTAS0024` /
`ACPI\NTAS6000`–`NTAS6022`, and probe `Root\AppleAgxWddm`, MEASURED
`AppleAgxWddm.inx` `[Standard.NT$ARCH$.10.0...26100]`).
dxgkrnl gets vendor/device from PCI config space, which does not exist here.

**DECIDED:**

- `DxgkDdiGetVendorAndDevice` (`DXGKARG_GETVENDORANDDEVICE`,
  MEASURED `dispmprt.h:3933-3938` — `_Out_ USHORT VendorId; _Out_ USHORT
  DeviceId;`) reports:
  - `VendorId = 0x106B` (Apple Inc., the real PCI-SIG assignment)
  - `DeviceId = chip_id` low 16 bits (e.g. `0x6020` for T6020 / M2 Pro,
    `0x8142` for T8142 / M5, etc.)
- Because `DXGKDDI_GETVENDORANDDEVICE` is advisory on non-PCI adapters, **do not
  key anything on VendorId/DeviceId.** Use the identity blob:

### 2.4 The identity blob — `KMTQAITYPE_UMDRIVERPRIVATE`

MEASURED: `KMTQAITYPE_UMDRIVERPRIVATE = 0` (`d3dkmthk.h:2363`). This routes to
`DxgkDdiQueryAdapterInfo(DXGKQAITYPE_UMDRIVERPRIVATE)` in the miniport, which is
the sanctioned "who am I" channel and needs **no device or context handle** —
you can call it immediately after `OpenAdapterFromLuid`.

```c
/* D3DKMTQueryAdapterInfo(KMTQAITYPE_UMDRIVERPRIVATE) output. */
#define AGXW_ADAPTER_IDENTITY_MAGIC   0x57584741u  /* 'AGXW' LE */
#define AGXW_ADAPTER_IDENTITY_VERSION 1u

typedef struct _AGXW_ADAPTER_IDENTITY {
    uint32_t magic;             /* AGXW_ADAPTER_IDENTITY_MAGIC */
    uint32_t version;           /* AGXW_ADAPTER_IDENTITY_VERSION */
    uint32_t struct_size;       /* sizeof(AGXW_ADAPTER_IDENTITY) */
    uint32_t chip_id;           /* BCD, e.g. 0x6020 (T6020), 0x8142 (T8142) */
    uint32_t gpu_generation;    /* e.g. 13..18 */
    uint32_t gpu_variant;       /* ASCII variant, e.g. 'G', 'S', 'C', 'D', 'P' */
    uint32_t gpu_revision;      /* BCD; 0x10 == "B0", 0x20 == "C0" */
    uint32_t contract_version;  /* AGXW_CONTRACT_VERSION (3) */
    uint64_t features;          /* drm_asahi_feature bits + AGXW_IDENTITY_FEAT_* (bits 54..63) */
    uint32_t params_blob_size;  /* == AGXW_PARAMS_GLOBAL_G17_SIZE == 616 (G13, G14, and unified) */
    uint32_t submit_private_max_version; /* highest accepted submit version (5 or 6) */
} AGXW_ADAPTER_IDENTITY;         /* 48 bytes */
```

High bits 54–63 of `features` (`AGXW_IDENTITY_FEAT_*` in `core/agxw_contract.h`)
carry KMD capability and UMD admission policy flags (video planes, direct-WB
coherency/clean/overflow, granular shadow sync, and AppContainer-safe UMD gate
policy bits).

**Enumeration rule for Honeykrisp**: iterate `D3DKMTEnumAdapters2`, call
`KMTQAITYPE_UMDRIVERPRIVATE` on each, accept the ones whose `magic` matches and
whose `contract_version` you support. That is the whole probe. Anything else
(a foreign adapter, a WARP adapter) will either fail the query or return a
different magic.

The full 616-byte `drm_asahi_params_global` is a *separate* call — see §8 —
because it is 616 bytes and most callers only need to identify the adapter.

---

## 3. Allocation model

### 3.1 The call

`D3DKMTCreateAllocation2` with `D3DDDI_ALLOCATIONINFO2` (MEASURED,
`d3dukmdt.h`). Per-allocation `pPrivateDriverData` is the struct below. Each
`D3DDDI_ALLOCATIONINFO2` maps 1:1 to one AGX BO.

### 3.2 `AGXW_ALLOC_PRIVATE`

```c
/* D3DDDI_ALLOCATIONINFO2::pPrivateDriverData for AppleAgxWddm. */
#define AGXW_ALLOC_PRIVATE_VERSION 1u

/* agxw_alloc_flags — mirrors enum ntasi_kmd_uapi_gem_flags (kmd_uapi.h:258-261)
 * plus Windows-only lifetime bits. */
enum agxw_alloc_flags {
    AGXW_ALLOC_WRITEBACK   = (1u << 0),  /* == NTASI_KMD_UAPI_GEM_WRITEBACK.
                                          * set   -> MmCached
                                          * clear -> MmWriteCombined
                                          * (MEASURED ioctl_gem.c:166-317) */
    AGXW_ALLOC_VM_PRIVATE  = (1u << 1),  /* == NTASI_KMD_UAPI_GEM_VM_PRIVATE.
                                          * BO is bindable only in the VM of the
                                          * D3DKMT device that created it. */
    AGXW_ALLOC_SHAREABLE   = (1u << 2),  /* NT-handle shareable across processes.
                                          * Mutually exclusive with VM_PRIVATE. */
    /* BIT 3 IS PERMANENTLY RETIRED. It was AGXW_ALLOC_TIMESTAMP in v1; the
     * concept moved to AGXW_VAPROT_TIMESTAMP (§3.5). Never reuse the bit: a
     * stale v1 caller that sets it must fail validation, not silently acquire
     * a new meaning. */
    AGXW_ALLOC_NO_CPU_MAP  = (1u << 4),  /* refuse D3DKMTLock2; GPU-only. */
    AGXW_ALLOC_PRIMARY     = (1u << 5),  /* desktop primary; requires
                                          * SHAREABLE and excludes WRITEBACK,
                                          * VM_PRIVATE, and NO_CPU_MAP. */
    AGXW_ALLOC_PITCH_ALIGN128 = (1u << 6), /* linear standard surface uses the
                                          * 128-byte-aligned pitch, not
                                          * width*4 (see agxw_contract.h). */
    AGXW_ALLOC_SCANOUT_DONOR  = (1u << 7), /* Honeykrisp-only: latch this BO as
                                          * the calling process's pending
                                          * scanout-content donor.  Requires
                                          * SHAREABLE; excludes WRITEBACK,
                                          * VM_PRIVATE, NO_CPU_MAP, PRIMARY,
                                          * PITCH_ALIGN128, ADOPT_EXISTING. */
    AGXW_ALLOC_ADOPT_EXISTING = (1u << 8), /* D3D-UMD-only: this primary's
                                          * DISPLAYED content is the donor the
                                          * same process latched immediately
                                          * before.  Requires PRIMARY; excludes
                                          * PITCH_ALIGN128.  The KMD validates
                                          * process identity, donor liveness
                                          * (create-generation stamped) and
                                          * exact rounded byte size, and FAILS
                                          * THE CREATE on any mismatch.
                                          * Motivation: dxgkrnl refuses every
                                          * cross-device import of a bare
                                          * allocation (tagged local import
                                          * 242/242 E_INVALIDARG; ShareObjects
                                          * on an allocation handle
                                          * 0xc000000d), so DWM's Honeykrisp
                                          * image and the runtime primary can
                                          * only be the same bytes if the KMD
                                          * itself scans the donor's pages out
                                          * for the adopting primary. */
    AGXW_ALLOC_DIRECT_SCANOUT = (1u << 9), /* One allocation is simultaneously
                                          * the D3D runtime primary, render
                                          * target, and DCP scanout surface
                                          * (§3.7). Requires PRIMARY|SHAREABLE;
                                          * excludes WRITEBACK, VM_PRIVATE,
                                          * NO_CPU_MAP, PITCH_ALIGN128,
                                          * SCANOUT_DONOR, ADOPT_EXISTING. */
    AGXW_ALLOC_LINEAR_TIGHT   = (1u << 10), /* RESERVED (excluded from
                                          * AGXW_ALLOC_FLAGS_ALL and refused
                                          * by all consumers until kernel check
                                          * lands). */
    AGXW_ALLOC_EXPLICIT_CPU_SYNC = (1u << 11), /* VM-private, CPU-visible RO or
                                          * executable command-memory allocation
                                          * whose CPU writes are explicitly
                                          * declared in submit v6 read_ranges
                                          * (or synced via v6 overflow flags). */
};

typedef struct _AGXW_ALLOC_PRIVATE {
    uint32_t version;      /* AGXW_ALLOC_PRIVATE_VERSION */
    uint32_t struct_size;  /* sizeof(AGXW_ALLOC_PRIVATE) */
    uint64_t size;         /* requested bytes; rounded up to 16 KiB by the KMD */
    uint32_t flags;        /* enum agxw_alloc_flags */
    uint32_t align_log2;   /* 0 => 14 (16 KiB). Must be >= 14. */
    uint64_t reserved;     /* 0, or an AGXW standard-allocation descriptor */
} AGXW_ALLOC_PRIVATE;      /* 32 bytes */
```

**Rounding is not optional.** The KMD rounds `size` up to 16 KiB (and 64 KiB
for WDDM large-page allocations). On unified M1–M6 adapters, Pure Dynamic UMA
is the default (zero static firmware VRAM carveout; VidMm backs ordinary
allocations dynamically in Segment 1, with a reporting-only Segment 2 when
`UmaDedicatedVramSize != 0`, and dedicated primary/snapshot pools for scanout).
Legacy `NTAS0024` G13/G14 adapters retain the authenticated AGBP v1 resource-15
pool (16-KiB native pages, disjoint cached and noncached halves) for fallback
and local-segment leases.

### 3.3 `LOW_VA` and `EXEC` are **not** allocation flags — please re-read

You asked for `LOW_VA` (the 32-bit USC region) and `EXEC` in
`pPrivateDriverData`. **They do not belong there, and this is not me being
awkward — it is true on Linux too.**

MEASURED: `enum drm_asahi_gem_flags` (`kmd_uapi.h:258-261`) has exactly two
members, `WRITEBACK` and `VM_PRIVATE`. There is no `LOW_VA` and no `EXEC` in
the kernel ABI. `AGX_BO_LOW_VA` / `AGX_BO_EXEC` are **Mesa-side** flags in
`agx_device`; they steer which heap `agx_va_alloc()` picks. They never reach the
kernel because on Linux the kernel does not allocate VA — you do.

That property survives exactly under model (a):

- **`LOW_VA` →** `D3DKMTReserveGpuVirtualAddress` with
  `MinimumAddress`/`MaximumAddress` bounding your USC window (§4.3). You keep
  owning the heap; the OS just honours the bound.
- **`EXEC` →** `D3DDDIGPUVIRTUALADDRESS_PROTECTION_TYPE.Execute` on
  `MapGpuVirtualAddress` (§4.5). It is a *mapping* protection, which is where
  execute permission lives in the AGX UAT too — MEASURED
  `pgtable.rs` `UAT_AP_BITS`/`UXN`/`PXN` are PTE bits, and
  `AgxkmdUatProtFromBindFlags` (`uat.c:300-318`) derives `uxn`/`pxn` from the
  *bind* flags, not from the GEM flags.

So the split is: **cacheability and VM-privacy are allocation properties;
address placement and execute/read/write permission are mapping properties.**
That matches AGX hardware and it matches WDDM. Nothing is lost.

### 3.4 CPU access — replaces `GEM_MMAP`

`D3DKMTLock2` / `D3DKMTUnlock2`. Cacheability comes from
`AGXW_ALLOC_WRITEBACK`, decided at create time, not at lock time. The mapping
you get back is the MDL mapped into your process, same as `GEM_MMAP` does today
(MEASURED `ioctl_gem.c:522-609`: `MmMapLockedPagesSpecifyCache(..., UserMode,
CacheType, ..., MdlMappingNoExecute)`).

**Dropped: `fixed_va`. Resolved — this is now settled, not an open question.**
`GEM_MMAP` honours a MAP_FIXED-style CPU address
(`ntasi_kmd_uapi_gem_mmap.fixed_va`, `kmd_uapi.h:889-894`) because
`agx_bo_map_placed()` wants it. `D3DKMTLock2` has no equivalent.

Task #11 confirmed `agx_bo_map_placed()` is **dead on Windows** — reachable only
through `VK_EXT_map_memory_placed`, which patch 0007 already disables. So the
shape is gone from the contract entirely rather than carried as something
nothing uses. If that extension is ever re-enabled, this needs a real design and
a contract-version bump; it is not a thing to quietly reintroduce.

### 3.5 `GEM_BIND_OBJECT` / timestamp objects — **REVISED in contract v2**

**Version 1 of this section was wrong and could not be implemented.** Task #11
was right on both counts: `agxw_alloc_private` had no `object_handle` field, and
`hk_query_pool.c:287` binds timestamps to an **already-created** BO, so a
create-time association cannot express it.

**The revision, in one line:**

> **Timestamp binding is a GPU VA *mapping* property, carried in
> `DriverProtection` as `AGXW_VAPROT_TIMESTAMP`. `AGXW_ALLOC_TIMESTAMP` is
> deleted and its bit permanently retired.**

#### Why this and not a third escape

I looked for the escape and could not justify it, which is the answer you wanted
and also the correct one. What decided it was reading what
`GEM_BIND_OBJECT` *does* rather than what its ioctl looks like. MEASURED,
`file.rs:813-853`:

```rust
let bo = gem::ObjectRef::new(gem::Object::lookup_handle(file, data.handle)?);
let mapping = Arc::new(device.gpu.map_timestamp_buffer(bo, offset..end_offset)?, ...);
```

**It is `map_timestamp_buffer(bo, offset..end)` — a subrange mapping of an
existing BO into the firmware's address space.** That is a mapping operation
wearing an object-creation costume. WDDM already has a first-class call for
"map a subrange of an existing allocation, post-creation, with driver-defined
semantics": `D3DKMTMapGpuVirtualAddress`, whose `OffsetInPages`/`SizeInPages`
give the subrange and whose `DriverProtection` is a full `UINT64` of
driver-defined bits (§4.5, §4.7).

So the escape would have been an escape for a thing WDDM expresses natively —
precisely the failure mode §1 exists to prevent. **Escape count stays at two.**

The deeper embarrassment, stated plainly because it is the useful part: §3.3
argues at length that `LOW_VA` and `EXEC` are mapping properties rather than
allocation properties, and then version 1 made *exactly that mistake* two
subsections later with timestamps. The distinction was right; I failed to apply
it to myself.

#### The mechanism

```c
enum agxw_va_protection {
    AGXW_VAPROT_SINGLE_PAGE = (1ull << 0),
    AGXW_VAPROT_WRITE_ONLY  = (1ull << 1),
    AGXW_VAPROT_USC         = (1ull << 2),
    AGXW_VAPROT_TIMESTAMP   = (1ull << 3),  /* NEW in v2 */
};
```

- **BIND** = `D3DKMTMapGpuVirtualAddress` on the query-pool allocation with
  `DriverProtection |= AGXW_VAPROT_TIMESTAMP`. The miniport does the ordinary
  device-VM mapping *and* the firmware-VM timestamp bind that
  `AgxkmdIoctlGemBindObject` does today (MEASURED `timestamp_object.c`).
- **UNBIND** = `D3DKMTFreeGpuVirtualAddress`, or
  `UPDATEGPUVIRTUALADDRESS_UNMAP`, over the same range. Matches Asahi, whose
  unbind requires `range == 0, offset == 0, flags == 0, handle == 0` and uses
  only the object handle (`file.rs:856-894`) — i.e. unbind is already
  identified by the binding, not re-specified.
- **The `object_handle` disappears.** `drm_asahi_timestamp.handle` in the
  cmdbuf carries the **`D3DKMT_HANDLE` of the allocation**; the miniport
  resolves allocation → its timestamp binding. This is the same principle §7.3
  already applies to `agxw_sync.handle`, which carries a `D3DKMT_HANDLE` rather
  than a DRM syncobj handle: the AGX-specific fields are our namespace to
  define. `drm_asahi_timestamp.offset` is unchanged and still does its job.

Nothing is added to any struct. No new call. Post-creation by construction,
because a mapping is always post-creation.

#### The one rule this imposes

> **At most one timestamp mapping per allocation at a time.**

`drm_asahi_timestamp` is `{handle, offset}`, so with the allocation as the
handle, two concurrent timestamp mappings of different subranges of one
allocation would be indistinguishable. A second one is **refused**
(`STATUS_INVALID_PARAMETER`), not silently aliased onto the first. One BO per
query pool — which is what `hk_query_pool` does — satisfies this trivially.

If a real case ever needs two, the fallback is a second zero-backed allocation
referencing the target via `DxgkCbGetHandleData` (MEASURED `dispmprt.h:2073`;
`DXGKARGCB_GETHANDLEDATA{hObject, Type = DXGK_HANDLE_ALLOCATION}` returns the
miniport's own private data for that handle, `d3dkmddi.h:1357-1390`). That
mechanism exists and works; it is just more machinery than the one-per-alloc
rule needs today, so it is documented rather than built.

> **If you use that fallback, note the hard constraint on it.**
> `DXGK_HANDLE_TYPE` has exactly two members — MEASURED, `d3dkmddi.h:1357-1361`:
> ```c
> typedef enum _DXGK_HANDLE_TYPE {
>     DXGK_HANDLE_ALLOCATION  = 1,
>     DXGK_HANDLE_RESOURCE    = 2,
> } DXGK_HANDLE_TYPE;
> ```
> **There is no `DXGK_HANDLE_DEVICE`, and passing one bugchecks 0xFC**
> (`ATTEMPTED_EXECUTE_OF_NOEXECUTE_MEMORY`) rather than returning an error —
> reported from the UTM/virtio-gpu miniport's history. The fallback above uses
> `DXGK_HANDLE_ALLOCATION`, which is one of the two legal values. Do not
> generalise it to devices; there is no device-handle resolution callback and
> the shape of the API invites assuming there is.

#### Rejected combinations, and why

Enforced by `agxw_va_protection_validate()` and host-tested:

| Combination | Refused because |
| --- | --- |
| `TIMESTAMP \| SINGLE_PAGE` | `SINGLE_PAGE` repeats one physical page across the range, so every timestamp slot would alias onto the same bytes and silently produce garbage. |
| `TIMESTAMP \| WRITE_ONLY` | The firmware writes timestamps for the CPU to read. A range the CPU can never read back is not a query pool. |
| `TIMESTAMP \| USC` | USC ranges hold shader code; timestamps are data. |
| any `DriverProtection` on an **unmap** | Asahi's unbind requires `flags == 0` (`file.rs:869-876`). Accepting bits here would let a caller believe an unmap was selective when it is not. |

**Your interim identity mapping should be deleted.** It was the right call as a
placeholder — it kept the escape count at two while flagging the defect — but
it is not what the contract says now.

### 3.6 Standard-allocation boundary

- `DxgkDdiGetStandardAllocationDriverData` supports the linear shared-primary,
  shadow, staging, and GDI/cross-adapter shapes required by the render table.
  It preserves width, height, and format in the pinned 32-byte allocation blob.
- `DxgkDdiDescribeAllocation` returns that retained geometry for exactly those
  allocations. Ordinary Honeykrisp/Vulkan allocations remain undescribed;
  the callback never invents texture metadata for a raw BO.
- **`CREATEALLOCATIONFLAGS.ExistingSysMem`: NO.** AGX BOs must be 16 KiB
  physically-chunked (§3.2); arbitrary user pages are not. Returns
  `STATUS_INVALID_PARAMETER`. **This is a real limitation** — it means no
  zero-copy import of application memory. Revisit when the UAT can map 4 KiB
  scatter (it cannot; `UAT_PGBIT = 14`, MEASURED `pgtable.rs:39`).
- **`CreateResource`: accepted.** Every resource remains exactly one allocation
  per callback, including the direct-scanout primary in §3.7. The legacy KMD
  donor/adopter code is not a production multi-allocation exception.
- **Unified display+render primaries.** Both legacy FULL and unified G13–G18
  adapters own desktop primaries (standard shared primaries, direct-scanout
  primaries, and NV12/P010 MPO3 video planes via `AGXW_IDENTITY_FEAT_VIDEO_PLANE`).

### 3.7 One-allocation direct scanout — live contract

The accepted production shape is one genuine Triton `pfnAllocateCb` on the
real runtime `hRTResource`, containing exactly one allocation record:

1. its private flags are exactly `PRIMARY | SHAREABLE | DIRECT_SCANOUT`;
2. `Flags.Primary = 1`, its packed descriptor is the active mode-sized BGRA
   surface, and its allocation size is the exact 64-KiB-rounded tight-linear
   byte count;
3. Triton returns that allocation to DXGI and imports the same handle into
   Honeykrisp through `CreateTexture2DFromD3DKMTAllocation`;
4. KMD UAT leaves and DCP's page vector both name the allocation-owned
   noncached 16-KiB backing records; VidMm's PFNs are residency/accounting and
   CPU-visibility aliases, not a second content authority;
5. teardown releases the borrowed Honeykrisp texture first, then deallocates
   the one outer runtime resource.

`DIRECT_SCANOUT` is deliberately a separate policy bit. It is not an alias for
`SCANOUT_DONOR`, and the validator refuses donor, adopter, writeback, private,
no-CPU-map, or pitch-aligned combinations. Paging transactions may read the
canonical backing into private staging during fallible preparation, but only
the no-fail commit phase may mutate a live backing or publish a new binding.
Submit synchronization and display reference resolution never copy the VidMm
alias back over a direct allocation.

#### Why the earlier alternatives are forbidden

- **Do not expand Honeykrisp's nested one-allocation callback into two.** In
  0.1.622 dxgkrnl delivered both private records to the KMD and adoption
  succeeded, but only slot 0's UMD `hAllocation` was copied back through the
  nested caller. Every fullscreen create logged successful callback status,
  nonzero `halloc0`, and `bad_output=1`. Evidence:
  `build/gputriage/logs-20260820-062056-622-atomic-adopt-dwm-fault/`.
- **Do not combine donor and primary roles on one allocation.** 0.1.623 used
  the illegal overloaded shape `PRIMARY | SHAREABLE | SCANOUT_DONOR`. It did
  not establish a one-allocation architecture: donor policy still implied a
  second adopter identity, and paging rebind could gather stale VidMm bytes
  over the allocation-owned backing. By 0.1.649 it could flip 99/99 times, but
  physical captures and the panel alternated between correct, stale, and black
  compositor layers. `DIRECT_SCANOUT` removes both ambiguities. Evidence:
  `build/gputriage/logs-20260820-064246-623-onehandle-postbugcheck/` and
  `build/gputriage/logs-20260820-162547-live649-primary-physical/`.

0.1.611 is the earlier boundary: dxgkrnl discarded slot 1's UMD private blob,
so the KMD must continue deriving and validating the adopter record from the
donor/resource contract. This does not authorize a nested caller to hide slot
1's user handle.

The disposable `aurora_allocpair_probe` name is historical. Its current hook
issues the same one-allocation direct callback, imports that handle without
rendering or presenting, releases the borrowed texture, and deallocates the
resource. Production does not depend on the probe or on any process-name gate.

#### 0.1.650 live boundary and 0.1.651 evidence rule

0.1.650 did **not** establish that the two-allocation callback works on the
target. DWM faulted with `STATUS_FATAL_MEMORY_EXHAUSTION` after preserving an
`E_OUTOFMEMORY` result in `ddisplayrendertarget.cpp`, despite roughly 10.9 GiB
of free system memory. The fresh Honeykrisp log reached fullscreen routing but
never recorded a borrowed donor import. The disposable probe then blocked
during D3D device creation and never reached its atomic texture request; its
absence of a verdict is not success. A source comment that claimed otherwise
was removed.

Normal log absence is not authoritative on this boot because the system volume
is dirty and Windows reports that a full NTFS repair is required. 0.1.651
therefore records the atomic callback boundary in an independent fixed-size
registry value: ENTRY proves that the KMD received the request, RETRY records
the validated retry shape, and EXIT records the exact status, failure stage,
output handles, resource handle, and allocation sizes. The probe also disables
stdio buffering so its last completed user-mode boundary survives a later
stall.

The resulting 0.1.651 capture is decisive: the KMD returned success with both
allocation records and output mask 3, while the runtime exposed only slot 0's
UMD handle and left the primary handle zero. DWM translated the failed primary
create to `STATUS_FATAL_MEMORY_EXHAUSTION`; system memory was not exhausted.
That runtime ABI cannot represent the donor/adopter result, so 0.1.652 restores
the invariant that one callback, one resource, one UMD handle, one KMD
allocation and one physical backing domain describe the scanout buffer.

The preserved SD-triggered soft-stall snapshot also placed one CPU at
`AgxwResolveGpuReadbackCpuSpanLocked+0x6c`, inside the old 4096-entry retained
page-table-shadow scan. 0.1.651 resolves the same retained memory through the
16 physically contiguous twin slabs and validates the live record and exact
physical range. This changes neither ownership nor lifetime, introduces no
pool or copy, and bounds the lookup to 16 candidates.

---

## 4. GPU VA regime — model (a), WDDM 2.0 GpuMmu

**DECIDED: (a).** You keep `agx_va_alloc()`. You keep explicit bind/unbind.
The kernel does not choose addresses for you.

I want to be straight about *why* (a) rather than (b), because your framing was
right and I want to confirm you were not talked into something:

- (b) — classic patch-location/allocation-list — would require you to delete
  `agx_va_alloc` and rewrite every place Honeykrisp computes a GPU address, and
  it forecloses D3D12 permanently. It is the wrong model for a device whose MMU
  is a real 3-level page table with 63 user address spaces.
- (c) — escaping VM_BIND — would work in a week and would be a lie. It would
  leave dxgkrnl ignorant of the VA space, so `D3DKMTCreateAllocation` memory and
  VM_BIND memory would live in different regimes: exactly the split we are
  removing. **Rejected on the stated principle.**

### 4.1 What the miniport declares

`DXGK_DRIVERCAPS.MemoryManagementCaps` (MEASURED `d3dkmddi.h:2255-2316`):

```
VirtualAddressingSupported = 1
GpuMmuSupported            = 1
IoMmuSupported             = 0
CrossAdapterResource       = 1     /* needed for AppleDisplay composition */
```

`DXGK_GPUMMUCAPS` via `DxgkDdiQueryAdapterInfo(DXGKQAITYPE_GPUMMUCAPS)`
(MEASURED `d3dkmddi.h:2113-2161`):

```
VirtualAddressBitCount        = 39      /* UAT_IAS, MEASURED pgtable.rs:63 */
PageTableLevelCount           = 3       /* UAT_LEVELS, MEASURED pgtable.rs:60 */
PageTableUpdateMode           = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL
ReadOnlyMemorySupported       = 1       /* UAT AP bits */
NoExecuteMemorySupported      = 1       /* UAT UXN/PXN */
ZeroInPteSupported            = 0
ExplicitPageTableInvalidation = 1       /* we own TLBI ASIDE1OS */
CacheCoherentMemorySupported  = 1
LargePageSupported            = 0       /* v0.1 */
```

`DXGK_PAGE_TABLE_LEVEL_DESC` via `DXGKQAITYPE_PAGETABLELEVELDESC`
(MEASURED `d3dkmddi.h:2071-2077`), level 0 = leaf:

| Level | `PageTableIndexBitCount` | `PageTableSizeInBytes` | VA bits covered |
| --- | --- | --- | --- |
| 0 (leaf) | 11 | 16384 | 14…24 |
| 1 | 11 | 16384 | 25…35 |
| 2 (root) | 3 | 64 | 36…38 |

11 + 11 + 3 = 25; 39 − 25 = **14** ⇒ 16 KiB page. Consistent with
`UAT_PGBIT = 14`, `UAT_LVBIT = UAT_PGBIT − PTE_BIT = 11`
(MEASURED `pgtable.rs:39,47-54`).

### 4.2 Total GPU VA space layout

MEASURED from `src/portable/agxkmd_validate.h:48-50`, published verbatim in
`GET_PARAMS` as `vm_start`/`vm_end`/`vm_kernel_min_size`
(`agxkmd_t6020_params.c:18-20`), and cross-checked against Asahi
`mmu.rs:98-124`:

```
0x0000_0000_0000_0000 .. 0x0000_0000_0000_3FFF   RESERVED, never mapped (null guard)
0x0000_0000_0000_4000 .. 0x0000_001F_FFFF_FFFF   USER  (yours)
0x0000_0020_0000_0000 .. 0x0000_0020_0000_3FFF   ** KERNEL CARVE-OUT, one 16 KiB page **
0x0000_0020_0000_4000 .. 0x0000_007F_FFFF_7FFF   USER  (yours)
0x0000_007F_FFFF_8000 .. 0x0000_007F_FFFF_BFFF   IOVA_UNK_PAGE (firmware) — do not use
0x0000_007F_FFFF_C000 .. 0x0000_007F_FFFF_FFFF   top guard — do not use
```

- `vm_start = 0x4000`, `vm_end = 0x7FFF_FF8000` (MEASURED, `agxkmd_validate.h:48-49`).
- `vm_kernel_min_size = 0x2000_0000` (512 MiB) — the minimum kernel hole you
  must leave (MEASURED `agxkmd_validate.h:50`).
- **The single-page carve-out at `0x20_0000_0000` is real and it is inside your
  window.** MEASURED: `AgxkmdUatKernelRangeValid` (`uat.c:667-703`) classifies
  that page as `AgxkmdUatKernelGpuSharedRw` (cited to `agx_initdata.h:1055`).
  **This is the single easiest thing to get wrong in the whole VA plan.**

**How you will actually see this:** the miniport reports
`DXGK_DRIVERCAPS.InternalGpuVirtualAddressRangeStart/End` (MEASURED
`d3dkmddi.h:2453-2454`) covering the carve-out page and the top two pages, so
VidMm will never hand them to you. You do not need to special-case them — but if
you have a hard-coded assumption that `[vm_start, vm_end)` is one unbroken
region, fix it.

The AGX **kernel** VA (`0xFFFF_FFA0_0000_0000 … 0xFFFF_FFAE_1000_0000`, five
protection classes, MEASURED `uat.c:667-745`) lives in TTBR1 and is entirely
invisible to you. It is not part of the WDDM VA space at all.

**J813 (M5, G17G).** The 42-bit layout of Linux e50ba38's M5 backend
(`m5/drm.rs` `user_range`, `file.rs`), published by the G17 GET_PARAMS
(`core/agxw_agx3_params.c`):

```
0x0000_0000_0000_0000 .. 0x0000_0000_0000_3FFF   RESERVED, do not use (see below)
0x0000_0000_0000_4000 .. 0x0000_0010_003F_FFFF   USER (zero/scratch pages at 4 GiB)
0x0000_0010_0040_0000 .. 0x0000_0017_FFFF_FFFF   ** KMD driver range (fixed) **
0x0000_0018_0000_0000 .. 0x0000_03FF_FFFF_7FFF   USER (data from 0x40_0000_0000,
                                                   USC window at 0x100_0000_0000)
0x0000_03FF_FFFF_8000 .. 0x0000_03FF_FFFF_FFFF   do not use
```

- `vm_start = 0x4000`, `vm_end = 2^42 - 0x8000`, `vm_kernel_min_size =
  0x2000_0000`: Linux's values. On Linux the client places its kernel range
  with VM_CREATE; here the KMD's is fixed and `vm_kernel_min_size` does not
  describe it. The contract core names it (`AGXW_J813_DRIVER_START/END`) and
  `agxw_va_layout_from_params()` returns it as the internal range for every
  G17 reply, so the winsys's validators and the KMD agree.
- Binds, read ranges and DMA buffers: the user window minus the driver range.
  Command pointers inside a render command: from `0x10_0000_0000`
  (`DRIVER_BASE`), as Linux's `user_range_contains`. The USC window: 4 GiB
  aligned, from `DRIVER_BASE`, never over the driver range.
- The bind rule is the winsys's (`agxw_va_layout_range_is_user`). The KMD
  refuses read ranges, DMA buffers, command pointers and USC windows itself,
  but not binds. For a bind it relies on the per-process VidMm reservation
  of `[0x10_0200_0000, 0x18_0000_0000)` and on the paging guard, which keeps
  driver-range entries out of the hardware tables. The driver range starts
  4 MiB above `DRIVER_BASE`, inside that 32 MiB leaf, so the head
  `[0x10_0040_0000, 0x10_0200_0000)` has only the guard: a raw bind there is
  dropped, not refused. No paging path refuses `[0, 0x4000)` or the top two
  pages; only the winsys refuses binds there.
- Proof against Linux, and of how each KMD-owned range is refused or
  dropped: `integration/agx-wddm-g17-va`.

### 4.3 The USC window — `ReserveGpuVirtualAddress`

`D3DDDI_RESERVEGPUVIRTUALADDRESS` (MEASURED `d3dukmdt.h`, quoted in full):

```c
typedef struct D3DDDI_RESERVEGPUVIRTUALADDRESS {
    union { D3DKMT_HANDLE hPagingQueue; D3DKMT_HANDLE hAdapter; };
    D3DGPU_VIRTUAL_ADDRESS BaseAddress;      /* in_opt: Base virtual address to map */
    D3DGPU_VIRTUAL_ADDRESS MinimumAddress;   /* in_opt */
    D3DGPU_VIRTUAL_ADDRESS MaximumAddress;   /* in_opt */
    D3DGPU_SIZE_T          Size;
    union { D3DDDIGPUVIRTUALADDRESS_RESERVATION_TYPE ReservationType; UINT Reserved0; };
    union { UINT64 DriverProtection; UINT64 Reserved1; };
    D3DGPU_VIRTUAL_ADDRESS VirtualAddress;   /* out */
    union { UINT64 PagingFenceValue; UINT64 Reserved2; };
} D3DDDI_RESERVEGPUVIRTUALADDRESS;
```

Answering your three sub-questions directly:

1. **Can a low region be reserved for `AGX_VA_USC`?** Yes. Set
   `MinimumAddress`/`MaximumAddress` to bound it and `Size` to your USC heap
   size. Note the AGX constraint is not literally "low 4 GiB": `usc_exec_base`
   is a per-queue 64-bit base (MEASURED `queue_create.usc_exec_base`,
   `kmd_uapi.h:386`) and USC words are 32-bit offsets from it, so what you
   actually need is **a ≤4 GiB window at a base you choose**. Reserve it with
   `Min/MaximumAddress` and pass its base as `usc_exec_base` at context
   creation (§5.2). If you want it in the low 4 GiB anyway, set
   `MinimumAddress = 0x4000, MaximumAddress = 0x1_0000_0000`.
2. **Does `BaseAddress` act as a hint?** MEASURED: the header annotates it
   `in_opt: Base virtual address to map`. **DECIDED contract:** the miniport
   treats a non-zero `BaseAddress` as **mandatory, not advisory** — if VidMm
   offers a different address the reservation fails rather than silently
   relocating. That is what `agx_va_alloc` needs to be safe. **ASSUMED**: that
   VidMm passes `BaseAddress` through rather than overriding it. This is the
   one place where I would like a hardware datum early; see §11.
3. **`ReservationType`**: use `D3DDDIGPUVIRTUALADDRESS_RESERVE_NO_ACCESS`
   (MEASURED `d3dukmdt.h:1590`). `RESERVE_NO_COMMIT` is marked "Reserved for
   system use".

`D3DKMTFreeGpuVirtualAddress` releases a reservation.

### 4.4 Bind and unbind — the VM_BIND analogue

Three calls, and the third is the one that matters to you:

| AGX | D3DKMT |
| --- | --- |
| single `gem_bind_op` with `BIND_READ\|BIND_WRITE` | `D3DKMTMapGpuVirtualAddress` |
| single `gem_bind_op` with `BIND_UNBIND` | `D3DKMTFreeGpuVirtualAddress` |
| **`vm_bind` with `num_binds > 1`** | **`D3DKMTUpdateGpuVirtualAddress`** |

`D3DDDI_UPDATEGPUVIRTUALADDRESS_OPERATION` (MEASURED `d3dukmdt.h:1550-1585`) is
an array of `{MAP, UNMAP, COPY, MAP_PROTECT}` operations submitted in one call —
a structural match for `drm_asahi_vm_bind`'s `num_binds × stride` array
(`kmd_uapi.h:316-322`). Use it for batched binds; it is the efficient path and
it preserves VM_BIND's atomicity expectations.

`MAP_PROTECT` carries both `Protection` and `DriverProtection`; plain `MAP` does
not. **Use `MAP_PROTECT` whenever the bind is not plain read-write.**

### 4.5 Per-range binds, partial and sparse

`D3DDDI_MAPGPUVIRTUALADDRESS` (MEASURED `d3dukmdt.h`, quoted):

```c
D3DKMT_HANDLE          hPagingQueue;
D3DGPU_VIRTUAL_ADDRESS BaseAddress;      /* in_opt */
D3DGPU_VIRTUAL_ADDRESS MinimumAddress;   /* in_opt */
D3DGPU_VIRTUAL_ADDRESS MaximumAddress;   /* in_opt */
D3DKMT_HANDLE          hAllocation;
D3DGPU_SIZE_T          OffsetInPages;    /* in: Offset in 4 KB pages from the start of the allocation */
D3DGPU_SIZE_T          SizeInPages;      /* in: Size in 4 KB pages to map */
D3DDDIGPUVIRTUALADDRESS_PROTECTION_TYPE Protection;
UINT64                 DriverProtection;
...
D3DGPU_VIRTUAL_ADDRESS VirtualAddress;   /* out */
UINT64                 PagingFenceValue; /* out */
```

**Yes: it is per-range within an allocation** — `OffsetInPages` + `SizeInPages`.
So partial binds and sparse binds are directly expressible, and
`DRM_ASAHI_BIND_UNBIND` maps to `FreeGpuVirtualAddress` over the same range.
`drm_asahi_gem_bind_op.{offset, range, addr}` → `{OffsetInPages, SizeInPages,
BaseAddress}` with a units change.

**Units: the header says 4 KB pages. Read §4.6 before you write that code.**

### 4.6 The 16 KiB / 4 KiB problem — the biggest risk in this document

**MEASURED facts, both of them:**

- AGX UAT page size is **16 KiB**: `UAT_PGBIT = 14` (`pgtable.rs:39`),
  `NTASI_AGX_UAT_PAGE_SIZE (1u << 14)` (`agx_uat.h:68`).
- WDDM's GpuMmu PTE is documented at **4 KiB**: `D3DDDI_MAPGPUVIRTUALADDRESS`
  says "4 KB pages"; `DXGK_PTE.PageAddress` says "High 52 bits of 64 bit
  physical address. **Low 12 bits are zero**" (`d3dukmdt.h:315-340`); and
  `DXGK_PTE_PAGE_SIZE` offers only `_4KB` and `_64KB` (`d3dukmdt.h:305-309`).

I cannot resolve this without hardware. So the contract is designed to make it
**invisible to you either way**:

> **Contract rule G1.** All GPU VA reservations, bind base addresses, bind
> offsets and bind sizes MUST be multiples of **16384 bytes** (`OffsetInPages`
> and `SizeInPages` multiples of **4**). The miniport rejects anything else with
> `STATUS_INVALID_PARAMETER`.

Honeykrisp already satisfies this — `agx_va_alloc` aligns to the page size and
`drm_asahi_gem_bind_op` requires page-aligned `offset`/`range`/`addr`
(MEASURED `kmd_uapi.h:302-304`). So rule G1 costs you nothing today, and it
lets the miniport take either escape route:

- **If VidMm honours the derived 16 KiB page** (from the §4.1 level
  descriptors), the leaf PTE is a real UAT PTE and there is nothing to do.
- **If VidMm insists on 4 KiB granularity**, the miniport coalesces each group
  of four consecutive `DXGK_PTE`s into one UAT PTE. This is only sound if the
  four host pages are physically contiguous. Direct VidMm groups must prove
  exactly that through `ntasi_agx_bo_pfns_to_uat_pages()`. Fragmented groups
  use the allocation's already-admitted native-16K AGBP lease; the paging
  callback only binds PFN identity and copies through two bounded adapter
  scratch windows, and performs no physical or mapping-reservation allocation.

**Neither outcome changes a line of your code.** That is the point of rule G1.
It is also why §3.6 refuses `ExistingSysMem`: arbitrary user pages would break
the contiguity that the fallback depends on.

### 4.7 Protection bits

`D3DDDIGPUVIRTUALADDRESS_PROTECTION_TYPE` (MEASURED `d3dukmdt.h:1525-1540`):
`Write:1, Execute:1, Zero:1, NoAccess:1, SystemUseOnly:1`.

| AGX bind flag | WDDM |
| --- | --- |
| `BIND_READ` only | `Protection.Write = 0` |
| `BIND_READ \| BIND_WRITE` | `Protection.Write = 1` |
| `BIND_WRITE` only | `Protection.Write = 1`, `DriverProtection` bit `AGXW_VAPROT_WRITE_ONLY` |
| (Mesa `AGX_BO_EXEC`) | `Protection.Execute = 1` |
| `BIND_SINGLE_PAGE` | `DriverProtection` bit `AGXW_VAPROT_SINGLE_PAGE` — **one op.** Task #11 reports this replaced a wrong implementation that expanded the range and then doubled it with a `COPY`; if you find yourself synthesising a bind out of several operations, the `DriverProtection` bit you want probably exists or should. |
| `GEM_BIND_OBJECT` + `USAGE_TIMESTAMPS` | `DriverProtection` bit `AGXW_VAPROT_TIMESTAMP` (§3.5) |
| `BIND_UNBIND` | `FreeGpuVirtualAddress`, or `UPDATEGPUVIRTUALADDRESS_UNMAP` |

`DriverProtection` is a full `UINT64` of driver-defined bits carried on both
`ReserveGpuVirtualAddress` and `MapGpuVirtualAddress` (and `MAP_PROTECT`), so
AGX-specific bits have a first-class home and need no escape:

```c
enum agxw_va_protection {          /* -> D3DDDI_*::DriverProtection */
    AGXW_VAPROT_SINGLE_PAGE = (1ull << 0),  /* == NTASI_KMD_UAPI_BIND_SINGLE_PAGE */
    AGXW_VAPROT_WRITE_ONLY  = (1ull << 1),  /* BIND_WRITE without BIND_READ */
    AGXW_VAPROT_USC         = (1ull << 2),  /* range is USC-executable; hint for
                                             * the KMD's usc_exec_base validation */
    AGXW_VAPROT_TIMESTAMP   = (1ull << 3),  /* v2: also bind this subrange into the
                                             * firmware VM for timestamp writes.
                                             * Replaces GEM_BIND_OBJECT. §3.5 */
};
```

`agxw_va_protection_validate()` enforces the legal combinations (§3.5) and is
host-tested; call it yourself to pre-validate and get the identical answer.

The miniport turns these into UAT `{os, ap, uxn, pxn, attridx, nG}` exactly as
`AgxkmdUatProtFromBindFlags` does today (MEASURED `uat.c:300-318`).

### 4.8 Paging fences

Every VA operation returns a `PagingFenceValue` on the device's paging queue.
Wait it before the GPU touches the range. This has no AGX analogue (VM_BIND is
synchronous today) — it is a WDDM addition and it is not optional.

**v0.1 simplification:** the miniport's aperture segment never evicts, so paging
fences will normally be already-signalled. Do not rely on that; Stage 5 (§10)
introduces real paging.

---

## 4.9 Handle density — **read before writing any loop over handles**

`D3DKMT_HANDLE` is minted by VidMm, not by either driver. Its values are
**large and sparse** — observed around 2³⁰, with no relationship to allocation
order and no upper bound below `UINT32_MAX`.

> **A `D3DKMT_HANDLE` is an opaque token to be looked up. It is never an array
> index and never a loop bound.**

This is not a caveat, it is a live bug class. Task #11 found two loops that
iterate `0..max_handle` calling `util_sparse_array_get()`, which **allocates per
index** (`agx_device.c:835`, `agx_bo.c:245`). Harmless against DRM's dense
handles; against a single D3DKMT handle each becomes an unbounded OOM walk.
Their fix is the pattern to copy: **keep AGX's dense space in `bo->handle` and
the D3DKMT handle in `bo->uapi_handle`.** Two namespaces, never conflated.

Every place a D3DKMT handle appears in this contract it is a lookup token:
`agxw_sync.handle` (a monitored fence), `agxw_submit_private.result_allocation`,
and `drm_asahi_timestamp.handle` (the allocation, §3.5).

**The `AGXW_MAX_*` ceilings bound how many objects may exist at once. They are
emphatically not a bound on handle values**, and using one as a range check will
reject valid handles. `agxw_handle_is_plausible()` is deliberately a null check
and nothing more; the host tests assert that a handle above every ceiling is
still accepted, so a future "tightening" fails the gate.

---

## 5. Context and queue model

### 5.1 VM = `D3DKMTCreateDevice`

**DECIDED: one `D3DKMTCreateDevice` per AGX VM.**

`DxgkDdiCreateDevice` → `AgxkmdIoctlVmCreate` → one UAT context, one ASID, one
TTBR0 root (MEASURED `uat.c:1119-1188`; `Root[TTBR1]` is deliberately NULL
because G14X inherits context-0's kernel TTBR1, `uat.c:1155-1161`).

Limit: **63 concurrent devices** (`AGXKMD_MAX_VMS`, contexts 1–63; context 0 is
the firmware/kernel context). MEASURED `agxkmd_objtable.h`,
`agx_uat.h` `NTASI_AGX_UAT_NUM_CONTEXTS 64`.

`kernel_start`/`kernel_end` from `drm_asahi_vm_create` are supplied by the
miniport, not by you — see §4.2 and `InternalGpuVirtualAddressRange*`.

### 5.2 Queue = `D3DKMTCreateContextVirtual`

**DECIDED: `D3DKMTCreateContextVirtual`, not `CreateContext`.** `CreateContext`
is the pre-WDDM-2.0 physical-addressing entry point; `CreateContextVirtual`
(MEASURED `d3dkmthk.h` `_D3DKMT_CREATECONTEXTVIRTUAL`) is the GPU-VA one and is
required when `VirtualAddressingSupported = 1`.

```c
typedef struct _D3DKMT_CREATECONTEXTVIRTUAL {
    D3DKMT_HANDLE             hDevice;
    UINT                      NodeOrdinal;
    UINT                      EngineAffinity;
    D3DDDI_CREATECONTEXTFLAGS Flags;
    VOID*                     pPrivateDriverData;
    UINT                      PrivateDriverDataSize;
    D3DKMT_CLIENTHINT         ClientHint;
    D3DKMT_HANDLE             hContext;              /* out */
} D3DKMT_CREATECONTEXTVIRTUAL;
```

`pPrivateDriverData`:

```c
#define AGXW_CONTEXT_PRIVATE_VERSION 1u

typedef struct _AGXW_CONTEXT_PRIVATE {
    uint32_t version;        /* AGXW_CONTEXT_PRIVATE_VERSION */
    uint32_t struct_size;
    uint32_t priority;       /* enum ntasi_kmd_uapi_priority: LOW/MEDIUM/HIGH/REALTIME
                              * (kmd_uapi.h:373-378) */
    uint32_t flags;          /* MBZ */
    uint64_t usc_exec_base;  /* == drm_asahi_queue_create.usc_exec_base
                              * (kmd_uapi.h:386). MUST be 16 KiB aligned and
                              * MUST lie inside a VA reservation this device owns. */
} AGXW_CONTEXT_PRIVATE;      /* 24 bytes */
```

**Yes — `usc_exec_base` is set here, at context creation, exactly as you
guessed.** It is per-queue in AGX and per-context in WDDM, and those are the
same object.

Limit: **256 contexts device-wide** (`AGXKMD_MAX_QUEUES`, MEASURED
`agxkmd_objtable.h`).

`D3DKMTDestroyContext` → `QUEUE_DESTROY`.

### 5.3 Nodes and engines

`DXGK_DRIVERCAPS.GpuEngineTopology.NbAsymetricProcessingNodes = AGXW_NODE_COUNT`
(`5`, MEASURED `core/agxw_contract.h:666`, `km/AppleAgxWddmCaps.c:167`).

- **Node 0 (`AGXW_NODE_3D = 0`)**: 3D and Compute (AGX VDM + CDM + paging
  companion). Ordinary Honeykrisp/D3D render and compute contexts use
  `NodeOrdinal = 0`, `EngineAffinity = 1`.
- **Nodes 1–4**: Video Decode (`1`, Apple AVD), Video Encode (`2`, Apple AVE),
  Copy (`3`), and Video Processing (`4`) telemetry/Task Manager engines, using
  `struct agxw_video_dma_private` (`'AMDV'`) and `AGXW_ESC_VIDEO_COMPLETE` (op 7).

**Why one 3D+Compute node (node 0) and not two.** AGX exposes VDM and CDM as
*sub-queues within one command queue*, sequenced by `vdm_barrier` /
`cdm_barrier` indices inside a single submission (MEASURED
`drm_asahi_cmd_header`, `kmd_uapi.h:430-435`; `BARRIER_NONE = 0xFFFF`,
`:425`). Splitting them into two WDDM nodes would put the OS scheduler in
charge of an ordering the AGX firmware already owns, and would make
cross-sub-queue barriers inexpressible. Keeping 3D+Compute on node 0 preserves
the AGX model exactly.

`DXGK_QUERYSEGMENTOUT4` (`AGXW_SEGMENT_COUNT = 2`, `core/agxw_contract.h:656-658`,
`km/AppleAgxWddmCaps.c:495-630`):
- **Segment 1 (`AGXW_SEGMENT_APERTURE = 1`)**: CPU-visible system-memory
  aperture behind the UAT (`Flags.Aperture = 1`, `Flags.CpuVisible = 1`,
  `Flags.Use64KBPages = 1`). Under Pure Dynamic UMA (unified default), it is
  classified `LocalBudgetGroup = 1` with `DirectFlip = 1` on unified owners.
- **Segment 2 (`AGXW_SEGMENT_LOCAL = 2`)**: on Pure Dynamic UMA adapters with
  `UmaDedicatedVramSize != 0`, a reporting-only local segment (`Aperture = 0`,
  `CpuVisible = 0`, `LocalBudgetGroup = 1`) so DXGI/dxdiag report non-zero
  `DedicatedVideoMemory` while all allocations remain in Segment 1; on legacy
  AGBP or optional unified local-pool configurations, a CPU-visible local
  memory segment backed by the reserved pool partition.

---

## 6. Synchronisation

**DECIDED: monitored fences.** They are the exact WDDM analogue of a DRM
timeline syncobj, and every one of your `util_sync_provider` entry points maps
to a real call.

### 6.1 The mapping

| `util_sync_provider` / DRM | D3DKMT |
| --- | --- |
| `syncobj_create` | `D3DKMTCreateSynchronizationObject2`, `Type = D3DDDI_MONITORED_FENCE` (MEASURED `d3dukmdt.h`, value 5) |
| `syncobj_destroy` | `D3DKMTDestroySynchronizationObject` |
| `syncobj_signal` (binary) | `D3DKMTSignalSynchronizationObjectFromCpu`, value = last+1 |
| `syncobj_reset` | see §6.4 — **the one genuine impedance mismatch** |
| `syncobj_timeline_signal` | `D3DKMTSignalSynchronizationObjectFromCpu` with the point value |
| `syncobj_wait` (binary) | `D3DKMTWaitForSynchronizationObjectFromCpu`, value = 1 |
| `syncobj_timeline_wait` | `D3DKMTWaitForSynchronizationObjectFromCpu` (array form, §6.2) |
| `syncobj_query` | **read `FenceValueCPUVirtualAddress`** — no syscall (§6.3) |
| `syncobj_export` / `import` | `D3DKMTShareObjects` / `D3DKMTOpenSyncObjectFromNtHandle2` (§6.6) |
| in-syncs on submit | `D3DKMTWaitForSynchronizationObjectFromGpu` before `SubmitCommand` |
| out-syncs on submit | `D3DKMTSignalSynchronizationObjectFromGpu` after `SubmitCommand` |

### 6.2 Timeline wait — confirmed, and it is the array form you wanted

MEASURED, `d3dkmthk.h`, quoted in full:

```c
typedef struct _D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU {
    D3DKMT_HANDLE         hDevice;
    UINT                  ObjectCount;
    const D3DKMT_HANDLE*  ObjectHandleArray;   /* monitored fence objects */
    const UINT64*         FenceValueArray;     /* fence values to be waited on */
    HANDLE                hAsyncEvent;         /* NULL => blocking */
    D3DDDI_WAITFORSYNCHRONIZATIONOBJECTFROMCPU_FLAGS Flags;
} D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU;
```

That is `{handle[], value[]}` — precisely `drm_syncobj_timeline_wait`'s
`{handles, points}` (MEASURED `kmd_uapi.h:815-824`). `hAsyncEvent` gives you the
non-blocking form. `Flags.WaitAny` gives you `WAIT_ALL`-off semantics.

`D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU` is the symmetric
`{ObjectHandleArray, FenceValueArray}`. **Confirmed.**

Timeouts: DRM's `timeout_nsec` is absolute (MEASURED `kmd_uapi.h:787-789`).
D3DKMT has no timeout parameter — use `hAsyncEvent` +
`WaitForSingleObject(timeout)` and compute the relative timeout yourself.
Note the existing KMD already uses an absolute QPC clock for this
(MEASURED `sync_wait.c`), so the semantics carry over.

### 6.3 CPU-visible fence storage — **yes, you get it**

This was your critical question. MEASURED, `d3dkmthk.h:1707-1710`:

```c
VOID*                  FenceValueCPUVirtualAddress;  /* out: Read-only mapping of the fence value for the CPU */
D3DGPU_VIRTUAL_ADDRESS FenceValueGPUVirtualAddress;  /* out: Read/write mapping of the fence value for the GPU */
```

`D3DKMT_CREATESYNCHRONIZATIONOBJECT2` returns both in its `MonitoredFence`
union member. So:

- **`syncobj_query` is a `volatile UINT64` load.** No syscall, no wait. This is
  strictly better than the DRM ioctl it replaces.
- The GPU VA lets a command stream signal the fence directly, which is how
  out-syncs will eventually be implemented without a CPU round-trip.

**DECIDED contract:** the miniport allocates monitored-fence storage in a
CPU-visible, GPU-mapped 16 KiB page per device, and both addresses are always
non-NULL. A design that forced a wait where you wanted a peek would be a
regression against the ioctl KMD, and I am not shipping one.

### 6.4 `syncobj_reset` — the one place the models genuinely differ

DRM syncobjs can be **reset** to unsignalled. Monitored fences are
**monotonic** — a `UINT64` that only increases. There is no reset.

**DECIDED:** the miniport does not emulate reset in the kernel. Instead:

- `AGXW_SYNC_PRIVATE.epoch_base` is returned at create time (always 0 in v0.1).
- Your `syncobj_reset` becomes a **userspace-side** operation: destroy and
  recreate, or advance a userspace `base` and express all subsequent points as
  `base + n`. The latter is what Mesa's own Windows/D3D12 sync providers do.

**Status: not a bug today, and a scheduled one.** Task #11 confirmed the fd
export/import slots are hard `-EINVAL` stubs, so nothing is shareable and no
shared syncobj can be reset. The userspace epoch is correct for every path that
exists.

> **But the epoch is exactly what breaks when
> `VK_KHR_external_semaphore_win32` lands, and that is cheap to design around
> now and expensive later.** Recording the shape while it is still free:
>
> An epoch is a *process-local* offset applied to a monotonic fence. The moment
> a fence is shared, the importing process has its own epoch and no way to learn
> the exporter's — so `reset` in process A silently changes what a value means
> in process B. The failure is not a crash; it is a wait that returns early.
> That is the worst class of bug to find late.
>
> **The fix, when we get there, is to stop resetting shared objects at all**:
> a shared timeline is monotonic for everyone, and Vulkan's own external
> semaphore rules already forbid the reset semantics that would need an epoch.
> So the design rule to adopt *now*, before any code depends on the alternative:
>
> **A syncobj that has ever been exported may not be reset. `agxw_sync` objects
> created with `Shared = 1` must use absolute timeline values, never
> epoch-relative ones.**
>
> Adopting that rule today costs nothing, because nothing is shared yet. Adopting
> it after the winsys has epoch arithmetic threaded through its shared paths
> means unpicking it.

I would rather write that paragraph now than debug it in six months.

### 6.5 `syncobj_transfer`

`drm_syncobj_transfer` copies a point from one timeline to another
(MEASURED `kmd_uapi.h:855-862`). WDDM has no single call for this.

**DECIDED:** express it as wait-then-signal —
`WaitForSynchronizationObjectFromCpu(src, src_point)` followed by
`SignalSynchronizationObjectFromCpu(dst, dst_point)`, or the GPU-side pair for a
non-blocking transfer. Semantically equivalent for every use in
`hk_queue.c`. **ASSUMED** — if you have a transfer whose whole point is to be
non-blocking on an unsignalled source, say so and I will reconsider.

### 6.6 `VK_KHR_external_semaphore_win32`

**Yes.** `D3DKMTShareObjects` (MEASURED `d3dkmthk.h:5890`) produces a real NT
handle from an array of D3DKMT objects, including monitored fences, and
`D3DKMTOpenSyncObjectFromNtHandle2` reopens it — **and returns
`FenceValueCPUVirtualAddress` for the opened object too** (MEASURED
`d3dkmthk.h:5337-5338`). That is exactly the D3D12 shared-fence path, so
`VK_KHR_external_semaphore_win32` and `VK_KHR_external_memory_win32` both have a
real implementation route.

The sync object must be created with
`D3DDDI_SYNCHRONIZATIONOBJECT_FLAGS.Shared = 1` and `NtSecuritySharing = 1`.

---

## 7. Submission

### 7.1 The call

```c
typedef struct _D3DKMT_SUBMITCOMMAND {
    D3DGPU_VIRTUAL_ADDRESS    Commands;         /* GPU VA of the DMA buffer */
    UINT                      CommandLength;
    D3DKMT_SUBMITCOMMANDFLAGS Flags;
    ULONGLONG                 PresentHistoryToken;
    UINT                      BroadcastContextCount;
    D3DKMT_HANDLE             BroadcastContext[D3DDDI_MAX_BROADCAST_CONTEXT];
    VOID*                     pPrivateDriverData;
    UINT                      PrivateDriverDataSize;
    UINT                      NumPrimaries;
    D3DKMT_HANDLE             WrittenPrimaries[D3DDDI_MAX_WRITTEN_PRIMARIES];
    UINT                      NumHistoryBuffers;
    D3DKMT_HANDLE*            HistoryBufferArray;
} D3DKMT_SUBMITCOMMAND;
```
(MEASURED `d3dkmthk.h`.)

Note `Commands` is a **`D3DGPU_VIRTUAL_ADDRESS`**. In the WDDM 2.0 virtual
model the UMD writes the DMA buffer itself, into an allocation it has already
mapped, and hands the kernel a GPU VA.

### 7.2 Answering your six sub-questions

1. **DMA buffer layout.** `Commands` points at a `AGXW_DMA_HEADER` followed by
   the AGX cmdbuf. See §7.3.
2. **Is the AGX command blob passed verbatim?** **Yes.** Byte-for-byte the same
   flat `drm_asahi_cmd_header` + payload stream the SUBMIT ioctl takes today
   (MEASURED `kmd_uapi.h:430-435`, `:487-530`). The miniport does not rewrite
   it. `agx-cmdstream-core` consumes it unchanged.
3. **Allocation list / patch locations?** **Neither for user GPU contexts — pure
   GPU VA, no patching.** You put final GPU VAs in the command stream, as on
   Linux, and express residency via `D3DKMTMakeResident`. Note that the miniport
   does register `init.DxgkDdiPatch = AgxwPatch` (`km/AppleAgxWddm.c:6496`,
   `km/AppleAgxWddmCompletion.c:5555`) solely as a no-op / CDD-status pass
   required by the observed dxgkrnl paging/CDD sequence; it never patches user
   command streams.
4. **`pPrivateDriverData` on SubmitCommand?** **Yes** — it is `AGXW_SUBMIT_PRIVATE`
   (§7.3) and it is where the sync arrays go.
5. **`SubmitCommandToHwQueue` / hardware queues?** **Not in v0.1.** Hardware
   queues (`DxgkDdiCreateHwQueue`, WDDM 2.2+) would let userspace ring a
   doorbell directly — attractive, since AGX submission *is* a ring plus a
   doorbell at RTKit endpoint 0x21 (MEASURED `publication.c:8`,
   `_Static_assert(NTASI_AGX_EP_DOORBELL == 0x21u)`). But the current
   submission path is a large kernel transaction with rollback/irreversible
   split (MEASURED `submit.c:577-929`) that cannot be driven from userspace
   today. **Deferred to Stage 5, and it is the right long-term target.**
6. **Per-submit result BO.** Carried in `AGXW_SUBMIT_PRIVATE.result_allocation`.

### 7.3 Structures

```c
#define AGXW_DMA_MAGIC   0x314D4441u  /* 'ADM1' LE */

/* At the head of the buffer pointed to by D3DKMT_SUBMITCOMMAND::Commands. */
typedef struct _AGXW_DMA_HEADER {
    uint32_t magic;         /* AGXW_DMA_MAGIC */
    uint32_t header_size;   /* sizeof(AGXW_DMA_HEADER) == 16 */
    uint32_t cmdbuf_size;   /* bytes of AGX cmdbuf following this header.
                             * <= AGXKMD_MAX_CMDBUF_BYTES (16 MiB, MEASURED
                             * agxkmd_validate.h:46) */
    uint32_t reserved;      /* MBZ */
    /* followed by cmdbuf_size bytes: the verbatim flat stream of
     * drm_asahi_cmd_header + payload, exactly as DRM_IOCTL_ASAHI_SUBMIT
     * takes today. */
} AGXW_DMA_HEADER;

#define AGXW_SUBMIT_PRIVATE_VERSION_V1 1u
#define AGXW_SUBMIT_PRIVATE_VERSION_V2 2u
#define AGXW_SUBMIT_PRIVATE_VERSION_V3 3u
#define AGXW_SUBMIT_PRIVATE_VERSION_V4 4u
#define AGXW_SUBMIT_PRIVATE_VERSION_V5 5u
#define AGXW_SUBMIT_PRIVATE_VERSION_V6 6u
#define AGXW_SUBMIT_PRIVATE_VERSION AGXW_SUBMIT_PRIVATE_VERSION_V5
#define AGXW_SUBMIT_WRITE_SET_COMPLETE         0x00000001u
#define AGXW_SUBMIT_READ_SET_COMPLETE          0x00000002u
#define AGXW_SUBMIT_CLEAN_SET_COMPLETE         0x00000004u
#define AGXW_SUBMIT_HOST_WRITES_RELEASED       0x00000008u /* v5+ */
#define AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE 0x00000010u /* v6 */
#define AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS  0x00000020u /* v6 */
#define AGXW_SUBMIT_SYNC_WC_SHADOWS            0x00000040u /* v6 granular */
#define AGXW_SUBMIT_SYNC_WB_SHADOWS            0x00000080u /* v6 granular */
#define AGXW_SUBMIT_SYNC_EXPLICIT_ONLY         0x00000100u /* v6 granular */
#define AGXW_MAX_READ_RANGES_PER_SUBMIT        256u
#define AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT 64u
#define AGXW_MAX_PRIMARY_WRITE_RANGES          20u

/* D3DKMT_SUBMITCOMMAND::pPrivateDriverData */
typedef struct _AGXW_SUBMIT_PRIVATE {
    uint32_t version;            /* AGXW_SUBMIT_PRIVATE_VERSION */
    uint32_t struct_size;
    uint32_t in_sync_count;      /* see the WARNING below */
    uint32_t out_sync_count;
    /* in_sync_count + out_sync_count entries, in that order, inline. Each is
     * byte-identical to struct ntasi_kmd_uapi_sync (kmd_uapi.h:412-416),
     * except `handle` is a D3DKMT_HANDLE to a monitored fence rather than a
     * DRM syncobj handle:
     *     uint32_t sync_type;      SYNCOBJ=0 | TIMELINE_SYNCOBJ=1
     *     uint32_t handle;         D3DKMT_HANDLE
     *     uint64_t timeline_value;
     * Max total AGXKMD_MAX_SYNCS_PER_SUBMIT == 64 (MEASURED
     * agxkmd_validate.h:47). */
    uint32_t result_allocation;  /* D3DKMT_HANDLE of the per-submit result BO,
                                  * or 0 */
    uint32_t flags;              /* AGXW_SUBMIT_*; MBZ in version 1 */
    /* AGXW_SYNC syncs[in_sync_count + out_sync_count]; */
} AGXW_SUBMIT_PRIVATE;

typedef struct _AGXW_SUBMIT_PRIVATE_V3 {
    AGXW_SUBMIT_PRIVATE base;    /* byte-exact v1/v2 prefix */
    uint32_t read_range_count;
    uint32_t reserved;           /* MBZ */
    /* AGXW_SUBMIT_READ_RANGE read_ranges[read_range_count];
     * AGXW_SYNC syncs[base.in_sync_count + base.out_sync_count]; */
} AGXW_SUBMIT_PRIVATE_V3;

typedef struct _AGXW_SUBMIT_READ_RANGE {
    uint64_t gpu_va;
    uint64_t length;
} AGXW_SUBMIT_READ_RANGE;

typedef struct _AGXW_SUBMIT_FENCE_DEPENDENCY {
    uint64_t current_gpu_va;
    uint64_t monitored_gpu_va;
    uint64_t value;
    uint32_t flags;              /* WAIT or SIGNAL, plus BOTTOM_OF_PIPE */
    uint32_t reserved;           /* MBZ */
} AGXW_SUBMIT_FENCE_DEPENDENCY;

typedef struct _AGXW_SUBMIT_PRIVATE_V4 {
    AGXW_SUBMIT_PRIVATE base;    /* byte-exact v1/v2 prefix */
    uint32_t read_range_count;
    uint32_t fence_dependency_count;
    uint32_t reserved0;          /* MBZ */
    uint32_t reserved1;          /* MBZ */
    /* AGXW_SUBMIT_READ_RANGE read_ranges[read_range_count];
     * AGXW_SUBMIT_FENCE_DEPENDENCY
     *     fence_dependencies[fence_dependency_count];
     * AGXW_SYNC syncs[base.in_sync_count + base.out_sync_count]; */
} AGXW_SUBMIT_PRIVATE_V4;

typedef struct _AGXW_SUBMIT_PRIVATE_V5 {
    AGXW_SUBMIT_PRIVATE base;    /* byte-exact v1/v2 prefix */
    uint32_t read_range_count;
    uint32_t clean_range_count;
    /* AGXW_SUBMIT_READ_RANGE read_ranges[read_range_count];
     * AGXW_SUBMIT_READ_RANGE clean_ranges[clean_range_count];
     * AGXW_SYNC syncs[base.in_sync_count + base.out_sync_count]; */
} AGXW_SUBMIT_PRIVATE_V5;

typedef struct _AGXW_SUBMIT_PRIVATE_V6 {
    AGXW_SUBMIT_PRIVATE base;    /* byte-exact v1/v2 prefix */
    uint32_t read_range_count;
    uint32_t primary_write_range_count;
    /* AGXW_SUBMIT_READ_RANGE read_ranges[read_range_count];
     * AGXW_SUBMIT_READ_RANGE primary_writes[primary_write_range_count]; */
} AGXW_SUBMIT_PRIVATE_V6;
```

Version 5 (`AGXW_SUBMIT_PRIVATE_VERSION_V5`, 32-byte header, Vulkan default)
separates `read_ranges` (every possibly referenced backing page retained until
retirement) from `clean_ranges` (only CPU-dirty bytes needing host-to-device
cache/shadow handoff before this submission), requiring
`AGXW_SUBMIT_CLEAN_SET_COMPLETE` and optional `AGXW_SUBMIT_HOST_WRITES_RELEASED`
after a host barrier.

Version 6 (`AGXW_SUBMIT_PRIVATE_VERSION_V6`, 32-byte header, advertised via
`submit_private_max_version = 6` on unified adapters, G13, and J414s with the
runtime-device bridge) carries the complete `read_ranges` vector followed by a
bounded `primary_write_ranges` vector (up to `AGXW_MAX_PRIMARY_WRITE_RANGES = 20`,
user GPU VAs, no sync/clean/fence tail), with
`AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE` and granular shadow-sweep overflow
flags (`AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS`, `WC_SHADOWS`, `WB_SHADOWS`,
`EXPLICIT_ONLY`). See `core/agxw_contract.h` and `core/agxw_agreement.h`.

Version 2 keeps the 24-byte layout unchanged and turns the former MBZ tail
word into a bounded capability declaration. `AGXW_SUBMIT_WRITE_SET_COMPLETE`
means that every shader and fixed-function GPU output range is enumerated by
the command stream's vertex, fragment, or compute attachment records. The
current KMD accepts a missing declaration at zero cost when all allocation
leaves are directly GPU-backed. If any fallback-shadow leaf is live, it faults
the scheduler packet before firmware publication rather than guessing which
bytes require copyout. Version 1 remains accepted for direct-only operation and
must keep the word zero.

Version 3 adds a bounded, sorted, overlap-free range vector and requires
`AGXW_SUBMIT_READ_SET_COMPLETE`. Each range is a CPU-writable GPU allocation
which the submitted work may read; a conservative whole-allocation superset is
valid. Honeykrisp publishes the late-written DMA staging allocation plus every
live Lock2-mapped or shareable BO, covering command/control streams,
executables, internal pools, descriptors, vertex/index/uniform/texture and
indirect inputs, events, and buffer-device-address storage without inferring
shader behavior. The KMD cleans or gathers each live UAT range before
publication and retains fragmented allocation/generation references until the
submission retires. More than 256 canonical ranges, malformed/overlapping
ranges, an unmapped page, or a missing completeness bit fails before firmware
visibility. v1/v2 remain direct-only compatibility formats when no fragmented
shadow page exists.

Version 4 adds a pointer-free placement-fence vector for the native D3D12 DDI.
WAIT records must precede SIGNAL records. Each record names the runtime's
8-byte-aligned CurrentValue and MonitoredValue GPU virtual addresses and the
requested value. The KMD checks the WAIT prefix under the submit context's VM.
If a value is not ready, it deep-copies the bounded private blob, returns
success from `DxgkDdiSubmitCommandVirtual` without sleeping, and keeps that
packet behind older packets from the same context. The PASSIVE completion
worker publishes it once every wait is ready. It runs once before and once
after draining AGX completion events, with a 2-ms timer only while dependency
or hardware work remains. This lets one queue's GPU fence store release work
on another queue without blocking the runtime's DDI thread.

The fast path stays inside the entering KMD callback when every wait is ready.
No escape or private IOCTL is involved. The UMD still calls the ordinary WDDM
`pfnSubmitCommandCb`; v4 is only that callback's versioned private payload.
The maximum 64 records keeps context private-data sizing and queue allocation
bounded. Malformed addresses, mixed operation bits, nonzero reserved fields,
signals before later waits, or a blob whose exact trailing size does not match
the vectors fail before acceptance.

> **WARNING — `in_sync_count` must be 0 in v0.1.**
> MEASURED: the existing submit path rejects `in_sync_count != 0` with
> `STATUS_NOT_SUPPORTED` (`submit.c:629-630`). Input dependency barriers are
> not wired up in `AppleAgxGpu` *today* and I inherit that gap. Until it is
> closed, express input dependencies with
> `D3DKMTWaitForSynchronizationObjectFromGpu` on the context immediately before
> `SubmitCommand` — which is the more idiomatic WDDM shape anyway and is what I
> recommend you write even after the gap closes.

### 7.4 Completion semantics

`SubmitCommand` returns as soon as the submission is **accepted**, not
completed — matching both DRM and the existing ioctl
(MEASURED `ioctl_queue.c:1077-1094`: "Match DRM submit semantics: return
success now"). Completion arrives as a monitored-fence signal driven by the
AGX Event channel (MEASURED `completion.c:289-415`).

---

## 8. Escapes

Adapter/device queries and narrow sideband completions with no corresponding
WDDM interface (`core/agxw_contract.h:974-1010`, `km/AppleAgxWddmEscape.c`).

```c
#define AGXW_ESCAPE_MAGIC   0x45584741u  /* 'AGXE' LE */
#define AGXW_ESCAPE_VERSION 1u

enum agxw_escape_op {
    AGXW_ESC_GET_PARAMS       = 0, /* == DRM_IOCTL_ASAHI_GET_PARAMS (616 bytes) */
    AGXW_ESC_GET_TIME         = 1, /* == DRM_IOCTL_ASAHI_GET_TIME (16 bytes) */
    AGXW_ESC_GET_POOL         = 2, /* advisory backing-pool budget (32 bytes) */
    /* 3 is reserved for VM_STATUS and remains unsupported. */
    AGXW_ESC_QUERY_ALLOCATION = 4, /* device-scoped allocation info (32 bytes) */
    AGXW_ESC_G13_PRESENT_FB   = 5, /* struct agxw_g13_present_fb (32 bytes) */
    /* 6 was AGXW_ESC_G13_PERF (retired; op 7 stays 7). */
    AGXW_ESC_VIDEO_COMPLETE   = 7, /* struct agxw_video_complete (16 bytes), nodes 1..4 */
    AGXW_ESC_OP_COUNT         = 8
};

/* Header of D3DKMT_ESCAPE::pPrivateDriverData. The payload follows inline;
 * D3DKMT_ESCAPE::PrivateDriverDataSize covers header + payload. */
typedef struct _AGXW_ESCAPE_HEADER {
    uint32_t magic;        /* AGXW_ESCAPE_MAGIC */
    uint32_t version;      /* AGXW_ESCAPE_VERSION */
    uint32_t op;           /* enum agxw_escape_op */
    uint32_t payload_size; /* bytes following this header */
    int32_t  status;       /* out: 0 on success, else a negative errno */
    uint32_t reserved;     /* MBZ */
} AGXW_ESCAPE_HEADER;      /* 24 bytes */
```

**`AGXW_ESC_GET_PARAMS`** — payload is the **616-byte**
`drm_asahi_params_global` (`AGXW_PARAMS_GLOBAL_G17_SIZE`, the 592-byte
`ntasi_kmd_uapi_params_global` prefix plus `usc_generation`,
`gpu_hal_generation`, `memory_limit`, and `client_memory_limit`;
`core/agxw_contract.h:1084-1091`, `core/agxw_agx3_params.h`). **G13, G14, and
all unified G13–G18 adapters announce `params_blob_size = 616` in
`AGXW_ADAPTER_IDENTITY` and require `payload_size == params_blob_size`**
(`km/AppleAgxWddmHardware.c:971`, `core/agxw_agx3_params.c:652`,
`km/AppleAgxWddmEscape.c:243`). Values and Windows-vs-Linux differences for
J813: `integration/agx-wddm-g17-params`.

Note there is no `drm_asahi_get_params` indirection struct — no `pointer`, no
`size`. The escape buffer *is* the destination, so the user-pointer marshalling
disappears. That is a small, deliberate simplification.

**`AGXW_ESC_GET_TIME`** — payload is `struct ntasi_kmd_uapi_get_time`
(`{uint64_t flags; uint64_t gpu_timestamp;}`, 16 bytes, MEASURED
`kmd_uapi.h:579-585`).

Call with `D3DKMT_ESCAPE{ hAdapter, hDevice = 0, Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
pPrivateDriverData, PrivateDriverDataSize }` (MEASURED `d3dkmthk.h`
`_D3DKMT_ESCAPE`). `hDevice` and `hContext` are optional and unused for ops 0–2.

**`AGXW_ESC_GET_POOL`** — `struct agxw_escape_pool`, 32 bytes. Reports
advisory free/total backing-pool pages on legacy AGBP adapters; Pure Dynamic UMA
adapters with no AGBP pool refuse this query. This is not an allocation or
residency guarantee.

**`AGXW_ESC_QUERY_ALLOCATION`** — `struct agxw_allocation_info`, 32 bytes:
version 1, struct_size 32, a 32-bit process-local allocation handle, output
flags, `requested_size` and `allocation_size` (the latter two 64-bit). Output
fields must be zero on input. Issue on the importing/borrowing device with zero
escape flags and no context. The KMD uses `DxgkCbAcquireHandleData` with
`DeviceSpecific=1`, requires the returned OpenAllocation record to match the
caller's device, adapter and exact runtime handle, and copies its immutable
allocation plan while referenced and under the memory lock. A null/stale/foreign
open, destroy-pending allocation, or malformed geometry fails closed. Every
acquired reference is released before return; no addresses are exposed.

This fills a metadata trust gap: a shared resource's user-mode private blob
is a claim by its creator, while the importing process needs authoritative
KMD geometry before sizing its CPU/GPU mappings. It creates no object and
does not change the allocation's rights or residency. Unified G13–G18 adapters
now support shared and primary allocation plans (including direct-scanout and
standard shared primaries). The runtime-device Mesa bridge routes device
escapes through `pfnEscapeCb` (`gpu/honeykrisp-port/bridge/agxw_bridge_escape.c`);
forwarding its sentinel through raw gdi32 is invalid.

**`AGXW_ESC_G13_PRESENT_FB` (op 5)** — `struct agxw_g13_present_fb` (32 bytes),
G13 linear framebuffer present path.

**`AGXW_ESC_VIDEO_COMPLETE` (op 7)** — `struct agxw_video_complete` (16 bytes:
`node_ordinal` in `1..AGXW_NODE_COUNT-1`, `flags = 0`, `tag != 0`), signals
completion of a telemetry bracket opened by `struct agxw_video_dma_private` on
Video Decode/Encode/Copy/Video Processing nodes 1–4.

Additive ops preserve escape header version 1; unknown ops fail closed.
Changing an existing payload or its meaning requires an ABI-version change.
Future escapes require a written justification and exact payload validation.

---

## 9. Versioning

```c
#define AGXW_CONTRACT_VERSION 3u   /* reported in AGXW_ADAPTER_IDENTITY */
```

Rules:
- Structs only grow at the tail. Every struct carries `struct_size`; the KMD
  accepts a short struct (missing tail reads as zero) and a long one (unknown
  tail ignored) — the same extensibility law `asahi_drm.h` uses
  (MEASURED `kmd_uapi.h:24-27`).
- Enum values are append-only.
- Any change to an existing field's meaning bumps `AGXW_CONTRACT_VERSION`.
- The contract structs will live in
  `drivers/AppleAgxWddm/core/agxw_contract.h`, host-testable with
  `_Static_assert` on every offset, mirroring `kmd-uapi-core`'s discipline. It
  is compilable from your tree with no WDK dependency.

---

## 10. Staged delivery — what you can build against, and when

| Stage | Miniport delivers | You can build/test |
| --- | --- | --- |
| **0** (now) | This document + `core/agxw_contract.h` | Everything structural: adapter open, device/context creation, the gdi32 loader, sync-provider skeleton. Compile-time. |
| **1** | `DriverEntry`, `DRIVER_INITIALIZATION_DATA`, adapter start/stop, `QueryAdapterInfo` caps, the two escapes | `EnumAdapters2` → identity blob → `GET_PARAMS`. **First real end-to-end proof.** |
| **2** | `CreateDevice`/`CreateAllocation`/`Lock`, GPU VA reserve/map/free, `BuildPagingBuffer` over `uat.c` | Allocate, bind, CPU-map, unbind. §4 becomes real. |
| **3** | `CreateContextVirtual`, `SubmitCommand`, monitored fences | Submit and wait. Honeykrisp's full winsys. |
| **4** | Primaries, `DxgkDdiPresent`, `AppleDisplay` v2 scanout | Present. |
| **5** | Paging/eviction, hardware queues, `ResetEngine`/TDR | Robustness. |

**Stage 1 is the one that unblocks you from guessing.** It is also where the
§11 assumptions get tested.

---

## 11. Everything in here that could be wrong

Ordered by how much of your code it would invalidate.

1. **VidMm may not accept a 16 KiB page in GpuMmu mode** (§4.6). Impact on you:
   **zero**, by construction — rule G1 makes both outcomes identical from
   userspace. Impact on me: a page-coalescing layer in `BuildPagingBuffer`.
   *Tested at Stage 2.*
2. **`ReserveGpuVirtualAddress` may not honour `BaseAddress` as mandatory**
   (§4.3). Impact on you: **potentially large** — if VidMm relocates
   reservations, `agx_va_alloc` cannot own addresses and we would have to invert
   the VA ownership. This is the assumption I most want to kill early.
   *Tested at Stage 2; I will report the result before you commit to VA-owning
   code paths.*
3. **`DxgkDdiGetVendorAndDevice` may not fire for a non-PCI adapter** (§2.3).
   Impact on you: **zero if you use the identity blob**, which is why §2.4
   exists. Use it.
4. **DWM may refuse a render-only adapter without hybrid flags** (§2.2). Impact
   on you: zero. Impact on the project: Stage 4 gets harder.
5. **`syncobj_reset` on a shared object has no kernel emulation** (§6.4). Impact
   on you: depends entirely on whether Honeykrisp does this. **Please check and
   tell me.**
6. **`agx_bo_map_placed()` / `fixed_va`** (§3.4). Same — **please check and tell
   me** whether it is live on Windows.

Items 5 and 6 are the two things I need *from* you. Everything else I will
resolve myself and report.

---

## 12. The D3D11 UMD (task #9) — ranked answers

Task #9 ranked its questions by how much design they gate, which is the right
way to ask. Answering in that order.

### 12.1 Per-allocation private-data size — **pinned, and treated as a safety property**

You are right that this is memory safety, not convenience: the runtime does not
check the size you return from `pfnCalcPrivateResourceSize` against what the
kernel then reads.

**DECIDED and pinned in `core/agxw_contract.h`:**

| Blob | Constant | Bytes |
| --- | --- | --- |
| Per-**allocation** (`D3DDDI_ALLOCATIONINFO2::pPrivateDriverData`) | `AGXW_ALLOC_PRIVATE_SIZE` | **32** |
| Per-**resource** (`DXGKARG_CREATEALLOCATION::pPrivateDriverData`) | `AGXW_RESOURCE_PRIVATE_SIZE` | **16** |
| Per-**context** (`D3DKMT_CREATECONTEXTVIRTUAL`) | `sizeof(struct agxw_context_private)` | 24 |
| Per-**submit** (`D3DKMT_SUBMITCOMMAND`) | `sizeof(struct agxw_submit_private)` + syncs | 24 + 16·n |

Both sides **assert** rather than compute:

```c
#define AGXW_ALLOC_PRIVATE_SIZE 32u
_Static_assert(sizeof(struct agxw_alloc_private) == AGXW_ALLOC_PRIVATE_SIZE, ...);
```

So `pfnCalcPrivateResourceSize` returns `AGXW_RESOURCE_PRIVATE_SIZE` and
`pfnCalcPrivateOpenResourceSize` likewise; a contract or WDK change that moves
either number is a **build failure on both sides**, not a pool corruption at
runtime. The kernel additionally re-validates every blob at the DDI boundary
(`agxw_alloc_private_validate`, `agxw_resource_private_validate`) — the pinned
size is the contract, the validator is the defence.

**Resource-level data is optional.** `blob_size == 0` is legal and means "no
resource-level data"; that is the Honeykrisp case, since Vulkan has no
resource/allocation split at this layer. A D3D UMD that wants sub-resource
tracking uses the 16-byte struct. v0.1 supports **one allocation per resource**
(`AGXW_MAX_ALLOCATIONS_PER_RESOURCE`).

### 12.2 When a GPU VA becomes valid — **record time. There is no patch time.**

This is the answer that lets you commit to a command-buffer design:

> **A GPU virtual address is valid from the moment
> `D3DKMTMapGpuVirtualAddress` (or `CreateAllocation` with immediate mapping)
> returns, and it does not change for the lifetime of the mapping.**

Concretely:

- `D3DDDI_ALLOCATIONINFO2` has a `GpuVirtualAddress` **out** field (MEASURED
  `d3dukmdt.h`) — you get the address back from allocation creation.
- `DxgkDdiPatch` is registered (`AgxwPatch`, `km/AppleAgxWddm.c:6496`) strictly
  as a no-op / CDD-status pass required by dxgkrnl's paging/CDD sequence; user
  contexts use final GPU VAs with zero patching.
- There are **no allocation lists and no patch-location lists** on submit
  (§7.2.3).
- Nothing relocates an allocation's GPU VA behind your back. VidMm may page the
  *backing* in and out (Stage 5), but the VA is stable; that is the entire
  point of the GPU-VA model.

**So: record final GPU VAs directly into the command stream.** Build your
command buffer once, at record time, exactly as Honeykrisp does on Linux. No
deferred patching pass, no fix-up table, no second walk of the stream.

The one ordering rule: wait the `PagingFenceValue` returned by the mapping
operation before the GPU dereferences the address (§4.8).

### 12.3 Is any segment CPU-visible? — **Yes. Return a direct pointer.**

`DXGK_QUERYSEGMENTOUT4` reports up to `AGXW_SEGMENT_COUNT` (`2`) segments
(§5.3): Segment 1 (`AGXW_SEGMENT_APERTURE`) is always `CpuVisible = 1`,
`Aperture = 1`, `Use64KBPages = 1`, and Segment 2 (`AGXW_SEGMENT_LOCAL`) is
either a reporting-only Pure Dynamic UMA segment (all allocations reside in
Segment 1) or a CPU-visible local pool partition on legacy AGBP / local-pool
configurations.

Every allocation is unified memory behind the UAT, and the same physical pages
are reachable from both the CPU and the GPU.

**Therefore `pfnResourceMap` returns a direct pointer.** `D3DKMTLock2` maps the
allocation's MDL into the calling process; there is no staging copy, no
intermediate buffer, no upload path to write. Cacheability is chosen once at
allocation time via `AGXW_ALLOC_WRITEBACK` (set → `MmCached`; clear →
`MmWriteCombined`), so honour `D3D10_DDI_MAP_WRITE_DISCARD`/`NO_OVERWRITE`
semantics by allocation choice, not by staging.

The one exception is `AGXW_ALLOC_NO_CPU_MAP`, which exists so a UMD can
*declare* a GPU-only allocation and get a hard failure instead of an accidental
mapping. Do not set it on anything you intend to map.

### 12.4 Escape ABI and versioning — §8 and §9

Agreed up front, not bolted on. Eight op slots (`AGXW_ESC_OP_COUNT = 8`, §8),
a 24-byte header with `magic`, `version`, `op`, `payload_size`, `status`, and
exact payload sizes pinned (`AGXW_PARAMS_GLOBAL_G17_SIZE = 616`,
`AGXW_GET_TIME_SIZE = 16`, etc.).

### 12.5 Context/engine model — §5

`AGXW_NODE_COUNT = 5` (node 0 = 3D+compute; nodes 1–4 = Video Decode, Video
Encode, Copy, Video Processing telemetry engines), `CreateContextVirtual`, one
context per AGX queue, `usc_exec_base` in context private data. 256 contexts,
63 devices.

### 12.6 Fence semantics — §6

Monitored fences, timeline-shaped, with `FenceValueCPUVirtualAddress` so a
value can be read without waiting.

### 12.7 **Do both consumers bottom out in the same allocator?** — Yes, and here is the mechanism

This is the question the whole programme exists to answer, so I want to be
precise rather than reassuring.

**Both paths converge on the same miniport entry point:**

```
D3D11 UMD:    pfnAllocateCb ─┐
                             ├─► D3D runtime ─► dxgkrnl (VidMm)
Honeykrisp:   D3DKMTCreateAllocation2 ─┘              │
                                                      ▼
                                      AppleAgxWddm::DxgkDdiCreateAllocation
                                                      │
                                                      ▼
                              AppleAgxGpu cores (MDL backing, UAT, heaps)
```

There is exactly one `DxgkDdiCreateAllocation`, it takes exactly one
`AGXW_ALLOC_PRIVATE` layout, and it calls exactly one backing allocator. The
unification is not a convention the two consumers agree to observe — it is
structural, because dxgkrnl only offers one door.

Four consequences, stated as commitments:

1. **One handle namespace.** `D3DKMT_HANDLE` is minted by VidMm, not by either
   driver. A handle from `pfnAllocateCb` and a handle from
   `D3DKMTCreateAllocation2` are the same kind of thing in the same table, and
   either side can be handed the other's.
2. **One GPU VA space per device.** Both consumers reserve and map out of the
   same per-`D3DKMTCreateDevice` address space (§4.2). A Vulkan-allocated
   buffer and a D3D-allocated texture in the same device have addresses drawn
   from the same allocator and cannot collide.
3. **One sharing mechanism.** `D3DKMTShareObjects` produces an NT handle from
   allocations *and* monitored fences (§6.6). That is simultaneously
   `VK_KHR_external_memory_win32`, `VK_KHR_external_semaphore_win32`, and
   D3D11 `IDXGIResource1::CreateSharedHandle`. Cross-API interop is the same
   call.
4. **One residency and eviction regime.** `D3DKMTMakeResident` /
   `D3DKMTEvict` operate on both consumers' allocations identically.

**And the corollary that matters most:** once task #11 lands,
`\\.\AGXKMD` is no longer on any allocation path. It becomes a legacy
transition surface (see §12.9) and then goes away. If it were still allocating
after the migration, we would have failed — so treat "does anything still call
`GEM_CREATE`?" as the acceptance test for the whole programme.

**Where this could still go wrong**, honestly: if `ReserveGpuVirtualAddress`
turns out not to honour `BaseAddress` (§11 item 2), Honeykrisp cannot own VA
and we would have to move VA allocation into the miniport for *both* consumers.
That would still be one allocator — the unification survives — but it would be
a significant rewrite on task #11's side. It is the reason that assumption is
ranked first for early testing.

### 12.8 UMD registration — DX10, DX11, and DX12 slots (no WoW64)

MEASURED (SDK 26100.6584 `shared/d3dkmthk.h`): `KMTUMDVERSION { KMTUMDVERSION_DX9
= 0, DX10, DX11, DX12 }` at `:1830-1839`; `D3DKMT_UMDFILENAMEINFO` at
`:1841-1845`; `KMTQAITYPE_UMDRIVERNAME` at `:2364`. Step 1 selects the *file*
by **runtime** version (an index); step 2 negotiates the *DDI* in user mode
after load via `pfnGetSupportedVersions`. The steps are independent.

**CURRENT SHIPPING REGISTRATION (`AppleAgxWddm.inx`, `AGXW_UMD_REGISTERED_INDEX_MASK`):**

```ini
; Unified adapters (slot 0 = no DX9 UMD, slots 1-2 = native Mesa D3D11, slot 3 = ARM64X D3D12):
HKR,, InstalledDisplayDrivers, %REG_MULTI_SZ%, AgxwNoUmd,AuroraD3D11,AuroraD3D11,AuroraD3D12
HKR,, UserModeDriverName,      %REG_MULTI_SZ%, AgxwNoUmd.dll,"%13%\AuroraD3D11.dll","%13%\AuroraD3D11.dll","%13%\AuroraD3D12.dll"
```

*(Legacy `NTAS0024` / `NTAS6xxx` sections also populate `AuroraD3D11.dll` in
slots 0–2 and `AuroraD3D12.dll` in slot 3.)*

- **Slot 3 (DX12):** ships ARM64X `AuroraD3D12.dll` backed by
  `AuroraD3D12_arm64.dll` (native ARM64) and `AuroraD3D12_ec.dll` (ARM64EC for
  x64 emulation).
- **No `UserModeDriverNameWow`:** no 32-bit x86 WoW64 UMD DLL is built or
  registered in `AppleAgxWddm.inx`. If a 32-bit x86 PE32 UMD is ever added,
  `UserModeDriverNameWow` must name that distinct PE32 binary — never an ARM64
  or ARM64X PE32+ image.

This index mask (`DX10 | DX11 | DX12`) is pinned in `core/agxw_contract.h` as
`AGXW_UMD_REGISTERED_INDEX_MASK` and host-tested, so the INF and the contract
cannot drift apart silently.

### 12.9 Where the two consumers disagree — the findings

The orchestrator asked for conflicts to be surfaced. There are two, and both
are mild:

1. **Resource-level private data.** Task #9 needs it (D3D has a resource /
   sub-resource model); task #11 does not (Vulkan does not, at this layer).
   **Resolved without compromise:** the blob is optional, `blob_size == 0` is
   legal, and the validator accepts it. Neither consumer pays for the other's
   model.
2. **What "the allocator" means for a primary.** The shared allocation path
   now retains and describes standard linear geometry without changing the BO
   allocator or the pinned private-data size. Honeykrisp continues to pass a
   zero descriptor for ordinary Vulkan allocations; no second allocator was
   introduced.

There is **no conflict on any of the load-bearing decisions** — VA regime,
sync, submission, escapes, private-data sizes. Both consumers asked for GPU-VA
addressing with userspace-owned addresses and got the same answer.

---

## 12.10 External memory and sharing — task #9's falsifier, answered

> **Short answer: yes, and the model fits better than expected — but the
> question contains a premise that needs correcting, and correcting it removes
> the hardest-looking requirement.**

### 12.10.1 The premise: `OPAQUE_WIN32_KMT` does not have owning lifetime semantics

The question asks whether an AGX allocation can carry a D3DKMT global handle
"with `OPAQUE_WIN32_KMT` lifetime semantics", and whether the allocation
survives the creating device's teardown while another process holds the handle.

**`OPAQUE_WIN32_KMT` is defined to be non-owning.** Vulkan's own specification
for `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT` says handles of that
type *do not own a reference to the underlying resource* and become invalid when
the things that do own a reference are destroyed. A KMT global handle is a
process-independent **identifier**, not a reference — there is nothing to close
and nothing to refcount.

So "does the allocation survive the creating device's teardown" is answered
**no, and it must not** — that is the contract, not a limitation of ours. The
importer is responsible for not outliving the exporter. Anything relying on the
opposite is relying on behaviour `OPAQUE_WIN32_KMT` does not have on any
driver.

**If owning semantics are wanted, that is `OPAQUE_WIN32`** — the NT-handle path,
`CreateShared` + `NtSecuritySharing = 1` + `D3DKMTShareObjects`, which §6.6
already commits to for external semaphores and which works identically for
memory. It is refcounted, securable, and survives the exporter.

**Recommendation to task #9: implement both, and prefer `OPAQUE_WIN32`.** The
KMT path is a handful of lines once the NT path exists, and the NT path is what
you actually want for a resource shared across a process boundary. Neither
changes anything below.

### 12.10.2 Does `DxgkDdiCreateAllocation` support shared allocations? — yes, and mostly not by me

MEASURED, `d3dkmthk.h:1612`:

```c
D3DKMT_HANDLE  hGlobalShare;   // out: Shared handle if CreateShared and not NtSecuritySharing
```

So `CreateShared = 1, NtSecuritySharing = 0` yields the KMT global handle —
that *is* `OPAQUE_WIN32_KMT` — and `NtSecuritySharing = 1` selects the NT-handle
path. The relevant `D3DKMT_CREATEALLOCATIONFLAGS` are all standard:
`CreateResource`, `CreateShared`, `NtSecuritySharing`, `RestrictSharedAccess`,
`CrossAdapter` (`d3dkmthk.h`).

**The reassuring part: the miniport is barely involved.** MEASURED, the
miniport's own `DXGK_CREATEALLOCATIONFLAGS` has exactly one meaningful bit:

```c
typedef struct _DXGK_CREATEALLOCATIONFLAGS {
    UINT  Resource : 1;
    UINT  Reserved : 31;
} DXGK_CREATEALLOCATIONFLAGS;
```

There is no "shared" bit, because **sharing is dxgkrnl's business, not ours.**
dxgkrnl owns the global-handle namespace, the cross-process refcounting, and the
security. The miniport learns a second device exists only when
`DxgkDdiOpenAllocation` is called (MEASURED `d3dkmddi.h`):

```c
typedef struct _DXGK_OPENALLOCATIONINFO {
    D3DKMT_HANDLE hAllocation;                  // in: dxg assigned per Device handle
    VOID*         pPrivateDriverData;
    UINT          PrivateDriverDataSize;
    HANDLE        hDeviceSpecificAllocation;    // out: driver set it
} DXGK_OPENALLOCATIONINFO;
```

with `DXGK_OPENALLOCATIONFLAGS.Create` distinguishing create from open, and
`.ReadOnly` for read-only opens.

**One constraint that does land on task #9:** the KMT global handle is a
**resource** handle (`D3DKMT_OPENRESOURCE.hGlobalShare`, `d3dkmthk.h:1768`), so
`CreateShared` requires `CreateResource`. Shared allocations must therefore be
created inside a resource. §3.6's `AGXW_MAX_ALLOCATIONS_PER_RESOURCE = 1` is
compatible with that — one allocation per shared resource — but a resource is no
longer optional for anything shared.

### 12.10.3 Mapping into a second VM — **this is where AGX and WDDM agree unusually well**

The worry was that AGX VAs are per-VM and Honeykrisp allocates its own VA, so a
shared allocation might not be mappable into a second VM. In fact this is the
part of the design that needs no work at all, because **WDDM 2.0 already
separates the two objects the same way AGX does**:

| | AGX | WDDM 2.0 GpuMmu |
| --- | --- | --- |
| The memory | a BO — a set of physical pages | an allocation |
| The address | a bind into one VM's UAT context | a `MapGpuVirtualAddress` into one device's VA space |

Under WDDM 1.x these were fused and this question would have been hard. Under
GpuMmu an allocation has **no GPU VA at all** until a device maps it — which is
exactly the AGX model. So:

- Process A creates the allocation, maps it at **its own** VA, shares the handle.
- Process B opens it (`DxgkDdiOpenAllocation` → per-device handle), then calls
  `MapGpuVirtualAddress` and gets a **completely independent VA** in its own VM.
- The miniport writes PTEs into B's UAT context pointing at the same physical
  pages. This is exactly what `agx_uat.c` already does; nothing new is needed.

**Honeykrisp keeps allocating its own VA independently in each process, and the
two VAs need not and generally will not match.** That is required, not merely
tolerated — the two processes' VA spaces are unrelated. Any code that assumes a
shared buffer has the same GPU address in both processes is wrong, and it is
wrong on Linux too.

**This is another argument for the WDDM 2.0 choice** (`README.md §3.0`): under
WDDM 1.3 the aperture model would have made cross-VM sharing genuinely awkward.

### 12.10.4 What sharing implies for the UAT — three requirements, one of them subtle

1. **Duplicate PTEs, not shared page tables.** Each VM gets its own PTEs pointing
   at the same physical pages. UAT contexts never share page-table memory.
   `nG = 1` is already set on every mapping (§4.7), so TLB entries stay
   per-ASID and there is no cross-context aliasing.
2. **The physical backing outlives every mapping.** dxgkrnl refcounts the
   allocation and calls `DxgkDdiDestroyAllocation` only when the last reference
   drops; the miniport must not free the MDL before then, and must tolerate
   `CloseAllocation` from one device while others still hold it.
3. **Cacheability must be identical across every mapping — this is the subtle
   one.** ARM architecturally forbids mismatched memory attributes for the same
   physical address; mapping a page Normal-cached in one VM and Device-nGnRnE in
   another is a coherency violation whose symptom is silently stale data, not a
   fault. Since `AGXW_ALLOC_WRITEBACK` is fixed at allocation time and every
   mapping derives `attridx` from it (§12.10.5), this holds by construction —
   but it is now **checked** rather than assumed, because "by construction" is
   how this class of bug survives review.

`AGXW_ALLOC_VM_PRIVATE` (== `DRM_ASAHI_GEM_VM_PRIVATE`) restricts a BO to its
creating VM and is therefore **incompatible with sharing**. The contract already
made `AGXW_ALLOC_VM_PRIVATE` and `AGXW_ALLOC_SHAREABLE` mutually exclusive and
host-tests the rejection (§3.2), so this was right by accident of the original
design rather than by foresight — but it is right.

### 12.10.5 New rule and validator

```c
/* Every mapping of one allocation must agree on cacheability. */
int agxw_shared_mapping_compatible(uint32_t alloc_flags,
                                   int mapping_cache_coherent);
```

Enforced at `MapGpuVirtualAddress` for every device, not only the second one, so
the first mismatching mapping fails rather than the one that happens to be
second. Host-tested.

### 12.10.6 Verdict on the falsifier

**Task #9's plan is not falsified.** The mechanism exists, it is standard, and
the part they expected to be hardest — per-VM address spaces — is the part WDDM
2.0 already models the same way AGX does.

What I would still like validated on the AGX side, because it is task #11's
expertise and not mine: whether Honeykrisp's `agx_bo` bookkeeping tolerates the
same BO being bound in two VMs with different VAs, and whether anything in its
handle model assumes one-VA-per-BO. I do not believe it does — Linux shares BOs
across VMs routinely — but I would rather that be confirmed than assumed.
**Please re-engage task #11's agent for that specific check.**

### 12.10.7 Lazy context creation — noted, and it costs me nothing

Task #9's finding that creating the kernel context during the runtime's device
probe makes the runtime reject the adapter is a UMD-side behaviour, but it
implies a KMD-side rule worth stating:

> **The miniport makes no assumption about when `DxgkDdiCreateContext` is called
> relative to allocation, mapping, or anything else.** A device may create
> allocations and GPU VA reservations before it has any context, and may create
> a context arbitrarily late.

Nothing in this contract depends on that ordering — allocations are device-
scoped and contexts are queues (§5) — so lazy creation is already legal. Stating
it explicitly so nothing later grows a dependency on the eager order.

---

## 13. Historical open items (now resolved on HEAD)

- **Internal panel scanout:** resolved by PR #310 / PR #311. Standalone
  `AppleDisplay.sys` was retired and its display/DCP libraries moved to
  `common/display/` and `common/dcp/`, linked directly into `AppleAgxWddm.sys`
  so one WDDM adapter owns both AGX rendering and DCP scanout (no cross-adapter
  split).
- **Coexistence with `AppleAgxGpu`:** resolved by PR #305. `AppleAgxGpu`
  (`ACPI\NTAS0023` / `\\.\AGXKMD`) has been retired; retained portable cores
  live under `drivers/AppleAgxWddm/legacy-cores/` and `AppleAgxWddm.sys` is the
  sole production AGX driver.
