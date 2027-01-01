/* SPDX-License-Identifier: MIT */
#ifndef AGXW_CONTRACT_H
#define AGXW_CONTRACT_H

/*
 * AppleAgxWddm kernel<->userspace contract ABI.
 *
 * This header is the machine-readable form of drivers/AppleAgxWddm/CONTRACT.md.
 * Read that document first; this file only pins the bytes.
 *
 * SCOPE: every structure that crosses the D3DKMT boundary between the
 * Honeykrisp/D3D user-mode side and the AppleAgxWddm miniport, i.e. the
 * contents of
 *
 *   - D3DKMTQueryAdapterInfo(KMTQAITYPE_UMDRIVERPRIVATE)  -> AGXW_ADAPTER_IDENTITY
 *   - D3DDDI_ALLOCATIONINFO2::pPrivateDriverData          -> AGXW_ALLOC_PRIVATE
 *   - D3DKMT_CREATECONTEXTVIRTUAL::pPrivateDriverData     -> AGXW_CONTEXT_PRIVATE
 *   - D3DKMT_SUBMITCOMMAND::Commands (buffer head)        -> AGXW_DMA_HEADER
 *   - D3DKMT_SUBMITCOMMAND::pPrivateDriverData            -> AGXW_SUBMIT_PRIVATE
 *   - D3DKMT_ESCAPE::pPrivateDriverData                   -> AGXW_ESCAPE_HEADER
 *   - D3DDDI_*GPUVIRTUALADDRESS::DriverProtection         -> enum agxw_va_protection
 *
 * NOT IN SCOPE: anything already defined by the Microsoft D3DKMT headers, and
 * the AGX firmware ABI. The flat command stream carried after AGXW_DMA_HEADER
 * is `struct ntasi_kmd_uapi_cmd_header` + payload, unchanged, from
 * drivers/AppleAgxGpu/cores/kmd-uapi-core/kmd_uapi.h -- this header
 * deliberately does not restate it, so there is exactly one definition.
 *
 * DEPENDENCIES: <stddef.h> and <stdint.h> only. No WDK, no windows.h, no
 * D3DKMT headers. It compiles in kernel mode, in the UMD, in Mesa, and on a
 * host test runner, which is the point.
 *
 * PROVENANCE of the values mirrored from the AGX/DRM side (all MEASURED in
 * kmd_uapi.h, itself a byte-exact mirror of Mesa's asahi_drm.h @ 47c7d2f27d3):
 *   agxw_alloc_flags bits 0-1  <- enum ntasi_kmd_uapi_gem_flags,     kmd_uapi.h:258-261
 *   agxw_va_protection bit 0   <- NTASI_KMD_UAPI_BIND_SINGLE_PAGE,   kmd_uapi.h:294
 *   AGXW_CONTEXT_PRIVATE       <- struct ntasi_kmd_uapi_queue_create, kmd_uapi.h:381-387
 *   AGXW_SYNC                  <- struct ntasi_kmd_uapi_sync,        kmd_uapi.h:412-416
 *   AGXW_PARAMS_GLOBAL_SIZE    <- sizeof(params_global) == 592,      kmd_uapi.h:215
 *   AGXW_GET_TIME_SIZE         <- sizeof(get_time) == 16,            kmd_uapi.h:585
 *   VA layout constants        <- agxkmd_validate.h:48-50, uat.c:667-703
 *
 * EXTENSIBILITY LAW (same as asahi_drm.h:24-27): structures grow only at the
 * tail; every struct carries struct_size; a short struct reads as zero in the
 * missing tail and a long struct has its unknown tail ignored. Enum values are
 * append-only. Any change to an existing field's MEANING bumps
 * AGXW_CONTRACT_VERSION.
 *
 * All structures are plain C structs with hand-inserted explicit padding, so a
 * conforming compiler reproduces the layout without a packing pragma. Every
 * size and offset below is _Static_assert-ed, and asserted again at runtime in
 * tests/AgxwContractTests.c.
 */

/*
 * Compile-time bisect switch (build with /DAGXW_ENABLE_SCANOUT_ADOPTION=0 to
 * turn off).  When 0, every INSTRUCTION of the v51 scanout-donor adoption
 * feature -- the donor-latch helpers, the create/destroy/display-reference
 * branches, the contract validator clauses, the plan-bit mapping and the
 * adoption diagnostics -- compiles OUT of the KMD image for the
 * load-regression bisect.  Data stays: the v51 diagnostics/contract structs,
 * the AGXW_ALLOC_* flag values and the AGXW_ADAPTER tail fields are
 * unchanged in both configurations (they are heap/ABI data, contribute no
 * image bytes a loader could object to, and keeping them pins every
 * crash-forensics offset and the v51 UMD ABI across all bisect
 * combinations).  With the switch off, adopt/donor flags are accepted and
 * IGNORED: creates succeed unlinked, which is the pre-v51 behaviour.
 */
#ifndef AGXW_ENABLE_SCANOUT_ADOPTION
#define AGXW_ENABLE_SCANOUT_ADOPTION 1
#endif

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Contract version
 * ------------------------------------------------------------------------- */

/*
 * Version 3 (2026-08-20) assigns adapter_identity's former reserved tail to
 * submit_private_max_version.  Consumers can now fail adapter discovery when
 * the installed KMD cannot decode the submit-private record they require,
 * instead of discovering the mismatch on the first command submission.
 * The identity remains 48 bytes; changing the field's meaning requires this
 * contract-version bump.
 *
 * Version 2 (2026-08-05). Changed from 1 after task #11's D3DKMT port proved
 * version 1's GEM_BIND_OBJECT mapping unimplementable:
 *
 *   - AGXW_ALLOC_TIMESTAMP (alloc flag bit 3) is REMOVED and its bit is
 *     permanently retired. Timestamp binding is a MAPPING property, not an
 *     allocation property -- exactly the distinction CONTRACT.md SS3.3 draws for
 *     LOW_VA and EXEC, which version 1 then failed to apply to itself.
 *   - AGXW_VAPROT_TIMESTAMP (VA protection bit 3) replaces it. See
 *     CONTRACT.md SS3.5.
 *
 * This is a meaning change to an existing field, so it bumps the version rather
 * than appending. A version 1 consumer setting the old bit 3 now fails
 * validation loudly instead of silently getting different behaviour.
 */
#define AGXW_CONTRACT_VERSION 3u

/* -------------------------------------------------------------------------
 * Adapter identity -- D3DKMTQueryAdapterInfo(KMTQAITYPE_UMDRIVERPRIVATE).
 *
 * This is the ONLY supported way to recognise an AppleAgxWddm adapter.
 * VendorId/DeviceId are not reliable on this platform: the adapter is
 * ACPI-enumerated (ACPI\NTAS0023), there is no PCI config space, and whether
 * dxgkrnl calls DxgkDdiGetVendorAndDevice for a non-PCI adapter is unproven.
 * See CONTRACT.md SS2.3.
 * ------------------------------------------------------------------------- */

#define AGXW_ADAPTER_IDENTITY_MAGIC   0x57584741u /* 'AGXW', little-endian */
#define AGXW_ADAPTER_IDENTITY_VERSION 1u

/* High-bit KMD capability & UMD admission policy flags mirrored in
 * agxw_adapter_identity.features so UMD/Mesa can negotiate EL1 direct-WB cache
 * cleaning (including overflow sweeps and hardware IO-coherency) and sandboxed
 * AppContainer/UWP/WinUI3 processes (which cannot open HKLM service or
 * display-class keys) read KMD policy over QueryAdapterInfo. */
/* A swap chain's NV12 and P010 buffers may be direct-scanout primaries: the
 * display can show them itself (core/agxw_video_plane.h). */
#define AGXW_IDENTITY_FEAT_VIDEO_PLANE          (UINT64_C(1) << 54)
#define AGXW_IDENTITY_FEAT_DIRECT_WB_COHERENT   (UINT64_C(1) << 55)
#define AGXW_IDENTITY_FEAT_KMD_WB_OVERFLOW_CLEAN (UINT64_C(1) << 56)
#define AGXW_IDENTITY_FEAT_GRANULAR_SHADOW_SYNC (UINT64_C(1) << 57)
#define AGXW_IDENTITY_FEAT_DIRECT_WB_CLEAN (UINT64_C(1) << 58)
#define AGXW_IDENTITY_FEAT_D3D11_TEST    (UINT64_C(1) << 59)
#define AGXW_IDENTITY_FEAT_D3D11_PRESENT (UINT64_C(1) << 60)
#define AGXW_IDENTITY_FEAT_D3D11_ALL     (UINT64_C(1) << 61)
#define AGXW_IDENTITY_FEAT_D3D11_UMD     (UINT64_C(1) << 62)
#define AGXW_IDENTITY_FEAT_GATE_POLICY   (UINT64_C(1) << 63)

struct agxw_adapter_identity {
    uint32_t magic;            /* AGXW_ADAPTER_IDENTITY_MAGIC */
    uint32_t version;          /* AGXW_ADAPTER_IDENTITY_VERSION */
    uint32_t struct_size;      /* sizeof(struct agxw_adapter_identity) */
    uint32_t chip_id;          /* BCD; 0x6020 for T6020 (M2 Pro) */
    uint32_t gpu_generation;   /* 14 for G14 */
    uint32_t gpu_variant;      /* character; 'S' (0x53) for G14S */
    uint32_t gpu_revision;     /* BCD; 0x10 == "B0", 0x20 == "C0" */
    uint32_t contract_version; /* AGXW_CONTRACT_VERSION */
    uint64_t features;         /* enum ntasi_kmd_uapi_feature bits, mirrored */
    uint32_t params_blob_size; /* AGXW_PARAMS_GLOBAL_SIZE (G14), or
                                * AGXW_PARAMS_GLOBAL_G17_SIZE for G13 and
                                * the G17 render adapter */
    uint32_t submit_private_max_version; /* Highest accepted submit version */
};

_Static_assert(offsetof(struct agxw_adapter_identity, magic) == 0, "identity.magic");
_Static_assert(offsetof(struct agxw_adapter_identity, version) == 4, "identity.version");
_Static_assert(offsetof(struct agxw_adapter_identity, struct_size) == 8, "identity.struct_size");
_Static_assert(offsetof(struct agxw_adapter_identity, chip_id) == 12, "identity.chip_id");
_Static_assert(offsetof(struct agxw_adapter_identity, gpu_generation) == 16, "identity.gpu_generation");
_Static_assert(offsetof(struct agxw_adapter_identity, gpu_variant) == 20, "identity.gpu_variant");
_Static_assert(offsetof(struct agxw_adapter_identity, gpu_revision) == 24, "identity.gpu_revision");
_Static_assert(offsetof(struct agxw_adapter_identity, contract_version) == 28, "identity.contract_version");
_Static_assert(offsetof(struct agxw_adapter_identity, features) == 32, "identity.features");
_Static_assert(offsetof(struct agxw_adapter_identity, params_blob_size) == 40, "identity.params_blob_size");
_Static_assert(offsetof(struct agxw_adapter_identity,
                        submit_private_max_version) == 44,
               "identity.submit_private_max_version");
