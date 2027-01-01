/* SPDX-License-Identifier: MIT
 *
 * A stand-in for the Windows side of DxgkDdiBuildPagingBuffer, on the host:
 * just enough WDK types, NT statuses (values from the SDK's ntstatus.h) and
 * AGXW_ADAPTER fields for the REAL code of km/AppleAgxWddmPaging.c, which
 * run.py copies unchanged from the tree into one translation unit
 * (out/gen-paging.c), with SetRootPageTable from km/AppleAgxWddmProcess.c.
 * The paging, VM, profile and UAT-backend cores are linked as is.
 * Field types follow km/AppleAgxWddm.h; only fields that code reads exist.
 */
#ifndef J813_PAGING_SHIM_H
#define J813_PAGING_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void VOID, *PVOID;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN;
typedef uint16_t USHORT;
typedef uint32_t ULONG, UINT, UINT32;
typedef int32_t LONG, NTSTATUS;
typedef int64_t LONGLONG, LONG64;
typedef uint64_t ULONG64, ULONGLONG, UINT64;
typedef size_t SIZE_T;
typedef uintptr_t ULONG_PTR, PFN_NUMBER, *PPFN_NUMBER;
typedef void *HANDLE;
typedef union _LARGE_INTEGER {
    struct { ULONG LowPart; LONG HighPart; };
    LONGLONG QuadPart;
} LARGE_INTEGER, PHYSICAL_ADDRESS;
typedef struct { uintptr_t Value; } EX_PUSH_LOCK;
typedef UCHAR KIRQL;
typedef enum { KernelMode = 0, UserMode = 1 } KPROCESSOR_MODE;

#define TRUE 1
#define FALSE 0
#define CONST const
#define _Use_decl_annotations_
#define _Inout_
#define _In_
#define _Out_
#define _Out_opt_
#define _In_opt_
#define C_ASSERT(e) _Static_assert(e, #e)
#define PAGE_SIZE 4096u
#define PAGE_SHIFT 12
#define PASSIVE_LEVEL 0
#define ADDRESS_AND_SIZE_TO_SPAN_PAGES(Va, Size)                                \
    ((ULONG)((((ULONG_PTR)(Va) & (PAGE_SIZE - 1u)) + (Size) + (PAGE_SIZE - 1u)) \
             >> PAGE_SHIFT))

#define MAXLONG 0x7fffffffL
#define MAXSIZE_T SIZE_MAX
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#define STATUS_PENDING ((NTSTATUS)0x00000103L)
#define STATUS_DATATYPE_MISALIGNMENT ((NTSTATUS)0x80000002L)
#define STATUS_CONFLICTING_ADDRESSES ((NTSTATUS)0xC0000018L)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xC0000483L)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011L)
#define STATUS_INVALID_HANDLE ((NTSTATUS)0xC0000008L)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)
#define STATUS_DATA_ERROR ((NTSTATUS)0xC000003EL)
#define STATUS_OBJECT_NAME_COLLISION ((NTSTATUS)0xC0000035L)
#define STATUS_INVALID_ADDRESS ((NTSTATUS)0xC0000141L)
#define STATUS_CANCELLED ((NTSTATUS)0xC0000120L)
#define STATUS_NOT_FOUND ((NTSTATUS)0xC0000225L)
#define STATUS_RETRY ((NTSTATUS)0xC000022DL)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xC000009CL)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009AL)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3L)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5L)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)
#define STATUS_INTERNAL_ERROR ((NTSTATUS)0xC00000E5L)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184L)
#define STATUS_DEVICE_REMOVED ((NTSTATUS)0xC00002B6L)
#define STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER ((NTSTATUS)0xC01E0001L)
#define STATUS_GRAPHICS_ALLOCATION_BUSY ((NTSTATUS)0xC01E0102L)

/* Single-threaded host: the interlocked operations are plain. */
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{ LONG o = *p; if (o == c) *p = v; return o; }
static inline LONG InterlockedIncrement(volatile LONG *p) { return ++*p; }
static inline LONG InterlockedAdd(volatile LONG *p, LONG v) { return *p += v; }
static inline LONG64 InterlockedAdd64(volatile LONG64 *p, LONG64 v) { return *p += v; }
static inline LONG InterlockedDecrement(volatile LONG *p) { return --*p; }
static inline LONG64 InterlockedIncrement64(volatile LONG64 *p) { return ++*p; }
static inline LONG InterlockedOr(volatile LONG *p, LONG v) { LONG o = *p; *p = o | v; return o; }
static inline LONG InterlockedExchangeAdd(volatile LONG *p, LONG v) { LONG o = *p; *p = o + v; return o; }
static inline LONG64 InterlockedExchangeAdd64(volatile LONG64 *p, LONG64 v) { LONG64 o = *p; *p = o + v; return o; }
static inline LONG64 InterlockedExchange64(volatile LONG64 *p, LONG64 v) { LONG64 o = *p; *p = v; return o; }
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *p, LONG64 v, LONG64 c)
{ LONG64 o = *p; if (o == c) *p = v; return o; }
static inline PVOID InterlockedCompareExchangePointer(PVOID volatile *p, PVOID v, PVOID c)
{ PVOID o = *p; if (o == c) *p = v; return o; }
static inline PVOID InterlockedExchangePointer(PVOID volatile *p, PVOID v)
{ PVOID o = *p; *p = v; return o; }
typedef struct { LONG Signaled; } KEVENT, *PKEVENT;
#define IO_NO_INCREMENT 0
static inline VOID KeClearEvent(PKEVENT Event) { if (Event != NULL) Event->Signaled = 0; }
static inline LONG KeSetEvent(PKEVENT Event, LONG Increment, BOOLEAN Wait)
{
    LONG prev = Event != NULL ? Event->Signaled : 0;
    (void)Increment; (void)Wait;
    if (Event != NULL) Event->Signaled = 1;
    return prev;
}
#define STATUS_GRAPHICS_PRESENT_OCCLUDED ((NTSTATUS)0xC01E0006L)
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define KeMemoryBarrier() ((void)0)
#define RtlZeroMemory(d, n) memset((d), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define RtlCompareMemory(a, b, n) ((SIZE_T)(memcmp((a), (b), (n)) == 0 ? (n) : 0))
#define KeFlushIoBuffers(m, r, d) ((void)(m), (void)(r), (void)(d))
#define KeFlushWriteBuffer() ((void)0)
extern KIRQL model_irql;
extern int model_lock_depth;
#define KeGetCurrentIrql() (model_irql)
#define KeEnterCriticalRegion() ((void)0)
#define KeLeaveCriticalRegion() ((void)0)
#define ExAcquirePushLockExclusive(l) ((void)(l), model_lock_depth++)
#define ExReleasePushLockExclusive(l) ((void)(l), model_lock_depth--)

