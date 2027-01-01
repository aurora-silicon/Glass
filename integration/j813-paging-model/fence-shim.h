/* SPDX-License-Identifier: MIT
 *
 * The fifth program of the paging model, fence (FAILURE-MODES-178-fence.md):
 * a stand-in for dxgkrnl's scheduler side of DxgkDdiSubmitCommandVirtual,
 * DxgkDdiSubmitCommand, DxgkDdiQueryCurrentFence and DxgkCbNotifyInterrupt,
 * on the host. run.py copies the REAL code of km/AppleAgxWddmCompletion.c,
 * km/AppleAgxWddmSubmit.c and km/AppleAgxWddmUnified.c unchanged into
 * out/gen-fence.c after this header.
 * WDK names and layouts follow d3dkmddi.h (WDK 26100) where the code reads
 * them; the adapter carries only the members that code reads, by their
 * kernel names and types (km/AppleAgxWddm.h). Self-contained: it shares no
 * type with shim.h, so the paging program's adapter is left alone.
 */
#ifndef J813_FENCE_SHIM_H
#define J813_FENCE_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void VOID, *PVOID;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN, *PBOOLEAN;
typedef uint16_t USHORT;
typedef uint32_t ULONG, UINT, UINT32, *PULONG, *PUINT;
typedef int32_t LONG, NTSTATUS;
typedef int64_t LONGLONG, LONG64;
typedef uint64_t ULONG64, ULONGLONG, UINT64;
typedef size_t SIZE_T;
typedef uintptr_t ULONG_PTR, KSPIN_LOCK;
typedef void *HANDLE;
typedef UCHAR KIRQL;
typedef union _LARGE_INTEGER {
    struct { ULONG LowPart; LONG HighPart; };
    LONGLONG QuadPart;
} LARGE_INTEGER, PHYSICAL_ADDRESS;
typedef struct { int Owned; } FAST_MUTEX;
typedef struct _LIST_ENTRY { struct _LIST_ENTRY *Flink, *Blink; } LIST_ENTRY, *PLIST_ENTRY;
#define CONTAINING_RECORD(p, t, f) ((t *)((char *)(p) - offsetof(t, f)))
static inline void InitializeListHead(LIST_ENTRY *h) { h->Flink = h->Blink = h; }
static inline void InsertTailList(LIST_ENTRY *h, LIST_ENTRY *e)
{ e->Flink = h; e->Blink = h->Blink; h->Blink->Flink = e; h->Blink = e; }
static inline BOOLEAN RemoveEntryList(LIST_ENTRY *e)
{ e->Blink->Flink = e->Flink; e->Flink->Blink = e->Blink; return e->Flink == e->Blink; }
typedef uint64_t D3DGPU_VIRTUAL_ADDRESS;

#define TRUE 1
#define FALSE 0
#define CONST const
#define _Use_decl_annotations_
#define _Inout_
#define _In_
#define _In_opt_
#define _Out_
#define _Out_opt_
#define __forceinline inline
#define FIELD_OFFSET(t, f) ((LONG)offsetof(t, f))
#define RTL_SIZEOF_THROUGH_FIELD(t, f) (offsetof(t, f) + sizeof(((t *)0)->f))
#define RtlZeroMemory(d, n) memset((d), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))

#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#define STATUS_PENDING ((NTSTATUS)0x00000103L)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011L)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3L)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184L)
#define STATUS_DEVICE_PROTOCOL_ERROR ((NTSTATUS)0xC0000186L)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xC0000483L)
#define STATUS_INVALID_HANDLE ((NTSTATUS)0xC0000008L)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xC0000022L)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009AL)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xC000009CL)
#define STATUS_INTEGER_OVERFLOW ((NTSTATUS)0xC0000095L)
#define STATUS_INVALID_ADDRESS ((NTSTATUS)0xC0000141L)
#define STATUS_REVISION_MISMATCH ((NTSTATUS)0xC0000059L)
#define STATUS_RETRY ((NTSTATUS)0xC000022DL)
#define STATUS_WORKING_SET_QUOTA ((NTSTATUS)0xC00000A1L)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5L)
#define STATUS_NOT_FOUND ((NTSTATUS)0xC0000225L)
#define STATUS_TIMEOUT ((NTSTATUS)0x00000102L)
#define STATUS_CANCELLED ((NTSTATUS)0xC0000120L)
#define STATUS_DEVICE_REMOVED ((NTSTATUS)0xC00002B6L)
#define AGXW_SYNC_DEFAULT_MSG ((ULONG)0xFFFFFFFEu)
#define MAXLONG 0x7fffffffL
#define MAXULONG 0xffffffffUL
#ifndef AGXW_PROCESS_MAGIC
#define AGXW_PROCESS_MAGIC 0x50525847u
#endif
#ifndef KeMemoryBarrier
#define KeMemoryBarrier() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif
static inline ULONG ReadULongAcquire(const volatile ULONG *p) { return *p; }
static inline LONG InterlockedAnd(volatile LONG *p, LONG v) { LONG o = *p; *p = o & v; return o; }