_Static_assert(sizeof(struct agxw_adapter_identity) == 48, "sizeof adapter_identity");

/* J414s / M2 Pro pinned identity values. These are what the miniport reports
 * on this target; they are NOT a filter userspace should hard-code, which is
 * what contract_version is for. */
#define AGXW_J414S_CHIP_ID        0x6020u
#define AGXW_J414S_GPU_GENERATION 14u
#define AGXW_J414S_GPU_VARIANT    0x53u /* 'S' */
#define AGXW_J414S_GPU_REVISION   0x10u /* "B0" (Linux); J414s letter unverified */
#define AGXW_J414S_MAX_FREQUENCY_KHZ 1398000u

/* T6000 / M1 Pro pinned values. The maximum is the last entry of this J316s
 * machine's live /arm-io/sgx "perf-states" table (1,296,000,000 Hz); Mu should
 * publish the same number as ntasp,gpu-max-frequency-khz so this is only the
 * fallback when _DSD is unavailable. */
#define AGXW_T6000_CHIP_ID        0x6000u
#define AGXW_T6000_GPU_GENERATION 13u
#define AGXW_T6000_GPU_VARIANT    0x53u /* 'S' */
#define AGXW_T6000_MAX_FREQUENCY_KHZ 1296000u

/* Synthetic PCI-style identity reported through DxgkDdiGetVendorAndDevice, if
 * dxgkrnl asks. Advisory only -- see the header comment above. */
#define AGXW_PCI_VENDOR_ID 0x106Bu /* Apple Inc., real PCI-SIG assignment */
#define AGXW_PCI_DEVICE_ID 0x6020u

/* -------------------------------------------------------------------------
 * Allocation -- D3DDDI_ALLOCATIONINFO2::pPrivateDriverData.
 *
 * NOTE (CONTRACT.md SS3.3): LOW_VA and EXEC are deliberately absent. They are
 * VA-placement and mapping-protection properties, not allocation properties,
 * on AGX as much as on WDDM. LOW_VA -> ReserveGpuVirtualAddress
 * Minimum/MaximumAddress; EXEC -> D3DDDIGPUVIRTUALADDRESS_PROTECTION_TYPE
 * .Execute. enum drm_asahi_gem_flags upstream has exactly the two bits
 * mirrored below (kmd_uapi.h:258-261).
 * ------------------------------------------------------------------------- */

#define AGXW_ALLOC_PRIVATE_VERSION 1u

enum agxw_alloc_flags {
    /* Mirrors NTASI_KMD_UAPI_GEM_WRITEBACK. Set -> MmCached; clear ->
     * MmWriteCombined (the mapping AppleAgxGpu already implements,
     * ioctl_gem.c:166-317). */
    AGXW_ALLOC_WRITEBACK = (1u << 0),
    /* Mirrors NTASI_KMD_UAPI_GEM_VM_PRIVATE: bindable only in the VM of the
     * D3DKMT device that created it. Mutually exclusive with SHAREABLE. */
    AGXW_ALLOC_VM_PRIVATE = (1u << 1),
    /* Eligible for D3DKMTShareObjects / NT-handle sharing across processes. */
    AGXW_ALLOC_SHAREABLE = (1u << 2),
    /* BIT 3 IS PERMANENTLY RETIRED. It was AGXW_ALLOC_TIMESTAMP in contract
     * version 1 and is now AGXW_VAPROT_TIMESTAMP, a mapping property. Never
     * reuse this bit: a stale version 1 caller that sets it must fail
     * validation, not silently acquire some new meaning. */
    /* Refuse D3DKMTLock2 on this allocation; GPU-only. */
    AGXW_ALLOC_NO_CPU_MAP = (1u << 4),
    /* This allocation is a desktop primary.  WDDM forbids a primary from
     * being Cached, PermanentSysMem, Protected, ExistingSysMem, or
     * ExistingKernelSysMem.  Carry the identity explicitly so both UMD
     * primaries and dxgkrnl-created standard shared primaries reach the same
     * fail-closed KMD policy instead of trying to infer it from geometry. */
    AGXW_ALLOC_PRIMARY = (1u << 5),
    /* The KMD chose a 128-byte-aligned pitch for this standard surface rather
     * than the plain width*4 (AgxwStandardAllocationGeometry does this for
     * cross-adapter GDI textures). The row stride is therefore NOT width*4,
     * and any copy that assumes it is will shear the image by
     * (align128(width*4) - width*4) bytes per row -- measured as visible
     * diagonal tearing on the CDD blit path.
     *
     * Carried as a flag bit because struct agxw_alloc_private is a pinned
     * UMD/KMD blob that must not grow, and the choice is binary: the pitch is
     * either width*4 or its 128-byte round-up. */
    AGXW_ALLOC_PITCH_ALIGN128 = (1u << 6),
    /*
     * SCANOUT-DONOR ADOPTION (bits 7 and 8).
     *
     * Why this exists: a desktop primary must be created through the D3D
     * runtime's own device (pfnAllocateCb with Flags.Primary), while the only
     * memory DWM can render into is a Honeykrisp BO owned by DXVK's separate
     * D3DKMT device.  Every cross-device import of one into the other is
     * refused by dxgkrnl before the KMD is consulted (MEASURED: tagged local
     * import 242/242 E_INVALIDARG; D3DKMTShareObjects on a bare allocation
     * handle 0xc000000d).  So the two allocations are joined INSIDE the KMD
     * instead: the Honeykrisp BO declares itself a scanout-content donor at
     * create, the primary created immediately afterwards by the SAME PROCESS
     * adopts it, and the display path scans the donor's physical pages out
     * whenever that primary is the VidPn source.  No handle ever crosses a
     * device boundary.
     *
     * AGXW_ALLOC_SCANOUT_DONOR: this allocation offers itself as the content
     * donor for the next AGXW_ALLOC_ADOPT_EXISTING primary created by the
     * same process.  The KMD latches (process, allocation, size); the latch
     * holds ONE pending donor per process and is consumed by exactly one
     * adoption.  Requires SHAREABLE; WRITEBACK, VM_PRIVATE, NO_CPU_MAP,
     * PRIMARY, PITCH_ALIGN128 and ADOPT_EXISTING are all refused, keeping the
     * donor in the exact write-combined, CPU-visible class the display path
     * has proven.  Only the rebuilt Honeykrisp ICD emits this bit, and only
     * for the strictly validated Aurora tight-linear scanout image.
     */
    AGXW_ALLOC_SCANOUT_DONOR = (1u << 7),
    /*
     * AGXW_ALLOC_ADOPT_EXISTING: this primary's DISPLAYED CONTENT is the
     * donor latched by the current process.  The KMD validates the latch
     * (same process, donor still live, donor byte size equal to this plan's
     * 64 KiB-rounded size, donor not already adopted) and links the two; on
     * ANY mismatch the whole CreateAllocation fails -- a primary backed by
     * the wrong memory must never exist.  Requires PRIMARY (which already
     * enforces SHAREABLE and forbids WRITEBACK/VM_PRIVATE/NO_CPU_MAP);
     * PITCH_ALIGN128 is refused because the adopted scanout contract is the
     * exact width*4 pitch.  Only the Aurora D3D UMD emits this bit.
     */
    AGXW_ALLOC_ADOPT_EXISTING = (1u << 8),
    /*
     * AGXW_ALLOC_DIRECT_SCANOUT: one allocation is simultaneously the D3D
     * runtime primary, Honeykrisp render target, and DCP scanout surface.
     * GPU PTEs and the display page vector must resolve to this allocation's
     * same driver-owned native backing pages; no donor latch, adopter, hidden
     * allocation, or present-time copy exists on this path.
     *
     * Requires PRIMARY|SHAREABLE and the exact tight-pitch, CPU-visible,
     * noncached policy.  WRITEBACK, VM_PRIVATE, NO_CPU_MAP, PITCH_ALIGN128,
     * SCANOUT_DONOR, and ADOPT_EXISTING are refused.  Only the Aurora D3D UMD
     * emits this bit after validating the resource against the active mode.
     */
    AGXW_ALLOC_DIRECT_SCANOUT = (1u << 9),
    /*
     * Measured linear standard primary.  The user-mode driver declares that
     * the image backing this PRIMARY|SHAREABLE allocation is linear with
     * offset 0, rows of exactly width x 4 bytes (agxw_alloc_pitch with
     * PITCH_ALIGN128 clear) and at least pitch x height bytes, as measured
     * from the backend image (vkGetImageSubresourceLayout), and that the
     * allocation is that pitch x height rounded to 64 KiB.  No pitch value
     * is carried: width x 4 is the only legal pitch, and width, height and
     * format are in the standard descriptor (reserved).  Never combined with
     * PITCH_ALIGN128, DIRECT_SCANOUT, NO_CPU_MAP, WRITEBACK, VM_PRIVATE,
     * SCANOUT_DONOR or ADOPT_EXISTING.  A consumer built without this bit
     * refuses it through AGXW_ALLOC_FLAGS_ALL, so both sides fail closed.
     *
     * One tree (0.21.0.0): RESERVED, NOT ACCEPTED.  The kernel has no code
     * that checks the declared layout, and the user-mode driver does not
     * emit the bit (umd/compat/tritonResource.c, "First-draw build"), so it
     * stays out of AGXW_ALLOC_FLAGS_ALL and every consumer refuses it.  It
     * joins FLAGS_ALL only in the same commit as the kernel's check.
     */
    AGXW_ALLOC_LINEAR_TIGHT = (1u << 10),
    /*
     * AGXW_ALLOC_EXPLICIT_CPU_SYNC: VM-private, CPU-visible read-only or
     * executable command-memory allocation whose CPU writes are explicitly
     * declared in the submit v6 read_ranges vector before GPU use (or synced
     * as a whole via AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS on overflow). KMD
     * skips these allocations during the unconditional per-submit
     * CpuAuthShadow walk unless AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS is set.
     */
    AGXW_ALLOC_EXPLICIT_CPU_SYNC = (1u << 11)
};

#define AGXW_ALLOC_FLAG_RETIRED_TIMESTAMP (1u << 3)