/* An MDL as the paging code reads it (StartVa + ByteOffset, ByteCount, PFNs). */
#define MODEL_MDL_PAGES 256u
typedef struct _MDL {
    PVOID StartVa;
    PVOID MappedSystemVa;
    ULONG ByteOffset;
    ULONG ByteCount;
    ULONG MdlFlags;
    PFN_NUMBER Pfn[MODEL_MDL_PAGES];
} MDL, *PMDL;
#define MmGetMdlByteCount(m) ((m)->ByteCount)
#define MmGetMdlVirtualAddress(m) ((PVOID)((char *)(m)->StartVa + (m)->ByteOffset))
#define MmGetMdlPfnArray(m) ((m)->Pfn)

/* d3dkmddi.h (WDK 26100), the operation codes and the parts of
 * DXGKARG_BUILDPAGINGBUFFER the code reads, by the WDK's field names. */
typedef enum _DXGK_BUILDPAGINGBUFFER_OPERATION {
    DXGK_OPERATION_TRANSFER = 0, DXGK_OPERATION_FILL = 1, DXGK_OPERATION_DISCARD_CONTENT = 2,
    DXGK_OPERATION_READ_PHYSICAL = 3, DXGK_OPERATION_WRITE_PHYSICAL = 4,
    DXGK_OPERATION_MAP_APERTURE_SEGMENT = 5, DXGK_OPERATION_UNMAP_APERTURE_SEGMENT = 6,
    DXGK_OPERATION_SPECIAL_LOCK_TRANSFER = 7, DXGK_OPERATION_VIRTUAL_TRANSFER = 8,
    DXGK_OPERATION_VIRTUAL_FILL = 9, DXGK_OPERATION_INIT_CONTEXT_RESOURCE = 10,
    DXGK_OPERATION_UPDATE_PAGE_TABLE = 11, DXGK_OPERATION_FLUSH_TLB = 12,
    DXGK_OPERATION_UPDATE_CONTEXT_ALLOCATION = 13, DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES = 14,
    DXGK_OPERATION_NOTIFY_RESIDENCY = 15, DXGK_OPERATION_SIGNAL_MONITORED_FENCE = 16,
    DXGK_OPERATION_MAP_APERTURE_SEGMENT2 = 17, DXGK_OPERATION_NOTIFY_FENCE_RESIDENCY = 18,
    DXGK_OPERATION_MAP_MMU = 19, DXGK_OPERATION_UNMAP_MMU = 20,
    DXGK_OPERATION_NOTIFY_RESIDENCY2 = 21, DXGK_OPERATION_NOTIFY_ALLOC = 22
} DXGK_BUILDPAGINGBUFFER_OPERATION;
/* d3dkmddi.h 2055-2060 */
typedef enum _DXGK_PAGETABLEUPDATEMODE {
    DXGK_PAGETABLEUPDATE_CPU_VIRTUAL, DXGK_PAGETABLEUPDATE_GPU_VIRTUAL, DXGK_PAGETABLEUPDATE_GPU_PHYSICAL
} DXGK_PAGETABLEUPDATEMODE;
typedef struct { UINT SegmentId; UINT Padding; UINT64 SegmentOffset; } D3DGPU_PHYSICAL_ADDRESS;
/* d3dkmddi.h 4662-4673 */
typedef struct _DXGK_MAPAPERTUREFLAGS { union { struct { UINT CacheCoherent : 1; UINT Reserved : 31; }; UINT Value; }; }
    DXGK_MAPAPERTUREFLAGS;
/* d3dkmddi.h 2081-2095, at the interface version this driver builds (below WDDM 3.1: no NativeFence) */
typedef struct _DXGK_UPDATEPAGETABLEFLAGS {
    UINT Repeat : 1; UINT InitialUpdate : 1; UINT NotifyEviction : 1; UINT Use64KBPages : 1; UINT Reserved : 28;
} DXGK_UPDATEPAGETABLEFLAGS;
typedef UINT64 D3DGPU_VIRTUAL_ADDRESS;
/* DXGK_PTE (d3dkmddi.h): 19 flag bits, then the page number. */
typedef struct _DXGK_PTE {
    union {
        struct {
            ULONGLONG Valid : 1, Zero : 1, CacheCoherent : 1, ReadOnly : 1, NoExecute : 1, Segment : 5,
                LargePage : 1, PhysicalAdapterIndex : 6, PageTablePageSize : 2, SystemReserved0 : 1,
                Reserved : 44;
        };
        ULONGLONG Flags;
    };
    union { ULONGLONG PageAddress; ULONGLONG PageTableAddress; };
} DXGK_PTE;
typedef struct {
    HANDLE hDevice, hAllocation; UINT SegmentId; SIZE_T OffsetInPages, NumberOfPages;
    PMDL pMdl; DXGK_MAPAPERTUREFLAGS Flags; ULONG MdlOffset;
} DXGK_BUILDPAGINGBUFFER_MAPAPERTURESEGMENT;
typedef struct {
    HANDLE hDevice, hAllocation; UINT SegmentId; SIZE_T OffsetInPages, NumberOfPages;
    PHYSICAL_ADDRESS DummyPage;
} DXGK_BUILDPAGINGBUFFER_UNMAPAPERTURESEGMENT;
/* d3dkmddi.h 2062-2070 */
typedef struct _DXGK_PAGETABLEUPDATEADDRESS {
    union { PVOID CpuVirtual; D3DGPU_PHYSICAL_ADDRESS GpuPhysical; D3DGPU_VIRTUAL_ADDRESS GpuVirtual; };
} DXGK_PAGETABLEUPDATEADDRESS;
/* d3dkmddi.h 4693-4709, in the header's order */
typedef struct _DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE {
    UINT PageTableLevel; HANDLE hAllocation; DXGK_PAGETABLEUPDATEADDRESS PageTableAddress;
    DXGK_PTE *pPageTableEntries; UINT StartIndex; UINT NumPageTableEntries; UINT Reserved0;
    DXGK_UPDATEPAGETABLEFLAGS Flags; UINT64 DriverProtection; UINT64 AllocationOffsetInBytes; HANDLE hProcess;
    DXGK_PAGETABLEUPDATEMODE UpdateMode; DXGK_PTE *pPageTableEntries64KB; D3DGPU_VIRTUAL_ADDRESS FirstPteVirtualAddress;
} DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE;
/* d3dkmddi.h 4685-4691 */
typedef struct _DXGK_BUILDPAGINGBUFFER_FLUSHTLB {
    D3DGPU_PHYSICAL_ADDRESS RootPageTableAddress; HANDLE hProcess;
    D3DGPU_VIRTUAL_ADDRESS StartVirtualAddress; D3DGPU_VIRTUAL_ADDRESS EndVirtualAddress;
} DXGK_BUILDPAGINGBUFFER_FLUSHTLB;
/* d3dkmddi.h (WDK 26100.6584), in the header's order. */
typedef struct {
    HANDLE hAllocation; UINT64 AllocationOffsetInBytes; UINT64 FillSizeInBytes; UINT FillPattern;
    D3DGPU_VIRTUAL_ADDRESS DestinationVirtualAddress;
} DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL;
typedef enum {
    DXGK_MEMORY_TRANSFER_LOCAL_TO_SYSTEM = 0, DXGK_MEMORY_TRANSFER_SYSTEM_TO_LOCAL = 1,
    DXGK_MEMORY_TRANSFER_LOCAL_TO_LOCAL = 2
} DXGK_MEMORY_TRANSFER_DIRECTION;
typedef struct { union { struct { UINT Src64KBPages : 1, Dst64KBPages : 1, Reserved : 30; }; UINT Flags; }; }
    DXGK_TRANSFERVIRTUALFLAGS;