/* IRQLs. MODEL_DIRQL is what DxgkCbSynchronizeExecution runs its routine at. */
#define PASSIVE_LEVEL 0
#define APC_LEVEL 1
#define DISPATCH_LEVEL 2
#define MODEL_DIRQL 9
extern KIRQL model_irql;
#define KeGetCurrentIrql() (model_irql)

/* Single-threaded host: the interlocked operations are plain. */
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{ LONG o = *p; if (o == c) *p = v; return o; }
static inline LONG InterlockedIncrement(volatile LONG *p) { return ++*p; }
static inline LONG InterlockedDecrement(volatile LONG *p) { return --*p; }
static inline LONG InterlockedExchangeAdd(volatile LONG *p, LONG v) { LONG o = *p; *p = o + v; return o; }
static inline LONG64 InterlockedIncrement64(volatile LONG64 *p) { return ++*p; }
static inline LONG64 InterlockedExchange64(volatile LONG64 *p, LONG64 v) { LONG64 o = *p; *p = v; return o; }
static inline LONG64 InterlockedExchangeAdd64(volatile LONG64 *p, LONG64 v) { LONG64 o = *p; *p = o + v; return o; }
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *p, LONG64 v, LONG64 c)
{ LONG64 o = *p; if (o == c) *p = v; return o; }

/* The model traps a spin lock taken above DISPATCH_LEVEL (fence-model.c). */
VOID KeAcquireSpinLock(KSPIN_LOCK *Lock, KIRQL *OldIrql);
VOID KeReleaseSpinLock(KSPIN_LOCK *Lock, KIRQL OldIrql);
BOOLEAN ExTryToAcquireFastMutex(FAST_MUTEX *Mutex);
VOID ExReleaseFastMutex(FAST_MUTEX *Mutex);
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *Frequency);
typedef struct { int Unused; } KTIMER, KDPC;
typedef struct _EX_TIMER *PEX_TIMER;
typedef struct _EXT_SET_PARAMETERS { ULONG Version; ULONG Reserved; LONGLONG NoWakeTolerance; } EXT_SET_PARAMETERS, *PEXT_SET_PARAMETERS;
static inline VOID ExInitializeSetTimerParameters(PEXT_SET_PARAMETERS p) { if (p) memset(p, 0, sizeof(*p)); }
static inline BOOLEAN ExSetTimer(PEX_TIMER t, LONGLONG due, LONGLONG period, PEXT_SET_PARAMETERS p)
{ (void)t; (void)due; (void)period; (void)p; return TRUE; }
/* The model counts every arm of the deferred completion timer. */
BOOLEAN KeSetTimer(KTIMER *Timer, LARGE_INTEGER DueTime, KDPC *Dpc);