#define AGXW_ALLOC_FLAGS_ALL                                                  \
    (AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE | AGXW_ALLOC_SHAREABLE |    \
     AGXW_ALLOC_NO_CPU_MAP | AGXW_ALLOC_PRIMARY | AGXW_ALLOC_PITCH_ALIGN128 | \
     AGXW_ALLOC_SCANOUT_DONOR | AGXW_ALLOC_ADOPT_EXISTING |                   \
     AGXW_ALLOC_DIRECT_SCANOUT | AGXW_ALLOC_EXPLICIT_CPU_SYNC)

_Static_assert((AGXW_ALLOC_FLAGS_ALL & AGXW_ALLOC_LINEAR_TIGHT) == 0,
               "LINEAR_TIGHT is reserved until the kernel checks its layout");

/* Row stride in bytes for a linear standard surface of this width. */
static inline uint32_t agxw_alloc_pitch(uint32_t width, uint32_t flags)
{
    const uint32_t pitch = width * 4u;

    return (flags & AGXW_ALLOC_PITCH_ALIGN128) != 0u
               ? ((pitch + 127u) & ~127u)
               : pitch;
}

_Static_assert((AGXW_ALLOC_FLAGS_ALL & AGXW_ALLOC_FLAG_RETIRED_TIMESTAMP) == 0,
               "the retired timestamp bit must never be accepted again");

struct agxw_alloc_private {
    uint32_t version;     /* AGXW_ALLOC_PRIVATE_VERSION */
    uint32_t struct_size; /* sizeof(struct agxw_alloc_private) */
    uint64_t size;        /* requested bytes; KMD rounds up to AGXW_PAGE_SIZE */
    uint32_t flags;       /* enum agxw_alloc_flags */
    uint32_t align_log2;  /* 0 means AGXW_PAGE_BITS; must be >= AGXW_PAGE_BITS */
    uint64_t reserved;    /* 0, or an AGXW standard-allocation descriptor */
};

/*
 * GetStandardAllocationDriverData has no out-of-band cookie that survives
 * until CreateAllocation.  Preserve the geometry DescribeAllocation needs in
 * the existing 64-bit tail without changing the pinned UMD/KMD blob size.
 * Ordinary UMD allocations keep this field zero.  The compact descriptor is
 * deliberately limited to the linear standard surfaces this miniport emits:
 * 20-bit width, 20-bit height, and a 16-bit D3DDDIFORMAT wire value.
 */
#define AGXW_STANDARD_DESC_TAG UINT64_C(0xa7)
#define AGXW_STANDARD_DESC_BUFFER_TAG UINT64_C(0xa8)
#define AGXW_STANDARD_DESC_DIM_MASK UINT32_C(0x000fffff)
#define AGXW_STANDARD_DESC_FORMAT_MASK UINT32_C(0x0000ffff)

/*
 * PINNED SIZE -- this is a memory-safety property, not a convenience.
 *
 * The D3D runtime does NOT validate the value a UMD returns from
 * pfnCalcPrivateResourceSize / pfnCalcPrivateOpenResourceSize against what the
 * kernel then reads. If the two sides disagree, the kernel reads or writes off
 * the end of a runtime-owned buffer. So both sides assert the size rather than
 * computing it, and a WDK or contract bump that changes it is a build failure
 * on both sides instead of a pool corruption at runtime.
 */
#define AGXW_ALLOC_PRIVATE_SIZE 32u
_Static_assert(sizeof(struct agxw_alloc_private) == AGXW_ALLOC_PRIVATE_SIZE,
               "AGXW_ALLOC_PRIVATE_SIZE must match the struct it describes");

_Static_assert(offsetof(struct agxw_alloc_private, version) == 0, "alloc.version");
_Static_assert(offsetof(struct agxw_alloc_private, struct_size) == 4, "alloc.struct_size");
_Static_assert(offsetof(struct agxw_alloc_private, size) == 8, "alloc.size");
_Static_assert(offsetof(struct agxw_alloc_private, flags) == 16, "alloc.flags");
_Static_assert(offsetof(struct agxw_alloc_private, align_log2) == 20, "alloc.align_log2");
_Static_assert(offsetof(struct agxw_alloc_private, reserved) == 24, "alloc.reserved");
_Static_assert(sizeof(struct agxw_alloc_private) == 32, "sizeof alloc_private");

/* -------------------------------------------------------------------------
 * Resource -- DXGKARG_CREATECALLOCATION::pPrivateDriverData, i.e. the
 * RESOURCE-level blob, as distinct from the per-allocation blob above.
 *
 * This is what a D3D UMD returns the size of from pfnCalcPrivateResourceSize.
 * Honeykrisp does not use it (Vulkan has no resource/allocation split at this
 * layer) and passes size 0, which is legal.
 * ------------------------------------------------------------------------- */

#define AGXW_RESOURCE_PRIVATE_VERSION 1u

struct agxw_resource_private {
    uint32_t version;          /* AGXW_RESOURCE_PRIVATE_VERSION */
    uint32_t struct_size;      /* sizeof(struct agxw_resource_private) */
    uint32_t allocation_count; /* 1 normally; 2 for atomic scanout pair */
    uint32_t flags;            /* MBZ */
};

_Static_assert(offsetof(struct agxw_resource_private, version) == 0, "res.version");
_Static_assert(offsetof(struct agxw_resource_private, struct_size) == 4, "res.struct_size");
_Static_assert(offsetof(struct agxw_resource_private, allocation_count) == 8, "res.allocation_count");
_Static_assert(offsetof(struct agxw_resource_private, flags) == 12, "res.flags");
_Static_assert(sizeof(struct agxw_resource_private) == 16, "sizeof resource_private");

/* Same memory-safety argument as AGXW_ALLOC_PRIVATE_SIZE above. */
#define AGXW_RESOURCE_PRIVATE_SIZE 16u
_Static_assert(sizeof(struct agxw_resource_private) == AGXW_RESOURCE_PRIVATE_SIZE,
               "AGXW_RESOURCE_PRIVATE_SIZE must match the struct it describes");

/* v0.1 supports exactly one allocation per resource (CONTRACT.md SS3.6). */
#define AGXW_MAX_ALLOCATIONS_PER_RESOURCE 1u
/* Direct scanout is the one deliberately multi-allocation resource: the
 * Honeykrisp donor and dxgkrnl primary must enter in one AllocateCb. */
#define AGXW_ATOMIC_SCANOUT_ALLOCATIONS 2u

/* -------------------------------------------------------------------------
 * GPU virtual address regime (CONTRACT.md SS4).
 *
 * Model (a): WDDM 2.0 GpuMmu. Userspace keeps agx_va_alloc() and drives VA
 * through D3DKMTReserveGpuVirtualAddress / MapGpuVirtualAddress /
 * UpdateGpuVirtualAddress / FreeGpuVirtualAddress.
 * ------------------------------------------------------------------------- */

/* UAT geometry. MEASURED: pgtable.rs:39,47-63; agx_uat.h:68. */
#define AGXW_PAGE_BITS 14u
#define AGXW_PAGE_SIZE (UINT64_C(1) << AGXW_PAGE_BITS) /* 16384 */
#define AGXW_PAGE_MASK (AGXW_PAGE_SIZE - 1u)
#define AGXW_VA_BITS 39u                    /* UAT_IAS */
#define AGXW_PAGE_TABLE_LEVELS 3u           /* UAT_LEVELS */
#define AGXW_PT_INDEX_BITS 11u              /* UAT_LVBIT = UAT_PGBIT - PTE_BIT */
#define AGXW_PT_ROOT_INDEX_BITS 3u          /* 39 - 14 - 11 - 11 */

_Static_assert(AGXW_PAGE_BITS + AGXW_PT_INDEX_BITS + AGXW_PT_INDEX_BITS +
                       AGXW_PT_ROOT_INDEX_BITS ==
                   AGXW_VA_BITS,
               "UAT level bit budget must reconstruct the 39-bit input address size");

/* The host page size WDDM counts D3DDDI_MAPGPUVIRTUALADDRESS::OffsetInPages
 * and SizeInPages in. See CONTRACT.md SS4.6 for why this matters. */
#define AGXW_WDDM_PAGE_SIZE UINT64_C(4096)
#define AGXW_PAGES_PER_UAT_PAGE (AGXW_PAGE_SIZE / AGXW_WDDM_PAGE_SIZE) /* 4 */
#define AGXW_WDDM_LARGE_PAGE_BITS 16u
#define AGXW_WDDM_LARGE_PAGE_SIZE \
    (UINT64_C(1) << AGXW_WDDM_LARGE_PAGE_BITS) /* 65536 */
#define AGXW_WDDM_LARGE_PAGE_MASK (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)
#define AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE \
    (AGXW_WDDM_LARGE_PAGE_SIZE / AGXW_PAGE_SIZE) /* 4 */

/*
 * VidMm aperture address space advertised by the first WDDM 2.0 bring-up.
 *
 * This is an address-space/commit ceiling, not a claim of dedicated VRAM:
 * every committed page is still system memory mapped through the UAT.  Keep
 * the initial window deliberately bounded to the source-proven 1 GiB used by
 * the working UTM/virtio-gpu WDDM driver.  It can grow later with measured
 * allocation pressure, but it must never be left zero: a zero-sized sole
 * segment is not a usable VidMm topology.
 */
#define AGXW_APERTURE_SEGMENT_SIZE UINT64_C(0x40000000) /* 1 GiB */

_Static_assert(AGXW_PAGES_PER_UAT_PAGE == 4, "four 4 KiB WDDM pages per UAT page");
_Static_assert(AGXW_UAT_PAGES_PER_WDDM_LARGE_PAGE == 4,
               "four native UAT pages per 64 KiB WDDM page");
_Static_assert(AGXW_APERTURE_SEGMENT_SIZE != 0u &&
                   (AGXW_APERTURE_SEGMENT_SIZE % AGXW_WDDM_PAGE_SIZE) == 0u &&
                   (AGXW_APERTURE_SEGMENT_SIZE % AGXW_PAGE_SIZE) == 0u,
               "VidMm aperture must be nonzero and page aligned");

/* User GPU VA window. MEASURED agxkmd_validate.h:48-50, published verbatim as
 * drm_asahi_params_global vm_start / vm_end / vm_kernel_min_size. */
#define AGXW_VM_USER_START UINT64_C(0x0000000000004000)
#define AGXW_VM_USER_END UINT64_C(0x0000007fffff8000)
#define AGXW_VM_KERNEL_MIN_SIZE UINT64_C(0x0000000020000000) /* 512 MiB */

/* A single 16 KiB kernel/firmware page carved out of the MIDDLE of the user
 * window. MEASURED: AgxkmdUatKernelRangeValid classifies it as
 * AgxkmdUatKernelGpuSharedRw (uat.c:667-703, citing agx_initdata.h:1055).
 *
 * This is the single easiest thing to get wrong in the VA plan: code that
 * assumes [vm_start, vm_end) is one unbroken region is WRONG. The miniport
 * reports it through DXGK_DRIVERCAPS::InternalGpuVirtualAddressRangeStart/End
 * so VidMm never hands it out, but the assumption must still be fixed. */