typedef struct {
    HANDLE hAllocation; UINT64 AllocationOffsetInBytes; UINT64 TransferSizeInBytes;
    D3DGPU_VIRTUAL_ADDRESS SourceVirtualAddress, DestinationVirtualAddress, SourcePageTable;
    DXGK_MEMORY_TRANSFER_DIRECTION TransferDirection; DXGK_TRANSFERVIRTUALFLAGS Flags;
    D3DGPU_VIRTUAL_ADDRESS DestinationPageTable;
} DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL;
/* d3dkmddi.h 4676-4683, 4765-4769 */
typedef struct _DXGK_BUILDPAGINGBUFFER_COPY_RANGE {
    UINT NumPageTableEntries; D3DGPU_VIRTUAL_ADDRESS SrcPageTableAddress; D3DGPU_VIRTUAL_ADDRESS DstPageTableAddress;
    UINT SrcStartPteIndex; UINT DstStartPteIndex;
} DXGK_BUILDPAGINGBUFFER_COPY_RANGE;
typedef struct _DXGK_BUILDPAGINGBUFFER_COPYPAGETABLEENTRIES {
    UINT NumRanges; DXGK_BUILDPAGINGBUFFER_COPY_RANGE *pRanges;
} DXGK_BUILDPAGINGBUFFER_COPYPAGETABLEENTRIES;
typedef struct {
    HANDLE hAllocation;
    UINT TransferOffset;
    SIZE_T TransferSize;
    struct {
        UINT SegmentId;
        union {
            LARGE_INTEGER SegmentAddress;
            PMDL pMdl;
        };
    } Source;
    struct {
        UINT SegmentId;
        union {
            LARGE_INTEGER SegmentAddress;
            PMDL pMdl;
        };
    } Destination;
    struct { UINT Value; } Flags;
    UINT MdlOffset;
} DXGK_BUILDPAGINGBUFFER_TRANSFER;
typedef struct {
    HANDLE hAllocation;
    SIZE_T FillSize;
    UINT FillPattern;
    struct {
        UINT SegmentId;
        LARGE_INTEGER SegmentAddress;
    } Destination;
} DXGK_BUILDPAGINGBUFFER_FILL;
typedef struct {
    HANDLE hAllocation;
    struct { UINT Value; } Flags;
    UINT SegmentId;
    PHYSICAL_ADDRESS SegmentAddress;
} DXGK_BUILDPAGINGBUFFER_DISCARDCONTENT;
typedef struct {
    HANDLE hAllocation;
    D3DGPU_PHYSICAL_ADDRESS PhysicalAddress;
    union {
        struct {
            UINT Resident : 1;
            UINT Reserved : 31;
        };
        UINT Value;
    };
} DXGK_BUILDPAGINGBUFFER_NOTIFYRESIDENCY;
/* d3dkmddi.h 4880-5075, in the header's order; the union carries the members the
 * paging code reads (the header's has more). */
typedef struct _DXGKARG_BUILDPAGINGBUFFER {
    VOID *pDmaBuffer;
    UINT DmaSize;
    VOID *pDmaBufferPrivateData;
    UINT DmaBufferPrivateDataSize;
    DXGK_BUILDPAGINGBUFFER_OPERATION Operation;
    UINT MultipassOffset;
    union {
        DXGK_BUILDPAGINGBUFFER_TRANSFER Transfer;
        DXGK_BUILDPAGINGBUFFER_FILL Fill;
        DXGK_BUILDPAGINGBUFFER_DISCARDCONTENT DiscardContent;
        DXGK_BUILDPAGINGBUFFER_MAPAPERTURESEGMENT MapApertureSegment;
        DXGK_BUILDPAGINGBUFFER_UNMAPAPERTURESEGMENT UnmapApertureSegment;
        DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE UpdatePageTable;
        DXGK_BUILDPAGINGBUFFER_FLUSHTLB FlushTlb;
        DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL TransferVirtual;
        DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL FillVirtual;
        DXGK_BUILDPAGINGBUFFER_COPYPAGETABLEENTRIES CopyPageTableEntries;
        DXGK_BUILDPAGINGBUFFER_NOTIFYRESIDENCY NotifyResidency;
        struct { UINT Reserved[64]; } Reserved;
    };
    HANDLE hSystemContext;
    D3DGPU_VIRTUAL_ADDRESS DmaBufferGpuVirtualAddress;
    UINT DmaBufferWriteOffset;
} DXGKARG_BUILDPAGINGBUFFER;
typedef struct { HANDLE hContext; D3DGPU_PHYSICAL_ADDRESS Address; UINT NumEntries; } DXGKARG_SETROOTPAGETABLE;