/* d3dkmddi.h: the interrupt types and the parts of DXGKARGCB_NOTIFY_INTERRUPT_DATA the code writes. */
typedef enum _DXGK_INTERRUPT_TYPE {
    DXGK_INTERRUPT_DMA_COMPLETED = 1,
    DXGK_INTERRUPT_DMA_PREEMPTED = 2,
    DXGK_INTERRUPT_DMA_FAULTED = 4,
    DXGK_INTERRUPT_DMA_PAGE_FAULTED = 9
} DXGK_INTERRUPT_TYPE;
typedef enum _DXGK_RENDER_PIPELINE_STAGE { DXGK_RENDER_PIPELINE_STAGE_UNKNOWN = 0 } DXGK_RENDER_PIPELINE_STAGE;
#define DXGK_PRIMITIVE_API_SEQUENCE_NUMBER_UNKNOWN UINT64_MAX
#define DXGK_BIND_TABLE_ENTRY_UNKNOWN UINT32_MAX
#define DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED 0x2u
#define D3DGPU_NULL 0u
typedef struct _DXGK_FAULT_ERROR_CODE {
    UINT IsDeviceSpecificCodeReservedBit : 1;
    UINT DeviceSpecificCode : 31;
} DXGK_FAULT_ERROR_CODE;
typedef struct _DXGKARGCB_NOTIFY_INTERRUPT_DATA {
    DXGK_INTERRUPT_TYPE InterruptType;
    union {
        struct { UINT SubmissionFenceId; UINT NodeOrdinal; UINT EngineOrdinal; } DmaCompleted;
        struct { UINT PreemptionFenceId; UINT LastCompletedFenceId; UINT NodeOrdinal; UINT EngineOrdinal; }
            DmaPreempted;
        struct {
            UINT FaultedFenceId;
            UINT64 FaultedPrimitiveAPISequenceNumber;
            DXGK_RENDER_PIPELINE_STAGE FaultedPipelineStage;
            UINT FaultedBindTableEntry;
            UINT PageFaultFlags;
            DXGK_FAULT_ERROR_CODE FaultErrorCode;
            D3DGPU_VIRTUAL_ADDRESS FaultedVirtualAddress;
            UINT NodeOrdinal;
            UINT EngineOrdinal;
            UINT PageTableLevel;
            HANDLE FaultedProcessHandle;
        } DmaPageFaulted;
    };
} DXGKARGCB_NOTIFY_INTERRUPT_DATA;

typedef BOOLEAN (*PKSYNCHRONIZE_ROUTINE)(PVOID Context);
typedef VOID (*PDXGKCB_NOTIFY_INTERRUPT)(HANDLE DeviceHandle, DXGKARGCB_NOTIFY_INTERRUPT_DATA *Data);
typedef NTSTATUS (*PDXGKCB_SYNCHRONIZE_EXECUTION)(HANDLE DeviceHandle, PKSYNCHRONIZE_ROUTINE Routine,
                                                   PVOID Context, ULONG MessageNumber, PBOOLEAN ReturnValue);
/* The interface's order as d3dkmddi.h has it for the two members: SynchronizeExecution first. */
typedef struct _DXGKRNL_INTERFACE {
    ULONG Size;
    ULONG Version;
    HANDLE DeviceHandle;
    PVOID Reserved0[6];
    PDXGKCB_SYNCHRONIZE_EXECUTION DxgkCbSynchronizeExecution;
    PVOID Reserved1[16];
    PDXGKCB_NOTIFY_INTERRUPT DxgkCbNotifyInterrupt;
    PVOID Reserved2[8];
} DXGKRNL_INTERFACE;

typedef struct _DXGKARG_QUERYCURRENTFENCE {
    UINT NodeOrdinal;
    UINT EngineOrdinal;
    UINT CurrentFence;
} DXGKARG_QUERYCURRENTFENCE;

/* DXGK_SUBMITCOMMANDFLAGS, WDDM 2.2 layout (core/agxw_submit.h AGXW_SUBMIT_FLAG_*). */
typedef struct _DXGK_SUBMITCOMMANDFLAGS {
    union {
        struct {
            UINT Paging : 1;
            UINT Present : 1;
            UINT RedirectedPresent : 1;
            UINT NullRendering : 1;
            UINT Flip : 1;
            UINT FlipWithNoWait : 1;
            UINT ContextSwitch : 1;
            UINT Resubmission : 1;
            UINT VirtualMachineData : 1;
            UINT Reserved : 23;
        };
        UINT Value;
    };
} DXGK_SUBMITCOMMANDFLAGS;
typedef struct _DXGKARG_SUBMITCOMMANDVIRTUAL {
    HANDLE hContext;
    D3DGPU_VIRTUAL_ADDRESS DmaBufferVirtualAddress;
    UINT DmaBufferSize;
    PVOID pDmaBufferPrivateData;
    UINT DmaBufferPrivateDataSize;
    UINT DmaBufferUmdPrivateDataSize;
    UINT SubmissionFenceId;
    DXGK_SUBMITCOMMANDFLAGS Flags;
    UINT NodeOrdinal;
    UINT EngineOrdinal;
} DXGKARG_SUBMITCOMMANDVIRTUAL;
typedef struct _DXGKARG_SUBMITCOMMAND {
    HANDLE hContext;
    D3DGPU_VIRTUAL_ADDRESS DmaBufferVirtualAddress;
    PHYSICAL_ADDRESS DmaBufferPhysicalAddress;
    UINT DmaBufferSize;
    UINT DmaBufferSegmentId;
    UINT DmaBufferSubmissionStartOffset;
    UINT DmaBufferSubmissionEndOffset;
    UINT DmaBufferPrivateDataSize;
    UINT DmaBufferPrivateDataSubmissionStartOffset;
    UINT DmaBufferPrivateDataSubmissionEndOffset;
    UINT SubmissionFenceId;
    UINT NodeOrdinal;
    UINT EngineOrdinal;
    DXGK_SUBMITCOMMANDFLAGS Flags;
} DXGKARG_SUBMITCOMMAND;

