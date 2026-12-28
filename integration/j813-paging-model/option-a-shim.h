/* SPDX-License-Identifier: MIT
 *
 * The ninth program of the paging model: Option A (G17 Local Segment 2 caps
 * from km/AppleAgxWddmCaps.c and real local TRANSFER / FILL / DISCARD /
 * TRANSFER_VIRTUAL / FILL_VIRTUAL from km/AppleAgxWddmMemory.c), copied
 * unchanged by run.py into gen-option-a.c and driven against a byte-accurate
 * host simulator of the 1 GiB reserved GPU pool and system RAM.
 */
#ifndef J813_OPTION_A_SHIM_H
#define J813_OPTION_A_SHIM_H

#include "cpu-users-shim.h"
#include "agxw_unified_resources.h"

#undef KeFlushWriteBuffer
#undef KeMemoryBarrier
static void oa_note_flush_write_buffer(void);
static void oa_note_memory_barrier(void);
#define KeFlushWriteBuffer() oa_note_flush_write_buffer()
#define KeMemoryBarrier() oa_note_memory_barrier()

#define MAXLONGLONG INT64_MAX
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xC0000023L)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xC0000182L)
#define STATUS_INVALID_BUFFER_SIZE ((NTSTATUS)0xC0000206L)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xC0000022L)
#define STATUS_DELETE_PENDING ((NTSTATUS)0xC0000056L)

#define PAGE_READWRITE 0x04u
#define PAGE_WRITECOMBINE 0x400u
#define NormalPagePriority 16u
#define MdlMappingNoExecute 0x40000000u
#define MDL_PAGES_LOCKED 0x0002u
#define MDL_MAPPED_TO_SYSTEM_VA 0x0001u
#define DRIVER_VERIFIER_DETECTED_VIOLATION 0xC4u

#define AGXW_PHYSICAL_ADDRESS_LIMIT (UINT64_C(1) << 48)
#define AGXW_ALLOCATION_ALIAS_MAPPING_TAG 0x66574741u /* 'fWGA' */
#define AGXW_CDD_ALIAS_PAGE_CAPACITY 16u
#ifndef AGXW_WDDM_LARGE_PAGE_SIZE
#define AGXW_WDDM_LARGE_PAGE_SIZE UINT64_C(65536)
#endif
#define AGXW_PAGING_DETAIL_SIDE_BASE 130
#define AGXW_PAGING_DETAIL_SIDE_SYSTEM 8
#ifndef __forceinline
#define __forceinline inline
#endif
#ifndef RTL_NUMBER_OF
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#endif
#ifndef FIELD_OFFSET
#define FIELD_OFFSET(t, f) ((LONG)offsetof(t, f))
#endif

#define RtlMoveMemory(d, s, n) memmove((d), (s), (n))
#define RtlFillMemory(d, n, f) memset((d), (f), (n))

typedef enum {
    DXGKQAITYPE_QUERYSEGMENT4 = 24
} DXGK_QUERYADAPTERINFOTYPE;

typedef struct _DXGKARG_QUERYADAPTERINFO {
    DXGK_QUERYADAPTERINFOTYPE Type;
    VOID *pInputData;
    UINT InputDataSize;
    VOID *pOutputData;
    UINT OutputDataSize;
} DXGKARG_QUERYADAPTERINFO;

typedef struct _DXGK_QUERYSEGMENTIN4 {
    UINT PhysicalAdapterIndex;
} DXGK_QUERYSEGMENTIN4;

typedef struct _DXGK_SEGMENTFLAGS {
    union {
        struct {
            UINT Aperture : 1;
            UINT Agp : 1;
            UINT CpuVisible : 1;
            UINT UseBanking : 1;
            UINT CacheCoherent : 1;
            UINT PitchAlignment : 1;
            UINT PopulatedFromSystemMemory : 1;
            UINT PreservedDuringStandby : 1;
            UINT PreservedDuringHibernate : 1;
            UINT PartiallyPreservedDuringHibernate : 1;
            UINT DirectFlip : 1;
            UINT Use64KBPages : 1;
            UINT ReservedSysMem : 1;
            UINT SupportsCpuHostAperture : 1;
            UINT SupportsCachedCpuHostAperture : 1;
            UINT ApplicationTarget : 1;
            UINT VprSupported : 1;
            UINT VprPreservedDuringStandby : 1;
            UINT EncryptedPagingSupported : 1;
            UINT LocalBudgetGroup : 1;
            UINT NonLocalBudgetGroup : 1;
            UINT PopulatedByReservedMemory : 1;
            UINT Reserved : 10;
        };
        UINT Value;
    };
} DXGK_SEGMENTFLAGS;