#define AGXW_VM_KERNEL_CARVEOUT_BASE UINT64_C(0x0000002000000000)
#define AGXW_VM_KERNEL_CARVEOUT_SIZE AGXW_PAGE_SIZE

_Static_assert(AGXW_VM_KERNEL_CARVEOUT_BASE > AGXW_VM_USER_START &&
                   AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE <
                       AGXW_VM_USER_END,
               "the kernel carve-out really is inside the user VA window");

/* Driver-defined protection bits, carried in the UINT64 DriverProtection
 * field of D3DDDI_RESERVEGPUVIRTUALADDRESS, D3DDDI_MAPGPUVIRTUALADDRESS and
 * D3DDDI_UPDATEGPUVIRTUALADDRESS_OPERATION::MapProtect.
 *
 * Read/write/execute themselves live in the architected
 * D3DDDIGPUVIRTUALADDRESS_PROTECTION_TYPE bitfield, not here. Only the AGX
 * concepts WDDM has no field for appear below. */
enum agxw_va_protection {
    /* == NTASI_KMD_UAPI_BIND_SINGLE_PAGE (kmd_uapi.h:294): repeat one physical
     * page across the whole mapped range. */
    AGXW_VAPROT_SINGLE_PAGE = (UINT64_C(1) << 0),
    /* BIND_WRITE without BIND_READ. WDDM's Protection has no write-only
     * encoding; AGX's AP bits do. */
    AGXW_VAPROT_WRITE_ONLY = (UINT64_C(1) << 1),
    /* Range is USC-executable: a hint letting the KMD validate that a queue's
     * usc_exec_base and its 32-bit offset window stay inside a real
     * reservation. */
    AGXW_VAPROT_USC = (UINT64_C(1) << 2),
    /*
     * == DRM_ASAHI_BIND_OBJECT_USAGE_TIMESTAMPS. Replaces GEM_BIND_OBJECT
     * entirely (CONTRACT.md SS3.5).
     *
     * Setting this on a D3DKMTMapGpuVirtualAddress additionally binds the same
     * (allocation, offset, size) subrange into the FIRMWARE's address space so
     * the GPU can write timestamps into it, which is exactly what Asahi's
     * map_timestamp_buffer(bo, offset..end) does (file.rs:842). Clearing it --
     * i.e. FreeGpuVirtualAddress or UPDATEGPUVIRTUALADDRESS_UNMAP over the same
     * range -- is the UNBIND.
     *
     * At most ONE timestamp mapping may exist per allocation at a time, so that
     * drm_asahi_timestamp{handle, offset} resolves unambiguously. A second one
     * is refused rather than silently aliasing the first.
     */
    AGXW_VAPROT_TIMESTAMP = (UINT64_C(1) << 3)
};

#define AGXW_VAPROT_ALL                                                       \
    (AGXW_VAPROT_SINGLE_PAGE | AGXW_VAPROT_WRITE_ONLY | AGXW_VAPROT_USC |     \
     AGXW_VAPROT_TIMESTAMP)

/* Validate a DriverProtection value against the mapping it accompanies.
 * `is_map` distinguishes a map/map-protect operation from an unmap. Returns 0
 * on success, -1 on any violation. */
int agxw_va_protection_validate(uint64_t driver_protection, uint64_t base,
                                uint64_t size, int is_map);

/* -------------------------------------------------------------------------
 * Context -- D3DKMT_CREATECONTEXTVIRTUAL::pPrivateDriverData.
 * One D3DKMT context == one AGX command queue.
 * ------------------------------------------------------------------------- */

#define AGXW_CONTEXT_PRIVATE_VERSION 1u

/* This context exists only to give D3DKMTUpdateGpuVirtualAddress the render-
 * context interlock required by WDDM. It owns the parent VM, but deliberately
 * has no AGX WorkQueue until VidMm publishes that VM's root page table. */
#define AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK 0x00000001u
#define AGXW_CONTEXT_PRIVATE_FLAGS_KNOWN \
    AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK

/* Mirrors enum ntasi_kmd_uapi_priority (kmd_uapi.h:373-378). */
enum agxw_queue_priority {
    AGXW_PRIORITY_LOW = 0,
    AGXW_PRIORITY_MEDIUM = 1,
    AGXW_PRIORITY_HIGH = 2,
    AGXW_PRIORITY_REALTIME = 3
};

struct agxw_context_private {
    uint32_t version;       /* AGXW_CONTEXT_PRIVATE_VERSION */
    uint32_t struct_size;   /* sizeof(struct agxw_context_private) */
    uint32_t priority;      /* enum agxw_queue_priority */
    uint32_t flags;         /* AGXW_CONTEXT_PRIVATE_FLAG_* */
    uint64_t usc_exec_base; /* == drm_asahi_queue_create.usc_exec_base.
                             * MUST be AGXW_PAGE_SIZE aligned and MUST lie
                             * inside a VA reservation this device owns. */
};

_Static_assert(offsetof(struct agxw_context_private, version) == 0, "ctx.version");
_Static_assert(offsetof(struct agxw_context_private, struct_size) == 4, "ctx.struct_size");
_Static_assert(offsetof(struct agxw_context_private, priority) == 8, "ctx.priority");
_Static_assert(offsetof(struct agxw_context_private, flags) == 12, "ctx.flags");
_Static_assert(offsetof(struct agxw_context_private, usc_exec_base) == 16, "ctx.usc_exec_base");
_Static_assert(sizeof(struct agxw_context_private) == 24, "sizeof context_private");

/* Byte-compatible with struct ntasi_kmd_uapi_queue_create's tail
 * (priority at +8, usc_exec_base at +16) so the KMD's translation is a field
 * copy, not a re-layout. */
_Static_assert(offsetof(struct agxw_context_private, priority) == 8,
               "context_private.priority must sit where queue_create.priority does");
_Static_assert(offsetof(struct agxw_context_private, usc_exec_base) == 16,
               "context_private.usc_exec_base must sit where queue_create's does");

/* -------------------------------------------------------------------------
 * HANDLE DENSITY -- read this before writing any loop over handles.
 *
 * D3DKMT_HANDLE is minted by VidMm, NOT by this driver. Its values are LARGE
 * and SPARSE: observed around 2^30, with no relationship to allocation order
 * and no upper bound below UINT32_MAX. A D3DKMT_HANDLE is an opaque token to
 * be looked up, never an array index and never a loop bound.
 *
 * This is not a theoretical caveat. Task #11 found two live loops that iterate
 * 0..max_handle calling util_sparse_array_get(), which ALLOCATES per index
 * (agx_device.c:835, agx_bo.c:245). Those are harmless against DRM's dense
 * handles and become an unbounded OOM walk against one D3DKMT handle. Their
 * fix -- keep AGX's dense space in bo->handle and the D3DKMT handle in
 * bo->uapi_handle -- is the pattern any consumer should copy.
 *
 * Where D3DKMT handles appear in this contract, they are ALWAYS lookup tokens:
 *   struct agxw_sync::handle             (a monitored fence)
 *   struct agxw_submit_private::result_allocation
 *   drm_asahi_timestamp::handle          (the allocation, see SS3.5)
 *
 * The AGXW_MAX_* ceilings below bound how many objects may exist AT ONCE. They
 * are emphatically NOT a bound on handle VALUES.
 * ------------------------------------------------------------------------- */

/* True iff `handle` is a syntactically plausible D3DKMT_HANDLE. This is a
 * null/sentinel check only -- there is deliberately no range check, because
 * there is no legitimate range to check against. */
int agxw_handle_is_plausible(uint32_t handle);

/* Object-count ceilings inherited from AppleAgxGpu's fixed object tables
 * (MEASURED agxkmd_objtable.h). Exceeding one is a hard failure, not
 * back-pressure. */
#define AGXW_MAX_DEVICES 63u  /* UAT contexts 1..63; context 0 is firmware */
#define AGXW_MAX_CONTEXTS 256u
#define AGXW_MAX_ALLOCATIONS 32768u
#define AGXW_MAX_BINDINGS 8192u

/* -------------------------------------------------------------------------
 * User-mode driver registration (CONTRACT.md SS13).
 *
 * UMD loading is two independent steps. Step 1 selects the FILE by RUNTIME
 * version -- an index into the miniport's registration table, matching
 * KMTUMDVERSION { KMTUMDVERSION_DX9=0, DX10=1, DX11=2, DX12=3 } (MEASURED
 * d3dkmthk.h:1830-1839). Step 2 negotiates the DDI in user mode after load,
 * via pfnGetSupportedVersions.
 *
 * Because the two steps are independent, registering one DLL at BOTH the DX10
 * and DX11 indices costs nothing and gives two independent chances for one
 * registry value to be right. The miniport does exactly that.
 * ------------------------------------------------------------------------- */

#define AGXW_UMD_INDEX_DX9 0u
#define AGXW_UMD_INDEX_DX10 1u
#define AGXW_UMD_INDEX_DX11 2u
#define AGXW_UMD_INDEX_DX12 3u

/* Bitmask of KMTUMDVERSION indices the miniport registers D3D UMDs at
 * (DX10=1, DX11=2 -> AuroraD3D11, DX12=3 -> AuroraD3D12). */
#define AGXW_UMD_REGISTERED_INDEX_MASK                                        \
    ((1u << AGXW_UMD_INDEX_DX10) | (1u << AGXW_UMD_INDEX_DX11) |              \
     (1u << AGXW_UMD_INDEX_DX12))

/* Memory segments (CONTRACT.md SS5.3). Segment 1 remains the system-memory
 * aperture. Segment 2 is a disjoint firmware-reserved AGBP range whose VidMm
 * placements are natively representable by AGX's 16-KiB leaves. */
#define AGXW_SEGMENT_APERTURE 1u
#define AGXW_SEGMENT_LOCAL 2u
#define AGXW_SEGMENT_COUNT 2u

/* Node topology:
 *   Node 0: 3D/Compute (AGX VDM + CDM + paging companion)
 *   Node 1: Video Decode (Apple AVD telemetry / Task Manager engine)
 *   Node 2: Video Encode (Apple AVE telemetry / Task Manager engine)
 *   Node 3: Copy (DMA / copy telemetry / Task Manager engine)
 *   Node 4: Video Processing (color/scale/post-proc telemetry / Task Manager engine) */
#define AGXW_NODE_COUNT            5u
#define AGXW_NODE_3D               0u
#define AGXW_NODE_VIDEO_DECODE     1u
#define AGXW_NODE_VIDEO_ENCODE     2u
#define AGXW_NODE_COPY             3u
#define AGXW_NODE_VIDEO_PROCESSING 4u