/* The real cores: the scheduler terminal encoding and preempt state machine,
 * the completion notification, the submit flag bits, the DDI journal's codes. */
#include "agxw_scheduler_notification.h"
#include "agxw_completion.h"
#include "agxw_submit.h"
#include "agxw_agx3_boot.h"
#include "agxw_boot_common.h"
#include "agxw_dma_copy.h"
#include "agxw_profile.h"
#include "agxw_context.h"
#include "agxw_unified_noprod.h"
#include "agxw_unified_admission.h"
static inline BOOLEAN AgxwNodeIsAuxiliary(UINT NodeOrdinal)
{
    return NodeOrdinal >= 1u && NodeOrdinal < AGXW_NODE_COUNT;
}
typedef struct _DXGK_CONTEXTINFO { UINT DmaBufferPrivateDataSize; } DXGK_CONTEXTINFO;

/* Constants run.py did not find in km/AppleAgxWddm.h (an older tree): the
 * cases then compile and report FAIL. The values are the header's. */
#ifndef AGXW_REFUSED_FENCE_SLOTS
#define AGXW_REFUSED_FENCE_SLOTS 32u
#endif
#ifndef AGXW_SUBMIT_FENCE_VALID
#define AGXW_SUBMIT_FENCE_VALID ((LONG64)1 << 32)
#endif
#ifndef AGXW_REFUSED_FENCE_JOURNAL_QUEUED
#define AGXW_REFUSED_FENCE_JOURNAL_QUEUED 0x10
#define AGXW_REFUSED_FENCE_JOURNAL_COMPLETED 0x11
#define AGXW_REFUSED_FENCE_JOURNAL_REPEATED 0x12
#define AGXW_REFUSED_FENCE_JOURNAL_OVERFLOW 0x13
#endif
#ifndef AGXW_REFUSED_FENCE_JOURNAL_SILENCED
#define AGXW_REFUSED_FENCE_JOURNAL_SILENCED 0x14
#endif
#ifndef AGXW_REFUSED_FENCE_JOURNAL_OUT_OF_ORDER
#define AGXW_REFUSED_FENCE_JOURNAL_OUT_OF_ORDER 0x15
#endif
#ifndef AGXW_REFUSED_FENCE_JOURNAL_FIRST
#define AGXW_REFUSED_FENCE_JOURNAL_FIRST 16u
#endif

/* Boot 2's lost program (FAILURE-MODES-boot2-fence.md item 4): DeviceLock's type. */
typedef struct { volatile LONG Held; } EX_PUSH_LOCK;

