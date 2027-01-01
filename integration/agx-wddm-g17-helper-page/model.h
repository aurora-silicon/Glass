/* SPDX-License-Identifier: MIT
 *
 * What the driver functions under test (FAILURE-MODES.md) need around them:
 * their types reduced to the fields they read, a three-level page table in host
 * memory, a clock that moves only when the model moves it, and a GPU that
 * halts when a command is published without the shader helper page.
 *
 * With MODEL_SUBMIT, integration/agx-wddm-g17-first-command adds what the
 * submit and the job open need: its submit.h fills the MODEL_* hooks.
 */
#pragma once
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxw_vm.h"
#include "agxw_contract.h"
#include "agxw_agx3_boot.h"
#include "agxw_paging.h"
#include "agx_uat.h"

#undef TRUE
#undef FALSE
#define TRUE 1
#define FALSE 0
#define VOID void
#define _Use_decl_annotations_
#define RTL_NUMBER_OF(a) (sizeof(a) / sizeof((a)[0]))
#define MAXLONG 0x7fffffff
typedef unsigned char BOOLEAN, UCHAR, *PUCHAR;
typedef unsigned short USHORT;
typedef int32_t LONG, NTSTATUS;
typedef int64_t LONG64, LONGLONG;
typedef uint32_t ULONG, UINT;
typedef uint64_t ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef size_t SIZE_T;
typedef void *HANDLE, *PVOID;
typedef union { LONGLONG QuadPart; } LARGE_INTEGER, PHYSICAL_ADDRESS;
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000D)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5)
#define STATUS_NOT_FOUND ((NTSTATUS)0xC0000225)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3)
#define InterlockedIncrement(p) (++*(p))
#define InterlockedIncrement64(p) (++*(p))
#define InterlockedExchange(p, v) model_exchange((volatile LONG *)(p), (LONG)(v))
#define InterlockedCompareExchange(p, v, c) (*(p))
#define InterlockedOr(p, v) (*(p) |= (v))
#define KeMemoryBarrier() ((void)0)
#define KeSetEvent(e, i, w) (++*(e))
#define KeClearEvent(e) (*(e) = 0)
#define KeEnterCriticalRegion() ((void)0)
#define KeLeaveCriticalRegion() ((void)0)
#define ExAcquirePushLockExclusive(l) ((void)(l))
#define ExReleasePushLockExclusive(l) ((void)(l))
#define PASSIVE_LEVEL 0
#define KeGetCurrentIrql() PASSIVE_LEVEL
#define Executive 0
#define RtlZeroMemory(p, n) memset((void *)(p), 0, (n))
#define AGXW_UNUSED(x) ((void)(x))
#define MODEL_BAD 0xbdu /* a command whose payload starts with this is refused wherever it is checked */
static inline LONG model_exchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }

#define AGXW_G17R_PENDING_GLOBAL 256u
#define AGXW_G17R_PENDING 4u
#define AGXW_G17R_PAYLOAD_MAX 1024u
#define AGXW_G17R_SLOTS (AGXW_VM_CONTEXT_COUNT + 4u)
#define AGXW_G17R_MAX_INFLIGHT 64u
#define AGXW_G17_JOB_MAX_INFLIGHT 16u
#define AGXW_G17R_WHERE(vm, ctx, cid) ((ULONG)(((vm) & 0xffu) | (((ctx) & 0xffu) << 8) | (((cid) & 0xffffu) << 16)))
#define AGXW_PROCESS_MAGIC 0x50525841u
#ifndef MODEL_SUBMIT
#define NTASI_KMD_UAPI_CMD_RENDER 1u
#define NTASI_KMD_UAPI_CMD_COMPUTE 2u
struct agxw_g17_compute_resource_plan { int unused; };
struct agxw_g17_render_resource_plan { int unused; };
struct ntasi_kmd_uapi_cmd_header { uint32_t cmd_type, size, vdm_barrier, cdm_barrier; };
#define MODEL_JOB
#define MODEL_PROCESS
#define MODEL_VM
#define MODEL_STATE
#define MODEL_ADAPTER
#endif
#define AGXW_G17_JOB_ERR_STATE (-2)
#define AGXW_G17_JOB_ERR_FIRMWARE (-3)
#define AGXW_G17_JOB_ERR_MAPPING (-4)
#define AGXW_G17_JOB_PHASE_TA 1u
#define AGXW_G17_JOB_PHASE_COMPUTE_INSTALL 2u
#define AGXW_G17R_DROP_JOURNAL 16
#define AGXW_PAGING_EVIDENCE_PART8 1
#define AGXW_G17R_HALT_DROP 1u
#define IO_NO_INCREMENT 0