/* Video node DMA private data carried in SubmitCommandVirtual/SubmitCommand
 * pDmaBufferPrivateData for Nodes 1 & 2. */
#define AGXW_VIDEO_DMA_MAGIC    0x56444D41u /* 'AMDV', little-endian */
#define AGXW_VIDEO_DMA_VERSION  1u
#define AGXW_VIDEO_DMA_OP_NOOP  0u
#define AGXW_VIDEO_DMA_OP_BEGIN 1u

struct agxw_video_dma_private {
    uint32_t magic;       /* AGXW_VIDEO_DMA_MAGIC */
    uint32_t version;     /* AGXW_VIDEO_DMA_VERSION */
    uint32_t op;          /* AGXW_VIDEO_DMA_OP_* */
    uint32_t timeout_ms;  /* clamped to [50, 1500] ms */
    uint64_t tag;         /* caller token matched by AGXW_ESC_VIDEO_COMPLETE */
};

_Static_assert(offsetof(struct agxw_video_dma_private, magic) == 0,
               "video_dma.magic");
_Static_assert(offsetof(struct agxw_video_dma_private, version) == 4,
               "video_dma.version");
_Static_assert(offsetof(struct agxw_video_dma_private, op) == 8,
               "video_dma.op");
_Static_assert(offsetof(struct agxw_video_dma_private, timeout_ms) == 12,
               "video_dma.timeout_ms");
_Static_assert(offsetof(struct agxw_video_dma_private, tag) == 16,
               "video_dma.tag");
_Static_assert(sizeof(struct agxw_video_dma_private) == 24,
               "sizeof video_dma_private");

/* -------------------------------------------------------------------------
 * Submission -- D3DKMT_SUBMITCOMMAND.
 * ------------------------------------------------------------------------- */

#define AGXW_DMA_MAGIC 0x314D4441u /* 'ADM1', little-endian */

/* Head of the buffer D3DKMT_SUBMITCOMMAND::Commands points at. Followed
 * immediately by cmdbuf_size bytes of the verbatim AGX flat command stream
 * (struct ntasi_kmd_uapi_cmd_header + payload, repeated) that
 * DRM_IOCTL_ASAHI_SUBMIT takes today. The miniport does not rewrite it. */
struct agxw_dma_header {
    uint32_t magic;       /* AGXW_DMA_MAGIC */
    uint32_t header_size; /* sizeof(struct agxw_dma_header) */
    uint32_t cmdbuf_size; /* <= AGXW_MAX_CMDBUF_BYTES */
    uint32_t reserved;    /* MBZ */
};

_Static_assert(offsetof(struct agxw_dma_header, magic) == 0, "dma.magic");
_Static_assert(offsetof(struct agxw_dma_header, header_size) == 4, "dma.header_size");
_Static_assert(offsetof(struct agxw_dma_header, cmdbuf_size) == 8, "dma.cmdbuf_size");
_Static_assert(offsetof(struct agxw_dma_header, reserved) == 12, "dma.reserved");
_Static_assert(sizeof(struct agxw_dma_header) == 16, "sizeof dma_header");

/* MEASURED agxkmd_validate.h:46-47. */
#define AGXW_MAX_CMDBUF_BYTES (16u * 1024u * 1024u)
#define AGXW_MAX_SYNCS_PER_SUBMIT 64u

/* Mirrors struct ntasi_kmd_uapi_sync (kmd_uapi.h:412-416) field for field,
 * except `handle` is a D3DKMT_HANDLE naming a monitored fence rather than a
 * DRM syncobj handle. Same size, same offsets, deliberately. */
enum agxw_sync_type {
    AGXW_SYNC_BINARY = 0,  /* == NTASI_KMD_UAPI_SYNC_SYNCOBJ */
    AGXW_SYNC_TIMELINE = 1 /* == NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ */
};

struct agxw_sync {
    uint32_t sync_type;      /* enum agxw_sync_type */
    uint32_t handle;         /* D3DKMT_HANDLE of a monitored fence */
    uint64_t timeline_value; /* meaningful only for AGXW_SYNC_TIMELINE */
};

_Static_assert(offsetof(struct agxw_sync, sync_type) == 0, "sync.sync_type");
_Static_assert(offsetof(struct agxw_sync, handle) == 4, "sync.handle");
_Static_assert(offsetof(struct agxw_sync, timeline_value) == 8, "sync.timeline_value");
_Static_assert(sizeof(struct agxw_sync) == 16, "sizeof agxw_sync");

#define AGXW_SUBMIT_PRIVATE_VERSION_V1 1u
#define AGXW_SUBMIT_PRIVATE_VERSION_V2 2u
#define AGXW_SUBMIT_PRIVATE_VERSION_V3 3u
#define AGXW_SUBMIT_PRIVATE_VERSION_V4 4u
#define AGXW_SUBMIT_PRIVATE_VERSION_V5 5u
#define AGXW_SUBMIT_PRIVATE_VERSION_V6 6u
/* Version 5 is the Vulkan default.  It keeps version 3's complete lifetime
 * read set and adds a separate, precise CPU-dirty synchronization set. */
#define AGXW_SUBMIT_PRIVATE_VERSION AGXW_SUBMIT_PRIVATE_VERSION_V5

/* Version 2 turns the old MBZ word into a bounded capability declaration.
 * The UMD sets this bit only after enumerating every shader/fixed-function GPU
 * output into the command stream's attachment records. */
#define AGXW_SUBMIT_WRITE_SET_COMPLETE 0x00000001u
#define AGXW_SUBMIT_READ_SET_COMPLETE  0x00000002u
#define AGXW_SUBMIT_CLEAN_SET_COMPLETE 0x00000004u
/* Version 5 producers set this only after a full host barrier orders every
 * legal CPU writer before D3DKMTSubmitCommand. */
#define AGXW_SUBMIT_HOST_WRITES_RELEASED 0x00000008u
/* Negotiated v6 only: every possible primary write in this one hardware
 * command is covered by its write vector. Not a claim about private scratch. */
#define AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE 0x00000010u
/* Negotiated v6 only: legacy all-inclusive shadow sweep. UMD overflowed
 * read_ranges; KMD sweeps explicit-sync, WB, and WC non-primary CPU-visible
 * shadow slabs before this submission. */
#define AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS  0x00000020u
/* Negotiated v6 only (requires AGXW_IDENTITY_FEAT_GRANULAR_SHADOW_SYNC):
 * granular shadow-sweep flags so a WC-only overflow never forces redundant WB
 * or explicit-sync shadow copies, and vice versa. */
#define AGXW_SUBMIT_SYNC_WC_SHADOWS            0x00000040u
#define AGXW_SUBMIT_SYNC_WB_SHADOWS            0x00000080u
#define AGXW_SUBMIT_SYNC_EXPLICIT_ONLY         0x00000100u
#define AGXW_SUBMIT_V6_SYNC_FLAGS_MASK         \
    (AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS |   \
     AGXW_SUBMIT_SYNC_WC_SHADOWS |             \
     AGXW_SUBMIT_SYNC_WB_SHADOWS |             \
     AGXW_SUBMIT_SYNC_EXPLICIT_ONLY)
#define AGXW_SUBMIT_FLAGS_ALL \
    (AGXW_SUBMIT_WRITE_SET_COMPLETE | AGXW_SUBMIT_READ_SET_COMPLETE | \
     AGXW_SUBMIT_CLEAN_SET_COMPLETE)
#define AGXW_SUBMIT_V5_FLAGS_ALL \
    (AGXW_SUBMIT_FLAGS_ALL | AGXW_SUBMIT_HOST_WRITES_RELEASED)

/* A version-3 submit names a bounded, canonical superset of every CPU-writable
 * GPU range which firmware may read.  Publishing mapped BOs whole is legal and
 * deliberately preserves native 64-KiB allocation efficiency; omitting a
 * potentially CPU-dirty read is not. */
#define AGXW_MAX_READ_RANGES_PER_SUBMIT 256u

struct agxw_submit_read_range {
    uint64_t gpu_va;
    uint64_t length;
};

_Static_assert(offsetof(struct agxw_submit_read_range, gpu_va) == 0,
               "read_range.gpu_va");
_Static_assert(offsetof(struct agxw_submit_read_range, length) == 8,
               "read_range.length");
_Static_assert(sizeof(struct agxw_submit_read_range) == 16,
               "sizeof submit_read_range");

/* D3DKMT_SUBMITCOMMAND::pPrivateDriverData. The sync array follows inline:
 * in_sync_count input syncs first, then out_sync_count output syncs.
 *
 * WARNING: in_sync_count MUST be 0 in contract version 1. AppleAgxGpu's
 * submit path rejects a non-zero input sync count with STATUS_NOT_SUPPORTED
 * (MEASURED submit.c:629-630) and this front end inherits that gap. Express
 * input dependencies with D3DKMTWaitForSynchronizationObjectFromGpu on the
 * context immediately before SubmitCommand -- which is the idiomatic WDDM
 * shape regardless, and remains the recommendation after the gap closes. */
struct agxw_submit_private {
    uint32_t version;           /* AGXW_SUBMIT_PRIVATE_VERSION */
    uint32_t struct_size;       /* sizeof(struct agxw_submit_private) */
    uint32_t in_sync_count;     /* MUST be 0 in contract version 1 */
    uint32_t out_sync_count;
    uint32_t result_allocation; /* D3DKMT_HANDLE of the per-submit result BO,
                                 * or 0 for none */
    uint32_t flags;             /* AGXW_SUBMIT_*; MBZ in version 1 */
    /* struct agxw_sync syncs[in_sync_count + out_sync_count]; */
};

/* Version 3 extends the fixed header.  read ranges immediately follow this
 * header; any agxw_sync records follow the read-range vector.  Keeping the v2
 * prefix byte-for-byte stable permits an old direct-only UMD to fail closed
 * only when fallback-shadow coherency actually requires the new declaration. */
struct agxw_submit_private_v3 {
    struct agxw_submit_private base;
    uint32_t read_range_count;
    uint32_t reserved;
    /* struct agxw_submit_read_range read_ranges[read_range_count]; */
    /* struct agxw_sync syncs[base.in_sync_count + base.out_sync_count]; */
};

#define AGXW_MAX_PRIMARY_WRITE_RANGES 20u
#define AGXW_MAX_PRIMARY_WRITE_PAGES 16384u /* 256 MiB at native 16 KiB */
#define AGXW_MAX_PRIMARY_REFERENCE_PAGES (2u * AGXW_MAX_PRIMARY_WRITE_PAGES)
/* v6 is deliberately independent of v5's clean-set optimization. The complete
 * read vector precedes the primary-write vector; no sync/clean/fence tail.
 * Writes are actual user GPU VAs, not runtime handles or physical pages. */