typedef struct _AGXW_ADAPTER AGXW_ADAPTER, *PAGXW_ADAPTER;
/* Boot 2's lost program: the context's device, for the binds-dropped check. */
typedef struct _AGXW_PROCESS {
    ULONG Magic;
    AGXW_ADAPTER *Adapter;
    HANDLE OwnerProcessId;
    ULONG Flags;
    ULONG NonPrimaryShadowUatLeafCount;
} AGXW_PROCESS, *PAGXW_PROCESS;
typedef struct _AGXW_DEVICE { HANDLE KmdProcess; } AGXW_DEVICE;
typedef struct _AGXW_CONTEXT { UINT ContextId; AGXW_DEVICE *Device; ULONG64 Generation; } AGXW_CONTEXT, *PAGXW_CONTEXT;
struct _AGXW_ADAPTER {
    BOOLEAN Started, Stopping, PnpRetainedStop, DisplayStarted;
    struct agxw_adapter_identity Identity;
    struct agxw_context_table ContextTable;
    volatile LONG J813SyncProbed;
    ULONG J813SyncMessageNumber;
    uint64_t AllocationShadowActiveCopyEpoch;
    ULONG ShadowCopyInQueueCount;
    volatile LONG64 ShadowCopyInQueuedPages;
    /* Telemetry counters read by AgxwG17RenderFlushJournal. */
    SIZE_T ApertureSegmentSize;
    ULONG CpuAuthShadowPageCount;
    volatile LONG64 DirectWbCleanCalls, DirectWbCleanPages;
    volatile LONG DisplayNonPrimaryScanoutCount;
    volatile LONG64 G17LastIrqQpc;
    volatile LONG HardwareCompletionPollTimerArmed;
    ULONG J813InterruptLevel[2], J813InterruptVector[2], J813SyncProbeIrqlMask;
    volatile LONG J813IsrIrqlMask;
    volatile LONG MpoCheckCount, MpoCheckLastReject, MpoCheckSupportedCount, MpoSetAddressCount;
    volatile LONG PagingGroupsDirectWb, ShadowCopyLastPid, TunableScanoutPrimaryOnly, UnattributedShadowUatLeaves;
    volatile LONG64 ShadowCopyInBatchFallbacks, ShadowCopyInCpuAuthPages, ShadowCopyInFlushes;
    volatile LONG64 ShadowCopyInSyncExplicitHits, ShadowCopyReadRangePages, ShadowCopyVdmPages;
    volatile LONG64 ShadowCopyWbFlushes, ShadowCopyWbPages, ShadowCopyWcFlushes, ShadowCopyWcPages;
    volatile LONG64 SubmitSyncCount, SubmitSyncTotalUs;
    /* The submit path's adapter gate (Inner) and argument checks. */
    volatile LONG PagingPoisoned;
    BOOLEAN HardwarePrepared, FirmwareBooted, ResourceContractValid, ContextBackendInstalled;
    DXGK_CONTEXTINFO ContextInfoTemplate;
    BOOLEAN G17PrimaryWriteContract;
    /* The no-producer refusal (J813.c). */
    BOOLEAN J813NoGpuProducer, J813FirstDrawLift;
    volatile LONG J813NoProducerRefused[AGXW_UNIFIED_NP_KINDS];
    /* The deferred completion timer (AgxwCompletionArmDeferredInternal). */
    KTIMER SchedulerCompletionTimer;
    KDPC SchedulerCompletionTimerDpc;
    PEX_TIMER SchedulerCompletionExTimer;
    volatile LONG SchedulerCompletionTimerArmed;
    ULONG DxgkInterfaceSize;
    DXGKRNL_INTERFACE DxgkInterface;
    FAST_MUTEX DxgkInterruptSynchronizeMutex;
    volatile LONG DxgkInterruptSynchronizeOwner;
    volatile LONG LastCompletedFence;
    /* Submit-to-completion latency (AgxwCompletionNoteTerminalLatency). */
    volatile LONG SubmitLatencyStampFence[AGXW_SUBMIT_LATENCY_SLOTS];
    volatile LONG64 SubmitLatencyStampQpc[AGXW_SUBMIT_LATENCY_SLOTS];
    volatile LONG64 SubmitToCompletionUnmatched, SubmitToCompletionTicks, SubmitToCompletionCount,
        SubmitToCompletionMaxTicks;
    /* AgxwCompletionNotifySchedulerEx's mirrors. */
    volatile LONG CompletionNotifyCount, CompletionFaultReports, CompletionFirstFaultFence,
        CompletionFirstFaultReason, CompletionNotifySucceeded, CompletionNotifyFault, CompletionNotifyFence,
        CompletionNotifyInterruptType, CompletionNotifyPageFaultFlags, CompletionNotifyStatus;
    volatile LONG VaDiagQcfCount, VaDiagDirty, CompletionPoisoned, MailboxPoisoned;
    volatile LONG ResubmissionCompletedCount, ResubmissionLastFence, PreemptTransactionInvariantFailures;
    /* DxgkDdiSubmitCommand's census. */
    volatile LONG SubmitStopping, SubmitInFlight;
    LONG PriorEventRetirementEvent;
    volatile LONG LegacySubmitDiagEntryCount, LegacySubmitDiagFlags, LegacySubmitDiagNode, LegacySubmitDiagEngine,
        LegacySubmitDiagSegment, LegacySubmitDiagDmaSize, LegacySubmitDiagStart, LegacySubmitDiagEnd,
        LegacySubmitDiagPrivateSize, LegacySubmitDiagPrivateStart, LegacySubmitDiagPrivateEnd,
        LegacySubmitDiagVaLow, LegacySubmitDiagVaHigh, LegacySubmitDiagPhysicalLow, LegacySubmitDiagPhysicalHigh,
        LegacySubmitDiagContextLow, LegacySubmitDiagContextHigh, LegacySubmitDiagFence;
    volatile LONG LegacyUnexpectedShapeCount, LegacyUnexpectedShapeFlags, LegacyUnexpectedShapeFence;
    /* AgxwCompletionPollWorkOutstanding's inputs. */
    volatile LONG PreemptTransactionState;
    KSPIN_LOCK LegacySchedulerLock;
    ULONG LegacySchedulerCount, PreemptNotificationCount;
    volatile LONG SchedulerDpcAckGeneration, PreemptTransactionDpcTarget, PreemptHeldSubmitCount;
    volatile LONG MailboxQuiescing, AcceptedSubmissionCount, ApplicationRingHead, ApplicationRingTail,
        FenceDependencyPendingCount;
    /* 178-fence (km/AppleAgxWddm.h, appended). */
    volatile LONG RefusedFenceCompleted;
    volatile LONG64 SubmitNewestFence;
    volatile LONG64 RefusedFences[AGXW_REFUSED_FENCE_SLOTS];
    volatile LONG RefusedFenceSeen, RefusedFenceCovered, RefusedFenceRepeated, RefusedFenceOverflow,
        RefusedFenceLast, RefusedFenceLateSilenced;
    /* Boot 2, F1 (km/AppleAgxWddm.h, appended): fences that entered older than the newest. */
    volatile LONG SubmitOutOfOrder;
    /* Boot 2's lost program: the G17 backend's lock and the GPU off's dead state. */
    EX_PUSH_LOCK DeviceLock;
    volatile LONG G17GpuOff;
    /* ... and what the journal's flush writer reads (km/AppleAgxWddmUnifiedRender.c). */
    PVOID PhysicalDeviceObject;
    volatile LONG SetRootCalls, SetRootNumEntries;
    /* 0.45.0.0 Pillar 1: G17 hardware IRQ counters for AgxwG17rWriteIrqCounts. */
    ULONG J813InterruptCount;
    volatile LONG G17IrqArmed, G17IrqInBoot, G17IrqOverflow, G17IrqMessages[2], G17IrqWakeDpc, G17IrqSilenceDiscards;
    volatile LONG IsrEntries, IsrClaims, IsrUnclaimedEntries, HardwareCompletionPollFireCount, HardwareCompletionPollArmCount;
    volatile LONG DxgkBoundaryClosed;
    /* Flips held for writes still on a software list. */
    KSPIN_LOCK FenceDependencyLock;
    volatile LONG64 DisplayFlipGeneration;
    LIST_ENTRY HeldWriteList;
};