/* The portable cores the real code calls (linked, not modelled). */
#include "agxw_contract.h"
#include "agxw_diagnostics.h"
#include "agxw_paging.h"
#include "agxw_context.h"
#include "agxw_vm.h"
#include "agxw_uat_backend.h"
#include "agxw_backing_pool.h"
#include "agxw_hardware.h"
#include "agxw_memory.h"
#include "agxw_startmode.h"
#include "agxw_agx3_boot.h"
#include "agxw_direct_binding.h"
#include "agx_bo_backing.h"
#if defined(__has_include)
#if __has_include("agxw_direct_wb_marks.h")
#include "agxw_direct_wb_marks.h"
#endif
#endif

/* Constants and the two ledger types, copied by run.py from km/AppleAgxWddm.h. */
#include "gen-types.h"

typedef struct _AGXW_ADAPTER AGXW_ADAPTER, *PAGXW_ADAPTER;
typedef struct _AGXW_ALLOCATION AGXW_ALLOCATION, *PAGXW_ALLOCATION;
#ifndef __forceinline
#define __forceinline inline
#endif
/* The display's surfaces and scan-out interface (km/AppleAgxWddm.h,
 * drivers/AppleDisplay/AppleDisplayGpuInterface.h), the members the removal
 * pass reads, by their names: the third program, display-removal. */
typedef void *APPLE_DISPLAY_SCANOUT_HANDLE;
typedef struct { PVOID Context; } INTERFACE;
typedef struct _APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3 {
    INTERFACE InterfaceHeader;
    NTSTATUS (*PresentScanout)(PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle, uint32_t *OutSwapId);
    NTSTATUS (*UnmapScanout)(PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle);
    NTSTATUS (*QuerySurfaceRetired)(PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle, uint32_t *OutRetired);
} APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3;
#define AGXW_DISPLAY_SCANOUT_DIRECT_V3 1
#define APPLE_DISPLAY_COMPLETION_IBOOT_SYNC 1u
#define AGXW_DISPLAY_FLIP_SLOT_COUNT 8u
#define AGXW_DISPLAY_FLIP_READY 1
typedef struct _AGXW_DISPLAY_SCANOUT_CAPS_SHIM {
    uint32_t completion_source;
} AGXW_DISPLAY_SCANOUT_CAPS_SHIM;
typedef struct _AGXW_DISPLAY_FLIP_SLOT_SHIM {
    volatile LONG Busy;
    volatile LONG Ready;
    ULONG64 Generation;
    struct { HANDLE Allocation; } View;
    PHYSICAL_ADDRESS PrimaryAddress;
} AGXW_DISPLAY_FLIP_SLOT, *PAGXW_DISPLAY_FLIP_SLOT;
/* the flip's sidecar: the video under the desktop */
#define AGXW_DISPLAY_MPO3 2u
typedef struct _AGXW_DISPLAY_MPO_STATE_SHIM {
    ULONG Kind;
    struct { struct { HANDLE Allocation; } View; } Video;
} AGXW_DISPLAY_MPO_STATE, *PAGXW_DISPLAY_MPO_STATE;
typedef struct _AGXW_DISPLAY_PHYSICAL_REFERENCE {
    uint64_t PhysicalAddress; PVOID Allocation; uint64_t Generation; SIZE_T AperturePage; PVOID Record;
    uint8_t Fallback, Retained;
} AGXW_DISPLAY_PHYSICAL_REFERENCE, *PAGXW_DISPLAY_PHYSICAL_REFERENCE;
#define AGXW_DISPLAY_REFERENCE_APERTURE 0u
#define AGXW_DISPLAY_REFERENCE_FALLBACK 1u
#define AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT 3u
typedef struct _AGXW_DISPLAY_SCANOUT_SURFACE {
    BOOLEAN InUse, CleanupOnly;
    HANDLE Allocation;
    uint32_t Format;
    APPLE_DISPLAY_SCANOUT_HANDLE Handle;
    PAGXW_DISPLAY_PHYSICAL_REFERENCE PhysicalReferences;
    SIZE_T PhysicalReferenceCount;
} AGXW_DISPLAY_SCANOUT_SURFACE, *PAGXW_DISPLAY_SCANOUT_SURFACE;
typedef struct _AGXW_DISPLAY_PENDING_PRESENT { volatile LONG InUse; PAGXW_DISPLAY_SCANOUT_SURFACE Surface; }
    AGXW_DISPLAY_PENDING_PRESENT;
#define AGXW_DISPLAY_SCANOUT_SURFACE_COUNT 8u
typedef struct _AGXW_ALLOCATION_LEAF_TRANSACTION AGXW_ALLOCATION_LEAF_TRANSACTION, *PAGXW_ALLOCATION_LEAF_TRANSACTION;
typedef struct _AGXW_PROCESS {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    struct _AGXW_PROCESS *Next;
    ULONG DeviceReferences;
    uint64_t RootPhysicalAddress;
    ULONG RootEntries;
    ULONG NumPasid, Pasid, Flags;
    /* the dropped-update mark (AgxwProcessNoteDroppedUpdateLocked) */
    LONG G17DroppedUpdates;
    uint64_t G17FirstDropVa;
    ULONG G17FirstDropDetail, G17FirstDropOperation, G17FirstDropLevel, G17FirstDropFlags;
    /* the reserve diagnostics: the process's id, its live twins and their high-water */
    HANDLE OwnerProcessId;
    ULONG PageTableTwins, PageTableTwinHighWater;
    /* the process's never-reused ordinal (AgxwProcessOrdinalLocked) */
    ULONG64 DirectBindingGeneration;
    /* boot 2 (M3): a valid entry of this walked process changed */
    BOOLEAN WalkedChangeMarked;
} AGXW_PROCESS, *PAGXW_PROCESS;
typedef struct _AGXW_DEVICE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    uint32_t VmId;
    BOOLEAN SystemDevice, GdiDevice;
    HANDLE KmdProcess;
} AGXW_DEVICE, *PAGXW_DEVICE;