struct agxw_submit_private_v6 {
    struct agxw_submit_private base;
    uint32_t read_range_count;
    uint32_t primary_write_range_count;
};
_Static_assert(sizeof(struct agxw_submit_private_v6) == 32, "sizeof submit v6");
_Static_assert(offsetof(struct agxw_submit_private_v6, primary_write_range_count) == 28,
               "submit v6 primary writes");

/* Version 5 separates two properties which version 3 conservatively folded
 * together:
 *
 *   read_ranges  retain every possibly referenced backing page until the
 *                submission retires;
 *   clean_ranges name only CPU-dirty bytes which require the host-to-device
 *                cache/shadow ownership handoff before this submission.
 *
 * Both vectors are independently canonical.  The complete read vector comes
 * first, followed immediately by the complete clean vector and then any
 * legacy agxw_sync records.  A producer which cannot prove a precise clean
 * set publishes read_ranges again as clean_ranges. */
struct agxw_submit_private_v5 {
    struct agxw_submit_private base;
    uint32_t read_range_count;
    uint32_t clean_range_count;
    /* struct agxw_submit_read_range read_ranges[read_range_count]; */
    /* struct agxw_submit_read_range clean_ranges[clean_range_count]; */
    /* struct agxw_sync syncs[base.in_sync_count + base.out_sync_count]; */
};

/* Version 4 lets a D3D12 UMD describe the placement-fence operations which
 * bracket one normal WDDM submit.  The KMD accepts an unsatisfied wait
 * without blocking Dxgkrnl's SubmitCommand callback, preserves per-context
 * FIFO order, and publishes the DMA buffer only after every wait is ready.
 * Later version-3 packets join the same context FIFO, so a dependency-free
 * submit cannot overtake a deferred version-4 head. Signal records let the
 * completion path rescan monitored-fence waiters after the GPU has made the
 * corresponding CurrentValue store visible.
 *
 * Records are ordered after the exact read-range vector and before the legacy
 * agxw_sync vector.  A record names GPU virtual addresses supplied by the
 * D3D12 runtime in D3D12DDI_FENCE; it never carries a private allocation or
 * escape handle. */
#define AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT 64u

#define AGXW_SUBMIT_FENCE_WAIT           0x00000001u
#define AGXW_SUBMIT_FENCE_SIGNAL         0x00000002u
#define AGXW_SUBMIT_FENCE_BOTTOM_OF_PIPE 0x00000004u
#define AGXW_SUBMIT_FENCE_FLAGS_ALL \
    (AGXW_SUBMIT_FENCE_WAIT | AGXW_SUBMIT_FENCE_SIGNAL | \
     AGXW_SUBMIT_FENCE_BOTTOM_OF_PIPE)

struct agxw_submit_fence_dependency {
    uint64_t current_gpu_va;
    uint64_t monitored_gpu_va;
    uint64_t value;
    uint32_t flags;
    uint32_t reserved;
};

struct agxw_submit_private_v4 {
    struct agxw_submit_private base;
    uint32_t read_range_count;
    uint32_t fence_dependency_count;
    uint32_t reserved0;
    uint32_t reserved1;
    /* struct agxw_submit_read_range read_ranges[read_range_count]; */
    /* struct agxw_submit_fence_dependency
     *     fence_dependencies[fence_dependency_count]; */
    /* struct agxw_sync syncs[base.in_sync_count + base.out_sync_count]; */
};

_Static_assert(offsetof(struct agxw_submit_private, version) == 0, "submit.version");
_Static_assert(offsetof(struct agxw_submit_private, struct_size) == 4, "submit.struct_size");
_Static_assert(offsetof(struct agxw_submit_private, in_sync_count) == 8, "submit.in_sync_count");
_Static_assert(offsetof(struct agxw_submit_private, out_sync_count) == 12, "submit.out_sync_count");
_Static_assert(offsetof(struct agxw_submit_private, result_allocation) == 16, "submit.result_allocation");
_Static_assert(offsetof(struct agxw_submit_private, flags) == 20, "submit.flags");
_Static_assert(sizeof(struct agxw_submit_private) == 24, "sizeof submit_private");
_Static_assert(offsetof(struct agxw_submit_private_v3, read_range_count) == 24,
               "submit_v3.read_range_count");
_Static_assert(offsetof(struct agxw_submit_private_v3, reserved) == 28,
               "submit_v3.reserved");
_Static_assert(sizeof(struct agxw_submit_private_v3) == 32,
               "sizeof submit_private_v3");
_Static_assert(offsetof(struct agxw_submit_private_v5, read_range_count) == 24,
               "submit_v5.read_range_count");
_Static_assert(offsetof(struct agxw_submit_private_v5, clean_range_count) == 28,
               "submit_v5.clean_range_count");
_Static_assert(sizeof(struct agxw_submit_private_v5) == 32,
               "sizeof submit_private_v5");
_Static_assert(offsetof(struct agxw_submit_fence_dependency,
                        current_gpu_va) == 0,
               "fence_dependency.current_gpu_va");
_Static_assert(offsetof(struct agxw_submit_fence_dependency,
                        monitored_gpu_va) == 8,
               "fence_dependency.monitored_gpu_va");
_Static_assert(offsetof(struct agxw_submit_fence_dependency, value) == 16,
               "fence_dependency.value");
_Static_assert(offsetof(struct agxw_submit_fence_dependency, flags) == 24,
               "fence_dependency.flags");
_Static_assert(offsetof(struct agxw_submit_fence_dependency, reserved) == 28,
               "fence_dependency.reserved");
_Static_assert(sizeof(struct agxw_submit_fence_dependency) == 32,
               "sizeof submit_fence_dependency");
_Static_assert(offsetof(struct agxw_submit_private_v4, read_range_count) == 24,
               "submit_v4.read_range_count");
_Static_assert(offsetof(struct agxw_submit_private_v4,
                        fence_dependency_count) == 28,
               "submit_v4.fence_dependency_count");
_Static_assert(offsetof(struct agxw_submit_private_v4, reserved0) == 32,
               "submit_v4.reserved0");
_Static_assert(offsetof(struct agxw_submit_private_v4, reserved1) == 36,
               "submit_v4.reserved1");
_Static_assert(sizeof(struct agxw_submit_private_v4) == 40,
               "sizeof submit_private_v4");

/* -------------------------------------------------------------------------
 * Escapes -- D3DKMT_ESCAPE::pPrivateDriverData.
 *
 * Three operations, all pure device-property reads with no WDDM
 * equivalent. Nothing that allocates, binds, submits or synchronises goes
 * through an escape; see CONTRACT.md SS1 for why that rule exists.
 * ------------------------------------------------------------------------- */

#define AGXW_ESCAPE_MAGIC 0x45584741u /* 'AGXE', little-endian */
#define AGXW_ESCAPE_VERSION 1u

enum agxw_escape_op {
    AGXW_ESC_GET_PARAMS = 0, /* payload: struct ntasi_kmd_uapi_params_global, or on
                              * G17 struct agxw_g17_params_global; the size is
                              * the identity's params_blob_size */
    AGXW_ESC_GET_TIME = 1,   /* payload: struct ntasi_kmd_uapi_get_time */
    /* Backing-pool availability. A pure device-property read like the other
     * two -- it allocates nothing, binds nothing and synchronises nothing --
     * and it exists because the ICD otherwise has NO way to learn how much of
     * the shared AGBP carveout is actually free. Without it hk can only report
     * a synthetic per-process heap budget, and every value is wrong: too low
     * refuses the compositor's scanout primary outright, too high lets DXVK's
     * chunk cache grow into the pool until the SECOND full-screen primary
     * cannot be backed (measured: leased 59839/65536, DWM's 2nd 3024x1964
     * create fails E_INVALIDARG and it tears down its device). */
    AGXW_ESC_GET_POOL = 2,   /* payload: struct agxw_escape_pool */
    /* Op 3 is reserved for VM_STATUS; it is not implemented or admitted. */
    AGXW_ESC_QUERY_ALLOCATION = 4, /* payload: struct agxw_allocation_info */
    AGXW_ESC_G13_PRESENT_FB = 5,
    /* Op 6 was AGXW_ESC_G13_PERF (retired; op 7 stays 7). */
    AGXW_ESC_VIDEO_COMPLETE = 7, /* payload: struct agxw_video_complete */
    AGXW_ESC_OP_COUNT = 8
};

struct agxw_video_complete {
    uint32_t node_ordinal; /* 1..AGXW_NODE_COUNT-1 (Decode/Encode/Copy/VideoProc) */
    uint32_t flags;        /* MBZ */
    uint64_t tag;          /* matches agxw_video_dma_private::tag */
};

_Static_assert(offsetof(struct agxw_video_complete, node_ordinal) == 0,
               "video_complete.node_ordinal");
_Static_assert(offsetof(struct agxw_video_complete, flags) == 4,
               "video_complete.flags");
_Static_assert(offsetof(struct agxw_video_complete, tag) == 8,
               "video_complete.tag");
_Static_assert(sizeof(struct agxw_video_complete) == 16,
               "sizeof video_complete");

struct agxw_g13_present_fb {
    uint64_t user_va;
    uint32_t width;
    uint32_t height;
    uint32_t row_pitch;
    uint32_t allocation;
    uint32_t reserved0;
    uint32_t reserved1;
};
_Static_assert(sizeof(struct agxw_g13_present_fb) == 32, "g13_present_fb.size");

/* Device-scoped, read-only metadata for an allocation opened by the caller.
 * This is the wire contract consumed by G17 Mesa's allocation-info v1.
 * The handle is a process-local D3DKMT_HANDLE, never a kernel pointer.
 * Output geometry and flags come from the KMD's immutable allocation plan,
 * not the sharer's untrusted private allocation blob. Output fields are MBZ
 * on input. No mapping, residency or permission is granted by this query. */
#define AGXW_ALLOCATION_INFO_VERSION 1u
struct agxw_allocation_info {
    uint32_t version;
    uint32_t struct_size;
    uint32_t allocation;
    uint32_t flags;
    uint64_t requested_size;
    uint64_t allocation_size;
};
_Static_assert(sizeof(struct agxw_allocation_info) == 32, "allocation_info.size");
_Static_assert(offsetof(struct agxw_allocation_info, version) == 0, "allocation_info.version");
_Static_assert(offsetof(struct agxw_allocation_info, struct_size) == 4, "allocation_info.struct_size");
_Static_assert(offsetof(struct agxw_allocation_info, allocation) == 8, "allocation_info.allocation");
_Static_assert(offsetof(struct agxw_allocation_info, flags) == 12, "allocation_info.flags");
_Static_assert(offsetof(struct agxw_allocation_info, requested_size) == 16, "allocation_info.requested_size");
_Static_assert(offsetof(struct agxw_allocation_info, allocation_size) == 24, "allocation_info.allocation_size");