/* The driver's own declarations the copied code calls (km/AppleAgxWddm.h);
 * fence-model.c stands in for them. */
#define AGXW_UNUSED(P) ((void)(P))
#define AGXW_DIAG_NO_POINTER(p) ((void)(p), (uint64_t)0u)
BOOLEAN AgxwUsesAgx3Backend(const AGXW_ADAPTER *Adapter);
BOOLEAN AgxwDiagnosticsCountersEnabled(const AGXW_ADAPTER *Adapter);
BOOLEAN AgxwTdrSubmitAdmissionOpen(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderWorkOutstanding(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17IrqRingHasPending(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17IrqActive(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwG17RenderNeedsFastPoll(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionWakeFromG17Irq(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderJournal(PAGXW_ADAPTER Adapter, USHORT Ddi, USHORT Reason, LONG Status, ULONG Where,
                          ULONGLONG Detail);
VOID AgxwG17RenderJournalPresentDrainRefused(PAGXW_ADAPTER Adapter, ULONG Flags, ULONG Fence);
BOOLEAN AgxwSubmitDrainGateAcquire(PAGXW_ADAPTER Adapter);
VOID AgxwSubmitDrainGateRelease(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwSubmitPreemptAdmissionAcquire(PAGXW_ADAPTER Adapter, ULONG *Epoch);
VOID AgxwSubmitPreemptAdmissionRelease(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwSubmitPreemptAdmissionIsClosed(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionRetryLegacyNotification(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionEnqueueImmediateFence(PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault);
BOOLEAN AgxwCompletionEnqueuePagingFence(PAGXW_ADAPTER Adapter, UINT SubmissionFenceId, BOOLEAN Fault);
NTSTATUS AgxwCompletionDrainApplicationRing(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionKickFenceDependencies(PAGXW_ADAPTER Adapter);
const struct agxw_hardware_profile *AgxwHardwareProfile(PAGXW_ADAPTER Adapter);
BOOLEAN AgxwIsUnifiedOwner(const AGXW_ADAPTER *Adapter);
BOOLEAN AgxwG17RenderFirstDrawPassFirst(PAGXW_ADAPTER Adapter);
VOID AgxwG17RenderJournalVersionRefused(PAGXW_ADAPTER Adapter, LONG Status, ULONG Site, ULONG Version);
BOOLEAN AgxwG17RenderVmWalkLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint32_t *Context,
                                  uint64_t *TtbatPhysical);
NTSTATUS AgxwG17RenderResolveContextLocked(PAGXW_ADAPTER Adapter, HANDLE hContext, PAGXW_CONTEXT *Context,
                                           uint32_t *VmId);
#if defined(HARNESS_SUBMIT_WAKE_TA) && HARNESS_SUBMIT_WAKE_TA
NTSTATUS AgxwG17RenderSubmitLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context, uint32_t VmId,
                                   const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                   const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                   UINT SubmissionFenceId, BOOLEAN *ArmPoll, BOOLEAN *WakeTaWatch);
#else
NTSTATUS AgxwG17RenderSubmitLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context, uint32_t VmId,
                                   const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                   const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                   UINT SubmissionFenceId, BOOLEAN *ArmPoll);
#endif
VOID AgxwG17ProbeSyncMessageLocked(PAGXW_ADAPTER Adapter);
VOID AgxwG17DiagNoteSync(ULONG Stage);
BOOLEAN AgxwG17RenderHasLiveShadowSlabs(PAGXW_ADAPTER Adapter);
NTSTATUS AgxwBeginAllocationShadowCopyEpochLocked(PAGXW_ADAPTER Adapter, uint64_t *EpochOut);
NTSTATUS AgxwEndAllocationShadowCopyEpochLocked(PAGXW_ADAPTER Adapter, uint64_t Epoch);
NTSTATUS AgxwFlushShadowCopyInQueueLocked(PAGXW_ADAPTER Adapter);
VOID AgxwDiscardShadowCopyInQueueLocked(PAGXW_ADAPTER Adapter);
NTSTATUS AgxwSyncNonPrimaryShadowRangeForGpuLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t GpuVa, uint64_t Length);
NTSTATUS AgxwVideoNodeSubmitLegacy(PAGXW_ADAPTER Adapter, CONST DXGKARG_SUBMITCOMMAND *Submit);
NTSTATUS AgxwVideoNodeSubmitVirtual(PAGXW_ADAPTER Adapter, CONST DXGKARG_SUBMITCOMMANDVIRTUAL *Submit);
UINT AgxwVideoNodeQueryCurrentFence(PAGXW_ADAPTER Adapter, UINT NodeOrdinal);
NTSTATUS AgxwG17RenderBindsDroppedLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context, uint32_t VmId,
                                         UINT SubmissionFenceId);
uint32_t agxw_boot_has_active_fans(int32_t smc_max_fan_rpm, int32_t smc_fan_rpm);
int64_t agxw_boot_thermal_cool_delay_100ns(int32_t thermal_level, int32_t die_deci_c,
                                           int32_t actual_pstate,
                                           uint32_t thermal_pstate_cap_x100,
                                           uint32_t is_m5_regionc_dvfs,
                                           uint32_t active_fans);

#endif