struct _AGXW_ADAPTER {
    BOOLEAN Started, Stopping, HardwarePrepared, FirmwareBooted, G17PrimaryWriteContract;
    struct agxw_start_policy StartPolicy;
    struct agxw_hardware_state HardwareState;
    struct agxw_adapter_identity Identity;
    volatile LONG TdrDmaQuiesced;
    void *Uat;
    struct agxw_uat_backend UserUat;
    struct agxw_vm_table VmTable;
    struct agxw_backing_pool_v1_partition BackingPoolPartition;
    EX_PUSH_LOCK DeviceLock;
    struct _AGXW_PROCESS *ProcessList;
    /* aperture */
    SIZE_T ApertureSegmentSize, AperturePageCount;
    PPFN_NUMBER AperturePagePfns;
    PAGXW_APERTURE_MAPPING ApertureMappings;
    ULONG ApertureMappingCapacity, ApertureMappingCount;
    uint64_t ApertureMappingGeneration;
    /* table twins */
    PAGXW_PAGE_TABLE_SHADOW PageTableShadows;
    ULONG PageTableShadowCapacity, PageTableShadowCount;
    uint64_t PageTableShadowGeneration;
    PVOID PageTableTransactionStorage;
    SIZE_T PageTableTransactionStorageSize;
    volatile LONG PageTableTransactionInUse, PageTableTransactionPrepareOrdinal, PageTableTwinReserveInUse;
    PVOID PageTableTwinReserveRecords;
    ULONG PageTableTwinReserveCapacity;
    volatile LONG PageTableTwinReserveHighWater, PageTableTwinReserveExhaustions,
        PageTableTransactionFaultAfter;
    /* the failure record and counters */
    volatile LONG PagingFailureCount, PagingFailureDetail, PagingFailureLatched,
        PagingFailureLatchedDetail, PagingFailureOperation, PagingFailureStatus, PagingPoisoned;
    volatile LONG PagingDroppedUpdates, PagingEvidencePending, PagingEvidenceFlush, PagingRevokedLeaves;
    uint64_t *ApertureRevokeFrames;
    volatile LONG PagingOwnerWaits, PagingOwnerWaitTimeouts, PagingDisplayRemovals, DisplayVsyncRefreshMilliHz,
        ApertureLedgerLongestWalk;
    /* the SetRootPageTable trace (AgxwSetRootTraceEntry/Terminal) */
    volatile LONG SetRootCalls, SetRootSuccesses, SetRootFailures, SetRootLastStage, SetRootLastDetail,
        SetRootContextLow, SetRootContextHigh, SetRootSegmentId, SetRootOffsetLow, SetRootOffsetHigh,
        SetRootNumEntries, SetRootVmId, SetRootProcessLow, SetRootProcessHigh, SetRootDesiredLow,
        SetRootDesiredHigh, SetRootCurrentLow, SetRootCurrentHigh, SetRootResolvedLow, SetRootResolvedHigh,
        SetRootHistoricalMatch, SetRootBackendResult, SetRootPlatformStatus, SetRootMapperStatus,
        SetRootContextKind, SetRootDeviceLow, SetRootDeviceHigh, SetRootDeviceFlags;
    volatile LONG PagingUpdateAllocationOffsetHigh, PagingUpdateAllocationOffsetLow,
        PagingUpdateAllocationPresent, PagingUpdateAllocationSizeHigh, PagingUpdateAllocationSizeLow,
        PagingUpdateDriverProtectionHigh, PagingUpdateDriverProtectionLow, PagingUpdateEntryCount,
        PagingUpdateFirstPteFlagsHigh, PagingUpdateFirstPteFlagsLow, PagingUpdateFirstVaHigh,
        PagingUpdateFirstVaLow, PagingUpdateFlags, PagingUpdateLevel, PagingUpdateMode,
        PagingUpdatePteAddressHigh, PagingUpdatePteAddressLow, PagingUpdateStartIndex;
    volatile LONG VaDiagByteFreeCount, VaDiagClsCompanionCount, VaDiagClsGlobalCount,
        VaDiagClsUnknownCount, VaDiagCompanionBfCount, VaDiagCompanionTokCount, VaDiagDirty,
        VaDiagFlushTlbCount, VaDiagLastBfUptFlags, VaDiagLastBfUptInfo, VaDiagLastBfUptVaHigh,
        VaDiagLastBfUptVaLow, VaDiagLastDmaSize, VaDiagLastTokUptFlags, VaDiagLastTokUptInfo,
        VaDiagLastTokUptVaHigh, VaDiagLastTokUptVaLow, VaDiagOpMapCount, VaDiagOpOtherCount,
        VaDiagOpOtherLastCode, VaDiagOpUnmapCount, VaDiagTokenCount, VaDiagUptCount,
        VaDiagUptZeroPageCount, VaDiagUptZeroPageLevel;
    volatile LONG64 LocalSegmentRangeRejects;
    /* the real UPDATE_PAGE_TABLE path (ruling 8) */
    uint64_t PagingStaging[AGXW_PAGING_MAX_STAGED_ENTRIES];
#ifdef AGXW_DIRECT_WB_MARK_WORDS
    uint64_t PagingStagingDirectWbMarks[AGXW_DIRECT_WB_MARK_WORDS];
#endif
    uint64_t UatMutationGeneration;
    ULONG AllocationShadowLookupCount;
    volatile LONG PagingSinglePageFallbacks;
    LONG PagingSinglePageFallbackFirstDetail;
    LONG PagingSinglePageFallbackFirstCount;
    LONG64 PagingSinglePageFallbackFirstVa;
    struct agxw_dxgk_pte PagingLeafSourceGroups[AGXW_PAGING_MAX_STAGED_ENTRIES * NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    struct agxw_context_table ContextTable;
    struct _AGXW_DEVICE *UserDevices[AGXW_VM_CONTEXT_COUNT];
    volatile LONG PagingUpdatePteValid, PagingUpdatePteSegment, PagingUpdatePtePageSize,
        PagingUpdateProtectionCanonicalizationReason, PagingUpdateProtectionCanonicalizationCount,
        PagingUpdateFirstPteZero, PagingUpdateFirstPteReadOnly, PagingUpdateFirstPteNoExecute,
        PagingUpdateFirstPteLargePage, PagingUpdateEffectiveDriverProtectionLow,
        PagingUpdateEffectiveDriverProtectionHigh, ZcLeaf64KValidCount, ZcLeaf4KValidCount,
        RootPublishOldRootLow, RootPublishOldRootHigh, RootPublishNewRootLow, RootPublishNewRootHigh,
        RootPublishMatchingVmCount, RootPublishFailureReason, RootPublishDeviceReferences,
        PagingRecordPersistPending, PagingSinglePageVerdict, PagingSinglePageInvalidApplies,
        PagingSinglePageEntries, PagingSinglePageApplies, PagingShadowGroups, PagingShadowFirstRecorded,
        PagingGroupsUnknownClass, PagingGroupsShadowWc, PagingGroupsShadowWb, PagingGroupsDirectWc,
        PagingGroupsDirectWb;
    LONG PagingSinglePageFirstStart, PagingSinglePageFirstCount;
    LONG64 PagingSinglePageLowVa, PagingSinglePageHighVa, PagingSinglePageFirstPfn, PagingShadowFirstVa,
        PagingShadowFirstAllocationGeneration, PagingShadowFirstProcessOrdinal;
    volatile LONG64 LocalSegmentNativeLeafPages, LocalSegmentUnexpectedShadowPages, LocalSegmentMixedNativePages;
    /* the reserve diagnostics */
    volatile LONG PageTableTwinProcessHighWater, PageTableTwinExhaustionProcessTwins;
    LONG64 PageTableTwinProcessHighWaterPid, PageTableTwinExhaustionPid, PageTableTwinExhaustionOrdinal;
    /* A13: entries a twin built from VidMm's page got invalid */
    volatile LONG PagingRebuildInvalidatedEntries;
    /* VIRTUAL_TRANSFER and VIRTUAL_FILL that left at the revoked mark or a range under revocation */
    volatile LONG PagingVirtualOpsLeft;
    /* what the shadow completion and the fallback release touch (cpu-users) */
    volatile LONG AllocationShadowStaleCopyOuts, AllocationShadowStaleLastPaLow, AllocationShadowStaleLastPaHigh,
        AllocationShadowDirtyPages, ScanoutWritebackSamplePages, ScanoutWritebackNonzeroPages,
        ScanoutWritebackByteOr, ScanoutWritebackLastPageOr, AllocationFallbackInUse;
    volatile LONG64 AllocationShadowCopyOutBytes;
    PVOID AllocationFallbackRecords;
    ULONG AllocationFallbackRecordCapacity;
    /* COPY_PAGE_TABLE_ENTRIES: entries copied, written invalid by the resolver, ranges left undone */
    volatile LONG PagingCopyEntries, PagingCopyEntriesInvalidated, PagingCopyRangesSkipped;
    /* Option A: G17 firmware-reserved contiguous local GPU pool ready flag. */
    volatile LONG BackingPoolReady;
    volatile LONG G17LocalPoolReady;
    SIZE_T UmaDedicatedVramSize;
    volatile LONG PagingTransferCount, PagingTransferLastStatus, AllocationShadowSyncFailures;
    volatile LONG64 PagingTransferBytes, LocalSegmentTransferMapCount, LocalSegmentTransferBusyRejects,
        LocalSegmentTransferInBytes, LocalSegmentTransferOutBytes;
    /* the GPU off past a class A bound: the adapter dead until reboot, and the offs made */
    volatile LONG G17GpuOff, PagingGpuOffs, PagingGpuOffFailures, PagingDeadCompletions;
    /* part 6: twins carrying COPY marks, and copied indices a rebuild wrote invalid */
    volatile LONG PagingCopyMarkedTwins, PagingCopyRebuildInvalidated;
    /* part 8: twins zeroed on reuse (InitialUpdate, claim, level) */
    volatile LONG PagingTwinReuseZeroedInitial, PagingTwinReuseZeroedOwner, PagingTwinReuseZeroedLevel;
    /* part 8: VIRTUAL ops that met a range not established, by reason */
    volatile LONG PagingVirtualNotOwned, PagingVirtualNoLeaf, PagingVirtualUnresolved, PagingVirtualZeroMarked;
    volatile LONG PagingVirtualWriteFailures, PagingVirtualNotLive;
    PVOID PagingFrameWindow[2];
    /* part 8: UPDATE refusals converted by the one exit, by class, and the last detail */
    volatile LONG PagingNotEstablished[12], PagingNotEstablishedLastDetail;
    volatile LONG VaDiagOpVirtualTransferCount, VaDiagOpVirtualFillCount;
    volatile LONG PagingSystemNotEstablished, PagingCopyHoleGpuOffs;
    volatile LONG PagingVirtualNotOwnedBy[6];
    volatile LONG PagingLedgerStampMismatches;
    volatile LONG PagingDestroyedMappedEntries, PagingDestroyedMappedPages;
    volatile LONG PagingVirtualPastAllocation, PagingVirtualPhaseMismatch, PagingVirtualOverlapZeroMarked;
    volatile LONG PagingUnmapHandleMismatches;
    volatile LONG PagingMapDeadEntriesUnmapped;
    volatile LONG PagingMapDestroyPendingUnmapped;
    /* boot 2 (M3): changes of a walked process's valid entries, in all and by
     * kind (revoke, update, drop, copy), submits refused while that mark
     * stands, the walked waits (requests, the longest in ms, the GPU offs past
     * the bound), and the end-of-change invalidates */
    volatile LONG PagingWalkedChanges, PagingWalkedChangeKind[4], PagingWalkedMarkRefusals;
    volatile LONG PagingWalkedWaits, PagingWalkedWaitLongestMs, PagingWalkedWaitOffs, PagingChangeFlushes;
    /* boot 2 (M4): entries naming a reclaimed twin written invalid before it was freed */
    volatile LONG PagingReclaimNamesInvalidated;
    /* boot 2 (item 20): the latched record's process: its owner pid and create flags */
    volatile LONG PagingFailureLatchedProcessId, PagingFailureLatchedProcessFlags;
    /* boot 2 (C2): unowned twins refused as table frames under a process's directory */
    volatile LONG PagingUnownedTwinRefused;
    /* boot 2 (C2 round 3): table pointers refused by reason (another owner, wrong level, a root), the doors'
     * census by form (segment 0 created, segment 0 found, aperture found), B's un-named entries at a claim
     * and at a level change, and the release's un-named entries (another client's: the anomaly; the
     * paging process's) */
    volatile LONG PagingTableRefusedOwner, PagingTableRefusedLevel, PagingTableRefusedRoot;
    volatile LONG PagingDoorSeg0Created, PagingDoorSeg0Found, PagingDoorApertureFound;
    volatile LONG PagingUnnamedClaim, PagingUnnamedLevel, PagingReleaseClientNamed, PagingReleaseSystemUnnamed;
    /* the range an unmap revoked for the display (AgxwDisplayRevokeApertureRangeLocked) */
    SIZE_T DisplayRevokeFirstPage, DisplayRevokePages;
    volatile LONG DisplayRevokeActive;
    /* the display's removal (the display-removal program) */
    AGXW_DISPLAY_SCANOUT_SURFACE DisplayScanoutSurfaces[AGXW_DISPLAY_SCANOUT_SURFACE_COUNT];
    struct { ULONG Unused[16]; } DisplaySurfaceColorCache[AGXW_DISPLAY_SCANOUT_SURFACE_COUNT];
    AGXW_DISPLAY_PENDING_PRESENT DisplayPendingPresent;
    PAGXW_DISPLAY_SCANOUT_SURFACE DisplayCurrentScanoutSurface;
    APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3 DisplayScanoutInterface;
    AGXW_DISPLAY_SCANOUT_CAPS_SHIM DisplayScanoutCaps;
    volatile LONG DisplayScanoutMode, DisplayPresentSubmitting;
    KEVENT DisplayApertureRemovalEvent;
    PVOID volatile DisplayRevokeAllocation;
    HANDLE DisplayResyncAllocation;
    volatile LONG64 DisplayResyncAddress;
    HANDLE DisplayBltFlipPendingAllocation;
    volatile LONG64 DisplayBltFlipPendingAddress;
    volatile LONG64 DisplayFlipCompletedGeneration;
    AGXW_DISPLAY_FLIP_SLOT DisplayFlipSlots[AGXW_DISPLAY_FLIP_SLOT_COUNT];
    AGXW_DISPLAY_MPO_STATE DisplayMpoFlipStates[AGXW_DISPLAY_FLIP_SLOT_COUNT];
    struct { PAGXW_DISPLAY_SCANOUT_SURFACE Surface; } VideoPlane;
    volatile LONG DisplayApertureRemovalRequested, DisplayApertureRemovalState, DisplayPathLost,
        DisplayRemovalFailureStatus;
    volatile LONG64 DisplayRemovalFailureSurface;
    /* Table pages kept per VA range (FAILURE-MODES-keep-table-pages.md). */
    volatile LONG TunableKeepTablePages, KeptTableMoves, KeptTableSkips, KeptTableLosses;
};

/* What the paging code calls in other kernel files: model.c (the stand-in). */
NTSTATUS AgxwStandardBackingMutationReadyLocked(PAGXW_ADAPTER Adapter, HANDLE Handle);
BOOLEAN AgxwGetAllocationPagingPlan(PAGXW_ADAPTER Adapter, HANDLE Handle,
                                    struct agxw_allocation_plan *Plan);
BOOLEAN AgxwUsesAgx3Backend(const AGXW_ADAPTER *Adapter);
static inline BOOLEAN AgxwG17LocalPoolReady(const AGXW_ADAPTER *Adapter)
{
    return Adapter != NULL && AgxwUsesAgx3Backend(Adapter) &&
           InterlockedCompareExchange((volatile LONG *)&Adapter->G17LocalPoolReady, 0, 0) != 0 &&
           Adapter->BackingPoolPartition.vidmm_local_size != 0u;
}
BOOLEAN AgxwDiagnosticsCountersEnabled(const AGXW_ADAPTER *Adapter);
static inline VOID AgxwDisplaySetAllocationScanoutActive(
    PAGXW_ADAPTER Adapter, HANDLE AllocationHandle, BOOLEAN Active)
{ (void)Adapter; (void)AllocationHandle; (void)Active; }
VOID AgxwVaDiagFlushIfDirty(PAGXW_ADAPTER Adapter, ULONG Kind);
VOID AgxwCompletionNotePagingActivity(PAGXW_ADAPTER Adapter);
/* The paging model has no live G17 render journal. */
static inline VOID AgxwG17TraceLeafEdit(PAGXW_ADAPTER a, PAGXW_PAGE_TABLE_SHADOW t, uint64_t va,
    ULONG n, UCHAR op, UCHAR flags, const uint64_t *entries, ULONG first, ULONG skip)
{ (void)a; (void)t; (void)va; (void)n; (void)op; (void)flags; (void)entries; (void)first; (void)skip; }
VOID AgxwG17RenderJournalRawTablePage(PAGXW_ADAPTER Adapter, ULONG Where, uint64_t Physical);
NTSTATUS AgxwAcquireAllocationShadowSubmission(PAGXW_ADAPTER Adapter);
VOID AgxwReleaseAllocationShadowSubmission(PAGXW_ADAPTER Adapter);
NTSTATUS AgxwMemoryPagingTransferLocked(PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args);
NTSTATUS AgxwMemoryPagingFillLocked(PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args);
NTSTATUS AgxwMemoryPagingDiscardContentLocked(PAGXW_ADAPTER Adapter, const DXGKARG_BUILDPAGINGBUFFER *Args);
NTSTATUS AgxwMemoryPagingTransferVirtualLocked(PAGXW_ADAPTER Adapter, HANDLE Process, uint32_t VmId,
                                               const DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL *T);
NTSTATUS AgxwMemoryPagingFrameCopyLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t DestinationPhysical,
                                         uint64_t SourcePhysical, SIZE_T Offset, SIZE_T Bytes);