/* Free/total are in pool pages of page_size bytes. cached/noncached are the
 * two zones; a scanout donor must come from the noncached zone, so the client
 * needs them separately rather than as one total. */
struct agxw_escape_pool {
    uint32_t page_size;
    uint32_t total_pages;
    uint32_t leased_pages;
    uint32_t cached_free_pages;
    uint32_t noncached_free_pages;
    uint32_t noncached_largest_free_run;
    uint32_t reserved0;
    uint32_t reserved1;
};

_Static_assert(sizeof(struct agxw_escape_pool) == 32, "sizeof escape_pool");

struct agxw_escape_header {
    uint32_t magic;        /* AGXW_ESCAPE_MAGIC */
    uint32_t version;      /* AGXW_ESCAPE_VERSION */
    uint32_t op;           /* enum agxw_escape_op */
    uint32_t payload_size; /* bytes following this header */
    int32_t status;        /* out: 0 on success, else a negative errno */
    uint32_t reserved;     /* MBZ */
    /* uint8_t payload[payload_size]; */
};

_Static_assert(offsetof(struct agxw_escape_header, magic) == 0, "esc.magic");
_Static_assert(offsetof(struct agxw_escape_header, version) == 4, "esc.version");
_Static_assert(offsetof(struct agxw_escape_header, op) == 8, "esc.op");
_Static_assert(offsetof(struct agxw_escape_header, payload_size) == 12, "esc.payload_size");
_Static_assert(offsetof(struct agxw_escape_header, status) == 16, "esc.status");
_Static_assert(offsetof(struct agxw_escape_header, reserved) == 20, "esc.reserved");
_Static_assert(sizeof(struct agxw_escape_header) == 24, "sizeof escape_header");

/* Required payload sizes. Pinned here so a mismatch is a compile-time or
 * host-test failure rather than a kernel-side rejection at runtime.
 * MEASURED kmd_uapi.h:215 and :585. */
#define AGXW_PARAMS_GLOBAL_SIZE 592u
#define AGXW_GET_TIME_SIZE 16u
/* sizeof(drm_asahi_params_global) in Mesa cd05d39 / Linux e50ba38
 * asahi_drm.h: the 592-byte block plus usc_generation, gpu_hal_generation,
 * memory_limit and client_memory_limit (core/agxw_agx3_params.h). A tail
 * extension of the 592-byte layout, so the contract version is unchanged.
 * G13 and the G17 render adapter announce it in params_blob_size and answer
 * only that size; G14 keeps the 592-byte reply. */
#define AGXW_PARAMS_GLOBAL_G17_SIZE 616u

/* -------------------------------------------------------------------------
 * Pure validation helpers. Host-testable, no allocation, no OS dependency.
 * The miniport calls these on the kernel side; userspace may call the same
 * code to pre-validate and get identical answers.
 * ------------------------------------------------------------------------- */

/* Contract rule G1 (CONTRACT.md SS4.6): every GPU VA reservation, bind base,
 * bind offset and bind size is a multiple of AGXW_PAGE_SIZE. This is what
 * makes the 16 KiB-vs-4 KiB page-size question invisible to userspace. */
int agxw_va_range_is_bindable(uint64_t base, uint64_t size);

/* True when [base, base+size) lies entirely inside the usable user VA window
 * and does not touch the kernel carve-out page. */
int agxw_va_range_is_user(uint64_t base, uint64_t size);

/*
 * The user GPU VA a device publishes: [user_start, user_end) minus one range
 * inside it that is never the client's. On G13/G14 that range is the single
 * firmware page at AGXW_VM_KERNEL_CARVEOUT_BASE inside the fixed 39-bit
 * window above; every validator without a layout argument uses that layout,
 * unchanged. On J813 (G17) the window is the GET_PARAMS vm_start..vm_end of
 * the 42-bit VM (Linux e50ba38 m5/drm.rs user_range: 0x4000 to 2^42 - 0x8000)
 * and the range is the KMD's fixed driver range
 * [AGXW_J813_DRIVER_START, AGXW_J813_DRIVER_END): every page the KMD maps into
 * a client device VM lies there (core/agxw_agx3_job.c, core/agxw_profile.c).
 * GET_PARAMS cannot describe it: vm_kernel_min_size is Linux's least client
 * reservation, which on M5 the client places (VM_CREATE kernel_start/end).
 */
struct agxw_va_layout {
    uint64_t user_start;
    uint64_t user_end;
    uint64_t internal_start;
    uint64_t internal_end;
    /* Optional secondary KMD driver range (J516c G15C CLIENT_APERTURE
     * [0x70_0000_0000, 0x71_0000_0000); zero on G14 and J813). */
    uint64_t internal2_start;
    uint64_t internal2_end;
};

#define AGXW_J813_VA_LIMIT       (UINT64_C(1) << 42)
#define AGXW_J813_DRIVER_START   UINT64_C(0x1000400000)
#define AGXW_J813_DRIVER_END     UINT64_C(0x1800000000)
#define AGXW_J516C_DRIVER_START  UINT64_C(0x1002000000)
#define AGXW_J516C_DRIVER_END    UINT64_C(0x1080000000)
#define AGXW_J516C_DRIVER2_START UINT64_C(0x7000000000)
#define AGXW_J516C_DRIVER2_END   UINT64_C(0x7100000000)
/* J313 (T8103, M1 G13G, 26B131): 39-bit IAS / 40-bit OAS unified driver range
 * (1.5 GiB, 32 MiB leaf aligned, inside Mesa's top-of-VA kernel reservation). */
#define AGXW_J313_DRIVER_START   UINT64_C(0x7f80000000)
#define AGXW_J313_DRIVER_END     UINT64_C(0x7fe0000000)

/* The G13/G14 layout every layout-free validator applies. */
void agxw_va_layout_g14(struct agxw_va_layout *out);

/* The layout a GET_PARAMS reply describes. Native AGX3 parts (G15, G16, and
 * G17P / T8140 when gpu_variant == 'P') take vm_start/vm_end minus the two
 * native-AGX3 driver windows [AGXW_J516C_DRIVER_START, END) and
 * [AGXW_J516C_DRIVER2_START, END); HAL300 parts (M5 G17G/S/C/D and M6 G18G)
 * take vm_start/vm_end minus [AGXW_J813_DRIVER_START, AGXW_J813_DRIVER_END).
 * Earlier generations (< 15) take the fixed G14 layout whatever the reply says.
 * Returns 0, or -1 (and a zeroed `out`) for an ill-formed 42-bit reply. */
int agxw_va_layout_from_params_ex(uint32_t gpu_generation, uint32_t gpu_variant,
                                  uint64_t vm_start, uint64_t vm_end,
                                  uint64_t vm_kernel_min_size,
                                  struct agxw_va_layout *out);

int agxw_va_layout_from_params(uint32_t gpu_generation, uint64_t vm_start,
                               uint64_t vm_end, uint64_t vm_kernel_min_size,
                               struct agxw_va_layout *out);

/* agxw_va_range_is_user against an explicit layout. With the G14 layout it
 * gives the same answer as agxw_va_range_is_user for every input. */
int agxw_va_layout_range_is_user(const struct agxw_va_layout *layout,
                                 uint64_t base, uint64_t size);

/* Validate an allocation private-data blob. Returns 0 on success, -1 on any
 * violation. Accepts a short struct per the extensibility law: `blob_size` is
 * the caller's PrivateDriverDataSize. */
int agxw_alloc_private_validate(const struct agxw_alloc_private *alloc,
                                uint32_t blob_size);

/* Pack/unpack the standard-allocation metadata carried in alloc.reserved.
 * Returns 0 on success and -1 for zero/oversized dimensions, an unrepresentable
 * format, a bad tag, or a NULL out-parameter. */
int agxw_standard_desc_pack(uint32_t width, uint32_t height, uint32_t format,
                            uint64_t *out_descriptor);
int agxw_standard_desc_unpack(uint64_t descriptor, uint32_t *out_width,
                              uint32_t *out_height, uint32_t *out_format);

/*
 * Every GPU VA mapping of one allocation must agree on cacheability
 * (CONTRACT.md SS12.10.4). ARM architecturally forbids mismatched memory
 * attributes for the same physical address, and a shared allocation is mapped
 * independently by each device that opens it. The symptom of getting this wrong
 * is silently stale data, not a fault -- which is why it is checked at every
 * mapping rather than only at the second one.
 *
 * `alloc_flags` is the allocation's agxw_alloc_flags; `mapping_cache_coherent`
 * is the DXGK_PTE.CacheCoherent the mapping requests. Returns 0 if compatible,
 * -1 otherwise.
 */
int agxw_shared_mapping_compatible(uint32_t alloc_flags,
                                   int mapping_cache_coherent);

/* Validate a resource private-data blob. `blob_size` may legally be 0, which
 * means "no resource-level data" (the Honeykrisp case); that is accepted and
 * `res` is then ignored. Returns 0 on success, -1 on any violation. */
int agxw_resource_private_validate(const struct agxw_resource_private *res,
                                   uint32_t blob_size);

/* Validate a context private-data blob against the VA reservation the caller
 * claims to own. `usc_window_base`/`usc_window_size` may be 0 to skip the
 * containment check (used when the KMD has not yet recorded reservations). */
int agxw_context_private_validate(const struct agxw_context_private *ctx,
                                  uint32_t blob_size, uint64_t usc_window_base,
                                  uint64_t usc_window_size);

/* Validate a submit private-data blob plus the trailing sync array.
 * `blob_size` covers the header and the syncs together. */
int agxw_submit_private_validate(const struct agxw_submit_private *submit,
                                 uint32_t blob_size);

/* The two validators above against an explicit user VA layout (the J813 USC
 * window sits at 2^40, outside the G14 window). With the G14 layout they are
 * the functions above. */
int agxw_context_private_validate_layout(
    const struct agxw_context_private *ctx, uint32_t blob_size,
    uint64_t usc_window_base, uint64_t usc_window_size,
    const struct agxw_va_layout *layout);
int agxw_submit_private_validate_layout(
    const struct agxw_submit_private *submit, uint32_t blob_size,
    const struct agxw_va_layout *layout);

/* A v5 clean vector owns the complete CPU-to-GPU ownership handoff. Derived
 * plan and executable ranges still need their normal mapping, permission and
 * command-shape validation. A generation-qualified direct leaf can therefore
 * omit duplicate cache maintenance already covered by clean_ranges. A direct
 * registry miss still takes the full shadow lookup/copy fallback.
 *
 * The caller has already validated the complete private-data blob. This
 * selector still falls back unless the v5 header and completeness flags are
 * exact, so malformed metadata cannot opt out of publication. */