typedef struct _DXGK_SEGMENTDESCRIPTOR4 {
    PHYSICAL_ADDRESS BaseAddress;
    PHYSICAL_ADDRESS CpuTranslatedAddress;
    SIZE_T Size;
    UINT NbOfBanks;
    SIZE_T *pBankRangeTable;
    SIZE_T CommitLimit;
    DXGK_SEGMENTFLAGS Flags;
    SIZE_T SystemMemoryEndAddress;
    SIZE_T CpuHostApertureSize;
    UINT CpuHostApertureSegmentId;
} DXGK_SEGMENTDESCRIPTOR4;

typedef uint8_t BYTE;

typedef struct _DXGK_QUERYSEGMENTOUT4 {
    UINT NbSegment;
    BYTE *pSegmentDescriptor;
    UINT PagingBufferSegmentId;
    UINT PagingBufferSize;
    UINT PagingBufferPrivateDataSize;
    SIZE_T SegmentDescriptorStride;
} DXGK_QUERYSEGMENTOUT4;

typedef struct _AGXW_CDD_ALIAS_MDL {
    MDL Mdl;
    PFN_NUMBER Pages[AGXW_CDD_ALIAS_PAGE_CAPACITY];
} AGXW_CDD_ALIAS_MDL, *PAGXW_CDD_ALIAS_MDL;

typedef struct _AGXW_CDD_MAPPED_SPAN {
    PVOID Mapping;
    PUCHAR Bytes;
    SIZE_T ByteCount;
    SIZE_T MappingByteCount;
    PMDL Mdl;
    PVOID ReservedWindow;
    BOOLEAN IoSpaceMapping;
} AGXW_CDD_MAPPED_SPAN, *PAGXW_CDD_MAPPED_SPAN;

enum agxw_paging_virtual_backing_kind {
    AGXW_PAGING_VIRTUAL_BACKING_LOCAL = 1,
    AGXW_PAGING_VIRTUAL_BACKING_SHADOW = 2,
    AGXW_PAGING_VIRTUAL_BACKING_DIRECT = 3,
};

typedef struct _AGXW_PAGING_VIRTUAL_SIDE {
    enum agxw_paging_virtual_backing_kind Kind;
    uint64_t PhysicalAddress;
    PAGXW_ALLOCATION_FALLBACK_RECORD Shadow;
} AGXW_PAGING_VIRTUAL_SIDE, *PAGXW_PAGING_VIRTUAL_SIDE;

typedef struct _AGXW_PAGING_VIRTUAL_MAPPING {
    AGXW_CDD_ALIAS_MDL Storage;
    AGXW_CDD_MAPPED_SPAN Span;
    PUCHAR Bytes;
    SIZE_T ByteCount;
    PAGXW_ALLOCATION_FALLBACK_RECORD Shadow;
    BOOLEAN Write;
} AGXW_PAGING_VIRTUAL_MAPPING, *PAGXW_PAGING_VIRTUAL_MAPPING;

enum agxw_paging_side_step {
    AGXW_PAGING_SIDE_STEP_WALK = 1,
    AGXW_PAGING_SIDE_STEP_BINDING = 2,
    AGXW_PAGING_SIDE_STEP_IDENTITY = 3,
    AGXW_PAGING_SIDE_STEP_PARTITION = 4,
    AGXW_PAGING_SIDE_STEP_SHADOW_ABSENT = 5,
    AGXW_PAGING_SIDE_STEP_SHADOW_RECORD = 6,
    AGXW_PAGING_SIDE_STEP_ADDRESS = 7,
};

static inline void MmInitializeMdl(PMDL Mdl, PVOID BaseVa, SIZE_T Length)
{
    Mdl->StartVa = (PVOID)((uintptr_t)BaseVa & ~(uintptr_t)(PAGE_SIZE - 1u));
    Mdl->ByteOffset = (ULONG)((uintptr_t)BaseVa & (PAGE_SIZE - 1u));
    Mdl->ByteCount = (ULONG)Length;
    Mdl->MdlFlags = 0u;
    Mdl->MappedSystemVa = NULL;
}

static inline PVOID MmGetSystemAddressForMdlSafe(PMDL Mdl, ULONG Priority)
{
    (void)Priority;
    return Mdl != NULL ? (PVOID)((UCHAR *)Mdl->StartVa + Mdl->ByteOffset) : NULL;
}

BOOLEAN AgxwIsUnifiedOwner(const AGXW_ADAPTER *Adapter);

#endif
