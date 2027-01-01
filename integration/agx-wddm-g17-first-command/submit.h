/* SPDX-License-Identifier: MIT
 *
 * What the real submit and job open need on top of the helper-page model
 * (../agx-wddm-g17-helper-page/model.h): the real command and plan types, and
 * the fields they read, through that model's hooks.
 */
#pragma once
#define MODEL_SUBMIT
#include "kmd_uapi.h"
#include "agxw_agx3_uapi.h"
#include "agxw_agx3_compute.h"
#include "agxw_agx3_translate.h"
#include "agxw_context.h"

#define AGXW_G17R_TAG 0u
#define AGXW_G17R_PAGE 0x4000u
#define AGXW_G17R_OBJECTS 64u
#define AGXW_G17R_OBJECT_PAGES 256u
#define POOL_FLAG_NON_PAGED 0u
#define AGXW_G17_JOB_ERR_TRANSLATE (-6)
#define AGXW_G17_JOB_ERR_UNSUPPORTED (-13)
#define AGXW_G17_JOB_COMPUTE_STEP_FRAMING 14
#define AGXW_G17_JOB_COMPUTE_FRAMING_SIZE 0x6001
#define AGXW_G17_REFUSAL_SITE_SUBMIT 1u
#define AGXW_G17_REFUSAL_SITE_OPEN 2u
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xC0000483)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009A)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BB)
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define InterlockedExchangeAdd(p, v) (*(p) += (v))
#define InterlockedExchangeAdd64(p, v) (*(p) += (v))

struct agxw_g17_job_refusal { int status; };
struct agxw_g17_job_vm { struct agxw_kernel_uat_mapper *mapper; uint32_t context; uint64_t ttb0, ttb1; };
typedef struct { int unused; } AGXW_G17_POOL_COUNTERS;
struct model_device { void *KmdProcess; };
typedef struct { uint32_t ContextId, Generation; struct model_device *Device; } *PAGXW_CONTEXT;

#define MODEL_JOB \
    uint32_t published; \
    struct agxw_g17_job_refusal refusal; \
    struct { uint32_t failed_stage, allocations; uint64_t detail; } trace;
#define MODEL_PROCESS PVOID Adapter; ULONG NonPrimaryShadowUatLeafCount;
#define MODEL_VM \
    BOOLEAN Destroying, PoolsAliased; \
    ULONG Ordinal; \
    uint32_t FirstGeneration; \
    uint64_t Ttb[2], *CheckPages; \
    struct agxw_kernel_uat_mapper *Mapper; \
    struct agxw_g17_vm_object *Objects; \
    struct ntasi_agx_uat_path_snapshot *CheckJournal; \
    uint64_t EmptyRoot; \
    PUCHAR EmptyRootCpu;
#define MODEL_STATE \
    const uint8_t *GfxData; \
    int JobOps; \
    BOOLEAN PublishedJobSeen; \
    struct agxw_g17_job *ReusableJob; \
    struct agxw_g17_vm_object *SharedObjects; \
    uint32_t SharedObjectCount; \
    uint64_t *SharedCheckPages, EmptyRoot; \
    PUCHAR EmptyRootCpu; \
    struct ntasi_agx_uat_path_snapshot *SharedCheckJournal; \
    volatile LONG ShadowLive, PowerSuspended, CdmLinkSyncs, PendingQueueHits, PendingQueuePeak; \
    AGXW_G17R_PARSED_CMD ParsedCmds[AGXW_G17R_MAX_COMMANDS];
#define MODEL_ADAPTER \
    struct agxw_context_table ContextTable; \
    BOOLEAN G17PrimaryWriteContract; \
    volatile LONG PagingGroupsDirectWb, ShadowCopyLastPid; \
    ULONG ShadowCopyInQueueCount, UnattributedShadowUatLeaves; \
    uint64_t AllocationShadowActiveCopyEpoch; \
    volatile LONG64 ShadowCopyInFlushes, ShadowCopyInQueuedPages, ShadowCopyInSyncExplicitHits; \
    volatile LONG64 ShadowCopyReadRangePages, ShadowCopyVdmPages, SubmitSyncCount, SubmitSyncTotalUs;