NTSTATUS AgxwMemoryPagingFrameFillLocked(PAGXW_ADAPTER Adapter, HANDLE Allocation, uint64_t DestinationPhysical,
                                         SIZE_T Offset, SIZE_T Bytes, UINT Pattern, uint64_t PatternPhase);
BOOLEAN AgxwAllocationBackingRevokedLocked(PAGXW_ADAPTER Adapter, HANDLE Handle);
NTSTATUS AgxwMemoryPagingFillVirtualLocked(PAGXW_ADAPTER Adapter, HANDLE Process,
                                           const DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL *F);
/* ... and what SetRootPageTable, FLUSH_TLB and the rule-B note call there. */
BOOLEAN AgxwProcessHandleValid(PAGXW_ADAPTER Adapter, HANDLE ProcessHandle);
BOOLEAN AgxwStandardBackingCpuUserLocked(PAGXW_ADAPTER Adapter, HANDLE Handle);
VOID AgxwStandardBackingRevokeCpuUsersLocked(PAGXW_ADAPTER Adapter, HANDLE Handle);
VOID AgxwStandardBackingClearRevokedLocked(PAGXW_ADAPTER Adapter, HANDLE Handle);
VOID AgxwDisplayRevokeApertureRangeLocked(PAGXW_ADAPTER Adapter, SIZE_T FirstPage, SIZE_T Pages);
VOID AgxwDisplayRequestApertureRemoval(PAGXW_ADAPTER Adapter);
LONG AgxwDisplayApertureRemovalState(PAGXW_ADAPTER Adapter);
VOID AgxwDisplayEndApertureRevokeLocked(PAGXW_ADAPTER Adapter);
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID BaseAddress);
/* Time and waiting (model.c): the interrupt time in 100 ns units, and a
 * relative wait that advances it. */