enum agxw_submit_input_sync_mode {
    AGXW_SUBMIT_INPUT_SYNC_PUBLISH = 0,
    AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY = 1,
};

enum agxw_submit_direct_probe_result {
    AGXW_SUBMIT_DIRECT_PROBE_MATCH = 0,
    AGXW_SUBMIT_DIRECT_PROBE_MISSING = 1,
    AGXW_SUBMIT_DIRECT_PROBE_INVALID = 2,
};

enum agxw_submit_input_page_action {
    AGXW_SUBMIT_INPUT_PAGE_PUBLISH = 0,
    AGXW_SUBMIT_INPUT_PAGE_VALIDATED = 1,
    AGXW_SUBMIT_INPUT_PAGE_SHADOW_FALLBACK = 2,
    AGXW_SUBMIT_INPUT_PAGE_REJECT = 3,
};

/* Failure-only interpretation of an all-zero executable reread.  These names
 * deliberately stop at the first proven boundary: a live owner whose bytes
 * remain zero after exact publication is still ambiguous between a producer
 * upload bug and an incorrect-but-live plan address. */
enum agxw_submit_exec_failure_boundary {
    AGXW_SUBMIT_EXEC_BOUNDARY_UNATTRIBUTED = 0,
    AGXW_SUBMIT_EXEC_BOUNDARY_MAPPING_OR_LIFETIME = 1,
    AGXW_SUBMIT_EXEC_BOUNDARY_OWNER_PROVENANCE = 2,
    AGXW_SUBMIT_EXEC_BOUNDARY_REPUBLICATION_REJECTED = 3,
    AGXW_SUBMIT_EXEC_BOUNDARY_SHADOW_PUBLICATION = 4,
    AGXW_SUBMIT_EXEC_BOUNDARY_CLEAN_PUBLICATION = 5,
    AGXW_SUBMIT_EXEC_BOUNDARY_CLEAN_SET_OMISSION = 6,
    AGXW_SUBMIT_EXEC_BOUNDARY_PHYSICAL_READBACK = 7,
    AGXW_SUBMIT_EXEC_BOUNDARY_PRODUCER_OR_PLAN_ZERO = 8,
    AGXW_SUBMIT_EXEC_BOUNDARY_DIRECT_PUBLICATION = 9,
};

/* Exact stage-1003 return boundaries.  Values describe the first condition
 * that made the existing compute executable validator fail closed; they do
 * not reinterpret or relax that validator. */
enum agxw_submit_compute_exec_failure_boundary {
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_UNATTRIBUTED = 0,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_TRUNCATED = 1,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_HEAD_READ = 2,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_BLOCK_TYPE = 3,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_TRUNCATED = 4,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CDM_LAUNCH_READ = 5,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_ZERO = 6,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_OFFSET_OVERFLOW = 7,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_SYNC = 8,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_PIPELINE_READ = 9,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_ZERO = 10,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_OFFSET_OVERFLOW = 11,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_SYNC = 12,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_READ = 13,
    AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_ALL_ZERO = 14,
};

uint32_t agxw_submit_compute_exec_failure_range(
    enum agxw_submit_compute_exec_failure_boundary boundary);

int agxw_submit_compute_exec_failure_republishes(
    enum agxw_submit_compute_exec_failure_boundary boundary);

struct agxw_submit_exec_failure_evidence {
    uint8_t mapping_live;
    uint8_t owner_valid;
    uint8_t shadow_owner;
    uint8_t clean_code_covered;
    uint8_t source_nonzero;
    uint8_t shadow_nonzero;
    uint8_t republish_succeeded;
    uint8_t post_nonzero;
    uint8_t validate_only;
};

enum agxw_submit_exec_failure_boundary
agxw_submit_exec_failure_classify(
    const struct agxw_submit_exec_failure_evidence *evidence);

/* Stack-only proof that the KMD synchronized a complete v5 clean vector in
 * one locked VM mutation epoch. This is not wire ABI. Derived ranges covered
 * by the vector have already passed the exact UAT permission, direct-binding
 * and shadow-copy checks, so they do not need a second page walk. */
struct agxw_submit_clean_set_proof {
    const struct agxw_submit_private *submit;
    uintptr_t vm_identity;
    uint64_t mapping_generation;
    uint64_t ttbat_physical;
    uint32_t vm_id;
    uint32_t armed;
};

enum agxw_submit_input_sync_mode
agxw_submit_private_derived_sync_mode(
    const struct agxw_submit_private *submit);

int agxw_submit_private_host_writes_released(
    const struct agxw_submit_private *submit);

enum agxw_submit_input_page_action
agxw_submit_derived_page_action(
    enum agxw_submit_input_sync_mode sync_mode,
    enum agxw_submit_direct_probe_result direct_probe);

int agxw_submit_clean_set_proof_arm(
    struct agxw_submit_clean_set_proof *proof,
    const struct agxw_submit_private *submit,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id, int all_pages_mapped);

int agxw_submit_clean_set_proof_covers(
    const struct agxw_submit_clean_set_proof *proof,
    const struct agxw_submit_private *submit,
    uintptr_t vm_identity, uint64_t mapping_generation,
    uint64_t ttbat_physical, uint32_t vm_id,
    uint64_t gpu_va, uint64_t length);

static inline const struct agxw_submit_read_range *
agxw_submit_private_read_ranges(const struct agxw_submit_private *submit)
{
    if (submit == NULL ||
        (submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
         submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
         submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
         submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V6) ||
        submit->struct_size < sizeof(struct agxw_submit_private_v3))
        return NULL;
    return (const struct agxw_submit_read_range *)
        ((const uint8_t *)submit + submit->struct_size);
}

static inline uint32_t
agxw_submit_private_read_range_count(
    const struct agxw_submit_private *submit)
{
    if (submit == NULL)
        return 0u;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V3 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v3))
        return ((const struct agxw_submit_private_v3 *)submit)->read_range_count;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V4 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v4))
        return ((const struct agxw_submit_private_v4 *)submit)->read_range_count;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V5 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v5))
        return ((const struct agxw_submit_private_v5 *)submit)->read_range_count;
    if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V6 &&
        submit->struct_size == sizeof(struct agxw_submit_private_v6))
        return ((const struct agxw_submit_private_v6 *)submit)->read_range_count;
    return 0u;
}

static inline const struct agxw_submit_read_range *
agxw_submit_private_primary_writes(const struct agxw_submit_private *submit,
                                  uint32_t *count)
{
    const struct agxw_submit_private_v6 *v6;
    if (count != NULL) *count = 0u;
    if (submit == NULL || count == NULL ||
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V6 ||
        submit->struct_size != sizeof(*v6))
        return NULL;
    v6 = (const struct agxw_submit_private_v6 *)submit;
    if (v6->read_range_count > AGXW_MAX_READ_RANGES_PER_SUBMIT ||
        v6->primary_write_range_count > AGXW_MAX_PRIMARY_WRITE_RANGES)
        return NULL;
    *count = v6->primary_write_range_count;
    return (const struct agxw_submit_read_range *)(v6 + 1) + v6->read_range_count;
}

static inline uint32_t
agxw_submit_private_clean_range_count(
    const struct agxw_submit_private *submit)
{
    if (submit == NULL ||
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 ||
        submit->struct_size != sizeof(struct agxw_submit_private_v5))
        return 0u;
    return ((const struct agxw_submit_private_v5 *)submit)->clean_range_count;
}

static inline const struct agxw_submit_read_range *
agxw_submit_private_clean_ranges(const struct agxw_submit_private *submit)
{
    const struct agxw_submit_read_range *ranges;

    if (submit == NULL ||
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V5 ||
        submit->struct_size != sizeof(struct agxw_submit_private_v5))
        return NULL;
    ranges = agxw_submit_private_read_ranges(submit);
    if (ranges == NULL)
        return NULL;
    return ranges + agxw_submit_private_read_range_count(submit);
}

static inline const struct agxw_submit_fence_dependency *
agxw_submit_private_fence_dependencies(
    const struct agxw_submit_private *submit)
{
    const struct agxw_submit_read_range *ranges;
    uint32_t read_range_count;

    if (submit == NULL ||
        submit->version != AGXW_SUBMIT_PRIVATE_VERSION_V4 ||
        submit->struct_size != sizeof(struct agxw_submit_private_v4))
        return NULL;
    ranges = agxw_submit_private_read_ranges(submit);
    read_range_count = agxw_submit_private_read_range_count(submit);
    if (ranges == NULL)
        return NULL;
    return (const struct agxw_submit_fence_dependency *)
        ((const uint8_t *)ranges +
         (size_t)read_range_count * sizeof(*ranges));
}

/* Initialize an adapter identity prior to live hardware/ADT probing: populates
 * the wire envelope header (magic, version, struct_size, contract_version,
 * submit_private_max_version) while zeroing all silicon-specific fields
 * (chip_id, gpu_generation, gpu_variant, gpu_revision, features,
 * params_blob_size) so an early StartDevice failure never misreports another
 * SoC's identity via KMTQAITYPE_UMDRIVERPRIVATE. */
void agxw_adapter_identity_init_unprobed(
    struct agxw_adapter_identity *identity);

/* Validate an escape header and report the payload size the op requires.
 * Writes *out_required_payload on success. Returns 0 or -1. */
int agxw_escape_validate(const struct agxw_escape_header *escape,
                         uint32_t blob_size, uint32_t *out_required_payload);

/* Validate an AGXW_ESC_VIDEO_COMPLETE payload: node_ordinal in
 * [1, AGXW_NODE_COUNT), flags == 0, tag != 0. Returns 0 or -1. */
int agxw_video_complete_validate(const struct agxw_video_complete *req);

/* Convert a WDDM 4 KiB-page-counted range within an allocation into the UAT
 * 16 KiB page range it addresses. Returns 0 on success and writes both
 * out-params; returns -1 if the range is not 16 KiB-aligned (rule G1) or
 * overflows. This is the arithmetic the BuildPagingBuffer coalescing path
 * depends on, so it is pinned and tested rather than open-coded. */
int agxw_wddm_pages_to_uat_pages(uint64_t offset_in_wddm_pages,
                                 uint64_t size_in_wddm_pages,
                                 uint64_t *out_uat_page_index,
                                 uint64_t *out_uat_page_count);

/* The agreement between the kernel driver, our D3D11 DLL and the Vulkan
 * driver: one header, compiled by all three because they all include this
 * one. */
#include "agxw_agreement.h"

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_CONTRACT_H */