typedef struct { BOOLEAN published, moved, standard; } AGXW_PRIMARY_WRITE_SET;
struct agxw_g17_job { uint32_t faulted, inflight_phase, defer_doorbell, doorbell_pending, outer_head, graphics_ready, succeeded, generation, compute_generation; MODEL_JOB };
typedef struct _AGXW_PROCESS { ULONG Magic; HANDLE OwnerProcessId; struct _AGXW_PROCESS *Next; uint64_t RootPhysicalAddress; MODEL_PROCESS } AGXW_PROCESS, *PAGXW_PROCESS;
struct model_boot { struct { uint32_t is_g14_v27_2, is_g16x, is_g18g; } config; int running, faulted, v27; };

/* The driver's own definitions, cut from the source by run.py. */
#include "gen-types.h"

typedef struct {
    UINT Fence;
    uint32_t OwnerSlot;
    BOOLEAN FinalInSubmit, Compute;
    AGXW_PRIMARY_WRITE_SET *PrimaryWrites;
} AGXW_G17R_INFLIGHT_SLOT;
typedef struct {
    uint32_t Context;
    BOOLEAN Assigned, Published, Stale, JobBroken, Recovered, Inflight, Retained;
    BOOLEAN WindowBaseSeen, WindowBaseUsed, Redirected, HandOff;
    BOOLEAN ObjectsVerified, DriverPdeSnapValid, ContainedNoted, RanFenceValid;
    uint32_t VerifiedObjectCount, ObjectCount, InflightHead, InflightTail, InflightCount, AliasInflightCount;
    uint32_t PendingHead, PendingCount;
    AGXW_G17R_PENDING_SUBMIT *Pending;
    UINT RanFence, InflightFence;
    AGXW_G17R_INFLIGHT_SLOT InflightSlots[AGXW_G17R_MAX_INFLIGHT];
    uint64_t Root;
    HANDLE Process;
    struct agxw_g17_job *Job;
    MODEL_VM
} AGXW_G17R_VM;
typedef struct _AGXW_ADAPTER *PAGXW_ADAPTER;
typedef struct {
    PAGXW_ADAPTER Adapter;
    struct model_boot *Boot;
    uint32_t SharedContext;
    ULONG ActiveSlot, SharedJobOwner, InflightSlot, LastPublishedSlot;
    struct agxw_g17_job *SharedJob, *TaWatchJob;
    AGXW_G17R_PENDING_SUBMIT *PendingQueue;
    uint32_t PendingHead, PendingCount;
    struct agxw_vm_g17_fence_ring Fences;
    int WorkRetiredEvent, IrqProgressEvent;
    BOOLEAN LegacyGlobalLose, LastServiceDrainedPending;
    ULONG HelperHoldMs, HelperHoldSlot;
    UINT HelperHoldFence;
    ULONGLONG HelperHoldLast, HelperHoldTime;
    volatile LONG HelperHolds, HelperHoldLongestMs, HelperHoldExpired, HelperHoldLastPid;
    volatile LONG Lost, TimeoutPending, JournalDirty, FastPollNeeded, TaWatchActive, TaWatchOuterHead;
    volatile LONG ContainedCommands, ContainedLoses, ContainedLastPid, ContainedLastSite;
    volatile LONG StdPrimPipeBlocks, SameRootPipeHits, PipelineHits, ObjectsCheckSkipped, ObjectsCheckFull;
    AGXW_G17R_VM Vm[AGXW_G17R_SLOTS];
    MODEL_STATE
} AGXW_G17R_STATE;
struct _AGXW_ADAPTER {
    AGXW_G17R_STATE *Render;
    int DeviceLock;
    volatile LONG G17GpuOff, PagingWalkedWaits, PagingWalkedWaitOffs, PagingEvidencePending;
    PAGXW_PROCESS ProcessList;
    MODEL_ADAPTER
};

static inline VOID AgxwG17rReportWorkEndLocked(AGXW_G17R_STATE *St) { (void)St; }

/* The WDDM update, reduced to what the test of "takes nothing" reads. */
typedef struct { UINT Valid, Segment; uint64_t Address; } DXGK_PTE;
typedef struct { UINT Value; } MODEL_UPDATE_FLAGS;
typedef struct {
    UINT PageTableLevel, UpdateMode, StartIndex, NumPageTableEntries;
    HANDLE hProcess;
    struct { PVOID CpuVirtual; } PageTableAddress;
    DXGK_PTE *pPageTableEntries;
    MODEL_UPDATE_FLAGS Flags;
} DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE;
#define DXGK_PAGETABLEUPDATE_CPU_VIRTUAL 0u
#define DXGK_OPERATION_UPDATE_PAGE_TABLE 9u
typedef struct {
    uint64_t CanonicalPhysicalAddress;
    HANDLE OwnerProcess, RootOwner;
    volatile LONG64 *HardwareCpuAddress;
    PHYSICAL_ADDRESS HardwarePhysicalAddress;
    UCHAR TableLevel, TableUnit;
    BOOLEAN LevelRecorded, Live;
} AGXW_PAGE_TABLE_SHADOW, *PAGXW_PAGE_TABLE_SHADOW;