ULONGLONG KeQueryInterruptTime(void);
NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, LARGE_INTEGER *Interval);
LONG AgxwProcessNoteDroppedUpdateLocked(PAGXW_ADAPTER Adapter, HANDLE Process, uint64_t Va, ULONG Detail,
                                        ULONG Operation, ULONG Level, ULONG Flags);
BOOLEAN AgxwProcessDroppedUpdatesLocked(PAGXW_ADAPTER Adapter, HANDLE Process, LONG *Count, uint64_t *FirstVa,
                                        ULONG *Detail, ULONG *Operation, ULONG *Level, ULONG *Flags);
BOOLEAN AgxwResolveSetRootContextLocked(HANDLE hContext, PAGXW_ADAPTER Adapter, uint32_t *VmId,
                                        UINT *ContextKind, PAGXW_DEVICE *Device, UINT *Detail);
NTSTATUS AgxwG17RenderSetRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Root);
VOID AgxwG17RenderNoteSetRootLocked(PAGXW_ADAPTER Adapter, ULONG Detail, LONG Status, LONG ProcessMarks,
                                    ULONG64 Value);
VOID AgxwG17RenderFlushJournal(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderNoteFlushTlb(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderFlushTlbForRootLocked(PAGXW_ADAPTER Adapter, HANDLE Process, uint64_t RootPhysical);
VOID AgxwG17RenderNotePteChangeLocked(PAGXW_ADAPTER Adapter, HANDLE Process);
VOID AgxwG17RenderNoteVmUatMutationLocked(PAGXW_ADAPTER Adapter, HANDLE Process);
BOOLEAN AgxwG17RenderHasLongComputeLocked(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderPrepareIdleWaitLocked(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderWaitIdleEvent(PAGXW_ADAPTER Adapter, LONGLONG Timeout100ns);
PVOID AgxwG17RenderPrewarmUmaChunksUnlocked(PAGXW_ADAPTER Adapter, ULONG NeededSlabs);
VOID AgxwG17RenderCommitPrewarmedUmaChunksLocked(PAGXW_ADAPTER Adapter, PVOID ChunkList);
VOID AgxwG17RenderFreePrewarmedUmaChunksUnlocked(PVOID ChunkList);
VOID AgxwG17RenderSetUmaPrewarmAllowLocked(PAGXW_ADAPTER Adapter, BOOLEAN Allow);
BOOLEAN AgxwG17RenderHasUmaPrewarmRequestLocked(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderTakeUmaPrewarmRequestLocked(PAGXW_ADAPTER Adapter, ULONG *NeededSlabsOut);
VOID AgxwDisplayWaitApertureRemoval(PAGXW_ADAPTER Adapter, LONGLONG Timeout100ns);
VOID AgxwDisplayRevokeAllocationLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle);
VOID AgxwDisplayEndAllocationRevoke(PAGXW_ADAPTER Adapter);
VOID AgxwDetachAllocationSourceAliasesByHandleLocked(PAGXW_ADAPTER Adapter, HANDLE AllocationHandle, BOOLEAN FlushDirty);
VOID AgxwShadowUatLeafRefIncLocked(PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, uint64_t Pte);
VOID AgxwShadowUatLeafRefDecDeferredLocked(PAGXW_ADAPTER Adapter, HANDLE OwnerProcess, uint64_t Pte, PVOID *DeferredHead);
VOID AgxwShadowUatLeafTransferOwnerLocked(PAGXW_ADAPTER Adapter, HANDLE OldOwner, HANDLE NewOwner,
                                          const AGXW_PAGE_TABLE_SHADOW *Shadow);
VOID AgxwShadowReleaseDeferredListLocked(PAGXW_ADAPTER Adapter, PVOID DeferredHead, BOOLEAN AllowCopyBack,
                                         BOOLEAN RequireZeroLeafRef);
ULONG AgxwCollectShadowBackingFramesForAperturePfnsLocked(PAGXW_ADAPTER Adapter, const uint64_t *SortedPfns,
                                                          ULONG PfnCount, uint64_t *OutFrames, ULONG OutCapacity,
                                                          BOOLEAN *AnyWriteInflightOut, BOOLEAN *OverflowOut);
ULONG AgxwRetireShadowsForUnmappedApertureLocked(PAGXW_ADAPTER Adapter, const uint64_t *SortedPfns, ULONG PfnCount,
                                                 uint64_t *RevokeFramesOut, ULONG RevokeFramesCapacity,
                                                 PVOID *DeferredHead, ULONG *CursorBucket,
                                                 BOOLEAN *RevokeOverflowOut);
NTSTATUS AgxwMemoryPagingMergeFillLocked(PAGXW_ADAPTER Adapter, HANDLE Handle, uint64_t Offset, uint64_t Size,
                                         BOOLEAN ToSource, BOOLEAN *Found);
VOID AgxwUatInvalidateGlobalMappings(VOID);
static inline VOID AgxwBumpUatMutationGenerationLocked(PAGXW_ADAPTER Adapter)
{
    if (Adapter != NULL) {
        uint64_t next = Adapter->UatMutationGeneration + 1u;
        Adapter->UatMutationGeneration = next != 0u ? next : 1u;
    }
}
static inline BOOLEAN AgxwNeedsUatTableClean(const AGXW_ADAPTER *Adapter)
{
    (void)Adapter;
    return FALSE;
}
static inline VOID AgxwCleanDcachePoc(const VOID *Ptr, SIZE_T Len)
{
    (void)Ptr; (void)Len;
}
NTSTATUS AgxwG17SessionGpuOffLocked(PAGXW_ADAPTER Adapter, ULONG *Step, ULONG64 *Last);
VOID AgxwG17RenderNoteDroppedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Where, LONG Status,
                                    ULONGLONG Detail, LONG AdapterCount);
NTSTATUS AgxwConfigureUserUatVmLocked(PAGXW_ADAPTER Adapter, uint32_t VmId);
uint32_t agxw_g17_ddi_drop_where(uint32_t operation, uint32_t level, uint32_t flags, uint32_t detail,
                                 uint32_t process_count);
uint64_t agxw_g17_ddi_drop_detail(uint64_t va, uint32_t count, uint64_t driver_protection, int has_allocation,
                                  int hardware_skipped, int single_page);

#ifndef DPFLTR_IHVVIDEO_ID
#define DPFLTR_IHVVIDEO_ID 0u
#endif
#ifndef DPFLTR_ERROR_LEVEL
#define DPFLTR_ERROR_LEVEL 0u
#endif
#ifndef DbgPrintEx
#define DbgPrintEx(...) ((ULONG)0)
#endif

#endif
