/* SPDX-License-Identifier: MIT
 *
 * The second program of the paging model: the kernel CPU users of an
 * aperture allocation's pages (class B), the REAL code of
 * km/AppleAgxWddmMemory.c copied by run.py into gen-cpu-users.c. The
 * allocation and its fallback records carry only the members that code reads,
 * by their kernel names. Part 3, step 4 (detail 217's condition b).
 */
#include "shim.h"
#include "agxw_cdd_copy.h"
#include "agxw_dma_copy.h"

typedef struct { LONG left, top, right, bottom; } RECT;
typedef enum { D3DDDIFMT_A8R8G8B8 = 21, D3DDDIFMT_X8R8G8B8 = 22, D3DDDIFMT_A8B8G8R8 = 32 } D3DDDIFORMAT;
typedef enum { MmNonCached = 0, MmCached = 1, MmWriteCombined = 2 } MEMORY_CACHING_TYPE;

typedef struct _AGXW_ALLOCATION AGXW_ALLOCATION, *PAGXW_ALLOCATION;
typedef struct _AGXW_KERNEL_ALLOCATION {
    PMDL Mdl; PVOID CpuAddress; uint64_t *PhysicalPages; SIZE_T PageCount, Size; MEMORY_CACHING_TYPE CacheType;
} AGXW_KERNEL_ALLOCATION, *PAGXW_KERNEL_ALLOCATION;
typedef struct _AGXW_SHADOW_LOOKUP_ENTRY {
    PAGXW_ALLOCATION Allocation; SIZE_T PageIndex; uint64_t PhysicalAddress, Generation; PVOID Record;
    struct _AGXW_SHADOW_LOOKUP_ENTRY *Next;
} AGXW_SHADOW_LOOKUP_ENTRY;
typedef struct _AGXW_ALLOCATION_SOURCE_ALIAS { PMDL Mdl; MEMORY_CACHING_TYPE CacheType; } AGXW_ALLOCATION_SOURCE_ALIAS,
    *PAGXW_ALLOCATION_SOURCE_ALIAS;
typedef struct _AGXW_ALLOCATION_FALLBACK_RECORD {
    ULONG State; UCHAR BackingOwnership; PAGXW_ALLOCATION Allocation; SIZE_T PageIndex; AGXW_KERNEL_ALLOCATION Backing;
    AGXW_ALLOCATION_SOURCE_ALIAS Alias;
    struct ntasi_agx_bo_shadow_page Page; AGXW_SHADOW_LOOKUP_ENTRY Lookup; uint64_t LastCopyInSyncEpoch;
    volatile LONG DisplayReferenceCount; BOOLEAN TransactionReserve;
    volatile LONG UatLeafRefCount;
    BOOLEAN ShadowDigestValid; BOOLEAN ShadowSourceDiverged; uint64_t ShadowDigest[2];
} AGXW_ALLOCATION_FALLBACK_RECORD, *PAGXW_ALLOCATION_FALLBACK_RECORD;
typedef struct _AGXW_SUBMISSION_SHADOW_REFERENCE {
    PAGXW_ALLOCATION Allocation; SIZE_T PageIndex; uint64_t PhysicalAddress, Generation;
    uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    uint8_t GpuWriteOwned, Finalized, DiagnosticSampled, DiagnosticByteOr, GpuDirtyPreexisting;
} AGXW_SUBMISSION_SHADOW_REFERENCE, *PAGXW_SUBMISSION_SHADOW_REFERENCE;
struct _AGXW_ALLOCATION {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    struct agxw_allocation_plan Plan;
    SIZE_T ShadowPageCount;
    PAGXW_ALLOCATION_FALLBACK_RECORD FallbackRecords;
    UINT Width, Height;
    D3DDDIFORMAT Format;
    PVOID ContentDonor;
    BOOLEAN ScanoutDonor;
    BOOLEAN DirectScanout, StandardGpuActive, PrimaryCpuWriteActive, PrimaryCpuWriteFailed,
        PrimaryCpuWriteCompleted;
    volatile LONG BackingRevoked, DestroyPending, SubmissionReferenceCount, ReadMappingReferenceCount,
        DisplayReferenceCount, PrimaryWriteReferenceCount, QuarantinedWriteRefs, GpuWriteCompletedCount;
};
typedef struct _AGXW_DISPLAY_ALLOCATION_VIEW {
    HANDLE Allocation; uint64_t Size; UINT Width, Height; D3DDDIFORMAT Format; ULONG ShadowPageCount;
} AGXW_DISPLAY_ALLOCATION_VIEW, *PAGXW_DISPLAY_ALLOCATION_VIEW;
struct agxw_aperture_resolve_diag;
#define AGXW_ALLOCATION_MAGIC 0x414c5847u
#define AGXW_PAGING_DETAIL_SHADOW_WRITER_ACTIVE 185u
#define AGXW_PAGING_DETAIL_SHADOW_DISPLAY_ACTIVE 187u
enum agxw_leaf_transaction_action { AGXW_LEAF_TRANSACTION_DIRECT = 1, AGXW_LEAF_TRANSACTION_REPLAY = 2,
                                    AGXW_LEAF_TRANSACTION_REPLACE = 3 };
typedef struct _AGXW_LEAF_TRANSACTION_PAGE {
    AGXW_ALLOCATION *Allocation; SIZE_T PageIndex; enum agxw_leaf_transaction_action Action;
    uint64_t DriverProtection, EncodedPte; BOOLEAN Valid, WasBound, OldDirty;
    PAGXW_ALLOCATION_FALLBACK_RECORD OldRecord, PreparedRecord;
} AGXW_LEAF_TRANSACTION_PAGE;
#define AGXW_CDD_PRESENT_MAX_RECTS 64u
