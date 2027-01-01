/* SPDX-License-Identifier: MIT */
/*
 * J813 G17 render-only adapter (AGXW_START_MODE_G17_RENDER, checkpoint 2b/2c):
 * the glue between dxgkrnl's GpuMmu paths and the WDK-free G17 cores.
 *
 *   CreateDevice    -> AgxwG17rVmCreate: a TTBAT slot 5..62 for the VM, never
 *                      one a retained job session still owns; a per-VM empty
 *                      upper root (ttb1).
 *   SetRootPageTable-> AgxwG17RenderSetRootLocked: TTBAT[ctx] = (VidMm's root
 *                      twin, empty root) through the boot session's handoff
 *                      lock (publish, or replace for a slot this VM owns).
 *   SubmitCommand-  -> AgxwG17RenderSubmitLocked: one drm_asahi RENDER or
 *   Virtual            COMPUTE command per DMA buffer; the VM's first render
 *                      opens a job session over a 42/42 mapper configured on
 *                      that root, then every render is agxw_g17_job_submit and
 *                      every compute agxw_g17_job_submit_compute (tag = fence),
 *                      one generation in flight per job, in fence order. A
 *                      compute is checked before it queues and refused before
 *                      the VM has a render job (FAILURE-MODES-g17-compute.md N).
 *   2 ms poll       -> AgxwG17RenderService: agxw_g17_job_service per VM in
 *                      flight; fences are reported in submission order, with
 *                      no driver lock held, through AgxwCompletionNotifyScheduler.
 *                      The oldest unreported fence is timed (A9): SERVICE /
 *                      STALL at 700 ms and 1500 ms, written before a TDR.
 *   any failure     -> terminal: the session is faulted (firmware stopped,
 *                      everything retained), the fence is reported as a page
 *                      fault and every later submit is refused (adapter lost).
 *
 * Nothing allocated here is ever freed: roots, mappers, tables, jobs and
 * shadow leases may be reachable from TTBAT or a firmware queue until reboot.
 * Every refusal and failure is journaled (AgxwDdiJournal in the driver key,
 * integration/agx-wddm-g17-render-start/decode-ddi-journal.py).
 *
 * Locking: every VM/job/fence-ring mutation runs under Adapter->DeviceLock
 * (CreateDevice, DestroyDevice, SetRootPageTable, BuildPagingBuffer and
 * SubmitCommandVirtual already hold it; the service takes it). The journal has
 * its own spin lock. Scheduler notifications are sent with no lock held:
 * dxgkrnl may call ResetFromTimeout synchronously from DxgkCbNotifyInterrupt.
 */
#include "AppleAgxWddm.h"
#include "../../../common/pnp/AppleDeviceHandle.h"
#include "../../../common/smc/AppleSmcClient.h"
#include "agxw_agx3_boot.h"
#include "agxw_boot_common.h"
#include "agxw_agx3_job.h"
#include "agxw_agx3_refusal.h"
#include "agxw_agx3_translate.h"
#include "agxw_g15_boot.h"
#include "agxw_g15_job.h"
#include "agxw_g14_v27_2_boot.h"
#include "agxw_g14_v27_2_job.h"
#include "agxw_g16x_boot.h"
#include "agxw_g16x_job.h"
#include "agxw_g18_boot.h"
#include "agxw_g18_job.h"

#define AGXW_G17R_TAG 'R71G'
#define AGXW_G17R_MAGIC 0x52373147u /* 'G17R' */
#define AGXW_G17R_PAGE 0x4000u
#define AGXW_G17R_MAX_COMMANDS 64u
#define AGXW_G17R_PENDING 64u
#define AGXW_G17R_PENDING_GLOBAL 256u
#define AGXW_G17R_HANDOFF_JOURNAL 16
#define AGXW_G17R_PAYLOAD_MAX 1024u
#define AGXW_G17R_TABLES 4096u
/* U9: how long a stop waits for the GPU's quiet state before a hand-over. */
#define AGXW_G17R_HANDOVER_WAIT_100NS 20000000ull
/* Slots 1..63 are live device VMs (indexed by VmId); 64..127 hold the jobs of
 * destroyed devices, still serviced by the poll until reboot (fix 2). */
#define AGXW_G17R_RETAINED 64u
/* Held for a SoC sleep only this long after the last work (W7): 200 ms. */
#define AGXW_G17R_SOC_QUIET_100NS 2000000ULL
#define AGXW_G17R_SLOTS (AGXW_VM_CONTEXT_COUNT + AGXW_G17R_RETAINED)
/* Driver objects per job (agxw_agx3_job.h user objects) and the largest one. */
#define AGXW_G17R_OBJECTS AGXW_G17_JOB_MAX_USER_OBJECTS
#define AGXW_G17R_OBJECT_PAGES AGXW_G17_JOB_JOURNAL
/* DestroyDevice waits this long, servicing, for a VM's work to go idle (fix 3). */
/* AgxwG17rVmDestroy's wait runs with DeviceLock held, so it is only the
 * short tail of DestroyDevice's unlocked pre-drain (AGXW_DESTROY_PREDRAIN_MS,
 * AppleAgxWddmDevice.c, which outlasts the firmware's ~16 s progress
 * watchdog). It was 25 s, all of it inside DeviceLock: every other process's
 * submit, DWM's included, and a TDR's AgxwG17RenderTimeout waited behind it. */
#define AGXW_G17R_DESTROY_WAIT_MS 1000u
/* A TDR's wait for work the firmware has not halted: well inside the 5 s
 * dxgkrnl gives the DDI (TdrDdiDelay). */
#define AGXW_G17R_TDR_FINISH_100NS (2000ull * 10000ull)
/* G15H hang hand-off (AgxwG17rHangWatchLocked): an unreported G17 head this
 * old, with the firmware not halted, is reported FAULTED with
 * ADAPTER_RESET_REQUIRED so dxgkrnl runs its TDR path whatever TdrDelay or
 * TdrLevel say. Above the firmware's own progress watchdog (DM2 ~16 s, DM0/1
 * ~17.6 s), whose Phase 1 halt the service path recovers in place first.
 * AgxwG15HangHandoffMs overrides it: 0 turns it off, anything else is raised
 * to the minimum. */
#define AGXW_G15_HANG_HANDOFF_MS 20000u
#define AGXW_G15_HANG_HANDOFF_MIN_MS 18000u
/* Without the shader helper page (AGXW_42BIT_USC_EXEC_BASE) a command halts the
 * GPU for every program. One whose process had the page before waits at the
 * queue's head until Windows maps it again, for this much polled time at most;
 * AgxwG17HelperPageHoldMs overrides it, 0 publishes at once. One look counts
 * for a step at most, so a sleep in between is not time the page had.
 * integration/agx-wddm-g17-helper-page/FAILURE-MODES.md. */
#define AGXW_G17R_HELPER_HOLD_MS 100u
#define AGXW_G17R_HELPER_HOLD_MAX_MS 1000u
#define AGXW_G17R_HELPER_HOLD_STEP_100NS (10ull * 10000ull)
/* Boot 2 (FAILURE-MODES-boot2-fence.md L6): KeBugCheckEx(VIDEO_TDR_FAILURE)'s
 * P2 when a lost session's GPU off cannot be confirmed; P3 the step, P4 the
 * last values read (AgxwG17SessionGpuOffLocked). The halt's tags, the high
 * half of the boot fault's detail (the low half: the loss's result). */
#define AGXW_G17R_HALT_BUGCHECK 0x47313748u /* 'G17H' */
/* T3: P2 when a reset nested above PASSIVE finds a GPU that may still run;
 * P3 the IRQL. */
#define AGXW_G17R_HALT_TDR_BUGCHECK 0x47313754u /* 'G17T' */
#define AGXW_G17R_HALT_LOSE 0x4c4f5345u     /* 'LOSE' */
#define AGXW_G17R_HALT_DROP 0x44524f50u     /* 'DROP' */
/* Boot 2, M3's call (a): the walked processes kept (W4: past it, all). */
#define AGXW_G17R_WALKED_PROCESSES 64u
/* Expected-and-benign VidMm writes into the driver range journaled per boot. */
#define AGXW_G17R_SKIP_JOURNAL 8
#define AGXW_G17R_WHERE(vm, ctx, cid) \
    ((ULONG)((vm) & 0xffu) | ((ULONG)((ctx) & 0xffu) << 8) | ((ULONG)((cid) & 0xffffu) << 16))
/* Must equal prot_user_rw in core/agxw_agx3_job.c: every driver object of a
 * device VM is mapped through user_object() with that protection. */
static const struct ntasi_agx_uat_prot AgxwG17rObjectProt = {1, 2, 1, 0, 2, 0, 1};

typedef struct _AGXW_G17R_PENDING_SUBMIT {
    ULONG Slot; /* Item 50: submitting VM slot (global FIFO pending queue) */
    UINT Fence;
    uint32_t Bytes;
    BOOLEAN FinalInSubmit;
    AGXW_PRIMARY_WRITE_SET *PrimaryWrites;
    /* Non-owning pointer on command 0 of a queued multi-command submit that
     * targets a Standard Primary: drained at idle to validate & copy CPU->Native
     * once before command 0 runs (owned & retired by the FinalInSubmit entry). */
    AGXW_PRIMARY_WRITE_SET *PrepPrimaryWrites;
    /* 0.19.18.0: the header and context, so a refusal at publication keeps
     * the bytes the KMD received (FAILURE-MODES-refusal-evidence.md C6).
     * 0.19.20.0: Header.cmd_type routes the publication to render or compute
     * (FAILURE-MODES-g17-compute.md F73). */
    struct ntasi_kmd_uapi_cmd_header Header;
    ULONG ContextId;
    ULONG ContextGen;
    uint64_t UscExecBase;
    struct agxw_g17_compute_resource_plan ComputeResourcePlan;
    struct agxw_g17_render_resource_plan RenderResourcePlan;
    uint8_t Payload[AGXW_G17R_PAYLOAD_MAX];
} AGXW_G17R_PENDING_SUBMIT;

typedef struct _AGXW_G17R_PARSED_CMD {
    struct ntasi_kmd_uapi_cmd_header Header;
    const uint8_t *Payload;
    BOOLEAN Compute;
    struct agxw_g17_compute_resource_plan ComputeResourcePlan;
    struct agxw_g17_render_resource_plan RenderResourcePlan;
} AGXW_G17R_PARSED_CMD;

/* C1: every command that reaches a job (header.size <= AGXW_G17R_PAYLOAD_MAX,
 * refused at CMD_HEADER otherwise) fits the persisted record whole. */
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_header) == AGXW_G17_REFUSAL_HEADER_BYTES,
               "cmd_header");
_Static_assert(AGXW_G17_REFUSAL_HEADER_BYTES + AGXW_G17R_PAYLOAD_MAX <= AGXW_G17_REFUSAL_BYTES,
               "a command that reaches a job fits the refusal record");

/* Stage E: the layouts agxw_unified_np_classify (core/agxw_unified_noprod.c)
 * reads as bytes, tied to the real structs. */
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_header) == 8u &&
                   offsetof(struct ntasi_kmd_uapi_cmd_header, cmd_type) == 0u,
               "agxw_unified_np_classify reads cmd_type as the first u16 of 8 bytes");
_Static_assert(NTASI_KMD_UAPI_CMD_RENDER == 0 && NTASI_KMD_UAPI_CMD_COMPUTE == 1,
               "agxw_unified_np_classify command types");
_Static_assert(AGXW_SUBMIT_PRIVATE_VERSION_V6 == 6u &&
                   sizeof(struct agxw_submit_private_v6) == 32u &&
                   offsetof(struct agxw_submit_private_v6, primary_write_range_count) == 28u,
               "agxw_unified_np_classify v6 write declaration layout");

typedef struct _AGXW_G17R_INFLIGHT_SLOT {
    UINT Fence;
    ULONG OwnerSlot; /* owning VM slot in St->Fences (equals host Slot unless same-root aliased) */
    uint32_t Generation;
    BOOLEAN Compute;
    UCHAR ComputeClass; /* 0 = other compute, 1 = AS build, 2 = Gen1 RT (SCS/IFT) */
    BOOLEAN IsLongCompute;
    BOOLEAN FinalInSubmit;
    BOOLEAN SplitTaRecorded;
    LONGLONG SubmitQpc;
    LONGLONG FragQpc;
    uint64_t CdmBase;
    uint64_t TsPa[4]; /* [0]=vtx/cp start, [1]=vtx/cp end, [2]=frag start, [3]=frag end */
    BOOLEAN HasTs;
    AGXW_PRIMARY_WRITE_SET *PrimaryWrites;
} AGXW_G17R_INFLIGHT_SLOT;

/* Per-VM FIFO inflight tracking ring capacity (64 on G15C so slow B3 compute
 * spikes at order_head never HoL-block out-of-order render/compute retirement;
 * G17 remains capped at AGXW_G17_JOB_MAX_INFLIGHT = 16). */
#define AGXW_G17R_MAX_INFLIGHT 64u
_Static_assert((AGXW_G17R_MAX_INFLIGHT & (AGXW_G17R_MAX_INFLIGHT - 1u)) == 0u &&
               AGXW_G17R_MAX_INFLIGHT >= AGXW_G17_JOB_MAX_INFLIGHT,
               "AGXW_G17R_MAX_INFLIGHT power-of-two capacity");

typedef struct _AGXW_G17R_VM {
    uint32_t Context; /* TTBAT slot 5..62, 0 = none */
    BOOLEAN Assigned;
    BOOLEAN Destroying; /* G3.2a: rejects concurrent submits while WaitIdle drops DeviceLock */
    BOOLEAN Published;
    BOOLEAN Stale;      /* root replaced under a live job session */
    BOOLEAN JobBroken;  /* open failed or the driver mappings could not be restored */
    BOOLEAN Recovered;  /* G15C same-boot recovery proved GPU idle & retracted TTBAT */
    BOOLEAN Inflight;
    BOOLEAN Retained;   /* a destroyed device's job (slot >= AGXW_VM_CONTEXT_COUNT) */
    BOOLEAN WindowBaseSeen; /* the shader helper page was mapped at the last look */
    BOOLEAN WindowBaseUsed; /* ... and at any look before: this VM's process uses it */
    BOOLEAN Redirected; /* TTBAT names the empty root: VidMm's root may be freed */
    /* A11: this device took a retained job over at CreateDevice (with its
     * TTBAT slot); the job is rebound to this VM at the first submit. */
    BOOLEAN HandOff;
    BOOLEAN PoolsAliased; /* Item 50: driver pools have been aliased into this VM */
    BOOLEAN ObjectsVerified; /* All driver objects + guards verified intact since last UAT change */
    uint32_t VerifiedObjectCount;
    LONGLONG InflightSubmitQpc;
    LONGLONG InflightFragQpc;
    ULONG HandOffFrom; /* the retained record it came from, reused at destroy */
    /* A12: this device's ordinal among those that bound the boot's job (1 =
     * the one that opened it) and the job's generation when it bound; 0 / 0
     * until it opens the job or takes it over. */
    ULONG Ordinal;
    uint32_t FirstGeneration;
    UINT InflightFence;
    AGXW_G17R_INFLIGHT_SLOT InflightSlots[AGXW_G17R_MAX_INFLIGHT];
    uint32_t InflightHead;
    uint32_t InflightTail;
    uint32_t InflightCount;
    ULONG AliasInflightCount; /* commands of this VM pipelined onto another same-root VM's InflightSlots */
    HANDLE Process;     /* the device's KMD process (VidMm root owner) */
    uint64_t EmptyRoot;
    PUCHAR EmptyRootCpu;
    uint64_t Root;
    uint64_t Ttb[2];
    struct agxw_kernel_uat_mapper *Mapper;
    struct agxw_g17_job *Job;
    /* Fix 1c/1d: every driver object the job mapped, and check scratch. */
    struct agxw_g17_vm_object *Objects;
    uint32_t ObjectCount;
    uint64_t *CheckPages;
    struct ntasi_agx_uat_path_snapshot *CheckJournal;
    AGXW_G17R_PENDING_SUBMIT *Pending; /* AGXW_G17R_PENDING slots, allocated with the job */
    uint32_t PendingHead;
    uint32_t PendingCount;
    uint32_t Submits;
    uint32_t Retired;
    /* A9: the fence of the journaled JOB_SUBMIT entry (the job's first), and
     * whether the first service pass after it was journaled. */
    UINT JournaledFence;
    BOOLEAN FirstPassJournaled;
    /* Containment (AgxwLegacyGlobalLose=0): this VM's failure was confined to
     * it and journalled (CONTAINED, once per VM); and the newest fence of this
     * VM with a non-final command that reached the firmware, so a refused
     * later command of it knows whether the GPU wrote through its write set. */
    BOOLEAN ContainedNoted;
    BOOLEAN RanFenceValid;
    UINT RanFence;
    /* 0.51.0.0: per-VM PTE-change vs TLB-flush sequence numbers (DeviceLock). */
    ULONGLONG LastPteChangeSeq;
    ULONGLONG LastTlbFlushSeq;
    /* Per-VM UAT mutation generation for DirectReadRangeCache /
     * AcquiredUatGeneration validation (kept independent of LastPteChangeSeq
     * so 0->valid maps do not trigger spurious TLB flushes). */
    uint64_t DirectRangeUatGen;
    /* Snapshot of root/mid PDEs covering every driver object (and its guard
     * pages) when ObjectsVerified was proven TRUE, so client-surface L1/L2
     * PDE updates outside the driver VA subtrees verify in O(1) without
     * walking 5k+ leaves. */
#define AGXW_G17R_DRIVER_PDE_MAX_ROOTS 4u
#define AGXW_G17R_DRIVER_PDE_MAX_MIDS 256u
    BOOLEAN DriverPdeSnapValid;
    uint32_t DriverRootCount;
    uint32_t DriverMidCount;
    uint64_t DriverRootPa;
    uint16_t DriverRootIdx[AGXW_G17R_DRIVER_PDE_MAX_ROOTS];
    uint64_t DriverRootPde[AGXW_G17R_DRIVER_PDE_MAX_ROOTS];
    uint8_t DriverMidRootSlot[AGXW_G17R_DRIVER_PDE_MAX_MIDS];
    uint16_t DriverMidIdx[AGXW_G17R_DRIVER_PDE_MAX_MIDS];
    uint64_t DriverMidPde[AGXW_G17R_DRIVER_PDE_MAX_MIDS];
} AGXW_G17R_VM;

#define AGXW_G17R_TABLE_HASH_SIZE 8192u
#define AGXW_G17R_TABLE_HASH_MASK (AGXW_G17R_TABLE_HASH_SIZE - 1u)

typedef struct _AGXW_G17R_TABLE {
    uint64_t Physical;
    PUCHAR Cpu;
    HANDLE OwnerProcess;
    BOOLEAN Free;
    BOOLEAN Reachable;
} AGXW_G17R_TABLE;

#define AGXW_G17R_UMA_BUCKETS 4096u
#define AGXW_G17R_UMA_TAG 'uG7A'
#define AGXW_G17R_UMA_CHUNK_TAG 'cG7A'
/* Contiguous runs on Windows ARM64 are 4 KiB-aligned; 12 KiB of slack always
 * suffices to align a contiguous multi-page chunk to a 16 KiB UAT boundary. */
#define AGXW_G17R_UMA_ALIGN_SLACK (AGXW_G17R_PAGE - PAGE_SIZE)

typedef struct _AGXW_G17_UMA_CHUNK AGXW_G17_UMA_CHUNK;

typedef struct _AGXW_G17_UMA_SLAB {
    struct _AGXW_G17_UMA_SLAB *CpuNext;
    struct _AGXW_G17_UMA_SLAB *SharedNext;
    struct _AGXW_G17_UMA_SLAB *RetireNext;
    AGXW_G17_UMA_CHUNK *Chunk;
    PVOID AlignedCpu;
    uint64_t Physical;
    uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES];
    LONG RefCount;
    BOOLEAN Shared;
    BOOLEAN PreZeroed;
} AGXW_G17_UMA_SLAB;

struct _AGXW_G17_UMA_CHUNK {
    LIST_ENTRY PoolLink;
    PMDL BackingMdl;
    PVOID RawBase;
    SIZE_T RawBytes;
    ULONG SlabCount;
    ULONG InUseCount;
    BOOLEAN OnPoolList;
    BOOLEAN AllocatedEx;
    AGXW_G17_UMA_SLAB *FreeHead;
    AGXW_G17_UMA_SLAB Slabs[1];
};

/* Only metadata for committed edits. No CPU pointers or PTE contents leave
 * this history. The submitter can report only edits for its own process. */
typedef struct _AGXW_LEAF_EDIT {
    ULONG64 OwnerOrdinal;
    uint64_t FirstVa;
    ULONG Count;
    ULONG TwinSlot;
    UCHAR Operation;
    UCHAR Flags;
    UCHAR State; /* 0 invalid, 1 valid, 2 skipped */
} AGXW_LEAF_EDIT;

typedef struct _AGXW_G17R_STATE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    struct agxw_g17_boot *Boot;
    const uint8_t *GfxData;
    struct agxw_g17_job_ops JobOps;
    /* DeviceLock */
    uint64_t ContextsBusy;     /* assigned to a live VM, or retained */
    uint64_t ContextsRetained; /* kept for a retained job session until reboot */
    AGXW_G17R_VM Vm[AGXW_G17R_SLOTS];
    ULONG NextRetained; /* retained slots used (never reused) */
    struct agxw_vm_g17_fence_ring Fences;
    AGXW_G17R_TABLE *Tables;
    /* Fix 1a: AgxwReserveVa (default 1) -- job open requires the process's
     * DxgkCbReserveGpuVirtualAddressRange of the driver range to have succeeded. */
    BOOLEAN RequireReservation;
    volatile LONG LeafSkipsJournaled;
    AGXW_LEAF_EDIT LeafEdits[2048];
    ULONG64 LeafEditCount;
    ULONG TableCount;
    ULONG TableFreeCount;
    BOOLEAN TableFreeTlbiNeeded;
    /* Append-only open-addressed hash (Physical >> 14) -> TableIndex + 1. */
    USHORT TableHash[AGXW_G17R_TABLE_HASH_SIZE];
    /* interlocked */
    volatile LONG Outstanding;
    volatile LONG64 FenceSnapshot; /* agxw_vm_g17_fence_snapshot, with Outstanding (A8) */
    volatile LONG LastHeldFence;   /* the CPU-completed fence last journaled as HELD */
    volatile LONG Lost;
    volatile LONG TimeoutPending;
    volatile LONG ShadowLive;
    volatile LONG ShadowLeases;
    volatile LONG FlushTlb;
    volatile LONG FirstNotifyJournaled;
    /* 0.45.0.0 Pillar 1: 1 when an inflight job is in a no-IRQ phase (TA split
     * wait or one-time compute queue install); 0 during IRQ-driven DRAW/COMPUTE/idle. */
    volatile LONG FastPollNeeded;
    /* Wave 4: 1 when the fence ring's head is ready-to-notify (RETIRED/FAULTED)
     * or notify_failed, so a VSync mutex collision never strands it on the 50 ms
     * watchdog. */
    volatile LONG HeadNotifyPending;
    /* Idle firmware service: with no generation in flight nothing else drains
     * the mailboxes and report rings (the firmware's periodic reports keep
     * arriving), so the poll keeps running and calls agxw_g17_boot_poll every
     * IdleServiceMs (AgxwIdleServiceMs, default 16; 0 = off). */
    ULONG IdleServiceMs;
    volatile LONG64 LastIdlePoll; /* interlocked; DeviceLock writers */
    ULONG IdlePolls;              /* DeviceLock */
    /* A9 (DeviceLock): follows the fence ring's head, the packet dxgkrnl
     * times; journals SERVICE / STALL at 700 ms and 1500 ms. */
    struct agxw_g17_stall_probe Stall;
    /* journal */
    KSPIN_LOCK JournalLock;
    struct agxw_g17_ddi_journal Journal;
    struct agxw_g17_ddi_journal JournalCopy; /* FlushOwner */
    volatile LONG JournalDirty;  /* anything changed since the last write */
    volatile LONG JournalUrgent; /* a refusal/failure: write and flush now */
    volatile LONG64 JournalLastWrite;
    volatile LONG JournalWorkQueued;
    volatile LONG FlushOwner;
    WORK_QUEUE_ITEM JournalWork;
    /* 0.20.3.0 U2b (JournalLock): the adapter-query (type, status) pairs already journalled, for types below 64.
     * Success and failure are separate pairs; a failed type keeps its last failing status. */
    ULONGLONG QaiSucceeded;
    ULONGLONG QaiFailed;
    LONG QaiFailedStatus[64];
    /* 0.20.3.0 U2c (interlocked): when a failing query last wrote the probe record. */
    volatile LONG64 QaiFailureLastWrite;
    /* job evidence to persist at the next PASSIVE, lock-free flush */
    volatile LONG PersistPending;
    struct agxw_g17_job *PersistJob;
    LONG PersistResult;
    /* 0.19.18.0 (FAILURE-MODES-refusal-evidence.md): the boot's command-check
     * refusals. Ledger and scratch: DeviceLock; the record is written once,
     * then only read by the flush (FlushOwner). */
    struct agxw_g17_refusal_ledger Refusals;
    uint8_t RefusalCommand[AGXW_G17_REFUSAL_HEADER_BYTES + AGXW_G17R_PAYLOAD_MAX];
    volatile LONG RefusalRecordPending; /* Refusals.record to write (flushed) */
    volatile LONG RefusalCountPending;  /* RefusalCountValue to write */
    volatile LONG RefusalCountValue;
    LONG RefusalAttempts;               /* FlushOwner: record writes tried */
    /* L2: AgxwPersistRefusedPayload (driver key) at start: keep the bytes. */
    BOOLEAN PersistRefusedPayload;
    /* 0.19.20.0 (FAILURE-MODES-g17-compute.md F107, DeviceLock): the job whose
     * render generations the TIB lines follow, and the tib its last one
     * encoded (AGXW_G17R_TIB_NONE before its first). */
    const struct agxw_g17_job *TibJob;
    uint32_t LastTib;
    /* First-draw experiment (FAILURE-MODES-first-draw-lift.md, interlocked;
     * written only under the adapter's J813FirstDrawLift): the first lifted
     * submit was journalled; submits refused for their private version. */
    volatile LONG FirstDrawPassMarked;
    volatile LONG FirstDrawVersionRefused;
    /* FAILURE-MODES-user-present-path.md (interlocked): Present calls of
     * non-GDI contexts, present packets the user-present handler took, and
     * present packets the TDR drain gate refused. */
    volatile LONG PresentCalls;
    volatile LONG PresentPackets;
    volatile LONG PresentDrainRefused;
    /* FAILURE-MODES-user-present-path-2.md L4 and Q12 (interlocked): write
     * sets refused for a displayed direct primary; raw table page resolutions. */
    volatile LONG DirectPrimaryBusy;
    volatile LONG RawTablePages;
    /* Part 4 (interlocked): sticky-cause flips dropped under R1. */
    volatile LONG StickyDrops;
    /* Rule B (interlocked): twin-reserve exhaustions. */
    volatile LONG TwinExhaustions;
    /* REFUSALS-FATAL bug 4 (interlocked): SetRootPageTable outcomes charged
     * to one process (AgxwG17RenderNoteSetRootLocked); the flush writes them
     * as driver-key DWORDs of the same names prefixed Agxw. */
    volatile LONG SetRootDesiredEmptyBinds;
    volatile LONG SetRootEntryCountMarks;
    volatile LONG SetRootNotReadyMarks;
    volatile LONG SetRootPublishFailedMarks;
    /* The ruling on bug 4's open point 3 (interlocked): honoured shrinks of a
     * root, and the entries that were valid when forced invalid (summed). */
    volatile LONG SetRootEntryCountHonoured;
    volatile LONG SetRootEntriesValidWhenForced;
    /* Boot 2, M3's call (a) (integration/j813-paging-model/FAILURE-MODES-
     * boot2-fence.md W1-W5; DeviceLock): every process a VM of which had an
     * accepted G17 submit, sticky until reboot. Past the table every process
     * reads walked. */
    HANDLE WalkedProcesses[AGXW_G17R_WALKED_PROCESSES];
    ULONG WalkedProcessCount;
    BOOLEAN WalkedProcessOverflow;
    /* Boot 2, M3's call (c) (W11, W12; DeviceLock): the TTBAT contexts a VM
     * had an accepted G17 submit on. Such a context goes to no other VM until
     * reboot: never picked fresh, never handed off with its retained job.
     * Those whose VM went (counted once each), and the hand-offs refused
     * (interlocked; the flush writes both as driver-key REG_DWORDs). */
    uint64_t ContextsWalked;
    uint64_t ContextsWalkedRetired;
    volatile LONG WalkedSlotsRetired;
    volatile LONG WalkedHandOffsRefused;
    /* Boot 2, item 17 (interlocked): submits AgxwG17RenderBindsDroppedLocked
     * refused (reason 40), counted by the journal writer (its one SUBMIT /
     * BINDS_DROPPED record), written by the flush beside the lift's (45). */
    volatile LONG BindsDroppedRefused;
    /* Boot 2, item 18 (interlocked): the routine churn records seen, by kind
     * (AgxwG17rChurnCount): CREATE_PROCESS's PENDING reservation entry and
     * its OK, CREATE_DEVICE's OK, DESTROY_DEVICE's OK, SET_ROOT's OK, and
     * NOTIFY's routine A8 FENCE_HELD hold. */
    volatile LONG ChurnCounts[6];
    /* Boot 2, L8 (DeviceLock): a published job's trace was opened or scheduled
     * in this session; the refused opens' traces kept from replacing it. */
    BOOLEAN PublishedJobSeen;
    volatile LONG PersistRefusedKept;
    /* Item 50 (per-submit multi-process hand-off, DeviceLock): one shared
     * TTBAT context slot (slot 5) and one shared render/compute job handed
     * between live client VMs on submit using hardware-proven TLBI ASIDE1OS. */
    uint32_t SharedContext;  /* TTBAT slot 5 (0 in legacy stand-ins) */
    ULONG ActiveSlot;        /* VM slot currently published in hardware TTBAT, 0 = retracted */
    uint64_t ActiveRoot;     /* root PA currently in hardware TTBAT[SharedContext] */
    BOOLEAN TtbatPublished;  /* hardware TTBAT[SharedContext] has been written at least once */
    uint64_t EmptyRoot;      /* shared permanently-zeroed 16 KiB upper/retract root */
    PUCHAR EmptyRootCpu;
    struct agxw_g17_job *SharedJob;
    /* The jobs of sessions that ended in a power loss (hibernation). The newest
     * one stays as it was: AgxwG17RenderPeekTaReady and a journal flush may
     * still hold it, as they take no lock. The one before it is what the next
     * job open uses instead of allocating another. */
    struct agxw_g17_job *RetiredJob;
    struct agxw_g17_job *ReusableJob;
    ULONG SharedJobOwner;    /* VM slot currently bound as SharedJob->vm (0 = parked) */
    ULONG InflightSlot;      /* VM slot with a generation currently in flight (0 = idle) */
    ULONG LastPublishedSlot; /* OwnerSlot of the most recently published command on SharedJob (0 = none) */
    struct agxw_g17_vm_object *SharedObjects;
    uint64_t *SharedCheckPages;
    struct ntasi_agx_uat_path_snapshot *SharedCheckJournal;
    AGXW_G17R_PENDING_SUBMIT *PendingQueue; /* AGXW_G17R_PENDING_GLOBAL FIFO across VMs */
    uint32_t PendingHead;
    uint32_t PendingCount;
    uint32_t SharedObjectCount;
    volatile LONG HandOffSwitches; /* persisted as AgxwHandOffSwitches */
    volatile LONG FaultPid;        /* active/inflight owner PID latched on GPU loss */
    /* Containment: AgxwLegacyGlobalLose (driver key DWORD, default 0). 0: a
     * failure attributable to one device VM breaks that VM only
     * (AgxwG17rContainLocked); 1: every such failure loses the adapter, as
     * before. Persisted with the boot-2 counts: AgxwContainedLoses (VMs
     * contained), AgxwContainedCommands (accepted commands dropped by a
     * containment), AgxwGlobalLoses (AgxwG17rLose calls), AgxwContainedLastPid,
     * AgxwContainedLastSite and the effective AgxwLegacyGlobalLose. */
    BOOLEAN LegacyGlobalLose;
    BOOLEAN M5NoDeferDoorbell;
    BOOLEAN M5TlbiAll;
    BOOLEAN M5AllowCachedAperture;
    volatile LONG ContainedLoses;
    volatile LONG ContainedCommands;
    volatile LONG GlobalLoses;
    volatile LONG ContainedLastPid;
    volatile LONG ContainedLastSite;
    /* Event-driven wake for BuildPagingBuffer walked waits (NotificationEvent). */
    KEVENT WorkRetiredEvent;
    /* Event-driven wake set by G17 IRQ DPC when a hardware report arrives, so
     * completion-worker inline fence drains never busy-spin or sleep a full tick. */
    KEVENT IrqProgressEvent;
    /* Live G17 per-submit performance telemetry (persisted in driver key). */
    ULONG TaInlineMaxUs;     /* AgxwTaInlineUs (default 80 when PendingCount == 0) */
    ULONG TaThreadPollMaxUs; /* AgxwTaPollMaxUs (default 300, max 10000) */
    volatile LONG TaWatchActive;
    volatile LONG TaWatchOuterHead;
    struct agxw_g17_job *volatile TaWatchJob;
    volatile LONG TaPollHits;
    volatile LONG TaPollMisses;
    volatile LONG PendingQueueHits;
    volatile LONG PendingQueuePeak;
    volatile LONG PipelineHits;
    volatile LONG TargetGeomSwitches;
    volatile LONG TargetCacheHits;
    volatile LONG TargetCacheMisses;
    volatile LONG EarlyTilingHits;
    volatile LONG EarlyTilingSlotWaits;
    volatile LONG TaInlineHits;
    volatile LONG TaInlineMisses;
    volatile LONG HandoffFastHits;
    volatile LONG HoSameProc;
    volatile LONG HoDiffProc;
    volatile LONG HoLastFromPid;
    volatile LONG HoLastToPid;
    volatile LONG StdPrimPipeBlocks;
    volatile LONG SameRootPipeHits;
    volatile LONG ObjectsCheckSkipped;
    volatile LONG ObjectsCheckFull;
    volatile LONG DrawSettleHits;
    volatile LONG64 SubmitRetireCount;
    volatile LONG64 SubmitRetireTotalUs;
    volatile LONG SubmitRetireMaxUs;
    volatile LONG64 PrepCount;
    volatile LONG64 PrepTotalUs;
    volatile LONG64 PrepTargetCount;
    volatile LONG64 PrepTargetTotalUs;
    volatile LONG64 TaCount;
    volatile LONG64 TaTotalUs;
    volatile LONG64 FragCount;
    volatile LONG64 FragTotalUs;
    volatile LONG64 IrqToSvcCount;
    volatile LONG64 IrqToSvcTotalUs;
    volatile LONG64 HwTaCount;
    volatile LONG64 HwTaTotalTicks;
    volatile LONG64 HwFragCount;
    volatile LONG64 HwFragTotalTicks;
    volatile LONG64 HwTaToFragGapCount;
    volatile LONG64 HwTaToFragGapTotalTicks;
    volatile LONG64 HwSpanCount;
    volatile LONG64 HwSpanTotalTicks;
    volatile LONG64 HwComputeCount;
    volatile LONG64 HwComputeTotalTicks;
    volatile LONG64 HwRtComputeCount;
    volatile LONG64 HwRtComputeTotalTicks;
    volatile LONG64 HwRtComputeMaxTicks;
    volatile LONG64 HwAsComputeCount;
    volatile LONG64 HwAsComputeTotalTicks;
    volatile LONG64 HwAsComputeMaxTicks;
    volatile LONG64 HwOtherComputeCount;
    volatile LONG64 HwOtherComputeTotalTicks;
    volatile LONG64 HwOtherComputeMaxTicks;
    volatile LONG64 HwOtherComputeB0; /* < 100 us */
    volatile LONG64 HwOtherComputeB1; /* 100..500 us */
    volatile LONG64 HwOtherComputeB2; /* 500..2000 us */
    volatile LONG64 HwOtherComputeB3; /* >= 2000 us */
    volatile LONG64 LastIrqQpc;
    volatile LONG64 FragDbToIrqCount;
    volatile LONG64 FragDbToIrqTotalUs;
    /* 0.48.0.0: host performance effort (25G76 RegionC + 0xe4) & fanless SMC GPU
     * thermal throttling + live Task Manager GPU temperature. */
    ULONG BoostEffort;             /* AgxwEffort (default 0x10000 = max P-state boost) */
    ULONG IdleEffortHoldMs;        /* AgxwIdleEffortMs (default 120 ms normal / 32 ms warm+) */
    volatile LONG64 LastWorkTime;  /* interrupt time of last submit (interlocked) */
    volatile LONG64 LastBoostWorkTime; /* interrupt time of last boosted burst/compute submit */
    volatile LONG64 LastComputeTime;   /* interrupt time of last compute submit (1 s hot hold) */
    volatile LONG64 LastRetireTime;    /* interrupt time of last retired GPU fence */
    BOOLEAN LastServiceDrainedPending; /* DeviceLock: pass just doorbelled queued submit */
    BOOLEAN DeferredCrossVmDrain;      /* DeviceLock: notify job N before cross-VM handoff */
    volatile LONG64 LastSmcPoll; /* interrupt time of last SMC Tg04/TVD0 read */
    volatile LONG SmcPollPending;
    volatile LONG SmcPollStopping;
    PIO_WORKITEM SmcPollWorkItem;
    APPLE_SMC_CLIENT SmcClient;  /* worker-owned; lets go when Windows updates AppleSmcGpio */
    BOOLEAN SmcNoAnswer;         /* a request of this pass ran out of time (worker-owned) */
    /* Universal ApplePmp (GUID_DEVINTERFACE_APPLE_PMP) async client state */
    PIO_WORKITEM PmpWorkItem;
    volatile LONG PmpWorkPending;
    volatile LONG PmpAgxHandshook;
    /* When the last cold restart ended (interrupt time), and what is still
     * to be journalled after it (AGXW_G17R_COLD_*). */
    ULONGLONG ColdRestartEnd;
    volatile LONG ColdNotes;
    volatile LONG PmpDesiredBusy;
    volatile LONG PmpLastBusySent; /* -1: a new handle, ApplePmp has not heard it yet */
    volatile LONG64 PmpLastRetryTime;
    APPLE_DEVICE_HANDLE Pmp; /* lets go when Windows updates ApplePmp */
    volatile LONG GpuTempDeciC;  /* tenths of a degree C from SMC GPU/die keys */
    volatile LONG DieTempDeciC;  /* tenths of a degree C from SMC die hotspot */
    volatile LONG SmcFanRpm;     /* max actual RPM across F0Ac/F1Ac */
    volatile LONG SmcMaxFanRpm;  /* max rated RPM across F0Mx/F1Mx */
    volatile LONG SmcPowerDeciW; /* tenths of a Watt from SMC PSTR */
    volatile LONG LostJournalCount; /* cap post-loss DdiJournal spam to preserve pre-TDR ring */
    volatile LONG ThermalLevel;  /* 0=Normal, 1=Warm, 2=Hot, 3=Critical */
    volatile LONG ThermalEffortCap;
    volatile LONG ThermalPstateCap;   /* 0=default, else x100 RegionC cap (e.g. 1000=P10) */
    volatile LONG ThermalPowerCapMw;  /* 0=default, else RegionC max power (mW) */
    uint64_t SmcCooldownUntilMs;      /* SMC worker only: when the SMC's request to cool down ends */
    volatile LONG LastActualPstate;   /* snapshot of actual_pstate during thermal load */
    KSPIN_LOCK ThermalCoolLock;
    PEX_TIMER ThermalCoolTimer;
    KEVENT ThermalCoolEvent;
    /* 128-entry (64x2 2-way set-associative, 2 MiB) WC Local Segment 2 read
     * cache eliminating per-4KiB MmMapIoSpaceEx TLB shootdowns and 16-entry
     * LRU thrashing during M5 multi-pass compute stream validation. */
    EX_PUSH_LOCK ReadPhysCacheLock;
    ULONG ReadPhysCacheSeq;
    struct {
        uint64_t PhysPage;
        PVOID Mapping;
        ULONG LastUseSeq;
    } ReadPhysCache[64][2];
    /* 0.51.0.0: monotonic valid-PTE change sequence (DeviceLock). */
    ULONGLONG PteChangeSeqGen;
    /* 0.49.0.0: reclaimable, TLB-safe, refcounted dynamic UMA shadow slabs. */
    AGXW_G17_UMA_SLAB **UmaCpuBuckets;
    AGXW_G17_UMA_SLAB **UmaSharedBuckets;
    AGXW_G17_UMA_SLAB *UmaRetireHead;
    LIST_ENTRY UmaPartialChunks;
    LIST_ENTRY UmaEmptyChunks;
    AGXW_G17_UMA_CHUNK *UmaDeferredFreeHead;
    ULONG UmaFreeCount;
    BOOLEAN UmaPrewarmAllow;
    ULONG UmaPrewarmNeeded;
    volatile LONG UmaSyncPrewarmActive;
    volatile LONG UmaSlowTierFloor;
    volatile LONG64 UmaSlowTierCooldownUntil;
    volatile LONG64 UmaFastMissCooldownUntil;
    volatile LONG UmaAvailSlabs;
    volatile LONG UmaSlabsLive;
    volatile LONG UmaSlabsPeak;
    volatile LONG UmaSlabsLeased;
    volatile LONG UmaSlabsFreed;
    volatile LONG UmaSharedHits;
    volatile LONG UmaRetirePending;
    volatile LONG UmaFastAllocHits;
    volatile LONG UmaSlowAllocFallbacks;
    volatile LONG UmaAllocMaxUs;
    volatile LONG UmaPrewarmSlabs;
    volatile LONG UmaInLockAllocs;
    KEVENT UmaPrewarmEvent;
    KEVENT UmaPrewarmExitedEvent;
    PKTHREAD UmaPrewarmThread;
    volatile LONG UmaPrewarmStop;
    volatile LONG UmaPrewarmArmed;
    volatile LONG UmaPrewarmRunning;
    volatile LONG UmaBgPrewarmSlabs;
    volatile LONG UmaBgTrimSlabs;
    volatile LONG CdmLinkSyncs;
    volatile LONG G15Recoveries;
    volatile LONG PowerSuspended;
    volatile LONG DisplayOff;
    /* G15C per-context fault containment (DeviceLock writers): faults
     * reported to dxgkrnl without an adapter reset, and the newest GMMU VA. */
    volatile LONG G15ContextFaults;
    ULONGLONG G15ContextFaultVa;
    /* G15H (struct agxw_g15_hang_diag): teardown and hang evidence.
     * Interlocked unless marked DeviceLock; HangDiagCopy is FlushOwner's. */
    ULONG HangHandoffMs;              /* threshold in force, 0 = off */
    /* The queue's head waits for its process's helper page (DeviceLock). */
    ULONG HelperHoldMs;               /* limit in force, 0 = off */
    ULONG HelperHoldSlot;             /* 0 = nothing waits */
    UINT HelperHoldFence;
    ULONGLONG HelperHoldLast;         /* interrupt time of the last look */
    ULONGLONG HelperHoldTime;         /* 100 ns polled so far */
    volatile LONG HelperHolds;
    volatile LONG HelperHoldLongestMs;
    volatile LONG HelperHoldExpired;
    volatile LONG HelperHoldLastPid;
    UINT HangHandoffFence;            /* DeviceLock: the head already handed off */
    BOOLEAN HangHandoffDone;          /* DeviceLock */
    volatile LONG HdWrites;
    volatile LONG HdBusyAtEntry;
    volatile LONG HdPredrainMaxMs;
    volatile LONG HdPredrainExpired;
    volatile LONG HdPendingCancelled;
    volatile LONG HdLockedWaitMaxMs;
    volatile LONG HdNotIdle;
    volatile LONG HdCtxRecoveries;
    volatile LONG HdLosses;
    volatile LONG HdTdrResets;
    volatile LONG HdTdrRestarts;
    volatile LONG64 HdTdrLastResetTime;
    volatile LONG64 HdDeviceFlushTime; /* G15H device-DDI write-through, 1 Hz */
    ULONG HdHeadAgeMaxMs;             /* DeviceLock */
    ULONG HdHeadAgeMaxFence;          /* DeviceLock */
    ULONG HdHeadAgeMaxSlot;           /* DeviceLock */
    volatile LONG HdHangHandoffs;
    ULONG HdHangLastFence;            /* DeviceLock */
    ULONG HdHangLastSlot;
    ULONG HdHangLastAgeMs;
    LONG HdHangLastResult;
    ULONG HdHangLastFwPhase;
    LONG64 HdHangLastTime;
    struct agxw_g15_hang_diag HangDiagCopy;
    /* Heap-resident scratch for AgxwG17rCollectObjects & multi-command submit
     * parsing (serialized by DeviceLock; avoids kernel stack pressure). */
    const struct agxw_g17_job_object *CollectScratch[AGXW_G17R_OBJECTS];
    AGXW_G17R_PARSED_CMD ParsedCmds[AGXW_G17R_MAX_COMMANDS];
} AGXW_G17R_STATE;
#define AGXW_G17R_TIB_NONE 0xffffu

static VOID AgxwG17rVmSyncHead(AGXW_G17R_VM *Vm)
{
    if (Vm->InflightCount == 0u)
    {
        Vm->Inflight = FALSE;
        Vm->InflightFence = 0u;
        Vm->InflightSubmitQpc = 0;
        Vm->InflightFragQpc = 0;
        return;
    }
    {
        const AGXW_G17R_INFLIGHT_SLOT *head = &Vm->InflightSlots[Vm->InflightHead];
        Vm->Inflight = TRUE;
        Vm->InflightFence = head->Fence;
        Vm->InflightSubmitQpc = head->SubmitQpc;
        Vm->InflightFragQpc = head->FragQpc;
    }
}

static VOID AgxwG17rVmPushInflight(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG HostSlot,
                                   ULONG OwnerSlot, UINT Fence, uint32_t Generation,
                                   BOOLEAN Compute, BOOLEAN FinalInSubmit,
                                   LONGLONG SubmitQpc, LONGLONG FragQpc,
                                   AGXW_PRIMARY_WRITE_SET *PrimaryWrites)
{
    AGXW_G17R_INFLIGHT_SLOT *slot = &Vm->InflightSlots[Vm->InflightTail];
    RtlZeroMemory(slot, sizeof(*slot));
    slot->Fence = Fence;
    slot->OwnerSlot = (OwnerSlot != 0u) ? OwnerSlot : HostSlot;
    slot->Generation = Generation;
    slot->Compute = Compute;
    slot->FinalInSubmit = FinalInSubmit;
    slot->SplitTaRecorded = FALSE;
    slot->SubmitQpc = SubmitQpc;
    slot->FragQpc = FragQpc;
    slot->PrimaryWrites = PrimaryWrites;
    Vm->InflightTail = (Vm->InflightTail + 1u) & (AGXW_G17R_MAX_INFLIGHT - 1u);
    Vm->InflightCount++;
    if (St != NULL && slot->OwnerSlot != 0u && slot->OwnerSlot != HostSlot &&
        slot->OwnerSlot < AGXW_G17R_SLOTS)
        St->Vm[slot->OwnerSlot].AliasInflightCount++;
    AgxwG17rVmSyncHead(Vm);
}

/* DeviceLock held: after work ended, tell the memory speed floor when it was the last. */
static VOID AgxwG17rReportWorkEndLocked(AGXW_G17R_STATE *St)
{
    for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
    {
        if (St->Vm[v].InflightCount != 0u)
            return;
    }
    AgxwG17SessionReportWork(St->Adapter, FALSE);
}

static VOID AgxwG17rVmPopInflight(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG HostSlot)
{
    ULONG ownerSlot;
    if (Vm->InflightCount == 0u)
        return;
    ownerSlot = Vm->InflightSlots[Vm->InflightHead].OwnerSlot;
    RtlZeroMemory(&Vm->InflightSlots[Vm->InflightHead], sizeof(Vm->InflightSlots[0]));
    Vm->InflightHead = (Vm->InflightHead + 1u) & (AGXW_G17R_MAX_INFLIGHT - 1u);
    Vm->InflightCount--;
    if (St != NULL && ownerSlot != 0u && ownerSlot != HostSlot &&
        ownerSlot < AGXW_G17R_SLOTS && St->Vm[ownerSlot].AliasInflightCount != 0u)
        St->Vm[ownerSlot].AliasInflightCount--;
    AgxwG17rVmSyncHead(Vm);
    if (St != NULL && Vm->InflightCount == 0u)
        AgxwG17rReportWorkEndLocked(St);
}

/* DeviceLock held: TRUE when IncomingSlot belongs to the exact same process and
 * physical UAT address space (Context, Root, Ttb[0..1], clean TLB generation)
 * as ActiveSlot, allowing zero-drain direct hardware pipelining between e.g.
 * Vulkan and WSI D3D11 devices in the same process without handoff or TLBI. */
static BOOLEAN AgxwG17rSameRootPipelineAllowedLocked(const AGXW_G17R_STATE *St, ULONG ActiveSlot,
                                                     ULONG IncomingSlot)
{
    const AGXW_G17R_VM *activeVm;
    const AGXW_G17R_VM *inVm;

    if (St == NULL || St->SharedContext == 0u || St->SharedJob == NULL ||
        ActiveSlot == 0u || ActiveSlot >= AGXW_VM_CONTEXT_COUNT ||
        IncomingSlot == 0u || IncomingSlot >= AGXW_VM_CONTEXT_COUNT ||
        ActiveSlot == IncomingSlot)
        return FALSE;
    if (St->InflightSlot != ActiveSlot || St->SharedJobOwner != ActiveSlot ||
        St->ActiveSlot != ActiveSlot || St->SharedObjectCount == 0u)
        return FALSE;
    activeVm = &St->Vm[ActiveSlot];
    inVm = &St->Vm[IncomingSlot];
    if (!activeVm->Assigned || !activeVm->Published || activeVm->Stale ||
        activeVm->JobBroken || activeVm->Redirected || activeVm->Job == NULL ||
        !activeVm->ObjectsVerified || activeVm->VerifiedObjectCount != St->SharedObjectCount ||
        activeVm->LastTlbFlushSeq != St->PteChangeSeqGen)
        return FALSE;
    if (!inVm->Assigned || !inVm->Published || inVm->Stale ||
        inVm->JobBroken || inVm->Redirected)
        return FALSE;
    if (inVm->Process == NULL || inVm->Process != activeVm->Process)
        return FALSE;
    if (inVm->Context != activeVm->Context ||
        inVm->Root == 0u || inVm->Root != activeVm->Root ||
        inVm->Ttb[0] != activeVm->Ttb[0] || inVm->Ttb[1] != activeVm->Ttb[1])
        return FALSE;
    return TRUE;
}

static BOOLEAN AgxwG17rVmHasPrimaryWrites(const AGXW_G17R_VM *Vm)
{
    for (uint32_t i = 0u; i < AGXW_G17R_MAX_INFLIGHT; i++)
        if (Vm->InflightSlots[i].PrimaryWrites != NULL)
            return TRUE;
    return FALSE;
}

static BOOLEAN AgxwG17rVmHasStandardPrimaryInflight(const AGXW_G17R_VM *Vm)
{
    for (uint32_t i = 0u; i < Vm->InflightCount; i++)
    {
        const uint32_t idx = (Vm->InflightHead + i) & (AGXW_G17R_MAX_INFLIGHT - 1u);
        if (AgxwPrimaryWritesHasStandardPrimary(Vm->InflightSlots[idx].PrimaryWrites))
            return TRUE;
    }
    return FALSE;
}

static BOOLEAN AgxwG17rVmHasTimestampInflight(const AGXW_G17R_VM *Vm)
{
    for (uint32_t i = 0u; i < Vm->InflightCount; i++)
    {
        const uint32_t idx = (Vm->InflightHead + i) & (AGXW_G17R_MAX_INFLIGHT - 1u);
        if (Vm->InflightSlots[idx].HasTs)
            return TRUE;
    }
    return FALSE;
}

static BOOLEAN AgxwG17rComputeTouchesQueries(const uint8_t *Payload, size_t Bytes)
{
    uint32_t flags = 0u;
    if (Payload == NULL || Bytes < 4u)
        return FALSE;
    RtlCopyMemory(&flags, Payload, sizeof(flags));
    return (flags & (1u << 17)) == 0u; /* !DRM_ASAHI_COMPUTE_NO_QUERY_ACCESS */
}

static BOOLEAN AgxwG17rIsV27Recoverable(const struct agxw_g17_boot *Boot)
{
    const struct agxw_boot_backend_ops *be = agxw_boot_ops(Boot);
    return be != NULL && be->is_v27_recoverable != 0u;
}

/* Every chip whose stopped GPU can be started again in place: the ones above,
 * and the ones whose firmware halts the GPU and waits for the host
 * (agxw_g17_job_recover). The latter keep their own queue and target rules. */
static BOOLEAN AgxwG17rCanRecover(const struct agxw_g17_boot *Boot)
{
    return AgxwG17rIsV27Recoverable(Boot) || agxw_g17_boot_recoverable(Boot);
}

static struct agxw_g15_recover_diag *AgxwG17rV27RecoverDiag(struct agxw_g17_boot *Boot)
{
    const struct agxw_boot_backend_ops *be = agxw_boot_ops(Boot);
    return (be != NULL && be->recover_diag != NULL) ? be->recover_diag(Boot) : NULL;
}

static uint32_t AgxwG17rV27Phase(const struct agxw_g17_boot *Boot)
{
    const struct agxw_boot_backend_ops *be = agxw_boot_ops(Boot);
    return (be != NULL && be->phase != NULL) ? be->phase(Boot) : 0u;
}

static BOOLEAN AgxwG17rV27Halted(struct agxw_g17_boot *Boot)
{
    const struct agxw_boot_backend_ops *be = agxw_boot_ops(Boot);
    return (be != NULL && be->halted != NULL) ? (be->halted(Boot) != 0) : FALSE;
}

static int AgxwG17rV27BootRecover(struct agxw_g17_boot *Boot)
{
    const struct agxw_boot_backend_ops *be = agxw_boot_ops(Boot);
    return (be != NULL && be->recover != NULL) ? be->recover(Boot) : AGXW_G17_BOOT_ERR_STATE;
}

static int AgxwG17rV27JobRecover(struct agxw_g17_job *Job)
{
    if (Job == NULL || Job->boot == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    return agxw_job_ops(Job)->recover(Job);
}

static VOID AgxwG17rV27JobFailStop(struct agxw_g17_job *Job, int Result, uint64_t Detail)
{
    const struct agxw_job_backend_ops *be;
    if (Job == NULL || Job->boot == NULL)
        return;
    be = agxw_job_ops(Job);
    if (be->fail_stop != NULL)
        be->fail_stop(Job, Result, Detail);
}

static int AgxwG17rV27JobService(struct agxw_g17_job *Job, uint64_t *Tag)
{
    if (Job == NULL || Job->boot == NULL)
        return AGXW_G17_JOB_ERR_STATE;
    return agxw_g17_job_service(Job, Tag);
}

/* The registry value AgxwG17Recovery: what the in-place GPU recovery did since
 * the firmware started. */
#define AGXW_G17R_RECOVERY_MAGIC 0x52373147u /* 'G17R' */
typedef struct _AGXW_G17R_RECOVERY_RECORD {
    ULONG Magic;
    ULONG Bytes;
    ULONG Recoveries;    /* same-boot recoveries of the render path */
    ULONG ContextFaults; /* reported to dxgkrnl without an adapter reset */
    struct agxw_g17_recovery Boot;
    struct agxw_g17_job_recovery Job;
} AGXW_G17R_RECOVERY_RECORD;

static VOID AgxwG17rV27CopyXray(const struct agxw_g17_boot *Boot, uint8_t *Dst, size_t Cap)
{
    const struct agxw_boot_backend_ops *be = agxw_boot_ops(Boot);
    if (be != NULL && be->copy_xray != NULL)
        be->copy_xray(Boot, Dst, Cap);
}

static uint32_t AgxwG17rV27CopyFaultWorkRegs(const struct agxw_g17_job *Job, uint8_t *Dst,
                                             size_t Cap, uint32_t *OutLen)
{
    const struct agxw_job_backend_ops *be;
    if (Job == NULL || Job->boot == NULL)
        return 0u;
    be = agxw_job_ops(Job);
    return (be->copy_fault_work_regs != NULL)
               ? be->copy_fault_work_regs(Job, Dst, Cap, OutLen)
               : 0u;
}

static uint64_t AgxwG17rProfileVaLimit(const AGXW_G17R_STATE *St)
{
    const struct agxw_hardware_profile *profile =
        (St != NULL && St->Adapter != NULL) ? AgxwHardwareProfile(St->Adapter) : NULL;
    if (profile != NULL && profile->uat.l0_bit >= 36u && profile->uat.l0_bit <= 48u)
        return UINT64_C(1) << profile->uat.l0_bit;
    return UINT64_C(1) << 42u;
}

static uint64_t AgxwG17rProfilePaLimit(const AGXW_G17R_STATE *St)
{
    const struct agxw_hardware_profile *profile =
        (St != NULL && St->Adapter != NULL) ? AgxwHardwareProfile(St->Adapter) : NULL;
    if (profile != NULL && profile->uat.oas >= 36u && profile->uat.oas <= 48u)
        return UINT64_C(1) << profile->uat.oas;
    return UINT64_C(1) << 42u;
}

static VOID AgxwG17rWriteTimestampPa(uint64_t Pa, uint64_t Ns)
{
    struct {
        MDL Mdl;
        PFN_NUMBER Pfn[2];
    } storage;
    PVOID mapped;

    if (Pa == 0u || (Pa & 7u) != 0u || ((Pa & (PAGE_SIZE - 1u)) + sizeof(uint64_t)) > PAGE_SIZE)
        return;
    RtlZeroMemory(&storage, sizeof(storage));
    MmInitializeMdl(&storage.Mdl, NULL, PAGE_SIZE);
    storage.Mdl.MdlFlags |= MDL_PAGES_LOCKED;
    MmGetMdlPfnArray(&storage.Mdl)[0] = (PFN_NUMBER)(Pa >> PAGE_SHIFT);
    mapped = MmMapLockedPagesSpecifyCache(&storage.Mdl, KernelMode, MmCached, NULL, FALSE,
                                          NormalPagePriority | MdlMappingNoExecute);
    if (mapped != NULL)
    {
        *(volatile uint64_t *)((PUCHAR)mapped + (Pa & (PAGE_SIZE - 1u))) = Ns;
        KeMemoryBarrier();
        MmUnmapLockedPages(mapped, &storage.Mdl);
    }
}

static uint64_t AgxwG17rReadHwTimestampDelta(const struct agxw_g17_job *Job,
                                             uint32_t Generation,
                                             BOOLEAN Fragment,
                                             uint64_t OverrideEnd)
{
    uint64_t taStart = 0u, taEnd = 0u, fragStart = 0u, fragEnd = 0u;
    uint64_t tsStart, tsEnd;

    if (Job == NULL || Generation == 0u)
        return 0u;
    KeMemoryBarrier();
    if (!agxw_g17_job_read_timestamps(Job, Generation, &taStart, &taEnd, &fragStart, &fragEnd))
        return 0u;
    tsStart = Fragment ? fragStart : taStart;
    tsEnd = OverrideEnd != 0u ? OverrideEnd : (Fragment ? fragEnd : taEnd);
    if (tsStart == 0u || tsEnd <= tsStart || (tsEnd - tsStart) >= UINT64_C(0x100000000))
        return 0u;
    return tsEnd - tsStart;
}

static AGXW_G17R_STATE *AgxwG17rState(PAGXW_ADAPTER Adapter)
{
    PVOID *slot;
    AGXW_G17R_STATE *st;

    if (!AgxwUsesAgx3Backend(Adapter))
        return NULL;
    slot = AgxwG17SessionRenderSlot(Adapter);
    st = slot != NULL ? (AGXW_G17R_STATE *)*slot : NULL;
    return st != NULL && st->Magic == AGXW_G17R_MAGIC ? st : NULL;
}

/* ---- Journal ------------------------------------------------------------------------ */

static VOID AgxwG17rJournalWorker(PVOID Context)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;

    if (st == NULL)
        return;
    (VOID)InterlockedExchange(&st->JournalWorkQueued, 0);
    AgxwG17RenderFlushJournal(st->Adapter);
}

static VOID AgxwG17rRequestFlush(AGXW_G17R_STATE *St)
{
    /* Registry writes need PASSIVE_LEVEL; never write while a DDI holds a push
     * lock in a critical region (APCs disabled). Defer to a system worker. */
    if (KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreApcsDisabled())
    {
        AgxwG17RenderFlushJournal(St->Adapter);
        return;
    }
    if (InterlockedCompareExchange(&St->JournalWorkQueued, 1, 0) == 0)
        ExQueueWorkItem(&St->JournalWork, DelayedWorkQueue);
}

/* Boot 2, item 18 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md
 * J1-J6): the routine record kinds of process and device churn, keyed by
 * DDI, which on boot 178 filled the 64-entry ring with dwm's restart loop.
 * NULL for every other record: failures, refusals and every other reason of
 * these DDIs are rare and always journalled. */
static volatile LONG *AgxwG17rChurnCount(AGXW_G17R_STATE *St, USHORT Ddi, USHORT Reason, LONG Status)
{
    if (Ddi == AGXW_G17_DDI_CREATE_PROCESS && Reason == AGXW_G17_REASON_RESERVATION &&
        Status == STATUS_PENDING)
        return &St->ChurnCounts[0];
    if (Ddi == AGXW_G17_DDI_NOTIFY && Reason == AGXW_G17_REASON_FENCE_REFUSED &&
        Status == AGXW_G17_FENCE_HELD)
        return &St->ChurnCounts[5];
    if (Reason != AGXW_G17_REASON_OK)
        return NULL;
    return Ddi == AGXW_G17_DDI_CREATE_PROCESS   ? &St->ChurnCounts[1]
           : Ddi == AGXW_G17_DDI_CREATE_DEVICE  ? &St->ChurnCounts[2]
           : Ddi == AGXW_G17_DDI_DESTROY_DEVICE ? &St->ChurnCounts[3]
           : Ddi == AGXW_G17_DDI_SET_ROOT       ? &St->ChurnCounts[4]
                                                : NULL;
}

static VOID AgxwG17rRecord(AGXW_G17R_STATE *St, USHORT Ddi, USHORT Reason, LONG Status,
                           ULONG Where, ULONGLONG Detail)
{
    volatile LONG *churn;
    KIRQL irql;

    /* Boot 2, item 17: AgxwG17RenderBindsDroppedLocked's refusal is the only
     * SUBMIT / BINDS_DROPPED record; its count survives the ring's wrap. */
    if (Ddi == AGXW_G17_DDI_SUBMIT && Reason == AGXW_G17_REASON_BINDS_DROPPED)
        (VOID)InterlockedIncrement(&St->BindsDroppedRefused);
    /* Boot 2, item 18: a churn kind is journalled for its first 16, then at
     * powers of two; skipped records leave the journal untouched (not dirty,
     * not urgent). The journalled entry carries the kind's running total in
     * where bits 16-31 (saturating), the cid field these DDIs always pass as
     * 0; nothing a caller wrote is lost. */
    /* Preserve pre-loss/pre-TDR ring entries: once the adapter is lost,
     * cap repetitive REASON_LOST entries to the first 4 so DWM submit retries
     * never overwrite the 64-entry ring or hammer ZwFlushKey. */
    if (Reason == AGXW_G17_REASON_LOST)
    {
        if (InterlockedIncrement(&St->LostJournalCount) > 4)
            return;
    }
    churn = AgxwG17rChurnCount(St, Ddi, Reason, Status);
    if (churn != NULL)
    {
        const ULONG count = (ULONG)InterlockedIncrement(churn);

        if (count > 16u && (count & (count - 1u)) != 0u)
            return;
        Where = (Where & 0xffffu) | ((count > 0xffffu ? 0xffffu : count) << 16);
    }
    KeAcquireSpinLock(&St->JournalLock, &irql);
    agxw_g17_ddi_journal_record(&St->Journal, Ddi, Reason, (int32_t)Status, Where, Detail);
    KeReleaseSpinLock(&St->JournalLock, irql);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    {
        /* Only genuine errors, faults, refusals, stalls, timeouts, or drops
         * force an immediate ZwFlushKey disk flush. Routine operational
         * milestones (handoffs, pool prewarm, VA reservations, single-page
         * binds, TIB/present records with NT_SUCCESS) stay on the 1 s
         * background writer so CriticalWorkQueue never stalls in the hive. */
        const BOOLEAN routine_ok =
            Reason == AGXW_G17_REASON_OK ||
            (Reason == AGXW_G17_REASON_FENCE_REFUSED && Status == AGXW_G17_FENCE_HELD) ||
            (NT_SUCCESS(Status) &&
             (Reason == AGXW_G17_REASON_REASSERTED ||
              Reason == AGXW_G17_REASON_RESERVATION ||
              Reason == AGXW_G17_REASON_REDIRECTED ||
              Reason == AGXW_G17_REASON_JOB_POOL ||
              Reason == AGXW_G17_REASON_HANDOFF ||
              Reason == AGXW_G17_REASON_SCRUB ||
              Reason == AGXW_G17_REASON_BINDING ||
              Reason == AGXW_G17_REASON_SINGLE_PAGE ||
              Reason == AGXW_G17_REASON_PARTIAL_LEAF ||
              Reason == AGXW_G17_REASON_DRIVER_RANGE_SKIP ||
              Reason == AGXW_G17_REASON_TIB ||
              Reason == AGXW_G17_REASON_WINDOW_BASE ||
              Reason == AGXW_G17_REASON_PRESENT_PACKET));
        if (!routine_ok)
        {
            (VOID)InterlockedExchange(&St->JournalUrgent, 1);
            AgxwG17rRequestFlush(St);
        }
    }
}

#define AGXW_G17R_COLD_FIRST_JOB 1
#define AGXW_G17R_COLD_PMP 2

/* Journal one thing once after each cold restart, with the time since it. */
static VOID AgxwG17rColdNote(AGXW_G17R_STATE *St, LONG Note, USHORT Ddi, USHORT Reason,
                             LONG Status, ULONG Where)
{
    if (InterlockedCompareExchange(&St->ColdNotes, 0, 0) == 0 ||
        (InterlockedAnd(&St->ColdNotes, ~Note) & Note) == 0)
        return;
    AgxwG17rRecord(St, Ddi, Reason, Status, Where,
                   (KeQueryInterruptTime() - St->ColdRestartEnd) / 10u);
}

_Use_decl_annotations_
VOID AgxwG17RenderJournal(PAGXW_ADAPTER Adapter, USHORT Ddi, USHORT Reason, LONG Status,
                          ULONG Where, ULONGLONG Detail)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st != NULL)
        AgxwG17rRecord(st, Ddi, Reason, Status, Where, Detail);
}

/* First-draw experiment: TRUE exactly once per session, for the first submit
 * AgxwUnifiedNoProducerRefuse lets through under the lift. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderFirstDrawPassFirst(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL && InterlockedCompareExchange(&st->FirstDrawPassMarked, 1, 0) == 0;
}

/* First-draw experiment: a submit refused for its private version. Every one
 * is counted; only counts 1, 2, 4, 8, ... are journalled (at most 32 entries
 * for any number of refusals), so the ring and its urgent flush are never
 * flooded. where = AGXW_UNIFIED_FD_WHERE_VERSION | Site, detail = count << 32 |
 * Version. */
_Use_decl_annotations_
VOID AgxwG17RenderJournalVersionRefused(PAGXW_ADAPTER Adapter, LONG Status, ULONG Site, ULONG Version)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->FirstDrawVersionRefused);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRIVATE_DATA, Status,
                   AGXW_UNIFIED_FD_WHERE_VERSION | Site, ((ULONGLONG)count << 32) | Version);
}

/* C1 (FAILURE-MODES-user-present-path.md P5, P6): one DxgkDdiPresent call of
 * a non-GDI context. The first 16 are journalled. The first is also flushed to
 * disk at once: synchronously here when the caller is at PASSIVE with APCs
 * enabled (the caller holds no driver lock), else by the journal work item. */
_Use_decl_annotations_
VOID AgxwG17RenderJournalPresentCall(PAGXW_ADAPTER Adapter, LONG Status, ULONG Where,
                                     ULONGLONG Detail)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG count;

    if (st == NULL)
        return;
    count = InterlockedIncrement(&st->PresentCalls);
    if (count <= 0 || count > 16)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_PRESENT,
                   NT_SUCCESS(Status) ? AGXW_G17_REASON_OK : AGXW_G17_REASON_PRESENT_REFUSED,
                   Status, Where, Detail);
    if (count == 1)
    {
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
        (VOID)InterlockedExchange(&st->JournalUrgent, 1);
        AgxwG17rRequestFlush(st);
    }
}

/* C2 (P3, P6): a present packet the user-present handler took. DeviceLock
 * held, so the flush goes to the work item. The first 16, and every one whose
 * fence could not be queued. */
_Use_decl_annotations_
VOID AgxwG17RenderJournalPresentPacket(PAGXW_ADAPTER Adapter, LONG Status, ULONG Where,
                                       ULONGLONG Detail)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG count;

    if (st == NULL)
        return;
    count = InterlockedIncrement(&st->PresentPackets);
    if (NT_SUCCESS(Status) && (count <= 0 || count > 16))
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRESENT_PACKET, Status, Where,
                   Detail);
}

/* C3: a present packet the TDR drain gate refused; counted, journalled at
 * counts 1, 2, 4, ... */
_Use_decl_annotations_
VOID AgxwG17RenderJournalPresentDrainRefused(PAGXW_ADAPTER Adapter, ULONG Flags, ULONG Fence)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->PresentDrainRefused);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PRESENT_DRAIN,
                   STATUS_INVALID_PARAMETER, Flags, ((ULONGLONG)count << 32) | Fence);
}

/* L4 (FAILURE-MODES-user-present-path-2.md Q10): a write set refused for a
 * direct primary the display references. DeviceLock held; counted, journalled
 * at counts 1, 2, 4, ... (layout at AGXW_G17_REASON_DIRECT_PRIMARY_BUSY). */
_Use_decl_annotations_
VOID AgxwG17RenderJournalDirectPrimaryBusy(PAGXW_ADAPTER Adapter, ULONG VmId, ULONG Site,
                                           BOOLEAN AllocationHeld, BOOLEAN RecordHeld,
                                           ULONGLONG GpuVa)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->DirectPrimaryBusy);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_DIRECT_PRIMARY_BUSY, STATUS_DEVICE_BUSY,
                   (VmId & 0xffu) | (AllocationHeld ? 1u << 8 : 0u) | (RecordHeld ? 1u << 9 : 0u) |
                       ((Site & 3u) << 10),
                   ((ULONGLONG)(count & 0xffffffu) << 40) | ((GpuVa >> 14) & UINT64_C(0xffffffffff)));
}

/* Part 4: a sticky-cause standard-primary flip dropped under R1 (the flip
 * worker, PASSIVE, no lock held). Counted, journalled at counts 1, 2, 4, ...
 * (layout at AGXW_G17_REASON_STICKY_DROP). */
_Use_decl_annotations_
VOID AgxwG17RenderJournalStickyDrop(PAGXW_ADAPTER Adapter, ULONG Cause, ULONG64 Generation)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->StickyDrops);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_PRESENT, AGXW_G17_REASON_STICKY_DROP, 0, Cause,
                   ((ULONGLONG)count << 32) | (Generation & 0xffffffffu));
}

/* Q12: a 16 KiB aperture table address resolved to its raw pages. DeviceLock
 * held; counted, journalled at counts 1, 2, 4, ... (layout at
 * AGXW_G17_REASON_RAW_TABLE_PAGE). */
_Use_decl_annotations_
VOID AgxwG17RenderJournalRawTablePage(PAGXW_ADAPTER Adapter, ULONG Where, ULONGLONG RawPhysical)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG frame = RawPhysical >> 14;
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->RawTablePages);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_RAW_TABLE_PAGE, 0, Where,
                   ((ULONGLONG)count << 32) | (frame > 0xffffffffu ? 0xffffffffu : frame));
}

/* Rule B: the twin reserve exhausted. DeviceLock held; counted, journalled
 * at counts 1, 2, 4, ... (layout at AGXW_G17_REASON_TWIN_RESERVE_EXHAUSTED). */
_Use_decl_annotations_
VOID AgxwG17RenderJournalTwinExhausted(PAGXW_ADAPTER Adapter, ULONG ProcessTwins, ULONG ReserveInUse,
                                       ULONG64 ProcessId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG count;

    if (st == NULL)
        return;
    count = (ULONG)InterlockedIncrement(&st->TwinExhaustions);
    if (count == 0u || (count & (count - 1u)) != 0u)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_TWIN_RESERVE_EXHAUSTED, 0,
                   (ProcessTwins > 0xffffu ? 0xffffu : ProcessTwins) |
                       ((ReserveInUse > 0xffffu ? 0xffffu : ReserveInUse) << 16),
                   ((ULONGLONG)count << 32) | (ProcessId & 0xffffffffu));
}

_Use_decl_annotations_
VOID AgxwG17RenderJournalUrgent(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st != NULL)
    {
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
        (VOID)InterlockedExchange(&st->JournalUrgent, 1);
    }
}

/* G15H: a CreateDevice failure or a DestroyDevice exit is the decisive marker
 * after a death, when the completion thread may not flush again (lost, or
 * wedged). Written through at most once a second so a retry storm never sits
 * in the registry; inside that second it only marks the journal dirty. */
_Use_decl_annotations_
VOID AgxwG17RenderNoteDeviceDdi(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG now;

    if (st == NULL || !AgxwG17rIsV27Recoverable(st->Boot))
        return;
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
    now = KeQueryInterruptTime();
    if (now - (ULONGLONG)InterlockedCompareExchange64(&st->HdDeviceFlushTime, 0, 0) < 10000000u)
        return;
    (VOID)InterlockedExchange64(&st->HdDeviceFlushTime, (LONG64)now);
    (VOID)InterlockedExchange(&st->JournalUrgent, 1);
    AgxwG17rRequestFlush(st);
}

/* 0.20.3.0 U2b: TRUE the first time an adapter query's (type, status) pair is seen, so the caller journals it
 * then and only counts its repeats. A type of 64 or more, or an adapter without G17 state, is always new. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderJournalQueryFirst(PAGXW_ADAPTER Adapter, ULONG Type, LONG Status)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG bit;
    BOOLEAN first;
    KIRQL irql;

    if (st == NULL || Type >= 64u)
        return TRUE;
    bit = 1ull << Type;
    KeAcquireSpinLock(&st->JournalLock, &irql);
    if (NT_SUCCESS(Status))
    {
        first = (st->QaiSucceeded & bit) == 0u;
        st->QaiSucceeded |= bit;
    }
    else
    {
        first = (st->QaiFailed & bit) == 0u || st->QaiFailedStatus[Type] != Status;
        st->QaiFailed |= bit;
        st->QaiFailedStatus[Type] = Status;
    }
    KeReleaseSpinLock(&st->JournalLock, irql);
    return first;
}

/* 0.20.3.0 U2c: whether a failing adapter query writes the probe record now: on its first (type, status), then at
 * most once a second. TRUE (as released) for an adapter without G17 state. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderQueryFailureWriteDue(PAGXW_ADAPTER Adapter, BOOLEAN FirstPair)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG now, last;

    if (st == NULL)
        return TRUE;
    now = KeQueryInterruptTime();
    last = (ULONGLONG)InterlockedCompareExchange64(&st->QaiFailureLastWrite, 0, 0);
    if (!FirstPair && last != 0u && now - last < 10000000u)
        return FALSE;
    (VOID)InterlockedExchange64(&st->QaiFailureLastWrite, (LONG64)now);
    return TRUE;
}

static VOID AgxwG17rSchedulePersist(AGXW_G17R_STATE *St, struct agxw_g17_job *Job, LONG Result)
{
    /* Boot 2, L8 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md
     * L8-1..L8-4): AgxwG17SessionPersistJob makes the job it is handed the
     * one AgxwJobTrace is written from, from then on. A job never published
     * (an open refused, BUSY once the boot's one job graph is taken) never
     * replaces a published job's trace, scheduled, written or still to come:
     * the diagnosis needs the accepted job's. The refusal itself stays in the
     * journal (JOB_OPEN / JOB_OPEN_FAILED) and the refusal record. With no
     * published job yet, the refused job's trace is the only evidence: kept. */
    if (Job != NULL && !Job->published && St->PublishedJobSeen)
    {
        (VOID)InterlockedIncrement(&St->PersistRefusedKept);
        (VOID)InterlockedExchange(&St->JournalDirty, 1);
        return;
    }
    if (Job != NULL && Job->published)
        St->PublishedJobSeen = TRUE;
    St->PersistJob = Job;
    St->PersistResult = Result;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&St->PersistPending, 1);
    (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    AgxwG17rRequestFlush(St);
}

/* ---- Refusal evidence (0.19.18.0, FAILURE-MODES-refusal-evidence.md) ----------------- */

#define AGXW_G17R_REFUSAL_ATTEMPTS 4

/* DeviceLock held: a command check refused, with `Evidence` (the job's
 * `refusal`, or a compute refusal the miniport made itself: framing, or no
 * render job yet). Account it in the ledger (the boot's first is kept whole,
 * the rest are counted), journal the REFUSAL line after the caller's own,
 * and arm the flush. No registry access here (P1). */
static VOID AgxwG17rNoteEvidence(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot,
                                 USHORT Ddi, uint32_t Site,
                                 const struct ntasi_kmd_uapi_cmd_header *Header,
                                 const void *Payload, uint32_t Bytes, UINT Fence, ULONG ContextId,
                                 const struct agxw_g17_job_refusal *Evidence)
{
    struct agxw_g17_refusal_origin origin;
    struct agxw_g17_refusal_note note;
    uint32_t n = 0u;

    if (Evidence == NULL || Evidence->status == 0)
        return; /* C3: not a command check */
    /* C1, L1: exactly the bytes received, header first. */
    if (Header != NULL && Bytes <= AGXW_G17R_PAYLOAD_MAX && (Bytes == 0u || Payload != NULL))
    {
        RtlCopyMemory(St->RefusalCommand, Header, sizeof(*Header));
        if (Bytes != 0u)
            RtlCopyMemory(St->RefusalCommand + sizeof(*Header), Payload, Bytes);
        n = (uint32_t)sizeof(*Header) + Bytes;
    }
    RtlZeroMemory(&origin, sizeof(origin));
    origin.site = Site;
    origin.generation = Vm->Job != NULL ? Vm->Job->generation : 0u;
    origin.fence = Fence;
    origin.vm_slot = Slot;
    origin.ttbat_context = Vm->Context;
    origin.context_id = ContextId;
    origin.ordinal = Vm->Ordinal;
    origin.first_generation = Vm->FirstGeneration;
    origin.handoff = Vm->Ordinal > 1u ? 1u : 0u;
    origin.keep_payload = St->PersistRefusedPayload ? 1u : 0u; /* L2 */
    origin.process_ordinal = AgxwProcessOrdinalLocked(St->Adapter, Vm->Process); /* K1 */
    origin.owner_pid = (uint64_t)(ULONG_PTR)AgxwProcessOwnerPidLocked(St->Adapter, Vm->Process);
    origin.interrupt_time = KeQueryInterruptTime();
    agxw_g17_refusal_account(&St->Refusals, n != 0u ? St->RefusalCommand : NULL, n, Evidence,
                             &origin, &note);
    if (note.journal)
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_REFUSAL, note.status, note.where, note.detail);
    (VOID)InterlockedExchange(&St->RefusalCountValue, (LONG)note.count);
    if (note.captured)
    {
        KeMemoryBarrier(); /* P2: the record before its flag */
        (VOID)InterlockedExchange(&St->RefusalRecordPending, 1);
    }
    (VOID)InterlockedExchange(&St->RefusalCountPending, 1);
    (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    AgxwG17rRequestFlush(St);
}

/* The job's own command check refused (`Vm->Job->refusal`). */
static VOID AgxwG17rNoteRefusal(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot,
                                USHORT Ddi, uint32_t Site,
                                const struct ntasi_kmd_uapi_cmd_header *Header,
                                const void *Payload, uint32_t Bytes, UINT Fence, ULONG ContextId)
{
    if (Vm->Job == NULL)
        return;
    AgxwG17rNoteEvidence(St, Vm, Slot, Ddi, Site, Header, Payload, Bytes, Fence, ContextId,
                         &Vm->Job->refusal);
}

/* 0.19.20.0 (FAILURE-MODES-g17-compute.md F69-F71): a COMPUTE the miniport
 * refused itself (framing, or no render job yet), with the compute evidence
 * the job core would have made. `Words` = the header's barriers and size
 * (framing), else 0. */
static VOID AgxwG17rNoteComputeRefusal(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot,
                                       const struct ntasi_kmd_uapi_cmd_header *Header,
                                       const void *Payload, uint32_t Bytes, UINT Fence,
                                       ULONG ContextId, uint32_t Step, int32_t Result,
                                       int32_t Status)
{
    struct agxw_g17_job_refusal evidence;

    RtlZeroMemory(&evidence, sizeof(evidence));
    agxw_g17_job_compute_evidence(Vm->Job, Payload, Bytes, Step, Result, Status, &evidence);
    if (Step == AGXW_G17_JOB_COMPUTE_STEP_FRAMING && Header != NULL)
        evidence.command[3] = (uint64_t)Header->vdm_barrier | ((uint64_t)Header->cdm_barrier << 16) |
                              ((uint64_t)Header->size << 32);
    AgxwG17rNoteEvidence(St, Vm, Slot, AGXW_G17_DDI_SUBMIT, AGXW_G17_REFUSAL_SITE_SUBMIT, Header,
                         Payload, Bytes, Fence, ContextId, &evidence);
}

/* F107, DeviceLock held, after a render generation was published: one TIB
 * line when its tib_blocks differs from the job's previous generation (and
 * for the job's first), so a hardware journal names the tib per generation. */
static VOID AgxwG17rNoteTib(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm, ULONG Slot)
{
    const struct agxw_g17_job *job = Vm->Job;
    uint32_t gen, tib, previous;

    if (job == NULL)
        return;
    gen = job->submitted_generation != 0u ? job->submitted_generation : job->inflight_generation;
    if (gen == 0u)
        return;
    tib = (uint32_t)job->parameters.tib_blocks;
    previous = St->TibJob == job ? St->LastTib : AGXW_G17R_TIB_NONE;
    if (previous == tib)
        return;
    St->TibJob = job;
    St->LastTib = tib;
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_TIB, STATUS_SUCCESS,
                   AGXW_G17R_WHERE(Slot, Vm->Context, 0),
                   ((ULONGLONG)gen << 32) | ((ULONGLONG)(previous & 0xffffu) << 16) |
                       (tib & 0xffffu));
}

/* 0.19.20.0 (FAILURE-MODES-g17-compute.md N2, F84), the job's read_physical:
 * the compute stream words at `Physical`, which the job translated through
 * the client VM after the translator proved the range readable. The same
 * bounded cached alias as the DMA-buffer fetch (AppleAgxWddmSubmit.c
 * AgxwSubmitReadPhysical): the UMD writes the stream through its cached Lock2
 * mapping, so a physical MmCopyMemory alias could miss dirty lines. Called
 * under DeviceLock at PASSIVE (submit, service). */
static int AgxwG17rReadPhysical(void *Context, uint64_t Physical, void *Out, uint32_t Bytes)
{
    typedef struct _AGXW_G17R_READ_MDL {
        MDL Mdl;
        PFN_NUMBER Pfn[AGXW_G17R_PAGE / PAGE_SIZE];
    } AGXW_G17R_READ_MDL;
    AGXW_G17R_READ_MDL read;
    PMDL mdl = &read.Mdl;
    PPFN_NUMBER pfns;
    const uint64_t mask = PAGE_SIZE - 1u;
    uint64_t base;
    SIZE_T offset;
    ULONG pages;
    PVOID mapped;

    if (Out == NULL || Bytes == 0u || Bytes > AGXW_G17R_PAGE ||
        KeGetCurrentIrql() > APC_LEVEL || Physical == 0u || Physical >= (UINT64_C(1) << 48) ||
        (Physical & (AGXW_G17R_PAGE - 1u)) + Bytes > AGXW_G17R_PAGE)
        return -1;
    /* Invariant S8: never alias WC Local Segment 2 carveout pages as MmCached.
     * Use the persistent 16-entry RO+WC page cache for full 16 KiB carveout
     * pages so M5 compute stream validation avoids per-4KiB MmMapIoSpaceEx /
     * MmUnmapIoSpace cross-CPU TLB shootdown IPIs. */
    {
        PAGXW_ADAPTER adapter = AgxwG17SessionPlatformAdapter(Context);
        if (adapter != NULL && AgxwG17LocalPoolReady(adapter) &&
            adapter->BackingPoolPartition.vidmm_local_size != 0u &&
            Physical >= adapter->BackingPoolPartition.vidmm_local_base &&
            Physical - adapter->BackingPoolPartition.vidmm_local_base <
                adapter->BackingPoolPartition.vidmm_local_size &&
            (uint64_t)Bytes <=
                adapter->BackingPoolPartition.vidmm_local_size -
                (Physical - adapter->BackingPoolPartition.vidmm_local_base))
        {
            AGXW_G17R_STATE *st = AgxwG17rState(adapter);
            uint64_t physPage16k = Physical & ~((uint64_t)AGXW_G17R_PAGE - 1u);
            SIZE_T off16k = (SIZE_T)(Physical - physPage16k);
            if (st != NULL &&
                InterlockedCompareExchange(&st->SmcPollStopping, 0, 0) == 0 &&
                physPage16k >= adapter->BackingPoolPartition.vidmm_local_base &&
                physPage16k - adapter->BackingPoolPartition.vidmm_local_base <=
                    adapter->BackingPoolPartition.vidmm_local_size - AGXW_G17R_PAGE)
            {
                const ULONG set = (ULONG)((physPage16k >> 14u) & 63u);
                ULONG hit = 2u;
                ULONG victim = 0u;
                PVOID mappedSlot = NULL;

                KeEnterCriticalRegion();
                ExAcquirePushLockExclusive(&st->ReadPhysCacheLock);
                for (ULONG w = 0u; w < 2u; w++)
                {
                    if (st->ReadPhysCache[set][w].Mapping != NULL &&
                        st->ReadPhysCache[set][w].PhysPage == physPage16k)
                    {
                        hit = w;
                        break;
                    }
                }
                if (hit < 2u)
                {
                    st->ReadPhysCache[set][hit].LastUseSeq = ++st->ReadPhysCacheSeq;
                    mappedSlot = st->ReadPhysCache[set][hit].Mapping;
                }
                else
                {
                    PHYSICAL_ADDRESS mapPa;
                    PVOID newMap;
                    if (st->ReadPhysCache[set][0].Mapping == NULL)
                        victim = 0u;
                    else if (st->ReadPhysCache[set][1].Mapping == NULL)
                        victim = 1u;
                    else
                        victim = (st->ReadPhysCache[set][0].LastUseSeq <=
                                  st->ReadPhysCache[set][1].LastUseSeq)
                                     ? 0u
                                     : 1u;
                    if (st->ReadPhysCache[set][victim].Mapping != NULL)
                    {
                        MmUnmapIoSpace(st->ReadPhysCache[set][victim].Mapping, AGXW_G17R_PAGE);
                        st->ReadPhysCache[set][victim].Mapping = NULL;
                        st->ReadPhysCache[set][victim].PhysPage = 0u;
                    }
                    mapPa.QuadPart = (LONGLONG)physPage16k;
                    newMap = MmMapIoSpaceEx(
                        mapPa, AGXW_G17R_PAGE, PAGE_READONLY | PAGE_WRITECOMBINE);
                    if (newMap != NULL)
                    {
                        st->ReadPhysCache[set][victim].PhysPage = physPage16k;
                        st->ReadPhysCache[set][victim].Mapping = newMap;
                        st->ReadPhysCache[set][victim].LastUseSeq = ++st->ReadPhysCacheSeq;
                        mappedSlot = newMap;
                    }
                }
                if (mappedSlot != NULL)
                {
                    KeMemoryBarrier();
                    RtlCopyMemory(Out, (const uint8_t *)mappedSlot + off16k, Bytes);
                    KeMemoryBarrier();
                    ExReleasePushLockExclusive(&st->ReadPhysCacheLock);
                    KeLeaveCriticalRegion();
                    return 0;
                }
                ExReleasePushLockExclusive(&st->ReadPhysCacheLock);
                KeLeaveCriticalRegion();
                return -1;
            }
            PHYSICAL_ADDRESS mappingPhys;
            SIZE_T localOff = (SIZE_T)(Physical & mask);
            SIZE_T localBytes = (localOff + Bytes + PAGE_SIZE - 1u) & ~(SIZE_T)mask;
            PVOID ioMapped;

            if (localBytes == 0u || localBytes > AGXW_G17R_PAGE)
                return -1;
            mappingPhys.QuadPart = (LONGLONG)(Physical & ~mask);
            ioMapped = MmMapIoSpaceEx(mappingPhys, localBytes, PAGE_READONLY | PAGE_WRITECOMBINE);
            if (ioMapped == NULL)
                return -1;
            KeMemoryBarrier();
            RtlCopyMemory(Out, (const uint8_t *)ioMapped + localOff, Bytes);
            KeMemoryBarrier();
            MmUnmapIoSpace(ioMapped, localBytes);
            return 0;
        }
    }
    /* The compute stream resides in the declared read set already cleaned/WC-
     * released before AgxwG17RenderSubmitLocked; try MmCopyMemory first to
     * avoid global System-PTE allocation and cross-CPU TLB shootdown IPIs. */
    {
        MM_COPY_ADDRESS copyAddr;
        SIZE_T copied = 0u;
        copyAddr.PhysicalAddress.QuadPart = (LONGLONG)Physical;
        if (NT_SUCCESS(MmCopyMemory(Out, copyAddr, Bytes, MM_COPY_MEMORY_PHYSICAL, &copied)) &&
            copied == Bytes)
            return 0;
    }
    offset = (SIZE_T)(Physical & mask);
    pages = (ULONG)((offset + Bytes + PAGE_SIZE - 1u) >> PAGE_SHIFT);
    if (pages == 0u || pages > AGXW_G17R_PAGE / PAGE_SIZE)
        return -1;
    base = Physical & ~mask;
    RtlZeroMemory(&read, sizeof(read));
    MmInitializeMdl(mdl, NULL, (SIZE_T)pages * PAGE_SIZE);
    pfns = MmGetMdlPfnArray(mdl);
    if (pfns == NULL)
        return -1;
    for (ULONG page = 0u; page < pages; page++)
        pfns[page] = (PFN_NUMBER)((base + (uint64_t)page * PAGE_SIZE) >> PAGE_SHIFT);
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    mapped = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                          NormalPagePriority | MdlMappingNoExecute);
    if (mapped == NULL)
        return -1;
    KeFlushIoBuffers(mdl, TRUE, TRUE);
    KeMemoryBarrier();
    RtlCopyMemory(Out, (const uint8_t *)mapped + offset, Bytes);
    KeMemoryBarrier();
    KeFlushIoBuffers(mdl, TRUE, TRUE);
    MmUnmapLockedPages(mapped, mdl);
    return 0;
}

static UCHAR AgxwG17rClassifyComputePayload(const void *Payload, uint32_t Bytes)
{
    const uint8_t *raw = (const uint8_t *)Payload;
    uint32_t flags = 0u;

    if (raw == NULL || Bytes < sizeof(flags))
        return 0u;
    if (Bytes >= AGXW_G17_UAPI_COMPUTE_SCS_LAYOUT + 8u)
    {
        uint64_t layout = 0u;
        RtlCopyMemory(&layout, raw + AGXW_G17_UAPI_COMPUTE_SCS_LAYOUT, sizeof(layout));
        if (((layout >> 32) & UINT64_C(0xffffffff)) != 0u)
            return 2u;
    }
    if (Bytes >= AGXW_G17_UAPI_COMPUTE_UNSUPPORTED + 16u)
    {
        uint64_t ift = 0u;
        RtlCopyMemory(&ift, raw + AGXW_G17_UAPI_COMPUTE_UNSUPPORTED + 8u, sizeof(ift));
        if (ift != 0u)
            return 2u;
    }
    RtlCopyMemory(&flags, raw, sizeof(flags));
    if ((flags & (1u << 2)) != 0u) /* DRM_ASAHI_COMPUTE_AS_BUILD */
        return 1u;
    return 0u;
}

static BOOLEAN AgxwG17rIsLongComputePayload(const void *Payload, uint32_t Bytes)
{
    uint32_t flags = 0u;

    if (Payload == NULL || Bytes < sizeof(flags))
        return FALSE;
    RtlCopyMemory(&flags, Payload, sizeof(flags));
    if ((flags & (1u << 2)) != 0u) /* DRM_ASAHI_COMPUTE_AS_BUILD */
        return TRUE;
    if (Bytes > sizeof(struct ntasi_kmd_uapi_cmd_compute))
        return TRUE;
    return FALSE;
}

/* PASSIVE, FlushOwner, no driver lock (P1): the boot's first refused command,
 * written and flushed at once (P4); the count, before the journal block so
 * the journal's urgent flush covers it. A failed write is retried at the
 * next flush (P3). */
static VOID AgxwG17rPersistRefusal(AGXW_G17R_STATE *St)
{
    const LONG record = InterlockedExchange(&St->RefusalRecordPending, 0);
    const LONG count = InterlockedExchange(&St->RefusalCountPending, 0);
    NTSTATUS status;

    if (record == 0 && count == 0)
        return;
    if (record != 0)
        St->Refusals.record.persist_attempts = (uint32_t)St->RefusalAttempts++;
    status = AgxwWriteG17RefusalEvidence(
        St->Adapter, record != 0 ? &St->Refusals.record : NULL,
        (ULONG)InterlockedCompareExchange(&St->RefusalCountValue, 0, 0), record != 0);
    if (NT_SUCCESS(status))
        return;
    if (record != 0 && St->RefusalAttempts < AGXW_G17R_REFUSAL_ATTEMPTS)
        (VOID)InterlockedExchange(&St->RefusalRecordPending, 1);
    (VOID)InterlockedExchange(&St->RefusalCountPending, 1);
}

/* REFUSALS-FATAL bug 4: the SetRoot counts, next to the journal in the
 * driver key (PASSIVE, the flush owner), once any SetRoot has been seen.
 * They survive the journal ring's wrap; the end-of-boot read takes them from
 * `reg query`. AgxwSetRootLastNumEntries is the SetRoot trace's own
 * SetRootNumEntries (the last NumEntries a SetRoot carried, -1 for none). */
static VOID AgxwG17rWriteSetRootCounts(AGXW_G17R_STATE *St, HANDLE Key)
{
    static const PCWSTR names[7] = {L"AgxwSetRootDesiredEmptyBinds", L"AgxwSetRootEntryCountMarks",
                                    L"AgxwSetRootNotReadyMarks", L"AgxwSetRootPublishFailedMarks",
                                    L"AgxwSetRootEntryCountHonoured", L"AgxwSetRootEntriesValidWhenForced",
                                    L"AgxwSetRootLastNumEntries"};
    UNICODE_STRING name;
    ULONG values[7];
    ULONG i;

    values[0] = (ULONG)InterlockedCompareExchange(&St->SetRootDesiredEmptyBinds, 0, 0);
    values[1] = (ULONG)InterlockedCompareExchange(&St->SetRootEntryCountMarks, 0, 0);
    values[2] = (ULONG)InterlockedCompareExchange(&St->SetRootNotReadyMarks, 0, 0);
    values[3] = (ULONG)InterlockedCompareExchange(&St->SetRootPublishFailedMarks, 0, 0);
    values[4] = (ULONG)InterlockedCompareExchange(&St->SetRootEntryCountHonoured, 0, 0);
    values[5] = (ULONG)InterlockedCompareExchange(&St->SetRootEntriesValidWhenForced, 0, 0);
    values[6] = (ULONG)InterlockedCompareExchange(&St->Adapter->SetRootNumEntries, 0, 0);
    if (InterlockedCompareExchange(&St->Adapter->SetRootCalls, 0, 0) == 0)
        return;
    for (i = 0; i < 7u; i++)
    {
        RtlInitUnicodeString(&name, names[i]);
        (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &values[i], (ULONG)sizeof(values[i]));
    }
}

/* Boot 2 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md W12,
 * C1-C5): counts that must survive the journal ring's wrap, as driver-key
 * REG_DWORDs next to the journal, at every journal write (PASSIVE, the flush
 * owner), from the first write on; not inside AgxwG17rWriteSetRootCounts,
 * which waits for a SetRoot. A refusal or failure makes the write urgent
 * (written and ZwFlushKey'd at once); others, at most once a second. The
 * adapter's counters are not reset by a TDR; the next boot's first journal
 * write replaces them.
 * - AgxwWalkedSlotsRetired: walked TTBAT contexts whose VM went, retired
 *   until reboot (M3's call (c)); AgxwWalkedHandOffsRefused: hand-offs
 *   refused because the retained job's context was walked.
 * - Item 17: AgxwRefusedFence{Seen,Completed,Covered,LateSilenced,Overflow}
 *   (178-fence's adapter counters); AgxwSubmitOutOfOrder (F1);
 *   AgxwNoProducerRefused, the total over the kinds (the lift's
 *   refusals, reason 45); AgxwBindsDroppedRefused (reason 40). */
static VOID AgxwG17rWriteBoot2Counts(AGXW_G17R_STATE *St, HANDLE Key)
{
    static const PCWSTR names[22] = {
        L"AgxwWalkedSlotsRetired",   L"AgxwWalkedHandOffsRefused", L"AgxwRefusedFenceSeen",
        L"AgxwRefusedFenceCompleted",   L"AgxwRefusedFenceCovered",      L"AgxwRefusedFenceLateSilenced",
        L"AgxwRefusedFenceOverflow",    L"AgxwSubmitOutOfOrder",         L"AgxwNoProducerRefused",
        L"AgxwBindsDroppedRefused",  L"AgxwPersistRefusedKept",    L"AgxwHandOffSwitches",
        L"AgxwContainedLoses",       L"AgxwContainedCommands",     L"AgxwGlobalLoses",
        L"AgxwContainedLastPid",     L"AgxwContainedLastSite",     L"AgxwLegacyGlobalLose",
        L"AgxwG17HelperHolds",       L"AgxwG17HelperHoldLongestMs",
        L"AgxwG17HelperHoldExpired", L"AgxwG17HelperHoldLastPid"};
    PAGXW_ADAPTER adapter = St->Adapter;
    UNICODE_STRING name;
    ULONG values[22];
    ULONG i;

    values[0] = (ULONG)InterlockedCompareExchange(&St->WalkedSlotsRetired, 0, 0);
    values[1] = (ULONG)InterlockedCompareExchange(&St->WalkedHandOffsRefused, 0, 0);
    values[2] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceSeen, 0, 0);
    values[3] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceCompleted, 0, 0);
    values[4] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceCovered, 0, 0);
    values[5] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceLateSilenced, 0, 0);
    values[6] = (ULONG)InterlockedCompareExchange(&adapter->RefusedFenceOverflow, 0, 0);
    values[7] = (ULONG)InterlockedCompareExchange(&adapter->SubmitOutOfOrder, 0, 0);
    values[8] = 0u;
    for (i = 0; i < AGXW_UNIFIED_NP_KINDS; i++)
        values[8] += (ULONG)InterlockedCompareExchange(&adapter->J813NoProducerRefused[i], 0, 0);
    values[9] = (ULONG)InterlockedCompareExchange(&St->BindsDroppedRefused, 0, 0);
    values[10] = (ULONG)InterlockedCompareExchange(&St->PersistRefusedKept, 0, 0); /* L8 */
    values[11] = (ULONG)InterlockedCompareExchange(&St->HandOffSwitches, 0, 0);
    values[12] = (ULONG)InterlockedCompareExchange(&St->ContainedLoses, 0, 0);
    values[13] = (ULONG)InterlockedCompareExchange(&St->ContainedCommands, 0, 0);
    values[14] = (ULONG)InterlockedCompareExchange(&St->GlobalLoses, 0, 0);
    values[15] = (ULONG)InterlockedCompareExchange(&St->ContainedLastPid, 0, 0);
    values[16] = (ULONG)InterlockedCompareExchange(&St->ContainedLastSite, 0, 0);
    values[17] = St->LegacyGlobalLose ? 1u : 0u;
    values[18] = (ULONG)InterlockedCompareExchange(&St->HelperHolds, 0, 0);
    values[19] = (ULONG)InterlockedCompareExchange(&St->HelperHoldLongestMs, 0, 0);
    values[20] = (ULONG)InterlockedCompareExchange(&St->HelperHoldExpired, 0, 0);
    values[21] = (ULONG)InterlockedCompareExchange(&St->HelperHoldLastPid, 0, 0);
    for (i = 0; i < RTL_NUMBER_OF(values); i++)
    {
        RtlInitUnicodeString(&name, names[i]);
        (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &values[i], (ULONG)sizeof(values[i]));
    }
}

/* 0.48.0.0: Pure-integer IEEE-754 binary32 -> deci-Celsius (no kernel FPU)
 * and passive 1 Hz SMC GPU temperature/thermal-cap reader (Tg04 + TVD0). */

/* GUID_DEVINTERFACE_APPLE_PMP ({c94a6e71-41b3-4f82-9e55-8a31d7f04b12}) */
static const GUID AgxwG17rPmpGuid = {
    0xc94a6e71u, 0x41b3u, 0x4f82u,
    { 0x9eu, 0x55u, 0x8au, 0x31u, 0xd7u, 0xf0u, 0x4bu, 0x12u }
};

#define AGXW_PMP_IOCTL_AGX_HANDSHAKE \
    CTL_CODE(0x8A50u, 0x801u, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define AGXW_PMP_IOCTL_SET_GPU_BUSY \
    CTL_CODE(0x8A50u, 0x802u, METHOD_BUFFERED, FILE_ANY_ACCESS)

#pragma pack(push, 1)
typedef struct _AGXW_PMP_AGX_IN {
    UINT32 Enable;
    UINT32 Flags;
} AGXW_PMP_AGX_IN;

typedef struct _AGXW_PMP_AGX_OUT {
    INT32  Result;
    UINT32 AgxBit;
    UINT32 AgxId;
    UINT32 Reserved;
    UINT64 PsReqWord;
    UINT64 PsAckWord;
    UINT64 PmpStatusWord;
} AGXW_PMP_AGX_OUT;

typedef struct _AGXW_PMP_BUSY_IN {
    UINT32 Busy;
    UINT32 Reserved;
} AGXW_PMP_BUSY_IN;
#pragma pack(pop)

static BOOLEAN AgxwG17rSmcFloatToScaled(ULONG Bits, ULONG Scale, ULONG MaxOut, ULONG *OutVal)
{
    ULONG sign = (Bits >> 31) & 1u;
    LONG expRaw = (LONG)((Bits >> 23) & 0xFFu);
    ULONG frac = Bits & 0x7FFFFFu;
    LONG shift;
    ULONGLONG num;

    if (OutVal == NULL || sign != 0u || expRaw == 0xFF)
        return FALSE;
    if (expRaw == 0)
    {
        *OutVal = 0u;
        return TRUE;
    }
    shift = expRaw - 127 - 23;
    num = ((1ULL << 23) | (ULONGLONG)frac) * (ULONGLONG)Scale;
    if (shift >= 0)
    {
        if (shift > 30)
            return FALSE;
        num <<= (ULONG)shift;
    }
    else
    {
        ULONG rshift = (ULONG)(-shift);
        if (rshift >= 63u)
            num = 0u;
        else
            num = (num + (1ULL << (rshift - 1u))) >> rshift;
    }
    if (num > (ULONGLONG)MaxOut)
        return FALSE;
    *OutVal = (ULONG)num;
    return TRUE;
}

/* SMC worker only. While AppleSmcGpio stops (a driver update, for example) a
 * request can stay without an answer, and AgxwG17RenderStopThermal waits for the
 * worker. So a request has a limited time, that time is given once in a pass, and
 * no request starts any more once the worker has to stop. */
static BOOLEAN AgxwG17rReadSmcFloatBits(AGXW_G17R_STATE *St,
                                        const char Key[4], ULONG *OutBits,
                                        BOOLEAN *OutIoctlFailed)
{
    APPLE_SMCGPIO_DIAG_IN inBuf;
    APPLE_SMCGPIO_DIAG_OUT outBuf;
    NTSTATUS status;

    if (OutIoctlFailed != NULL)
        *OutIoctlFailed = FALSE;
    if (St->SmcNoAnswer ||
        InterlockedCompareExchange(&St->SmcPollStopping, 0, 0) != 0)
    {
        if (OutIoctlFailed != NULL)
            *OutIoctlFailed = TRUE;
        return FALSE;
    }
    RtlZeroMemory(&inBuf, sizeof(inBuf));
    inBuf.Version = APPLE_SMCGPIO_DIAG_VERSION;
    inBuf.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    inBuf.Key[0] = (UCHAR)Key[0];
    inBuf.Key[1] = (UCHAR)Key[1];
    inBuf.Key[2] = (UCHAR)Key[2];
    inBuf.Key[3] = (UCHAR)Key[3];
    inBuf.Size = 4u;

    status = AppleSmcClientCall(&St->SmcClient, &inBuf, &outBuf,
                                APPLE_SMC_CLIENT_IOCTL_TIMEOUT_MS);
    if (!NT_SUCCESS(status))
    {
        if (status == STATUS_CANCELLED || status == STATUS_DEVICE_NOT_READY ||
            AppleSmcClientIsTransportGoneStatus(status))
            St->SmcNoAnswer = TRUE;
        if (OutIoctlFailed != NULL && status != STATUS_UNSUCCESSFUL)
            *OutIoctlFailed = TRUE;
        return FALSE;
    }
    if (outBuf.Size < 4u)
        return FALSE;
    *OutBits = (ULONG)outBuf.Data[0] | ((ULONG)outBuf.Data[1] << 8) |
               ((ULONG)outBuf.Data[2] << 16) | ((ULONG)outBuf.Data[3] << 24);
    return TRUE;
}

static BOOLEAN AgxwG17rReadSmcKeyTemp(AGXW_G17R_STATE *St,
                                     const char Key[4], LONG *OutDeciC,
                                     BOOLEAN *OutIoctlFailed)
{
    ULONG bits = 0u;
    int32_t dc = 0;

    if (!AgxwG17rReadSmcFloatBits(St, Key, &bits, OutIoctlFailed))
        return FALSE;
    if (!AppleSmcFloatBitsToDeciC((uint32_t)bits, &dc) || dc > 1350)
        return FALSE;
    *OutDeciC = (LONG)dc;
    return TRUE;
}

/* While the SMC's request to cool down holds: the lowest power limit agxw_boot_apply_pstate_cap()
 * hands to the firmware.  Linux uses the lowest limit of its low-power profile. */
#define AGXW_G17R_COOLDOWN_POWER_MW 3000u

/* PASSIVE_LEVEL, DelayedWorkQueue worker only (serialized by SmcPollPending).
 * Keeps the AppleSmcGpio handle cached across 1 s polls and re-opens only when
 * NULL or after an IOCTL failure so neither completion nor submit threads stall. */
static VOID AgxwG17rPollSmcThermal(AGXW_G17R_STATE *St)
{
    static const ULONG kCapsFanless[4] = { AGXW_G17_EFFORT_MAX, 0xB000u, 0x5000u, 0x0000u };
    static const ULONG kCapsActive[4]  = { AGXW_G17_EFFORT_MAX, 0xD000u, 0x7000u, 0x0000u };
    ULONGLONG now;
    LONG gpuDc = 0, dieDc = 0, hotDc = 0, lvl;
    BOOLEAN gotGpu = FALSE, gotDie = FALSE, hasGpuDiode = FALSE;
    BOOLEAN gpuIoctlFail = FALSE, dieIoctlFail = FALSE;
    BOOLEAN cooldown;

    if (St == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    now = KeQueryInterruptTime();
    (VOID)InterlockedExchange64(&St->LastSmcPoll, (LONG64)now);

    St->SmcNoAnswer = FALSE;
    if (NT_SUCCESS(AppleSmcClientOpen(&St->SmcClient, AgxwDriverObject,
                                      GENERIC_READ | GENERIC_WRITE)))
    {
        static const char *const kGpuKeys[] = { "Tg04", "Tg0C", "Tg16", "Tg21", "Tg33" };
        /* Live die/fabric sensors (deliberately exclude boot-latched peak-hold
         * Tf06..Tf46 and burst-spiky Tp3P on T603x; matches AppleSmcGpio.c). */
        static const char *const kDieKeys[] = { "TVD0", "Tp0b", "Tp2A", "Tf04", "Tf14", "Tf24", "Tf34", "Tf44" };
        ULONG i, bits = 0u, val = 0u;
        ULONG maxFan = 0u, maxFanCap = 0u;
        BOOLEAN anyIoctlFail = FALSE;

        for (i = 0u; i < RTL_NUMBER_OF(kGpuKeys); i++)
        {
            LONG dc = 0;
            BOOLEAN fail = FALSE;
            if (AgxwG17rReadSmcKeyTemp(St, kGpuKeys[i], &dc, &fail))
            {
                if (!gotGpu || dc > gpuDc)
                    gpuDc = dc;
                gotGpu = TRUE;
            }
            if (fail)
                anyIoctlFail = TRUE;
        }
        for (i = 0u; i < RTL_NUMBER_OF(kDieKeys); i++)
        {
            LONG dc = 0;
            BOOLEAN fail = FALSE;
            if (AgxwG17rReadSmcKeyTemp(St, kDieKeys[i], &dc, &fail))
            {
                if (!gotDie || dc > dieDc)
                    dieDc = dc;
                gotDie = TRUE;
            }
            if (fail)
                anyIoctlFail = TRUE;
        }
        /* When GPU thermal diodes are unpowered (0/-2.75 C on G15C idle), mirror
         * the live SoC die hotspot so GpuTempDeciC never drops to 0. */
        hasGpuDiode = gotGpu;
        if (!gotGpu && gotDie)
        {
            gpuDc = dieDc;
            gotGpu = TRUE;
        }
        /* Read live fan RPMs (F0Ac/F1Ac) and max rated RPM (F0Mx/F1Mx) + PSTR power. */
        if (AgxwG17rReadSmcFloatBits(St, "F0Ac", &bits, NULL) &&
            AgxwG17rSmcFloatToScaled(bits, 1u, 20000u, &val) && val > maxFan)
            maxFan = val;
        if (AgxwG17rReadSmcFloatBits(St, "F1Ac", &bits, NULL) &&
            AgxwG17rSmcFloatToScaled(bits, 1u, 20000u, &val) && val > maxFan)
            maxFan = val;
        if (!St->SmcNoAnswer)
            (VOID)InterlockedExchange(&St->SmcFanRpm, (LONG)maxFan);
        if (InterlockedCompareExchange(&St->SmcMaxFanRpm, 0, 0) == 0)
        {
            if (AgxwG17rReadSmcFloatBits(St, "F0Mx", &bits, NULL) &&
                AgxwG17rSmcFloatToScaled(bits, 1u, 20000u, &val) && val > maxFanCap)
                maxFanCap = val;
            if (AgxwG17rReadSmcFloatBits(St, "F1Mx", &bits, NULL) &&
                AgxwG17rSmcFloatToScaled(bits, 1u, 20000u, &val) && val > maxFanCap)
                maxFanCap = val;
            if (maxFanCap != 0u)
                (VOID)InterlockedExchange(&St->SmcMaxFanRpm, (LONG)maxFanCap);
        }
        if (AgxwG17rReadSmcFloatBits(St, "PSTR", &bits, NULL) &&
            AgxwG17rSmcFloatToScaled(bits, 10u, 5000u, &val))
            (VOID)InterlockedExchange(&St->SmcPowerDeciW, (LONG)val);

        /* After the keys: their reads also bring in the SMC's log, where the request is. */
        if (!anyIoctlFail && !St->SmcNoAnswer)
            AppleSmcClientAskCooldown(&St->SmcClient, &St->SmcCooldownUntilMs);

        gpuIoctlFail = anyIoctlFail;
        dieIoctlFail = FALSE;
        if (gpuIoctlFail || dieIoctlFail || St->SmcNoAnswer || (!gotGpu && !gotDie))
            AppleSmcClientDrop(&St->SmcClient);
    }

    if (gotGpu)
    {
        if (St->SmcNoAnswer)
        {
            LONG prevGpu = InterlockedCompareExchange(&St->GpuTempDeciC, 0, 0);
            if (gpuDc < prevGpu)
                gpuDc = prevGpu;
        }
        (VOID)InterlockedExchange(&St->GpuTempDeciC, gpuDc);
    }
    if (gotDie)
    {
        if (St->SmcNoAnswer)
        {
            LONG prevDie = InterlockedCompareExchange(&St->DieTempDeciC, 0, 0);
            if (dieDc < prevDie)
                dieDc = prevDie;
        }
        (VOID)InterlockedExchange(&St->DieTempDeciC, dieDc);
    }
    cooldown = AppleSmcClientCooling(St->SmcCooldownUntilMs);
    /* A request counts even when no sensor answers.  Its end does not: without a temperature
     * nothing says that the GPU is cool, so the level stays until a sensor answers again. */
    if (gotGpu || gotDie || cooldown)
    {
        BOOLEAN activeFans = agxw_boot_has_active_fans(
            (int32_t)InterlockedCompareExchange(&St->SmcMaxFanRpm, 0, 0),
            (int32_t)InterlockedCompareExchange(&St->SmcFanRpm, 0, 0)) != 0u;
        LONG tWarm = activeFans ? 960 : 860;
        LONG tHot  = activeFans ? 990 : 925;
        LONG tCrit = activeFans ? 1030 : 965;
        LONG hWarm = activeFans ? 910 : 820;
        LONG hHot  = activeFans ? 950 : 885;
        LONG hCrit = activeFans ? 990 : 925;
        const ULONG *caps = activeFans ? kCapsActive : kCapsFanless;
        ULONG cap;

        /* Whenever live GPU thermal diodes (Tg04..Tg33) are present alongside
         * CPU die sensors, decouple GPU vs CPU die thermal ladders on BOTH
         * fanless and active-fan Macs: CPU bursts should not throttle a cool
         * GPU while the SoC-wide die ceiling still protects against overall
         * overheating (active-fan die ceiling 103/106/108 C; fanless 98/101/103.5 C). */
        lvl = InterlockedCompareExchange(&St->ThermalLevel, 0, 0);
        if (hasGpuDiode && gotDie)
        {
            LONG gpuLvl = lvl;
            LONG dieLvl = lvl;
            LONG dWarm = activeFans ? 1030 : 980;
            LONG dHot  = activeFans ? 1060 : 1010;
            LONG dCrit = activeFans ? 1080 : 1035;
            LONG dhWarm = activeFans ? 990 : 940;
            LONG dhHot  = activeFans ? 1020 : 975;
            LONG dhCrit = activeFans ? 1040 : 1000;

            if (gpuDc >= tCrit)
                gpuLvl = 3;
            else if (gpuDc >= tHot && gpuLvl < 2)
                gpuLvl = 2;
            else if (gpuDc >= tWarm && gpuLvl < 1)
                gpuLvl = 1;
            if (gpuLvl == 3 && gpuDc <= hCrit)
                gpuLvl = 2;
            if (gpuLvl == 2 && gpuDc <= hHot)
                gpuLvl = 1;
            if (gpuLvl == 1 && gpuDc <= hWarm)
                gpuLvl = 0;

            if (dieDc >= dCrit)
                dieLvl = 3;
            else if (dieDc >= dHot && dieLvl < 2)
                dieLvl = 2;
            else if (dieDc >= dWarm && dieLvl < 1)
                dieLvl = 1;
            if (dieLvl == 3 && dieDc <= dhCrit)
                dieLvl = 2;
            if (dieLvl == 2 && dieDc <= dhHot)
                dieLvl = 1;
            if (dieLvl == 1 && dieDc <= dhWarm)
                dieLvl = 0;

            lvl = gpuLvl > dieLvl ? gpuLvl : dieLvl;
        }
        else
        {
            hotDc = gpuDc > dieDc ? gpuDc : dieDc;
            if (hotDc >= tCrit)
                lvl = 3;
            else if (hotDc >= tHot && lvl < 2)
                lvl = 2;
            else if (hotDc >= tWarm && lvl < 1)
                lvl = 1;
            if (lvl == 3 && hotDc <= hCrit)
                lvl = 2;
            if (lvl == 2 && hotDc <= hHot)
                lvl = 1;
            if (lvl == 1 && hotDc <= hWarm)
                lvl = 0;
        }
        /* The hottest sensor may be one that was not read. */
        if (St->SmcNoAnswer &&
            lvl < InterlockedCompareExchange(&St->ThermalLevel, 0, 0))
            lvl = InterlockedCompareExchange(&St->ThermalLevel, 0, 0);
        /* The SMC asks for a cool-down: critical, whatever the sensors above say.  Afterwards the
         * falling thresholds bring the level down to what the temperature asks for. */
        if (cooldown)
            lvl = 3;
        cap = caps[lvl];
        (VOID)InterlockedExchange(&St->ThermalLevel, lvl);
        (VOID)InterlockedExchange(&St->ThermalEffortCap, (LONG)cap);
        /* G6.2b: Unified GPU thermal DVFS ceiling across G13-G18 AGX3 backends
         * (G17 M5 Region C, G18G Region C, G16X Region C, G15C/S/G & G16G GLOBALS,
         * and G13/G14 v27.2 GLOBALS + Power), with DriverKey overrides for live tuning. */
        if (St->Boot != NULL)
        {
            const struct agxw_boot_backend_ops *be = agxw_boot_ops(St->Boot);
            struct agxw_thermal_policy_input tpIn;
            struct agxw_thermal_policy_output tpOut;
            ULONG pCap = 0u;
            ULONG pwrCap = 0u;
            ULONG regVal = 0u;

            RtlZeroMemory(&tpIn, sizeof(tpIn));
            tpIn.thermal_level = (lvl > 0) ? (uint32_t)lvl : 0u;
            tpIn.active_fans = activeFans ? 1u : 0u;
            tpIn.is_m5_regionc_dvfs = (be != NULL && be->is_m5_regionc_dvfs != 0u) ? 1u : 0u;
            tpIn.g17p_regs = St->Boot->config.g17p_regs;
            tpIn.board_j704 = St->Boot->config.board_j704;
            tpIn.m5_graph = St->Boot->config.m5_graph;
            tpIn.default_pstate_cap_a = St->Boot->default_pstate_cap_a;
            tpIn.default_max_power_mw = St->Boot->default_max_power_mw;
            tpIn.fallback_pstate_cap_a =
                (be != NULL) ? be->default_pstate_cap_fallback : 1200u;

            agxw_boot_compute_thermal_caps(&tpIn, &tpOut);
            pCap = tpOut.pstate_cap_x100;
            pwrCap = tpOut.power_cap_mw;
            if (St->Adapter != NULL && St->Adapter->PhysicalDeviceObject != NULL)
            {
                if (AgxwReadDriverKeyDword(St->Adapter->PhysicalDeviceObject,
                                           L"AgxwManualPstateCap", &regVal) &&
                    regVal != 0u)
                    pCap = regVal;
                regVal = 0u;
                if (AgxwReadDriverKeyDword(St->Adapter->PhysicalDeviceObject,
                                           L"AgxwManualPowerCapMw", &regVal) &&
                    regVal != 0u)
                    pwrCap = regVal;
            }
            if (cooldown)
                pwrCap = AGXW_G17R_COOLDOWN_POWER_MW;
            (VOID)InterlockedExchange(&St->ThermalPstateCap, (LONG)pCap);
            (VOID)InterlockedExchange(&St->ThermalPowerCapMw, (LONG)pwrCap);
        }
    }
}

static NTSTATUS AgxwG17rSendPmpIoctl(PFILE_OBJECT FileObj, PDEVICE_OBJECT DevObj,
                                     ULONG Code, PVOID InBuf, ULONG InLen,
                                     PVOID OutBuf, ULONG OutLen)
{
    IO_STATUS_BLOCK iosb;
    KEVENT evt;
    PIRP irp;
    NTSTATUS status;

    if (FileObj == NULL || DevObj == NULL)
        return STATUS_DEVICE_NOT_CONNECTED;

    RtlZeroMemory(&iosb, sizeof(iosb));
    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(Code, DevObj, InBuf, InLen, OutBuf, OutLen,
                                        FALSE, &evt, &iosb);
    if (irp == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(irp)->FileObject = FileObj;
    status = IoCallDriver(DevObj, irp);
    if (status == STATUS_PENDING)
    {
        (VOID)KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    return status;
}

/* Inside AppleDeviceHandleAcquire. FALSE: ApplePmp did not take it. */
static BOOLEAN AgxwG17rPmpSyncHeld(AGXW_G17R_STATE *St, BOOLEAN Teardown)
{
    PFILE_OBJECT fileObj = St->Pmp.FileObject;
    PDEVICE_OBJECT devObj = St->Pmp.DeviceObject;

    if (Teardown)
    {
        AGXW_PMP_BUSY_IN busyIn = { 0u, 0u };
        AGXW_PMP_AGX_IN agxIn = { 0u, 0u };
        AGXW_PMP_AGX_OUT agxOut;

        (VOID)AgxwG17rSendPmpIoctl(fileObj, devObj, AGXW_PMP_IOCTL_SET_GPU_BUSY,
                                   &busyIn, sizeof(busyIn), NULL, 0u);
        if (InterlockedCompareExchange(&St->PmpAgxHandshook, 0, 0) != 0)
        {
            RtlZeroMemory(&agxOut, sizeof(agxOut));
            (VOID)AgxwG17rSendPmpIoctl(fileObj, devObj, AGXW_PMP_IOCTL_AGX_HANDSHAKE,
                                       &agxIn, sizeof(agxIn), &agxOut, sizeof(agxOut));
            (VOID)InterlockedExchange(&St->PmpAgxHandshook, 0);
        }
        return FALSE;
    }

    if (InterlockedCompareExchange(&St->PmpAgxHandshook, 0, 0) == 0)
    {
        AGXW_PMP_AGX_IN agxIn = { 1u, 0u };
        AGXW_PMP_AGX_OUT agxOut;
        NTSTATUS st;

        RtlZeroMemory(&agxOut, sizeof(agxOut));
        st = AgxwG17rSendPmpIoctl(fileObj, devObj, AGXW_PMP_IOCTL_AGX_HANDSHAKE,
                                  &agxIn, sizeof(agxIn), &agxOut, sizeof(agxOut));
        if (!NT_SUCCESS(st))
        {
            AgxwG17rColdNote(St, AGXW_G17R_COLD_PMP, AGXW_G17_DDI_SERVICE,
                             AGXW_G17_REASON_COLD_PMP, st, 0u);
            return FALSE;
        }
        if (agxOut.Result == 0)
            (VOID)InterlockedExchange(&St->PmpAgxHandshook, 1);
        AgxwG17rColdNote(St, AGXW_G17R_COLD_PMP, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_COLD_PMP,
                         st, (ULONG)agxOut.Result);
    }

    {
        LONG desired = InterlockedCompareExchange(&St->PmpDesiredBusy, 0, 0);
        LONG sent = InterlockedCompareExchange(&St->PmpLastBusySent, 0, 0);
        if (desired != sent)
        {
            AGXW_PMP_BUSY_IN busyIn = { desired != 0 ? 1u : 0u, 0u };
            NTSTATUS st = AgxwG17rSendPmpIoctl(fileObj, devObj,
                                              AGXW_PMP_IOCTL_SET_GPU_BUSY,
                                              &busyIn, sizeof(busyIn), NULL, 0u);
            if (NT_SUCCESS(st))
                (VOID)InterlockedExchange(&St->PmpLastBusySent, desired);
            else
                return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN AgxwG17rPmpSyncPassive(AGXW_G17R_STATE *St, BOOLEAN Teardown)
{
    BOOLEAN synced = FALSE;

    if (St == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;

    if (!Teardown && !AppleDeviceHandleIsOpen(&St->Pmp))
    {
        ULONGLONG now = KeQueryInterruptTime();
        ULONGLONG last = (ULONGLONG)InterlockedCompareExchange64(&St->PmpLastRetryTime, 0, 0);
        if (last == 0u || now < last || (now - last) >= 20000000ULL)
        {
            (VOID)InterlockedExchange64(&St->PmpLastRetryTime, (LONG64)now);
            if (NT_SUCCESS(AppleDeviceHandleOpen(&St->Pmp, AgxwDriverObject, &AgxwG17rPmpGuid,
                                                 GENERIC_READ | GENERIC_WRITE)))
                (VOID)InterlockedExchange(&St->PmpLastBusySent, -1);
        }
    }

    if (AppleDeviceHandleAcquire(&St->Pmp))
    {
        synced = AgxwG17rPmpSyncHeld(St, Teardown);
        AppleDeviceHandleRelease(&St->Pmp);
    }
    if (Teardown)
    {
        (VOID)InterlockedExchange(&St->PmpLastBusySent, 0);
        AppleDeviceHandleClose(&St->Pmp);
    }
    else if (!synced)
        AppleDeviceHandleDrop(&St->Pmp);
    return synced;
}

static VOID AgxwG17rQueuePmpWorker(AGXW_G17R_STATE *St);

static VOID AgxwG17rPmpWorker(PDEVICE_OBJECT IoObject, PVOID Context)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;
    BOOLEAN synced;

    UNREFERENCED_PARAMETER(IoObject);
    if (st == NULL)
        return;
    synced = AgxwG17rPmpSyncPassive(st, InterlockedCompareExchange(&st->SmcPollStopping, 0, 0) != 0);
    (VOID)InterlockedExchange(&st->PmpWorkPending, 0);

    /* An edge during the IOCTL can match the old sent value or find the
     * worker pending. Drop ownership before rechecking so a later edge
     * can queue itself. Leave failed sends to the normal retry path. */
    if (synced &&
        InterlockedCompareExchange(&st->PmpDesiredBusy, 0, 0) !=
        InterlockedCompareExchange(&st->PmpLastBusySent, 0, 0))
        AgxwG17rQueuePmpWorker(st);
}

static VOID AgxwG17rQueuePmpWorker(AGXW_G17R_STATE *St)
{
    if (St == NULL || St->PmpWorkItem == NULL)
        return;
    if (InterlockedCompareExchange(&St->SmcPollStopping, 0, 0) != 0)
        return;
    if (InterlockedCompareExchange(&St->PmpWorkPending, 1, 0) != 0)
        return;
    if (InterlockedCompareExchange(&St->SmcPollStopping, 0, 0) != 0)
    {
        (VOID)InterlockedExchange(&St->PmpWorkPending, 0);
        return;
    }
    IoQueueWorkItem(St->PmpWorkItem, AgxwG17rPmpWorker, DelayedWorkQueue, St);
}

/* Lock-free GPU busy/idle edge notification into ApplePmp (0 overhead steady-state). */
static VOID AgxwG17rNotifyPmpBusy(AGXW_G17R_STATE *St, BOOLEAN Busy)
{
    LONG want = Busy ? 1 : 0;

    if (St == NULL || St->PmpWorkItem == NULL)
        return;
    (VOID)InterlockedExchange(&St->PmpDesiredBusy, want);
    if (InterlockedCompareExchange(&St->PmpLastBusySent, 0, 0) != want ||
        InterlockedCompareExchange(&St->PmpAgxHandshook, 0, 0) == 0)
    {
        AgxwG17rQueuePmpWorker(St);
    }
}

static VOID AgxwG17rSmcPollWorker(PDEVICE_OBJECT IoObject, PVOID Context)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;

    UNREFERENCED_PARAMETER(IoObject);
    if (st == NULL)
        return;
    if (InterlockedCompareExchange(&st->SmcPollStopping, 0, 0) == 0)
    {
        AgxwG17rPollSmcThermal(st);
        /* A new ApplePmp has to hear about a GPU that stayed busy throughout its update. */
        if (InterlockedCompareExchange(&st->PmpAgxHandshook, 0, 0) == 0 ||
            !AppleDeviceHandleIsOpen(&st->Pmp))
            AgxwG17rQueuePmpWorker(st);
    }
    if (InterlockedCompareExchange(&st->SmcPollStopping, 0, 0) != 0)
        AppleSmcClientClose(&st->SmcClient);
    (VOID)InterlockedExchange(&st->SmcPollPending, 0);
}

/* The session is held for a SoC sleep (AgxwG17RenderSocHold). DeviceLock, or a
 * look that may be stale: what rests on one is asked again by the next. */
static BOOLEAN AgxwG17rSocHeld(const AGXW_G17R_STATE *St)
{
    return St->Boot != NULL && *(volatile const uint8_t *)&St->Boot->soc_held != 0u;
}

/* Any IRQL <= DISPATCH_LEVEL, lock-free: schedule the low-priority 1 Hz SMC
 * thermal poll onto DelayedWorkQueue without ever blocking the realtime
 * completion thread or submit/journal callers. */
static VOID AgxwG17rQueueSmcThermal(AGXW_G17R_STATE *St)
{
    ULONGLONG now;
    ULONGLONG last;

    if (St == NULL || St->SmcPollWorkItem == NULL)
        return;
    if (InterlockedCompareExchange(&St->SmcPollStopping, 0, 0) != 0 ||
        InterlockedCompareExchange(&St->PowerSuspended, 0, 0) != 0 ||
        InterlockedCompareExchange(&St->DisplayOff, 0, 0) != 0 || AgxwG17rSocHeld(St))
        return;
    now = KeQueryInterruptTime();
    last = (ULONGLONG)InterlockedCompareExchange64(&St->LastSmcPoll, 0, 0);
    if (last != 0u && now >= last && now - last < 10000000ULL)
        return;
    if (InterlockedCompareExchange(&St->SmcPollPending, 1, 0) != 0)
        return;
    if (InterlockedCompareExchange(&St->SmcPollStopping, 0, 0) != 0)
    {
        (VOID)InterlockedExchange(&St->SmcPollPending, 0);
        return;
    }
    IoQueueWorkItem(St->SmcPollWorkItem, AgxwG17rSmcPollWorker, DelayedWorkQueue, St);
}

static VOID AgxwG17rThermalCoolTimerCb(
    _In_ PEX_TIMER Timer,
    _In_opt_ PVOID Context)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;

    UNREFERENCED_PARAMETER(Timer);
    if (st != NULL)
        (VOID)KeSetEvent(&st->ThermalCoolEvent, IO_NO_INCREMENT, FALSE);
}

static BOOLEAN AgxwG17rDrained(volatile LONG *Pending, ULONGLONG Deadline)
{
    while (InterlockedCompareExchange(Pending, 0, 0) != 0)
    {
        LARGE_INTEGER step;
        if (KeQueryInterruptTime() >= Deadline)
            return FALSE;
        step.QuadPart = -10000ll; /* 1 ms */
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &step);
    }
    return TRUE;
}

/* PASSIVE_LEVEL, idempotent teardown: stop queueing SMC thermal polls, drain
 * any in-flight DelayedWorkQueue worker, and close the cached handles. FALSE:
 * a worker still runs, or a handle's notification is still registered, so the
 * driver's code must stay. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderStopThermal(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG deadline;
    BOOLEAN pmpDone, smcDone;

    if (st == NULL)
        return TRUE;
    (VOID)InterlockedExchange(&st->UmaPrewarmStop, 1);
    (VOID)KeSetEvent(&st->UmaPrewarmEvent, IO_NO_INCREMENT, FALSE);
    (VOID)InterlockedExchange(&st->SmcPollStopping, 1);
    {
        KIRQL oldIrql;
        PEX_TIMER coolTimer;

        /* Drain any arm before detaching. ExDeleteTimer can wait for the callback. */
        KeAcquireSpinLock(&st->ThermalCoolLock, &oldIrql);
        coolTimer = st->ThermalCoolTimer;
        st->ThermalCoolTimer = NULL;
        KeReleaseSpinLock(&st->ThermalCoolLock, oldIrql);
        if (coolTimer != NULL)
            (VOID)ExDeleteTimer(coolTimer, TRUE, TRUE, NULL);
        (VOID)KeSetEvent(&st->ThermalCoolEvent, IO_NO_INCREMENT, FALSE);
        (VOID)KeSetEvent(&st->IrqProgressEvent, IO_NO_INCREMENT, FALSE);
        (VOID)KeSetEvent(&st->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    {
        PKTHREAD umaThread = (PKTHREAD)InterlockedExchangePointer(
            (PVOID volatile *)&st->UmaPrewarmThread, NULL);
        if (umaThread != NULL)
        {
            (VOID)KeSetEvent(&st->UmaPrewarmEvent, IO_NO_INCREMENT, FALSE);
            (VOID)KeWaitForSingleObject(umaThread, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(umaThread);
        }
    }
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&st->ReadPhysCacheLock);
    for (ULONG set = 0u; set < 64u; set++)
    {
        for (ULONG w = 0u; w < 2u; w++)
        {
            if (st->ReadPhysCache[set][w].Mapping != NULL)
            {
                MmUnmapIoSpace(st->ReadPhysCache[set][w].Mapping, AGXW_G17R_PAGE);
                st->ReadPhysCache[set][w].Mapping = NULL;
                st->ReadPhysCache[set][w].PhysPage = 0u;
                st->ReadPhysCache[set][w].LastUseSeq = 0u;
            }
        }
    }
    ExReleasePushLockExclusive(&st->ReadPhysCacheLock);
    KeLeaveCriticalRegion();
    deadline = KeQueryInterruptTime() + 5000ULL * 10000ULL;
    pmpDone = AgxwG17rDrained(&st->PmpWorkPending, deadline);
    if (pmpDone)
        (VOID)AgxwG17rPmpSyncPassive(st, TRUE);
    smcDone = AgxwG17rDrained(&st->SmcPollPending, deadline);
    if (smcDone)
        AppleSmcClientClose(&st->SmcClient);
    return pmpDone && smcDone;
}

static ULONG AgxwG17rHdMs(LONG64 Time)
{
    return Time <= 0 ? 0u : (ULONG)((ULONGLONG)Time / 10000u);
}

/* G15H (struct agxw_g15_hang_diag), FlushOwner, PASSIVE, no lock: the
 * snapshot is lock-free by design (a wedged DeviceLock holder must not stop
 * the heartbeat), so a torn field is possible and acceptable. G15C only. */
static VOID AgxwG17rWriteHangDiag(AGXW_G17R_STATE *St, PAGXW_ADAPTER Adapter, HANDLE Key)
{
    struct agxw_g15_hang_diag *d = &St->HangDiagCopy;
    const struct agxw_g17_stall_probe *p = &St->Stall;
    const ULONGLONG now = KeQueryInterruptTime();
    UNICODE_STRING name;
    ULONG bits = 0u;

    if (!AgxwG17rIsV27Recoverable(St->Boot))
        return;
    RtlZeroMemory(d, sizeof(*d));
    d->magic = AGXW_G15_HANG_DIAG_MAGIC;
    d->version = AGXW_G15_HANG_DIAG_VERSION;
    d->size = (uint32_t)sizeof(*d);
    d->writes = (uint32_t)InterlockedIncrement(&St->HdWrites);
    d->write_ms = (uint32_t)(now / 10000u);
    d->create_device_calls = (uint32_t)InterlockedCompareExchange(&Adapter->DeviceCreateCalls, 0, 0);
    d->create_device_failures =
        (uint32_t)InterlockedCompareExchange(&Adapter->DeviceCreateFailures, 0, 0);
    d->create_device_last_fail_detail =
        (uint32_t)InterlockedCompareExchange(&Adapter->DeviceCreateLastFailDetail, 0, 0);
    d->create_device_last_fail_status =
        (int32_t)InterlockedCompareExchange(&Adapter->DeviceCreateLastFailStatus, 0, 0);
    d->create_device_last_fail_ms =
        AgxwG17rHdMs(InterlockedCompareExchange64(&Adapter->DeviceCreateLastFailTime, 0, 0));
    d->create_device_last_ok_ms =
        AgxwG17rHdMs(InterlockedCompareExchange64(&Adapter->DeviceCreateLastOkTime, 0, 0));
    d->destroy_device_entries =
        (uint32_t)InterlockedCompareExchange(&Adapter->DeviceDestroyEntryCount, 0, 0);
    d->destroy_device_ok =
        (uint32_t)InterlockedCompareExchange(&Adapter->DeviceDestroySuccessCount, 0, 0);
    d->destroy_device_failures =
        (uint32_t)InterlockedCompareExchange(&Adapter->DeviceDestroyFailureCount, 0, 0);
    d->destroy_device_last_detail =
        (uint32_t)InterlockedCompareExchange(&Adapter->DeviceDestroyLastDetail, 0, 0);
    d->destroy_device_last_status =
        (int32_t)InterlockedCompareExchange(&Adapter->DeviceDestroyLastStatus, 0, 0);
    d->destroy_device_last_entry_ms =
        AgxwG17rHdMs(InterlockedCompareExchange64(&Adapter->DeviceDestroyLastEntryTime, 0, 0));
    d->destroy_device_last_exit_ms =
        AgxwG17rHdMs(InterlockedCompareExchange64(&Adapter->DeviceDestroyLastExitTime, 0, 0));
    d->destroy_busy_at_entry = (uint32_t)InterlockedCompareExchange(&St->HdBusyAtEntry, 0, 0);
    d->destroy_predrain_max_ms = (uint32_t)InterlockedCompareExchange(&St->HdPredrainMaxMs, 0, 0);
    d->destroy_predrain_expired =
        (uint32_t)InterlockedCompareExchange(&St->HdPredrainExpired, 0, 0);
    d->destroy_pending_cancelled =
        (uint32_t)InterlockedCompareExchange(&St->HdPendingCancelled, 0, 0);
    d->destroy_locked_wait_max_ms =
        (uint32_t)InterlockedCompareExchange(&St->HdLockedWaitMaxMs, 0, 0);
    d->destroy_not_idle = (uint32_t)InterlockedCompareExchange(&St->HdNotIdle, 0, 0);
    d->destroy_ctx_recoveries = (uint32_t)InterlockedCompareExchange(&St->HdCtxRecoveries, 0, 0);
    d->destroy_losses = (uint32_t)InterlockedCompareExchange(&St->HdLosses, 0, 0);
    d->context_destroy_entries =
        (uint32_t)InterlockedCompareExchange(&Adapter->ContextDestroyEntryCount, 0, 0);
    d->context_destroy_failures =
        (uint32_t)InterlockedCompareExchange(&Adapter->ContextDestroyFailureCount, 0, 0);
    d->process_destroy_entries =
        (uint32_t)InterlockedCompareExchange(&Adapter->ProcessDestroyEntryCount, 0, 0);
    d->process_destroy_failures =
        (uint32_t)InterlockedCompareExchange(&Adapter->ProcessDestroyFailureCount, 0, 0);
    d->preempt_commands = (uint32_t)InterlockedCompareExchange(&Adapter->PreemptCommandCount, 0, 0);
    d->preempt_acks = (uint32_t)InterlockedCompareExchange(&Adapter->PreemptDeferredSuccesses, 0, 0);
    d->preempt_last_fence = (uint32_t)InterlockedCompareExchange(&Adapter->PreemptLastFence, 0, 0);
    d->preempt_enqueue_refused =
        (uint32_t)InterlockedCompareExchange(&Adapter->PreemptEnqueueRefused, 0, 0);
    d->preempt_pending = *(volatile ULONG *)&Adapter->PreemptNotificationCount;
    /* The same conditions AgxwPreemptCanAcknowledge waits for. */
    if (AgxwG17RenderFencesOutstanding(Adapter))
        bits |= 0x1u;
    if (AgxwSubmitPreemptAdmissionReferenceCount(Adapter) != 0u)
        bits |= 0x2u;
    if (InterlockedCompareExchange(&Adapter->PreemptTransactionBoundaryReady, 0, 0) == 0)
        bits |= 0x4u;
    if (InterlockedCompareExchange(&Adapter->AcceptedSubmissionCount, 0, 0) != 0)
        bits |= 0x8u;
    if (InterlockedCompareExchange(&Adapter->SubmissionPublicationInFlight, 0, 0) != 0)
        bits |= 0x10u;
    if (*(volatile ULONG *)&Adapter->LegacySchedulerCount != 0u)
        bits |= 0x20u;
    d->preempt_blockers = bits;
    d->query_engine_status_calls =
        (uint32_t)InterlockedCompareExchange(&Adapter->QueryEngineStatusCount, 0, 0);
    d->query_engine_last_responsive =
        (uint32_t)InterlockedCompareExchange(&Adapter->QueryEngineStatusLastResponsive, 0, 0);
    d->tdr_resets = (uint32_t)InterlockedCompareExchange(&St->HdTdrResets, 0, 0);
    d->tdr_restarts = (uint32_t)InterlockedCompareExchange(&St->HdTdrRestarts, 0, 0);
    d->tdr_last_reset_ms = AgxwG17rHdMs(InterlockedCompareExchange64(&St->HdTdrLastResetTime, 0, 0));
    d->last_completed_fence = (uint32_t)InterlockedCompareExchange(&Adapter->LastCompletedFence, 0, 0);
    bits = 0u;
    if (InterlockedCompareExchange(&Adapter->PagingPoisoned, 0, 0) != 0)
        bits |= 0x1u;
    if (InterlockedCompareExchange(&Adapter->CompletionPoisoned, 0, 0) != 0)
        bits |= 0x2u;
    if (InterlockedCompareExchange(&Adapter->MailboxPoisoned, 0, 0) != 0)
        bits |= 0x4u;
    if (InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) != 0)
        bits |= 0x8u;
    if (InterlockedCompareExchange(&St->Lost, 0, 0) != 0)
        bits |= 0x10u;
    if (St->Boot->faulted)
        bits |= 0x20u;
    if (!St->Boot->running)
        bits |= 0x40u;
    if (Adapter->Stopping)
        bits |= 0x80u;
    if (InterlockedCompareExchange(&St->TimeoutPending, 0, 0) != 0)
        bits |= 0x100u;
    d->poison_bits = bits;
    d->outstanding = (uint32_t)InterlockedCompareExchange(&St->Outstanding, 0, 0);
    d->inflight_slot = St->InflightSlot;
    d->active_slot = St->ActiveSlot;
    d->shared_job_owner = St->SharedJobOwner;
    d->pending_count = St->PendingCount;
    if (p->armed)
    {
        d->head_fence = p->fence;
        d->head_slot = p->slot;
        d->head_age_ms = now > p->since ? (uint32_t)((now - p->since) / 10000u) : 0u;
        d->head_last_result = p->last_result;
    }
    d->head_age_max_ms = St->HdHeadAgeMaxMs;
    d->head_age_max_fence = St->HdHeadAgeMaxFence;
    d->head_age_max_slot = St->HdHeadAgeMaxSlot;
    d->hang_handoff_ms = St->HangHandoffMs;
    d->hang_handoffs = (uint32_t)InterlockedCompareExchange(&St->HdHangHandoffs, 0, 0);
    d->hang_last_fence = St->HdHangLastFence;
    d->hang_last_slot = St->HdHangLastSlot;
    d->hang_last_age_ms = St->HdHangLastAgeMs;
    d->hang_last_result = St->HdHangLastResult;
    d->hang_last_fw_phase = St->HdHangLastFwPhase;
    d->hang_last_ms = AgxwG17rHdMs(St->HdHangLastTime);
    RtlInitUnicodeString(&name, L"AgxwG15HangDiag");
    (VOID)ZwSetValueKey(Key, &name, 0, REG_BINARY, d, (ULONG)sizeof(*d));
}

static VOID AgxwG17rWriteIrqCounts(AGXW_G17R_STATE *St, PAGXW_ADAPTER Adapter, HANDLE Key)
{
    static const PCWSTR names[133] = {
        L"AgxwIrqCount",        L"AgxwIrqArmed",        L"AgxwIsrEntries",
        L"AgxwIsrClaims",       L"AgxwIsrUnclaimed",    L"AgxwIsrGfxMsgs",
        L"AgxwIsrGfx1Msgs",     L"AgxwIsrWakeDpc",      L"AgxwIsrOverflow",
        L"AgxwPollFires",       L"AgxwPollArms",        L"AgxwTaInlineHits",
        L"AgxwTaInlineMisses",  L"AgxwHandoffFastHits", L"AgxwObjCheckSkip",
        L"AgxwObjCheckFull",    L"AgxwSubmitAvgUs",     L"AgxwSubmitMaxUs",
        L"AgxwPrepAvgUs",       L"AgxwTaAvgUs",         L"AgxwFragAvgUs",
        L"AgxwPerfState",       L"AgxwPerfUpdates",     L"AgxwIrqToSvcAvgUs",
        L"AgxwHwTaAvgTicks",    L"AgxwHwFragAvgTicks",  L"AgxwDrawSettleHits",
        L"AgxwTicksPerUs",      L"AgxwCompThreadWakes", L"AgxwFragDbToIrqAvgUs",
        L"AgxwPmcRaised",       L"AgxwPmcStatus",       L"AgxwTaPollHits",
        L"AgxwTaPollMisses",    L"AgxwPendingHits",     L"AgxwPendingPeak",
        L"AgxwIrqLevels",       L"AgxwIrqVectors",      L"AgxwSyncMsg",
        L"AgxwSyncProbeIrql",   L"AgxwIsrIrql",         L"AgxwDiagIsrState",
        L"AgxwDiagIsrEnters",   L"AgxwDiagIsrExits",    L"AgxwDiagSyncState",
        L"AgxwActualPstate",    L"AgxwTgtPstate",       L"AgxwFreqMhz",
        L"AgxwLimiterMask",     L"AgxwGpuPowerMw",      L"AgxwEffort",
        L"AgxwGpuTempDeciC",    L"AgxwApertureMb",      L"AgxwUmaSlabsLive",
        L"AgxwUmaSlabsPeak",    L"AgxwUmaSlabsLeased",  L"AgxwUmaSlabsFreed",
        L"AgxwUmaSharedHits",   L"AgxwUmaRetirePending",L"AgxwThermLevel",
        L"AgxwDieTempDeciC",    L"AgxwPipelineHits",    L"AgxwTargetGeomSwitches",
        L"AgxwPrepTargetAvgUs", L"AgxwHwTaToFragGapAvgTicks",
        L"AgxwHwSpanAvgTicks",  L"AgxwTargetCacheHits", L"AgxwTargetCacheMisses",
        L"AgxwHwComputeAvgTicks", L"AgxwLimiterLimit",  L"AgxwFreqF32",
        L"AgxwFaultPid",         L"AgxwHwComputeCount", L"AgxwHwComputeTotalMs",
        L"AgxwCpuAuthShadowPages", L"AgxwCdmLinkSyncs", L"AgxwG15Recoveries",
        L"AgxwHwRtCount",        L"AgxwHwRtTotalMs",    L"AgxwHwRtMaxUs",
        L"AgxwHwAsCount",        L"AgxwHwAsTotalMs",    L"AgxwHwAsMaxUs",
        L"AgxwHwOtherCompCount", L"AgxwHwOtherCompTotalMs",
        L"AgxwHwRenderCount",    L"AgxwHwTaTotalMs",    L"AgxwHwFragTotalMs",
        L"AgxwHwOthMaxUs",       L"AgxwHwOthB0",        L"AgxwHwOthB1",
        L"AgxwHwOthB2",          L"AgxwHwOthB3",        L"AgxwSmcFanRpm",
        L"AgxwSmcMaxFanRpm",     L"AgxwEarlyTilingHits", L"AgxwEarlyTilingSlotWaits",
        L"AgxwSubmitSyncAvgUs",  L"AgxwShadowCopyFlushes", L"AgxwShadowCopyPages",
        L"AgxwShadowCpuAuthPages", L"AgxwShadowSyncExplicitHits", L"AgxwShadowCopyBatchFallbacks",
        L"AgxwHoSameProc",       L"AgxwHoDiffProc",     L"AgxwHoLastFromPid",
        L"AgxwHoLastToPid",      L"AgxwStdPrimPipeBlocks", L"AgxwSameRootPipeHits",
        L"AgxwPrepCount",        L"AgxwPrepTotalUs",    L"AgxwMpoCheckCount",
        L"AgxwMpoCheckSupportedCount", L"AgxwMpoCheckLastReject", L"AgxwMpoSetAddressCount",
        L"AgxwUmaFastAllocHits", L"AgxwUmaSlowAllocFallbacks", L"AgxwUmaAllocMaxUs",
        L"AgxwUmaPrewarmSlabs",  L"AgxwUmaInLockAllocs",
        L"AgxwUmaBgPrewarmSlabs", L"AgxwUmaBgTrimSlabs",
        L"AgxwShadowCopyWbPages", L"AgxwShadowCopyWcPages",
        L"AgxwShadowCopyWbFlushes", L"AgxwShadowCopyWcFlushes",
        L"AgxwShadowCopyVdmPages", L"AgxwShadowCopyReadRangePages",
        L"AgxwShadowCopyLastPid",
        L"AgxwDirectWbCleanCalls", L"AgxwDirectWbCleanPages",
        L"AgxwDirectWbFlushRuns", L"AgxwDirectWbFlushPages"};
    UNICODE_STRING name;
    ULONG values[133];
    _Static_assert(RTL_NUMBER_OF(names) == RTL_NUMBER_OF(values),
                   "AgxwG17rWriteIrqCounts names/values mismatch");
    struct agxw_g17_perf_snapshot perf;
    LONG64 cnt, totalUs, prepCnt, prepUs, prepTgtCnt, prepTgtUs, taCnt, taUs, fragCnt, fragUs;
    LONG64 irqCnt, irqUs, hwTaCnt, hwTaTicks, hwFragCnt, hwFragTicks, dbIrqCnt, dbIrqUs;
    LONG64 hwGapCnt, hwGapTicks, hwSpanCnt, hwSpanTicks, hwCompCnt, hwCompTicks;
    LONG64 hwRtCnt, hwRtTicks, hwRtMaxTicks, hwAsCnt, hwAsTicks, hwAsMaxTicks;
    LONG64 hwOtherCnt, hwOtherTicks, hwOtherMaxTicks;
    LONG64 hwOtherB0, hwOtherB1, hwOtherB2, hwOtherB3;
    ULONG pmcRaised = 0u;
    LONG pmcStatus = 0;
    ULONG i;

    cnt = InterlockedCompareExchange64(&St->SubmitRetireCount, 0, 0);
    totalUs = InterlockedCompareExchange64(&St->SubmitRetireTotalUs, 0, 0);
    prepCnt = InterlockedCompareExchange64(&St->PrepCount, 0, 0);
    prepUs = InterlockedCompareExchange64(&St->PrepTotalUs, 0, 0);
    prepTgtCnt = InterlockedCompareExchange64(&St->PrepTargetCount, 0, 0);
    prepTgtUs = InterlockedCompareExchange64(&St->PrepTargetTotalUs, 0, 0);
    taCnt = InterlockedCompareExchange64(&St->TaCount, 0, 0);
    taUs = InterlockedCompareExchange64(&St->TaTotalUs, 0, 0);
    fragCnt = InterlockedCompareExchange64(&St->FragCount, 0, 0);
    fragUs = InterlockedCompareExchange64(&St->FragTotalUs, 0, 0);
    irqCnt = InterlockedCompareExchange64(&St->IrqToSvcCount, 0, 0);
    irqUs = InterlockedCompareExchange64(&St->IrqToSvcTotalUs, 0, 0);
    hwTaCnt = InterlockedCompareExchange64(&St->HwTaCount, 0, 0);
    hwTaTicks = InterlockedCompareExchange64(&St->HwTaTotalTicks, 0, 0);
    hwFragCnt = InterlockedCompareExchange64(&St->HwFragCount, 0, 0);
    hwFragTicks = InterlockedCompareExchange64(&St->HwFragTotalTicks, 0, 0);
    hwGapCnt = InterlockedCompareExchange64(&St->HwTaToFragGapCount, 0, 0);
    hwGapTicks = InterlockedCompareExchange64(&St->HwTaToFragGapTotalTicks, 0, 0);
    hwSpanCnt = InterlockedCompareExchange64(&St->HwSpanCount, 0, 0);
    hwSpanTicks = InterlockedCompareExchange64(&St->HwSpanTotalTicks, 0, 0);
    hwCompCnt = InterlockedCompareExchange64(&St->HwComputeCount, 0, 0);
    hwCompTicks = InterlockedCompareExchange64(&St->HwComputeTotalTicks, 0, 0);
    hwRtCnt = InterlockedCompareExchange64(&St->HwRtComputeCount, 0, 0);
    hwRtTicks = InterlockedCompareExchange64(&St->HwRtComputeTotalTicks, 0, 0);
    hwRtMaxTicks = InterlockedCompareExchange64(&St->HwRtComputeMaxTicks, 0, 0);
    hwAsCnt = InterlockedCompareExchange64(&St->HwAsComputeCount, 0, 0);
    hwAsTicks = InterlockedCompareExchange64(&St->HwAsComputeTotalTicks, 0, 0);
    hwAsMaxTicks = InterlockedCompareExchange64(&St->HwAsComputeMaxTicks, 0, 0);
    hwOtherCnt = InterlockedCompareExchange64(&St->HwOtherComputeCount, 0, 0);
    hwOtherTicks = InterlockedCompareExchange64(&St->HwOtherComputeTotalTicks, 0, 0);
    hwOtherMaxTicks = InterlockedCompareExchange64(&St->HwOtherComputeMaxTicks, 0, 0);
    hwOtherB0 = InterlockedCompareExchange64(&St->HwOtherComputeB0, 0, 0);
    hwOtherB1 = InterlockedCompareExchange64(&St->HwOtherComputeB1, 0, 0);
    hwOtherB2 = InterlockedCompareExchange64(&St->HwOtherComputeB2, 0, 0);
    hwOtherB3 = InterlockedCompareExchange64(&St->HwOtherComputeB3, 0, 0);
    dbIrqCnt = InterlockedCompareExchange64(&St->FragDbToIrqCount, 0, 0);
    dbIrqUs = InterlockedCompareExchange64(&St->FragDbToIrqTotalUs, 0, 0);
    AgxwG17SessionPmcCounters(Adapter, &pmcRaised, &pmcStatus);
    values[0] = Adapter->J813InterruptCount;
    values[1] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqArmed, 0, 0);
    values[2] = (ULONG)InterlockedCompareExchange(&Adapter->IsrEntries, 0, 0);
    values[3] = (ULONG)InterlockedCompareExchange(&Adapter->IsrClaims, 0, 0);
    values[4] = (ULONG)InterlockedCompareExchange(&Adapter->IsrUnclaimedEntries, 0, 0);
    values[5] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqMessages[0], 0, 0);
    values[6] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqMessages[1], 0, 0);
    values[7] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqWakeDpc, 0, 0);
    values[8] = (ULONG)InterlockedCompareExchange(&Adapter->G17IrqOverflow, 0, 0);
    values[9] = (ULONG)InterlockedCompareExchange(&Adapter->HardwareCompletionPollFireCount, 0, 0);
    values[10] = (ULONG)InterlockedCompareExchange(&Adapter->HardwareCompletionPollArmCount, 0, 0);
    values[11] = (ULONG)InterlockedCompareExchange(&St->TaInlineHits, 0, 0);
    values[12] = (ULONG)InterlockedCompareExchange(&St->TaInlineMisses, 0, 0);
    values[13] = (ULONG)InterlockedCompareExchange(&St->HandoffFastHits, 0, 0);
    values[14] = (ULONG)InterlockedCompareExchange(&St->ObjectsCheckSkipped, 0, 0);
    values[15] = (ULONG)InterlockedCompareExchange(&St->ObjectsCheckFull, 0, 0);
    values[16] = cnt > 0 ? (ULONG)(totalUs / cnt) : 0u;
    values[17] = (ULONG)InterlockedCompareExchange(&St->SubmitRetireMaxUs, 0, 0);
    values[18] = prepCnt > 0 ? (ULONG)(prepUs / prepCnt) : 0u;
    values[19] = taCnt > 0 ? (ULONG)(taUs / taCnt) : 0u;
    values[20] = fragCnt > 0 ? (ULONG)(fragUs / fragCnt) : 0u;
    values[21] = St->Boot != NULL ? St->Boot->perf.last_state : 0u;
    values[22] = St->Boot != NULL ? St->Boot->perf.updates : 0u;
    values[23] = irqCnt > 0 ? (ULONG)(irqUs / irqCnt) : 0u;
    values[24] = hwTaCnt > 0 ? (ULONG)(hwTaTicks / hwTaCnt) : 0u;
    values[25] = hwFragCnt > 0 ? (ULONG)(hwFragTicks / hwFragCnt) : 0u;
    values[26] = (ULONG)InterlockedCompareExchange(&St->DrawSettleHits, 0, 0);
    values[27] = St->Boot != NULL ? St->Boot->ticks_per_us : 0u;
    values[28] = (ULONG)AgxwCompletionThreadWakeCount(Adapter);
    values[29] = dbIrqCnt > 0 ? (ULONG)(dbIrqUs / dbIrqCnt) : 0u;
    values[30] = pmcRaised;
    values[31] = (ULONG)pmcStatus;
    values[32] = (ULONG)InterlockedCompareExchange(&St->TaPollHits, 0, 0);
    values[33] = (ULONG)InterlockedCompareExchange(&St->TaPollMisses, 0, 0);
    values[34] = (ULONG)InterlockedCompareExchange(&St->PendingQueueHits, 0, 0);
    values[35] = (ULONG)InterlockedCompareExchange(&St->PendingQueuePeak, 0, 0);
    values[36] = ((Adapter->J813InterruptLevel[1] & 0xffffu) << 16) |
                 (Adapter->J813InterruptLevel[0] & 0xffffu);
    values[37] = ((Adapter->J813InterruptVector[1] & 0xffffu) << 16) |
                 (Adapter->J813InterruptVector[0] & 0xffffu);
    values[38] = Adapter->J813SyncMessageNumber;
    values[39] = Adapter->J813SyncProbeIrqlMask;
    values[40] = (ULONG)InterlockedCompareExchange(&Adapter->J813IsrIrqlMask, 0, 0);
    AgxwG17DiagGet(&values[41], &values[42], &values[43], &values[44]);
    RtlZeroMemory(&perf, sizeof(perf));
    if (St->Boot != NULL)
        (VOID)agxw_g17_boot_read_perf(St->Boot, &perf);
    values[45] = perf.actual_pstate;
    values[46] = perf.tgt_pstate;
    values[47] = perf.freq_mhz;
    values[48] = perf.limiter_mask;
    values[49] = perf.gpu_power_mw;
    values[50] = perf.effort;
    values[51] = (ULONG)InterlockedCompareExchange(&St->GpuTempDeciC, 0, 0);
    values[52] = (ULONG)(Adapter->ApertureSegmentSize / (1024u * 1024u));
    values[53] = (ULONG)InterlockedCompareExchange(&St->UmaSlabsLive, 0, 0);
    values[54] = (ULONG)InterlockedCompareExchange(&St->UmaSlabsPeak, 0, 0);
    values[55] = (ULONG)InterlockedCompareExchange(&St->UmaSlabsLeased, 0, 0);
    values[56] = (ULONG)InterlockedCompareExchange(&St->UmaSlabsFreed, 0, 0);
    values[57] = (ULONG)InterlockedCompareExchange(&St->UmaSharedHits, 0, 0);
    values[58] = (ULONG)InterlockedCompareExchange(&St->UmaRetirePending, 0, 0);
    values[59] = (ULONG)InterlockedCompareExchange(&St->ThermalLevel, 0, 0);
    values[60] = (ULONG)InterlockedCompareExchange(&St->DieTempDeciC, 0, 0);
    values[61] = (ULONG)InterlockedCompareExchange(&St->PipelineHits, 0, 0);
    values[62] = (ULONG)InterlockedCompareExchange(&St->TargetGeomSwitches, 0, 0);
    values[63] = prepTgtCnt > 0 ? (ULONG)(prepTgtUs / prepTgtCnt) : 0u;
    values[64] = hwGapCnt > 0 ? (ULONG)(hwGapTicks / hwGapCnt) : 0u;
    values[65] = hwSpanCnt > 0 ? (ULONG)(hwSpanTicks / hwSpanCnt) : 0u;
    values[66] = (ULONG)InterlockedCompareExchange(&St->TargetCacheHits, 0, 0);
    values[67] = (ULONG)InterlockedCompareExchange(&St->TargetCacheMisses, 0, 0);
    values[68] = hwCompCnt > 0 ? (ULONG)(hwCompTicks / hwCompCnt) : 0u;
    values[69] = perf.limiter_limit;
    values[70] = perf.freq_f32_bits;
    values[71] = (ULONG)InterlockedCompareExchange(&St->FaultPid, 0, 0);
    values[72] = hwCompCnt > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwCompCnt;
    {
        /* AGX hardware TA/Frag/Compute timestamps run on the 24 MHz GPU clock
         * across G13/G14/G15/G17 (see agxw_clock_ticks_to_ns(24000000u, ...)). */
        const LONG64 ticksPerUs = 24ll;
        const LONG64 ticksPerMs = ticksPerUs * 1000ll;
        values[73] = (ticksPerMs > 0) ? (ULONG)(hwCompTicks / ticksPerMs) : 0u;
        values[74] = Adapter->CpuAuthShadowPageCount;
        values[75] = (ULONG)InterlockedCompareExchange(&St->CdmLinkSyncs, 0, 0);
        values[76] = (ULONG)InterlockedCompareExchange(&St->G15Recoveries, 0, 0);
        values[77] = hwRtCnt > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwRtCnt;
        values[78] = (ticksPerMs > 0) ? (ULONG)(hwRtTicks / ticksPerMs) : 0u;
        values[79] = (ticksPerUs > 0) ? (ULONG)(hwRtMaxTicks / ticksPerUs) : 0u;
        values[80] = hwAsCnt > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwAsCnt;
        values[81] = (ticksPerMs > 0) ? (ULONG)(hwAsTicks / ticksPerMs) : 0u;
        values[82] = (ticksPerUs > 0) ? (ULONG)(hwAsMaxTicks / ticksPerUs) : 0u;
        values[83] = hwOtherCnt > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwOtherCnt;
        values[84] = (ticksPerMs > 0) ? (ULONG)(hwOtherTicks / ticksPerMs) : 0u;
        values[85] = hwFragCnt > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwFragCnt;
        values[86] = (ticksPerMs > 0) ? (ULONG)(hwTaTicks / ticksPerMs) : 0u;
        values[87] = (ticksPerMs > 0) ? (ULONG)(hwFragTicks / ticksPerMs) : 0u;
        values[88] = (ticksPerUs > 0) ? (ULONG)(hwOtherMaxTicks / ticksPerUs) : 0u;
        values[89] = hwOtherB0 > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwOtherB0;
        values[90] = hwOtherB1 > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwOtherB1;
        values[91] = hwOtherB2 > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwOtherB2;
        values[92] = hwOtherB3 > (LONG64)MAXULONG ? MAXULONG : (ULONG)hwOtherB3;
        values[93] = (ULONG)InterlockedCompareExchange(&St->SmcFanRpm, 0, 0);
        values[94] = (ULONG)InterlockedCompareExchange(&St->SmcMaxFanRpm, 0, 0);
        values[95] = (ULONG)InterlockedCompareExchange(&St->EarlyTilingHits, 0, 0);
        values[96] = (ULONG)InterlockedCompareExchange(&St->EarlyTilingSlotWaits, 0, 0);
        {
            LONG64 sCnt = InterlockedCompareExchange64(&Adapter->SubmitSyncCount, 0, 0);
            LONG64 sUs = InterlockedCompareExchange64(&Adapter->SubmitSyncTotalUs, 0, 0);
            LONG64 flushes = InterlockedCompareExchange64(&Adapter->ShadowCopyInFlushes, 0, 0);
            LONG64 qPages = InterlockedCompareExchange64(&Adapter->ShadowCopyInQueuedPages, 0, 0);
            LONG64 caPages = InterlockedCompareExchange64(&Adapter->ShadowCopyInCpuAuthPages, 0, 0);
            LONG64 expHits =
                InterlockedCompareExchange64(&Adapter->ShadowCopyInSyncExplicitHits, 0, 0);
            LONG64 bFall =
                InterlockedCompareExchange64(&Adapter->ShadowCopyInBatchFallbacks, 0, 0);
            values[97] = sCnt > 0 ? (ULONG)(sUs / sCnt) : 0u;
            values[98] = flushes > (LONG64)MAXULONG ? MAXULONG : (ULONG)flushes;
            values[99] = qPages > (LONG64)MAXULONG ? MAXULONG : (ULONG)qPages;
            values[100] = caPages > (LONG64)MAXULONG ? MAXULONG : (ULONG)caPages;
            values[101] = expHits > (LONG64)MAXULONG ? MAXULONG : (ULONG)expHits;
            values[102] = bFall > (LONG64)MAXULONG ? MAXULONG : (ULONG)bFall;
        }
        values[103] = (ULONG)InterlockedCompareExchange(&St->HoSameProc, 0, 0);
        values[104] = (ULONG)InterlockedCompareExchange(&St->HoDiffProc, 0, 0);
        values[105] = (ULONG)InterlockedCompareExchange(&St->HoLastFromPid, 0, 0);
        values[106] = (ULONG)InterlockedCompareExchange(&St->HoLastToPid, 0, 0);
        values[107] = (ULONG)InterlockedCompareExchange(&St->StdPrimPipeBlocks, 0, 0);
        values[108] = (ULONG)InterlockedCompareExchange(&St->SameRootPipeHits, 0, 0);
        values[109] = prepCnt > (LONG64)MAXULONG ? MAXULONG : (ULONG)prepCnt;
        values[110] = prepUs > (LONG64)MAXULONG ? MAXULONG : (ULONG)prepUs;
        values[111] = (ULONG)InterlockedCompareExchange(&Adapter->MpoCheckCount, 0, 0);
        values[112] = (ULONG)InterlockedCompareExchange(&Adapter->MpoCheckSupportedCount, 0, 0);
        values[113] = (ULONG)InterlockedCompareExchange(&Adapter->MpoCheckLastReject, 0, 0);
        values[114] = (ULONG)InterlockedCompareExchange(&Adapter->MpoSetAddressCount, 0, 0);
        values[115] = (ULONG)InterlockedCompareExchange(&St->UmaFastAllocHits, 0, 0);
        values[116] = (ULONG)InterlockedCompareExchange(&St->UmaSlowAllocFallbacks, 0, 0);
        values[117] = (ULONG)InterlockedCompareExchange(&St->UmaAllocMaxUs, 0, 0);
        values[118] = (ULONG)InterlockedCompareExchange(&St->UmaPrewarmSlabs, 0, 0);
        values[119] = (ULONG)InterlockedCompareExchange(&St->UmaInLockAllocs, 0, 0);
        values[120] = (ULONG)InterlockedCompareExchange(&St->UmaBgPrewarmSlabs, 0, 0);
        values[121] = (ULONG)InterlockedCompareExchange(&St->UmaBgTrimSlabs, 0, 0);
        {
            LONG64 wbP = InterlockedCompareExchange64(&Adapter->ShadowCopyWbPages, 0, 0);
            LONG64 wcP = InterlockedCompareExchange64(&Adapter->ShadowCopyWcPages, 0, 0);
            LONG64 wbF = InterlockedCompareExchange64(&Adapter->ShadowCopyWbFlushes, 0, 0);
            LONG64 wcF = InterlockedCompareExchange64(&Adapter->ShadowCopyWcFlushes, 0, 0);
            LONG64 vdmP = InterlockedCompareExchange64(&Adapter->ShadowCopyVdmPages, 0, 0);
            LONG64 rrP = InterlockedCompareExchange64(&Adapter->ShadowCopyReadRangePages, 0, 0);
            LONG64 dwbC = InterlockedCompareExchange64(&Adapter->DirectWbCleanCalls, 0, 0);
            LONG64 dwbP = InterlockedCompareExchange64(&Adapter->DirectWbCleanPages, 0, 0);
            LONG64 wbRuns = InterlockedCompareExchange64(&Adapter->SubmitPerfReadSetFlushRuns, 0, 0);
            LONG64 wbPages = InterlockedCompareExchange64(&Adapter->SubmitPerfReadSetFlushPages, 0, 0);
            values[122] = wbP > (LONG64)MAXULONG ? MAXULONG : (ULONG)wbP;
            values[123] = wcP > (LONG64)MAXULONG ? MAXULONG : (ULONG)wcP;
            values[124] = wbF > (LONG64)MAXULONG ? MAXULONG : (ULONG)wbF;
            values[125] = wcF > (LONG64)MAXULONG ? MAXULONG : (ULONG)wcF;
            values[126] = vdmP > (LONG64)MAXULONG ? MAXULONG : (ULONG)vdmP;
            values[127] = rrP > (LONG64)MAXULONG ? MAXULONG : (ULONG)rrP;
            values[128] = (ULONG)InterlockedCompareExchange(&Adapter->ShadowCopyLastPid, 0, 0);
            values[129] = dwbC > (LONG64)MAXULONG ? MAXULONG : (ULONG)dwbC;
            values[130] = dwbP > (LONG64)MAXULONG ? MAXULONG : (ULONG)dwbP;
            values[131] = wbRuns > (LONG64)MAXULONG ? MAXULONG : (ULONG)wbRuns;
            values[132] = wbPages > (LONG64)MAXULONG ? MAXULONG : (ULONG)wbPages;
        }
    }
    for (i = 0; i < RTL_NUMBER_OF(values); i++)
    {
        RtlInitUnicodeString(&name, names[i]);
        (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &values[i], (ULONG)sizeof(values[i]));
    }
    if (AgxwG17rIsV27Recoverable(St->Boot))
    {
        /* Per-context fault containment evidence: faults reported to dxgkrnl
         * without a reset, and the newest same-boot recovery attempt's record. */
        ULONG ctxFaults = (ULONG)InterlockedCompareExchange(&St->G15ContextFaults, 0, 0);
        struct agxw_g15_recover_diag *rd = AgxwG17rV27RecoverDiag(St->Boot);
        RtlInitUnicodeString(&name, L"AgxwG15ContextFaults");
        (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &ctxFaults, (ULONG)sizeof(ctxFaults));
        if (rd != NULL && rd->attempts != 0u)
        {
            rd->context_fault_reports = ctxFaults;
            RtlInitUnicodeString(&name, L"AgxwG15RecoverDiag");
            (VOID)ZwSetValueKey(Key, &name, 0, REG_BINARY, (PVOID)rd, (ULONG)sizeof(*rd));
        }
        if (St->Boot != NULL && St->Boot->config.is_g15c)
        {
            struct agxw_g15_fault_log *fl = agxw_g15_boot_fault_log(St->Boot);
            if (fl != NULL)
            {
                BOOLEAN interesting = (fl->total_faults != 0u);
                for (ULONG ek = 0u; !interesting && ek < 16u; ek++)
                {
                    if (ek != 1u && fl->event_kind_counts[ek] != 0u)
                        interesting = TRUE;
                }
                if (interesting)
                {
                    RtlInitUnicodeString(&name, L"AgxwG15FaultLog");
                    (VOID)ZwSetValueKey(Key, &name, 0, REG_BINARY, (PVOID)fl, (ULONG)sizeof(*fl));
                }
            }
        }
    }
    if (St->Boot != NULL &&
        (St->Boot->recovery.pending | St->Boot->recovery.halts | St->Boot->recovery.failed) != 0u)
    {
        AGXW_G17R_RECOVERY_RECORD record;
        RtlZeroMemory(&record, sizeof(record));
        record.Magic = AGXW_G17R_RECOVERY_MAGIC;
        record.Bytes = (ULONG)sizeof(record);
        record.Recoveries = (ULONG)InterlockedCompareExchange(&St->G15Recoveries, 0, 0);
        record.ContextFaults = (ULONG)InterlockedCompareExchange(&St->G15ContextFaults, 0, 0);
        record.Boot = St->Boot->recovery;
        if (St->SharedJob != NULL)
            record.Job = St->SharedJob->recovery;
        RtlInitUnicodeString(&name, L"AgxwG17Recovery");
        (VOID)ZwSetValueKey(Key, &name, 0, REG_BINARY, &record, (ULONG)sizeof(record));
    }
    if (St->Boot != NULL && St->Boot->recovery_log.count != 0u)
    {
        RtlInitUnicodeString(&name, L"AgxwG17RecoveryLog");
        (VOID)ZwSetValueKey(Key, &name, 0, REG_BINARY, &St->Boot->recovery_log,
                            (ULONG)sizeof(St->Boot->recovery_log));
    }
    if (St->Boot != NULL && St->Boot->config.is_g15c && St->SharedJob != NULL)
    {
        UCHAR kvBuf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
        PKEY_VALUE_PARTIAL_INFORMATION kv = (PKEY_VALUE_PARTIAL_INFORMATION)kvBuf;
        ULONG kvLen = 0u;
        /* Default 4-cluster TA vertex clustering ON for 40-core T6031 (J516c) using
         * Linux 198b3710c1's 4-cluster control word (mode=2: 0x280540, pb_pages=0x5c);
         * registry DWORD AgxwG15ClusterTaMode=0 can still force single-cluster. */
        ULONG clusterMode = (St->Boot->config.is_g15c == 1u) ? 2u : 0u;
        RtlInitUnicodeString(&name, L"AgxwG15ClusterTaMode");
        if (NT_SUCCESS(ZwQueryValueKey(Key, &name, KeyValuePartialInformation, kv,
                                       (ULONG)sizeof(kvBuf), &kvLen)) &&
            kv->Type == REG_DWORD && kv->DataLength == sizeof(ULONG))
        {
            RtlCopyMemory(&clusterMode, kv->Data, sizeof(ULONG));
        }
        agxw_g15_job_set_cluster_ta_mode(St->SharedJob, clusterMode);
        {
            ULONG barrierMode = 5u;
            ULONG scrubMode = 2u;
            RtlInitUnicodeString(&name, L"AgxwG15BarrierMode");
            if (NT_SUCCESS(ZwQueryValueKey(Key, &name, KeyValuePartialInformation, kv,
                                           (ULONG)sizeof(kvBuf), &kvLen)) &&
                kv->Type == REG_DWORD && kv->DataLength == sizeof(ULONG))
            {
                RtlCopyMemory(&barrierMode, kv->Data, sizeof(ULONG));
            }
            agxw_g15_job_set_barrier_mode(St->SharedJob, barrierMode);
            RtlInitUnicodeString(&name, L"AgxwG15ScrubMode");
            if (NT_SUCCESS(ZwQueryValueKey(Key, &name, KeyValuePartialInformation, kv,
                                           (ULONG)sizeof(kvBuf), &kvLen)) &&
                kv->Type == REG_DWORD && kv->DataLength == sizeof(ULONG))
            {
                RtlCopyMemory(&scrubMode, kv->Data, sizeof(ULONG));
            }
            agxw_g15_job_set_scrub_mode(St->SharedJob, scrubMode);
        }
    }
}

static VOID AgxwG17rWriteDisplayCounts(PAGXW_ADAPTER Adapter, HANDLE Key)
{
    static const PCWSTR names[24] = {
        L"AgxwDispScanoutMode",      L"AgxwDispFlipPoisoned",
        L"AgxwDispFlipPoisonReason", L"AgxwDispFlipLastStatus",
        L"AgxwDispPendingInUse",     L"AgxwDispPendingSwapId",
        L"AgxwDispFlipGen",          L"AgxwDispFlipDequeuedGen",
        L"AgxwDispFlipCompGen",      L"AgxwDispPresentAttempts",
        L"AgxwDispPresentSubmitted", L"AgxwDispCompletions",
        L"AgxwDispCompletionsOk",    L"AgxwDispUncorrelated",
        L"AgxwDispWorkerLastBreak",  L"AgxwDispGetOrMapStatus",
        L"AgxwDispGetOrMapStage",    L"AgxwDispMapScanoutStatus",
        L"AgxwDispVsyncEnabled",     L"AgxwDispVsyncCallbacks",
        L"AgxwDispVsyncNotifies",    L"AgxwDispVisOn",
        L"AgxwDispVisOff",           L"AgxwDispVisLast"};
    UNICODE_STRING name;
    ULONG values[24];
    ULONG i;

    values[0] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayScanoutMode, 0, 0);
    values[1] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayFlipPoisoned, 0, 0);
    values[2] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayFlipPoisonReason, 0, 0);
    values[3] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayFlipLastStatus, 0, 0);
    values[4] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayPendingPresent.InUse, 0, 0);
    values[5] = (ULONG)Adapter->DisplayPendingPresent.SwapId;
    values[6] = (ULONG)InterlockedCompareExchange64(&Adapter->DisplayFlipGeneration, 0, 0);
    values[7] = (ULONG)InterlockedCompareExchange64(&Adapter->DisplayFlipDequeuedGeneration, 0, 0);
    values[8] = (ULONG)InterlockedCompareExchange64(&Adapter->DisplayFlipCompletedGeneration, 0, 0);
    values[9] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayScanoutPresentAttemptCount, 0, 0);
    values[10] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayScanoutPresentSubmittedCount, 0, 0);
    values[11] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayScanoutCompletionCount, 0, 0);
    values[12] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayScanoutCompletionCompletedCount, 0, 0);
    values[13] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayUncorrelatedCompletions, 0, 0);
    values[14] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayWorkerLastBreakReason, 0, 0);
    values[15] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayGetOrMapLastStatus, 0, 0);
    values[16] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayGetOrMapLastStage, 0, 0);
    values[17] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayMapScanoutLastStatus, 0, 0);
    values[18] = (ULONG)InterlockedCompareExchange(&Adapter->DisplayVsyncEnabled, 0, 0);
    values[19] = (ULONG)InterlockedCompareExchange64(&Adapter->DisplayVsyncCallbackCount, 0, 0);
    values[20] = (ULONG)InterlockedCompareExchange64(&Adapter->DisplayVsyncNotifyCount, 0, 0);
    values[21] = (ULONG)InterlockedCompareExchange(&Adapter->VidPnVisibilityOnCount, 0, 0);
    values[22] = (ULONG)InterlockedCompareExchange(&Adapter->VidPnVisibilityOffCount, 0, 0);
    values[23] = (ULONG)InterlockedCompareExchange(&Adapter->VidPnVisibilityLast, 0, 0);
    for (i = 0; i < RTL_NUMBER_OF(values); i++)
    {
        RtlInitUnicodeString(&name, names[i]);
        (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &values[i], (ULONG)sizeof(values[i]));
    }
}

/* DeviceLock held: mirror whether the fence ring's head needs a 250 us
 * fast-poll retry (previous notification failed under C4, or a faulted fence
 * was staged outside AgxwG17RenderService). Normal FENCE_RETIRED heads are
 * notified immediately by AgxwG17RenderService on the next line; marking them
 * pending here caused concurrent submits during AgxwG17rNotify to promote the
 * 50 ms watchdog into a 250 us high-resolution timer storm. */
static VOID AgxwG17rSyncHeadNotifyLocked(AGXW_G17R_STATE *St)
{
    LONG ready = 0;

    if (St == NULL)
        return;
    if (St->Fences.count != 0u)
    {
        const struct agxw_vm_g17_fence *head = &St->Fences.entries[St->Fences.head];
        if (head->notify_failed != 0u ||
            head->state == AGXW_VM_G17_FENCE_FAULTED)
            ready = 1;
    }
    (VOID)InterlockedExchange(&St->HeadNotifyPending, ready);
}

static VOID AgxwG17rSyncFastPollLocked(AGXW_G17R_STATE *St, BOOLEAN CheckHeadSettle)
{
    struct agxw_g17_job *taJob = NULL;
    LONG need = 0;

    if (St == NULL)
        return;
    if (St->SharedContext != 0u)
    {
        if (St->InflightSlot != 0u && St->InflightSlot < AGXW_G17R_SLOTS)
        {
            struct agxw_g17_job *job = St->Vm[St->InflightSlot].Job;
            if (job != NULL && job->inflight_phase == AGXW_G17_JOB_PHASE_TA)
            {
                taJob = job;
                need = 1;
            }
            if (job != NULL &&
                (job->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE_INSTALL ||
                 (CheckHeadSettle ? agxw_g17_job_needs_settle(job)
                                  : agxw_g17_job_tail_needs_settle(job)) != 0))
                need = 2;
        }
    }
    else
    {
        for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
        {
            struct agxw_g17_job *job = St->Vm[v].Job;
            if (St->Vm[v].Inflight && job != NULL &&
                job->inflight_phase == AGXW_G17_JOB_PHASE_TA)
            {
                taJob = job;
                if (need < 1)
                    need = 1;
            }
            if (St->Vm[v].Inflight && job != NULL &&
                (job->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE_INSTALL ||
                 (CheckHeadSettle ? agxw_g17_job_needs_settle(job)
                                  : agxw_g17_job_tail_needs_settle(job)) != 0))
            {
                need = 2;
                break;
            }
        }
    }
    /* Nothing is in flight to raise an interrupt while the head waits. */
    if (St->HelperHoldSlot != 0u && St->PendingCount != 0u)
        need = 2;
    if (taJob != NULL)
    {
        St->TaWatchJob = taJob;
        (VOID)InterlockedExchange(&St->TaWatchOuterHead, (LONG)taJob->outer_head);
        KeMemoryBarrier();
        (VOID)InterlockedExchange(&St->TaWatchActive, 1);
    }
    else
    {
        (VOID)InterlockedExchange(&St->TaWatchActive, 0);
    }
    (VOID)InterlockedExchange(&St->FastPollNeeded, need);
    AgxwG17rSyncHeadNotifyLocked(St);
}

_Use_decl_annotations_
VOID AgxwG17RenderFlushJournal(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    HANDLE key = NULL;
    UNICODE_STRING name;
    KIRQL irql;
    NTSTATUS status;
    LONG urgent;
    ULONGLONG now;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedCompareExchange(&st->FlushOwner, 1, 0) != 0)
        return; /* the owner writes; the flags stay set for the next flush */
    /* Refusals and failures are written and flushed at once; counters and
     * milestones at most once a second, so the 2 ms poll and the submit path
     * never sit in the registry. */
    urgent = InterlockedExchange(&st->JournalUrgent, 0);
    now = KeQueryInterruptTime();
    /* 0.19.18.0: the refusal record first, so a bugcheck that follows the
     * journal write still finds it (FAILURE-MODES-refusal-evidence.md P4). */
    AgxwG17rPersistRefusal(st);
    if (urgent == 0 &&
        now - (ULONGLONG)InterlockedCompareExchange64(&st->JournalLastWrite, 0, 0) <
            10000000u)
    {
        if (InterlockedExchange(&st->PersistPending, 0) != 0)
            AgxwG17SessionPersistJob(Adapter, st->PersistJob, st->PersistResult);
        (VOID)InterlockedExchange(&st->FlushOwner, 0);
        return;
    }
    if (InterlockedExchange(&st->JournalDirty, 0) != 0 || urgent != 0)
    {
        AgxwG17rQueueSmcThermal(st);
        (VOID)InterlockedExchange64(&st->JournalLastWrite, (LONG64)now);
        KeAcquireSpinLock(&st->JournalLock, &irql);
        st->Journal.lost = (uint32_t)InterlockedCompareExchange(&st->Lost, 0, 0);
        st->Journal.inflight = (uint32_t)InterlockedCompareExchange(&st->Outstanding, 0, 0);
        st->Journal.shadow_live = (uint32_t)InterlockedCompareExchange(&st->ShadowLive, 0, 0);
        st->Journal.shadow_leases = (uint32_t)InterlockedCompareExchange(&st->ShadowLeases, 0, 0);
        st->Journal.flush_tlb = (uint32_t)InterlockedCompareExchange(&st->FlushTlb, 0, 0);
        RtlCopyMemory(&st->JournalCopy, &st->Journal, sizeof(st->JournalCopy));
        KeReleaseSpinLock(&st->JournalLock, irql);
        status = IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                         KEY_READ | KEY_WRITE, &key);
        if (NT_SUCCESS(status))
        {
            RtlInitUnicodeString(&name, L"AgxwDdiJournal");
            status = ZwSetValueKey(key, &name, 0, REG_BINARY, &st->JournalCopy,
                                   (ULONG)sizeof(st->JournalCopy));
            AgxwG17rWriteSetRootCounts(st, key);
            AgxwG17rWriteBoot2Counts(st, key);
            AgxwG17rWriteIrqCounts(st, Adapter, key);
            {
                /* Display: flips that named a non-primary (DirectFlip or
                 * independent flip of an ordinary shared allocation; see
                 * TunableScanoutPrimaryOnly), and the policy in force. */
                ULONG nonPrimary = (ULONG)InterlockedCompareExchange(
                    &Adapter->DisplayNonPrimaryScanoutCount, 0, 0);
                ULONG policy = (ULONG)InterlockedCompareExchange(
                    &Adapter->TunableScanoutPrimaryOnly, 0, 0);
                RtlInitUnicodeString(&name, L"AgxwDisplayNonPrimaryScanouts");
                (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &nonPrimary,
                                    (ULONG)sizeof(nonPrimary));
                RtlInitUnicodeString(&name, L"AgxwScanoutPrimaryOnlyApplied");
                (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &policy,
                                    (ULONG)sizeof(policy));
            }
            AgxwG17rWriteDisplayCounts(Adapter, key);
            AgxwG17rWriteHangDiag(st, Adapter, key);
            if (urgent != 0)
                (VOID)ZwFlushKey(key);
            ZwClose(key);
        }
        if (NT_SUCCESS(status))
        {
            KeAcquireSpinLock(&st->JournalLock, &irql);
            st->Journal.persisted++;
            KeReleaseSpinLock(&st->JournalLock, irql);
        }
        else
        {
            (VOID)InterlockedExchange(&st->JournalDirty, 1);
            if (urgent != 0)
                (VOID)InterlockedExchange(&st->JournalUrgent, 1);
        }
    }
    if (InterlockedExchange(&st->PersistPending, 0) != 0)
        AgxwG17SessionPersistJob(Adapter, st->PersistJob, st->PersistResult);
    (VOID)InterlockedExchange(&st->FlushOwner, 0);
}

_Use_decl_annotations_
VOID AgxwG17RenderFlushJournalDeferred(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (InterlockedCompareExchange(&st->JournalUrgent, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->PersistPending, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->RefusalRecordPending, 0, 0) != 0)
    {
        AgxwG17RenderFlushJournal(Adapter);
    }
    else if (InterlockedCompareExchange(&st->JournalDirty, 0, 0) != 0 &&
             KeQueryInterruptTime() -
                 (ULONGLONG)InterlockedCompareExchange64(&st->JournalLastWrite, 0, 0) >=
                 10000000u)
    {
        if (InterlockedCompareExchange(&st->JournalWorkQueued, 1, 0) == 0)
            ExQueueWorkItem(&st->JournalWork, DelayedWorkQueue);
    }
}

static VOID AgxwG17rNoteNotify(AGXW_G17R_STATE *St, NTSTATUS Sync, BOOLEAN DpcCalled,
                               BOOLEAN Dpc, BOOLEAN Fault)
{
    KIRQL irql;

    KeAcquireSpinLock(&St->JournalLock, &irql);
    /* S5: the first callback result and every failure are written at once. */
    if (St->Journal.sync_first == AGXW_G17_DDI_STATUS_NONE || !NT_SUCCESS(Sync))
        (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    if (St->Journal.sync_first == AGXW_G17_DDI_STATUS_NONE)
        St->Journal.sync_first = (int32_t)Sync;
    St->Journal.sync_last = (int32_t)Sync;
    if (NT_SUCCESS(Sync))
        St->Journal.sync_ok++;
    else
        St->Journal.sync_fail++;
    if (DpcCalled)
    {
        if (Dpc)
            St->Journal.dpc_true++;
        else
            St->Journal.dpc_false++;
    }
    if (NT_SUCCESS(Sync))
    {
        if (Fault)
            St->Journal.faults++;
        else
            St->Journal.notified++;
    }
    KeReleaseSpinLock(&St->JournalLock, irql);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
}

/* ---- Device-VM mapper callbacks (DeviceLock held) ----------------------------------- */

#define AGXW_G17R_UAT_DIRTY_SLOTS 64u

typedef struct _AGXW_G17R_UAT_DIRTY_RANGE {
    uintptr_t PageBase;
    uint32_t MinOffset;
    uint32_t MaxEnd;
} AGXW_G17R_UAT_DIRTY_RANGE;

typedef struct _AGXW_G17R_MAPPER {
    struct agxw_kernel_uat_mapper Mapper; /* MUST remain offset 0 for Vm->Mapper */
    AGXW_G17R_STATE *State;
    HANDLE Process;
    AGXW_G17R_UAT_DIRTY_RANGE DirtyRanges[AGXW_G17R_UAT_DIRTY_SLOTS];
    uint32_t DirtyCount;
} AGXW_G17R_MAPPER;

static void AgxwG17rUatFlushDirty(AGXW_G17R_MAPPER *Wrapper)
{
    if (Wrapper == NULL || Wrapper->DirtyCount == 0u)
        return;
#if defined(_M_ARM64) && defined(_KERNEL_MODE)
    __dsb(_ARM64_BARRIER_ISHST);
    for (uint32_t i = 0u; i < Wrapper->DirtyCount; i++)
    {
        uintptr_t start =
            (Wrapper->DirtyRanges[i].PageBase + Wrapper->DirtyRanges[i].MinOffset) &
            ~(uintptr_t)63u;
        uintptr_t end = Wrapper->DirtyRanges[i].PageBase + Wrapper->DirtyRanges[i].MaxEnd;
        for (uintptr_t addr = start; addr < end; addr += 64u)
        {
            __asm__ __volatile__("dc cvac, %0" :: "r"(addr) : "memory");
        }
    }
    __dsb(_ARM64_BARRIER_SY);
#endif
    Wrapper->DirtyCount = 0u;
}

static void AgxwG17rUatMarkDirty(AGXW_G17R_MAPPER *Wrapper, uintptr_t PageBase,
                                 uint32_t Offset, uint32_t Length)
{
    uint32_t end = Offset + Length;
    uint32_t count = Wrapper->DirtyCount;

    if (count != 0u)
    {
        /* Hot path: consecutive PTE writes land in the same L3 page. */
        AGXW_G17R_UAT_DIRTY_RANGE *last = &Wrapper->DirtyRanges[count - 1u];
        if (last->PageBase == PageBase)
        {
            if (Offset < last->MinOffset)
                last->MinOffset = Offset;
            if (end > last->MaxEnd)
                last->MaxEnd = end;
            return;
        }
        for (uint32_t i = 0u; i + 1u < count; i++)
        {
            if (Wrapper->DirtyRanges[i].PageBase == PageBase)
            {
                if (Offset < Wrapper->DirtyRanges[i].MinOffset)
                    Wrapper->DirtyRanges[i].MinOffset = Offset;
                if (end > Wrapper->DirtyRanges[i].MaxEnd)
                    Wrapper->DirtyRanges[i].MaxEnd = end;
                return;
            }
        }
        if (count >= AGXW_G17R_UAT_DIRTY_SLOTS)
        {
            AgxwG17rUatFlushDirty(Wrapper);
            count = 0u;
        }
    }
    Wrapper->DirtyRanges[count].PageBase = PageBase;
    Wrapper->DirtyRanges[count].MinOffset = Offset;
    Wrapper->DirtyRanges[count].MaxEnd = end;
    Wrapper->DirtyCount = count + 1u;
}

_Static_assert(offsetof(AGXW_G17R_MAPPER, Mapper) == 0u,
               "AGXW_G17R_MAPPER.Mapper must be at offset 0");

static void AgxwG17rUatTlbi(void *Context);
static VOID AgxwG17rTableHashInsertLocked(AGXW_G17R_STATE *St, ULONG Index, uint64_t Physical);

static int32_t AgxwG17rUatAllocate(void *Context, uint32_t Level, struct agxw_kernel_uat_page *Out)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;
    uint64_t pa = 0;
    PUCHAR cpu = NULL;

    AGXW_UNUSED(Level);
    if (st == NULL || st->Tables == NULL || Out == NULL)
        return -1;
    if (st->TableFreeCount != 0u)
    {
        if (st->TableFreeTlbiNeeded)
        {
            if (st->Adapter == NULL ||
                InterlockedCompareExchange(&st->Adapter->G17GpuOff, 0, 0) == 0)
                AgxwG17rUatTlbi(Context);
            KeMemoryBarrier();
            st->TableFreeTlbiNeeded = FALSE;
        }
        for (ULONG i = 0; i < st->TableCount; i++)
        {
            if (!st->Tables[i].Free)
                continue;
            cpu = st->Tables[i].Cpu;
            pa = st->Tables[i].Physical;
            RtlZeroMemory(cpu, AGXW_G17R_PAGE);
            if (AgxwNeedsUatTableClean(st->Adapter))
                AgxwCleanDcachePoc((const VOID *)cpu, AGXW_G17R_PAGE);
            KeMemoryBarrier();
            st->Tables[i].Free = FALSE;
            st->Tables[i].OwnerProcess = wrapper->Process;
            st->Tables[i].Reachable = FALSE;
            st->TableFreeCount--;
            Out->physical_address = pa;
            Out->cpu_cookie = (uint64_t)(ULONG_PTR)cpu;
            Out->platform_cookie = pa;
            return 0;
        }
        st->TableFreeCount = 0u;
    }
    if (st->TableCount >= AGXW_G17R_TABLES)
        return -1;
    cpu = AgxwG17SessionAllocate(AGXW_G17R_PAGE, FALSE, &pa);
    if (cpu == NULL)
        return -1;
    st->Tables[st->TableCount].Physical = pa;
    st->Tables[st->TableCount].Cpu = cpu;
    st->Tables[st->TableCount].OwnerProcess = wrapper->Process;
    st->Tables[st->TableCount].Free = FALSE;
    st->Tables[st->TableCount].Reachable = FALSE;
    AgxwG17rTableHashInsertLocked(st, st->TableCount, pa);
    st->TableCount++;
    Out->physical_address = pa;
    Out->cpu_cookie = (uint64_t)(ULONG_PTR)cpu;
    Out->platform_cookie = pa;
    return 0;
}

static ULONG AgxwG17rTableHashSlot(uint64_t Physical)
{
    uint64_t p = Physical >> 14u;
    p ^= p >> 11u;
    p ^= p >> 21u;
    return (ULONG)(p & AGXW_G17R_TABLE_HASH_MASK);
}

static VOID AgxwG17rTableHashInsertLocked(AGXW_G17R_STATE *St, ULONG Index, uint64_t Physical)
{
    ULONG slot = AgxwG17rTableHashSlot(Physical);

    for (ULONG probe = 0u; probe < AGXW_G17R_TABLE_HASH_SIZE; probe++)
    {
        USHORT cur = St->TableHash[slot];
        if (cur == 0u || (ULONG)(cur - 1u) == Index)
        {
            St->TableHash[slot] = (USHORT)(Index + 1u);
            return;
        }
        slot = (slot + 1u) & AGXW_G17R_TABLE_HASH_MASK;
    }
}

static LONG AgxwG17rFindTableIndexLocked(const AGXW_G17R_STATE *St, uint64_t Physical)
{
    ULONG slot;

    if (St == NULL || St->Tables == NULL || St->TableCount == 0u || Physical == 0u)
        return -1;
    slot = AgxwG17rTableHashSlot(Physical);
    for (ULONG probe = 0u; probe < AGXW_G17R_TABLE_HASH_SIZE; probe++)
    {
        USHORT cur = St->TableHash[slot];
        if (cur == 0u)
            return -1;
        if ((ULONG)(cur - 1u) < St->TableCount && St->Tables[cur - 1u].Physical == Physical)
            return (LONG)(cur - 1u);
        slot = (slot + 1u) & AGXW_G17R_TABLE_HASH_MASK;
    }
    return -1;
}

/* Recycle unreachable/rolled-back tables into the internal free list (never
 * returning physical pages to Windows) and require TLBI + zero before reuse. */
static void AgxwG17rUatFree(void *Context, const struct agxw_kernel_uat_page *Page)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;
    LONG idx;

    if (st == NULL || st->Tables == NULL || Page == NULL || Page->physical_address == 0u)
        return;
    if (wrapper->DirtyCount != 0u)
        AgxwG17rUatFlushDirty(wrapper);
    idx = AgxwG17rFindTableIndexLocked(st, Page->physical_address);
    if (idx >= 0 && !st->Tables[idx].Free && st->Tables[idx].OwnerProcess == wrapper->Process)
    {
        st->Tables[idx].Free = TRUE;
        st->Tables[idx].OwnerProcess = NULL;
        st->Tables[idx].Reachable = FALSE;
        st->TableFreeCount++;
        st->TableFreeTlbiNeeded = TRUE;
    }
}

static int32_t AgxwG17rUatRead(void *Context, const struct agxw_kernel_uat_page *Page,
                               uint32_t Offset, uint64_t *Value)
{
    AGXW_UNUSED(Context);
    if (Page == NULL || Value == NULL || Page->cpu_cookie == 0u ||
        Offset > AGXW_G17R_PAGE - 8u || (Offset & 7u) != 0u)
        return -1;
    *Value = *(volatile uint64_t *)((PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset);
    return 0;
}

static int32_t AgxwG17rUatWrite(void *Context, const struct agxw_kernel_uat_page *Page,
                                uint32_t Offset, uint64_t Value)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;
    volatile uint64_t *dst;
    if (Page == NULL || Page->cpu_cookie == 0u || Offset > AGXW_G17R_PAGE - 8u ||
        (Offset & 7u) != 0u)
        return -1;
    dst = (volatile uint64_t *)((PUCHAR)(ULONG_PTR)Page->cpu_cookie + Offset);
    *dst = Value;
    if (st != NULL && AgxwNeedsUatTableClean(st->Adapter))
    {
        if (wrapper->Mapper.transaction_active != 0u)
            AgxwG17rUatMarkDirty(wrapper, (uintptr_t)Page->cpu_cookie, Offset, sizeof(uint64_t));
        else
            AgxwCleanDcachePoc((const VOID *)dst, sizeof(uint64_t));
    }
    return 0;
}

static void AgxwG17rUatTlbi(void *Context)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;

    if (wrapper != NULL && wrapper->DirtyCount != 0u)
        AgxwG17rUatFlushDirty(wrapper);
    if (st != NULL && st->SharedContext != 0u && !st->M5TlbiAll)
        AgxwG17SessionTlbiAsid(st->SharedContext);
    else
        AgxwG17SessionTlbiAll();
}

/* VidMm's tables are reached through their retained hardware twins; tables
 * this file allocated through its own ledger. Nothing else is admitted. */
static int32_t AgxwG17rUatResolve(void *Context, uint64_t Physical, struct agxw_kernel_uat_page *Out)
{
    AGXW_G17R_MAPPER *wrapper = (AGXW_G17R_MAPPER *)Context;
    AGXW_G17R_STATE *st = wrapper != NULL ? wrapper->State : NULL;
    uint64_t cpu = 0;

    if (st == NULL || Out == NULL || (Physical & (AGXW_G17R_PAGE - 1u)) != 0u)
        return -1;
    if (!AgxwResolveGpuCpuPageLocked(st->Adapter, Physical, &cpu) || cpu == 0u)
    {
        LONG idx = AgxwG17rFindTableIndexLocked(st, Physical);
        cpu = 0;
        if (idx >= 0 && !st->Tables[idx].Free)
            cpu = (uint64_t)(ULONG_PTR)st->Tables[idx].Cpu;
        if (cpu == 0u && st->EmptyRootCpu != NULL && st->EmptyRoot == Physical)
            cpu = (uint64_t)(ULONG_PTR)st->EmptyRootCpu;
        for (ULONG v = 1; cpu == 0u && v < AGXW_G17R_SLOTS; v++)
        {
            if (st->Vm[v].EmptyRootCpu != NULL && st->Vm[v].EmptyRoot == Physical)
                cpu = (uint64_t)(ULONG_PTR)st->Vm[v].EmptyRootCpu;
        }
        if (cpu == 0u)
            return -1;
    }
    Out->physical_address = Physical;
    Out->cpu_cookie = cpu;
    Out->platform_cookie = Physical;
    return 0;
}

static VOID AgxwG17rMarkTableReachableLocked(AGXW_G17R_STATE *St, uint64_t Physical)
{
    LONG idx = AgxwG17rFindTableIndexLocked(St, Physical);

    if (idx >= 0 && !St->Tables[idx].Free)
        St->Tables[idx].Reachable = TRUE;
}

static uint64_t AgxwG17rResolveTableCpuLocked(AGXW_G17R_STATE *St, uint64_t Physical)
{
    uint64_t cpu = 0u;
    LONG idx;

    if (AgxwResolveGpuCpuPageLocked(St->Adapter, Physical, &cpu) && cpu != 0u)
        return cpu;
    idx = AgxwG17rFindTableIndexLocked(St, Physical);
    if (idx >= 0 && !St->Tables[idx].Free)
        return (uint64_t)(ULONG_PTR)St->Tables[idx].Cpu;
    return 0u;
}

/* Walk Vm's 3-level 16 KiB UAT page table to resolve a client 42-bit GPU VA
 * (encoded by d3dkmt_bo_bind_object as (handle << 14) + offset) to a physical
 * address for host-published GPU timestamp writeback. */
static uint64_t AgxwG17rResolveTimestampVaPaLocked(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm,
                                                   uint32_t Handle, uint32_t Offset)
{
    const uint64_t tableMask = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    uint64_t va, rootCpu, rootPde, midPa, midCpu, midPde, leafPa, leafCpu, leafPte;
    uint32_t rIdx, mIdx, lIdx;

    if (St == NULL || Vm == NULL || Vm->Root == 0u || Handle == 0u)
        return 0u;
    va = ((uint64_t)Handle << 14u) + (uint64_t)Offset;
    if ((va & 7u) != 0u || va >= AgxwG17rProfileVaLimit(St))
        return 0u;
    rIdx = (uint32_t)((va >> 36u) & 0x7ffu);
    mIdx = (uint32_t)((va >> 25u) & 0x7ffu);
    lIdx = (uint32_t)((va >> 14u) & 0x7ffu);
    rootCpu = AgxwG17rResolveTableCpuLocked(St, Vm->Root);
    if (rootCpu == 0u)
        return 0u;
    rootPde = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)rootCpu +
                                           (SIZE_T)rIdx * sizeof(uint64_t));
    if ((rootPde & tableMask) != tableMask)
        return 0u;
    midPa = rootPde & NTASI_AGX_UAT_OFFSET_MASK;
    midCpu = AgxwG17rResolveTableCpuLocked(St, midPa);
    if (midCpu == 0u)
        return 0u;
    midPde = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)midCpu +
                                          (SIZE_T)mIdx * sizeof(uint64_t));
    if ((midPde & tableMask) != tableMask)
        return 0u;
    leafPa = midPde & NTASI_AGX_UAT_OFFSET_MASK;
    leafCpu = AgxwG17rResolveTableCpuLocked(St, leafPa);
    if (leafCpu == 0u)
        return 0u;
    leafPte = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)leafCpu +
                                           (SIZE_T)lIdx * sizeof(uint64_t));
    if ((leafPte & NTASI_AGX_UAT_PTE_VALID) == 0u)
        return 0u;
    return (leafPte & NTASI_AGX_UAT_OFFSET_MASK) + (va & (AGXW_G17R_PAGE - 1u));
}

static __forceinline VOID AgxwG17rClearDriverPdeSnapLocked(AGXW_G17R_VM *Vm)
{
    if (Vm == NULL)
        return;
    Vm->DriverRootCount = 0u;
    Vm->DriverMidCount = 0u;
    Vm->DriverPdeSnapValid = FALSE;
}

/* Snapshot the exact root and mid PDEs covering every driver object (and its
 * guard pages) in Vm once ObjectsVerified is proven TRUE. On G15C/AGX3, driver
 * objects span multiple L0 roots (e.g. root[1] + root[7]) and >64 L2 mids in
 * the 42-bit 3-level 16 KiB UAT hierarchy (shift 36 -> 25 -> 14). */
static VOID AgxwG17rCaptureDriverPdesLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm)
{
    const struct agxw_g17_vm_object *objs;
    const uint64_t tableMask = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    uint64_t rootCpu;
    uint64_t rootMidCpu[AGXW_G17R_DRIVER_PDE_MAX_ROOTS];
    uint32_t rootCount = 0u;
    uint32_t midCount = 0u;

    AgxwG17rClearDriverPdeSnapLocked(Vm);
    if (St == NULL || Vm == NULL || !Vm->ObjectsVerified || Vm->Root == 0u ||
        Vm->ObjectCount == 0u)
        return;
    objs = St->SharedObjects != NULL ? St->SharedObjects : Vm->Objects;
    if (objs == NULL)
        return;
    rootCpu = AgxwG17rResolveTableCpuLocked(St, Vm->Root);
    if (rootCpu == 0u)
        return;
    for (uint32_t i = 0u; i < Vm->ObjectCount; i++)
    {
        uint64_t objBytes = (uint64_t)objs[i].pages * AGXW_G17R_PAGE;
        uint64_t lo, hi;
        uint32_t firstRoot, lastRoot;

        if (objs[i].pages == 0u || objs[i].va > UINT64_MAX - objBytes - AGXW_G17R_PAGE)
            return;
        lo = objs[i].va >= AGXW_G17R_PAGE ? objs[i].va - AGXW_G17R_PAGE : 0u;
        hi = objs[i].va + objBytes + AGXW_G17R_PAGE;
        firstRoot = (uint32_t)(lo >> 36u);
        lastRoot = (uint32_t)((hi - 1u) >> 36u);
        if (lastRoot > 63u)
            return;
        for (uint32_t r = firstRoot; r <= lastRoot; r++)
        {
            uint32_t rootSlot = rootCount;
            uint64_t rLo, rHi;
            uint32_t firstMid, lastMid;

            for (uint32_t s = 0u; s < rootCount; s++)
            {
                if (Vm->DriverRootIdx[s] == (uint16_t)r)
                {
                    rootSlot = s;
                    break;
                }
            }
            if (rootSlot == rootCount)
            {
                uint64_t rootPde, midPa, midCpu;

                if (rootCount >= AGXW_G17R_DRIVER_PDE_MAX_ROOTS)
                    return;
                rootPde = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)rootCpu +
                                                       (SIZE_T)r * sizeof(uint64_t));
                if ((rootPde & tableMask) != tableMask)
                    return;
                midPa = rootPde & NTASI_AGX_UAT_OFFSET_MASK;
                midCpu = AgxwG17rResolveTableCpuLocked(St, midPa);
                if (midCpu == 0u)
                    return;
                Vm->DriverRootIdx[rootCount] = (uint16_t)r;
                Vm->DriverRootPde[rootCount] = rootPde;
                rootMidCpu[rootCount] = midCpu;
                rootSlot = rootCount++;
            }

            rLo = (r == firstRoot) ? lo : ((uint64_t)r << 36u);
            rHi = (r == lastRoot) ? hi : ((uint64_t)(r + 1u) << 36u);
            firstMid = (uint32_t)((rLo >> 25u) & 0x7ffu);
            lastMid = (uint32_t)(((rHi - 1u) >> 25u) & 0x7ffu);
            for (uint32_t m = firstMid; m <= lastMid; m++)
            {
                BOOLEAN seen = FALSE;
                for (uint32_t k = 0u; k < midCount; k++)
                {
                    if (Vm->DriverMidRootSlot[k] == (uint8_t)rootSlot &&
                        Vm->DriverMidIdx[k] == (uint16_t)m)
                    {
                        seen = TRUE;
                        break;
                    }
                }
                if (seen)
                    continue;
                if (midCount >= AGXW_G17R_DRIVER_PDE_MAX_MIDS)
                    return;
                Vm->DriverMidRootSlot[midCount] = (uint8_t)rootSlot;
                Vm->DriverMidIdx[midCount] = (uint16_t)m;
                Vm->DriverMidPde[midCount] =
                    *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)rootMidCpu[rootSlot] +
                                                 (SIZE_T)m * sizeof(uint64_t));
                midCount++;
            }
        }
    }
    if (rootCount == 0u || midCount == 0u)
        return;
    Vm->DriverRootPa = Vm->Root;
    Vm->DriverRootCount = rootCount;
    Vm->DriverMidCount = midCount;
    Vm->DriverPdeSnapValid = TRUE;
}

static BOOLEAN AgxwG17rDriverPdesIntactLocked(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm)
{
    const uint64_t tableMask = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    uint64_t rootCpu;
    uint64_t rootMidCpu[AGXW_G17R_DRIVER_PDE_MAX_ROOTS];

    if (St == NULL || Vm == NULL || !Vm->ObjectsVerified || !Vm->DriverPdeSnapValid ||
        Vm->DriverRootCount == 0u ||
        Vm->DriverRootCount > AGXW_G17R_DRIVER_PDE_MAX_ROOTS ||
        Vm->DriverMidCount == 0u ||
        Vm->DriverMidCount > AGXW_G17R_DRIVER_PDE_MAX_MIDS ||
        Vm->Root == 0u || Vm->Root != Vm->DriverRootPa)
        return FALSE;
    rootCpu = AgxwG17rResolveTableCpuLocked(St, Vm->Root);
    if (rootCpu == 0u)
        return FALSE;
    for (uint32_t s = 0u; s < Vm->DriverRootCount; s++)
    {
        uint32_t rIdx = Vm->DriverRootIdx[s];
        uint64_t rootPde, midPa, midCpu;

        if (rIdx > 63u)
            return FALSE;
        rootPde = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)rootCpu +
                                               (SIZE_T)rIdx * sizeof(uint64_t));
        if (rootPde != Vm->DriverRootPde[s] || (rootPde & tableMask) != tableMask)
            return FALSE;
        midPa = rootPde & NTASI_AGX_UAT_OFFSET_MASK;
        midCpu = AgxwG17rResolveTableCpuLocked(St, midPa);
        if (midCpu == 0u)
            return FALSE;
        rootMidCpu[s] = midCpu;
    }
    for (uint32_t k = 0u; k < Vm->DriverMidCount; k++)
    {
        uint8_t slot = Vm->DriverMidRootSlot[k];
        uint64_t cur;

        if (slot >= Vm->DriverRootCount || Vm->DriverMidIdx[k] >= 2048u)
            return FALSE;
        cur = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)rootMidCpu[slot] +
                                           (SIZE_T)Vm->DriverMidIdx[k] * sizeof(uint64_t));
        if (cur != Vm->DriverMidPde[k])
            return FALSE;
    }
    return TRUE;
}

/* Reclaim orphaned UAT tables belonging to Process whose creating VM/mapper
 * was already destroyed (e.g. repeated CreateDevice/DestroyDevice churn in one
 * process). Must be called under DeviceLock outside any active UAT transaction. */
static VOID AgxwG17rReclaimOrphanedTablesForProcessLocked(AGXW_G17R_STATE *St, HANDLE Process)
{
    const ULONG entriesPerPage = AGXW_G17R_PAGE / (ULONG)sizeof(uint64_t);
    const uint64_t tableMask = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    BOOLEAN foundRoot = FALSE;

    if (St == NULL || St->Tables == NULL || Process == NULL ||
        InterlockedCompareExchange(&St->Lost, 0, 0) != 0)
        return;
    if (St->InflightSlot != 0u && St->InflightSlot < AGXW_G17R_SLOTS &&
        St->Vm[St->InflightSlot].Process == Process)
        return;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        const AGXW_G17R_VM *vm = &St->Vm[v];
        if ((!vm->Assigned && !vm->Retained) || vm->Process != Process)
            continue;
        if (vm->Inflight || vm->PendingCount != 0u || (vm->JobBroken && !vm->Recovered) || vm->Stale)
            return;
        if (vm->Published)
        {
            uint64_t rootCpu = 0u;
            if (vm->Root == 0u || !AgxwResolveGpuCpuPageLocked(St->Adapter, vm->Root, &rootCpu) ||
                rootCpu == 0u)
                return;
            foundRoot = TRUE;
        }
    }
    if (!foundRoot)
        return;
    for (ULONG i = 0u; i < St->TableCount; i++)
        St->Tables[i].Reachable = FALSE;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        const AGXW_G17R_VM *vm = &St->Vm[v];
        uint64_t rootCpu = 0u;
        BOOLEAN duplicate = FALSE;

        if ((!vm->Assigned && !vm->Retained) || vm->Process != Process)
            continue;
        /* Keep tables still tracked as owned by a live mapper (that mapper will
         * release them via AgxwG17rUatFree on reconcile). */
        if (vm->Mapper != NULL)
        {
            for (uint32_t t = 0u; t < AGXW_KERNEL_UAT_MAX_TABLES; t++)
            {
                if (vm->Mapper->tables[t].in_use != 0u && vm->Mapper->tables[t].owned != 0u)
                    AgxwG17rMarkTableReachableLocked(St, vm->Mapper->tables[t].page.physical_address);
            }
        }
        if (!vm->Published || vm->Root == 0u)
            continue;
        for (ULONG prev = 1u; prev < v; prev++)
        {
            if ((St->Vm[prev].Assigned || St->Vm[prev].Retained) &&
                St->Vm[prev].Process == Process && St->Vm[prev].Published &&
                St->Vm[prev].Root == vm->Root)
            {
                duplicate = TRUE;
                break;
            }
        }
        if (duplicate)
            continue;
        if (!AgxwResolveGpuCpuPageLocked(St->Adapter, vm->Root, &rootCpu) || rootCpu == 0u)
            return;
        for (ULONG e1 = 0u; e1 < entriesPerPage; e1++)
        {
            uint64_t desc1 = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)rootCpu +
                                                          (SIZE_T)e1 * sizeof(uint64_t));
            uint64_t l2Pa;
            uint64_t l2Cpu;

            if ((desc1 & tableMask) != tableMask)
                continue;
            l2Pa = desc1 & NTASI_AGX_UAT_OFFSET_MASK;
            AgxwG17rMarkTableReachableLocked(St, l2Pa);
            l2Cpu = AgxwG17rResolveTableCpuLocked(St, l2Pa);
            if (l2Cpu == 0u)
                return; /* fail closed: never reclaim if any L2 branch cannot be walked */
            for (ULONG e2 = 0u; e2 < entriesPerPage; e2++)
            {
                uint64_t desc2 = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)l2Cpu +
                                                              (SIZE_T)e2 * sizeof(uint64_t));
                if ((desc2 & tableMask) != tableMask)
                    continue;
                AgxwG17rMarkTableReachableLocked(St, desc2 & NTASI_AGX_UAT_OFFSET_MASK);
            }
        }
    }
    for (ULONG i = 0u; i < St->TableCount; i++)
    {
        if (!St->Tables[i].Free && St->Tables[i].OwnerProcess == Process && !St->Tables[i].Reachable)
        {
            St->Tables[i].Free = TRUE;
            St->Tables[i].OwnerProcess = NULL;
            St->TableFreeCount++;
            St->TableFreeTlbiNeeded = TRUE;
        }
    }
}

static VOID AgxwG17rFreeVmMapperLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm)
{
    if (Vm == NULL || Vm->Mapper == NULL)
        return;
    if (St != NULL && St->SharedJob != NULL && St->SharedJob->vm == Vm->Mapper)
    {
        St->SharedJob->vm = NULL;
        St->SharedJob->prepared_valid = 0u;
        St->SharedJob->prepared_pipelined = 0u;
        St->SharedJob->prepared_vm = NULL;
    }
    ExFreePoolWithTag(Vm->Mapper, AGXW_G17R_TAG);
    Vm->Mapper = NULL;
}

/* ---- VM backend (CreateDevice / DestroyDevice, DeviceLock held) --------------------- */

static int AgxwG17rServiceSlotLocked(AGXW_G17R_STATE *St, ULONG Slot, BOOLEAN DeferCrossVmDrain);
static int AgxwG17rServiceActiveLocked(AGXW_G17R_STATE *St, BOOLEAN DeferCrossVmDrain);
static VOID AgxwG17rHaltLocked(AGXW_G17R_STATE *St, LONG Result, ULONG Tag);
static BOOLEAN AgxwG17rIdlePollLocked(AGXW_G17R_STATE *St, ULONGLONG Now);
static VOID AgxwG17rDropOutstanding(AGXW_G17R_STATE *St);
static VOID AgxwG17rSyncOutstanding(AGXW_G17R_STATE *St);
static VOID AgxwG17rLose(AGXW_G17R_STATE *St, struct agxw_g17_job *Job, LONG Result);
static BOOLEAN AgxwG17rRecoverG15FaultLocked(AGXW_G17R_STATE *St, ULONG Slot, AGXW_G17R_VM *Vm,
                                             UINT HeadFence, LONG Result, BOOLEAN ContextOnly);
static BOOLEAN AgxwG17rTakeTimeoutLocked(AGXW_G17R_STATE *St);
static ULONG AgxwG17rCancelDepartingLocked(AGXW_G17R_STATE *St, ULONG Slot);
static int AgxwG17rRetractActiveLocked(AGXW_G17R_STATE *St, USHORT Ddi, ULONG Where);
static int AgxwG17rPublishActiveLocked(AGXW_G17R_STATE *St, ULONG Slot, USHORT Ddi, ULONG Where);
static VOID AgxwG17rParkSharedJobLocked(AGXW_G17R_STATE *St, ULONG FromSlot);
static NTSTATUS AgxwG17rHandOffToVmLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                          USHORT Ddi, ULONG ContextId, BOOLEAN *Lost);
static BOOLEAN AgxwG17rPowerLostLocked(AGXW_G17R_STATE *St);
static VOID AgxwG17rPollLocked(AGXW_G17R_STATE *St);

/* Microseconds since `Start` on the performance counter. The interrupt-time
 * clock moves in timer ticks (boot 102's hand-offs read 16856 and 0 us). */
static uint64_t AgxwG17rElapsedUs(LARGE_INTEGER Start, LARGE_INTEGER Frequency)
{
    LARGE_INTEGER end = KeQueryPerformanceCounter(NULL);

    if (Frequency.QuadPart <= 0 || end.QuadPart <= Start.QuadPart)
        return 0;
    return (uint64_t)(end.QuadPart - Start.QuadPart) * 1000000u / (uint64_t)Frequency.QuadPart;
}

/* A12: which device holds the job, in which hand-off mode, and the
 * generations it retired (BINDING; decode-ddi-journal.py reason 37). */
static VOID AgxwG17rRecordBinding(AGXW_G17R_STATE *St, USHORT Ddi, const AGXW_G17R_VM *Vm, ULONG Where)
{
    uint32_t generation, used;

    if (Vm->Job == NULL || Vm->Ordinal == 0u)
        return;
    generation = Vm->Job->generation;
    used = generation >= Vm->FirstGeneration ? generation - Vm->FirstGeneration : 0u;
    AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_BINDING, STATUS_SUCCESS, Where,
                   ((ULONGLONG)(Vm->Ordinal & 0xffffu) << 48) |
                       ((ULONGLONG)(agxw_g17_job_scrub_enforced(Vm->Job)
                                        ? AGXW_G17_BINDING_SCRUB_ENFORCED
                                        : AGXW_G17_BINDING_UNSAFE_NO_SCRUB)
                        << 40) |
                       ((ULONGLONG)(used & 0xfffffu) << 20) | (generation & 0xfffffu));
}

/* Item 50 (H1, H2, H5, H10), DeviceLock held: retract the currently published
 * client VM from hardware TTBAT[SharedContext] by writing (EmptyRoot, EmptyRoot)
 * and issuing TLBI ASIDE1OS(SharedContext). Must be called only when no work
 * is in flight (or after a fault/stop). */
static int AgxwG17rRetractActiveLocked(AGXW_G17R_STATE *St, USHORT Ddi, ULONG Where)
{
    uint32_t ctx;
    uint64_t empty;
    int result;

    if (St == NULL || St->ActiveSlot == 0u)
        return 0;
    if (St->Adapter != NULL &&
        InterlockedCompareExchange(&St->Adapter->G17GpuOff, 0, 0) != 0)
    {
        St->ActiveSlot = 0u;
        St->ActiveRoot = 0u;
        return 0;
    }
    if (AgxwG17rPowerLostLocked(St))
    {
        /* A device goes before the wake restarted the GPU: the table that
         * named its root went with the power, and the restart writes a new one
         * (AgxwG17rColdRestartLocked). Nothing can walk the root meanwhile. */
        St->ActiveSlot = 0u;
        St->ActiveRoot = 0u;
        return 0;
    }
    ctx = St->SharedContext != 0u ? St->SharedContext : St->Vm[St->ActiveSlot].Context;
    if (ctx == 0u || St->EmptyRootCpu == NULL)
        return AGXW_G17_BOOT_ERR_STATE;
    empty = St->EmptyRoot | 1u | ((uint64_t)ctx << 48);
    result = agxw_g17_boot_redirect_context(St->Boot, ctx, empty, empty);
    if (result != 0)
    {
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PUBLISH_FAILED, result, Where, empty);
        return result;
    }
    St->TtbatPublished = TRUE;
    St->ActiveSlot = 0u;
    St->ActiveRoot = 0u;
    return 0;
}

/* After a recovery the queues stand still, but the firmware goes on with what
 * it keeps in the address space they ran in (the pools every VM maps at the
 * same place). On the chips whose firmware halts the GPU itself that root stays
 * published until the next hand-off or its VM's end, as drm_aurora does: with
 * the empty root instead, each poll finds the GPU halted again by a fault that
 * belongs to nobody, and the last one meets the next program's work. */
static BOOLEAN AgxwG17rKeepsRoot(const AGXW_G17R_STATE *St)
{
    return !AgxwG17rIsV27Recoverable(St->Boot) && agxw_g17_boot_recoverable(St->Boot);
}

/* DeviceLock held: the entries at Va under Root, level by level. UINT64_MAX is a
 * table without a CPU address, an entry without VALID ends the walk. Returns the
 * level it ended at, 3 when the page is mapped. */
static ULONG AgxwG17rWalkLocked(AGXW_G17R_STATE *St, uint64_t Root, uint64_t Va, uint64_t Walk[3])
{
    const ULONG index[3] = {(ULONG)(Va >> 36), (ULONG)(Va >> 25) & 2047u, (ULONG)(Va >> 14) & 2047u};
    uint64_t table = Root;

    for (ULONG level = 0u; level < 3u; level++)
    {
        const uint64_t cpu = AgxwG17rResolveTableCpuLocked(St, table);
        if (cpu == 0u)
        {
            Walk[level] = UINT64_MAX; /* no such table: not an empty entry */
            return level;
        }
        Walk[level] = *(volatile const uint64_t *)((const UCHAR *)(ULONG_PTR)cpu +
                                                   (SIZE_T)index[level] * sizeof(uint64_t));
        if ((Walk[level] & NTASI_AGX_UAT_PTE_VALID) == 0u)
            return level;
        table = Walk[level] & NTASI_AGX_UAT_OFFSET_MASK;
    }
    return 3u;
}

/* DeviceLock held: may a command of Vm run as far as the shader helper page goes?
 * Every shader stage reads that page, which all devices of a process share but
 * only the one that bound it keeps resident: a command that runs without it
 * halts the GPU for everybody. FALSE only when a command of the same process
 * ran with the page before (H2, H3). Journaled once for each time it goes. */
static BOOLEAN AgxwG17rHelperPageReadyLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                             UINT Fence)
{
    uint64_t walk[3] = {0u, 0u, 0u};
    ULONG level;

    if (St->SharedContext == 0u || AgxwG17rProfileVaLimit(St) <= AGXW_42BIT_USC_EXEC_BASE)
        return TRUE;
    level = AgxwG17rWalkLocked(St, Vm->Root, AGXW_42BIT_USC_EXEC_BASE, walk);
    if (level == 3u)
    {
        Vm->WindowBaseSeen = TRUE;
        Vm->WindowBaseUsed = TRUE;
        return TRUE;
    }
    if (Vm->WindowBaseSeen)
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_WINDOW_BASE,
                       walk[level] == UINT64_MAX ? STATUS_NOT_FOUND : STATUS_SUCCESS,
                       AGXW_G17R_WHERE(Slot, Vm->Context, 0), ((ULONGLONG)level << 32) | Fence);
    Vm->WindowBaseSeen = FALSE;
    if (Vm->WindowBaseUsed)
        return FALSE;
    if (Vm->Process == NULL) /* no process: nothing shares its page */
        return TRUE;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        const AGXW_G17R_VM *other = &St->Vm[v];

        if ((other->Assigned || other->Retained) && other->Process == Vm->Process &&
            other->WindowBaseUsed)
            return FALSE;
    }
    return TRUE;
}

/* DeviceLock held: the queue's head no longer waits. */
static VOID AgxwG17rHelperHoldEndLocked(AGXW_G17R_STATE *St)
{
    const ULONG ms = (ULONG)(St->HelperHoldTime / 10000ull);

    if (St->HelperHoldSlot == 0u)
        return;
    if ((LONG)ms > InterlockedCompareExchange(&St->HelperHoldLongestMs, 0, 0))
        (VOID)InterlockedExchange(&St->HelperHoldLongestMs, (LONG)ms);
    St->HelperHoldSlot = 0u;
    St->HelperHoldTime = 0u;
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
}

/* DeviceLock held, after a recovery: whose address space the halts belong to and
 * what it holds at the fault address (AgxwG17RecoveryLog, diagnosis only). */
static VOID AgxwG17rDescribeRecoveryLocked(AGXW_G17R_STATE *St)
{
    struct agxw_g17_recovery_log *log = &St->Boot->recovery_log;
    const uint64_t root = St->ActiveSlot != 0u ? St->ActiveRoot : St->EmptyRoot;

    for (ULONG i = 0u; i < AGXW_G17_RECOVERY_LOG_EVENTS; i++)
    {
        struct agxw_g17_recovery_event *e = &log->events[i];
        const uint64_t va = (e->fault_address << 6) & ((UINT64_C(1) << 42) - 1u);

        if (e->ordinal == 0u || e->root != 0u)
            continue;
        e->root = root;
        if (St->ActiveSlot != 0u && St->ActiveSlot < AGXW_G17R_SLOTS &&
            St->Vm[St->ActiveSlot].Process != NULL)
        {
            const PAGXW_PROCESS process = (PAGXW_PROCESS)St->Vm[St->ActiveSlot].Process;
            if (process->Magic == AGXW_PROCESS_MAGIC)
                e->pid = (ULONG)(ULONG_PTR)process->OwnerProcessId;
        }
        if (e->fault_info == 0u || ((e->fault_info >> 17) & 0x3fu) != St->SharedContext)
            continue;
        (VOID)AgxwG17rWalkLocked(St, root, va, e->walk);
    }
}

/* Item 50 (H1, H2), DeviceLock held: publish Slot's recorded root into
 * hardware TTBAT[SharedContext] under the firmware handoff lock and issue
 * TLBI ASIDE1OS(SharedContext). */
static int AgxwG17rPublishActiveLocked(AGXW_G17R_STATE *St, ULONG Slot, USHORT Ddi, ULONG Where)
{
    AGXW_G17R_VM *vm;
    uint64_t readback[2] = {0, 0};
    int result;

    if (St == NULL || Slot == 0u || Slot >= AGXW_VM_CONTEXT_COUNT)
        return AGXW_G17_BOOT_ERR_ARGUMENT;
    vm = &St->Vm[Slot];
    if (!vm->Assigned || !vm->Published || vm->Context == 0u)
        return AGXW_G17_BOOT_ERR_STATE;
    if (St->ActiveSlot == Slot && St->ActiveRoot == vm->Root)
        return 0;
    if (St->TtbatPublished && St->ActiveSlot != 0u && St->ActiveSlot < AGXW_VM_CONTEXT_COUNT)
    {
        const AGXW_G17R_VM *activeVm = &St->Vm[St->ActiveSlot];
        if (activeVm->Assigned && activeVm->Published &&
            activeVm->Process != NULL && activeVm->Process == vm->Process &&
            activeVm->Context == vm->Context &&
            St->ActiveRoot == vm->Root &&
            activeVm->Ttb[0] == vm->Ttb[0] && activeVm->Ttb[1] == vm->Ttb[1] &&
            activeVm->LastTlbFlushSeq == St->PteChangeSeqGen)
        {
            St->ActiveSlot = Slot;
            vm->LastTlbFlushSeq = St->PteChangeSeqGen;
            return 0;
        }
    }
    result = St->TtbatPublished
                 ? agxw_g17_boot_replace_context(St->Boot, vm->Context, vm->Ttb[0], vm->Ttb[1])
                 : agxw_g17_boot_publish_context(St->Boot, vm->Context, vm->Ttb[0], vm->Ttb[1]);
    if (result != 0)
    {
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PUBLISH_FAILED, result, Where, vm->Ttb[0]);
        return result;
    }
    St->TtbatPublished = TRUE;
    (VOID)agxw_g17_boot_read_context(St->Boot, vm->Context, readback);
    if (readback[0] != vm->Ttb[0] || readback[1] != vm->Ttb[1])
    {
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PUBLISH_FAILED, AGXW_G17_BOOT_ERR_ROOTS, Where,
                       readback[0]);
        return AGXW_G17_BOOT_ERR_ROOTS;
    }
    St->ActiveSlot = Slot;
    St->ActiveRoot = vm->Root;
    vm->LastTlbFlushSeq = St->PteChangeSeqGen;
    return 0;
}

/* Item 50, DeviceLock held: detach the shared job from a live VM (for example
 * at DestroyDevice or idle root move) and park its pointer on the single
 * retained slot AGXW_VM_CONTEXT_COUNT so AgxwG17RenderCpuAccessReadyLocked
 * continues checking agxw_g17_job_retirement_proven(SharedJob). */
static VOID AgxwG17rParkSharedJobLocked(AGXW_G17R_STATE *St, ULONG FromSlot)
{
    AGXW_G17R_VM *park;

    if (St == NULL || St->SharedJob == NULL)
        return;
    if (FromSlot != 0u && FromSlot < AGXW_VM_CONTEXT_COUNT && St->Vm[FromSlot].Job == St->SharedJob)
        St->Vm[FromSlot].Job = NULL;
    if (St->SharedJobOwner == FromSlot)
        St->SharedJobOwner = 0u;
    if (St->SharedJobOwner == 0u)
    {
        park = &St->Vm[AGXW_VM_CONTEXT_COUNT];
        park->Retained = TRUE;
        park->Context = St->SharedContext;
        park->Job = St->SharedJob;
        park->EmptyRoot = St->EmptyRoot;
        park->EmptyRootCpu = St->EmptyRootCpu;
    }
}

static int32_t AgxwG17rVmCreate(void *Context, uint32_t VmId,
                                const struct agxw_vm_description *Description)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    AGXW_G17R_STATE *st = AgxwG17rState(adapter);
    AGXW_G17R_VM *vm;
    uint32_t ctx;

    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT || Description == NULL)
        return -1;
    vm = &st->Vm[VmId];
    if (vm->Assigned)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_ARGUMENT,
                       STATUS_INVALID_DEVICE_STATE, AGXW_G17R_WHERE(VmId, vm->Context, 0), 0);
        return -2;
    }
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR, AGXW_G17R_WHERE(VmId, 0, 0), 0);
        return -3;
    }
    /* Item 50 (lifts Boot 2 R1 & R2): every client VM shares the single user
     * TTBAT context slot (slot 5) and one shared job handed off per submit via
     * native TLBI ASIDE1OS. No TTBAT slot exhaustion under process churn. */
    if (st->SharedContext == 0u)
        st->SharedContext = AGXW_VM_G17_FIRST_CONTEXT;
    ctx = st->SharedContext;
    if (st->EmptyRootCpu == NULL)
    {
        st->EmptyRootCpu = AgxwG17SessionAllocate(AGXW_G17R_PAGE, FALSE, &st->EmptyRoot);
        if (st->EmptyRootCpu == NULL)
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_ALLOCATION,
                           STATUS_INSUFFICIENT_RESOURCES, AGXW_G17R_WHERE(VmId, ctx, 0), 0);
            return -5;
        }
    }
    RtlZeroMemory(vm, sizeof(*vm));
    vm->EmptyRoot = st->EmptyRoot;
    vm->EmptyRootCpu = st->EmptyRootCpu;
    vm->Context = ctx;
    vm->Process = (HANDLE)(ULONG_PTR)Description->process_cookie;
    vm->Assigned = TRUE;
    st->ContextsBusy |= UINT64_C(1) << ctx;
    AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_DEVICE, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                   AGXW_G17R_WHERE(VmId, ctx, 0), Description->pasid);
    return 0;
}

/* Fix 3 + G3.2a: service the shared job until Slot has no work in flight or
 * queued, or the bound runs out. DeviceLock held on entry and exit, but
 * RELEASED around every event-driven wait so concurrent submits, DWM flips,
 * and paging are NEVER blocked behind a teardown stall or KeStall busy-spin. */
static BOOLEAN AgxwG17rWaitIdleLocked(AGXW_G17R_STATE *St, ULONG Slot, ULONG Ms)
{
    AGXW_G17R_VM *vm = &St->Vm[Slot];
    const ULONGLONG start = KeQueryInterruptTime();
    const ULONGLONG budget100ns = (ULONGLONG)Ms * 10000u;

    for (;;)
    {
        ULONGLONG elapsed;
        LARGE_INTEGER waitStep;

        if (!vm->Assigned ||
            (!vm->Inflight && vm->AliasInflightCount == 0u && vm->PendingCount == 0u))
            return TRUE;
        /* N6 F110: a reset since the last poll owns the slot. Consume it
         * here, as the poll would, rather than retire or publish anything
         * after dxgkrnl's ResetFromTimeout. */
        if (AgxwG17rTakeTimeoutLocked(St) || InterlockedCompareExchange(&St->Lost, 0, 0) != 0 ||
            (St->SharedJob == NULL && vm->Job == NULL && St->PendingCount == 0u) ||
            AgxwG17rServiceActiveLocked(St, FALSE) < 0)
            return FALSE;
        if (!vm->Assigned ||
            (!vm->Inflight && vm->AliasInflightCount == 0u && vm->PendingCount == 0u))
        {
            (VOID)AgxwCompletionWakeFromG17Irq(St->Adapter);
            return TRUE;
        }
        elapsed = KeQueryInterruptTime() - start;
        if (elapsed >= budget100ns || KeGetCurrentIrql() != PASSIVE_LEVEL)
            return FALSE;

        /* Arm WorkRetiredEvent, drop DeviceLock cleanly, kick completion/IRQ
         * service, and block on WorkRetiredEvent (bounded 1 ms step, clamped to
         * remaining budget) so retirement wakes immediately without spinning. */
        {
            ULONGLONG remain = budget100ns - elapsed;
            waitStep.QuadPart = -(LONGLONG)(remain < 10000u ? remain : 10000u);
        }
        KeClearEvent(&St->WorkRetiredEvent);
        ExReleasePushLockExclusive(&St->Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        (VOID)AgxwCompletionWakeFromG17Irq(St->Adapter);
        (VOID)KeWaitForSingleObject(&St->WorkRetiredEvent, Executive, KernelMode, FALSE, &waitStep);
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&St->Adapter->DeviceLock);
    }
}

static int32_t AgxwG17rVmDestroy(void *Context, uint32_t VmId,
                                 const struct agxw_vm_description *Description)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    AGXW_G17R_STATE *st = AgxwG17rState(adapter);
    AGXW_G17R_VM *vm;
    BOOLEAN idle;
    uint32_t ctx;
    ULONG where;
    int result = 0;

    AGXW_UNUSED(Description);
    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT)
        return -1;
    vm = &st->Vm[VmId];
    if (!vm->Assigned)
        return 0;
    /* Reject any new submits on this VM while WaitIdle drops DeviceLock. */
    vm->Destroying = TRUE;
    ctx = vm->Context;
    where = AGXW_G17R_WHERE(VmId, ctx, 0);
    /* Fix 3 + Item 50 H10: never return while the GPU may still use VidMm's root. */
    {
        const ULONGLONG waitStart = KeQueryInterruptTime();
        ULONGLONG waitedMs;
        LONG prior;

        idle = AgxwG17rWaitIdleLocked(st, VmId, AGXW_G17R_DESTROY_WAIT_MS);
        /* G15H: what is left is only queued behind another VM's work and never
         * reached the firmware: cancel it (fences retired in order) rather than
         * recover, which would abort the other VM's in-flight work. */
        if (!idle && AgxwG17rIsV27Recoverable(st->Boot) &&
            InterlockedCompareExchange(&st->Lost, 0, 0) == 0 &&
            AgxwG17rCancelDepartingLocked(st, VmId) != 0u && !vm->Inflight &&
            vm->AliasInflightCount == 0u && vm->PendingCount == 0u)
            idle = TRUE;
        waitedMs = (KeQueryInterruptTime() - waitStart) / 10000u;
        prior = InterlockedCompareExchange(&st->HdLockedWaitMaxMs, 0, 0);
        if (waitedMs > (ULONGLONG)(ULONG)prior)
            (VOID)InterlockedExchange(&st->HdLockedWaitMaxMs,
                                      waitedMs > (ULONGLONG)MAXLONG ? MAXLONG : (LONG)waitedMs);
    }
    AgxwG17rRecordBinding(st, AGXW_G17_DDI_DESTROY_DEVICE, vm, where);
    if (!idle)
    {
        struct agxw_vm_g17_fence *f =
            vm->Inflight ? agxw_vm_g17_fence_find(&st->Fences, vm->InflightFence, VmId) : NULL;

        (VOID)InterlockedIncrement(&st->HdNotIdle);
        (VOID)InterlockedExchange(&st->JournalDirty, 1);

        AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_DESTROY_BUSY,
                       STATUS_DEVICE_BUSY, where,
                       ((ULONGLONG)vm->PendingCount << 32) | vm->InflightFence);
        if (AgxwG17rIsV27Recoverable(st->Boot) &&
            AgxwG17rRecoverG15FaultLocked(st, VmId, vm, vm->InflightFence,
                                          AGXW_G17_JOB_ERR_TIMEOUT, TRUE))
        {
            /* G15C same-boot recovery drained hardware queues, retracted TTBAT to
             * EmptyRoot + TLBI ASIDE1OS, and parked SharedJob without powering off
             * the GPU. Free this departing VM cleanly while keeping desktop/GPU alive. */
            (VOID)InterlockedIncrement(&st->HdCtxRecoveries);
            if (st->ActiveSlot == VmId)
                (VOID)AgxwG17rRetractActiveLocked(st, AGXW_G17_DDI_DESTROY_DEVICE, where);
            if (st->SharedJobOwner == VmId)
                AgxwG17rParkSharedJobLocked(st, VmId);
            AgxwG17rFreeVmMapperLocked(st, vm);
            if (agxw_vm_g17_fence_live(&st->Fences, VmId) != 0u)
            {
                (VOID)agxw_vm_g17_fence_relocate(&st->Fences, VmId, AGXW_VM_CONTEXT_COUNT);
                AgxwG17rSyncOutstanding(st);
            }
            if (st->Boot != NULL && st->Boot->config.is_g15c && st->SharedJob != NULL && vm->Ttb[0] != 0u)
                agxw_g15_job_forget_vm(st->SharedJob, vm->Ttb[0]);
            RtlZeroMemory(vm, sizeof(*vm));
            return 0;
        }
        (VOID)InterlockedIncrement(&st->HdLosses);
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED; /* reported: the adapter is lost */
        if (st->Boot->running && !st->Boot->faulted)
            agxw_g17_boot_fault(st->Boot, AGXW_G17_JOB_ERR_TIMEOUT, 0x44535452u /* 'DSTR' */);
        AgxwG17rLose(st, st->SharedJob != NULL ? st->SharedJob : vm->Job, AGXW_G17_JOB_ERR_TIMEOUT);
        AgxwG17rDropOutstanding(st);
        if (st->ActiveSlot == VmId)
            (VOID)AgxwG17rRetractActiveLocked(st, AGXW_G17_DDI_DESTROY_DEVICE, where);
        if (st->SharedJobOwner == VmId)
            AgxwG17rParkSharedJobLocked(st, VmId);
        if (agxw_vm_g17_fence_live(&st->Fences, VmId) != 0u)
        {
            (VOID)agxw_vm_g17_fence_relocate(&st->Fences, VmId, AGXW_VM_CONTEXT_COUNT);
            AgxwG17rSyncOutstanding(st);
        }
        if (st->Boot != NULL && st->Boot->config.is_g15c && st->SharedJob != NULL && vm->Ttb[0] != 0u)
            agxw_g15_job_forget_vm(st->SharedJob, vm->Ttb[0]);
        RtlZeroMemory(vm, sizeof(*vm));
        return 0;
    }
    /* Item 50 H10: if this VM is currently published in hardware TTBAT,
     * retract to the shared empty root and issue TLBI ASIDE1OS(ctx) before
     * returning so VidMm may safely reclaim this VM's root page. */
    if (st->ActiveSlot == VmId)
    {
        result = AgxwG17rRetractActiveLocked(st, AGXW_G17_DDI_DESTROY_DEVICE, where);
        if (result == 0)
        {
            vm->Redirected = TRUE;
            AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_REDIRECTED,
                           STATUS_SUCCESS, where,
                           st->EmptyRoot | 1u | ((uint64_t)ctx << 48));
        }
        else
        {
            /* Cannot point TTBAT away from a root VidMm is about to free:
             * fail closed with confirmed GPU off (H8). */
            if (st->Boot->running && !st->Boot->faulted)
                agxw_g17_boot_fault(st->Boot, result, 0x44535452u /* 'DSTR' */);
            AgxwG17rLose(st, st->SharedJob != NULL ? st->SharedJob : vm->Job, result);
            AgxwG17rDropOutstanding(st);
        }
    }
    if (st->SharedJobOwner == VmId)
        AgxwG17rParkSharedJobLocked(st, VmId);
    if (result == 0)
        AgxwG17rFreeVmMapperLocked(st, vm);
    /* Preserve any RETIRED fences awaiting lock-free notify in the poll worker. */
    if (agxw_vm_g17_fence_live(&st->Fences, VmId) != 0u)
    {
        (VOID)agxw_vm_g17_fence_relocate(&st->Fences, VmId, AGXW_VM_CONTEXT_COUNT);
        AgxwG17rSyncOutstanding(st);
    }
    if (st->Boot != NULL && st->Boot->config.is_g15c && st->SharedJob != NULL && vm->Ttb[0] != 0u)
        agxw_g15_job_forget_vm(st->SharedJob, vm->Ttb[0]);
    AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_OK, STATUS_SUCCESS, where, 0);
    RtlZeroMemory(vm, sizeof(*vm));
    return 0;
}

/* ---- Context backend: no firmware queue until the first submit --------------------- */

static int32_t AgxwG17rQueueCreate(void *Context, uint32_t ContextId,
                                   const struct agxw_context_description *Description,
                                   uint64_t *Cookie)
{
    AGXW_G17R_STATE *st = AgxwG17rState((PAGXW_ADAPTER)Context);

    if (st == NULL || Description == NULL || Cookie == NULL || ContextId == 0u)
        return -1;
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_CONTEXT, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR,
                       AGXW_G17R_WHERE(Description->vm_id, 0, ContextId), 0);
        return -2;
    }
    *Cookie = ContextId;
    AgxwG17rRecord(st, AGXW_G17_DDI_CREATE_CONTEXT, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                   AGXW_G17R_WHERE(Description->vm_id,
                                   Description->vm_id < AGXW_VM_CONTEXT_COUNT
                                       ? st->Vm[Description->vm_id].Context
                                       : 0u,
                                   ContextId),
                   Description->priority);
    return 0;
}

/* The job session belongs to the VM, not to this context: nothing to undo. */
static int32_t AgxwG17rQueueDestroy(void *Context, uint32_t ContextId, uint64_t Cookie,
                                    const struct agxw_context_description *Description)
{
    AGXW_G17R_STATE *st = AgxwG17rState((PAGXW_ADAPTER)Context);

    AGXW_UNUSED(Cookie);
    if (st != NULL && Description != NULL)
        AgxwG17rRecord(st, AGXW_G17_DDI_DESTROY_CONTEXT, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                       AGXW_G17R_WHERE(Description->vm_id, 0, ContextId), 0);
    return 0;
}

/* ---- Start -------------------------------------------------------------------------- */

/* The memory model's rule (MEMORY-MODEL.md): the GPU walks no system
 * process's tables. It rests on the job open's reservation check
 * (RequireReservation: a job opens only for a process whose driver-range
 * reservation succeeded, and system processes never get one, Process.c), and
 * the operator's AgxwReserveVa=0 would turn that check off. Any G17 start
 * on the J813 (unified or render-only: both can open a job) refuses a present
 * 0, closed: journalled as START RESERVATION, status
 * AGXW_G17_RESERVE_VA_OFF_REFUSED, where 0, detail 0 (the value), the check
 * left on. Absent (or not a DWORD) or nonzero: the check on. The legacy
 * backend never reads it. PASSIVE, no lock held; St is published and its
 * journal is live. */
static NTSTATUS AgxwG17rStartReserveVa(AGXW_G17R_STATE *St, DEVICE_OBJECT *DriverKeyDevice)
{
    ULONG value = 1u;

    St->RequireReservation = TRUE;
    if (!AgxwReadDriverKeyDword(DriverKeyDevice, L"AgxwReserveVa", &value) || value != 0u)
        return STATUS_SUCCESS;
    if (AgxwUsesAgx3Backend(St->Adapter) &&
        agxw_profile_is_unified(AgxwHardwareProfile(St->Adapter)))
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_START, AGXW_G17_REASON_RESERVATION,
                       AGXW_G17_RESERVE_VA_OFF_REFUSED, 0, 0);
        return AGXW_G17_RESERVE_VA_OFF_REFUSED;
    }
    /* Operator opt-out only: then the paging guard and the per-submit object
     * check are the sole protection of the driver range. */
    St->RequireReservation = FALSE;
    return STATUS_SUCCESS;
}

static VOID AgxwG17rUmaPrewarmThreadStart(AGXW_G17R_STATE *St);

_Use_decl_annotations_
NTSTATUS AgxwG17RenderInitialize(PAGXW_ADAPTER Adapter)
{
    PVOID *slot = AgxwG17SessionRenderSlot(Adapter);
    struct agxw_g17_boot *boot = AgxwG17SessionBoot(Adapter);
    AGXW_G17R_STATE *st;
    uint32_t bits;
    NTSTATUS status;

    if (Adapter == NULL || slot == NULL || *slot != NULL || boot == NULL || !boot->running ||
        boot->faulted || AgxwG17SessionGfxData(Adapter) == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    bits = agxw_profile_root_index_bits(AgxwHardwareProfile(Adapter));
    if (bits == 0u || agxw_paging_set_root_index_bits(bits) != 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    st = (AGXW_G17R_STATE *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*st), AGXW_G17R_TAG);
    if (st == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    st->Magic = AGXW_G17R_MAGIC;
    st->Adapter = Adapter;
    st->Boot = boot;
    st->GfxData = AgxwG17SessionGfxData(Adapter);
    if (!AgxwG17SessionJobOps(Adapter, &st->JobOps))
    {
        ExFreePoolWithTag(st, AGXW_G17R_TAG); /* not yet reachable */
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* 0.19.20.0: the compute stream-word check reads client memory (N2). */
    st->JobOps.read_physical = AgxwG17rReadPhysical;
    st->LastTib = AGXW_G17R_TIB_NONE;
    st->IdleServiceMs = 16u;
    st->TaInlineMaxUs = 80u;
    st->TaThreadPollMaxUs = 300u;
    st->BoostEffort = AGXW_G17_EFFORT_MAX;
    st->IdleEffortHoldMs = 120u;
    st->ThermalEffortCap = (LONG)AGXW_G17_EFFORT_MAX;
    st->RequireReservation = TRUE;
    st->SharedContext = AGXW_VM_G17_FIRST_CONTEXT;
    st->Tables = (AGXW_G17R_TABLE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)AGXW_G17R_TABLES * sizeof(AGXW_G17R_TABLE),
        AGXW_G17R_TAG);
    st->UmaCpuBuckets = (AGXW_G17_UMA_SLAB **)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)AGXW_G17R_UMA_BUCKETS * sizeof(AGXW_G17_UMA_SLAB *),
        AGXW_G17R_UMA_TAG);
    st->UmaSharedBuckets = (AGXW_G17_UMA_SLAB **)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)AGXW_G17R_UMA_BUCKETS * sizeof(AGXW_G17_UMA_SLAB *),
        AGXW_G17R_UMA_TAG);
    InitializeListHead(&st->UmaPartialChunks);
    InitializeListHead(&st->UmaEmptyChunks);
    if (st->Tables == NULL || st->UmaCpuBuckets == NULL || st->UmaSharedBuckets == NULL)
    {
        if (st->Tables != NULL)
            ExFreePoolWithTag(st->Tables, AGXW_G17R_TAG);
        if (st->UmaCpuBuckets != NULL)
            ExFreePoolWithTag(st->UmaCpuBuckets, AGXW_G17R_UMA_TAG);
        if (st->UmaSharedBuckets != NULL)
            ExFreePoolWithTag(st->UmaSharedBuckets, AGXW_G17R_UMA_TAG);
        ExFreePoolWithTag(st, AGXW_G17R_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    {
        ULONG value = 0;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwIdleServiceMs",
                                   &value))
            st->IdleServiceMs = value > 1000u ? 1000u : value;
        st->HangHandoffMs = AGXW_G15_HANG_HANDOFF_MS;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwG15HangHandoffMs",
                                   &value))
            st->HangHandoffMs = value == 0u ? 0u
                                : (value < AGXW_G15_HANG_HANDOFF_MIN_MS
                                       ? AGXW_G15_HANG_HANDOFF_MIN_MS
                                       : value);
        st->HelperHoldMs = AGXW_G17R_HELPER_HOLD_MS;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwG17HelperPageHoldMs",
                                   &value))
            st->HelperHoldMs = value > AGXW_G17R_HELPER_HOLD_MAX_MS
                                   ? AGXW_G17R_HELPER_HOLD_MAX_MS : value;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwTaInlineUs",
                                   &value))
            st->TaInlineMaxUs = value > 1000u ? 1000u : value;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwTaPollMaxUs",
                                   &value))
            st->TaThreadPollMaxUs = value > 10000u ? 10000u : value;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwBoostEffortOverride", &value))
            st->BoostEffort = value > AGXW_G17_EFFORT_MAX ? AGXW_G17_EFFORT_MAX : value;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwIdleEffortMs", &value))
            st->IdleEffortHoldMs = value > 1000u ? 1000u : value;
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwLegacyGlobalLose", &value))
            st->LegacyGlobalLose = value != 0u;
        if (agxw_g17_profile_is_m5_graph(boot->profile))
        {
            st->JobOps.m5_ta_mode = 0u;
            st->JobOps.max_inflight = 4u;
            st->M5NoDeferDoorbell = TRUE;
            st->M5TlbiAll = FALSE;
            st->M5AllowCachedAperture = TRUE;
            if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwM5TaMode", &value))
                st->JobOps.m5_ta_mode = value <= 2u ? value : 1u;
            if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwM5MaxInflight", &value) &&
                value != 0u)
                st->JobOps.max_inflight =
                    value > AGXW_G17_JOB_MAX_INFLIGHT ? AGXW_G17_JOB_MAX_INFLIGHT : value;
            if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwM5DeferDoorbell", &value))
                st->M5NoDeferDoorbell = (value == 0u);
            if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwM5TlbiAll", &value))
                st->M5TlbiAll = (value != 0u);
            if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwM5AllowCachedAperture",
                                       &value))
                st->M5AllowCachedAperture = (value != 0u);
        }
        /* AgxwReserveVa is read once the journal can record a refusal
         * (AgxwG17rStartReserveVa, below). */
        /* 0.19.18.0 L2: refused command bytes are persisted only on opt-in. */
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                                   AGXW_G17_REFUSAL_PAYLOAD_VALUE_NAME, &value))
            st->PersistRefusedPayload = value != 0u;
#ifdef AGXW_G17_BRINGUP_UNSAFE_HANDOFF
        /* A12, bring-up builds only: 0.19.12.0's hand-off (no scrub). Any
         * other build never reads it, and the job core ignores the flag. */
        if (AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwHandoffUnsafeNoScrub",
                                   &value) &&
            value != 0u)
            st->JobOps.flags |= AGXW_G17_JOB_UNSAFE_NO_SCRUB;
#endif
    }
    KeInitializeSpinLock(&st->JournalLock);
    KeInitializeEvent(&st->WorkRetiredEvent, NotificationEvent, TRUE);
    KeInitializeEvent(&st->IrqProgressEvent, NotificationEvent, FALSE);
    agxw_g17_ddi_journal_init(&st->Journal);
    st->Journal.root_bits = bits;
    /* P5: AgxwRefusalCount = 0 at the start's flush; a record beside a
     * zero count is an earlier boot's. */
    agxw_g17_refusal_ledger_init(&st->Refusals);
    st->RefusalCountPending = 1;
    ExInitializeWorkItem(&st->JournalWork, AgxwG17rJournalWorker, st);
    if (AgxwDriverObject != NULL)
    {
        st->SmcPollWorkItem = IoAllocateWorkItem((PDEVICE_OBJECT)AgxwDriverObject);
        st->PmpWorkItem = IoAllocateWorkItem((PDEVICE_OBJECT)AgxwDriverObject);
    }
    else if (Adapter->PhysicalDeviceObject != NULL)
    {
        st->SmcPollWorkItem = IoAllocateWorkItem(Adapter->PhysicalDeviceObject);
        st->PmpWorkItem = IoAllocateWorkItem(Adapter->PhysicalDeviceObject);
    }
    KeInitializeSpinLock(&st->ThermalCoolLock);
    KeInitializeEvent(&st->ThermalCoolEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&st->UmaPrewarmEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&st->UmaPrewarmExitedEvent, NotificationEvent, FALSE);
    ExInitializePushLock(&st->ReadPhysCacheLock);
    AppleDeviceHandleInit(&st->Pmp);
    AppleSmcClientInit(&st->SmcClient);
    st->ThermalCoolTimer = ExAllocateTimer(
        AgxwG17rThermalCoolTimerCb, st, EX_TIMER_HIGH_RESOLUTION);
    KeMemoryBarrier();
    *slot = st; /* retained until reboot, like the session */

    status = AgxwG17rStartReserveVa(st, Adapter->PhysicalDeviceObject);
    if (!NT_SUCCESS(status))
        return status;
    status = AgxwG17InitializeAllocationState(Adapter);
    if (!NT_SUCCESS(status))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_START, AGXW_G17_REASON_ALLOCATION, status, 0, bits);
        return status;
    }
    /* No G14 stage ran in this mode: these backends replace nothing live. */
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    RtlZeroMemory(&Adapter->VmBackend, sizeof(Adapter->VmBackend));
    Adapter->VmBackend.context = Adapter;
    Adapter->VmBackend.create_context = AgxwG17rVmCreate;
    Adapter->VmBackend.destroy_context = AgxwG17rVmDestroy;
    RtlZeroMemory(&Adapter->ContextBackend, sizeof(Adapter->ContextBackend));
    RtlZeroMemory(&Adapter->ContextInfoTemplate, sizeof(Adapter->ContextInfoTemplate));
    Adapter->ContextBackend.context = Adapter;
    Adapter->ContextBackend.create_queue = AgxwG17rQueueCreate;
    Adapter->ContextBackend.destroy_queue = AgxwG17rQueueDestroy;
    /* The G14 template's limits, so the shared argument checks are unchanged. */
    Adapter->ContextInfoTemplate.DmaBufferSize =
        AGXW_MAX_CMDBUF_BYTES + (UINT)sizeof(struct agxw_dma_header);
    Adapter->ContextInfoTemplate.DmaBufferSegmentSet = AGXW_APERTURE_SEGMENT_SET;
    Adapter->ContextInfoTemplate.DmaBufferPrivateDataSize =
        (UINT)sizeof(struct agxw_submit_private_v4) +
        2u * AGXW_MAX_READ_RANGES_PER_SUBMIT * (UINT)sizeof(struct agxw_submit_read_range) +
        AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT *
            (UINT)sizeof(struct agxw_submit_fence_dependency) +
        AGXW_MAX_SYNCS_PER_SUBMIT * (UINT)sizeof(struct agxw_sync);
    Adapter->ContextInfoTemplate.Caps.NoPatchingRequired = 1u;
    Adapter->ContextInfoTemplate.PagingCompanionNodeId = AGXW_NODE_3D;
    Adapter->ContextBackendInstalled = TRUE;
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    /* Proof that persistence works at all (D1): written synchronously.
     * 0.19.18.0: bit 63 = AgxwPersistRefusedPayload was set (L2). */
    AgxwG17rRecord(st, AGXW_G17_DDI_START, AGXW_G17_REASON_OK, STATUS_SUCCESS, 0,
                   bits | ((ULONGLONG)st->IdleServiceMs << 16) |
                       ((ULONGLONG)st->JobOps.split_delay_us << 32) |
                       (st->PersistRefusedPayload ? AGXW_G17_DDI_START_REFUSED_PAYLOAD : 0u));
    (VOID)InterlockedExchange(&st->JournalUrgent, 1);
    AgxwG17RenderFlushJournal(Adapter);
    AgxwG17rQueuePmpWorker(st);
    AgxwG17rQueueSmcThermal(st);
    AgxwG17rUmaPrewarmThreadStart(st);
    return STATUS_SUCCESS;
}

/* ---- Publish (SetRootPageTable, DeviceLock held) ------------------------------------ */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderSetRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Root)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    AGXW_G17R_VM *vm;
    uint64_t ttb0, ttb1, readback[2] = {0, 0};
    ULONG where;
    int result;

    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_DEVICE_STATE;
    vm = &st->Vm[VmId];
    where = AGXW_G17R_WHERE(VmId, vm->Context, 0);
    /* Bug 4: this VM's own record, so the caller charges its process. */
    if (!vm->Assigned || vm->Context == 0u || vm->EmptyRootCpu == NULL)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_NOT_READY,
                       AGXW_G17_SET_ROOT_NOT_READY, where, Root);
        return AGXW_G17_SET_ROOT_NOT_READY;
    }
    if (Root == 0u || (Root & (AGXW_G17R_PAGE - 1u)) != 0u || (Root >> 48) != 0u)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_ARGUMENT,
                       STATUS_INVALID_PARAMETER, where, Root);
        return STATUS_INVALID_PARAMETER;
    }
    ttb0 = Root | 1u | ((uint64_t)vm->Context << 48);
    {
        const uint64_t upperRoot =
            (st->Boot != NULL && st->Boot->config.is_g14_v27_2 != 0u &&
             st->Boot->trace.upper_root != 0u)
                ? st->Boot->trace.upper_root
                : vm->EmptyRoot;
        ttb1 = upperRoot | 1u | ((uint64_t)vm->Context << 48);
    }
    if (vm->Published && vm->Ttb[0] == ttb0 && vm->Ttb[1] == ttb1)
        return STATUS_SUCCESS;
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR, where, ttb0);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (st->SharedContext != 0u)
    {
        /* Item 50 (H9): record vm->Root and vm->Ttb[0..1] on any VM; publish
         * into hardware TTBAT[SharedContext] ONLY if this VM is currently
         * active in the slot. Non-current VMs are published on their next
         * submit hand-off without disturbing the active VM. After a power
         * loss none is: the restart writes a new table. */
        if (st->ActiveSlot == VmId && AgxwG17rPowerLostLocked(st))
        {
            st->ActiveSlot = 0u;
            st->ActiveRoot = 0u;
        }
        if (st->ActiveSlot == VmId)
        {
            if (vm->Inflight)
            {
                result = agxw_g17_boot_replace_context(st->Boot, vm->Context, ttb0, ttb1);
                if (result != 0)
                {
                    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PUBLISH_FAILED,
                                   result, where, ttb0);
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
                if (vm->Job != NULL && !vm->Stale)
                {
                    vm->Stale = TRUE;
                    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_ROOT_STALE,
                                   STATUS_SUCCESS, where, vm->Ttb[0]);
                }
                st->ActiveRoot = Root;
                vm->LastTlbFlushSeq = st->PteChangeSeqGen;
            }
            else if (vm->Mapper != NULL)
            {
                /* Idle active VM whose root moved: retract hardware TTBAT to
                 * the empty root and reset the VM's mapper so its next submit
                 * hand-off cleanly configures over the new root and aliases pools. */
                uint64_t empty = vm->EmptyRoot | 1u | ((uint64_t)vm->Context << 48);
                result = agxw_g17_boot_replace_context(st->Boot, vm->Context, empty, empty);
                if (result != 0)
                {
                    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PUBLISH_FAILED,
                                   result, where, empty);
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
                st->ActiveSlot = 0u;
                st->ActiveRoot = 0u;
                vm->LastTlbFlushSeq = st->PteChangeSeqGen;
                AgxwG17rFreeVmMapperLocked(st, vm);
                vm->PoolsAliased = FALSE;
                vm->ObjectCount = 0u;
                if (st->SharedJobOwner == VmId)
                {
                    vm->Job = NULL;
                    st->SharedJobOwner = 0u;
                }
            }
            else
            {
                result = agxw_g17_boot_replace_context(st->Boot, vm->Context, ttb0, ttb1);
                if (result != 0)
                {
                    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PUBLISH_FAILED,
                                   result, where, ttb0);
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
                st->ActiveRoot = Root;
                vm->LastTlbFlushSeq = st->PteChangeSeqGen;
            }
        }
        else if (vm->Published && !vm->Inflight && vm->AliasInflightCount == 0u &&
                 vm->Mapper != NULL)
        {
            /* Idle non-current VM whose VidMm root moved: drop cached mapper
             * so next submit hand-off configures over the new root. */
            AgxwG17rFreeVmMapperLocked(st, vm);
            vm->PoolsAliased = FALSE;
            vm->ObjectCount = 0u;
            if (st->SharedJobOwner == VmId)
            {
                vm->Job = NULL;
                st->SharedJobOwner = 0u;
            }
        }
        vm->Published = TRUE;
        vm->Root = Root;
        vm->Ttb[0] = ttb0;
        vm->Ttb[1] = ttb1;
        vm->ObjectsVerified = FALSE;
        vm->VerifiedObjectCount = 0u;
        AgxwG17rClearDriverPdeSnapLocked(vm);
        vm->DirectRangeUatGen++;
        if (st->ActiveSlot == VmId)
        {
            (VOID)agxw_g17_boot_read_context(st->Boot, vm->Context, readback);
            AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT,
                           readback[0] == ttb0 && readback[1] == ttb1
                               ? AGXW_G17_REASON_OK
                               : AGXW_G17_REASON_PUBLISH_FAILED,
                           STATUS_SUCCESS, where, ttb0);
        }
        else
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_OK, STATUS_SUCCESS, where,
                           ttb0);
        }
        return STATUS_SUCCESS;
    }
    /* Legacy per-VM TTBAT path (used only when SharedContext == 0 in unit stand-ins). */
    result = (vm->Published || vm->HandOff)
                 ? agxw_g17_boot_replace_context(st->Boot, vm->Context, ttb0, ttb1)
                 : agxw_g17_boot_publish_context(st->Boot, vm->Context, ttb0, ttb1);
    if (result != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PUBLISH_FAILED, result,
                       where, ttb0);
        return result == AGXW_G17_BOOT_ERR_BUSY && !vm->Published && !vm->HandOff
                   ? AGXW_G17_SET_ROOT_SLOT_TAKEN
                   : STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (vm->Published && vm->Job != NULL && !vm->Stale && !vm->HandOff)
    {
        vm->Stale = TRUE;
        AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_ROOT_STALE, STATUS_SUCCESS,
                       where, vm->Ttb[0]);
    }
    vm->Published = TRUE;
    vm->Root = Root;
    vm->Ttb[0] = ttb0;
    vm->Ttb[1] = ttb1;
    vm->LastTlbFlushSeq = st->PteChangeSeqGen;
    vm->ObjectsVerified = FALSE;
    vm->VerifiedObjectCount = 0u;
    AgxwG17rClearDriverPdeSnapLocked(vm);
    vm->DirectRangeUatGen++;
    (VOID)agxw_g17_boot_read_context(st->Boot, vm->Context, readback);
    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT,
                   readback[0] == ttb0 && readback[1] == ttb1 ? AGXW_G17_REASON_OK
                                                               : AGXW_G17_REASON_PUBLISH_FAILED,
                   STATUS_SUCCESS, where, ttb0);
    return STATUS_SUCCESS;
}

/* REFUSALS-FATAL bug 4, DeviceLock held: a SetRootPageTable outcome charged
 * to one process (layout and the persisted names in AppleAgxWddm.h). The
 * bind is a success and only counted; a mark is counted and journalled at
 * counts 1, 2, 4, ... of its own count (urgent: written and flushed). */
_Use_decl_annotations_
VOID AgxwG17RenderNoteSetRootLocked(PAGXW_ADAPTER Adapter, ULONG Detail, LONG Status, LONG Count,
                                    ULONG64 Value)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    volatile LONG *counter;
    LONG count;

    if (st == NULL)
        return;
    if (Detail == AGXW_SET_ROOT_ENTRY_COUNT_HONOURED)
    {
        /* A shrink honoured: counted with the entries it found valid; a
         * nonzero one is a finding, written and flushed at the next flush. */
        (VOID)InterlockedIncrement(&st->SetRootEntryCountHonoured);
        if (Count > 0)
        {
            (VOID)InterlockedExchangeAdd(&st->SetRootEntriesValidWhenForced, Count);
            (VOID)InterlockedExchange(&st->JournalUrgent, 1);
        }
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
        return;
    }
    if (Detail == AGXW_SET_ROOT_DESIRED_EMPTY_BOUND)
        counter = &st->SetRootDesiredEmptyBinds;
    else if (Detail == AGXW_SET_ROOT_MARK_ENTRY_COUNT)
        counter = &st->SetRootEntryCountMarks;
    else if (Detail == AGXW_SET_ROOT_MARK_NOT_READY)
        counter = &st->SetRootNotReadyMarks;
    else if (Detail == AGXW_SET_ROOT_MARK_PUBLISH_FAILED)
        counter = &st->SetRootPublishFailedMarks;
    else
        return;
    count = InterlockedIncrement(counter);
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
    if (Detail == AGXW_SET_ROOT_DESIRED_EMPTY_BOUND || count <= 0 || (count & (count - 1)) != 0)
        return;
    AgxwG17rRecord(st, AGXW_G17_DDI_SET_ROOT, AGXW_G17_REASON_PAGING_DROPPED, Status,
                   agxw_g17_ddi_drop_where(AGXW_RULE_B_OPERATION_SET_ROOT, 2u, 0u, Detail,
                                           Count > 0 ? (uint32_t)Count : 0u),
                   agxw_g17_ddi_drop_detail(Value, (uint32_t)count, 0u, 0, 0, 0));
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderVmRootLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t *Root)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (Root != NULL)
        *Root = 0;
    if (st == NULL || Root == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT ||
        !st->Vm[VmId].Published)
        return FALSE;
    *Root = st->Vm[VmId].Root;
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderVmWalkLocked(PAGXW_ADAPTER Adapter, uint32_t VmId, uint32_t *Context,
                                  uint64_t *TtbatPhysical)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || Context == NULL || TtbatPhysical == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT || !st->Vm[VmId].Published ||
        st->Boot->config.regions[AGXW_G17_REGION_TTBS].cpu == NULL)
        return FALSE;
    *Context = st->Vm[VmId].Context;
    *TtbatPhysical = st->Boot->config.regions[AGXW_G17_REGION_TTBS].physical;
    return TRUE;
}

_Use_decl_annotations_
int AgxwG17RenderTtbsRead64(PAGXW_ADAPTER Adapter, uint64_t Physical, uint64_t *Value)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    const struct agxw_g17_memory_region *r;

    if (st == NULL || Value == NULL)
        return -1;
    r = &st->Boot->config.regions[AGXW_G17_REGION_TTBS];
    if (r->cpu == NULL || r->size < 8u || Physical < r->physical ||
        Physical - r->physical > r->size - 8u || (Physical & 7u) != 0u)
        return -1;
    KeMemoryBarrier();
    *Value = *(volatile const uint64_t *)(r->cpu + (SIZE_T)(Physical - r->physical));
    return 0;
}

_Use_decl_annotations_
int AgxwG17RenderVmTtbsRead64(PAGXW_ADAPTER Adapter, uint32_t VmId, uint64_t Physical,
                              uint64_t *Value)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    const struct agxw_g17_memory_region *r;

    if (st == NULL || Value == NULL)
        return -1;
    r = &st->Boot->config.regions[AGXW_G17_REGION_TTBS];
    if (r->cpu != NULL && VmId != 0u && VmId < AGXW_VM_CONTEXT_COUNT &&
        st->Vm[VmId].Assigned && st->Vm[VmId].Published && st->Vm[VmId].Context != 0u)
    {
        uint64_t slotPhys = r->physical + (uint64_t)st->Vm[VmId].Context * 16u;
        if (Physical == slotPhys)
        {
            *Value = st->Vm[VmId].Ttb[0];
            return 0;
        }
        if (Physical == slotPhys + 8u)
        {
            *Value = st->Vm[VmId].Ttb[1];
            return 0;
        }
    }
    return AgxwG17RenderTtbsRead64(Adapter, Physical, Value);
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderProcessPublishedLocked(PAGXW_ADAPTER Adapter, HANDLE Process,
                                            uint32_t *Context)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (Context != NULL)
        *Context = 0u;
    if (st == NULL || Process == NULL || st->ActiveSlot == 0u ||
        st->ActiveSlot >= AGXW_VM_CONTEXT_COUNT)
        return FALSE;
    if (!st->Vm[st->ActiveSlot].Assigned || st->Vm[st->ActiveSlot].Process != Process)
        return FALSE;
    if (Context != NULL)
        *Context = st->Vm[st->ActiveSlot].Context;
    return TRUE;
}

static ULONG AgxwG17rUmaCpuBucket(PVOID CpuAddress)
{
    ULONG_PTR page = ((ULONG_PTR)CpuAddress) >> 12;
    return (ULONG)((page ^ (page >> 12) ^ (page >> 24)) & (AGXW_G17R_UMA_BUCKETS - 1u));
}

static ULONG AgxwG17rUmaSharedBucket(uint64_t Pa0)
{
    uint64_t page = Pa0 >> 12;
    return (ULONG)((page ^ (page >> 12) ^ (page >> 24)) & (AGXW_G17R_UMA_BUCKETS - 1u));
}

#define AGXW_G17R_UMA_POOL_MAX 24576u         /* 384 MiB hot streaming cushion */
#define AGXW_G17R_UMA_POOL_IDLE_MAX 2048u     /* 32 MiB active-game idle floor */
#define AGXW_G17R_UMA_PREWARM_LOW 8192u       /* 128 MiB: wake bg prewarm below this */
#define AGXW_G17R_UMA_PREWARM_TARGET 12288u   /* 192 MiB: bg prewarm fast refill target */
#define AGXW_G17R_UMA_PREWARM_LOAD_TARGET 8192u  /* 128 MiB cushion while loading world (<1.5 GiB live) */
#define AGXW_G17R_UMA_PREWARM_TIGHT_TARGET 6144u /* 96 MiB steady-state cushion (absorbs driving bursts) */
#define AGXW_G17R_UMA_PREWARM_URGENT 4096u    /* 64 MiB: no inter-batch sleep below this */
#define AGXW_G17R_UMA_PREWARM_ACTIVATE_LIVE 256L
#define AGXW_G17R_UMA_BG_BATCH_CAP 512u       /* 8 MiB fast incremental commit chunks */
#define AGXW_G17R_UMA_BG_TIGHT_BATCH_CAP 512u /* 8 MiB slow-fallback commit batch (2x 4 MiB / 4x 2 MiB MDLs) */
#define AGXW_G17R_UMA_BG_TIGHT_BACKOFF_100NS 1000000ULL /* 100 ms FAST_ONLY retry cooldown above cushion */
#define AGXW_G17R_UMA_FAST_MISS_COOLDOWN_100NS 5000000ULL /* 500 ms skip redundant FAST_ONLY probes when Standby-only */
#define AGXW_G17R_UMA_SLOW_TIER_COOLDOWN_100NS 300000000ULL /* 30 s gradual slow-tier step-up window */
#define AGXW_G17R_UMA_SLOW_TIER_DEMOTE_US 2000LL /* demote contiguous fallback tier if call > 2 ms */
#define AGXW_G17R_UMA_IDLE_TRIM_SECS 60u      /* avoid trimming during short pauses */
#define AGXW_G17R_UMA_RETIRE_BATCH 16L

static __forceinline ULONG AgxwG17rUmaTightTargetSlabs(LONG LiveSlabs)
{
    return (LiveSlabs < 98304L) ? AGXW_G17R_UMA_PREWARM_LOAD_TARGET
                                : AGXW_G17R_UMA_PREWARM_TIGHT_TARGET;
}

static __forceinline LONG AgxwG17rUmaInUseSlabs(AGXW_G17R_STATE *St)
{
    LONG liveNow = InterlockedCompareExchange(&St->UmaSlabsLive, 0, 0);
    LONG availNow = InterlockedCompareExchange(&St->UmaAvailSlabs, 0, 0);
    LONG retNow = InterlockedCompareExchange(&St->UmaRetirePending, 0, 0);
    LONG freeNow = (availNow > 0 ? availNow : 0) + (retNow > 0 ? retNow : 0);
    return (liveNow > freeNow) ? (liveNow - freeNow) : 0L;
}

static VOID AgxwG17rUmaFreeRaw(PMDL BackingMdl, PVOID RawBase, SIZE_T RawBytes, BOOLEAN AllocatedEx)
{
    if (BackingMdl != NULL)
    {
        if (RawBase != NULL)
            MmUnmapLockedPages(RawBase, BackingMdl);
        MmFreePagesFromMdl(BackingMdl);
        ExFreePool(BackingMdl);
        return;
    }
    if (RawBase == NULL)
        return;
    if (AllocatedEx)
        MmFreeContiguousMemory(RawBase);
    else
        MmFreeContiguousMemorySpecifyCache(RawBase, RawBytes, MmCached);
}

static AGXW_G17_UMA_CHUNK *AgxwG17rUmaAllocateChunkUnlocked(
    AGXW_G17R_STATE *St, ULONG DesiredSlabs, BOOLEAN AllowBlockingLarge,
    BOOLEAN AllowSlowFallback, BOOLEAN *UsedSlowOut, NTSTATUS *StatusOut)
{
    /* Carve 16 KiB UAT shadow slabs with zero +12 KiB alignment slack so
     * Windows' physical buddy allocator is never shredded by odd-page blocks.
     *
     * Runs OUTSIDE Adapter->DeviceLock whenever invoked from
     * AgxwG17RenderPrewarmUmaChunksUnlocked / AgxwG17rUmaPrewarmThreadProc
     * (AllowBlockingLarge == TRUE), so Standby-cache repurposing never blocks
     * GPU submits, completion service, or DWM/MPO flips.
     *
     * Phase 1 probes FAST_ONLY (< 5 us when free/zero contiguous pages exist),
     * gated by a 500 ms cooldown after misses on the slow path.
     * Phase 2 uses MmAllocatePagesForMdlEx(SkipBytes = 16 KiB,
     * MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS) to gather up to 256 (128 steady-
     * state) independent 16 KiB-aligned 4-page physical chunks in a single call
     * + single VA mapping, avoiding multi-millisecond PFN scans for giant
     * unbroken 128-512 KiB runs under fragmented Standby memory.
     * Phase 3 falls back to MmAllocateContiguousMemorySpecifyCacheNode with
     * full-ladder latency demotion down to 16 KiB if Phase 2 ever returns NULL. */
    typedef struct _AGXW_UMA_TIER {
        ULONG Slabs;
        BOOLEAN AlignToSize;
    } AGXW_UMA_TIER;
    static const AGXW_UMA_TIER kFastNormal[] = {
        { 128u, FALSE }, { 64u, FALSE }, { 32u, FALSE }, { 16u, FALSE },
        { 8u, FALSE }, { 4u, FALSE }, { 2u, TRUE }, { 1u, TRUE }
    };
    static const AGXW_UMA_TIER kFastTight[] = {
        { 32u, FALSE }, { 16u, FALSE }, { 8u, FALSE },
        { 4u, FALSE }, { 2u, TRUE }, { 1u, TRUE }
    };
    static const AGXW_UMA_TIER kSlowAdaptive[] = {
        { 32u, FALSE }, { 16u, FALSE }, { 8u, FALSE },
        { 4u, FALSE }, { 2u, TRUE }, { 1u, TRUE }
    };
    static const AGXW_UMA_TIER kSlowInLock[] = {
        { 4u, FALSE }, { 2u, TRUE }, { 1u, TRUE }
    };
    const LONG liveNow = InterlockedCompareExchange(&St->UmaSlabsLive, 0, 0);
    const BOOLEAN tight = (liveNow >= 65536L) ||
                          (DesiredSlabs != 0u &&
                           DesiredSlabs <= AGXW_G17R_UMA_BG_TIGHT_BATCH_CAP);
    const AGXW_UMA_TIER *fastLadder = tight ? kFastTight : kFastNormal;
    const ULONG fastCount =
        tight ? RTL_NUMBER_OF(kFastTight) : RTL_NUMBER_OF(kFastNormal);
    const AGXW_UMA_TIER *slowLadder =
        !AllowBlockingLarge ? kSlowInLock : kSlowAdaptive;
    const ULONG slowCount =
        !AllowBlockingLarge ? RTL_NUMBER_OF(kSlowInLock) : RTL_NUMBER_OF(kSlowAdaptive);
    const ULONG maxTierSlabs =
        (liveNow >= 32768L || DesiredSlabs == 0u || DesiredSlabs > 48u) ? 128u
        : (DesiredSlabs > 16u) ? 32u
        : (DesiredSlabs > 8u) ? 16u
        : 8u;
    PHYSICAL_ADDRESS low, high;
    LARGE_INTEGER allocFreq = {0};
    LARGE_INTEGER allocT0;
    uint64_t paLimit = AgxwG17rProfilePaLimit(St);
    PMDL backingMdl = NULL;
    PVOID raw = NULL;
    SIZE_T rawBytes = 0u;
    SIZE_T usableBytes = 0u;
    ULONG slabCount = 0u;
    uint64_t rawPa = 0u;
    uint64_t alignedPa = 0u;
    SIZE_T paOffset = 0u;
    PUCHAR alignedCpu = NULL;
    AGXW_G17_UMA_CHUNK *chunk = NULL;
    SIZE_T chunkMetaBytes;
    BOOLEAN allocatedEx = FALSE;
    BOOLEAN usedFast = FALSE;

    if (UsedSlowOut != NULL)
        *UsedSlowOut = FALSE;
    if (StatusOut != NULL)
        *StatusOut = STATUS_INSUFFICIENT_RESOURCES;
    if (paLimit <= (uint64_t)AGXW_G17R_PAGE)
    {
        if (StatusOut != NULL)
            *StatusOut = STATUS_DRIVER_INTERNAL_ERROR;
        return NULL;
    }

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(paLimit - 1u);
    allocT0 = KeQueryPerformanceCounter(&allocFreq);

    {
        BOOLEAN tryFast = TRUE;
        if (AllowSlowFallback)
        {
            LONG64 fastCool = InterlockedCompareExchange64(&St->UmaFastMissCooldownUntil, 0, 0);
            if (fastCool > 0 && KeQueryInterruptTime() < (ULONGLONG)fastCool)
                tryFast = FALSE;
        }
        if (tryFast)
        {
            for (ULONG attempt = 0u; attempt < fastCount; attempt++)
            {
                ULONG candidateSlabs = fastLadder[attempt].Slabs;
                SIZE_T candidateRaw = (SIZE_T)candidateSlabs * (SIZE_T)AGXW_G17R_PAGE;
                SIZE_T allocBytes = candidateRaw;
                PHYSICAL_ADDRESS candBoundary;
                PVOID candRaw = NULL;
                NTSTATUS exStatus;

                if (candidateSlabs > maxTierSlabs || (uint64_t)candidateRaw > paLimit)
                    continue;
                candBoundary.QuadPart =
                    fastLadder[attempt].AlignToSize ? (LONGLONG)candidateRaw : 0;
                exStatus = MmAllocateContiguousMemoryEx(
                    &allocBytes, low, high, candBoundary, MM_ANY_NODE_OK,
                    PAGE_READWRITE, NULL, AGXW_G17R_UMA_CHUNK_TAG,
                    MM_ALLOCATE_CONTIGUOUS_MEMORY_FAST_ONLY, &candRaw);
                if (NT_SUCCESS(exStatus) && candRaw != NULL)
                {
                    if (allocBytes >= candidateRaw)
                    {
                        raw = candRaw;
                        rawBytes = allocBytes;
                        allocatedEx = TRUE;
                        usedFast = TRUE;
                        (VOID)InterlockedExchange64(&St->UmaFastMissCooldownUntil, 0LL);
                        break;
                    }
                    MmFreeContiguousMemory(candRaw);
                }
            }
            if (raw == NULL && AllowSlowFallback)
            {
                (VOID)InterlockedExchange64(
                    &St->UmaFastMissCooldownUntil,
                    (LONG64)(KeQueryInterruptTime() + AGXW_G17R_UMA_FAST_MISS_COOLDOWN_100NS));
            }
        }
    }
    if (raw == NULL && AllowSlowFallback &&
        PAGE_SIZE <= AGXW_G17R_PAGE &&
        (AGXW_G17R_PAGE % PAGE_SIZE) == 0u)
    {
        const ULONG pagesPerSlab = (ULONG)(AGXW_G17R_PAGE / PAGE_SIZE);
        const ULONG maxMdlSlabs =
            !AllowBlockingLarge ? 16u : (liveNow < 98304L ? 256u : 128u);
        ULONG mdlSlabs =
            (DesiredSlabs == 0u) ? maxMdlSlabs
            : (DesiredSlabs > maxMdlSlabs) ? maxMdlSlabs
            : (DesiredSlabs < 16u) ? 16u
            : DesiredSlabs;
        while (mdlSlabs > 1u &&
               (uint64_t)mdlSlabs * (uint64_t)AGXW_G17R_PAGE > paLimit)
            mdlSlabs >>= 1u;
        if ((uint64_t)mdlSlabs * (uint64_t)AGXW_G17R_PAGE <= paLimit)
        {
            SIZE_T mdlBytes = (SIZE_T)mdlSlabs * (SIZE_T)AGXW_G17R_PAGE;
            PHYSICAL_ADDRESS skipBytes;
            ULONG mdlFlags = MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS |
                             MM_DONT_ZERO_ALLOCATION;
            PMDL mdl = NULL;

            if (!AllowBlockingLarge)
                mdlFlags |= MM_ALLOCATE_NO_WAIT;
            skipBytes.QuadPart = (LONGLONG)AGXW_G17R_PAGE;
            mdl = MmAllocatePagesForMdlEx(
                low, high, skipBytes, mdlBytes, MmCached, mdlFlags);
            if (mdl != NULL)
            {
                ULONG gotBytes = MmGetMdlByteCount(mdl);
                ULONG gotSlabs = gotBytes / (ULONG)AGXW_G17R_PAGE;
                BOOLEAN mdlValid =
                    (MmGetMdlByteOffset(mdl) == 0u &&
                     gotSlabs > 0u &&
                     gotBytes == gotSlabs * (ULONG)AGXW_G17R_PAGE);
                if (mdlValid)
                {
                    PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
                    for (ULONG s = 0u; s < gotSlabs; s++)
                    {
                        uint64_t p0 = (uint64_t)pfns[s * pagesPerSlab];
                        uint64_t pa0 = p0 << PAGE_SHIFT;
                        if (p0 == 0u ||
                            (p0 & (uint64_t)(pagesPerSlab - 1u)) != 0u ||
                            pa0 > paLimit - (uint64_t)AGXW_G17R_PAGE)
                        {
                            mdlValid = FALSE;
                            break;
                        }
                        for (ULONG sub = 1u; sub < pagesPerSlab; sub++)
                        {
                            if ((uint64_t)pfns[s * pagesPerSlab + sub] !=
                                p0 + (uint64_t)sub)
                            {
                                mdlValid = FALSE;
                                break;
                            }
                        }
                        if (!mdlValid)
                            break;
                    }
                }
                if (mdlValid)
                {
                    PVOID mapped = MmMapLockedPagesSpecifyCache(
                        mdl, KernelMode, MmCached, NULL, FALSE,
                        NormalPagePriority | MdlMappingNoExecute);
                    if (mapped != NULL)
                    {
                        backingMdl = mdl;
                        raw = mapped;
                        rawBytes = (SIZE_T)gotBytes;
                        slabCount = gotSlabs;
                        usableBytes = (SIZE_T)gotBytes;
                        alignedCpu = (PUCHAR)mapped;
                        allocatedEx = FALSE;
                    }
                    else
                    {
                        MmFreePagesFromMdl(mdl);
                        ExFreePool(mdl);
                    }
                }
                else
                {
                    MmFreePagesFromMdl(mdl);
                    ExFreePool(mdl);
                }
            }
        }
    }
    if (raw == NULL && AllowSlowFallback)
    {
        ULONG slowStart = 0u;
        if (AllowBlockingLarge)
        {
            ULONGLONG nowT = KeQueryInterruptTime();
            LONG64 coolUntil = InterlockedCompareExchange64(&St->UmaSlowTierCooldownUntil, 0, 0);
            LONG f = InterlockedCompareExchange(&St->UmaSlowTierFloor, 0, 0);
            if (f > 0 && coolUntil > 0 && nowT >= (ULONGLONG)coolUntil)
            {
                LONG nextF = f - 1;
                (VOID)InterlockedExchange(&St->UmaSlowTierFloor, nextF);
                (VOID)InterlockedExchange64(
                    &St->UmaSlowTierCooldownUntil,
                    (nextF > 0)
                        ? (LONG64)(nowT + AGXW_G17R_UMA_SLOW_TIER_COOLDOWN_100NS)
                        : 0LL);
                f = nextF;
            }
            if (f > 0 && (ULONG)f < slowCount)
                slowStart = (ULONG)f;
        }
        for (ULONG attempt = slowStart; attempt < slowCount; attempt++)
        {
            ULONG candidateSlabs = slowLadder[attempt].Slabs;
            SIZE_T candidateRaw = (SIZE_T)candidateSlabs * (SIZE_T)AGXW_G17R_PAGE;
            PHYSICAL_ADDRESS candBoundary;
            LARGE_INTEGER tierT0;

            if (candidateSlabs > maxTierSlabs || (uint64_t)candidateRaw > paLimit)
                continue;
            candBoundary.QuadPart =
                slowLadder[attempt].AlignToSize ? (LONGLONG)candidateRaw : 0;
            tierT0 = KeQueryPerformanceCounter(NULL);
            raw = MmAllocateContiguousMemorySpecifyCacheNode(
                candidateRaw, low, high, candBoundary, MmCached, MM_ANY_NODE_OK);
            if (AllowBlockingLarge && attempt + 1u < slowCount)
            {
                LARGE_INTEGER tierT1 = KeQueryPerformanceCounter(NULL);
                LONGLONG tierUs = (allocFreq.QuadPart > 0 && tierT1.QuadPart >= tierT0.QuadPart)
                                      ? (((tierT1.QuadPart - tierT0.QuadPart) * 1000000ll) /
                                         allocFreq.QuadPart)
                                      : 0ll;
                if (raw == NULL || tierUs > AGXW_G17R_UMA_SLOW_TIER_DEMOTE_US)
                {
                    (VOID)InterlockedExchange(&St->UmaSlowTierFloor, (LONG)(attempt + 1u));
                    (VOID)InterlockedExchange64(
                        &St->UmaSlowTierCooldownUntil,
                        (LONG64)(KeQueryInterruptTime() +
                                 AGXW_G17R_UMA_SLOW_TIER_COOLDOWN_100NS));
                }
            }
            if (raw != NULL)
            {
                rawBytes = candidateRaw;
                allocatedEx = FALSE;
                break;
            }
        }
    }
    {
        LARGE_INTEGER allocT1 = KeQueryPerformanceCounter(NULL);
        if (allocFreq.QuadPart > 0 && allocT1.QuadPart >= allocT0.QuadPart)
        {
            LONGLONG us64 =
                ((allocT1.QuadPart - allocT0.QuadPart) * 1000000ll) / allocFreq.QuadPart;
            LONG us = (us64 > (LONGLONG)MAXLONG) ? MAXLONG : (LONG)us64;
            LONG curMax;
            do {
                curMax = InterlockedCompareExchange(&St->UmaAllocMaxUs, 0, 0);
                if (us <= curMax)
                    break;
            } while (InterlockedCompareExchange(&St->UmaAllocMaxUs, us, curMax) != curMax);
        }
    }
    if (raw == NULL)
    {
        if (AllowSlowFallback)
            (VOID)InterlockedIncrement(&St->UmaSlowAllocFallbacks);
        return NULL;
    }
    if (usedFast)
    {
        (VOID)InterlockedIncrement(&St->UmaFastAllocHits);
    }
    else
    {
        (VOID)InterlockedIncrement(&St->UmaSlowAllocFallbacks);
        if (UsedSlowOut != NULL)
            *UsedSlowOut = TRUE;
    }

    if (backingMdl == NULL)
    {
        /* Windows ARM64 allocates 4 KiB-aligned contiguous runs whose virtual and
         * physical alignments mod 16 KiB are independent. Align using the physical
         * address so every carved 16 KiB slab is physically 16 KiB aligned, and
         * derive usable slabCount from the aligned tail inside the exact power-of-2
         * raw allocation. */
        rawPa = (uint64_t)MmGetPhysicalAddress(raw).QuadPart;
        paOffset = (SIZE_T)((AGXW_G17R_PAGE - (rawPa & (AGXW_G17R_PAGE - 1u))) &
                            (AGXW_G17R_PAGE - 1u));
        if (rawPa == 0u || paOffset >= rawBytes)
        {
            AgxwG17rUmaFreeRaw(NULL, raw, rawBytes, allocatedEx);
            if (StatusOut != NULL)
                *StatusOut = STATUS_DRIVER_INTERNAL_ERROR;
            return NULL;
        }
        slabCount = (ULONG)((rawBytes - paOffset) / (SIZE_T)AGXW_G17R_PAGE);
        usableBytes = (SIZE_T)slabCount * (SIZE_T)AGXW_G17R_PAGE;
        if (slabCount == 0u || paOffset > rawBytes - usableBytes)
        {
            AgxwG17rUmaFreeRaw(NULL, raw, rawBytes, allocatedEx);
            if (StatusOut != NULL)
                *StatusOut = STATUS_DRIVER_INTERNAL_ERROR;
            return NULL;
        }
        alignedCpu = (PUCHAR)raw + paOffset;
        alignedPa = (uint64_t)MmGetPhysicalAddress(alignedCpu).QuadPart;
        if (alignedPa == 0u || alignedPa != rawPa + (uint64_t)paOffset ||
            (alignedPa & (AGXW_G17R_PAGE - 1u)) != 0u ||
            alignedPa > paLimit - (uint64_t)usableBytes ||
            (uint64_t)MmGetPhysicalAddress(alignedCpu + usableBytes - PAGE_SIZE).QuadPart !=
                alignedPa + (uint64_t)(usableBytes - PAGE_SIZE))
        {
            AgxwG17rUmaFreeRaw(NULL, raw, rawBytes, allocatedEx);
            if (StatusOut != NULL)
                *StatusOut = STATUS_DRIVER_INTERNAL_ERROR;
            return NULL;
        }
    }

    chunkMetaBytes = FIELD_OFFSET(AGXW_G17_UMA_CHUNK, Slabs) +
                     (SIZE_T)slabCount * sizeof(AGXW_G17_UMA_SLAB);
    chunk = (AGXW_G17_UMA_CHUNK *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, chunkMetaBytes, AGXW_G17R_UMA_CHUNK_TAG);
    if (chunk == NULL)
    {
        AgxwG17rUmaFreeRaw(backingMdl, raw, rawBytes, allocatedEx);
        return NULL;
    }

    /* Pre-zero newly allocated slabs here (outside DeviceLock on the prewarm
     * path) so leasing under DeviceLock skips redundant zeroing. On
     * non-coherent UAT walks, clean and invalidate cached slab lines to PoC so
     * dirty zero lines cannot later evict over GPU-written shadow data;
     * hardware IO-coherent GPUs (AgxwSkipDirectFlush) snoop CPU caches. */
    RtlZeroMemory(alignedCpu, usableBytes);
    if (!AgxwSkipDirectFlush(St->Adapter))
        AgxwCleanInvalDcachePoc(alignedCpu, usableBytes);
    else
        KeMemoryBarrier();

    chunk->BackingMdl = backingMdl;
    chunk->RawBase = raw;
    chunk->RawBytes = rawBytes;
    chunk->SlabCount = slabCount;
    chunk->InUseCount = 0u;
    chunk->OnPoolList = FALSE;
    chunk->AllocatedEx = allocatedEx;
    chunk->FreeHead = NULL;
    {
        PPFN_NUMBER mdlPfns = (backingMdl != NULL) ? MmGetMdlPfnArray(backingMdl) : NULL;
        const ULONG pagesPerSlab = (ULONG)(AGXW_G17R_PAGE / PAGE_SIZE);
        for (ULONG i = slabCount; i > 0u; i--)
        {
            ULONG idx = i - 1u;
            AGXW_G17_UMA_SLAB *s = &chunk->Slabs[idx];
            s->Chunk = chunk;
            s->AlignedCpu = alignedCpu + (SIZE_T)idx * (SIZE_T)AGXW_G17R_PAGE;
            s->Physical = (mdlPfns != NULL)
                              ? ((uint64_t)mdlPfns[idx * pagesPerSlab] << PAGE_SHIFT)
                              : (alignedPa + (uint64_t)idx * (uint64_t)AGXW_G17R_PAGE);
            s->PreZeroed = TRUE;
            s->RetireNext = chunk->FreeHead;
            chunk->FreeHead = s;
        }
    }
    if (StatusOut != NULL)
        *StatusOut = STATUS_SUCCESS;
    return chunk;
}

static VOID AgxwG17rUmaAccountChunkAddedLocked(
    AGXW_G17R_STATE *St, ULONG SlabCount)
{
    LONG live = InterlockedExchangeAdd(&St->UmaSlabsLive, (LONG)SlabCount) + (LONG)SlabCount;
    LONG peak;
    do {
        peak = InterlockedCompareExchange(&St->UmaSlabsPeak, 0, 0);
        if (live <= peak)
            break;
    } while (InterlockedCompareExchange(&St->UmaSlabsPeak, live, peak) != peak);
    (VOID)InterlockedExchangeAdd(&St->UmaAvailSlabs, (LONG)SlabCount);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
}

static AGXW_G17_UMA_CHUNK *AgxwG17rUmaAllocateChunkLocked(
    AGXW_G17R_STATE *St, NTSTATUS *StatusOut)
{
    AGXW_G17_UMA_CHUNK *chunk =
        AgxwG17rUmaAllocateChunkUnlocked(St, 0u, FALSE, TRUE, NULL, StatusOut);
    if (chunk == NULL)
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_ALLOCATION,
                       StatusOut != NULL ? *StatusOut : STATUS_INSUFFICIENT_RESOURCES,
                       0, 0);
        return NULL;
    }
    (VOID)InterlockedIncrement(&St->UmaInLockAllocs);
    AgxwG17rUmaAccountChunkAddedLocked(St, chunk->SlabCount);
    return chunk;
}

PVOID AgxwG17RenderPrewarmUmaChunksUnlocked(PAGXW_ADAPTER Adapter,
                                            ULONG NeededSlabs)
{
    AGXW_G17R_STATE *st;
    LONG avail;
    LONG retirePending;
    LONG have;
    ULONG deficit;
    ULONG allocated = 0u;
    ULONG oomRetries = 0u;
    AGXW_G17_UMA_CHUNK *head = NULL;

    if (Adapter == NULL || NeededSlabs == 0u || Adapter->Stopping ||
        !AgxwUsesAgx3Backend(Adapter) || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return NULL;
    st = AgxwG17rState(Adapter);
    if (st == NULL || st->UmaCpuBuckets == NULL || st->UmaSharedBuckets == NULL)
        return NULL;
    avail = InterlockedCompareExchange(&st->UmaAvailSlabs, 0, 0);
    retirePending = InterlockedCompareExchange(&st->UmaRetirePending, 0, 0);
    have = (avail > 0 ? avail : 0);
    if (retirePending > 0 && have < (LONG)AGXW_G17R_UMA_POOL_MAX)
    {
        LONG headroom = (LONG)AGXW_G17R_UMA_POOL_MAX - have;
        have += (retirePending < headroom) ? retirePending : headroom;
    }
    if (have >= (LONG)NeededSlabs)
        return NULL;
    deficit = NeededSlabs - (ULONG)have;
    if (deficit > 2048u)
        deficit = 2048u;

    (VOID)InterlockedIncrement(&st->UmaSyncPrewarmActive);
    while (allocated < deficit && !Adapter->Stopping)
    {
        if (InterlockedCompareExchangePointer(
                (PVOID volatile *)&st->UmaDeferredFreeHead, NULL, NULL) != NULL)
        {
            AGXW_G17_UMA_CHUNK *defList = NULL;
            AGXW_G17_UMA_CHUNK *excessList = NULL;

            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            defList = st->UmaDeferredFreeHead;
            st->UmaDeferredFreeHead = NULL;
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();

            while (defList != NULL)
            {
                AGXW_G17_UMA_CHUNK *nextDef =
                    (AGXW_G17_UMA_CHUNK *)defList->PoolLink.Flink;
                if (allocated < deficit)
                {
                    defList->PoolLink.Flink = (PLIST_ENTRY)head;
                    defList->PoolLink.Blink = NULL;
                    head = defList;
                    allocated += defList->SlabCount;
                }
                else
                {
                    defList->PoolLink.Flink = (PLIST_ENTRY)excessList;
                    defList->PoolLink.Blink = NULL;
                    excessList = defList;
                }
                defList = nextDef;
            }
            if (excessList != NULL)
                AgxwG17RenderFreePrewarmedUmaChunksUnlocked(excessList);
            if (allocated >= deficit)
                break;
        }

        NTSTATUS allocStatus = STATUS_INSUFFICIENT_RESOURCES;
        AGXW_G17_UMA_CHUNK *chunk = AgxwG17rUmaAllocateChunkUnlocked(
            st, deficit - allocated, TRUE, TRUE, NULL, &allocStatus);
        if (chunk == NULL)
        {
            if (oomRetries < 4u && !Adapter->Stopping)
            {
                LARGE_INTEGER retryDelay;
                oomRetries++;
                retryDelay.QuadPart = -100000LL; /* 10 ms */
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &retryDelay);
                continue;
            }
            break;
        }
        oomRetries = 0u;
        chunk->PoolLink.Flink = (PLIST_ENTRY)head;
        chunk->PoolLink.Blink = NULL;
        head = chunk;
        allocated += chunk->SlabCount;
    }
    (VOID)InterlockedDecrement(&st->UmaSyncPrewarmActive);
    if (InterlockedCompareExchange(&st->UmaPrewarmRunning, 0, 0) != 0 &&
        InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) == 0 &&
        InterlockedCompareExchange(&st->UmaPrewarmArmed, 1, 0) == 0)
    {
        (VOID)KeSetEvent(&st->UmaPrewarmEvent, IO_NO_INCREMENT, FALSE);
    }
    return (PVOID)head;
}

/* DeviceLock held: takes empty chunks off the pool until KeepCap slabs are left;
 * the caller frees the list without the lock. */
static AGXW_G17_UMA_CHUNK *AgxwG17rUmaTakeEmptyLocked(AGXW_G17R_STATE *St, ULONG KeepCap,
                                                      ULONG *Slabs)
{
    AGXW_G17_UMA_CHUNK *trimHead = NULL;
    ULONG trimSlabs = 0u;

    while (St->UmaFreeCount > KeepCap && !IsListEmpty(&St->UmaEmptyChunks))
    {
        PLIST_ENTRY entry = RemoveTailList(&St->UmaEmptyChunks);
        AGXW_G17_UMA_CHUNK *chunk = CONTAINING_RECORD(entry, AGXW_G17_UMA_CHUNK, PoolLink);

        chunk->OnPoolList = FALSE;
        if (St->UmaFreeCount >= chunk->SlabCount)
            St->UmaFreeCount -= chunk->SlabCount;
        else
            St->UmaFreeCount = 0u;
        chunk->PoolLink.Flink = (PLIST_ENTRY)trimHead;
        chunk->PoolLink.Blink = NULL;
        trimHead = chunk;
        trimSlabs += chunk->SlabCount;
    }
    if (trimSlabs != 0u)
    {
        (VOID)InterlockedExchangeAdd(&St->UmaAvailSlabs, -(LONG)trimSlabs);
        (VOID)InterlockedExchangeAdd(&St->UmaSlabsLive, -(LONG)trimSlabs);
        (VOID)InterlockedExchangeAdd(&St->UmaSlabsFreed, (LONG)trimSlabs);
    }
    *Slabs = trimSlabs;
    return trimHead;
}

VOID AgxwG17RenderFreePrewarmedUmaChunksUnlocked(PVOID ChunkList)
{
    AGXW_G17_UMA_CHUNK *chunk = (AGXW_G17_UMA_CHUNK *)ChunkList;

    while (chunk != NULL)
    {
        AGXW_G17_UMA_CHUNK *next = (AGXW_G17_UMA_CHUNK *)chunk->PoolLink.Flink;
        PMDL backingMdl = chunk->BackingMdl;
        PVOID rawBase = chunk->RawBase;
        SIZE_T rawBytes = chunk->RawBytes;
        BOOLEAN allocatedEx = chunk->AllocatedEx;

        ExFreePoolWithTag(chunk, AGXW_G17R_UMA_CHUNK_TAG);
        AgxwG17rUmaFreeRaw(backingMdl, rawBase, rawBytes, allocatedEx);
        chunk = next;
    }
}

VOID AgxwG17RenderCommitPrewarmedUmaChunksLocked(PAGXW_ADAPTER Adapter,
                                                 PVOID ChunkList)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    AGXW_G17_UMA_CHUNK *chunk = (AGXW_G17_UMA_CHUNK *)ChunkList;
    ULONG totalSlabs = 0u;

    if (chunk == NULL)
        return;
    if (st == NULL || Adapter->Stopping)
    {
        AgxwG17RenderFreePrewarmedUmaChunksUnlocked(ChunkList);
        return;
    }
    while (chunk != NULL)
    {
        AGXW_G17_UMA_CHUNK *next = (AGXW_G17_UMA_CHUNK *)chunk->PoolLink.Flink;
        InsertHeadList(&st->UmaEmptyChunks, &chunk->PoolLink);
        chunk->OnPoolList = TRUE;
        st->UmaFreeCount += chunk->SlabCount;
        totalSlabs += chunk->SlabCount;
        chunk = next;
    }
    if (totalSlabs != 0u)
    {
        (VOID)InterlockedExchangeAdd(&st->UmaPrewarmSlabs, (LONG)totalSlabs);
        AgxwG17rUmaAccountChunkAddedLocked(st, totalSlabs);
    }
}

#if defined(_M_ARM64) && defined(_KERNEL_MODE)
static VOID AgxwG17rUmaPrewarmThreadProc(_In_ PVOID Context)
{
    AGXW_G17R_STATE *st = (AGXW_G17R_STATE *)Context;
    PAGXW_ADAPTER adapter = (st != NULL) ? st->Adapter : NULL;
    LONG lastLeased = 0;
    ULONG idleSecs = 0u;
    BOOLEAN allocFailed = FALSE;
    BOOLEAN idleTrimmed = FALSE;
    ULONGLONG tightBackoffUntil = 0u;

    if (st == NULL || adapter == NULL)
    {
        PsTerminateSystemThread(STATUS_SUCCESS);
        return;
    }

    lastLeased = InterlockedCompareExchange(&st->UmaSlabsLeased, 0, 0);
    (VOID)InterlockedExchange(&st->UmaPrewarmRunning, 1);

    for (;;)
    {
        LARGE_INTEGER timeout;
        NTSTATUS waitStatus;
        BOOLEAN hitSlow = FALSE;
        AGXW_G17_UMA_CHUNK *deferredFree = NULL;

        if (InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) != 0 ||
            adapter->Stopping)
            break;

        /* Always release deferred overflow chunks OUTSIDE DeviceLock first so
         * MmFreeContiguousMemorySpecifyCache TLB shootdowns never block submits. */
        if (InterlockedCompareExchangePointer(
                (PVOID volatile *)&st->UmaDeferredFreeHead, NULL, NULL) != NULL)
        {
            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&adapter->DeviceLock);
            deferredFree = st->UmaDeferredFreeHead;
            st->UmaDeferredFreeHead = NULL;
            ExReleasePushLockExclusive(&adapter->DeviceLock);
            KeLeaveCriticalRegion();
            if (deferredFree != NULL)
                AgxwG17RenderFreePrewarmedUmaChunksUnlocked(deferredFree);
        }

        if (!allocFailed && !idleTrimmed &&
            InterlockedCompareExchange(&st->PowerSuspended, 0, 0) == 0 &&
            AgxwG17rUmaInUseSlabs(st) >= AGXW_G17R_UMA_PREWARM_ACTIVATE_LIVE)
        {
            while (!adapter->Stopping &&
                   InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) == 0 &&
                   InterlockedCompareExchange(&st->PowerSuspended, 0, 0) == 0)
            {
                LONG liveNow = InterlockedCompareExchange(&st->UmaSlabsLive, 0, 0);
                LONG avail = InterlockedCompareExchange(&st->UmaAvailSlabs, 0, 0);
                LONG ret = InterlockedCompareExchange(&st->UmaRetirePending, 0, 0);
                LONG have = (avail > 0 ? avail : 0) + (ret > 0 ? ret : 0);
                LONG inUse = (liveNow > have) ? (liveNow - have) : 0L;
                ULONG tightTarget = AgxwG17rUmaTightTargetSlabs(liveNow);
                ULONGLONG nowTime = KeQueryInterruptTime();
                BOOLEAN inBackoff =
                    (tightBackoffUntil != 0u && nowTime < tightBackoffUntil);
                BOOLEAN allowSlow;
                ULONG target;
                ULONG batchCap;
                ULONG batchNeed;
                ULONG batchAlloc = 0u;
                AGXW_G17_UMA_CHUNK *head = NULL;
                BOOLEAN committed = FALSE;
                BOOLEAN fastExhausted = FALSE;

                if (inUse < AGXW_G17R_UMA_PREWARM_ACTIVATE_LIVE)
                    break;

                if (inBackoff && have >= (LONG)tightTarget)
                    break;
                allowSlow = (have < (LONG)tightTarget);
                target = allowSlow ? tightTarget : AGXW_G17R_UMA_PREWARM_TARGET;
                batchCap = allowSlow ? AGXW_G17R_UMA_BG_TIGHT_BATCH_CAP
                                     : AGXW_G17R_UMA_BG_BATCH_CAP;
                if (have >= (LONG)target)
                    break;
                batchNeed = target - (ULONG)have;
                if (batchNeed > batchCap)
                    batchNeed = batchCap;

                while (batchAlloc < batchNeed &&
                       !adapter->Stopping &&
                       InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) == 0 &&
                       InterlockedCompareExchange(&st->PowerSuspended, 0, 0) == 0)
                {
                    NTSTATUS allocStatus = STATUS_INSUFFICIENT_RESOURCES;
                    BOOLEAN usedSlow = FALSE;
                    AGXW_G17_UMA_CHUNK *chunk = AgxwG17rUmaAllocateChunkUnlocked(
                        st, batchNeed - batchAlloc, TRUE, allowSlow, &usedSlow,
                        &allocStatus);
                    if (chunk == NULL)
                    {
                        if (!allowSlow)
                        {
                            /* Free/zero contiguous memory is tight: back off instead
                             * of forcing Windows Mm to trim the active game's WS. */
                            tightBackoffUntil = KeQueryInterruptTime() +
                                                AGXW_G17R_UMA_BG_TIGHT_BACKOFF_100NS;
                            fastExhausted = TRUE;
                        }
                        else
                        {
                            allocFailed = TRUE;
                        }
                        break;
                    }
                    chunk->PoolLink.Flink = (PLIST_ENTRY)head;
                    chunk->PoolLink.Blink = NULL;
                    head = chunk;
                    batchAlloc += chunk->SlabCount;
                    if (usedSlow)
                    {
                        hitSlow = TRUE;
                        tightBackoffUntil = KeQueryInterruptTime() +
                                            AGXW_G17R_UMA_BG_TIGHT_BACKOFF_100NS;
                        /* Cap this commit batch at 8 MiB so slabs become
                         * available to BuildPagingBuffer quickly. */
                        if (batchNeed > AGXW_G17R_UMA_BG_TIGHT_BATCH_CAP)
                            batchNeed = AGXW_G17R_UMA_BG_TIGHT_BATCH_CAP;
                    }
                }
                if (head == NULL)
                    break;
                if (adapter->Stopping ||
                    InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) != 0 ||
                    InterlockedCompareExchange(&st->PowerSuspended, 0, 0) != 0)
                {
                    AgxwG17RenderFreePrewarmedUmaChunksUnlocked(head);
                    break;
                }

                KeEnterCriticalRegion();
                ExAcquirePushLockExclusive(&adapter->DeviceLock);
                if (!adapter->Stopping &&
                    InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) == 0 &&
                    InterlockedCompareExchange(&st->PowerSuspended, 0, 0) == 0 &&
                    st->UmaFreeCount < AGXW_G17R_UMA_POOL_MAX)
                {
                    AgxwG17RenderCommitPrewarmedUmaChunksLocked(adapter, head);
                    (VOID)InterlockedExchangeAdd(&st->UmaBgPrewarmSlabs, (LONG)batchAlloc);
                    head = NULL;
                    committed = TRUE;
                }
                ExReleasePushLockExclusive(&adapter->DeviceLock);
                KeLeaveCriticalRegion();

                if (head != NULL)
                    AgxwG17RenderFreePrewarmedUmaChunksUnlocked(head);
                lastLeased = InterlockedCompareExchange(&st->UmaSlabsLeased, 0, 0);
                if (!committed || allocFailed || fastExhausted || hitSlow)
                    break;
            }
        }

        if (hitSlow &&
            InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) == 0 &&
            !adapter->Stopping)
        {
            LONG availY = InterlockedCompareExchange(&st->UmaAvailSlabs, 0, 0);
            LONG retY = InterlockedCompareExchange(&st->UmaRetirePending, 0, 0);
            LONG haveY = (availY > 0 ? availY : 0) + (retY > 0 ? retY : 0);
            if (haveY >= (LONG)AGXW_G17R_UMA_PREWARM_URGENT)
            {
                LARGE_INTEGER yieldInterval;
                yieldInterval.QuadPart = -10000LL; /* 1 ms calm yield once above 64 MiB */
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &yieldInterval);
            }
        }

        /* Clear armed flag before re-checking condition so no wake is lost. */
        (VOID)InterlockedExchange(&st->UmaPrewarmArmed, 0);
        if (InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) != 0 ||
            adapter->Stopping)
            break;
        if (InterlockedCompareExchangePointer(
                (PVOID volatile *)&st->UmaDeferredFreeHead, NULL, NULL) != NULL)
            continue;
        if (!allocFailed && !idleTrimmed &&
            InterlockedCompareExchange(&st->PowerSuspended, 0, 0) == 0 &&
            AgxwG17rUmaInUseSlabs(st) >= AGXW_G17R_UMA_PREWARM_ACTIVATE_LIVE)
        {
            LONG liveChk = InterlockedCompareExchange(&st->UmaSlabsLive, 0, 0);
            LONG availChk = InterlockedCompareExchange(&st->UmaAvailSlabs, 0, 0);
            LONG retChk = InterlockedCompareExchange(&st->UmaRetirePending, 0, 0);
            LONG haveChk = (availChk > 0 ? availChk : 0) + (retChk > 0 ? retChk : 0);
            BOOLEAN inBackoffChk =
                (tightBackoffUntil != 0u && KeQueryInterruptTime() < tightBackoffUntil);
            LONG lowWater = (inBackoffChk || hitSlow)
                                ? (LONG)AgxwG17rUmaTightTargetSlabs(liveChk)
                                : (LONG)AGXW_G17R_UMA_PREWARM_LOW;
            if (haveChk < lowWater)
                continue;
        }

        timeout.QuadPart = -50000000LL; /* 5 seconds */
        waitStatus = KeWaitForSingleObject(
            &st->UmaPrewarmEvent, Executive, KernelMode, FALSE, &timeout);
        allocFailed = FALSE;
        if (InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) != 0 ||
            adapter->Stopping)
            break;

        if (waitStatus == STATUS_TIMEOUT)
        {
            LONG leasedNow = InterlockedCompareExchange(&st->UmaSlabsLeased, 0, 0);
            if (leasedNow == lastLeased &&
                InterlockedCompareExchange(&st->PowerSuspended, 0, 0) == 0)
            {
                idleSecs += 5u;
                if (idleSecs >= AGXW_G17R_UMA_IDLE_TRIM_SECS)
                {
                    AGXW_G17_UMA_CHUNK *trimHead = NULL;
                    ULONG trimSlabs = 0u;

                    idleSecs = 0u;
                    KeEnterCriticalRegion();
                    ExAcquirePushLockExclusive(&adapter->DeviceLock);
                    if (!adapter->Stopping &&
                        InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) == 0 &&
                        !IsListEmpty(&st->UmaEmptyChunks))
                    {
                        LONG inUse = AgxwG17rUmaInUseSlabs(st);
                        ULONG keepCap = (inUse < 512L) ? 256u : AGXW_G17R_UMA_POOL_IDLE_MAX;

                        trimHead = AgxwG17rUmaTakeEmptyLocked(st, keepCap, &trimSlabs);
                        if (trimSlabs != 0u)
                        {
                            (VOID)InterlockedExchangeAdd(&st->UmaBgTrimSlabs, (LONG)trimSlabs);
                            (VOID)InterlockedExchange(&st->JournalDirty, 1);
                        }
                    }
                    ExReleasePushLockExclusive(&adapter->DeviceLock);
                    KeLeaveCriticalRegion();

                    if (trimHead != NULL)
                        AgxwG17RenderFreePrewarmedUmaChunksUnlocked(trimHead);
                    leasedNow = InterlockedCompareExchange(&st->UmaSlabsLeased, 0, 0);
                    idleTrimmed = (leasedNow == lastLeased) ? TRUE : FALSE;
                }
            }
            else
            {
                idleSecs = 0u;
                if (leasedNow != lastLeased)
                    idleTrimmed = FALSE;
            }
            lastLeased = leasedNow;
        }
        else
        {
            LONG leasedNow = InterlockedCompareExchange(&st->UmaSlabsLeased, 0, 0);
            if (leasedNow != lastLeased)
            {
                idleSecs = 0u;
                idleTrimmed = FALSE;
                lastLeased = leasedNow;
            }
        }
    }

    (VOID)InterlockedExchange(&st->UmaPrewarmRunning, 0);
    {
        AGXW_G17_UMA_CHUNK *finalFree = NULL;
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        finalFree = st->UmaDeferredFreeHead;
        st->UmaDeferredFreeHead = NULL;
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (finalFree != NULL)
            AgxwG17RenderFreePrewarmedUmaChunksUnlocked(finalFree);
    }
    (VOID)KeSetEvent(&st->UmaPrewarmExitedEvent, IO_NO_INCREMENT, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID AgxwG17rUmaPrewarmThreadStart(AGXW_G17R_STATE *St)
{
    OBJECT_ATTRIBUTES attrs;
    HANDLE handle = NULL;
    PKTHREAD thread = NULL;
    NTSTATUS status;

    if (St == NULL || St->UmaPrewarmThread != NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    (VOID)InterlockedExchange(&St->UmaPrewarmStop, 0);
    (VOID)InterlockedExchange(&St->UmaPrewarmArmed, 0);
    (VOID)KeResetEvent(&St->UmaPrewarmExitedEvent);
    InitializeObjectAttributes(&attrs, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, &attrs, NULL, NULL,
                                  AgxwG17rUmaPrewarmThreadProc, St);
    if (!NT_SUCCESS(status))
        return;
    status = ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, NULL,
                                       KernelMode, (PVOID *)&thread, NULL);
    (VOID)ZwClose(handle);
    if (!NT_SUCCESS(status))
    {
        (VOID)InterlockedExchange(&St->UmaPrewarmStop, 1);
        (VOID)KeSetEvent(&St->UmaPrewarmEvent, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(&St->UmaPrewarmExitedEvent, Executive,
                                    KernelMode, FALSE, NULL);
        return;
    }
    St->UmaPrewarmThread = thread;
}
#else
static VOID AgxwG17rUmaPrewarmThreadStart(AGXW_G17R_STATE *St)
{
    UNREFERENCED_PARAMETER(St);
}
#endif

VOID AgxwG17RenderSetUmaPrewarmAllowLocked(PAGXW_ADAPTER Adapter,
                                           BOOLEAN Allow)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL)
        return;
    st->UmaPrewarmAllow = Allow;
    if (Allow)
        st->UmaPrewarmNeeded = 0u;
}

BOOLEAN AgxwG17RenderRequestUmaPrewarmLocked(PAGXW_ADAPTER Adapter,
                                             ULONG NeededSlabs)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG avail;

    if (st == NULL || !st->UmaPrewarmAllow || NeededSlabs == 0u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    avail = InterlockedCompareExchange(&st->UmaAvailSlabs, 0, 0);
    if (avail < (LONG)NeededSlabs && st->UmaRetireHead != NULL)
    {
        AgxwG17RenderDrainRetiredUmaSlabsLocked(Adapter, TRUE);
        avail = InterlockedCompareExchange(&st->UmaAvailSlabs, 0, 0);
    }
    if (avail >= (LONG)NeededSlabs)
        return FALSE;
    st->UmaPrewarmNeeded = NeededSlabs;
    return TRUE;
}

BOOLEAN AgxwG17RenderHasUmaPrewarmRequestLocked(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    return (st != NULL && st->UmaPrewarmNeeded != 0u) ? TRUE : FALSE;
}

BOOLEAN AgxwG17RenderTakeUmaPrewarmRequestLocked(PAGXW_ADAPTER Adapter,
                                                 ULONG *NeededSlabsOut)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (NeededSlabsOut != NULL)
        *NeededSlabsOut = 0u;
    if (st == NULL || st->UmaPrewarmNeeded == 0u)
        return FALSE;
    if (NeededSlabsOut != NULL)
        *NeededSlabsOut = st->UmaPrewarmNeeded;
    st->UmaPrewarmNeeded = 0u;
    return TRUE;
}

static VOID AgxwG17rUmaReturnSlabToChunkLocked(
    PAGXW_ADAPTER Adapter, AGXW_G17R_STATE *St, AGXW_G17_UMA_SLAB *Slab)
{
    AGXW_G17_UMA_CHUNK *chunk = Slab->Chunk;

    RtlZeroMemory(Slab->SourcePa, sizeof(Slab->SourcePa));
    Slab->Shared = FALSE;
    Slab->PreZeroed = FALSE;
    Slab->RefCount = 0;
    Slab->CpuNext = NULL;
    Slab->SharedNext = NULL;
    Slab->RetireNext = chunk->FreeHead;
    chunk->FreeHead = Slab;
    (VOID)InterlockedIncrement(&St->UmaAvailSlabs);

    if (chunk->InUseCount > 0u)
        chunk->InUseCount--;

    if (chunk->InUseCount == 0u)
    {
        if (chunk->OnPoolList)
        {
            RemoveEntryList(&chunk->PoolLink);
            chunk->OnPoolList = FALSE;
        }
        if (KeGetCurrentIrql() <= APC_LEVEL &&
            (Adapter->Stopping || St->UmaFreeCount + chunk->SlabCount > AGXW_G17R_UMA_POOL_MAX))
        {
            ULONG slabCount = chunk->SlabCount;

            if (!Adapter->Stopping &&
                InterlockedCompareExchange(&St->UmaPrewarmRunning, 0, 0) != 0 &&
                InterlockedCompareExchange(&St->UmaPrewarmStop, 0, 0) == 0)
            {
                /* Defer MmFreeContiguousMemorySpecifyCache to UmaPrewarmThread
                 * outside DeviceLock so System-PTE TLB shootdowns never stall submits. */
                chunk->PoolLink.Flink = (PLIST_ENTRY)St->UmaDeferredFreeHead;
                chunk->PoolLink.Blink = NULL;
                St->UmaDeferredFreeHead = chunk;
                (VOID)InterlockedExchangeAdd(&St->UmaAvailSlabs, -(LONG)slabCount);
                (VOID)InterlockedExchangeAdd(&St->UmaSlabsLive, -(LONG)slabCount);
                (VOID)InterlockedExchangeAdd(&St->UmaSlabsFreed, (LONG)slabCount);
                if (InterlockedCompareExchange(&St->UmaPrewarmArmed, 1, 0) == 0)
                    (VOID)KeSetEvent(&St->UmaPrewarmEvent, IO_NO_INCREMENT, FALSE);
            }
            else
            {
                PMDL backingMdl = chunk->BackingMdl;
                PVOID rawBase = chunk->RawBase;
                SIZE_T rawBytes = chunk->RawBytes;
                BOOLEAN allocatedEx = chunk->AllocatedEx;

                ExFreePoolWithTag(chunk, AGXW_G17R_UMA_CHUNK_TAG);
                AgxwG17rUmaFreeRaw(backingMdl, rawBase, rawBytes, allocatedEx);
                (VOID)InterlockedExchangeAdd(&St->UmaAvailSlabs, -(LONG)slabCount);
                (VOID)InterlockedExchangeAdd(&St->UmaSlabsLive, -(LONG)slabCount);
                (VOID)InterlockedExchangeAdd(&St->UmaSlabsFreed, (LONG)slabCount);
            }
        }
        else
        {
            InsertHeadList(&St->UmaEmptyChunks, &chunk->PoolLink);
            chunk->OnPoolList = TRUE;
            St->UmaFreeCount += chunk->SlabCount;
        }
    }
    else if (!chunk->OnPoolList)
    {
        InsertHeadList(&St->UmaPartialChunks, &chunk->PoolLink);
        chunk->OnPoolList = TRUE;
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderDrainRetiredUmaSlabsLocked(PAGXW_ADAPTER Adapter, BOOLEAN FlushTlbFirst)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    AGXW_G17_UMA_SLAB *slab;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (st->UmaRetireHead != NULL)
    {
        if (FlushTlbFirst && InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0)
            AgxwG17SessionTlbiAll();
        slab = st->UmaRetireHead;
        st->UmaRetireHead = NULL;
        while (slab != NULL)
        {
            AGXW_G17_UMA_SLAB *next = slab->RetireNext;
            slab->RetireNext = NULL;
            (VOID)InterlockedDecrement(&st->UmaRetirePending);
            AgxwG17rUmaReturnSlabToChunkLocked(Adapter, st, slab);
            slab = next;
        }
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
    }
    if (Adapter->Stopping && st->UmaDeferredFreeHead != NULL)
    {
        AGXW_G17_UMA_CHUNK *def = st->UmaDeferredFreeHead;
        st->UmaDeferredFreeHead = NULL;
        AgxwG17RenderFreePrewarmedUmaChunksUnlocked(def);
    }
    if (Adapter->Stopping && !IsListEmpty(&st->UmaEmptyChunks))
    {
        while (!IsListEmpty(&st->UmaEmptyChunks))
        {
            PLIST_ENTRY entry = RemoveHeadList(&st->UmaEmptyChunks);
            AGXW_G17_UMA_CHUNK *chunk =
                CONTAINING_RECORD(entry, AGXW_G17_UMA_CHUNK, PoolLink);
            PMDL backingMdl = chunk->BackingMdl;
            PVOID rawBase = chunk->RawBase;
            SIZE_T rawBytes = chunk->RawBytes;
            ULONG slabCount = chunk->SlabCount;
            BOOLEAN allocatedEx = chunk->AllocatedEx;

            chunk->OnPoolList = FALSE;
            if (st->UmaFreeCount >= slabCount)
                st->UmaFreeCount -= slabCount;
            else
                st->UmaFreeCount = 0u;
            ExFreePoolWithTag(chunk, AGXW_G17R_UMA_CHUNK_TAG);
            AgxwG17rUmaFreeRaw(backingMdl, rawBase, rawBytes, allocatedEx);
            (VOID)InterlockedExchangeAdd(&st->UmaAvailSlabs, -(LONG)slabCount);
            (VOID)InterlockedExchangeAdd(&st->UmaSlabsLive, -(LONG)slabCount);
            (VOID)InterlockedExchangeAdd(&st->UmaSlabsFreed, (LONG)slabCount);
        }
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderDrainRetiredUmaSlabsBatchedLocked(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if ((st->UmaRetireHead != NULL &&
         (Adapter->Stopping ||
          InterlockedCompareExchange(&st->UmaRetirePending, 0, 0) >= AGXW_G17R_UMA_RETIRE_BATCH)) ||
        (Adapter->Stopping && !IsListEmpty(&st->UmaEmptyChunks)))
        AgxwG17RenderDrainRetiredUmaSlabsLocked(Adapter, TRUE);
}

_Use_decl_annotations_
VOID AgxwG17RenderFlushAsidLocked(PAGXW_ADAPTER Adapter, uint32_t Context)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    /* Boot 183 verified native OS-form ASID invalidation (TLBI ASIDE1OS).
     * Never touch hardware after GPU power-off. */
    if (InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0)
    {
        if (Context != 0u && (st == NULL || !st->M5TlbiAll))
            AgxwG17SessionTlbiAsid(Context);
        else
            AgxwG17SessionTlbiAll();
    }
    if (st != NULL)
    {
        for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
        {
            if (!st->Vm[v].Assigned)
                continue;
            if (Context == 0u ||
                (st->SharedContext != 0u ? (v == st->ActiveSlot && st->Vm[v].Context == Context)
                                         : (st->Vm[v].Context == Context)))
                st->Vm[v].LastTlbFlushSeq = st->PteChangeSeqGen;
        }
        if (st->UmaRetireHead != NULL &&
            (Context == 0u ||
             InterlockedCompareExchange(&st->UmaRetirePending, 0, 0) >= AGXW_G17R_UMA_RETIRE_BATCH))
            AgxwG17RenderDrainRetiredUmaSlabsLocked(Adapter, Context != 0u);
        (VOID)InterlockedIncrement(&st->FlushTlb);
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderNoteFlushTlb(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    /* Global invalidation (TLBI VMALLE1OS), used for multi-owner revokes,
     * aperture unmaps, and FLUSH_TLB. Not after GPU off. */
    if (InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0)
        AgxwG17SessionTlbiAll();
    if (st != NULL)
    {
        for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
        {
            if (st->Vm[v].Assigned)
                st->Vm[v].LastTlbFlushSeq = st->PteChangeSeqGen;
        }
        if (st->UmaRetireHead != NULL)
            AgxwG17RenderDrainRetiredUmaSlabsLocked(Adapter, FALSE);
        (VOID)InterlockedIncrement(&st->FlushTlb);
        (VOID)InterlockedExchange(&st->JournalDirty, 1);
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderNoteVmUatMutationLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    BOOLEAN matched = FALSE;
    ULONG v;

    if (st == NULL || Process == NULL)
    {
        AgxwBumpUatMutationGenerationLocked(Adapter);
        return;
    }
    for (v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        if (!st->Vm[v].Assigned || st->Vm[v].Process != Process)
            continue;
        st->Vm[v].DirectRangeUatGen++;
        matched = TRUE;
    }
    if (!matched)
        AgxwBumpUatMutationGenerationLocked(Adapter);
}

_Use_decl_annotations_
VOID AgxwG17RenderNotePteChangeLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    BOOLEAN matched = FALSE;
    ULONG v;

    if (st == NULL)
        return;
    if (Process == NULL)
        AgxwBumpUatMutationGenerationLocked(Adapter);
    st->PteChangeSeqGen++;
    for (v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        if (!st->Vm[v].Assigned)
            continue;
        if (Process == NULL || st->Vm[v].Process == Process)
        {
            st->Vm[v].LastPteChangeSeq = st->PteChangeSeqGen;
            st->Vm[v].DirectRangeUatGen++;
            matched = TRUE;
        }
    }
    if (Process != NULL && !matched)
        AgxwBumpUatMutationGenerationLocked(Adapter);
}

uint64_t AgxwG17RenderVmUatGenLocked(PAGXW_ADAPTER Adapter, ULONG VmId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    if (st == NULL || VmId == 0u || VmId >= AGXW_G17R_SLOTS || !st->Vm[VmId].Assigned)
        return 0u;
    return st->Vm[VmId].DirectRangeUatGen;
}

_Use_decl_annotations_
VOID AgxwG17RenderFlushTlbForRootLocked(PAGXW_ADAPTER Adapter, HANDLE Process,
                                        uint64_t RootPhysical)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG matched = 0u;
    ULONG active_matched = 0u;
    uint32_t active_ctx = 0u;
    BOOLEAN dirty = FALSE;
    ULONG v;

    if (st == NULL || Process == NULL || RootPhysical == 0u ||
        (st->UmaRetireHead != NULL &&
         InterlockedCompareExchange(&st->UmaRetirePending, 0, 0) >= AGXW_G17R_UMA_RETIRE_BATCH))
    {
        AgxwG17RenderNoteFlushTlb(Adapter);
        return;
    }
    for (v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        const AGXW_G17R_VM *vm = &st->Vm[v];
        BOOLEAN is_active;

        if (!vm->Assigned || !vm->Published || vm->Root != RootPhysical)
            continue;
        if (vm->Process != Process)
        {
            AgxwG17RenderNoteFlushTlb(Adapter);
            return;
        }
        matched++;
        is_active = st->SharedContext != 0u ? (v == st->ActiveSlot) : TRUE;
        if (is_active)
        {
            active_matched++;
            active_ctx = vm->Context;
            if (vm->LastPteChangeSeq > vm->LastTlbFlushSeq)
                dirty = TRUE;
        }
    }
    if (matched == 0u ||
        (st->ActiveSlot != 0u && st->ActiveRoot == RootPhysical && active_matched == 0u))
    {
        AgxwG17RenderNoteFlushTlb(Adapter);
        return;
    }
    if (active_matched == 0u || !dirty)
    {
        KeMemoryBarrier();
        return;
    }
    if (st->SharedContext != 0u && active_matched == 1u && active_ctx != 0u)
        AgxwG17RenderFlushAsidLocked(Adapter, active_ctx);
    else
        AgxwG17RenderNoteFlushTlb(Adapter);
}

/* ---- Dynamic UMA shadow slabs (BuildPagingBuffer, DeviceLock held, PASSIVE) --------- */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderLeaseShadowPageEx(
    PAGXW_ADAPTER Adapter,
    const uint64_t SourcePa[NTASI_AGX_BO_SHADOW_MAX_SUBPAGES],
    BOOLEAN Shared,
    uint64_t *Physical,
    PVOID *CpuAddress,
    BOOLEAN *ExistingOut)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    AGXW_G17_UMA_CHUNK *chunk = NULL;
    AGXW_G17_UMA_SLAB *slab;
    ULONG cpuBucket;
    BOOLEAN trackShared = Shared && SourcePa != NULL && SourcePa[0] != 0u;

    if (Physical != NULL)
        *Physical = 0u;
    if (CpuAddress != NULL)
        *CpuAddress = NULL;
    if (ExistingOut != NULL)
        *ExistingOut = FALSE;
    if (st == NULL || Physical == NULL || CpuAddress == NULL ||
        st->UmaCpuBuckets == NULL || st->UmaSharedBuckets == NULL ||
        KeGetCurrentIrql() > APC_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    if (trackShared)
    {
        ULONG sBucket = AgxwG17rUmaSharedBucket(SourcePa[0]);
        for (slab = st->UmaSharedBuckets[sBucket]; slab != NULL; slab = slab->SharedNext)
        {
            if (slab->SourcePa[0] == SourcePa[0] &&
                slab->SourcePa[1] == SourcePa[1] &&
                slab->SourcePa[2] == SourcePa[2] &&
                slab->SourcePa[3] == SourcePa[3])
            {
                slab->RefCount++;
                (VOID)InterlockedIncrement(&st->UmaSharedHits);
                (VOID)InterlockedExchange(&st->JournalDirty, 1);
                *Physical = slab->Physical;
                *CpuAddress = slab->AlignedCpu;
                if (ExistingOut != NULL)
                    *ExistingOut = TRUE;
                return STATUS_SUCCESS;
            }
        }
    }

    if (IsListEmpty(&st->UmaPartialChunks) && IsListEmpty(&st->UmaEmptyChunks) &&
        st->UmaRetireHead != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL)
        AgxwG17RenderDrainRetiredUmaSlabsLocked(Adapter, TRUE);

    if (!IsListEmpty(&st->UmaPartialChunks))
    {
        chunk = CONTAINING_RECORD(st->UmaPartialChunks.Flink, AGXW_G17_UMA_CHUNK, PoolLink);
    }
    else if (!IsListEmpty(&st->UmaEmptyChunks))
    {
        PLIST_ENTRY entry = RemoveHeadList(&st->UmaEmptyChunks);
        chunk = CONTAINING_RECORD(entry, AGXW_G17_UMA_CHUNK, PoolLink);
        chunk->OnPoolList = FALSE;
        if (st->UmaFreeCount >= chunk->SlabCount)
            st->UmaFreeCount -= chunk->SlabCount;
        else
            st->UmaFreeCount = 0u;
        if (chunk->SlabCount > 1u)
        {
            InsertHeadList(&st->UmaPartialChunks, &chunk->PoolLink);
            chunk->OnPoolList = TRUE;
        }
    }
    else if (st->UmaDeferredFreeHead != NULL)
    {
        chunk = st->UmaDeferredFreeHead;
        st->UmaDeferredFreeHead = (AGXW_G17_UMA_CHUNK *)chunk->PoolLink.Flink;
        chunk->PoolLink.Flink = NULL;
        chunk->PoolLink.Blink = NULL;
        chunk->OnPoolList = FALSE;
        AgxwG17rUmaAccountChunkAddedLocked(st, chunk->SlabCount);
        if (chunk->SlabCount > 1u)
        {
            InsertHeadList(&st->UmaPartialChunks, &chunk->PoolLink);
            chunk->OnPoolList = TRUE;
        }
    }
    else
    {
        NTSTATUS allocStatus = STATUS_INSUFFICIENT_RESOURCES;
        chunk = AgxwG17rUmaAllocateChunkLocked(st, &allocStatus);
        if (chunk == NULL)
            return allocStatus;
        if (chunk->SlabCount > 1u)
        {
            InsertHeadList(&st->UmaPartialChunks, &chunk->PoolLink);
            chunk->OnPoolList = TRUE;
        }
    }

    slab = chunk->FreeHead;
    if (slab == NULL)
        return STATUS_DRIVER_INTERNAL_ERROR;
    chunk->FreeHead = slab->RetireNext;
    slab->RetireNext = NULL;
    chunk->InUseCount++;
    {
        LONG availAfter = InterlockedDecrement(&st->UmaAvailSlabs);
        LONG retNow = InterlockedCompareExchange(&st->UmaRetirePending, 0, 0);
        LONG liveNow = InterlockedCompareExchange(&st->UmaSlabsLive, 0, 0);
        LONG haveNow = (availAfter > 0 ? availAfter : 0) + (retNow > 0 ? retNow : 0);
        LONG inUseNow = (liveNow > haveNow) ? (liveNow - haveNow) : 0L;
        if (haveNow < (LONG)AGXW_G17R_UMA_PREWARM_LOW &&
            InterlockedCompareExchange(&st->UmaPrewarmRunning, 0, 0) != 0 &&
            InterlockedCompareExchange(&st->UmaPrewarmStop, 0, 0) == 0 &&
            InterlockedCompareExchange(&st->PowerSuspended, 0, 0) == 0 &&
            inUseNow >= AGXW_G17R_UMA_PREWARM_ACTIVATE_LIVE &&
            InterlockedCompareExchange(&st->UmaPrewarmArmed, 1, 0) == 0)
        {
            (VOID)KeSetEvent(&st->UmaPrewarmEvent, IO_NO_INCREMENT, FALSE);
        }
    }
    if (chunk->InUseCount >= chunk->SlabCount && chunk->OnPoolList)
    {
        RemoveEntryList(&chunk->PoolLink);
        chunk->OnPoolList = FALSE;
    }

    if (!slab->PreZeroed)
    {
        RtlZeroMemory(slab->AlignedCpu, AGXW_G17R_PAGE);
        if (!AgxwSkipDirectFlush(st->Adapter))
            AgxwCleanInvalDcachePoc(slab->AlignedCpu, AGXW_G17R_PAGE);
        else
            KeMemoryBarrier();
    }
    slab->PreZeroed = FALSE;
    slab->CpuNext = NULL;
    slab->SharedNext = NULL;
    slab->RefCount = 1;
    slab->Shared = trackShared;
    if (trackShared)
    {
        ULONG sBucket = AgxwG17rUmaSharedBucket(SourcePa[0]);
        for (SIZE_T i = 0u; i < NTASI_AGX_BO_SHADOW_MAX_SUBPAGES; i++)
            slab->SourcePa[i] = SourcePa[i];
        slab->SharedNext = st->UmaSharedBuckets[sBucket];
        st->UmaSharedBuckets[sBucket] = slab;
    }
    else
    {
        RtlZeroMemory(slab->SourcePa, sizeof(slab->SourcePa));
    }
    cpuBucket = AgxwG17rUmaCpuBucket(slab->AlignedCpu);
    slab->CpuNext = st->UmaCpuBuckets[cpuBucket];
    st->UmaCpuBuckets[cpuBucket] = slab;
    (VOID)InterlockedIncrement(&st->UmaSlabsLeased);

    *Physical = slab->Physical;
    *CpuAddress = slab->AlignedCpu;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwG17RenderLeaseShadowPage(PAGXW_ADAPTER Adapter, uint64_t *Physical,
                                      PVOID *CpuAddress)
{
    return AgxwG17RenderLeaseShadowPageEx(Adapter, NULL, FALSE, Physical, CpuAddress, NULL);
}

_Use_decl_annotations_
VOID AgxwG17RenderShadowReleasedEx(PAGXW_ADAPTER Adapter, PVOID CpuAddress, BOOLEAN Immediate)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG cpuBucket;
    AGXW_G17_UMA_SLAB **link;
    AGXW_G17_UMA_SLAB *slab;

    if (st == NULL || CpuAddress == NULL || st->UmaCpuBuckets == NULL)
        return;
    cpuBucket = AgxwG17rUmaCpuBucket(CpuAddress);
    link = &st->UmaCpuBuckets[cpuBucket];
    while (*link != NULL && (*link)->AlignedCpu != CpuAddress)
        link = &(*link)->CpuNext;
    slab = *link;
    if (slab == NULL)
        return;
    if (--slab->RefCount > 0)
        return;

    *link = slab->CpuNext;
    slab->CpuNext = NULL;
    if (slab->Shared && st->UmaSharedBuckets != NULL)
    {
        ULONG sBucket = AgxwG17rUmaSharedBucket(slab->SourcePa[0]);
        AGXW_G17_UMA_SLAB **slink = &st->UmaSharedBuckets[sBucket];
        while (*slink != NULL && *slink != slab)
            slink = &(*slink)->SharedNext;
        if (*slink == slab)
            *slink = slab->SharedNext;
        slab->SharedNext = NULL;
    }

    if (Immediate && KeGetCurrentIrql() <= APC_LEVEL)
    {
        AgxwG17rUmaReturnSlabToChunkLocked(Adapter, st, slab);
    }
    else
    {
        slab->RetireNext = st->UmaRetireHead;
        st->UmaRetireHead = slab;
        (VOID)InterlockedIncrement(&st->UmaRetirePending);
    }
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
}

_Use_decl_annotations_
VOID AgxwG17RenderShadowReleased(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG live;

    if (st == NULL)
        return;
    do
    {
        live = InterlockedCompareExchange(&st->ShadowLive, 0, 0);
        if (live <= 0)
            return;
    } while (InterlockedCompareExchange(&st->ShadowLive, live - 1, live) != live);
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
}

BOOLEAN AgxwG17RenderHasLiveShadowSlabs(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL)
        return FALSE;
    return InterlockedCompareExchange(&Adapter->AllocationNonPrimaryShadowBoundPages, 0, 0) > 0 ||
           InterlockedCompareExchange(&st->ShadowLive, 0, 0) > 0;
}

BOOLEAN AgxwG17RenderM5ForceWcLocal(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    if (st != NULL && st->Boot != NULL)
        return agxw_g17_profile_is_m5_graph(st->Boot->profile) &&
               !st->M5AllowCachedAperture;
    return FALSE;
}

/* ---- Submit (SubmitCommandVirtual, DeviceLock held, PASSIVE) ------------------------- */

_Use_decl_annotations_
NTSTATUS AgxwG17RenderResolveContextLocked(PAGXW_ADAPTER Adapter, HANDLE hContext,
                                           PAGXW_CONTEXT *Context, uint32_t *VmId)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    struct agxw_context_slot slot;

    if (Context != NULL)
        *Context = NULL;
    if (VmId != NULL)
        *VmId = 0;
    if (Adapter == NULL || Context == NULL || VmId == NULL || context == NULL ||
        context->Magic != AGXW_CONTEXT_MAGIC || context->Adapter != Adapter ||
        context->Device == NULL || context->SystemContext || context->InternalContext ||
        context->Device->Magic != AGXW_DEVICE_MAGIC || context->Device->Adapter != Adapter ||
        context->ContextId == 0u || context->Generation == 0u ||
        context->Device->VmId == 0u || context->Device->VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_HANDLE;
    if (!Adapter->ContextBackendInstalled || Adapter->Stopping || !Adapter->Started)
        return STATUS_DEVICE_NOT_READY;
    if (agxw_context_lookup(&Adapter->ContextTable, context->ContextId, context->Generation,
                            &slot) != AGXW_CONTEXT_OK ||
        slot.description.vm_id != context->Device->VmId ||
        (slot.description.private_flags & AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u ||
        slot.backend_cookie != context->ContextId)
        return STATUS_INVALID_HANDLE;
    *Context = context;
    *VmId = context->Device->VmId;
    return STATUS_SUCCESS;
}

/* DeviceLock held, after every push and pop of the fence ring. */
static VOID AgxwG17rSyncOutstanding(AGXW_G17R_STATE *St)
{
    const struct agxw_vm_g17_fence *head =
        St->Fences.count != 0u ? &St->Fences.entries[St->Fences.head] : NULL;

    (VOID)InterlockedExchange64(&St->FenceSnapshot,
                                (LONG64)agxw_vm_g17_fence_snapshot(&St->Fences));
    (VOID)InterlockedExchange(&St->Outstanding, (LONG)St->Fences.count);
    AgxwG17rSyncHeadNotifyLocked(St);
    /* A9: the stall clock of a head starts when it becomes the head. */
    agxw_g17_stall_follow(&St->Stall, head != NULL, head != NULL ? head->fence : 0u,
                          head != NULL ? head->slot : 0u, KeQueryInterruptTime());
}

/* Boot 2 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md L1-L16):
 * a lost session's stop. DeviceLock held. Every exit that loses the session
 * runs it before it drops or reports any fence the session held, and before
 * Lost is set (AgxwG17rDropOutstanding, AgxwG17rLose). After a loss a reset
 * reports success at once (AgxwG17RenderTimeout) and a FAULTED fence starts
 * one, so Windows takes back the memory of every dropped or faulted packet:
 * the GPU must be off first.
 *   1. The session faulted (agxw_g17_boot_fault: the first failure recorded
 *      is kept, both firmware CPUs asked to stop), unless it already is.
 *   2. The GPU off (AgxwG17SessionGpuOffLocked): the firmware stopped on both
 *      roles, confirmed by the retained stop's readback (CPU_CONTROL & 0x30
 *      clear and CPU_STATUS & 0x23 == 0x22 on each, every 1 ms for up to
 *      2.5 s), then GFX and GPX power-gated, each confirmed by PS_ACTUAL; the
 *      adapter dead until reboot (G17GpuOff). A stopped firmware alone is not
 *      enough: work already kicked to the hardware can outlive it.
 * A session whose firmware never started has nothing to stop. An off that
 * cannot be confirmed (a role never reads stopped, a domain never reads OFF,
 * or not PASSIVE) stops the system here, after the journal line, with
 * nothing dropped or reported: anything else would hand Windows memory the
 * GPU may still write. Journal: SERVICE / LOST, status the off's, where the
 * step, detail Tag << 32 | Result (confirmed) or the last values read. */
typedef struct _AGXW_G17R_HALT_CH1 {
    uint32_t role;
    uint32_t ordinal;
    uint8_t raw[AGXW_G17_REPORT_BYTES];
} AGXW_G17R_HALT_CH1;

typedef struct _AGXW_G17R_HALT_SNAPSHOT {
    uint32_t magic; /* 'G7SH' = 0x48533747 */
    uint32_t version;
    int32_t result;
    uint32_t tag;
    uint32_t step;
    uint32_t reserved0;
    uint64_t last;
    int32_t boot_status;
    uint32_t boot_failed_stage;
    uint64_t boot_detail;
    uint32_t boot_recovery_events;
    uint32_t boot_reports_drained;
    uint32_t role_crashed[2];
    uint32_t role_unexpected[2];
    uint64_t role_last_unexpected[2];
    uint32_t ch0_seen;
    uint32_t first_recovery;
    uint32_t rec_role;
    uint32_t rec_ordinal;
    uint32_t rec_slot;
    uint32_t ch1_seen;
    uint8_t rec_raw[AGXW_G17_REPORT_BYTES];
    uint32_t job_failed_stage;
    int32_t job_status;
    uint64_t job_detail;
    uint32_t job_generation;
    uint32_t job_submitted_generation;
    uint32_t job_inflight_count;
    uint32_t job_active_target_slot;
    uint32_t job_target_cache_count;
    uint32_t job_width;
    uint32_t job_height;
    uint32_t job_layers;
    uint64_t job_utile_config;
    uint64_t job_tib_blocks;
    uint64_t job_encoder;
    uint64_t job_tilemap;
    uint64_t job_tpc;
    uint64_t job_deflake_3;
    uint64_t job_depth_buffer;
    uint64_t job_stencil_buffer;
    uint32_t job_outer_head;
    uint32_t st_inflight_slot;
    uint32_t st_active_slot;
    uint32_t st_shared_job_owner;
    uint32_t st_pipeline_hits;
    uint32_t st_target_cache_hits;
    uint32_t st_target_cache_misses;
    uint32_t st_target_geom_switches;
    uint32_t st_handoff_switches;
    uint32_t vm_inflight_count;
    uint32_t inflight_gen[AGXW_G17_JOB_MAX_INFLIGHT];
    uint32_t inflight_fence[AGXW_G17_JOB_MAX_INFLIGHT];
    uint32_t inflight_tslot[AGXW_G17_JOB_MAX_INFLIGHT];
    uint32_t last_gen[4];
    int32_t last_gen_status[4];
    uint32_t last_gen_polls[4];
    uint32_t last_gen_tib[4];
    uint64_t last_gen_draw_cnt[4];
    uint64_t last_gen_done_cnt[4];
    /* v2 postmortem & firmware trace context */
    uint32_t final_outer[3];
    uint32_t final_inner[6];
    uint32_t final_progress[5];
    uint32_t final_scheduler[2];
    uint64_t final_job_list[2];
    uint64_t final_signalled[2];
    uint64_t pm_draw_counter;
    uint64_t pm_failure_counter;
    uint32_t pm_taken;
    uint32_t ch1_kept;
    int32_t pm_view_status[AGXW_G17_JOB_VIEWS];
    uint8_t pm_recovery[0x80];
    uint8_t pm_classifier[0x80];
    uint8_t pm_timestamps[0x20];
    uint8_t pm_ta_status[0x40];
    uint8_t pm_event_state[0x40];
    uint8_t pm_event_ring0[0x80];
    AGXW_G17R_HALT_CH1 ch1_tail[16];
} AGXW_G17R_HALT_SNAPSHOT;

static volatile const AGXW_G17R_HALT_SNAPSHOT *g_AgxwLastHaltSnapPtr;

static VOID AgxwG17rHaltLocked(AGXW_G17R_STATE *St, LONG Result, ULONG Tag)
{
    ULONG step = 0u;
    ULONG64 last = 0u;
    NTSTATUS status;
    AGXW_G17R_HALT_SNAPSHOT snap;

    if (InterlockedCompareExchange(&St->Adapter->G17GpuOff, 0, 0) != 0)
        return;
    if (St->Boot == NULL || !St->Boot->attempted || St->Boot->trace.cpu_started_mask == 0u)
        return;
    if (!St->Boot->faulted)
        agxw_g17_boot_fault(St->Boot,
                            Result < 0 && Result >= -64 ? (int)Result : AGXW_G17_JOB_ERR_STATE,
                            ((uint64_t)Tag << 32) | (ULONG)Result);
    status = AgxwG17SessionGpuOffLocked(St->Adapter, &step, &last);
    AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_LOST, status, step,
                   NT_SUCCESS(status) ? ((ULONGLONG)Tag << 32) | (ULONG)Result : last);
    if (NT_SUCCESS(status))
        return;
    /* Preserve full firmware/job fault evidence on the crashing thread's stack
     * so Windows small minidumps always capture the exact recovery record. */
    RtlZeroMemory(&snap, sizeof(snap));
    snap.magic = 0x48533747u; /* 'G7SH' */
    snap.version = 2u;
    snap.result = Result;
    snap.tag = Tag;
    snap.step = step;
    snap.last = last;
    if (St->Boot != NULL)
    {
        const struct agxw_g17_boot *b = St->Boot;
        snap.boot_status = b->trace.status;
        snap.boot_failed_stage = b->trace.failed_stage;
        snap.boot_detail = b->trace.detail;
        snap.boot_recovery_events = b->trace.recovery_events;
        snap.boot_reports_drained = b->trace.reports_drained;
        for (uint32_t r = 0u; r < AGXW_G17_ROLES; r++)
        {
            snap.role_crashed[r] = b->roles[r].crashed;
            snap.role_unexpected[r] = b->trace.role[r].unexpected;
            snap.role_last_unexpected[r] = b->trace.role[r].last_unexpected;
        }
        snap.ch0_seen = b->report_log.channel0_seen;
        snap.first_recovery = b->report_log.first_recovery;
        snap.ch1_seen = b->report_log.channel1_seen;
        snap.ch1_kept = b->report_log.channel1_kept;
        if (b->report_log.first_recovery < AGXW_G17_REPORT_LOG_CHANNEL0)
        {
            const struct agxw_g17_report_entry *re =
                &b->report_log.channel0[b->report_log.first_recovery];
            snap.rec_role = re->role;
            snap.rec_ordinal = re->ordinal;
            snap.rec_slot = re->slot;
            RtlCopyMemory(snap.rec_raw, re->raw, sizeof(snap.rec_raw));
        }
        {
            uint32_t kept = b->report_log.channel1_kept;
            uint32_t count = kept < 16u ? kept : 16u;
            uint32_t start = kept - count;
            for (uint32_t i = 0u; i < count; i++)
            {
                const struct agxw_g17_report_entry *e =
                    &b->report_log.channel1[(start + i) % AGXW_G17_REPORT_LOG_CHANNEL1];
                snap.ch1_tail[i].role = e->role;
                snap.ch1_tail[i].ordinal = e->ordinal;
                RtlCopyMemory(snap.ch1_tail[i].raw, e->raw, sizeof(snap.ch1_tail[i].raw));
            }
        }
    }
    {
        const struct agxw_g17_job *job = St->SharedJob;
        ULONG ownerSlot = St->SharedJobOwner;
        if (job == NULL && St->InflightSlot > 0u && St->InflightSlot < AGXW_G17R_SLOTS)
        {
            job = St->Vm[St->InflightSlot].Job;
            ownerSlot = St->InflightSlot;
        }
        if (ownerSlot > 0u && ownerSlot < AGXW_G17R_SLOTS)
        {
            const AGXW_G17R_VM *ovm = &St->Vm[ownerSlot];
            snap.vm_inflight_count = ovm->InflightCount;
            for (uint32_t k = 0u; k < ovm->InflightCount && k < AGXW_G17_JOB_MAX_INFLIGHT; k++)
            {
                const uint32_t idx = (ovm->InflightHead + k) & (AGXW_G17R_MAX_INFLIGHT - 1u);
                snap.inflight_gen[k] = ovm->InflightSlots[idx].Generation;
                snap.inflight_fence[k] = ovm->InflightSlots[idx].Fence;
                snap.inflight_tslot[k] = ovm->InflightSlots[idx].Compute ? 1u : 0u;
            }
        }
        if (job != NULL)
        {
            snap.job_failed_stage = job->trace.failed_stage;
            snap.job_status = job->trace.status;
            snap.job_detail = job->trace.detail;
            snap.job_generation = job->generation;
            snap.job_submitted_generation = job->submitted_generation;
            snap.job_inflight_count = job->inflight_count;
            snap.job_active_target_slot = job->active_target_slot;
            snap.job_target_cache_count = job->target_cache_count;
            snap.job_width = job->parameters.width;
            snap.job_height = job->parameters.height;
            snap.job_layers = job->parameters.layers;
            snap.job_utile_config = job->parameters.utile_config;
            snap.job_tib_blocks = job->parameters.tib_blocks;
            snap.job_encoder = job->parameters.encoder;
            snap.job_tilemap = job->parameters.tilemap;
            snap.job_tpc = job->parameters.tpc;
            snap.job_deflake_3 = job->parameters.deflake_3;
            snap.job_depth_buffer = job->parameters.depth_buffer;
            snap.job_stencil_buffer = job->parameters.stencil_buffer;
            snap.job_outer_head = job->outer_head;
            RtlCopyMemory(snap.final_outer, job->trace.outer[AGXW_G17_JOB_SNAP_FINAL],
                          sizeof(snap.final_outer));
            RtlCopyMemory(snap.final_inner, job->trace.inner[AGXW_G17_JOB_SNAP_FINAL],
                          sizeof(snap.final_inner));
            RtlCopyMemory(snap.final_progress, job->trace.progress[AGXW_G17_JOB_SNAP_FINAL],
                          sizeof(snap.final_progress));
            RtlCopyMemory(snap.final_scheduler, job->trace.scheduler, sizeof(snap.final_scheduler));
            RtlCopyMemory(snap.final_job_list, job->trace.job_list, sizeof(snap.final_job_list));
            RtlCopyMemory(snap.final_signalled, job->trace.signalled, sizeof(snap.final_signalled));
            snap.pm_taken = job->postmortem.taken;
            snap.pm_draw_counter = job->postmortem.draw_counter;
            snap.pm_failure_counter = job->postmortem.failure_counter;
            RtlCopyMemory(snap.pm_view_status, job->postmortem.view_status,
                          sizeof(snap.pm_view_status));
            RtlCopyMemory(snap.pm_recovery, job->postmortem.recovery, sizeof(snap.pm_recovery));
            RtlCopyMemory(snap.pm_classifier, job->postmortem.classifier, sizeof(snap.pm_classifier));
            RtlCopyMemory(snap.pm_timestamps, job->postmortem.timestamps, sizeof(snap.pm_timestamps));
            RtlCopyMemory(snap.pm_ta_status, job->postmortem.ta_status, sizeof(snap.pm_ta_status));
            RtlCopyMemory(snap.pm_event_state, job->postmortem.event_state,
                          sizeof(snap.pm_event_state));
            RtlCopyMemory(snap.pm_event_ring0, job->postmortem.event_ring[0],
                          sizeof(snap.pm_event_ring0));
            {
                uint32_t base = job->submitted_generation != 0u ? job->submitted_generation : job->generation;
                for (uint32_t k = 0u; k < 4u; k++)
                {
                    if (base > k)
                    {
                        const struct agxw_g17_job_generation *gr =
                            agxw_g17_job_generation_record(job, base - k);
                        if (gr != NULL)
                        {
                            snap.last_gen[k] = gr->generation;
                            snap.last_gen_status[k] = gr->status;
                            snap.last_gen_polls[k] = gr->polls;
                            snap.last_gen_tib[k] = gr->tib_blocks;
                            snap.last_gen_draw_cnt[k] = gr->draw_counter;
                            snap.last_gen_done_cnt[k] = gr->done_counter;
                        }
                    }
                }
            }
        }
    }
    snap.st_inflight_slot = St->InflightSlot;
    snap.st_active_slot = St->ActiveSlot;
    snap.st_shared_job_owner = St->SharedJobOwner;
    snap.st_pipeline_hits = (uint32_t)InterlockedCompareExchange(&St->PipelineHits, 0, 0);
    snap.st_target_cache_hits = (uint32_t)InterlockedCompareExchange(&St->TargetCacheHits, 0, 0);
    snap.st_target_cache_misses = (uint32_t)InterlockedCompareExchange(&St->TargetCacheMisses, 0, 0);
    snap.st_target_geom_switches = (uint32_t)InterlockedCompareExchange(&St->TargetGeomSwitches, 0, 0);
    snap.st_handoff_switches = (uint32_t)InterlockedCompareExchange(&St->HandOffSwitches, 0, 0);
    g_AgxwLastHaltSnapPtr = &snap;
    KeMemoryBarrier();
    KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)St->Adapter, AGXW_G17R_HALT_BUGCHECK, step,
                 (ULONG_PTR)last);
}

/* After a loss: nothing still queued or running is ever reported, except the
 * fence the failure belongs to (already FAULTED). Every pending queue is
 * emptied the same way, live and retained. Boot 2: only once the GPU is off
 * (AgxwG17rHaltLocked; at once when it already is). */
static VOID AgxwG17rDropOutstanding(AGXW_G17R_STATE *St)
{
    AgxwG17rHaltLocked(St, AGXW_G17_JOB_ERR_STATE, AGXW_G17R_HALT_DROP);
    (VOID)agxw_vm_g17_fence_drop(&St->Fences, AGXW_VM_G17_ALL_SLOTS);
    if (St->PendingQueue != NULL)
    {
        for (ULONG p = 0; p < AGXW_G17R_PENDING_GLOBAL; p++)
            AgxwPrimaryWritesQuarantineLocked(St->Adapter, &St->PendingQueue[p].PrimaryWrites);
    }
    St->InflightSlot = 0u;
    St->LastPublishedSlot = 0u;
    St->PendingHead = 0u;
    St->PendingCount = 0u;
    AgxwG17rHelperHoldEndLocked(St);
    (VOID)InterlockedExchange(&St->FastPollNeeded, 0);
    AgxwG17rSyncHeadNotifyLocked(St);
    (VOID)KeSetEvent(&St->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
    (VOID)KeSetEvent(&St->IrqProgressEvent, IO_NO_INCREMENT, FALSE);
    for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
    {
        for (ULONG k = 0; k < AGXW_G17R_MAX_INFLIGHT; k++)
            AgxwPrimaryWritesQuarantineLocked(St->Adapter,
                                              &St->Vm[v].InflightSlots[k].PrimaryWrites);
        RtlZeroMemory(St->Vm[v].InflightSlots, sizeof(St->Vm[v].InflightSlots));
        St->Vm[v].InflightHead = 0u;
        St->Vm[v].InflightTail = 0u;
        St->Vm[v].InflightCount = 0u;
        St->Vm[v].AliasInflightCount = 0u;
        AgxwG17rVmSyncHead(&St->Vm[v]);
        if (St->Vm[v].Pending != NULL)
            for (ULONG p = 0; p < AGXW_G17R_PENDING; p++)
                AgxwPrimaryWritesQuarantineLocked(St->Adapter,
                    &St->Vm[v].Pending[p].PrimaryWrites);
        St->Vm[v].PendingCount = 0;
        St->Vm[v].PendingHead = 0;
    }
    AgxwDetachSourceAliasesOnResetLocked(St->Adapter, TRUE, 0u);
    AgxwG17rReportWorkEndLocked(St);
}

static VOID AgxwG17rCaptureFaultVdmLocked(PAGXW_ADAPTER Adapter, struct agxw_g17_job *Job,
                                         BOOLEAN Force)
{
    uint64_t enc;
    uint32_t done = 0u;
    uint64_t pte0 = 0u;
    uint64_t pa0 = 0u;
    uint32_t hdr[6];

    if (Job == NULL || (!Job->faulted && !Force) || Job->vm == NULL ||
        Job->ops.read_physical == NULL || Job->parameters.encoder == 0u ||
        KeGetCurrentIrql() > APC_LEVEL)
        return;
    enc = Job->parameters.encoder;
    RtlZeroMemory(Job->word_scan_buf, 4096u);
    while (done < 1000u)
    {
        uint64_t at = enc + done;
        uint64_t page = at & ~((uint64_t)AGXW_G17R_PAGE - 1u);
        uint32_t pageOff = (uint32_t)(at - page);
        uint32_t chunk = (uint32_t)AGXW_G17R_PAGE - pageOff;
        uint64_t pa = 0u, pte = 0u;

        if (chunk > 1000u - done)
            chunk = 1000u - done;
        if (agxw_kernel_uat_translate(Job->vm, page, &pa, &pte) != 0)
        {
            if (done == 0u)
                pte0 = UINT64_C(0xdead0001);
            break;
        }
        if (done == 0u)
        {
            pte0 = pte;
            pa0 = pa & ~((uint64_t)AGXW_G17R_PAGE - 1u);
        }
        if (Job->ops.read_physical(Job->ops.context,
                                   (pa & ~((uint64_t)AGXW_G17R_PAGE - 1u)) + pageOff,
                                   Job->word_scan_buf + 24u + done, chunk) != 0)
        {
            if (done == 0u)
                pte0 = UINT64_C(0xdead0002);
            break;
        }
        done += chunk;
    }
    hdr[0] = 0x4644564du; /* 'VDMF' */
    hdr[1] = done;
    hdr[2] = (uint32_t)(enc & 0xffffffffu);
    hdr[3] = (uint32_t)(enc >> 32);
    hdr[4] = (uint32_t)(pte0 & 0xffffffffu);
    hdr[5] = (uint32_t)(pte0 >> 32);
    RtlCopyMemory(Job->word_scan_buf, hdr, sizeof(hdr));
    if (Adapter != NULL && pa0 != 0u)
        AgxwCaptureFaultShadowMetaLocked(Adapter, pa0, (uint32_t)(enc & (AGXW_G17R_PAGE - 1u)),
                                         Job->word_scan_buf + 1024u);
    {
        /* Probe USC window base and secondary shader window in the faulting VM's
         * live UAT page tables at word_scan_buf+1984..2047. */
        uint64_t uat_probe[8];
        uint64_t usc_pa = 0u, usc_pte = 0u, rt_pa = 0u, rt_pte = 0u;
        const uint64_t probeBase =
            (Job->boot != NULL && Job->boot->config.is_g14_v27_2 != 0u)
                ? AGXW_J313_USC_EXEC_BASE
                : UINT64_C(0x10000000000);
        int usc_rc = agxw_kernel_uat_translate(Job->vm, probeBase, &usc_pa, &usc_pte);
        int rt_rc = agxw_kernel_uat_translate(Job->vm, probeBase + UINT64_C(0x10000000), &rt_pa,
                                              &rt_pte);
        uat_probe[0] = UINT64_C(0x50544155) | (((uint64_t)(uint32_t)usc_rc) << 32); /* 'UATP' + usc_rc */
        uat_probe[1] = Job->vm_ttb[0];
        uat_probe[2] = usc_pa;
        uat_probe[3] = usc_pte;
        uat_probe[4] = (uint64_t)(uint32_t)rt_rc;
        uat_probe[5] = rt_pa;
        uat_probe[6] = rt_pte;
        uat_probe[7] = Job->vm->ttbr[0];
        RtlCopyMemory(Job->word_scan_buf + 1984u, uat_probe, sizeof(uat_probe));
    }
    if (AgxwG17rIsV27Recoverable(Job->boot))
    {
        uint32_t tail_done = 0u;
        uint32_t cdm_len = 0u;
        uint8_t work_regs[576];
        uint32_t work_reg_count = 0u;

        AgxwG17rV27CopyXray(Job->boot, Job->word_scan_buf + 2048u, 784u);
        RtlZeroMemory(work_regs, sizeof(work_regs));
        work_reg_count = AgxwG17rV27CopyFaultWorkRegs(Job, work_regs, sizeof(work_regs),
                                                      &cdm_len);
        if (cdm_len > 0u && cdm_len <= 1000u)
        {
            /* Structured compute footer at 2832..4095 (1264 bytes):
             *   2832..2847: 'GEOM', geom_count, work_reg_count, cdm_len
             *   2848..3231: up to 8 indirect entries (48B each: off, pad, geom_va, g[3], l[3], prog_va)
             *   3232..3807: firmware-mutated work+0x20 register list (576B = 48 * 12B)
             *   3808..4095: first 288B of first indirect/direct dispatch Ioto program
             */
            uint8_t *foot = Job->word_scan_buf + 2832u;
            uint32_t geom_count = 0u;
            uint64_t first_ind_prog_va = 0u;
            uint64_t first_dir_prog_va = 0u;
            uint64_t first_prog_va = 0u;
            uint32_t scan_limit = done < cdm_len ? done : cdm_len;
            uint32_t off = 0u;

            while (off + 4u <= scan_limit)
            {
                uint32_t w0 = 0u;
                uint32_t tag;
                RtlCopyMemory(&w0, Job->word_scan_buf + 24u + off, 4u);
                tag = w0 >> 28;
                if (tag == 0x6u || tag == 0x2u)
                {
                    off += 4u;
                    continue;
                }
                if (tag == 0x1u && off + 24u <= scan_limit)
                {
                    uint32_t w[6];
                    uint64_t prog_va;
                    uint64_t geom_va;
                    RtlCopyMemory(w, Job->word_scan_buf + 24u + off, 24u);
                    prog_va = (((uint64_t)(w[1] >> 22) & 0x3ffu) << 38) | ((uint64_t)w[2] << 6);
                    geom_va = ((uint64_t)w[4] << 32) | (uint64_t)w[5];
                    if (first_ind_prog_va == 0u)
                        first_ind_prog_va = prog_va;
                    if (geom_count < 8u)
                    {
                        uint8_t *ent = foot + 16u + geom_count * 48u;
                        uint32_t gvals[6] = {0u, 0u, 0u, 0u, 0u, 0u};
                        uint64_t gpa = 0u, gpte = 0u;
                        uint64_t gpage = geom_va & ~((uint64_t)AGXW_G17R_PAGE - 1u);
                        uint32_t gpoff = (uint32_t)(geom_va - gpage);
                        if (geom_va != 0u && gpoff + 24u <= AGXW_G17R_PAGE &&
                            agxw_kernel_uat_translate(Job->vm, gpage, &gpa, &gpte) == 0)
                        {
                            (void)Job->ops.read_physical(
                                Job->ops.context,
                                (gpa & ~((uint64_t)AGXW_G17R_PAGE - 1u)) + gpoff,
                                gvals, 24u);
                        }
                        RtlCopyMemory(ent + 0u, &off, 4u);
                        RtlCopyMemory(ent + 4u, &w[1], 4u);
                        RtlCopyMemory(ent + 8u, &geom_va, 8u);
                        RtlCopyMemory(ent + 16u, gvals, 24u);
                        RtlCopyMemory(ent + 40u, &prog_va, 8u);
                        geom_count++;
                    }
                    off += 24u;
                    continue;
                }
                if (tag == 0x0u && off + 40u <= scan_limit)
                {
                    uint32_t w[4];
                    uint64_t prog_va;
                    RtlCopyMemory(w, Job->word_scan_buf + 24u + off, 16u);
                    prog_va = (((uint64_t)(w[1] >> 22) & 0x3ffu) << 38) | ((uint64_t)w[2] << 6);
                    if (first_dir_prog_va == 0u)
                        first_dir_prog_va = prog_va;
                    off += 40u;
                    continue;
                }
                off += 4u;
            }
            first_prog_va = first_ind_prog_va != 0u ? first_ind_prog_va : first_dir_prog_va;
            {
                uint32_t ghdr[4] = {0x4d4f4547u, geom_count, work_reg_count, cdm_len}; /* 'GEOM' */
                RtlCopyMemory(foot, ghdr, sizeof(ghdr));
            }
            RtlCopyMemory(foot + 400u, work_regs, sizeof(work_regs));
            if (first_prog_va != 0u)
            {
                uint32_t pdone = 0u;
                while (pdone < 288u)
                {
                    uint64_t at = first_prog_va + pdone;
                    uint64_t page = at & ~((uint64_t)AGXW_G17R_PAGE - 1u);
                    uint32_t poff = (uint32_t)(at - page);
                    uint32_t chunk = (uint32_t)AGXW_G17R_PAGE - poff;
                    uint64_t pa = 0u, pte = 0u;
                    if (chunk > 288u - pdone)
                        chunk = 288u - pdone;
                    if (agxw_kernel_uat_translate(Job->vm, page, &pa, &pte) != 0)
                        break;
                    if (Job->ops.read_physical(
                            Job->ops.context,
                            (pa & ~((uint64_t)AGXW_G17R_PAGE - 1u)) + poff,
                            foot + 976u + pdone, chunk) != 0)
                        break;
                    pdone += chunk;
                }
            }
            tail_done = 0x80000000u | cdm_len;
        }
        else
        {
            uint64_t sub_vdm_va = 0u;
            for (uint32_t off = 0u; off + 8u <= done; off += 4u)
            {
                uint32_t w0 = 0u, w1 = 0u;
                RtlCopyMemory(&w0, Job->word_scan_buf + 24u + off, 4u);
                RtlCopyMemory(&w1, Job->word_scan_buf + 24u + off + 4u, 4u);
                if ((w0 & 0xffffff00u) == 0x80000000u)
                {
                    uint64_t compact = (((uint64_t)(w0 & 0xffu)) << 32) | (uint64_t)w1;
                    if (compact != 0u && (compact & 3u) == 0u)
                    {
                        sub_vdm_va = UINT64_C(0x1000000000) + compact;
                        break;
                    }
                }
            }
            if (sub_vdm_va != 0u)
            {
                /* Capture linked sub-VDM stream ('SVDM' at +2832, 512B) plus first
                 * indirect draw args, VS Ioto, and last CDM stream ('IDRW' at +3344). */
                uint8_t *sbuf = Job->word_scan_buf + 2832u;
                uint32_t sdone = 0u;
                uint64_t spte0 = 0u;
                while (sdone < 488u)
                {
                    uint64_t at = sub_vdm_va + sdone;
                    uint64_t page = at & ~((uint64_t)AGXW_G17R_PAGE - 1u);
                    uint32_t poff = (uint32_t)(at - page);
                    uint32_t chunk = (uint32_t)AGXW_G17R_PAGE - poff;
                    uint64_t pa = 0u, pte = 0u;
                    if (chunk > 488u - sdone)
                        chunk = 488u - sdone;
                    if (agxw_kernel_uat_translate(Job->vm, page, &pa, &pte) != 0)
                    {
                        if (sdone == 0u)
                            spte0 = UINT64_C(0xdead0001);
                        break;
                    }
                    if (sdone == 0u)
                        spte0 = pte;
                    if (Job->ops.read_physical(
                            Job->ops.context,
                            (pa & ~((uint64_t)AGXW_G17R_PAGE - 1u)) + poff,
                            sbuf + 24u + sdone, chunk) != 0)
                    {
                        if (sdone == 0u)
                            spte0 = UINT64_C(0xdead0002);
                        break;
                    }
                    sdone += chunk;
                }
                {
                    uint32_t shdr[6];
                    shdr[0] = 0x4d445653u; /* 'SVDM' */
                    shdr[1] = sdone;
                    shdr[2] = (uint32_t)(sub_vdm_va & 0xffffffffu);
                    shdr[3] = (uint32_t)(sub_vdm_va >> 32);
                    shdr[4] = (uint32_t)(spte0 & 0xffffffffu);
                    shdr[5] = (uint32_t)(spte0 >> 32);
                    RtlCopyMemory(sbuf, shdr, sizeof(shdr));
                }
                {
                    /* Extract first VS Ioto prog_va (from 0x4000002e) and indirect arg VA
                     * from sub_vdm, plus last CDM VA from XRAY (+2048+24 = SGX+0x1a420). */
                    uint8_t *ibuf = Job->word_scan_buf + 3344u; /* 752B free to 4096 */
                    uint64_t vs_va = 0u, ind_va = 0u, cdm_va = 0u;
                    RtlCopyMemory(&cdm_va, Job->word_scan_buf + 2048u + 24u, 8u);
                    for (uint32_t off = 0u; off + 28u <= sdone; off += 4u)
                    {
                        uint32_t w0 = 0u;
                        RtlCopyMemory(&w0, sbuf + 24u + off, 4u);
                        if (vs_va == 0u && w0 == 0x4000002eu && off + 16u <= sdone)
                        {
                            uint32_t pw0 = 0u, pw1 = 0u;
                            RtlCopyMemory(&pw0, sbuf + 24u + off + 8u, 4u);
                            RtlCopyMemory(&pw1, sbuf + 24u + off + 12u, 4u);
                            vs_va = (((uint64_t)((pw0 >> 22) & 0x3ffu)) << 38) |
                                    (((uint64_t)pw1) << 6);
                        }
                        if (ind_va == 0u && (w0 & 0xe0000000u) == 0x60000000u &&
                            off + 24u <= sdone)
                        {
                            uint32_t hi = 0u, lo = 0u;
                            /* Indirect indexed: indirect VA at +16/+20; nonindexed at +4/+8. */
                            uint32_t i_off = (w0 & (1u << 17)) ? (off + 16u) : (off + 4u);
                            if (i_off + 8u <= sdone)
                            {
                                RtlCopyMemory(&hi, sbuf + 24u + i_off, 4u);
                                RtlCopyMemory(&lo, sbuf + 24u + i_off + 4u, 4u);
                                if ((hi & 0xffff0000u) == 0u && (lo & 3u) == 0u && (hi | lo) != 0u)
                                    ind_va = (((uint64_t)hi) << 32) | (uint64_t)lo;
                            }
                        }
                    }
                    {
                        uint32_t ihdr[8];
                        ihdr[0] = 0x57524449u; /* 'IDRW' */
                        ihdr[1] = 0u;
                        ihdr[2] = (uint32_t)(ind_va & 0xffffffffu);
                        ihdr[3] = (uint32_t)(ind_va >> 32);
                        ihdr[4] = (uint32_t)(vs_va & 0xffffffffu);
                        ihdr[5] = (uint32_t)(vs_va >> 32);
                        ihdr[6] = (uint32_t)(cdm_va & 0xffffffffu);
                        ihdr[7] = (uint32_t)(cdm_va >> 32);
                        RtlCopyMemory(ibuf, ihdr, sizeof(ihdr));
                    }
                    /* +32..+159: 128B indirect buffer, +160..+351: 192B VS Ioto, +352..+735: 384B CDM */
                    const uint64_t vas[3] = { ind_va, vs_va, cdm_va };
                    const uint32_t dst_offs[3] = { 32u, 160u, 352u };
                    const uint32_t lens[3] = { 128u, 192u, 384u };
                    for (uint32_t s = 0u; s < 3u; s++)
                    {
                        uint32_t rd = 0u;
                        if (vas[s] == 0u)
                            continue;
                        while (rd < lens[s])
                        {
                            uint64_t at = vas[s] + rd;
                            uint64_t page = at & ~((uint64_t)AGXW_G17R_PAGE - 1u);
                            uint32_t poff = (uint32_t)(at - page);
                            uint32_t chunk = (uint32_t)AGXW_G17R_PAGE - poff;
                            uint64_t pa = 0u, pte = 0u;
                            if (chunk > lens[s] - rd)
                                chunk = lens[s] - rd;
                            if (agxw_kernel_uat_translate(Job->vm, page, &pa, &pte) != 0)
                                break;
                            if (Job->ops.read_physical(
                                    Job->ops.context,
                                    (pa & ~((uint64_t)AGXW_G17R_PAGE - 1u)) + poff,
                                    ibuf + dst_offs[s] + rd, chunk) != 0)
                                break;
                            rd += chunk;
                        }
                    }
                }
                tail_done = 0x40000000u | sdone;
            }
            else
            {
                while (tail_done < 1264u)
                {
                    uint64_t at = enc + 1000u + tail_done;
                    uint64_t page = at & ~((uint64_t)AGXW_G17R_PAGE - 1u);
                    uint32_t pageOff = (uint32_t)(at - page);
                    uint32_t chunk = (uint32_t)AGXW_G17R_PAGE - pageOff;
                    uint64_t pa = 0u, pte = 0u;

                    if (chunk > 1264u - tail_done)
                        chunk = 1264u - tail_done;
                    if (agxw_kernel_uat_translate(Job->vm, page, &pa, &pte) != 0)
                        break;
                    if (Job->ops.read_physical(Job->ops.context,
                                               (pa & ~((uint64_t)AGXW_G17R_PAGE - 1u)) + pageOff,
                                               Job->word_scan_buf + 2832u + tail_done, chunk) != 0)
                        break;
                    tail_done += chunk;
                }
            }
        }
        RtlCopyMemory(Job->word_scan_buf + 2052u, &tail_done, sizeof(tail_done));
    }
}

/* Boot 2: Lost is set only once the GPU is off (AgxwG17rHaltLocked), so a
 * reset that reads it never reports success over a running GPU. */
static VOID AgxwG17rLose(AGXW_G17R_STATE *St, struct agxw_g17_job *Job, LONG Result)
{
    ULONG slot = St->InflightSlot != 0u ? St->InflightSlot : St->ActiveSlot;
    if (slot != 0u && slot < AGXW_G17R_SLOTS && St->Vm[slot].Process != NULL)
    {
        PAGXW_PROCESS proc = (PAGXW_PROCESS)St->Vm[slot].Process;
        if (proc->Magic == AGXW_PROCESS_MAGIC)
            (VOID)InterlockedCompareExchange(&St->FaultPid,
                                             (LONG)(ULONG_PTR)proc->OwnerProcessId, 0);
    }
    (VOID)InterlockedIncrement(&St->GlobalLoses);
    AgxwG17rCaptureFaultVdmLocked(St->Adapter, Job, FALSE);
    AgxwG17rHaltLocked(St, Result, AGXW_G17R_HALT_LOSE);
    (VOID)InterlockedExchange(&St->Lost, 1);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    AgxwG17rSchedulePersist(St, Job, Result);
}

/* ---- Containment: one process's failure must not lose the adapter -----------------
 *
 * Every client VM shares one job and one TTBAT slot, and AgxwG17rLose powers
 * the GPU off until reboot (there is no G17 engine reset: AgxwG17RenderTimeout
 * only confirms the GPU off). Before containment, four failures attributable
 * to one device reached it: a refused cross-VM drain or hand-off, a driver
 * object found unmapped in one VM after prepare, command N of a submit
 * refused after commands 0..N-1 were published, and a queued command refused
 * at publication. A broken VM also counted as "GPU may use this process's
 * memory" for ever (AgxwG17RenderProcessInflightLocked), so the next page-
 * table change of that process waited 11 s and then took the GPU off
 * (AgxwPagingWalkedIdleWaitLocked), and as "CPU access not ready" for the
 * whole adapter (AgxwG17RenderCpuAccessReadyLocked).
 *
 * Contained, the VM is broken (JobBroken): each later submit of it is refused
 * with the DDI's one legal rejection, so dxgkrnl puts that device, and only
 * it, in error. Nothing of it is in flight once its accepted work drained, so
 * a broken VM no longer counts as busy. The shared job goes on: a refusal
 * writes nothing to the firmware, and the next hand-off re-verifies every
 * driver object in the incoming VM.
 *
 * Still global (AgxwG17rLose), because nothing here can stop or recover the
 * shared job without the GPU off: a faulted job or session (firmware crash,
 * GPU fault, TA fault, retirement that cannot be proven), a TTBAT write the
 * hardware refused, a TDR, a device whose work does not drain at destroy, a
 * VidMm change that cut a driver mapping under work in flight, a driver
 * object of work already in flight found unmapped, and a refused command
 * whose submit's primary write set cannot be finished: work of it ran, and
 * its retirement is not proven or the set fails to validate or complete.
 * AgxwLegacyGlobalLose=1 restores the old behaviour everywhere. */
enum agxw_g17r_contain_site {
    AGXW_G17R_CONTAIN_HANDOFF = 1,    /* hand-off to the VM refused (TTBAT roots, rebind, objects) */
    AGXW_G17R_CONTAIN_OBJECTS = 2,    /* a new driver object not mapped in the VM after prepare */
    AGXW_G17R_CONTAIN_MULTI = 3,      /* command N of a submit refused after 0..N-1 published */
    AGXW_G17R_CONTAIN_DRAIN = 4,      /* a queued command refused at the cross-VM drain */
    AGXW_G17R_CONTAIN_REFILL = 5,     /* a queued command refused at the same-VM refill */
    AGXW_G17R_CONTAIN_VM_PENDING = 6, /* a queued command refused at the per-VM drain */
    AGXW_G17R_CONTAIN_HELPER_PAGE = 7 /* the shader helper page did not come back in time */
};

/* DeviceLock held: the session and the shared job are healthy, so a failure
 * can be confined to one VM. FALSE under AgxwLegacyGlobalLose. */
static BOOLEAN AgxwG17rContainableLocked(AGXW_G17R_STATE *St, const struct agxw_g17_job *Job)
{
    return !St->LegacyGlobalLose && St->Boot != NULL && St->Boot->running &&
           !St->Boot->faulted && (Job == NULL || !Job->faulted) &&
           (St->SharedJob == NULL || !St->SharedJob->faulted) &&
           InterlockedCompareExchange(&St->Lost, 0, 0) == 0 &&
           InterlockedCompareExchange(&St->TimeoutPending, 0, 0) == 0 &&
           (St->Adapter == NULL ||
            InterlockedCompareExchange(&St->Adapter->G17GpuOff, 0, 0) == 0);
}

/* DeviceLock held: break Vm (NULL: a queued command of a VM that is gone),
 * count, latch its process and journal once per VM. Dropped: an accepted
 * command will never run. */
static VOID AgxwG17rContainLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot, USHORT Ddi,
                                  ULONG Site, LONG Result, UINT Fence, BOOLEAN Dropped)
{
    if (Dropped)
        (VOID)InterlockedIncrement(&St->ContainedCommands);
    if (Vm == NULL)
        return;
    Vm->JobBroken = TRUE;
    if (Vm->ContainedNoted)
        return;
    Vm->ContainedNoted = TRUE;
    {
        const LONG count = InterlockedIncrement(&St->ContainedLoses);
        PAGXW_PROCESS proc = (PAGXW_PROCESS)Vm->Process;

        if (proc != NULL && proc->Magic == AGXW_PROCESS_MAGIC)
            (VOID)InterlockedExchange(&St->ContainedLastPid,
                                      (LONG)(ULONG_PTR)proc->OwnerProcessId);
        (VOID)InterlockedExchange(&St->ContainedLastSite, (LONG)((Site << 8) | (Slot & 0xffu)));
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_CONTAINED, Result,
                       AGXW_G17R_WHERE(Slot, Vm->Context, Site),
                       ((ULONGLONG)(ULONG)count << 32) | Fence);
    }
}

/* The newest generation of Vm in flight for Fence, or NULL. */
static AGXW_G17R_INFLIGHT_SLOT *AgxwG17rLastInflightOfFence(AGXW_G17R_VM *Vm, UINT Fence)
{
    if (Vm == NULL)
        return NULL;
    for (uint32_t i = Vm->InflightCount; i > 0u; i--)
    {
        const uint32_t idx = (Vm->InflightHead + i - 1u) & (AGXW_G17R_MAX_INFLIGHT - 1u);
        if (Vm->InflightSlots[idx].Fence == Fence)
            return &Vm->InflightSlots[idx];
    }
    return NULL;
}

/* DeviceLock held: the primary write set of the submit (Slot, Fence) that a
 * refused command belongs to. A submit has one set and only its final command
 * carries it: *Own when that is the refused command, else the entry of the
 * same submit still queued behind it (the global queue under a shared
 * context, else Vm's own). By reference, so that finishing the set clears the
 * one place that owns it. Only *Own on the chips whose drain drops the queue
 * of a broken VM (AgxwG17rIsV27Recoverable): the queued set is released
 * there, and a set that fails to finish here would lose the adapter. */
static AGXW_PRIMARY_WRITE_SET **AgxwG17rWritesOfFenceLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm,
                                                            ULONG Slot, UINT Fence,
                                                            AGXW_PRIMARY_WRITE_SET **Own)
{
    const BOOLEAN shared = St->SharedContext != 0u;
    const ULONG count =
        shared ? St->PendingCount : (Vm != NULL && Vm->Pending != NULL ? Vm->PendingCount : 0u);

    if (*Own != NULL || AgxwG17rIsV27Recoverable(St->Boot))
        return Own;
    for (ULONG i = 0u; i < count; i++)
    {
        AGXW_G17R_PENDING_SUBMIT *p =
            shared ? &St->PendingQueue[(St->PendingHead + i) % AGXW_G17R_PENDING_GLOBAL]
                   : &Vm->Pending[(Vm->PendingHead + i) % AGXW_G17R_PENDING];
        if (p->Slot == Slot && p->Fence == Fence && p->PrimaryWrites != NULL)
            return &p->PrimaryWrites;
    }
    return Own;
}

/* DeviceLock held, containment: finish the primary write set of the refused
 * command's submit (Slot, Fence), at its first refused command: the fence is
 * reported completed from there on, so a set left for the final command would
 * only be met after that report. Vm hosts the submit's work in flight; Own is
 * the refused command's own set.
 * - Some command of the fence still in flight: the set rides on its newest
 *   generation and completes when that retires, as a final command's would.
 * - Nothing of the fence ever reached the firmware (Ran FALSE): cancelled,
 *   as for a submit refused before publication.
 * - Otherwise all of it that ran has retired: with the job's retirement
 *   proven the set completes now, the step a final command's retirement takes.
 * A set not published yet is validated and published first. One that names a
 * standard primary was published with command 0, so this never copies the CPU
 * contents over what the GPU wrote.
 * FALSE when that fails: the set stays where it is and the caller loses the
 * adapter; a cancel would skip the shadow copy-out and a quarantine stops CPU
 * access adapter-wide. */
static BOOLEAN AgxwG17rContainWritesLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                           UINT Fence, BOOLEAN Ran, AGXW_PRIMARY_WRITE_SET **Own)
{
    AGXW_PRIMARY_WRITE_SET **set = AgxwG17rWritesOfFenceLocked(St, Vm, Slot, Fence, Own);
    AGXW_G17R_INFLIGHT_SLOT *last;

    if (*set == NULL)
        return TRUE;
    last = AgxwG17rLastInflightOfFence(Vm, Fence);
    if (last == NULL && !Ran)
    {
        if (AgxwPrimaryWritesPublished(*set))
            return FALSE;
        AgxwPrimaryWritesCancelLocked(St->Adapter, set);
        return TRUE;
    }
    if (last != NULL)
    {
        if (last->PrimaryWrites != NULL)
            return FALSE;
    }
    else if (Vm == NULL || Vm->InflightCount != 0u ||
             !agxw_g17_job_retirement_proven(St->SharedContext != 0u ? St->SharedJob : Vm->Job))
        return FALSE;
    if (!AgxwPrimaryWritesPublished(*set))
    {
        if (!NT_SUCCESS(AgxwPrimaryWritesValidateLocked(St->Adapter, *set, TRUE)))
            return FALSE;
        AgxwPrimaryWritesPublishedLocked(*set);
    }
    if (last == NULL)
        return NT_SUCCESS(AgxwPrimaryWritesCompleteLocked(St->Adapter, set));
    last->PrimaryWrites = *set;
    *set = NULL;
    return TRUE;
}

/* DeviceLock held, containment: accepted fence Fence of Slot loses its
 * remaining commands. It is reported completed (never as a fault, which
 * resets the adapter) only once the GPU is done with every command of it
 * that ran: the newest of them in flight becomes its final generation;
 * with none in flight, at once. */
static VOID AgxwG17rAbandonFenceLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                       UINT Fence)
{
    struct agxw_vm_g17_fence *f = agxw_vm_g17_fence_find(&St->Fences, Fence, Slot);
    AGXW_G17R_INFLIGHT_SLOT *last = AgxwG17rLastInflightOfFence(Vm, Fence);

    if (last != NULL)
    {
        last->FinalInSubmit = TRUE;
        if (f != NULL && f->state == AGXW_VM_G17_FENCE_QUEUED)
            f->state = AGXW_VM_G17_FENCE_PUBLISHED;
        return;
    }
    if (f != NULL && f->state == AGXW_VM_G17_FENCE_QUEUED)
    {
        f->state = AGXW_VM_G17_FENCE_RETIRED;
        AgxwG17rSyncOutstanding(St);
    }
}

/* DeviceLock held: a non-final command of Vm's Fence reached the firmware. */
static VOID AgxwG17rNoteRanLocked(AGXW_G17R_VM *Vm, UINT Fence, BOOLEAN Final)
{
    if (Vm != NULL && !Final)
    {
        Vm->RanFence = Fence;
        Vm->RanFenceValid = TRUE;
    }
}

static BOOLEAN AgxwG17rFenceRanLocked(const AGXW_G17R_VM *Vm, UINT Fence)
{
    return Vm != NULL && Vm->RanFenceValid && Vm->RanFence == Fence;
}

typedef enum _AGXW_G17R_HELPER_HOLD {
    AGXW_G17R_HELPER_RUN = 0,  /* publish it */
    AGXW_G17R_HELPER_WAIT = 1, /* leave it at the head and look again */
    AGXW_G17R_HELPER_REFUSE = 2 /* the page did not come back: refuse it */
} AGXW_G17R_HELPER_HOLD;

/* DeviceLock held, a command queued, nothing in flight: what to do with the
 * queue's head. */
static AGXW_G17R_HELPER_HOLD AgxwG17rHelperHoldLocked(AGXW_G17R_STATE *St)
{
    AGXW_G17R_PENDING_SUBMIT *p = &St->PendingQueue[St->PendingHead];
    AGXW_G17R_VM *vm =
        (p->Slot != 0u && p->Slot < AGXW_VM_CONTEXT_COUNT) ? &St->Vm[p->Slot] : NULL;
    const ULONGLONG now = KeQueryInterruptTime();

    if (vm == NULL || !vm->Assigned || !vm->Published || vm->Stale || vm->JobBroken ||
        AgxwG17rHelperPageReadyLocked(St, vm, p->Slot, p->Fence) || St->HelperHoldMs == 0u ||
        !AgxwG17rContainableLocked(St, St->SharedJob))
    {
        AgxwG17rHelperHoldEndLocked(St);
        return AGXW_G17R_HELPER_RUN;
    }
    if (St->HelperHoldSlot != p->Slot || St->HelperHoldFence != p->Fence)
    {
        PAGXW_PROCESS proc = (PAGXW_PROCESS)vm->Process;

        AgxwG17rHelperHoldEndLocked(St);
        St->HelperHoldSlot = p->Slot;
        St->HelperHoldFence = p->Fence;
        St->HelperHoldTime = 0u;
        (VOID)InterlockedIncrement(&St->HelperHolds);
        if (proc != NULL && proc->Magic == AGXW_PROCESS_MAGIC)
            (VOID)InterlockedExchange(&St->HelperHoldLastPid, (LONG)(ULONG_PTR)proc->OwnerProcessId);
    }
    else if (now > St->HelperHoldLast)
    {
        const ULONGLONG step = now - St->HelperHoldLast;

        St->HelperHoldTime += step < AGXW_G17R_HELPER_HOLD_STEP_100NS
                                  ? step : AGXW_G17R_HELPER_HOLD_STEP_100NS;
    }
    St->HelperHoldLast = now;
    if (St->HelperHoldTime < (ULONGLONG)St->HelperHoldMs * 10000ull)
        return AGXW_G17R_HELPER_WAIT;
    AgxwG17rHelperHoldEndLocked(St);
    (VOID)InterlockedIncrement(&St->HelperHoldExpired);
    /* Part of the submit ran: refusing the rest has to finish its write set
     * (AgxwG17rContainWritesLocked) and loses the GPU when it cannot. Refuse
     * only where it can, else the rest runs after all (H7), as it does on the
     * chips whose drain drops the queue of a broken VM, the set with it. */
    if (AgxwG17rFenceRanLocked(vm, p->Fence))
    {
        AGXW_PRIMARY_WRITE_SET **set =
            AgxwG17rWritesOfFenceLocked(St, vm, p->Slot, p->Fence, &p->PrimaryWrites);

        return !AgxwG17rIsV27Recoverable(St->Boot) &&
                       agxw_g17_job_retirement_proven(St->SharedJob) &&
                       (*set == NULL || AgxwPrimaryWritesPublished(*set) ||
                        NT_SUCCESS(AgxwPrimaryWritesValidateLocked(St->Adapter, *set, TRUE)))
                   ? AGXW_G17R_HELPER_REFUSE : AGXW_G17R_HELPER_RUN;
    }
    return p->PrimaryWrites != NULL && AgxwPrimaryWritesPublished(p->PrimaryWrites)
               ? AGXW_G17R_HELPER_RUN : AGXW_G17R_HELPER_REFUSE;
}

/*
 * Drop pending/in-flight WDDM tracking after G15C same-boot recovery proved
 * the firmware queues and GPU DMA are completely drained & idle. Unlike
 * AgxwG17rDropOutstanding, this NEVER halts or powers off the GPU and NEVER
 * sets St->Lost. Preserves any fence already marked AGXW_VM_G17_FENCE_FAULTED.
 * A queued set is released through PrimaryWrites alone: PrepPrimaryWrites of
 * command 0 only names the set its submit's final entry owns.
 */
static VOID AgxwG17rDropAfterRecoveryLocked(AGXW_G17R_STATE *St, BOOLEAN DropAll, ULONG FaultSlot)
{
    (VOID)agxw_vm_g17_fence_drop(&St->Fences, DropAll ? AGXW_VM_G17_ALL_SLOTS : FaultSlot);
    AgxwG17rHelperHoldEndLocked(St);
    if (St->PendingQueue != NULL && St->PendingCount != 0u)
    {
        if (DropAll)
        {
            for (ULONG i = 0; i < St->PendingCount; i++)
            {
                ULONG idx = (St->PendingHead + i) % AGXW_G17R_PENDING_GLOBAL;
                AGXW_G17R_PENDING_SUBMIT *p = &St->PendingQueue[idx];
                AgxwPrimaryWritesCancelLocked(St->Adapter, &p->PrimaryWrites);
                p->PrepPrimaryWrites = NULL;
            }
            St->PendingHead = 0u;
            St->PendingCount = 0u;
            for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
                St->Vm[v].PendingCount = 0u;
        }
        else
        {
            ULONG oldHead = St->PendingHead;
            ULONG oldCount = St->PendingCount;
            ULONG kept = 0u;
            for (ULONG i = 0; i < oldCount; i++)
            {
                ULONG srcIdx = (oldHead + i) % AGXW_G17R_PENDING_GLOBAL;
                AGXW_G17R_PENDING_SUBMIT *src = &St->PendingQueue[srcIdx];
                if (src->Slot == FaultSlot)
                {
                    AgxwPrimaryWritesCancelLocked(St->Adapter, &src->PrimaryWrites);
                    src->PrepPrimaryWrites = NULL;
                }
                else
                {
                    ULONG dstIdx = (oldHead + kept) % AGXW_G17R_PENDING_GLOBAL;
                    if (dstIdx != srcIdx)
                    {
                        St->PendingQueue[dstIdx] = *src;
                        src->PrimaryWrites = NULL;
                        src->PrepPrimaryWrites = NULL;
                    }
                    kept++;
                }
            }
            St->PendingCount = kept;
            if (FaultSlot != 0u && FaultSlot < AGXW_G17R_SLOTS)
                St->Vm[FaultSlot].PendingCount = 0u;
        }
    }
    if (DropAll || St->InflightSlot == FaultSlot)
    {
        St->InflightSlot = 0u;
        St->LastPublishedSlot = 0u;
    }
    for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
    {
        if (!DropAll && v != FaultSlot)
            continue;
        for (ULONG k = 0; k < AGXW_G17R_MAX_INFLIGHT; k++)
        {
            ULONG oSlot = St->Vm[v].InflightSlots[k].OwnerSlot;
            if (oSlot != 0u && oSlot != v && oSlot < AGXW_G17R_SLOTS &&
                St->Vm[oSlot].AliasInflightCount != 0u)
                St->Vm[oSlot].AliasInflightCount--;
            AgxwPrimaryWritesReleaseAfterDrainedRecoveryLocked(
                St->Adapter, &St->Vm[v].InflightSlots[k].PrimaryWrites);
        }
        RtlZeroMemory(St->Vm[v].InflightSlots, sizeof(St->Vm[v].InflightSlots));
        St->Vm[v].InflightHead = 0u;
        St->Vm[v].InflightTail = 0u;
        St->Vm[v].InflightCount = 0u;
        if (DropAll)
            St->Vm[v].AliasInflightCount = 0u;
        AgxwG17rVmSyncHead(&St->Vm[v]);
        if (St->Vm[v].Pending != NULL)
        {
            for (ULONG p = 0; p < AGXW_G17R_PENDING; p++)
            {
                AgxwPrimaryWritesCancelLocked(St->Adapter, &St->Vm[v].Pending[p].PrimaryWrites);
                St->Vm[v].Pending[p].PrepPrimaryWrites = NULL;
            }
        }
        St->Vm[v].PendingCount = 0u;
        St->Vm[v].PendingHead = 0u;
    }
    AgxwDetachSourceAliasesOnResetLocked(
        St->Adapter, DropAll,
        (!DropAll && FaultSlot > 0u && FaultSlot < AGXW_VM_CONTEXT_COUNT)
            ? (uint32_t)FaultSlot
            : 0u);
    AgxwG17rSyncOutstanding(St);
    AgxwG17rReportWorkEndLocked(St);
    AgxwG17rSyncFastPollLocked(St, TRUE);
    (VOID)KeSetEvent(&St->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
}

/*
 * DeviceLock held. A departing device's VM (DestroyDevice) that is not on the
 * firmware: none of its queued submits ever reached the GPU, and none of its
 * fences has a part in flight (the VM has nothing in flight), so cancel them
 * instead of running a dead process's work or aborting another VM's. Their
 * fences are retired, not dropped: AgxwG17rNotifyHeads reports them in ring
 * order as ordinary completions, so dxgkrnl's node fence keeps advancing even
 * when nothing else is submitted afterwards. Returns the submits cancelled.
 */
static ULONG AgxwG17rCancelDepartingLocked(AGXW_G17R_STATE *St, ULONG Slot)
{
    AGXW_G17R_VM *vm;
    ULONG pending = 0u;

    if (St == NULL || Slot == 0u || Slot >= AGXW_G17R_SLOTS)
        return 0u;
    vm = &St->Vm[Slot];
    if (!vm->Assigned || vm->Inflight || vm->InflightCount != 0u ||
        vm->AliasInflightCount != 0u || St->InflightSlot == Slot)
        return 0u;
    /* Item 50: with the shared context every VM's queued submits sit in the
     * global FIFO (vm->PendingCount mirrors this VM's share of it); the
     * per-VM ring is the legacy stand-in's only. */
    if (St->SharedContext != 0u)
    {
        if (St->PendingQueue != NULL)
        {
            for (ULONG i = 0; i < St->PendingCount; i++)
            {
                if (St->PendingQueue[(St->PendingHead + i) % AGXW_G17R_PENDING_GLOBAL].Slot ==
                    Slot)
                    pending++;
            }
        }
    }
    else if (vm->Pending != NULL)
    {
        pending = vm->PendingCount;
    }
    if (pending == 0u)
        return 0u;
    for (uint32_t i = 0u; i < St->Fences.count; i++)
    {
        struct agxw_vm_g17_fence *e =
            &St->Fences.entries[(St->Fences.head + i) % AGXW_VM_G17_FENCES];
        if (e->slot == Slot && e->state == AGXW_VM_G17_FENCE_QUEUED)
            e->state = AGXW_VM_G17_FENCE_RETIRED;
    }
    AgxwG17rDropAfterRecoveryLocked(St, FALSE, Slot);
    (VOID)InterlockedExchangeAdd(&St->HdPendingCancelled, (LONG)pending);
    AgxwG17rRecord(St, AGXW_G17_DDI_DESTROY_DEVICE, AGXW_G17_REASON_DESTROY_BUSY, STATUS_CANCELLED,
                   AGXW_G17R_WHERE(Slot, vm->Context, 0), pending);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    (VOID)AgxwCompletionWakeFromG17Irq(St->Adapter);
    return pending;
}

_Use_decl_annotations_
ULONG AgxwG17RenderCancelDepartingVmLocked(PAGXW_ADAPTER Adapter, uint32_t VmId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || !AgxwG17rIsV27Recoverable(st->Boot) ||
        InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
        return 0u;
    return AgxwG17rCancelDepartingLocked(st, VmId);
}

_Use_decl_annotations_
VOID AgxwG17RenderNoteDestroyPredrain(PAGXW_ADAPTER Adapter, BOOLEAN BusyAtEntry,
                                      ULONG PredrainMs, BOOLEAN Expired)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG prior;

    if (st == NULL)
        return;
    if (BusyAtEntry)
        (VOID)InterlockedIncrement(&st->HdBusyAtEntry);
    if (Expired)
        (VOID)InterlockedIncrement(&st->HdPredrainExpired);
    prior = InterlockedCompareExchange(&st->HdPredrainMaxMs, 0, 0);
    while ((LONG)PredrainMs > prior)
    {
        LONG seen = InterlockedCompareExchange(&st->HdPredrainMaxMs, (LONG)PredrainMs, prior);
        if (seen == prior)
            break;
        prior = seen;
    }
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
}

/* The GPU VA the G15C GMMU reported for the newest captured fault, 0 if none
 * (SGX +0xd8c8 << 6, as captured by capture_gmmu_fault_banks). */
static ULONGLONG AgxwG17rG15FaultVa(struct agxw_g17_boot *Boot)
{
    if (Boot == NULL)
        return 0u;
    if (Boot->config.is_g14_v27_2 != 0u)
        return agxw_g14_v27_2_boot_fault_va(Boot);
    const struct agxw_g15_boot_state *s =
        Boot->config.is_g15c ? (const struct agxw_g15_boot_state *)Boot->g15 : NULL;
    if (s == NULL)
        return 0u;
    if ((s->first_fault_status & 1u) != 0u)
        return s->first_fault_addr;
    for (ULONG bank = 0u; bank < 4u; bank++)
        if ((s->fault_status[bank] & 1u) != 0u)
            return s->fault_addr[bank];
    return 0u;
}

/* DeviceLock held, after G15C same-boot recovery: the faulting slot's
 * outstanding (queued or published) fences will never run. Mark them retired
 * so they are reported, in ring order, as ordinary completions behind the
 * faulted head. AgxwG17rDropAfterRecoveryLocked drops only what is left. */
static VOID AgxwG17rCompleteSlotFencesLocked(AGXW_G17R_STATE *St, ULONG Slot)
{
    for (uint32_t i = 0u; i < St->Fences.count; i++)
    {
        struct agxw_vm_g17_fence *e =
            &St->Fences.entries[(St->Fences.head + i) % AGXW_VM_G17_FENCES];
        if (e->slot == Slot &&
            (e->state == AGXW_VM_G17_FENCE_QUEUED || e->state == AGXW_VM_G17_FENCE_PUBLISHED))
            e->state = AGXW_VM_G17_FENCE_RETIRED;
    }
}

/*
 * DeviceLock held. Execute 26B123 G15C same-boot recovery on a faulted job:
 * captures fresh GMMU/XRAY/VDM diagnostics, executes Phase 1->2->3->0 + drain,
 * marks ONLY the faulting VM JobBroken, stages FENCE_FAULTED for its head fence,
 * parks SharedJob so DWM and new processes keep running at full speed with ZERO
 * reboot, and schedules registry persistence. Returns TRUE on clean recovery;
 * FALSE if the caller must fail-stop.
 */
static BOOLEAN AgxwG17rRecoverG15FaultLocked(AGXW_G17R_STATE *St, ULONG Slot, AGXW_G17R_VM *Vm,
                                             UINT HeadFence, LONG Result, BOOLEAN ContextOnly)
{
    struct agxw_g17_job *job = Vm != NULL ? Vm->Job : NULL;
    struct agxw_vm_g17_fence *f;

    if (St == NULL || !AgxwG17rCanRecover(St->Boot))
        return FALSE;
    if (!St->Boot->running || St->Boot->faulted || job == NULL)
    {
        /* Never reached the firmware handshake: say so in AgxwG15RecoverDiag
         * (fail_status bit 0 not running, bit 1 boot faulted, bit 2 no job). */
        struct agxw_g15_recover_diag *rd = AgxwG17rV27RecoverDiag(St->Boot);
        if (rd != NULL)
        {
            rd->attempts++;
            rd->failed++;
            rd->fail_step = AGXW_G15_RECOVER_KMD_PRECHECK;
            rd->fail_status = (St->Boot->running ? 0 : 1) | (St->Boot->faulted ? 2 : 0) |
                              (job == NULL ? 4 : 0);
        }
        return FALSE;
    }

    if (Vm->Process != NULL)
    {
        PAGXW_PROCESS proc = (PAGXW_PROCESS)Vm->Process;
        if (proc->Magic == AGXW_PROCESS_MAGIC)
            (VOID)InterlockedExchange(&St->FaultPid, (LONG)(ULONG_PTR)proc->OwnerProcessId);
    }

    /* Capture VDM/CDM stream + XRAY + GEOM footer + persistent fault history
     * before recovery resets inflight slots. */
    AgxwG17rCaptureFaultVdmLocked(St->Adapter, job, TRUE);
    if (St->Boot != NULL && St->Boot->config.is_g15c)
    {
        ULONG fpid = (ULONG)InterlockedCompareExchange(&St->FaultPid, 0, 0);
        agxw_g15_job_record_fault_log(job, fpid, (int32_t)Result);
    }

    {
        const int rr = AgxwG17rV27JobRecover(job);
        AgxwG17rDescribeRecoveryLocked(St);
        if (rr != 0)
        {
            const struct agxw_g15_recover_diag *rd = AgxwG17rV27RecoverDiag(St->Boot);
            /* Journal which recovery step ended it (AgxwG15RecoverDiag has the rest). */
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_JOB_FAULTED, rr,
                           AGXW_G17R_WHERE(Slot, Vm->Context, 0),
                           ((ULONGLONG)(rd != NULL ? rd->fail_step : 0xffu) << 56) |
                               ((ULONGLONG)((rd != NULL ? rd->further_halts : 0u) & 0xffu) << 48) |
                               ((ULONGLONG)((rd != NULL ? rd->drained_bits : 0u) & 0xffffu) << 32) |
                               HeadFence);
            (VOID)InterlockedExchange(&St->JournalUrgent, 1);
            AgxwG17rV27JobFailStop(job, (int)Result, HeadFence);
            return FALSE;
        }
    }

    if (St->ActiveSlot == Slot && !AgxwG17rKeepsRoot(St))
    {
        const int rt = AgxwG17rRetractActiveLocked(St, AGXW_G17_DDI_SERVICE,
                                                   AGXW_G17R_WHERE(Slot, Vm->Context, 0));
        if (rt != 0)
        {
            struct agxw_g15_recover_diag *rd = AgxwG17rV27RecoverDiag(St->Boot);
            if (rd != NULL)
            {
                rd->fail_step = AGXW_G15_RECOVER_KMD_RETRACT;
                rd->fail_status = rt;
                if (rd->succeeded != 0u)
                    rd->succeeded--;
                rd->failed++;
            }
            AgxwG17rV27JobFailStop(job, AGXW_G17_JOB_ERR_FIRMWARE, HeadFence);
            return FALSE;
        }
        Vm->Redirected = TRUE;
    }

    (VOID)InterlockedIncrement(&St->G15Recoveries);
    Vm->JobBroken = TRUE;
    Vm->Recovered = TRUE;
    {
        ULONG fenceSlot = Slot;
        if (Vm->InflightCount > 0u)
        {
            ULONG headOwner = Vm->InflightSlots[Vm->InflightHead].OwnerSlot;
            if (headOwner != 0u && headOwner < AGXW_G17R_SLOTS &&
                Vm->InflightSlots[Vm->InflightHead].Fence == HeadFence)
                fenceSlot = headOwner;
        }
        f = agxw_vm_g17_fence_find(&St->Fences, HeadFence, fenceSlot);
        if (f != NULL)
        {
            f->state = AGXW_VM_G17_FENCE_FAULTED;
            /* The firmware recovered in place and keeps running every other
             * context: report this fault to dxgkrnl without an adapter reset so
             * only the owning device is removed (AgxwG17rNotifyHeads). Inside a
             * TDR (ContextOnly FALSE) the adapter reset already covers it. */
            f->context_fault = ContextOnly ? 1u : 0u;
        }
        if (ContextOnly)
        {
            St->G15ContextFaultVa = AgxwG17rG15FaultVa(St->Boot);
            /* The faulting context's later fences never run (JobBroken). Complete
             * them in order instead of dropping them silently, so dxgkrnl's node
             * fence still advances when no other process submits afterwards; the
             * device itself is already in error from the fault report above. */
            AgxwG17rCompleteSlotFencesLocked(St, Slot);
            for (uint32_t k = 0u; k < Vm->InflightCount; k++)
            {
                ULONG oSlot =
                    Vm->InflightSlots[(Vm->InflightHead + k) & (AGXW_G17R_MAX_INFLIGHT - 1u)].OwnerSlot;
                if (oSlot != 0u && oSlot != Slot && oSlot < AGXW_G17R_SLOTS)
                {
                    St->Vm[oSlot].JobBroken = TRUE;
                    St->Vm[oSlot].Recovered = TRUE;
                    AgxwG17rCompleteSlotFencesLocked(St, oSlot);
                }
            }
            if (fenceSlot != Slot)
            {
                St->Vm[fenceSlot].JobBroken = TRUE;
                St->Vm[fenceSlot].Recovered = TRUE;
                AgxwG17rCompleteSlotFencesLocked(St, fenceSlot);
            }
        }
    }

    AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_JOB_FAULTED, STATUS_DEVICE_REMOVED,
                   AGXW_G17R_WHERE(Slot, Vm->Context, 0),
                   ((ULONGLONG)(ULONG)InterlockedCompareExchange(&St->G15Recoveries, 0, 0) << 32) |
                       HeadFence);
    AgxwG17rDropAfterRecoveryLocked(St, FALSE, Slot);
    if (St->SharedJobOwner == Slot)
        AgxwG17rParkSharedJobLocked(St, Slot);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    AgxwG17rSchedulePersist(St, St->SharedJob != NULL ? St->SharedJob : job, Result);
    return TRUE;
}

/*
 * DeviceLock held. Mark a VM JobBroken on a non-faulting error path; if the VM
 * has no work in flight or queued and its job (if any) is proven retired,
 * retract it from hardware TTBAT, park the shared job, and mark Vm->Recovered
 * so AgxwG17RenderProcessInflightLocked never stalls AgxwPagingWalkedIdleWaitLocked
 * for 31 seconds until GPU-off.
 */
static VOID AgxwG17rMarkIdleBrokenLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                         USHORT Ddi, ULONG Where)
{
    if (Vm == NULL)
        return;
    Vm->JobBroken = TRUE;
    if (St == NULL || Vm->Inflight || Vm->AliasInflightCount != 0u ||
        Vm->PendingCount != 0u || (Slot != 0u && St->InflightSlot == Slot))
        return;
    if (Vm->Job != NULL &&
        (Vm->Job->faulted || !agxw_g17_job_retirement_proven(Vm->Job)))
        return;
    if (Slot != 0u && St->ActiveSlot == Slot)
    {
        if (AgxwG17rRetractActiveLocked(St, Ddi, Where) != 0)
            return;
        Vm->Redirected = TRUE;
    }
    if (Slot != 0u && St->SharedJobOwner == Slot)
        AgxwG17rParkSharedJobLocked(St, Slot);
    Vm->Recovered = TRUE;
}

/* Fix 1c/1d: check driver objects [StartIndex .. StartIndex + Count) of a slot's job;
 * re-assert once on a mismatch (or always, after a VidMm PDE change). A mapping
 * still wrong after that breaks the job: no later submit may reach the firmware. */
static BOOLEAN AgxwG17rObjectsSliceIntactLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                                USHORT Ddi, uint32_t Flags,
                                                uint32_t StartIndex, uint32_t Count)
{
    struct agxw_g17_vm_check check;
    struct agxw_g17_vm_object *objects =
        St->SharedObjects != NULL ? St->SharedObjects : Vm->Objects;
    uint64_t *checkPages = St->SharedCheckPages != NULL ? St->SharedCheckPages : Vm->CheckPages;
    struct ntasi_agx_uat_path_snapshot *checkJournal =
        St->SharedCheckJournal != NULL ? St->SharedCheckJournal : Vm->CheckJournal;
    int result;

    if (Vm->Mapper == NULL || objects == NULL || checkPages == NULL || checkJournal == NULL ||
        Vm->ObjectCount == 0u || Count == 0u || StartIndex >= Vm->ObjectCount ||
        StartIndex + Count > Vm->ObjectCount)
    {
        ULONG where = AGXW_G17R_WHERE(Slot, Vm->Context, 0);
        AgxwG17rMarkIdleBrokenLocked(St, Vm, Slot, Ddi, where);
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PRIVATE_MAPPING_LOST,
                       STATUS_INVALID_DEVICE_STATE, where, 0);
        return FALSE;
    }
    if (St->TableFreeCount == 0u && St->TableCount >= 128u)
        AgxwG17rReclaimOrphanedTablesForProcessLocked(St, Vm->Process);
    result = agxw_g17_vm_objects_check(Vm->Mapper, objects + StartIndex, Count,
                                       &AgxwG17rObjectProt, checkPages, checkJournal,
                                       AGXW_G17R_OBJECT_PAGES, Flags, &check);
    if (check.reasserted != 0u && (Flags & AGXW_G17_VM_CHECK_REASSERT_ALWAYS) == 0u)
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_REASSERTED, check.reassert_status,
                       AGXW_G17R_WHERE(Slot, Vm->Context, 0),
                       ((ULONGLONG)check.reasserted << 32) | check.pages_checked);
    if (result == 0)
        return TRUE;
    {
        ULONG where = AGXW_G17R_WHERE(Slot, Vm->Context, 0);
        AgxwG17rMarkIdleBrokenLocked(St, Vm, Slot, Ddi, where);
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PRIVATE_MAPPING_LOST, result != 1 ? result : check.reassert_status,
                       where,
                       (check.first_bad_va & UINT64_C(0x3ffffffffff)) |
                           ((ULONGLONG)(check.mismatched > 0x3fffffu ? 0x3fffffu : check.mismatched)
                            << 42));
    }
    return FALSE;
}

static BOOLEAN AgxwG17rObjectsIntactLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                          USHORT Ddi, uint32_t Flags)
{
    return AgxwG17rObjectsSliceIntactLocked(St, Vm, Slot, Ddi, Flags, 0u, Vm->ObjectCount);
}

/* The user objects agxw_agx3_job.c placed in the driver range, one per
 * map_pages call (user_object). When PrevCount > 0 and PrefixUnchanged != NULL,
 * checks whether [0 .. PrevCount) in Out still matches the newly collected prefix
 * byte-for-byte so target-cache growth only needs to verify the appended tail. */
static uint32_t AgxwG17rCollectObjectsPrefixCheck(PAGXW_ADAPTER Adapter,
                                                  struct agxw_g17_job *Job,
                                                  struct agxw_g17_vm_object *Out,
                                                  uint32_t Capacity,
                                                  uint32_t PrevCount,
                                                  BOOLEAN *PrefixUnchanged)
{
    const struct agxw_hardware_profile *profile = AgxwHardwareProfile(Adapter);
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    const struct agxw_g17_job_object **list;
    uint32_t count;
    BOOLEAN samePrefix = FALSE;

    if (PrefixUnchanged != NULL)
        *PrefixUnchanged = FALSE;
    if (st == NULL)
        return 0;
    list = st->CollectScratch;
    count = agxw_g17_job_collect_objects(Job, list, AGXW_G17R_OBJECTS);
    if (count == 0u || Capacity < count)
        return 0;
    /* Validate the complete census before copying any entry. */
    for (uint32_t i = 0; i < count; i++)
    {
        const struct agxw_g17_job_object *o = list[i];
        if (o->bytes / AGXW_G17R_PAGE > AGXW_G17R_OBJECT_PAGES ||
            !agxw_profile_in_driver_range(profile, o->va, o->bytes))
            return 0;
    }
    if (PrevCount != 0u && count >= PrevCount)
    {
        samePrefix = TRUE;
        for (uint32_t i = 0; i < PrevCount; i++)
        {
            if (Out[i].va != list[i]->va ||
                Out[i].physical != list[i]->memory.physical ||
                Out[i].pages != (uint32_t)(list[i]->bytes / AGXW_G17R_PAGE))
            {
                samePrefix = FALSE;
                break;
            }
        }
    }
    for (uint32_t i = 0; i < count; i++)
    {
        Out[i].va = list[i]->va;
        Out[i].physical = list[i]->memory.physical;
        Out[i].pages = (uint32_t)(list[i]->bytes / AGXW_G17R_PAGE);
        Out[i].reserved = 0;
    }
    if (PrefixUnchanged != NULL)
        *PrefixUnchanged = samePrefix;
    return count;
}

static uint32_t AgxwG17rCollectObjects(PAGXW_ADAPTER Adapter, struct agxw_g17_job *Job,
                                        struct agxw_g17_vm_object *Out, uint32_t Capacity)
{
    return AgxwG17rCollectObjectsPrefixCheck(Adapter, Job, Out, Capacity, 0u, NULL);
}

/* A7: the second JOB_OPEN entry, this open's use of the prewarmed pool
 * (hits, live allocations, their time; status = the prewarm's), then a pass
 * that backs the slots it took, for the next device's job. */
static VOID AgxwG17rRecordPool(AGXW_G17R_STATE *St, ULONG Where,
                               const AGXW_G17_POOL_COUNTERS *Before)
{
    AGXW_G17_POOL_COUNTERS after;

    AgxwG17SessionPoolCounters(St->Adapter, &after);
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_JOB_POOL, after.PrewarmStatus, Where,
                   agxw_g17_ddi_pool_detail(after.Hits - Before->Hits, after.Live - Before->Live,
                                            after.LiveUs - Before->LiveUs));
    /* Item 50 shared context opens only one job per boot: skip refilling a
     * second ~77 MiB contiguous pool copy that will never be consumed. */
    if (after.Hits != Before->Hits && St->SharedContext == 0u)
        AgxwG17SessionPoolRefill(St->Adapter);
}

/* Fix 1a, then a 42/42 mapper over the VM's published root (once per VM; freed
 * cleanly on idle DestroyDevice or root move). Shared by open and hand-off. */
static NTSTATUS AgxwG17rVmMapperLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Where)
{
    const struct agxw_hardware_profile *profile =
        (St != NULL && St->Adapter != NULL) ? AgxwHardwareProfile(St->Adapter) : NULL;
    struct ntasi_agx_uat_params geometry = {
        (profile != NULL && profile->uat.l0_bit != 0u) ? profile->uat.l0_bit : 42u,
        (profile != NULL && profile->uat.oas != 0u) ? profile->uat.oas : 42u
    };
    struct agxw_kernel_uat_ops ops = {NULL,           AgxwG17rUatAllocate, AgxwG17rUatFree,
                                      AgxwG17rUatRead, AgxwG17rUatWrite,    AgxwG17rUatTlbi,
                                      AgxwG17rUatResolve};
    struct agxw_kernel_uat_page root0, root1;
    AGXW_G17R_MAPPER *wrapper;
    uint64_t rootCpu = 0;
    LONG reservation;
    int result;

    /* Fix 1a: driver objects go only into a VA space where dxgkrnl was told
     * the range is not the client's. */
    reservation = AgxwG17RenderProcessReservationLocked(St->Adapter, Vm->Process);
    if (St->RequireReservation && reservation != AGXW_G17_RESERVATION_OK)
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_RESERVATION,
                       STATUS_INVALID_DEVICE_STATE, Where, (ULONGLONG)(ULONG)reservation);
        return STATUS_INVALID_PARAMETER;
    }
    if (St->TableFreeCount == 0u && St->TableCount >= 128u)
        AgxwG17rReclaimOrphanedTablesForProcessLocked(St, Vm->Process);
    if (Vm->Mapper != NULL)
        return STATUS_SUCCESS;
    if (!AgxwResolveGpuCpuPageLocked(St->Adapter, Vm->Root, &rootCpu) || rootCpu == 0u)
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_VM_NOT_PUBLISHED,
                       STATUS_INVALID_ADDRESS, Where, Vm->Root);
        return STATUS_INVALID_PARAMETER;
    }
    wrapper = (AGXW_G17R_MAPPER *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  sizeof(*wrapper), AGXW_G17R_TAG);
    if (wrapper == NULL)
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_ALLOCATION,
                       STATUS_INSUFFICIENT_RESOURCES, Where, sizeof(*wrapper));
        return STATUS_INVALID_PARAMETER;
    }
    wrapper->State = St;
    wrapper->Process = Vm->Process;
    ops.context = wrapper;
    agxw_kernel_uat_init(&wrapper->Mapper, &ops);
    root0.physical_address = Vm->Root;
    root0.cpu_cookie = rootCpu;
    root0.platform_cookie = Vm->Root;
    root1.physical_address = Vm->EmptyRoot;
    root1.cpu_cookie = (uint64_t)(ULONG_PTR)Vm->EmptyRootCpu;
    root1.platform_cookie = Vm->EmptyRoot;
    /* Same window as the job core's own VM and the replay's device VM. */
    result = agxw_kernel_uat_configure_geometry(&wrapper->Mapper, &root0, &root1, AGXW_G17R_PAGE,
                                                (UINT64_C(1) << geometry.l0_bit) - UINT64_C(0x8000),
                                                &geometry);
    Vm->Mapper = &wrapper->Mapper;
    if (result != AGXW_KERNEL_UAT_OK)
    {
        ULONG vmSlot = (Vm >= &St->Vm[1] && Vm < &St->Vm[AGXW_G17R_SLOTS])
                           ? (ULONG)(Vm - &St->Vm[0])
                           : 0u;
        AgxwG17rMarkIdleBrokenLocked(St, Vm, vmSlot, AGXW_G17_DDI_JOB_OPEN, Where);
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_JOB_OPEN_FAILED, result, Where,
                       Vm->Root);
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

/* Item 50 (H1-H6), DeviceLock held: hand off the single shared job and shared
 * TTBAT context slot (slot 5) from the outgoing VM to incoming VM `Slot`:
 *   1. Verify idle / agxw_g17_job_handoff_ready (H3: no work in flight).
 *   2. Ensure incoming VM's mapper & VA reservation before mutating TTBAT.
 *   3. Retract outgoing VM from TTBAT[SharedContext] + TLBI ASIDE1OS (H1/H2/H5).
 *   4. Alias/verify pools in incoming VM via agxw_g17_job_handoff (H4/H6:
 *      no scrub so firmware USC/PB ring counters stay intact; already-aliased
 *      identical pool pages accepted/adopted).
 *   5. Publish incoming VM root to TTBAT[SharedContext] + TLBI ASIDE1OS (H1/H2).
 * Sets *Lost = TRUE on hardware TTBAT retract/publish failure (terminal). */
static NTSTATUS AgxwG17rHandOffToVmLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                          USHORT Ddi, ULONG ContextId, BOOLEAN *Lost)
{
    struct agxw_g17_job *job = St->SharedJob;
    struct agxw_g17_job_vm jvm;
    ULONG where = AGXW_G17R_WHERE(Slot, Vm->Context, ContextId);
    LARGE_INTEGER frequency, start;
    uint64_t elapsedUs;
    NTSTATUS status;
    LONG switches;
    int result;

    if (Lost != NULL)
        *Lost = FALSE;
    if (job == NULL || !Vm->Assigned || !Vm->Published || Vm->Stale || Vm->JobBroken)
        return STATUS_INVALID_DEVICE_STATE;
    if (St->InflightSlot != 0u || !agxw_g17_job_handoff_ready(job))
    {
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_HANDOFF, STATUS_DEVICE_BUSY, where,
                       ((ULONGLONG)St->InflightSlot << 32) | job->inflight_generation);
        return STATUS_DEVICE_BUSY;
    }
    status = AgxwG17rVmMapperLocked(St, Vm, where);
    if (!NT_SUCCESS(status))
        return status;
    {
        const BOOLEAN fastHandoff =
            Vm->PoolsAliased && Vm->ObjectsVerified &&
            St->SharedObjectCount != 0u &&
            Vm->VerifiedObjectCount == St->SharedObjectCount;

        /* Step 1 (H1, H2, H5): on the slow path that mutates UAT entries,
         * retract outgoing VM to EmptyRoot before rebind. On the verified fast
         * path (zero UAT mutations, GPU idle), replace_context switches TTBAT
         * directly in one hardware transaction + TLBI ASIDE1OS below. */
        if (!fastHandoff && St->ActiveSlot != 0u && St->ActiveSlot != Slot)
        {
            result = AgxwG17rRetractActiveLocked(St, Ddi, where);
            if (result != 0)
            {
                if (Lost != NULL)
                    *Lost = TRUE;
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
        }
        /* Step 2 (H4, H6): rebind/alias pools without scrubbing firmware counters. */
        jvm.mapper = Vm->Mapper;
        jvm.context = Vm->Context;
        jvm.ttb0 = Vm->Ttb[0];
        jvm.ttb1 = Vm->Ttb[1];
        start = KeQueryPerformanceCounter(&frequency);
        result = fastHandoff ? agxw_g17_job_handoff_fast(job, &jvm)
                             : agxw_g17_job_handoff(job, &jvm);
        elapsedUs = AgxwG17rElapsedUs(start, frequency);
        if (result != 0)
        {
            Vm->ObjectsVerified = FALSE;
            Vm->VerifiedObjectCount = 0u;
            AgxwG17rClearDriverPdeSnapLocked(Vm);
            AgxwG17rMarkIdleBrokenLocked(St, Vm, Slot, Ddi, where);
            AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_HANDOFF, result, where, job->handoff_detail);
            return STATUS_INVALID_PARAMETER;
        }
        /* Transfer live job ownership pointer to incoming VM. */
        if (St->SharedJobOwner != 0u && St->SharedJobOwner != Slot &&
            St->SharedJobOwner < AGXW_VM_CONTEXT_COUNT)
            St->Vm[St->SharedJobOwner].Job = NULL;
        St->Vm[AGXW_VM_CONTEXT_COUNT].Job = NULL;
        St->SharedJobOwner = Slot;
        Vm->Job = job;
        Vm->PoolsAliased = TRUE;
        Vm->Ordinal = job->handoffs + 1u;
        Vm->FirstGeneration = job->generation;
        if (fastHandoff)
        {
            Vm->ObjectCount = St->SharedObjectCount;
            (VOID)InterlockedIncrement(&St->HandoffFastHits);
        }
        else
        {
            /* agxw_g17_job_handoff() (agxw_g15_job_rebind_ex / agxw_g17_job_rebind_ex)
             * JUST mapped, reconciled, or leaf-verified every driver object in
             * this VM under DeviceLock. Collect the validated object census and
             * capture PDE snapshots without redundantly re-walking all ~87,500
             * leaf PTEs via AgxwG17rObjectsIntactLocked; non-rebind paths
             * (BuildPagingBuffer, Submit, OpenJob) keep their integrity walks. */
            Vm->ObjectCount = AgxwG17rCollectObjects(
                St->Adapter, job, St->SharedObjects, AGXW_G17R_OBJECTS);
            if (Vm->ObjectCount == 0u)
            {
                ULONG objWhere = AGXW_G17R_WHERE(Slot, Vm->Context, 0);
                AgxwG17rMarkIdleBrokenLocked(St, Vm, Slot, Ddi, objWhere);
                AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_PRIVATE_MAPPING_LOST,
                               STATUS_INVALID_DEVICE_STATE, objWhere, 0);
                return STATUS_INVALID_PARAMETER;
            }
            (VOID)InterlockedIncrement(&St->ObjectsCheckSkipped);
            Vm->ObjectsVerified = TRUE;
            Vm->VerifiedObjectCount = Vm->ObjectCount;
            St->SharedObjectCount = Vm->ObjectCount;
            AgxwG17rCaptureDriverPdesLocked(St, Vm);
        }
    }
    /* Step 3 (H1, H2): publish incoming VM root + TLBI ASIDE1OS. */
    {
        ULONG prevSlot = St->ActiveSlot;
        if (prevSlot != 0u && prevSlot < AGXW_VM_CONTEXT_COUNT && prevSlot != Slot)
        {
            const AGXW_G17R_VM *prevVm = &St->Vm[prevSlot];
            if (prevVm->Process != NULL && prevVm->Process == Vm->Process)
            {
                (VOID)InterlockedIncrement(&St->HoSameProc);
            }
            else
            {
                ULONG fromPid = (ULONG)(ULONG_PTR)AgxwProcessOwnerPidLocked(St->Adapter, prevVm->Process);
                ULONG toPid = (ULONG)(ULONG_PTR)AgxwProcessOwnerPidLocked(St->Adapter, Vm->Process);
                (VOID)InterlockedIncrement(&St->HoDiffProc);
                (VOID)InterlockedExchange(&St->HoLastFromPid, (LONG)fromPid);
                (VOID)InterlockedExchange(&St->HoLastToPid, (LONG)toPid);
            }
        }
    }
    result = AgxwG17rPublishActiveLocked(St, Slot, Ddi, where);
    if (result != 0)
    {
        /* Containment: ARGUMENT is the incoming VM's own roots, refused
         * before the handoff lock or any TTBAT write; the GPU is idle
         * (handoff_ready) and TTBAT still names the outgoing VM or the empty
         * root, so the job can go to any other VM. Lock timeouts, readback
         * mismatches and an unusable session are the hardware's: lost. */
        if (result == AGXW_G17_BOOT_ERR_ARGUMENT && AgxwG17rContainableLocked(St, job))
        {
            Vm->JobBroken = TRUE;
            return STATUS_INVALID_PARAMETER;
        }
        if (Lost != NULL)
            *Lost = TRUE;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    St->LastPublishedSlot = 0u;
    switches = InterlockedIncrement(&St->HandOffSwitches);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    /* Sample high-frequency hand-offs: first 16 then powers of two so 60 FPS
     * multi-process switching does not flood the 64-entry journal ring. */
    if (switches <= AGXW_G17R_HANDOFF_JOURNAL || (switches & (switches - 1)) == 0)
        AgxwG17rRecord(St, Ddi, AGXW_G17_REASON_HANDOFF, STATUS_SUCCESS, where,
                       ((ULONGLONG)Vm->ObjectCount << 48) |
                           ((ULONGLONG)(job->handoffs & 0xffffu) << 32) |
                           (elapsedUs & 0xffffffffu));
    return STATUS_SUCCESS;
}

/* DeviceLock held, after a refused open or publication. The graphics part of
 * the shared job is built around its first render, at the open or on a
 * compute-first job later. Until that render ran the job serves no other VM
 * (agxw_g17_job_handoff_ready) and cannot be closed: if it was refused, report
 * the GPU lost (off until a restart) instead of refusing every program from
 * here on. While it runs, the job is only not ready yet. The other firmware's
 * jobs have their graphics part from the open and move without a render. */
static VOID AgxwG17rFirstRenderRefusedLocked(AGXW_G17R_STATE *St, LONG Result)
{
    struct agxw_g17_job *job = St->SharedJob;

    if (St->SharedContext == 0u || job == NULL || St->InflightSlot != 0u ||
        InterlockedCompareExchange(&St->Lost, 0, 0) != 0 ||
        AgxwG17rIsV27Recoverable(St->Boot) || !job->graphics_ready || job->succeeded)
        return;
    AgxwG17rLose(St, job, Result);
    AgxwG17rDropOutstanding(St);
}

static NTSTATUS AgxwG17rOpenJob(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, uint32_t VmId,
                                ULONG ContextId,
                                const struct ntasi_kmd_uapi_cmd_header *Header,
                                const uint8_t *Payload, uint32_t Bytes,
                                const struct agxw_g17_render_resource_plan *RenderResourcePlan,
                                UINT Fence)
{
    AGXW_G17_POOL_COUNTERS pool;
    struct agxw_g17_job_vm jvm;
    struct agxw_g17_job *job;
    ULONG where = AGXW_G17R_WHERE(VmId, Vm->Context, ContextId);
    LARGE_INTEGER frequency, start;
    uint64_t elapsedUs;
    NTSTATUS status;
    int result;

    status = AgxwG17rVmMapperLocked(St, Vm, where);
    if (!NT_SUCCESS(status))
        return status;
    /* Item 50: publish this VM's root into hardware TTBAT[SharedContext]
     * before agxw_g17_job_open (which checks ttbat_names_vm and installs queues). */
    if (St->SharedContext != 0u)
    {
        if (St->ActiveSlot != 0u && St->ActiveSlot != VmId)
        {
            result = AgxwG17rRetractActiveLocked(St, AGXW_G17_DDI_JOB_OPEN, where);
            if (result != 0)
            {
                AgxwG17rLose(St, NULL, result);
                AgxwG17rDropOutstanding(St);
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
        }
        result = AgxwG17rPublishActiveLocked(St, VmId, AGXW_G17_DDI_JOB_OPEN, where);
        if (result != 0)
        {
            AgxwG17rLose(St, NULL, result);
            AgxwG17rDropOutstanding(St);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    job = St->ReusableJob;
    St->ReusableJob = NULL;
    if (job != NULL)
        RtlZeroMemory(job, sizeof(*job));
    else
        job = (struct agxw_g17_job *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*job),
                                                     AGXW_G17R_TAG);
    if (St->SharedContext != 0u)
    {
        if (St->PendingQueue == NULL)
            St->PendingQueue = (AGXW_G17R_PENDING_SUBMIT *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED,
                AGXW_G17R_PENDING_GLOBAL * sizeof(AGXW_G17R_PENDING_SUBMIT), AGXW_G17R_TAG);
        if (St->SharedObjects == NULL)
            St->SharedObjects = (struct agxw_g17_vm_object *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECTS * sizeof(struct agxw_g17_vm_object),
                AGXW_G17R_TAG);
        if (St->SharedCheckPages == NULL)
            St->SharedCheckPages = (uint64_t *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECT_PAGES * sizeof(uint64_t), AGXW_G17R_TAG);
        if (St->SharedCheckJournal == NULL)
            St->SharedCheckJournal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED,
                AGXW_G17R_OBJECT_PAGES * sizeof(struct ntasi_agx_uat_path_snapshot), AGXW_G17R_TAG);
        if (job == NULL || St->PendingQueue == NULL || St->SharedObjects == NULL ||
            St->SharedCheckPages == NULL || St->SharedCheckJournal == NULL)
        {
            if (job != NULL)
                ExFreePoolWithTag(job, AGXW_G17R_TAG);
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_ALLOCATION,
                           STATUS_INSUFFICIENT_RESOURCES, where, sizeof(*job));
            return STATUS_INVALID_PARAMETER;
        }
    }
    else
    {
        Vm->Pending = (AGXW_G17R_PENDING_SUBMIT *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, AGXW_G17R_PENDING * sizeof(AGXW_G17R_PENDING_SUBMIT),
            AGXW_G17R_TAG);
        Vm->Objects = (struct agxw_g17_vm_object *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECTS * sizeof(struct agxw_g17_vm_object),
            AGXW_G17R_TAG);
        Vm->CheckPages = (uint64_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECT_PAGES * sizeof(uint64_t), AGXW_G17R_TAG);
        Vm->CheckJournal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            AGXW_G17R_OBJECT_PAGES * sizeof(struct ntasi_agx_uat_path_snapshot), AGXW_G17R_TAG);
        if (job == NULL || Vm->Pending == NULL || Vm->Objects == NULL || Vm->CheckPages == NULL ||
            Vm->CheckJournal == NULL)
        {
            if (job != NULL)
                ExFreePoolWithTag(job, AGXW_G17R_TAG);
            if (Vm->Pending != NULL)
                ExFreePoolWithTag(Vm->Pending, AGXW_G17R_TAG);
            if (Vm->Objects != NULL)
                ExFreePoolWithTag(Vm->Objects, AGXW_G17R_TAG);
            if (Vm->CheckPages != NULL)
                ExFreePoolWithTag(Vm->CheckPages, AGXW_G17R_TAG);
            if (Vm->CheckJournal != NULL)
                ExFreePoolWithTag(Vm->CheckJournal, AGXW_G17R_TAG);
            Vm->Pending = NULL;
            Vm->Objects = NULL;
            Vm->CheckPages = NULL;
            Vm->CheckJournal = NULL;
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_ALLOCATION,
                           STATUS_INSUFFICIENT_RESOURCES, where, sizeof(*job));
            return STATUS_INVALID_PARAMETER;
        }
    }
    jvm.mapper = Vm->Mapper;
    jvm.context = Vm->Context;
    jvm.ttb0 = Vm->Ttb[0];
    jvm.ttb1 = Vm->Ttb[1];
    AgxwG17SessionPoolCounters(St->Adapter, &pool);
    start = KeQueryPerformanceCounter(&frequency);
    result = Header->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE
                 ? agxw_g17_job_open_compute(job, St->Boot, &St->JobOps, St->GfxData, &jvm, Payload, Bytes)
                 : agxw_g17_job_open_ex(job, St->Boot, &St->JobOps, St->GfxData, &jvm, Payload, Bytes,
                                        RenderResourcePlan);
    elapsedUs = AgxwG17rElapsedUs(start, frequency);
    Vm->Job = job; /* temporarily attached for refusal evidence; cleared below if unpublished */
    if (result != 0)
    {
        Vm->JobBroken = TRUE;
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_JOB_OPEN_FAILED, result,
                       where,
                       ((ULONGLONG)job->trace.failed_stage << 56) |
                           ((ULONGLONG)(job->trace.detail & 0xffffffu) << 32) |
                           (elapsedUs & 0xffffffffu));
        /* 0.19.18.0 C7: a first command the check refused is evidence too. */
        AgxwG17rNoteRefusal(St, Vm, VmId, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REFUSAL_SITE_OPEN, Header,
                            Payload, Bytes, Fence, ContextId);
        AgxwG17rRecordPool(St, where, &pool);
        if (job->published || job->faulted || St->Boot->faulted)
        {
            if (St->SharedContext != 0u)
            {
                St->SharedJob = job;
                St->SharedJobOwner = VmId;
            }
            AgxwG17rLose(St, job, result);
            AgxwG17rDropOutstanding(St);
        }
        else
        {
            if (St->SharedContext != 0u)
                Vm->Job = NULL; /* nothing published: SharedJob stays NULL for other VMs */
            AgxwG17rMarkIdleBrokenLocked(St, Vm, VmId, AGXW_G17_DDI_JOB_OPEN, where);
            AgxwG17rSchedulePersist(St, job, result);
        }
        return STATUS_INVALID_PARAMETER;
    }
    if (job->published)
        St->PublishedJobSeen = TRUE; /* boot 2, L8: from here a refused open's trace is never persisted */
    if (St->SharedContext != 0u)
    {
        St->SharedJob = job;
        St->SharedJobOwner = VmId;
        St->Vm[AGXW_VM_CONTEXT_COUNT].Job = NULL;
        Vm->PoolsAliased = TRUE;
        Vm->ObjectCount =
            AgxwG17rCollectObjects(St->Adapter, job, St->SharedObjects, AGXW_G17R_OBJECTS);
    }
    else
    {
        Vm->ObjectCount = AgxwG17rCollectObjects(St->Adapter, job, Vm->Objects, AGXW_G17R_OBJECTS);
    }
    Vm->Ordinal = 1u;
    Vm->FirstGeneration = 0u;
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_OPEN, AGXW_G17_REASON_OK, STATUS_SUCCESS, where,
                   ((ULONGLONG)Vm->ObjectCount << 48) |
                       ((ULONGLONG)(job->trace.allocations & 0xffffu) << 32) |
                       (elapsedUs & 0xffffffffu));
    AgxwG17rRecordBinding(St, AGXW_G17_DDI_JOB_OPEN, Vm, where);
    AgxwG17rRecordPool(St, where, &pool);
    /* The job core verified every leaf it wrote; this proves the km object
     * list matches what it mapped before anything depends on it. */
    (VOID)InterlockedIncrement(&St->ObjectsCheckFull);
    if (!AgxwG17rObjectsIntactLocked(St, Vm, VmId, AGXW_G17_DDI_JOB_OPEN, 0u))
    {
        AgxwG17rFirstRenderRefusedLocked(St, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    Vm->ObjectsVerified = TRUE;
    Vm->VerifiedObjectCount = Vm->ObjectCount;
    if (St->SharedContext != 0u)
        St->SharedObjectCount = Vm->ObjectCount;
    AgxwG17rCaptureDriverPdesLocked(St, Vm);
    return STATUS_SUCCESS;
}

/* DeviceLock held: on J313 (g14_v27_2), dynamic PB growth maps new 4 MiB chunks
 * into the active VM during submit or GrowTVB service. Refresh the shared object
 * census and PDE snapshots whenever the object count grows, and invalidate other
 * VMs' verified flags so their next hand-off maps any newly grown PB chunks. */
static VOID AgxwG17rSyncG14ObjectsLocked(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot)
{
    struct agxw_g17_vm_object *objs;
    uint32_t newCount;

    if (St == NULL || St->Boot == NULL || St->Boot->config.is_g14_v27_2 == 0u ||
        Vm == NULL || Vm->Job == NULL)
        return;
    objs = St->SharedObjects != NULL ? St->SharedObjects : Vm->Objects;
    if (objs == NULL)
        return;
    newCount = AgxwG17rCollectObjects(St->Adapter, Vm->Job, objs, AGXW_G17R_OBJECTS);
    if (newCount == 0u || newCount == Vm->ObjectCount)
        return;
    Vm->ObjectCount = newCount;
    Vm->ObjectsVerified = TRUE;
    Vm->VerifiedObjectCount = newCount;
    if (St->SharedContext != 0u)
        St->SharedObjectCount = newCount;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        if (v == Slot)
            continue;
        St->Vm[v].ObjectsVerified = FALSE;
        St->Vm[v].VerifiedObjectCount = 0u;
        AgxwG17rClearDriverPdeSnapLocked(&St->Vm[v]);
    }
    AgxwG17rCaptureDriverPdesLocked(St, Vm);
}

/* ---- The GPU after a power loss (resume from hibernation) ------------------------------
 *
 * The system image brings back this driver's memory and every client's page
 * tables, but not the GPU: its firmware, its context table and the job's queues
 * are gone. Every submit drained before the suspend, so no client lost work; the
 * session and its one job only have to be made again, and the next submit opens
 * that job the way the boot's first one did. */

/* DeviceLock held. Only while suspended: awake, the firmware keeps its power. */
static BOOLEAN AgxwG17rPowerLostLocked(AGXW_G17R_STATE *St)
{
    return St != NULL && St->Adapter != NULL &&
           InterlockedCompareExchange(&St->PowerSuspended, 0, 0) != 0 &&
           InterlockedCompareExchange(&St->Lost, 0, 0) == 0 &&
           AgxwG17SessionPowerLostLocked(St->Adapter) != AGXW_G17_POWER_KEPT;
}

/* The table the entry Index of the table at Cpu names, 0 for none. */
static uint64_t AgxwG17rNextTableLocked(AGXW_G17R_STATE *St, uint64_t Cpu, uint32_t Index)
{
    const uint64_t tableMask = NTASI_AGX_UAT_PTE_VALID | NTASI_AGX_UAT_PTE_TYPE;
    uint64_t entry;

    if (Cpu == 0u)
        return 0u;
    entry = ((volatile const uint64_t *)(ULONG_PTR)Cpu)[Index];
    if ((entry & tableMask) != tableMask)
        return 0u;
    return AgxwG17rResolveTableCpuLocked(St, entry & NTASI_AGX_UAT_OFFSET_MASK);
}

/* DeviceLock held, GPU without power: take the old job's objects out of the
 * tables below Root. Their memory is used again for other objects, and a job
 * open refuses a driver address that still maps another page. An entry that
 * names any other page is not this job's and stays. */
static VOID AgxwG17rForgetObjectsLocked(AGXW_G17R_STATE *St, uint64_t Root)
{
    const BOOLEAN clean = AgxwNeedsUatTableClean(St->Adapter);
    const uint64_t rootCpu = AgxwG17rResolveTableCpuLocked(St, Root);
    uint64_t leafCpu = 0u;
    uint64_t leafSpan = ~UINT64_C(0); /* the 32 MiB leafCpu covers */

    if (rootCpu == 0u)
        return;
    for (uint32_t i = 0u; i < St->SharedObjectCount; i++)
    {
        const struct agxw_g17_vm_object *o = &St->SharedObjects[i];

        for (uint32_t n = 0u; n < o->pages; n++)
        {
            const uint64_t va = o->va + (uint64_t)n * AGXW_G17R_PAGE;
            volatile uint64_t *leaf;

            if ((va >> 25u) != leafSpan)
            {
                leafSpan = va >> 25u;
                leafCpu = AgxwG17rNextTableLocked(
                    St, AgxwG17rNextTableLocked(St, rootCpu, (uint32_t)((va >> 36u) & 0x7ffu)),
                    (uint32_t)(leafSpan & 0x7ffu));
            }
            if (leafCpu == 0u)
                continue;
            leaf = (volatile uint64_t *)(ULONG_PTR)leafCpu + ((va >> 14u) & 0x7ffu);
            if ((*leaf & NTASI_AGX_UAT_PTE_VALID) == 0u ||
                (*leaf & NTASI_AGX_UAT_OFFSET_MASK) !=
                    o->physical + (uint64_t)n * AGXW_G17R_PAGE)
                continue;
            *leaf = 0u;
            if (clean)
                AgxwCleanDcachePoc((const VOID *)leaf, sizeof(*leaf));
        }
    }
    KeMemoryBarrier();
}

/* DeviceLock held, PASSIVE, power lost: forget the old session's job, start the
 * firmware again and leave the adapter as it is before its first job. Failure is
 * the loss every later submit reports (a TDR then resets the clients). */
static NTSTATUS AgxwG17rColdRestartLocked(AGXW_G17R_STATE *St)
{
    const BOOLEAN outstanding = St->InflightSlot != 0u || St->PendingCount != 0u ||
                                InterlockedCompareExchange(&St->Outstanding, 0, 0) != 0;
    const LONG64 now = (LONG64)KeQueryInterruptTime();
    const ULONG cause = AgxwG17SessionPowerLostLocked(St->Adapter);
    struct agxw_g17_job *old = St->SharedJob;
    NTSTATUS status;

    (VOID)InterlockedExchange(&St->TaWatchActive, 0);
    (VOID)InterlockedExchange(&St->FastPollNeeded, 0);
    (VOID)InterlockedExchange(&St->PersistPending, 0);
    St->TaWatchJob = NULL;
    St->PersistJob = NULL;
    St->TibJob = NULL;
    St->LastTib = AGXW_G17R_TIB_NONE;
    if (St->SharedObjects != NULL && St->SharedObjectCount != 0u)
    {
        for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
        {
            BOOLEAN duplicate = FALSE;

            if (!St->Vm[v].Assigned || !St->Vm[v].Published || St->Vm[v].Root == 0u)
                continue;
            for (ULONG prev = 1u; prev < v && !duplicate; prev++)
                duplicate = St->Vm[prev].Assigned && St->Vm[prev].Published &&
                            St->Vm[prev].Root == St->Vm[v].Root;
            if (!duplicate)
                AgxwG17rForgetObjectsLocked(St, St->Vm[v].Root);
        }
    }
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        AGXW_G17R_VM *vm = &St->Vm[v];

        AgxwG17rFreeVmMapperLocked(St, vm);
        vm->Job = NULL;
        vm->PoolsAliased = FALSE;
        vm->ObjectsVerified = FALSE;
        vm->VerifiedObjectCount = 0u;
        vm->ObjectCount = 0u;
        AgxwG17rClearDriverPdeSnapLocked(vm);
        vm->Ordinal = 0u;
        vm->FirstGeneration = 0u;
        vm->RanFenceValid = FALSE;
    }
    St->SharedObjectCount = 0u;
    St->SharedJob = NULL;
    St->SharedJobOwner = 0u;
    St->ActiveSlot = 0u;
    St->ActiveRoot = 0u;
    St->TtbatPublished = FALSE;
    if (old != NULL)
    {
        if (St->ReusableJob == NULL)
            St->ReusableJob = St->RetiredJob;
        else if (St->RetiredJob != NULL)
            ExFreePoolWithTag(St->RetiredJob, AGXW_G17R_TAG);
        St->RetiredJob = old;
    }
    St->LastServiceDrainedPending = FALSE;
    St->DeferredCrossVmDrain = FALSE;
    (VOID)InterlockedExchange64(&St->LastWorkTime, now);
    (VOID)InterlockedExchange64(&St->LastBoostWorkTime, 0);
    (VOID)InterlockedExchange64(&St->LastComputeTime, 0);
    (VOID)InterlockedExchange64(&St->LastRetireTime, now);
    (VOID)InterlockedExchange64(&St->LastIdlePoll, now);

    status = AgxwG17SessionColdRestartLocked(St->Adapter);
    AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_COLD_RESTART, status, cause,
                   ((ULONGLONG)(KeQueryInterruptTime() - (ULONGLONG)now) / 10u));
    if (NT_SUCCESS(status) && !outstanding)
    {
        /* Re-run PMP AGX handshake after S4 cold power loss once ApplePmp resumes. */
        (VOID)InterlockedExchange(&St->PmpAgxHandshook, 0);
        St->ColdRestartEnd = KeQueryInterruptTime();
        (VOID)InterlockedExchange(&St->ColdNotes, AGXW_G17R_COLD_FIRST_JOB | AGXW_G17R_COLD_PMP);
        return STATUS_SUCCESS;
    }
    /* Work that was still out when the power went can never report its end. */
    AgxwG17rLose(St, NULL, AGXW_G17_JOB_ERR_STATE);
    AgxwG17rDropOutstanding(St);
    return STATUS_DEVICE_HARDWARE_ERROR;
}

/* DeviceLock held, PASSIVE: the one way back from AgxwG17RenderSocHold (W1),
 * before the first use of the session. A session that is not held costs one
 * look. Failure is the loss every later submit reports. */
static NTSTATUS AgxwG17rSocReleaseLocked(AGXW_G17R_STATE *St)
{
    ULONGLONG start;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG result;

    if (!AgxwG17rSocHeld(St))
        return STATUS_SUCCESS;
    /* U10: held for the next driver, this one uses it no more. */
    if (InterlockedCompareExchange(&St->Adapter->G17HandoverHold, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;
    start = KeQueryInterruptTime();
    result = AgxwG17SessionSocReleaseLocked(St->Adapter);
    if (result == AGXW_G17_SOC_COLD)
        status = AgxwG17rColdRestartLocked(St); /* W8 */
    else if (result == AGXW_G17_SOC_LOST)
    {
        status = STATUS_DEVICE_HARDWARE_ERROR; /* W9 */
        AgxwG17rLose(St, St->SharedJob, AGXW_G17_JOB_ERR_STATE);
        AgxwG17rDropOutstanding(St);
    }
    if (result != AGXW_G17_SOC_KEPT) /* W13 */
        AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_SOC_RESTART, status, result,
                       (KeQueryInterruptTime() - start) / 10u);
    (VOID)InterlockedExchange64(&St->LastIdlePoll, (LONG64)KeQueryInterruptTime());
    (VOID)AgxwCompletionArmPoll(St->Adapter);
    AgxwG17SocSleepKick(St->Adapter);
    return status;
}

/* Publish one generation, render or compute by the header's type (F73: the
 * pending queue keeps the header). Returns STATUS_SUCCESS, a refusal
 * (nothing written; a compute's ENOTSUPP class is STATUS_NOT_SUPPORTED), or
 * a terminal failure (the session faulted; *Lost set). `Header` and
 * `ContextId` are the command's, for routing and refusal evidence. */
static NTSTATUS AgxwG17rPublish(AGXW_G17R_STATE *St, AGXW_G17R_VM *Vm, ULONG Slot,
                                ULONG OwnerSlot,
                                const struct ntasi_kmd_uapi_cmd_header *Header,
                                const void *Payload, uint32_t Bytes,
                                const struct agxw_g17_compute_resource_plan *ComputeResourcePlan,
                                const struct agxw_g17_render_resource_plan *RenderResourcePlan,
                                UINT Fence, ULONG ContextId, ULONG ContextGen, uint64_t UscExecBase,
                                AGXW_PRIMARY_WRITE_SET *PrimaryWrites,
                                BOOLEAN SkipPrimaryRevalidate,
                                BOOLEAN FinalInSubmit,
                                BOOLEAN *Lost)
{
    const ULONG ownerSlot = (OwnerSlot != 0u) ? OwnerSlot : Slot;
    const BOOLEAN crossSlotBarrier =
        (Vm->InflightCount > 0u && St->LastPublishedSlot != 0u &&
         St->LastPublishedSlot != ownerSlot);
    ULONG where = AGXW_G17R_WHERE(ownerSlot, Vm->Context, 0);
    const BOOLEAN compute = Header != NULL && Header->cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE;
    LARGE_INTEGER prepFreq = {0};
    LARGE_INTEGER prepStart = {0};
    BOOLEAN trackGeomSwitch = FALSE;
    uint32_t prevWidth = 0u, prevHeight = 0u;
    uint16_t prevLayers = 0u;
    uint64_t prevUtile = 0u;
    int result;

    *Lost = FALSE;
    if (Vm->Redirected || Vm->Stale || Vm->JobBroken)
    {
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT,
                       Vm->Stale ? AGXW_G17_REASON_ROOT_STALE : AGXW_G17_REASON_JOB_OPEN_FAILED,
                       STATUS_INVALID_DEVICE_STATE, where, Fence);
        return STATUS_INVALID_PARAMETER;
    }
    /* Fix 1d: every driver object, every page, PA and permission — skipped on
     * steady-state submits when already verified intact with zero intervening
     * VidMm root/PDE mutations on this VM. */
    if (!Vm->ObjectsVerified || Vm->VerifiedObjectCount != Vm->ObjectCount || Vm->ObjectCount == 0u)
    {
        (VOID)InterlockedIncrement(&St->ObjectsCheckFull);
        if (!AgxwG17rObjectsIntactLocked(St, Vm, Slot, AGXW_G17_DDI_JOB_SUBMIT,
                                         AGXW_G17_VM_CHECK_REASSERT_ON_MISMATCH))
            return STATUS_INVALID_PARAMETER;
        Vm->ObjectsVerified = TRUE;
        Vm->VerifiedObjectCount = Vm->ObjectCount;
        if (St->SharedContext != 0u)
            St->SharedObjectCount = Vm->ObjectCount;
        AgxwG17rCaptureDriverPdesLocked(St, Vm);
    }
    else
    {
        (VOID)InterlockedIncrement(&St->ObjectsCheckSkipped);
    }
    if (!SkipPrimaryRevalidate)
    {
        NTSTATUS status = AgxwPrimaryWritesValidateLocked(St->Adapter, PrimaryWrites, TRUE);
        if (!NT_SUCCESS(status)) return status;
    }
    if (!compute && !(AgxwG17rIsV27Recoverable(St->Boot) && Vm->Job->graphics_ready))
    {
        const BOOLEAN hadGraphics = Vm->Job->graphics_ready;
        const uint32_t prevGen = Vm->Job->generation;
        const uint32_t retainedTargets = Vm->Job->retired_target_count;
        const uint32_t cachedTargets = Vm->Job->target_cache_count;
        LARGE_INTEGER tgtFreq = {0};
        LARGE_INTEGER tgtStart = KeQueryPerformanceCounter(&tgtFreq);
        LARGE_INTEGER tgtEnd;
        trackGeomSwitch = hadGraphics && prevGen != 0u;
        prevWidth = Vm->Job->parameters.width;
        prevHeight = Vm->Job->parameters.height;
        prevLayers = Vm->Job->parameters.layers;
        prevUtile = Vm->Job->parameters.utile_config;
        result = agxw_g17_job_prepare_graphics_ex(Vm->Job, Payload, Bytes, RenderResourcePlan);
        if (result != 0)
            goto completed;
        tgtEnd = KeQueryPerformanceCounter(NULL);
        if (tgtFreq.QuadPart > 0 && tgtEnd.QuadPart > tgtStart.QuadPart)
        {
            LONG64 tgtUs = ((tgtEnd.QuadPart - tgtStart.QuadPart) * 1000000ll) / tgtFreq.QuadPart;
            (VOID)InterlockedIncrement64(&St->PrepTargetCount);
            (VOID)InterlockedExchangeAdd64(&St->PrepTargetTotalUs, tgtUs);
        }
        /* New graphics state, target-cache slot allocation, or target growth
         * adds mappings. Verify only the newly appended objects on the active
         * VM when the previously verified prefix is unchanged (avoiding ~77 MiB
         * full UAT re-walks during Start Menu / shell surface creation), and
         * invalidate other VMs' verified flags so their next hand-off aliases
         * the new objects. */
        if (!hadGraphics || retainedTargets != Vm->Job->retired_target_count ||
            cachedTargets != Vm->Job->target_cache_count)
        {
            struct agxw_g17_vm_object *objs =
                St->SharedObjects != NULL ? St->SharedObjects : Vm->Objects;
            const uint32_t prevCount =
                (Vm->ObjectsVerified && Vm->VerifiedObjectCount == Vm->ObjectCount)
                    ? Vm->ObjectCount
                    : 0u;
            BOOLEAN prefixUnchanged = FALSE;
            uint32_t newCount = AgxwG17rCollectObjectsPrefixCheck(
                St->Adapter, Vm->Job, objs, AGXW_G17R_OBJECTS, prevCount, &prefixUnchanged);
            for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
            {
                if (v == Slot)
                    continue;
                St->Vm[v].ObjectsVerified = FALSE;
                AgxwG17rClearDriverPdeSnapLocked(&St->Vm[v]);
                if (!prefixUnchanged)
                    St->Vm[v].VerifiedObjectCount = 0u;
            }
            Vm->ObjectCount = newCount;
            /* Containment: nothing of this command reached the firmware and
             * the check broke this VM (JobBroken). Objects appended by this
             * prepare are used by no generation in flight, so a failed slice
             * is a refusal; a failed full census may name objects of work in
             * flight in this VM, so it is one only with nothing in flight.
             * Every other VM re-verifies at its next hand-off (cleared above). */
            if (prefixUnchanged && newCount > prevCount)
            {
                if (!AgxwG17rObjectsSliceIntactLocked(St, Vm, Slot, AGXW_G17_DDI_JOB_SUBMIT, 0u,
                                                     prevCount, newCount - prevCount))
                {
                    if (AgxwG17rContainableLocked(St, Vm->Job))
                        return STATUS_INVALID_PARAMETER;
                    *Lost = TRUE;
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
            }
            else if (!(prefixUnchanged && newCount == prevCount))
            {
                (VOID)InterlockedIncrement(&St->ObjectsCheckFull);
                if (!AgxwG17rObjectsIntactLocked(St, Vm, Slot, AGXW_G17_DDI_JOB_SUBMIT, 0u))
                {
                    if (Vm->InflightCount == 0u && AgxwG17rContainableLocked(St, Vm->Job))
                        return STATUS_INVALID_PARAMETER;
                    *Lost = TRUE;
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
            }
            Vm->ObjectsVerified = TRUE;
            Vm->VerifiedObjectCount = Vm->ObjectCount;
            if (St->SharedContext != 0u)
                St->SharedObjectCount = Vm->ObjectCount;
            AgxwG17rCaptureDriverPdesLocked(St, Vm);
        }
    }
    /* 0.48.0.0: publish active host effort floor (Region C effort: 0xe4 on 25G76,
     * 0xe8 on 26B123) capped by fanless SMC thermal guard before ringing the
     * firmware doorbell so GFX1 boosts from 338 MHz P1 up to max P-state under load.
     * Keep isolated low-rate desktop ticks (e.g. 1 Hz Task Manager / clock / cursor
     * blink with >= 60 ms GPU idle gap and no queued/inflight work) at P1 instead of
     * spiking clocks to max P-state for a ~55 us repaint, while compute dispatches
     * and continuous rendering (>= 17 fps or back-to-back GPU-bound frames) boost
     * immediately. */
    {
        ULONGLONG now = KeQueryInterruptTime();
        ULONGLONG prevWork = (ULONGLONG)InterlockedExchange64(&St->LastWorkTime, (LONG64)now);
        ULONGLONG lastRetire = (ULONGLONG)InterlockedCompareExchange64(&St->LastRetireTime, 0, 0);
        ULONGLONG lastActive = (lastRetire > prevWork) ? lastRetire : prevWork;
        BOOLEAN burst = compute ||
                        St->PendingCount != 0u ||
                        Vm->InflightCount != 0u ||
                        (lastActive != 0ULL && now >= lastActive &&
                         (now - lastActive) < 60ULL * 10000ULL);
        if (burst)
        {
            (VOID)InterlockedExchange64(&St->LastBoostWorkTime, (LONG64)now);
            if (compute)
                (VOID)InterlockedExchange64(&St->LastComputeTime, (LONG64)now);
            if (St->BoostEffort != 0u && St->Boot != NULL)
            {
                ULONG cap = (ULONG)InterlockedCompareExchange(&St->ThermalEffortCap, 0, 0);
                ULONG eff = St->BoostEffort;
                if (cap < eff)
                    eff = cap;
                (VOID)agxw_g17_boot_set_effort(St->Boot, eff);
                AgxwG17rNotifyPmpBusy(St, TRUE);
            }
            if (St->Boot != NULL)
            {
                ULONG pCap = (ULONG)InterlockedCompareExchange(&St->ThermalPstateCap, 0, 0);
                ULONG pwrCap = (ULONG)InterlockedCompareExchange(&St->ThermalPowerCapMw, 0, 0);
                (VOID)agxw_g17_boot_set_pstate_cap(St->Boot, pCap, pwrCap);
            }
        }
    }
    AgxwG17SessionFollowPowerCap(St->Adapter);
    prepStart = KeQueryPerformanceCounter(&prepFreq);
    if (St->Boot != NULL && St->Boot->config.is_g14_v27_2 != 0u)
    {
        if (UscExecBase != 0u)
            agxw_g14_v27_2_job_set_usc_base(Vm->Job, UscExecBase);
        if (!crossSlotBarrier && Header != NULL)
            agxw_g14_v27_2_job_set_barriers_ctx(Vm->Job, Fence, ContextId, Header->vdm_barrier,
                                                Header->cdm_barrier);
    }
    else if (St->Boot != NULL && St->Boot->config.is_g15c)
    {
        if (Header != NULL)
        {
            agxw_g15_job_set_barriers_ctx(Vm->Job, Fence,
                                          ((uint64_t)ContextGen << 32) | (uint64_t)ContextId,
                                          Header->vdm_barrier, Header->cdm_barrier);
        }
        if (crossSlotBarrier)
            agxw_g15_job_set_cross_slot_barrier(Vm->Job);
    }
    else if (!compute && !crossSlotBarrier && Header != NULL)
    {
        agxw_g17_job_set_barriers(Vm->Job, Header->vdm_barrier, Header->cdm_barrier);
    }
    AgxwG17SessionReportWork(St->Adapter, TRUE);
    result = compute ? agxw_g17_job_submit_compute_ex(Vm->Job, Payload, Bytes,
                                                      ComputeResourcePlan, Fence)
                     : agxw_g17_job_submit_ex(Vm->Job, Payload, Bytes, RenderResourcePlan,
                                              Fence, NULL);
    if (result == 0 && St->Boot != NULL && St->Boot->config.is_g14_v27_2 != 0u)
        AgxwG17rSyncG14ObjectsLocked(St, Vm, Slot);
completed:
    if (result == 0)
    {
        LARGE_INTEGER doorbellQpc = KeQueryPerformanceCounter(NULL);
        const uint32_t submittedGen =
            compute ? Vm->Job->compute_submitted_generation : Vm->Job->submitted_generation;
        const LONGLONG fragQpc =
            (!compute && Vm->InflightCount == 0u &&
             Vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_TA)
                ? 0
                : doorbellQpc.QuadPart;
        if (trackGeomSwitch &&
            (prevWidth != Vm->Job->parameters.width ||
             prevHeight != Vm->Job->parameters.height ||
             prevLayers != Vm->Job->parameters.layers ||
             prevUtile != Vm->Job->parameters.utile_config))
            (VOID)InterlockedIncrement(&St->TargetGeomSwitches);
        if (!compute)
        {
            (VOID)InterlockedExchange(&St->TargetCacheHits,
                                      Vm->Job->target_cache_hits > (uint64_t)MAXLONG
                                          ? MAXLONG
                                          : (LONG)Vm->Job->target_cache_hits);
            (VOID)InterlockedExchange(&St->TargetCacheMisses,
                                      Vm->Job->target_cache_misses > (uint64_t)MAXLONG
                                          ? MAXLONG
                                          : (LONG)Vm->Job->target_cache_misses);
            (VOID)InterlockedExchange(&St->EarlyTilingHits,
                                      Vm->Job->early_tiling_no_barrier > (uint64_t)MAXLONG
                                          ? MAXLONG
                                          : (LONG)Vm->Job->early_tiling_no_barrier);
            (VOID)InterlockedExchange(&St->EarlyTilingSlotWaits,
                                      Vm->Job->early_tiling_slot_barrier > (uint64_t)MAXLONG
                                          ? MAXLONG
                                          : (LONG)Vm->Job->early_tiling_slot_barrier);
        }
        if (prepFreq.QuadPart > 0 && doorbellQpc.QuadPart > prepStart.QuadPart)
        {
            LONG64 prepUs = ((doorbellQpc.QuadPart - prepStart.QuadPart) * 1000000ll) / prepFreq.QuadPart;
            (VOID)InterlockedIncrement64(&St->PrepCount);
            (VOID)InterlockedExchangeAdd64(&St->PrepTotalUs, prepUs);
        }
        AgxwPrimaryWritesPublishedLocked(PrimaryWrites);
        AgxwG17rVmPushInflight(St, Vm, Slot, ownerSlot, Fence, submittedGen, compute, FinalInSubmit,
                               doorbellQpc.QuadPart, fragQpc, PrimaryWrites);
        St->LastPublishedSlot = ownerSlot;
        if (compute && Payload != NULL && Bytes >= sizeof(struct ntasi_kmd_uapi_cmd_compute))
        {
            struct ntasi_kmd_uapi_cmd_compute cc;
            const uint32_t pushedIdx =
                (Vm->InflightTail + AGXW_G17R_MAX_INFLIGHT - 1u) &
                (AGXW_G17R_MAX_INFLIGHT - 1u);
            AGXW_G17R_INFLIGHT_SLOT *pslot = &Vm->InflightSlots[pushedIdx];
            uint32_t tsRaw[4] = {0u, 0u, 0u, 0u};
            RtlCopyMemory(&cc, Payload, sizeof(cc));
            pslot->CdmBase = cc.cdm_ctrl_stream_base;
            pslot->ComputeClass =
                AgxwG17rClassifyComputePayload(Payload, Bytes);
            pslot->IsLongCompute =
                AgxwG17rIsLongComputePayload(Payload, Bytes);
            if (Bytes >= 0x40u)
            {
                RtlCopyMemory(tsRaw, (const uint8_t *)Payload + 0x30u, sizeof(tsRaw));
                if (tsRaw[0] != 0u)
                    pslot->TsPa[0] = AgxwG17rResolveTimestampVaPaLocked(St, Vm, tsRaw[0], tsRaw[1]);
                if (tsRaw[2] != 0u)
                    pslot->TsPa[1] = AgxwG17rResolveTimestampVaPaLocked(St, Vm, tsRaw[2], tsRaw[3]);
                if (pslot->TsPa[0] != 0u || pslot->TsPa[1] != 0u)
                    pslot->HasTs = TRUE;
            }
        }
        else if (!compute && Payload != NULL && Bytes >= 0xf0u)
        {
            const uint32_t pushedIdx =
                (Vm->InflightTail + AGXW_G17R_MAX_INFLIGHT - 1u) &
                (AGXW_G17R_MAX_INFLIGHT - 1u);
            AGXW_G17R_INFLIGHT_SLOT *pslot = &Vm->InflightSlots[pushedIdx];
            uint32_t tsRaw[8] = {0u};
            RtlCopyMemory(tsRaw, (const uint8_t *)Payload + 0xd0u, sizeof(tsRaw));
            for (uint32_t ti = 0u; ti < 4u; ti++)
            {
                if (tsRaw[ti * 2u] != 0u)
                {
                    pslot->TsPa[ti] = AgxwG17rResolveTimestampVaPaLocked(
                        St, Vm, tsRaw[ti * 2u], tsRaw[ti * 2u + 1u]);
                    if (pslot->TsPa[ti] != 0u)
                        pslot->HasTs = TRUE;
                }
            }
        }
        if (St->SharedContext != 0u)
            St->InflightSlot = Slot;
        /* Inline fast TA->Fragment handoff: poll briefly (AgxwTaInlineUs,
         * default 80 us) only when this is the final command of the submit and
         * nothing is queued behind it, so multi-command submits immediately
         * pipeline subsequent passes onto the hardware ring without stalling. */
        if (FinalInSubmit && !compute && Vm->InflightCount == 1u &&
            Vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_TA &&
            St->PendingCount == 0u && Vm->PendingCount == 0u &&
            St->TaInlineMaxUs >= 5u)
        {
            const ULONG maxSteps = St->TaInlineMaxUs / 5u;
            for (ULONG taStep = 0u; taStep < maxSteps; taStep++)
            {
                uint64_t inlineTag = 0u;
                int svc;

                KeStallExecutionProcessor(5u);
                svc = agxw_g17_job_service(Vm->Job, &inlineTag);
                if (svc == AGXW_G17_JOB_ERR_HALTED)
                    break; /* still in flight: the next service pass recovers it */
                if (svc < 0)
                {
                    Vm->InflightSlots[Vm->InflightHead].PrimaryWrites = NULL;
                    AgxwG17rVmPopInflight(St, Vm, Slot);
                    if (St->InflightSlot == Slot && Vm->InflightCount == 0u)
                    {
                        St->InflightSlot = 0u;
                        St->LastPublishedSlot = 0u;
                    }
                    Vm->JobBroken = TRUE;
                    (VOID)KeSetEvent(&St->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
                    AgxwG17rSyncFastPollLocked(St, TRUE);
                    *Lost = TRUE;
                    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_JOB_FAULTED,
                                   svc, where,
                                   ((ULONGLONG)Vm->Job->trace.failed_stage << 32) | Fence);
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
                if (Vm->Job->inflight_phase != AGXW_G17_JOB_PHASE_TA)
                {
                    LARGE_INTEGER taDoneQpc = KeQueryPerformanceCounter(NULL);
                    AGXW_G17R_INFLIGHT_SLOT *headSlot = &Vm->InflightSlots[Vm->InflightHead];
                    const struct agxw_g17_job_generation *genRec =
                        agxw_g17_job_generation_record(Vm->Job, submittedGen);
                    uint64_t hwTaDelta = AgxwG17rReadHwTimestampDelta(
                        Vm->Job, submittedGen, FALSE, genRec != NULL ? genRec->split_ta_end : 0u);
                    if (hwTaDelta != 0u)
                    {
                        (VOID)InterlockedIncrement64(&St->HwTaCount);
                        (VOID)InterlockedExchangeAdd64(&St->HwTaTotalTicks, (LONG64)hwTaDelta);
                    }
                    if (prepFreq.QuadPart > 0 && taDoneQpc.QuadPart > doorbellQpc.QuadPart)
                    {
                        LONG64 taUs = ((taDoneQpc.QuadPart - doorbellQpc.QuadPart) * 1000000ll) /
                                      prepFreq.QuadPart;
                        (VOID)InterlockedIncrement64(&St->TaCount);
                        (VOID)InterlockedExchangeAdd64(&St->TaTotalUs, taUs);
                    }
                    headSlot->SplitTaRecorded = TRUE;
                    headSlot->FragQpc = taDoneQpc.QuadPart;
                    AgxwG17rVmSyncHead(Vm);
                    (VOID)InterlockedIncrement(&St->TaInlineHits);
                    break;
                }
            }
            if (Vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_TA)
                (VOID)InterlockedIncrement(&St->TaInlineMisses);
        }
        AgxwG17rColdNote(St, AGXW_G17R_COLD_FIRST_JOB, AGXW_G17_DDI_JOB_SUBMIT,
                         AGXW_G17_REASON_COLD_FIRST_JOB, STATUS_SUCCESS,
                         (InterlockedCompareExchange(&St->PmpAgxHandshook, 0, 0) != 0 ? 1u : 0u) |
                             (InterlockedCompareExchange(&St->PmpLastBusySent, 0, 0) > 0 ? 2u : 0u) |
                             (compute ? 0u : 4u));
        if (Vm->Submits++ == 0u)
        {
            Vm->JournaledFence = Fence; /* A9: its first service pass is journaled */
            AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                           where, ((ULONGLONG)Vm->Job->generation << 32) | Fence);
        }
        if (!compute)
            AgxwG17rNoteTib(St, Vm, Slot);
        return STATUS_SUCCESS;
    }
    AgxwG17rReportWorkEndLocked(St);
    if (Vm->Job->faulted || St->Boot->faulted)
    {
        *Lost = TRUE;
        AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REASON_JOB_FAULTED, result, where,
                       ((ULONGLONG)Vm->Job->trace.failed_stage << 32) | Fence);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    AgxwG17rRecord(St, AGXW_G17_DDI_JOB_SUBMIT,
                   compute ? AGXW_G17_REASON_COMPUTE_REFUSED : AGXW_G17_REASON_JOB_SUBMIT_REFUSED,
                   result, where, ((ULONGLONG)Vm->Job->generation << 32) | Fence);
    /* 0.19.18.0: what the command check found, and the command itself. */
    AgxwG17rNoteRefusal(St, Vm, Slot, AGXW_G17_DDI_JOB_SUBMIT, AGXW_G17_REFUSAL_SITE_SUBMIT, Header,
                        Payload, Bytes, Fence, ContextId);
    /* F76: ENOTSUPP (Mesa drops the batch) apart from everything else. */
    return compute && result == AGXW_G17_JOB_ERR_UNSUPPORTED ? STATUS_NOT_SUPPORTED
                                                             : STATUS_INVALID_PARAMETER;
}

/* Boot 2, M3's call (b) (integration/j813-paging-model/FAILURE-MODES-boot2-
 * fence.md W6-W10), DeviceLock held, non-blocking: TRUE while any VM bound to
 * Process, live or retained, may still have the GPU use its memory: a
 * generation in flight or queued, a job whose last retirement
 * agxw_g17_job_retirement_proven cannot prove, a faulted job, a broken VM, or
 * any job of a lost session. FALSE without a session or a process. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderProcessInflightLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    BOOLEAN lost;
    ULONG v;

    if (st == NULL || Process == NULL)
        return FALSE;
    lost = InterlockedCompareExchange(&st->Lost, 0, 0) != 0;
    for (v = 1; v < AGXW_G17R_SLOTS; v++)
    {
        AGXW_G17R_VM *vm = &st->Vm[v];

        if (vm->Process != Process || (!vm->Assigned && !vm->Retained))
            continue;
        /* Containment: a broken VM is busy only through what follows (work
         * in flight or queued, a job not proven retired or faulted); broken
         * alone, it made the process's next page-table change wait 11 s and
         * then take the GPU off (AgxwPagingWalkedIdleWaitLocked). */
        if (vm->Inflight || vm->AliasInflightCount != 0u || vm->PendingCount != 0u ||
            (vm->JobBroken && st->LegacyGlobalLose && !vm->Recovered))
            return TRUE;
        if (vm->Job != NULL &&
            (lost || vm->Job->faulted || !agxw_g17_job_retirement_proven(vm->Job)))
            return TRUE;
    }
    return FALSE;
}

/* DeviceLock held, non-blocking: TRUE while the queue's head waits for Process's
 * shader helper page and nothing of Process runs or is unproven, so what it has
 * queued is the only thing that makes it busy. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderProcessHeldLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || Process == NULL || st->HelperHoldSlot == 0u ||
        st->HelperHoldSlot >= AGXW_G17R_SLOTS || st->PendingCount == 0u ||
        st->InflightSlot != 0u || st->Vm[st->HelperHoldSlot].Process != Process ||
        InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
        return FALSE;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        const AGXW_G17R_VM *vm = &st->Vm[v];

        if (vm->Process != Process || (!vm->Assigned && !vm->Retained))
            continue;
        if (vm->Inflight || vm->AliasInflightCount != 0u ||
            (vm->Job != NULL &&
             (vm->Job->faulted || !agxw_g17_job_retirement_proven(vm->Job))))
            return FALSE;
    }
    return TRUE;
}

/* DeviceLock held (AgxwDestroyProcess): reclaim all UAT tables owned by a
 * destroyed process once zero assigned/retained/active/inflight VMs remain. */
_Use_decl_annotations_
VOID AgxwG17RenderDestroyProcessLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || st->Tables == NULL || Process == NULL ||
        InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
        return;
    if (st->ActiveSlot != 0u && st->ActiveSlot < AGXW_G17R_SLOTS &&
        st->Vm[st->ActiveSlot].Process == Process)
        return;
    if (st->InflightSlot != 0u && st->InflightSlot < AGXW_G17R_SLOTS &&
        st->Vm[st->InflightSlot].Process == Process)
        return;
    for (ULONG v = 1u; v < AGXW_G17R_SLOTS; v++)
    {
        if ((st->Vm[v].Assigned || st->Vm[v].Retained) && st->Vm[v].Process == Process)
            return;
    }
    for (ULONG i = 0u; i < st->TableCount; i++)
    {
        if (!st->Tables[i].Free && st->Tables[i].OwnerProcess == Process)
        {
            st->Tables[i].Free = TRUE;
            st->Tables[i].OwnerProcess = NULL;
            st->Tables[i].Reachable = FALSE;
            st->TableFreeCount++;
            st->TableFreeTlbiNeeded = TRUE;
        }
    }
}

_Use_decl_annotations_
VOID AgxwG17RenderPrepareIdleWaitLocked(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st != NULL)
        (VOID)KeClearEvent(&st->WorkRetiredEvent);
}

_Use_decl_annotations_
VOID AgxwG17RenderWaitIdleEvent(PAGXW_ADAPTER Adapter, LONGLONG Timeout100ns)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LARGE_INTEGER due;

    due.QuadPart = Timeout100ns < 0 ? Timeout100ns : -10000ll;
    if (st != NULL)
        (VOID)KeWaitForSingleObject(&st->WorkRetiredEvent, Executive, KernelMode, FALSE, &due);
    else
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &due);
}

_Use_decl_annotations_
VOID AgxwG17RenderNotifyIrqProgress(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st != NULL)
        (VOID)KeSetEvent(&st->IrqProgressEvent, IO_NO_INCREMENT, FALSE);
}

_Use_decl_annotations_
VOID AgxwG17RenderWaitFenceClear(PAGXW_ADAPTER Adapter, UINT Fence, ULONGLONG Deadline100ns)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    /* Lockless fast path when no older G17 fence is held (records A8 hold once). */
    if (!AgxwG17RenderHoldsFence(Adapter, Fence))
        return;

    while (!Adapter->Stopping && Adapter->Started &&
           InterlockedCompareExchange(&st->Lost, 0, 0) == 0)
    {
        uint64_t snapshot =
            (uint64_t)InterlockedCompareExchange64(&st->FenceSnapshot, 0, 0);
        if (!agxw_vm_g17_fence_holds(snapshot, (uint32_t)Fence))
            break;
        if (KeQueryInterruptTime() >= Deadline100ns)
            break;

        if (AgxwCompletionIsCurrentWorker(Adapter))
        {
            /* Running on CompletionThread / HardwareCompletionPollWorker (e.g.
             * PreemptHeldSubmitList replay): sleeping for WorkRetiredEvent
             * would self-deadlock until Deadline100ns because this thread is
             * the sole servicer of G17 completions. Service directly here and
             * wake immediately on IrqProgressEvent when the GPU IRQ arrives. */
            AgxwG17RenderService(Adapter);
            snapshot = (uint64_t)InterlockedCompareExchange64(&st->FenceSnapshot, 0, 0);
            if (!agxw_vm_g17_fence_holds(snapshot, (uint32_t)Fence))
                break;
            if (Adapter->Stopping || !Adapter->Started ||
                InterlockedCompareExchange(&st->Lost, 0, 0) != 0 ||
                KeQueryInterruptTime() >= Deadline100ns)
                break;
            if (AgxwG17RenderHasTaWatch(Adapter))
            {
                ULONG taUs = 0u;
                while (taUs < 200u)
                {
                    if (Adapter->Stopping || !Adapter->Started ||
                        AgxwG17IrqRingHasPending(Adapter) ||
                        !AgxwG17RenderHasTaWatch(Adapter) ||
                        AgxwG17RenderPeekTaReady(Adapter))
                        break;
                    KeStallExecutionProcessor(10u);
                    taUs += 10u;
                }
                if (AgxwG17IrqRingHasPending(Adapter) ||
                    AgxwG17RenderPeekTaReady(Adapter))
                    continue;
            }
            (VOID)KeClearEvent(&st->IrqProgressEvent);
            KeMemoryBarrier();
            if (AgxwG17IrqRingHasPending(Adapter) ||
                (st->Boot != NULL && agxw_g17_boot_reports_need_wake(st->Boot)))
                continue;
            {
                LARGE_INTEGER due;
                due.QuadPart = (AgxwG17RenderNeedsTimerFastPoll(Adapter) ||
                                AgxwG17RenderNeedsFastPoll(Adapter))
                                   ? -2500ll
                                   : -10000ll;
                (VOID)KeWaitForSingleObject(
                    &st->IrqProgressEvent, Executive, KernelMode, FALSE, &due);
            }
        }
        else
        {
            BOOLEAN stillHeld;

            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            snapshot = (uint64_t)InterlockedCompareExchange64(&st->FenceSnapshot, 0, 0);
            stillHeld = agxw_vm_g17_fence_holds(snapshot, (uint32_t)Fence) ? TRUE : FALSE;
            if (stillHeld)
                AgxwG17RenderPrepareIdleWaitLocked(Adapter);
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();
            if (!stillHeld)
                break;
            if (AgxwG17IrqRingHasPending(Adapter) ||
                AgxwG17RenderNeedsFastPoll(Adapter) ||
                AgxwG17RenderNeedsTimerFastPoll(Adapter))
                (VOID)AgxwCompletionWakeFromG17Irq(Adapter);
            else if (InterlockedCompareExchange(
                         &Adapter->HardwareCompletionPollTimerArmed, 0, 0) == 0)
                (VOID)AgxwCompletionArmPoll(Adapter);
            AgxwG17RenderWaitIdleEvent(Adapter, -10000ll);
        }
    }
}

BOOLEAN AgxwG17RenderVmBusyLocked(PAGXW_ADAPTER Adapter, uint32_t VmId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || VmId == 0u || VmId >= AGXW_G17R_SLOTS)
        return FALSE;
    return (st->Vm[VmId].Inflight || st->Vm[VmId].AliasInflightCount != 0u ||
            st->Vm[VmId].PendingCount != 0u) ? TRUE : FALSE;
}

BOOLEAN AgxwG17RenderHasLongComputeLocked(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL)
        return FALSE;
    for (uint32_t s = 1u; s < AGXW_G17R_SLOTS; s++)
    {
        const AGXW_G17R_VM *vm = &st->Vm[s];
        for (uint32_t k = 0u; k < vm->InflightCount; k++)
        {
            const uint32_t idx = (vm->InflightHead + k) & (AGXW_G17R_MAX_INFLIGHT - 1u);
            if (vm->InflightSlots[idx].IsLongCompute)
                return TRUE;
        }
        if (st->SharedContext == 0u && vm->Pending != NULL)
        {
            for (uint32_t k = 0u; k < vm->PendingCount; k++)
            {
                const AGXW_G17R_PENDING_SUBMIT *p =
                    &vm->Pending[(vm->PendingHead + k) % AGXW_G17R_PENDING];
                if (p->Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE &&
                    AgxwG17rIsLongComputePayload(p->Payload, p->Bytes))
                    return TRUE;
            }
        }
    }
    if (st->SharedContext != 0u && st->PendingQueue != NULL)
    {
        for (uint32_t k = 0u; k < st->PendingCount; k++)
        {
            const AGXW_G17R_PENDING_SUBMIT *p =
                &st->PendingQueue[(st->PendingHead + k) % AGXW_G17R_PENDING_GLOBAL];
            if (p->Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE &&
                AgxwG17rIsLongComputePayload(p->Payload, p->Bytes))
                return TRUE;
        }
    }
    return FALSE;
}

LONG AgxwG17RenderGpuTempDeciC(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG gpuDc, dieDc;

    if (st == NULL)
        return 0;
    AgxwG17rQueueSmcThermal(st);
    gpuDc = InterlockedCompareExchange(&st->GpuTempDeciC, 0, 0);
    if (gpuDc > 0)
        return gpuDc;
    /* Some SoCs (e.g. T6031 / Mac15,9) do not populate SMC Tg04 while TVD0
     * carries the live SoC/GPU virtual die temperature. */
    dieDc = InterlockedCompareExchange(&st->DieTempDeciC, 0, 0);
    return dieDc > 0 ? dieDc : 0;
}

ULONG AgxwG17RenderSmcFanRpm(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG rpm;

    if (st == NULL)
        return 0u;
    AgxwG17rQueueSmcThermal(st);
    rpm = InterlockedCompareExchange(&st->SmcFanRpm, 0, 0);
    return rpm > 0 ? (ULONG)rpm : 0u;
}

ULONG AgxwG17RenderSmcMaxFanRpm(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG rpm;

    if (st == NULL)
        return 0u;
    rpm = InterlockedCompareExchange(&st->SmcMaxFanRpm, 0, 0);
    return rpm > 0 ? (ULONG)rpm : 0u;
}

ULONG AgxwG17RenderSmcPowerDeciW(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LONG dw;

    if (st == NULL)
        return 0u;
    dw = InterlockedCompareExchange(&st->SmcPowerDeciW, 0, 0);
    return dw > 0 ? (ULONG)dw : 0u;
}

/* Boot 2, M3's call (a) (FAILURE-MODES-boot2-fence.md W1-W5): an accepted
 * submit of Vm, queued or published: its process is walked from now on.
 * DeviceLock held. */
static VOID AgxwG17rNoteWalkedLocked(AGXW_G17R_STATE *St, const AGXW_G17R_VM *Vm)
{
    ULONG i;

    if (Vm->Context != 0u && Vm->Context < 64u)
        St->ContextsWalked |= UINT64_C(1) << Vm->Context; /* M3 (c) */
    if (Vm->Process == NULL || St->WalkedProcessOverflow)
        return;
    for (i = 0; i < St->WalkedProcessCount; i++)
        if (St->WalkedProcesses[i] == Vm->Process)
            return;
    if (St->WalkedProcessCount < AGXW_G17R_WALKED_PROCESSES)
        St->WalkedProcesses[St->WalkedProcessCount++] = Vm->Process;
    else
        St->WalkedProcessOverflow = TRUE;
}

/* M3's call (a), DeviceLock held, non-blocking: TRUE once any VM ever bound
 * to Process had an accepted G17 submit, until reboot (DestroyDevice and a
 * loss included). Past the table, every process. FALSE without a session or
 * a process: nothing can walk. */
_Use_decl_annotations_
BOOLEAN AgxwG17RenderProcessWalkedLocked(PAGXW_ADAPTER Adapter, HANDLE Process)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONG i;

    if (st == NULL || Process == NULL)
        return FALSE;
    if (st->WalkedProcessOverflow)
        return TRUE;
    for (i = 0; i < st->WalkedProcessCount; i++)
        if (st->WalkedProcesses[i] == Process)
            return TRUE;
    return FALSE;
}

_Use_decl_annotations_
NTSTATUS AgxwG17RenderSubmitLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context,
                                   uint32_t VmId, const uint8_t *Cmdbuf, uint32_t CmdbufSize,
                                   const struct agxw_submit_private *Private, uint32_t PrivateBytes,
                                   UINT SubmissionFenceId, BOOLEAN *ArmPoll,
                                   BOOLEAN *WakeTaWatch)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    struct agxw_g17_compute_resource_plan curComputePlan;
    struct agxw_g17_render_resource_plan curRenderPlan;
    AGXW_G17R_VM *vm;
    uint32_t cmdOffset = 0u;
    uint32_t cmdCount = 0u;
    uint32_t vdmCount = 0u;
    uint32_t cdmCount = 0u;
    BOOLEAN haveComputePlan = FALSE, computePlanPending = FALSE;
    BOOLEAN haveRenderPlan = FALSE, renderPlanPending = FALSE;
    ULONG where;
    BOOLEAN first = FALSE, lost = FALSE;
    BOOLEAN busyQueue = FALSE, helperMissing = FALSE, openFirst = FALSE;
    BOOLEAN publishedAny = FALSE, finalPublished = FALSE, queuedAny = FALSE;
    uint64_t uscExecBase = 0u;
    NTSTATUS status;
    AGXW_PRIMARY_WRITE_SET *primaryWrites = NULL;

    RtlZeroMemory(&curComputePlan, sizeof(curComputePlan));
    RtlZeroMemory(&curRenderPlan, sizeof(curRenderPlan));
    if (ArmPoll != NULL)
        *ArmPoll = FALSE;
    if (WakeTaWatch != NULL)
        *WakeTaWatch = FALSE;
    if (st == NULL || Context == NULL || Cmdbuf == NULL || ArmPoll == NULL || VmId == 0u ||
        VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_INVALID_DEVICE_STATE;
    /* Stage E (FULL-NO-PRODUCER-FAILURES.md FP15): in the no-GPU-producer
     * state every submit stops here, before any job open, rebind, compute
     * check, write set or publish below. */
    status = AgxwUnifiedNoProducerRefuse(Adapter, Cmdbuf, CmdbufSize, Private, PrivateBytes,
                                      SubmissionFenceId);
    if (!NT_SUCCESS(status))
        return status;
    vm = &st->Vm[VmId];
    where = AGXW_G17R_WHERE(VmId, vm->Context, Context->ContextId);
    {
        struct agxw_context_slot ctxSlot;
        if (agxw_context_lookup(&Adapter->ContextTable, Context->ContextId,
                                Context->Generation, &ctxSlot) == AGXW_CONTEXT_OK)
            uscExecBase = ctxSlot.description.usc_exec_base;
    }
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_LOST,
                       STATUS_DEVICE_HARDWARE_ERROR, where, SubmissionFenceId);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    status = AgxwG17rSocReleaseLocked(st);
    if (!NT_SUCCESS(status))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_LOST, status, where,
                       SubmissionFenceId);
        return status;
    }
    /* A submit may come before the explicit resume (see below): after a power
     * loss it must not reach the session that went with it. */
    if (AgxwG17rPowerLostLocked(st))
    {
        status = AgxwG17rColdRestartLocked(st);
        (VOID)InterlockedExchange(&st->PowerSuspended, 0);
        if (!NT_SUCCESS(status))
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_LOST, status, where,
                           SubmissionFenceId);
            return status;
        }
    }
    /* Parse 1..AGXW_G17R_MAX_COMMANDS hardware RENDER/COMPUTE commands, each
     * optionally preceded by DRM_ASAHI_SET_RENDER_RESOURCES or
     * DRM_ASAHI_SET_COMPUTE_RESOURCES software commands describing per-program
     * USC storage demand. */
    if (CmdbufSize < sizeof(struct ntasi_kmd_uapi_cmd_header))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                       STATUS_INVALID_PARAMETER, where, CmdbufSize);
        return STATUS_INVALID_PARAMETER;
    }
    while (cmdOffset < CmdbufSize)
    {
        struct ntasi_kmd_uapi_cmd_header header;
        if ((uint64_t)cmdOffset + sizeof(header) > (uint64_t)CmdbufSize)
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                           STATUS_INVALID_PARAMETER, where,
                           cmdOffset | ((ULONGLONG)CmdbufSize << 32));
            return STATUS_INVALID_PARAMETER;
        }
        RtlCopyMemory(&header, Cmdbuf + cmdOffset, sizeof(header));
        if (header.cmd_type == AGXW_G17_UAPI_CMD_SET_RENDER_RESOURCES)
        {
            const uint32_t resBytes = header.size;
            int planErr;
            if (agxw_g17_single_command_barriers(header.vdm_barrier, header.cdm_barrier) != 0 ||
                (uint64_t)cmdOffset + (uint64_t)sizeof(header) + (uint64_t)resBytes +
                    (uint64_t)sizeof(header) > (uint64_t)CmdbufSize)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                               STATUS_INVALID_PARAMETER, where,
                               resBytes | ((ULONGLONG)CmdbufSize << 32));
                return STATUS_INVALID_PARAMETER;
            }
            RtlZeroMemory(&curRenderPlan, sizeof(curRenderPlan));
            {
                uint32_t numClusters = 1u;
                uint32_t coresPerCluster = 10u;
                if (st->Boot != NULL)
                {
                    const uint32_t id1 = st->Boot->trace.id_counts_1;
                    const uint32_t dies = (id1 >> 16) & 0xfu;
                    const uint32_t cpd = (id1 >> 8) & 0xffu;
                    const uint32_t cores = id1 & 0xffu;
                    if (dies != 0u && cpd != 0u)
                        numClusters = dies * cpd;
                    if (cores != 0u)
                        coresPerCluster = cores;
                }
                planErr = agxw_g17_render_plan_resources_ex(
                    Cmdbuf + cmdOffset + sizeof(header), resBytes,
                    UINT64_C(19) * UINT64_C(0x200000),
                    numClusters, coresPerCluster, &curRenderPlan);
            }
            if (planErr != 0)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_JOB_SUBMIT_REFUSED, planErr,
                               where, resBytes);
                return planErr == AGXW_G17_RENDER_PLAN_ENOTSUPP ? STATUS_NOT_SUPPORTED
                                                                : STATUS_INVALID_PARAMETER;
            }
            haveRenderPlan = TRUE;
            renderPlanPending = TRUE;
            cmdOffset += (uint32_t)sizeof(header) + resBytes;
            continue;
        }
        if (header.cmd_type == AGXW_G17_UAPI_CMD_SET_COMPUTE_RESOURCES)
        {
            const uint32_t resBytes = header.size;
            int planErr;
            if (agxw_g17_single_command_barriers(header.vdm_barrier, header.cdm_barrier) != 0 ||
                (uint64_t)cmdOffset + (uint64_t)sizeof(header) + (uint64_t)resBytes +
                    (uint64_t)sizeof(header) > (uint64_t)CmdbufSize)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                               STATUS_INVALID_PARAMETER, where,
                               resBytes | ((ULONGLONG)CmdbufSize << 32));
                return STATUS_INVALID_PARAMETER;
            }
            RtlZeroMemory(&curComputePlan, sizeof(curComputePlan));
            {
                uint32_t numClusters = 1u;
                uint32_t coresPerCluster = 10u;
                uint64_t computeUscCap = UINT64_C(19) * UINT64_C(0x200000);
                if (st->Boot != NULL)
                {
                    const uint32_t id1 = st->Boot->trace.id_counts_1;
                    const uint32_t dies = (id1 >> 16) & 0xfu;
                    const uint32_t cpd = (id1 >> 8) & 0xffu;
                    const uint32_t cores = id1 & 0xffu;
                    if (dies != 0u && cpd != 0u)
                        numClusters = dies * cpd;
                    if (cores != 0u)
                        coresPerCluster = cores;
                    if (agxw_g17_profile_is_m5_graph(st->Boot->profile))
                        computeUscCap =
                            (uint64_t)AGXW_G17_JOB_COMPUTE_USC_BLOCKS * UINT64_C(0x200000);
                }
                planErr = agxw_g17_compute_plan_resources_ex(
                    Cmdbuf + cmdOffset + sizeof(header), resBytes, computeUscCap,
                    numClusters, coresPerCluster, &curComputePlan);
            }
            if (planErr != 0)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_COMPUTE_REFUSED, planErr,
                               where, resBytes);
                return planErr == AGXW_G17_COMPUTE_ENOTSUPP ? STATUS_NOT_SUPPORTED
                                                            : STATUS_INVALID_PARAMETER;
            }
            haveComputePlan = TRUE;
            computePlanPending = TRUE;
            cmdOffset += (uint32_t)sizeof(header) + resBytes;
            continue;
        }
        if (header.cmd_type != NTASI_KMD_UAPI_CMD_RENDER &&
            header.cmd_type != NTASI_KMD_UAPI_CMD_COMPUTE)
        {
            AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_TYPE, STATUS_NOT_SUPPORTED,
                           where, header.cmd_type | ((ULONGLONG)header.size << 16));
            return STATUS_NOT_SUPPORTED;
        }
        {
            const BOOLEAN isCompute = (header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE);
            const BOOLEAN barrierBad =
                agxw_g17_command_barriers(header.vdm_barrier, header.cdm_barrier, vdmCount,
                                          cdmCount) != 0;
            if ((isCompute && renderPlanPending) || (!isCompute && computePlanPending))
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_TYPE,
                               STATUS_NOT_SUPPORTED, where,
                               header.cmd_type | ((ULONGLONG)header.size << 16));
                return STATUS_NOT_SUPPORTED;
            }
            if (cmdCount >= AGXW_G17R_MAX_COMMANDS || barrierBad ||
                header.size == 0u || header.size > AGXW_G17R_PAYLOAD_MAX ||
                (uint64_t)cmdOffset + (uint64_t)sizeof(header) + (uint64_t)header.size >
                    (uint64_t)CmdbufSize)
            {
                AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                               STATUS_INVALID_PARAMETER, where,
                               header.size | ((ULONGLONG)header.vdm_barrier << 16) |
                                   ((ULONGLONG)header.cdm_barrier << 32) |
                                   ((ULONGLONG)CmdbufSize << 48));
                /* F69, F70: a compute's framing refusal is evidence too. */
                if (isCompute)
                {
                    const uint32_t received = CmdbufSize - cmdOffset - (uint32_t)sizeof(header);
                    AgxwG17rNoteComputeRefusal(
                        st, vm, VmId, &header, Cmdbuf + cmdOffset + sizeof(header),
                        received > AGXW_G17R_PAYLOAD_MAX ? AGXW_G17R_PAYLOAD_MAX : received,
                        SubmissionFenceId, Context->ContextId, AGXW_G17_JOB_COMPUTE_STEP_FRAMING,
                        AGXW_G17_JOB_ERR_TRANSLATE,
                        barrierBad ? AGXW_G17_TRANSLATE_BARRIER_FUTURE
                                   : AGXW_G17_JOB_COMPUTE_FRAMING_SIZE);
                }
                return STATUS_INVALID_PARAMETER;
            }
            {
                AGXW_G17R_PARSED_CMD *pc = &st->ParsedCmds[cmdCount];
                RtlZeroMemory(pc, sizeof(*pc));
                pc->Header = header;
                pc->Payload = Cmdbuf + cmdOffset + sizeof(header);
                pc->Compute = isCompute;
                if (isCompute)
                {
                    if (haveComputePlan)
                        pc->ComputeResourcePlan = curComputePlan;
                    computePlanPending = FALSE;
                    cdmCount++;
                }
                else
                {
                    if (haveRenderPlan)
                        pc->RenderResourcePlan = curRenderPlan;
                    renderPlanPending = FALSE;
                    vdmCount++;
                }
                cmdCount++;
                cmdOffset += (uint32_t)sizeof(header) + header.size;
            }
        }
    }
    if (cmdCount == 0u || renderPlanPending || computePlanPending)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_CMD_HEADER,
                       STATUS_INVALID_PARAMETER, where, CmdbufSize);
        return STATUS_INVALID_PARAMETER;
    }
    if (!vm->Assigned || !vm->Published || vm->Destroying)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_VM_NOT_PUBLISHED,
                       STATUS_INVALID_DEVICE_STATE, where, SubmissionFenceId);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (vm->Stale || vm->JobBroken)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT,
                       vm->Stale ? AGXW_G17_REASON_ROOT_STALE : AGXW_G17_REASON_JOB_OPEN_FAILED,
                       STATUS_INVALID_DEVICE_STATE, where, SubmissionFenceId);
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* M3: the GPU must never render through a shadow nobody synchronizes. */
    if (InterlockedCompareExchange(&st->ShadowLive, 0, 0) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_SHADOW_PRESENT,
                       STATUS_NOT_SUPPORTED, where,
                       (ULONGLONG)InterlockedCompareExchange(&st->ShadowLive, 0, 0));
        return STATUS_NOT_SUPPORTED;
    }
    if (st->Fences.count >= AGXW_VM_G17_FENCES ||
        (st->SharedContext != 0u
             ? (st->PendingCount + cmdCount > AGXW_G17R_PENDING_GLOBAL)
             : (vm->PendingCount + cmdCount > AGXW_G17R_PENDING)))
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_QUEUE_FULL,
                       STATUS_DEVICE_BUSY, where,
                       st->Fences.count |
                           ((ULONGLONG)(st->SharedContext != 0u ? st->PendingCount
                                                                : vm->PendingCount) << 32));
        return STATUS_DEVICE_BUSY;
    }
    /* A8: every accepted fence is newer than all earlier ones, so the ring's
     * head is always the oldest outstanding fence. A repeat (a resubmission
     * of work this path already owns or reported) or an older ID is refused
     * before anything is opened or published: running it again would report
     * one fence twice. */
    if (agxw_vm_g17_fence_admissible(&st->Fences, SubmissionFenceId) != 0)
    {
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_FENCE_REFUSED,
                       AGXW_G17_FENCE_REPEATED, where,
                       ((ULONGLONG)st->Fences.newest << 32) | SubmissionFenceId);
        return STATUS_INVALID_PARAMETER;
    }

    /* Without the shader helper page it is queued, and the drain holds it. That
     * includes the first command after a cold restart: the drain opens the job
     * with it, because a job whose first command never ran serves no other VM
     * (agxw_g17_job_handoff_ready). Only the first open allocates the queue,
     * and only where the drain holds (AgxwG17rHelperHoldLocked): a command
     * queued on an idle GPU without a hold waits for the watchdog. */
    helperMissing = !AgxwG17rHelperPageReadyLocked(st, vm, VmId, SubmissionFenceId) &&
                    st->PendingQueue != NULL && st->HelperHoldMs != 0u &&
                    AgxwG17rContainableLocked(st, st->SharedJob);
    busyQueue = (st->SharedContext != 0u)
                    ? (st->InflightSlot != 0u || st->PendingCount != 0u || helperMissing)
                    : (vm->Inflight || vm->PendingCount != 0u);

    /* The first command opens the job, but only below, when nothing else of
     * this submit can be refused any more. */
    openFirst = (st->SharedContext != 0u) ? (!busyQueue && st->SharedJob == NULL)
                                          : (vm->Job == NULL);

    /* If a submit arrives before an explicit D0 resume, lift PowerSuspended so
     * normal completion service and thermal polling resume immediately. */
    if (InterlockedCompareExchange(&st->PowerSuspended, 0, 0) != 0)
        (VOID)InterlockedExchange(&st->PowerSuspended, 0);

    /* When dynamic 16 KiB UMA shadow slabs are live, ensure CPU-authoritative
     * USC/Ioto shadow pages and all control streams (including linked CDM
     * continuation chunks, VDM, scissor, depth-bias) are copied in from VidMm
     * 4 KiB source pages before command validation and GPU execution. Keep the
     * copy epoch open across AgxwPrimaryWritesAcquireLocked so pages already
     * synced here are not mapped and copied a second time in the same submit. */
    {
        uint64_t preEpoch = 0u;
        BOOLEAN ownsPreEpoch = FALSE;
        LARGE_INTEGER syncFreq = {0};
        LARGE_INTEGER syncT0 = KeQueryPerformanceCounter(&syncFreq);
        LONG64 shadowQStart =
            Adapter->ShadowCopyInQueuedPages + (LONG64)Adapter->ShadowCopyInQueueCount;

        PAGXW_PROCESS submitProc =
            (Context->Device != NULL && Context->Device->KmdProcess != NULL)
                ? (PAGXW_PROCESS)Context->Device->KmdProcess
                : NULL;
        BOOLEAN vmHasNonPrimaryShadows =
            (Adapter->UnattributedShadowUatLeaves != 0u ||
             submitProc == NULL ||
             submitProc->Magic != AGXW_PROCESS_MAGIC ||
             submitProc->Adapter != Adapter ||
             submitProc->NonPrimaryShadowUatLeafCount != 0u)
                ? TRUE
                : FALSE;

        if (AgxwG17RenderHasLiveShadowSlabs(Adapter) && vmHasNonPrimaryShadows)
        {
            struct ntasi_agx_uat_walk_cache shadowWalkCache;
            uint64_t prevVdmBase = 0u;
            uint64_t prevScissorPage = 0u;
            uint64_t prevDbiasPage = 0u;
            RtlZeroMemory(&shadowWalkCache, sizeof(shadowWalkCache));
            if (Adapter->AllocationShadowActiveCopyEpoch == 0u)
            {
                status = AgxwBeginAllocationShadowCopyEpochLocked(Adapter, &preEpoch);
                if (!NT_SUCCESS(status))
                    return status;
                ownsPreEpoch = TRUE;
            }
            uint32_t syncFlags =
                (Private != NULL &&
                 PrivateBytes >= sizeof(struct agxw_submit_private) &&
                 Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6)
                    ? (Private->flags & AGXW_SUBMIT_V6_SYNC_FLAGS_MASK)
                    : 0u;
            BOOLEAN syncExplicit =
                (syncFlags & (AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS |
                              AGXW_SUBMIT_SYNC_EXPLICIT_ONLY)) != 0u
                    ? TRUE
                    : FALSE;
            {
                if (syncFlags != 0u)
                    (VOID)InterlockedIncrement64(&Adapter->ShadowCopyInSyncExplicitHits);
                status = AgxwSyncAllCpuAuthShadowsForGpuLocked(
                    Adapter, VmId, syncFlags);
                /* When G17PrimaryWriteContract is active, AgxwPrimaryWritesAcquireLocked
                 * below walks and syncs all v6 read_ranges (including explicit_cpu_sync
                 * allocations) within this same shadow copy epoch; CDM/VDM/scissor/dbias/
                 * IFT streams are explicitly synced before command checks right below. */
                if (NT_SUCCESS(status) && !syncExplicit &&
                    !Adapter->G17PrimaryWriteContract &&
                    Private != NULL &&
                    PrivateBytes >= sizeof(struct agxw_submit_private) &&
                    Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6)
                {
                    status = AgxwSyncExplicitSubmitReadRangesForGpuLocked(
                        Adapter, VmId, Private, PrivateBytes, &shadowWalkCache);
                }
            }
            {
            LONG64 shadowQVdm0 =
                Adapter->ShadowCopyInQueuedPages + (LONG64)Adapter->ShadowCopyInQueueCount;
            if (NT_SUCCESS(status) && cmdCount > 1u)
            {
                /* Pre-queue all compute commands' initial CDM control-stream ranges
                 * into ShadowCopyInQueue and flush once before walking STREAM_LINK
                 * continuations so multi-dispatch submits do not trigger one
                 * reserved-mapping TLB shootdown per shadow-backed compute command. */
                ULONG qBefore = Adapter->ShadowCopyInQueueCount;
                LONG64 fBefore = Adapter->ShadowCopyInFlushes;
                for (uint32_t i = 0u; NT_SUCCESS(status) && i < cmdCount; i++)
                {
                    const AGXW_G17R_PARSED_CMD *pc = &st->ParsedCmds[i];
                    if (pc->Compute && pc->Header.size >= sizeof(struct ntasi_kmd_uapi_cmd_compute))
                    {
                        struct ntasi_kmd_uapi_cmd_compute cc;
                        RtlCopyMemory(&cc, pc->Payload, sizeof(cc));
                        if (cc.cdm_ctrl_stream_base != 0u &&
                            cc.cdm_ctrl_stream_end > cc.cdm_ctrl_stream_base)
                        {
                            uint64_t len = cc.cdm_ctrl_stream_end - cc.cdm_ctrl_stream_base;
                            if (len > UINT64_C(0x100000))
                                len = UINT64_C(0x100000);
                            status = AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
                                Adapter, VmId, cc.cdm_ctrl_stream_base, len, &shadowWalkCache);
                        }
                    }
                }
                if (NT_SUCCESS(status) &&
                    (Adapter->ShadowCopyInQueueCount != qBefore ||
                     Adapter->ShadowCopyInFlushes != fBefore) &&
                    Adapter->ShadowCopyInQueueCount != 0u)
                {
                    status = AgxwFlushShadowCopyInQueueLocked(Adapter);
                }
            }
            for (uint32_t i = 0u; NT_SUCCESS(status) && i < cmdCount; i++)
            {
                const AGXW_G17R_PARSED_CMD *pc = &st->ParsedCmds[i];
                if (pc->Compute && pc->Header.size >= sizeof(struct ntasi_kmd_uapi_cmd_compute))
                {
                    struct ntasi_kmd_uapi_cmd_compute cc;
                    RtlCopyMemory(&cc, pc->Payload, sizeof(cc));
                    if (cc.cdm_ctrl_stream_base != 0u &&
                        cc.cdm_ctrl_stream_end > cc.cdm_ctrl_stream_base)
                    {
                        ULONG linksSynced = 0u;
                        status = AgxwSyncLinkedCdmStreamForGpuLocked(
                            Adapter, VmId, cc.cdm_ctrl_stream_base,
                            cc.cdm_ctrl_stream_end, &linksSynced);
                        if (linksSynced != 0u)
                            (VOID)InterlockedExchangeAdd(&st->CdmLinkSyncs, (LONG)linksSynced);
                    }
                    if (NT_SUCCESS(status) &&
                        pc->Header.size >= AGXW_G17_UAPI_COMPUTE_UNSUPPORTED + 24u)
                    {
                        uint64_t iftPool = 0u, iftBytes = 0u;
                        RtlCopyMemory(&iftPool,
                                      (const uint8_t *)pc->Payload +
                                          AGXW_G17_UAPI_COMPUTE_UNSUPPORTED + 8u,
                                      sizeof(iftPool));
                        RtlCopyMemory(&iftBytes,
                                      (const uint8_t *)pc->Payload +
                                          AGXW_G17_UAPI_COMPUTE_UNSUPPORTED + 16u,
                                      sizeof(iftBytes));
                        if (iftPool != 0u && iftBytes != 0u)
                        {
                            status = AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
                                Adapter, VmId, iftPool, iftBytes, &shadowWalkCache);
                        }
                    }
                }
                else if (!pc->Compute && pc->Header.size >= sizeof(struct ntasi_kmd_uapi_cmd_render))
                {
                    struct ntasi_kmd_uapi_cmd_render rc;
                    RtlCopyMemory(&rc, pc->Payload, sizeof(rc));
                    /* Always sync shadow-backed VDM, scissor, and depth-bias control
                     * streams when this VM has live non-primary shadow leaves, even
                     * under v6 read_ranges. Copies coalesce into the active preEpoch
                     * and skip already-synced pages in O(1), preventing TA timeouts if
                     * any UMD omits or caps a stream range. */
                    if (rc.vdm_ctrl_stream_base != 0u)
                    {
                        uint64_t vdmPage = rc.vdm_ctrl_stream_base & ~UINT64_C(0x3fff);
                        if (vdmPage != prevVdmBase)
                        {
                            /* Under v6 read_ranges, sync only the UMD-declared
                             * intersection with [vdmPage, vdmPage + 0x20000) when
                             * vdmPage is declared, avoiding 8-page blind copies of
                             * untouched VDM slab tails while keeping full 0x20000
                             * fallback if any UMD omits the stream range. */
                            BOOLEAN syncedFromV6 = FALSE;
                            if (Private != NULL &&
                                Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6 &&
                                Private->struct_size == sizeof(struct agxw_submit_private_v6) &&
                                PrivateBytes >= sizeof(struct agxw_submit_private_v6))
                            {
                                const struct agxw_submit_private_v6 *v6 =
                                    (const struct agxw_submit_private_v6 *)Private;
                                uint32_t rrCount = v6->read_range_count;
                                if (rrCount != 0u &&
                                    rrCount <= AGXW_MAX_READ_RANGES_PER_SUBMIT &&
                                    (SIZE_T)PrivateBytes >=
                                        sizeof(*v6) +
                                            (SIZE_T)rrCount *
                                                sizeof(struct agxw_submit_read_range))
                                {
                                    const struct agxw_submit_read_range *rr =
                                        (const struct agxw_submit_read_range *)(v6 + 1);
                                    uint64_t winEnd = vdmPage + UINT64_C(0x20000);
                                    BOOLEAN coversStart = FALSE;
                                    for (uint32_t r = 0u; r < rrCount; r++)
                                    {
                                        uint64_t rs = rr[r].gpu_va & ~UINT64_C(0x3fff);
                                        uint64_t re = (rr[r].gpu_va + rr[r].length +
                                                       UINT64_C(0x3fff)) &
                                                      ~UINT64_C(0x3fff);
                                        if (re > rs && rs <= vdmPage && re > vdmPage)
                                        {
                                            coversStart = TRUE;
                                            break;
                                        }
                                    }
                                    if (coversStart)
                                    {
                                        syncedFromV6 = TRUE;
                                        for (uint32_t r = 0u; NT_SUCCESS(status) && r < rrCount; r++)
                                        {
                                            uint64_t rs = rr[r].gpu_va & ~UINT64_C(0x3fff);
                                            uint64_t re = (rr[r].gpu_va + rr[r].length +
                                                           UINT64_C(0x3fff)) &
                                                          ~UINT64_C(0x3fff);
                                            if (re <= vdmPage || rs >= winEnd)
                                                continue;
                                            if (rs < vdmPage)
                                                rs = vdmPage;
                                            if (re > winEnd)
                                                re = winEnd;
                                            status = AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
                                                Adapter, VmId, rs, re - rs, &shadowWalkCache);
                                        }
                                    }
                                }
                            }
                            if (!syncedFromV6)
                            {
                                status = AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
                                    Adapter, VmId, rc.vdm_ctrl_stream_base, UINT64_C(0x20000),
                                    &shadowWalkCache);
                            }
                            prevVdmBase = vdmPage;
                        }
                    }
                    if (NT_SUCCESS(status) && rc.isp_scissor_base != 0u)
                    {
                        uint64_t scPage = rc.isp_scissor_base & ~UINT64_C(0x3fff);
                        if (scPage != prevScissorPage)
                        {
                            status = AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
                                Adapter, VmId, rc.isp_scissor_base, AGXW_G17R_PAGE,
                                &shadowWalkCache);
                            prevScissorPage = scPage;
                        }
                    }
                    if (NT_SUCCESS(status) && rc.isp_dbias_base != 0u)
                    {
                        uint64_t dbPage = rc.isp_dbias_base & ~UINT64_C(0x3fff);
                        if (dbPage != prevDbiasPage)
                        {
                            status = AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
                                Adapter, VmId, rc.isp_dbias_base, AGXW_G17R_PAGE,
                                &shadowWalkCache);
                            prevDbiasPage = dbPage;
                        }
                    }
                    for (uint32_t rqStage = 0u; NT_SUCCESS(status) && rqStage < 2u; rqStage++)
                    {
                        size_t rqOff = AGXW_G17_UAPI_RENDER_RAY_QUERY + (size_t)rqStage * 56u;
                        if (pc->Header.size >= rqOff + 32u)
                        {
                            uint64_t iftPool = 0u, iftBytes = 0u;
                            RtlCopyMemory(&iftPool, (const uint8_t *)pc->Payload + rqOff + 16u,
                                          sizeof(iftPool));
                            RtlCopyMemory(&iftBytes, (const uint8_t *)pc->Payload + rqOff + 24u,
                                          sizeof(iftBytes));
                            if (iftPool != 0u && iftBytes != 0u)
                            {
                                status = AgxwSyncNonPrimaryShadowRangeCachedForGpuLocked(
                                    Adapter, VmId, iftPool, iftBytes, &shadowWalkCache);
                            }
                        }
                    }
                }
            }
            if (!NT_SUCCESS(status))
            {
                AgxwDiscardShadowCopyInQueueLocked(Adapter);
                if (ownsPreEpoch)
                    (VOID)AgxwEndAllocationShadowCopyEpochLocked(Adapter, preEpoch);
                return status;
            }
            {
                LONG64 shadowQVdm1 =
                    Adapter->ShadowCopyInQueuedPages + (LONG64)Adapter->ShadowCopyInQueueCount;
                if (shadowQVdm1 > shadowQVdm0)
                    (VOID)InterlockedExchangeAdd64(&Adapter->ShadowCopyVdmPages,
                                                   shadowQVdm1 - shadowQVdm0);
            }
            }
        }
        else if (!AgxwSkipDirectFlush(Adapter) &&
                 InterlockedCompareExchange(&Adapter->PagingGroupsDirectWb, 0, 0) != 0 &&
                 Private != NULL &&
                 PrivateBytes >= sizeof(struct agxw_submit_private) &&
                 Private->version == AGXW_SUBMIT_PRIVATE_VERSION_V6)
        {
            /* Even when a VM has zero non-primary shadow slabs, a non-coherent
             * GPU with direct-WB leaves must still batch-clean those leaves via
             * EL1 DC CVAC when UMD overflows v6 read_ranges and requests a WB
             * or explicit-sync sweep. Hardware IO-coherent GPUs skip in O(1). */
            uint32_t syncFlags = Private->flags & AGXW_SUBMIT_V6_SYNC_FLAGS_MASK;
            if ((syncFlags & (AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS |
                              AGXW_SUBMIT_SYNC_WB_SHADOWS |
                              AGXW_SUBMIT_SYNC_EXPLICIT_ONLY)) != 0u)
            {
                (VOID)InterlockedIncrement64(&Adapter->ShadowCopyInSyncExplicitHits);
                status = AgxwSyncAllCpuAuthShadowsForGpuLocked(
                    Adapter, VmId, syncFlags);
                if (!NT_SUCCESS(status))
                    return status;
            }
        }

        /* Validate all commands against THIS VM synchronously before handoff,
         * primary acquisition, publication or queuing so refusals return atomically. */
        {
            struct agxw_g17_job *checkJob = (st->SharedContext != 0u) ? st->SharedJob : vm->Job;
            if (st->SharedContext != 0u)
            {
                status = AgxwG17rVmMapperLocked(st, vm, where);
                if (!NT_SUCCESS(status))
                {
                    AgxwDiscardShadowCopyInQueueLocked(Adapter);
                    if (preEpoch != 0u)
                        (VOID)AgxwEndAllocationShadowCopyEpochLocked(Adapter, preEpoch);
                    return status;
                }
            }
            for (uint32_t i = 0u; i < cmdCount; i++)
            {
                const AGXW_G17R_PARSED_CMD *pc = &st->ParsedCmds[i];
                if (checkJob == NULL)
                    continue; /* there is no job yet: the open and the publication check it */
                if (pc->Compute)
                {
                    int result = agxw_g17_job_check_compute_vm(checkJob, vm->Mapper, pc->Payload,
                                                               pc->Header.size);
                    if (result != 0)
                    {
                        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_COMPUTE_REFUSED, result,
                                       where,
                                       ((ULONGLONG)checkJob->generation << 32) | SubmissionFenceId);
                        AgxwG17rNoteEvidence(st, vm, VmId, AGXW_G17_DDI_SUBMIT,
                                             AGXW_G17_REFUSAL_SITE_SUBMIT, &pc->Header, pc->Payload,
                                             pc->Header.size, SubmissionFenceId, Context->ContextId,
                                             &checkJob->refusal);
                        AgxwDiscardShadowCopyInQueueLocked(Adapter);
                        if (preEpoch != 0u)
                            (VOID)AgxwEndAllocationShadowCopyEpochLocked(Adapter, preEpoch);
                        return result == AGXW_G17_JOB_ERR_UNSUPPORTED ? STATUS_NOT_SUPPORTED
                                                                      : STATUS_INVALID_PARAMETER;
                    }
                }
                else if (checkJob != NULL && (busyQueue || cmdCount > 1u))
                {
                    int result = agxw_g17_job_check_render_vm(checkJob, vm->Mapper, pc->Payload,
                                                              pc->Header.size);
                    if (result != 0)
                    {
                        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_JOB_SUBMIT_REFUSED,
                                       result, where,
                                       ((ULONGLONG)checkJob->generation << 32) | SubmissionFenceId);
                        AgxwG17rNoteEvidence(st, vm, VmId, AGXW_G17_DDI_SUBMIT,
                                             AGXW_G17_REFUSAL_SITE_SUBMIT, &pc->Header, pc->Payload,
                                             pc->Header.size, SubmissionFenceId, Context->ContextId,
                                             &checkJob->refusal);
                        AgxwDiscardShadowCopyInQueueLocked(Adapter);
                        if (preEpoch != 0u)
                            (VOID)AgxwEndAllocationShadowCopyEpochLocked(Adapter, preEpoch);
                        return STATUS_INVALID_PARAMETER;
                    }
                }
            }
        }

        if (st->SharedContext != 0u && !busyQueue && !openFirst &&
            (st->SharedJobOwner != VmId || st->ActiveSlot != VmId))
        {
            status = AgxwG17rHandOffToVmLocked(st, vm, VmId, AGXW_G17_DDI_JOB_SUBMIT,
                                               Context->ContextId, &lost);
            if (lost)
            {
                AgxwDiscardShadowCopyInQueueLocked(Adapter);
                if (preEpoch != 0u)
                    (VOID)AgxwEndAllocationShadowCopyEpochLocked(Adapter, preEpoch);
                AgxwG17rLose(st, st->SharedJob, (LONG)status);
                AgxwG17rDropOutstanding(st);
                return status;
            }
            if (!NT_SUCCESS(status))
            {
                AgxwDiscardShadowCopyInQueueLocked(Adapter);
                if (preEpoch != 0u)
                    (VOID)AgxwEndAllocationShadowCopyEpochLocked(Adapter, preEpoch);
                /* A refused hand-off broke this VM only (nothing published). */
                if (vm->JobBroken && !st->LegacyGlobalLose)
                    AgxwG17rContainLocked(st, vm, VmId, AGXW_G17_DDI_SUBMIT,
                                          AGXW_G17R_CONTAIN_HANDOFF, (LONG)status,
                                          SubmissionFenceId, FALSE);
                return status;
            }
        }

        {
            LONG64 shadowQRr0 =
                Adapter->ShadowCopyInQueuedPages + (LONG64)Adapter->ShadowCopyInQueueCount;
            status = AgxwPrimaryWritesAcquireLocked(Adapter, VmId, Private, PrivateBytes, &primaryWrites);
            if (NT_SUCCESS(status)) {
                status = AgxwFlushShadowCopyInQueueLocked(Adapter);
                if (!NT_SUCCESS(status)) {
                    AgxwPrimaryWritesCancelLocked(Adapter, &primaryWrites);
                } else {
                    LONG64 shadowQEnd =
                        Adapter->ShadowCopyInQueuedPages + (LONG64)Adapter->ShadowCopyInQueueCount;
                    if (shadowQEnd > shadowQRr0)
                        (VOID)InterlockedExchangeAdd64(&Adapter->ShadowCopyReadRangePages,
                                                       shadowQEnd - shadowQRr0);
                    if (shadowQEnd > shadowQStart && submitProc != NULL)
                        (VOID)InterlockedExchange(&Adapter->ShadowCopyLastPid,
                                                  (LONG)(ULONG_PTR)submitProc->OwnerProcessId);
                }
            } else {
                AgxwDiscardShadowCopyInQueueLocked(Adapter);
            }
        }
        if (preEpoch != 0u)
            (VOID)AgxwEndAllocationShadowCopyEpochLocked(Adapter, preEpoch);
        {
            LARGE_INTEGER syncT1 = KeQueryPerformanceCounter(NULL);
            if (syncFreq.QuadPart > 0 && syncT1.QuadPart >= syncT0.QuadPart)
            {
                LONG64 syncUs =
                    ((syncT1.QuadPart - syncT0.QuadPart) * 1000000ll) / syncFreq.QuadPart;
                (VOID)InterlockedIncrement64(&Adapter->SubmitSyncCount);
                (VOID)InterlockedExchangeAdd64(&Adapter->SubmitSyncTotalUs, syncUs);
            }
        }
        if (!NT_SUCCESS(status))
            return status;
    }

    /* Open the job last: one whose first command is refused serves no other VM. */
    if (openFirst)
    {
        const AGXW_G17R_PARSED_CMD *c0 = &st->ParsedCmds[0];
        status = AgxwPrimaryWritesValidateLocked(Adapter, primaryWrites, TRUE);
        if (NT_SUCCESS(status))
            status = AgxwG17rOpenJob(st, vm, VmId, Context->ContextId, &c0->Header, c0->Payload,
                                     c0->Header.size, c0->Compute ? NULL : &c0->RenderResourcePlan,
                                     SubmissionFenceId);
        if (!NT_SUCCESS(status))
        {
            if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
                AgxwPrimaryWritesQuarantineLocked(Adapter, &primaryWrites);
            else
                AgxwPrimaryWritesCancelLocked(Adapter, &primaryWrites);
            return status;
        }
        first = TRUE;
    }

    /* Publish as many leading commands as fit directly onto the live depth-16
     * hardware pipeline (zero VidSch roundtrips between commands!), queuing any
     * overflow / geometry-miss / engine-switch tail onto PendingQueue in order.
     * Batch the ASC doorbell across a contiguous multi-command G17 render burst
     * and allow the final command of an already-prepped multi-command Standard
     * Primary submit to pipeline directly behind its own leading commands. */
    {
    BOOLEAN multiStandardPrepped = FALSE;
    const BOOLEAN gpuIdleAtEntry =
        (st->SharedContext != 0u) ? (st->InflightSlot == 0u) : !vm->Inflight;
    const BOOLEAN canDeferDoorbell =
        (st->Boot != NULL && !st->Boot->config.is_g14_v27_2 &&
         !st->Boot->config.is_g16x && !st->Boot->config.is_g18g &&
         !(agxw_g17_profile_is_m5_graph(st->Boot->profile) && st->M5NoDeferDoorbell));
    const BOOLEAN sameRootAliasAtEntry =
        (st->SharedContext != 0u && st->InflightSlot != 0u && st->InflightSlot != VmId &&
         st->PendingCount == 0u &&
         AgxwG17rSameRootPipelineAllowedLocked(st, st->InflightSlot, VmId));
    const ULONG pipeHostSlot = sameRootAliasAtEntry ? st->InflightSlot : VmId;
    AGXW_G17R_VM *const pipeHostVm = &st->Vm[pipeHostSlot];
    struct agxw_g17_job *deferJob = NULL;
    /* When the GPU is already busy, batch doorbells across all commands in this
     * submit. When the GPU is idle, let command 0 ring the ASC doorbell
     * immediately (~5 us) so the GPU starts executing command 0 (e.g. C i=0)
     * in parallel with CPU render-unit scrubbing for commands 1..N-1. */
    if (!gpuIdleAtEntry && cmdCount > 1u && pipeHostVm->Job != NULL &&
        !pipeHostVm->Job->defer_doorbell && canDeferDoorbell)
    {
        deferJob = pipeHostVm->Job;
        deferJob->defer_doorbell = 1u;
    }
    for (uint32_t i = 0u; i < cmdCount; i++)
    {
        const AGXW_G17R_PARSED_CMD *pc = &st->ParsedCmds[i];
        const BOOLEAN isFinal = (i + 1u == cmdCount);
        AGXW_PRIMARY_WRITE_SET *cmdPrimary = isFinal ? primaryWrites : NULL;
        const BOOLEAN allowStandardFinal =
            (isFinal && multiStandardPrepped && cmdPrimary == primaryWrites &&
             AgxwPrimaryWritesIsPublished(cmdPrimary));
        BOOLEAN canDirectPublish = FALSE;
        ULONG pubHostSlot = VmId;
        AGXW_G17R_VM *pubHostVm = vm;

        if (!queuedAny && !helperMissing)
        {
            if (st->SharedContext != 0u)
            {
                if (st->InflightSlot == 0u && st->PendingCount == 0u)
                {
                    canDirectPublish = TRUE;
                }
                else if ((st->InflightSlot == VmId ||
                          AgxwG17rSameRootPipelineAllowedLocked(st, st->InflightSlot, VmId)) &&
                         st->PendingCount == 0u)
                {
                    ULONG hSlot = st->InflightSlot;
                    AGXW_G17R_VM *hVm = &st->Vm[hSlot];
                    if (st->SharedJobOwner == hSlot &&
                        st->ActiveSlot == hSlot &&
                        hVm->Job != NULL &&
                        !hVm->JobBroken && !hVm->Stale && !hVm->Redirected &&
                        hVm->InflightCount > 0u &&
                        hVm->InflightCount < (AgxwG17rIsV27Recoverable(st->Boot)
                                                  ? AGXW_G17R_MAX_INFLIGHT
                                                  : AGXW_G17_JOB_MAX_INFLIGHT))
                    {
                        if ((AgxwPrimaryWritesHasStandardPrimary(cmdPrimary) && !allowStandardFinal) ||
                            AgxwG17rVmHasStandardPrimaryInflight(hVm))
                        {
                            (VOID)InterlockedIncrement(&st->StdPrimPipeBlocks);
                        }
                        else if (!(pc->Compute &&
                                   AgxwG17rComputeTouchesQueries(pc->Payload, pc->Header.size) &&
                                   AgxwG17rVmHasTimestampInflight(hVm)) &&
                                 (pc->Compute
                                      ? (agxw_g17_job_can_pipeline_compute_cmd(hVm->Job, pc->Payload,
                                                                               pc->Header.size) != 0)
                                      : (agxw_g17_job_can_pipeline(hVm->Job, pc->Payload,
                                                                   pc->Header.size) != 0)))
                        {
                            canDirectPublish = TRUE;
                            pubHostSlot = hSlot;
                            pubHostVm = hVm;
                            if (hSlot != VmId)
                                (VOID)InterlockedIncrement(&st->SameRootPipeHits);
                        }
                    }
                }
            }
            else
            {
                if (!vm->Inflight && vm->PendingCount == 0u)
                {
                    canDirectPublish = TRUE;
                }
                else if (vm->InflightCount > 0u &&
                         vm->PendingCount == 0u &&
                         vm->Job != NULL &&
                         !vm->JobBroken && !vm->Stale && !vm->Redirected &&
                         vm->InflightCount < (AgxwG17rIsV27Recoverable(st->Boot)
                                                  ? AGXW_G17R_MAX_INFLIGHT
                                                  : AGXW_G17_JOB_MAX_INFLIGHT) &&
                         (!AgxwPrimaryWritesHasStandardPrimary(cmdPrimary) || allowStandardFinal) &&
                         !AgxwG17rVmHasStandardPrimaryInflight(vm) &&
                         !(pc->Compute &&
                           AgxwG17rComputeTouchesQueries(pc->Payload, pc->Header.size) &&
                           AgxwG17rVmHasTimestampInflight(vm)) &&
                         (pc->Compute
                              ? (agxw_g17_job_can_pipeline_compute_cmd(vm->Job, pc->Payload,
                                                                       pc->Header.size) != 0)
                              : (agxw_g17_job_can_pipeline(vm->Job, pc->Payload,
                                                           pc->Header.size) != 0)))
                {
                    canDirectPublish = TRUE;
                }
            }
        }

        if (canDirectPublish)
        {
            const BOOLEAN wasPipelined = (pubHostVm->InflightCount > 0u);
            const BOOLEAN replayFirst = (i == 0u && first && !pc->Compute && pubHostSlot == VmId);
            const BOOLEAN prepMultiStandard =
                (i == 0u && !isFinal && AgxwPrimaryWritesHasStandardPrimary(primaryWrites));
            if (prepMultiStandard)
            {
                /* Validate Standard Primary readiness and copy CPU->Native ONCE
                 * before command 0 runs; mark Published ONLY after command 0
                 * succeeds so a failure never leaves StandardGpuActive stuck or
                 * quarantines the backbuffer. */
                status = AgxwPrimaryWritesValidateLocked(Adapter, primaryWrites, TRUE);
                if (!NT_SUCCESS(status))
                {
                    if (deferJob != NULL)
                    {
                        deferJob->defer_doorbell = 0u;
                        deferJob = NULL;
                    }
                    AgxwPrimaryWritesCancelLocked(Adapter, &primaryWrites);
                    AgxwG17rFirstRenderRefusedLocked(st, (LONG)status);
                    return status;
                }
            }
            status = AgxwG17rPublish(
                st, pubHostVm, pubHostSlot, VmId, &pc->Header,
                replayFirst ? NULL : pc->Payload,
                replayFirst ? 0u : pc->Header.size,
                pc->Compute ? &pc->ComputeResourcePlan : NULL,
                pc->Compute ? NULL : &pc->RenderResourcePlan,
                SubmissionFenceId, Context->ContextId, Context->Generation, uscExecBase, cmdPrimary,
                (!AgxwPrimaryWritesHasStandardPrimary(cmdPrimary) || allowStandardFinal),
                isFinal, &lost);
            if (!NT_SUCCESS(status))
            {
                /* Containment of command i > 0 refused after 0..i-1 were
                 * published (not lost: nothing of command i was written).
                 * Refusing the DDI now would let dxgkrnl complete the fence
                 * after the earlier packets while 0..i-1 still run, so the
                 * submit is accepted instead: flush any deferred doorbell for
                 * 0..i-1 first so the GPU executes them, complete the fence
                 * when the newest published command retires (it becomes the
                 * final one and carries the write set), and break only this VM. */
                AGXW_G17R_INFLIGHT_SLOT *lastRan =
                    publishedAny ? AgxwG17rLastInflightOfFence(pubHostVm, SubmissionFenceId) : NULL;
                if (!lost && lastRan != NULL && AgxwG17rContainableLocked(st, pubHostVm->Job) &&
                    AgxwG17rContainWritesLocked(st, pubHostVm, VmId, SubmissionFenceId, TRUE,
                                                &primaryWrites))
                {
                    int dbStatus = 0;
                    if (deferJob != NULL)
                    {
                        dbStatus = agxw_g17_job_flush_doorbell(deferJob);
                        deferJob = NULL;
                    }
                    if (dbStatus == 0)
                    {
                        lastRan->FinalInSubmit = TRUE;
                        (VOID)agxw_vm_g17_fence_push(&st->Fences, SubmissionFenceId, VmId,
                                                     AGXW_VM_G17_FENCE_PUBLISHED);
                        AgxwG17rSyncOutstanding(st);
                        AgxwG17rNoteWalkedLocked(st, vm); /* boot 2, M3 (a) */
                        AgxwG17rContainLocked(st, vm, VmId, AGXW_G17_DDI_SUBMIT,
                                              AGXW_G17R_CONTAIN_MULTI, (LONG)status,
                                              SubmissionFenceId, TRUE);
                        *ArmPoll = TRUE;
                        if (WakeTaWatch != NULL && AgxwG17RenderHasTaWatch(Adapter))
                            *WakeTaWatch = TRUE;
                        return STATUS_SUCCESS;
                    }
                    lost = TRUE;
                    status = STATUS_DEVICE_HARDWARE_ERROR;
                }
                if (deferJob != NULL)
                {
                    deferJob->defer_doorbell = 0u;
                    deferJob->doorbell_pending = 0u;
                    deferJob = NULL;
                }
                if (lost || publishedAny)
                {
                    if (primaryWrites != NULL)
                        AgxwPrimaryWritesQuarantineLocked(Adapter, &primaryWrites);
                    if (publishedAny)
                    {
                        (VOID)agxw_vm_g17_fence_push(&st->Fences, SubmissionFenceId, VmId,
                                                     AGXW_VM_G17_FENCE_FAULTED);
                    }
                    AgxwG17rLose(st, pubHostVm->Job, (LONG)status);
                    AgxwG17rDropOutstanding(st);
                }
                else
                {
                    AgxwPrimaryWritesCancelLocked(Adapter, &primaryWrites);
                    /* A mapping check broke the VM (Publish): refused alone. */
                    if (vm->JobBroken && !st->LegacyGlobalLose)
                        AgxwG17rContainLocked(st, vm, VmId, AGXW_G17_DDI_SUBMIT,
                                              AGXW_G17R_CONTAIN_OBJECTS, (LONG)status,
                                              SubmissionFenceId, FALSE);
                    AgxwG17rFirstRenderRefusedLocked(st, (LONG)status);
                }
                return status;
            }
            if (prepMultiStandard)
            {
                AgxwPrimaryWritesPublishedLocked(primaryWrites);
                multiStandardPrepped = TRUE;
            }
            if (wasPipelined)
                (VOID)InterlockedIncrement(&st->PipelineHits);
            AgxwG17rNoteRanLocked(vm, SubmissionFenceId, isFinal);
            if (isFinal)
                primaryWrites = NULL;
            publishedAny = TRUE;
            finalPublished = isFinal;
            if (i == 0u && gpuIdleAtEntry && cmdCount > 2u && deferJob == NULL &&
                pubHostVm->Job != NULL && !pubHostVm->Job->defer_doorbell && canDeferDoorbell)
            {
                deferJob = pubHostVm->Job;
                deferJob->defer_doorbell = 1u;
            }
        }
        else
        {
            if (deferJob != NULL)
            {
                int dbStatus = agxw_g17_job_flush_doorbell(deferJob);
                deferJob = NULL;
                if (dbStatus != 0)
                {
                    if (primaryWrites != NULL)
                        AgxwPrimaryWritesQuarantineLocked(Adapter, &primaryWrites);
                    (VOID)agxw_vm_g17_fence_push(&st->Fences, SubmissionFenceId, VmId,
                                                 AGXW_VM_G17_FENCE_FAULTED);
                    AgxwG17rLose(st, vm->Job, dbStatus);
                    AgxwG17rDropOutstanding(st);
                    return STATUS_DEVICE_HARDWARE_ERROR;
                }
            }
            AGXW_G17R_PENDING_SUBMIT *p =
                (st->SharedContext != 0u)
                    ? &st->PendingQueue[(st->PendingHead + st->PendingCount) %
                                        AGXW_G17R_PENDING_GLOBAL]
                    : &vm->Pending[(vm->PendingHead + vm->PendingCount) % AGXW_G17R_PENDING];
            p->Slot = VmId;
            p->Fence = SubmissionFenceId;
            p->Bytes = pc->Header.size;
            p->Header = pc->Header;
            p->ContextId = Context->ContextId;
            p->ContextGen = Context->Generation;
            p->UscExecBase = uscExecBase;
            p->ComputeResourcePlan = pc->ComputeResourcePlan;
            p->RenderResourcePlan = pc->RenderResourcePlan;
            p->PrimaryWrites = cmdPrimary;
            p->PrepPrimaryWrites =
                (i == 0u && !isFinal && AgxwPrimaryWritesHasStandardPrimary(primaryWrites))
                    ? primaryWrites
                    : NULL;
            p->FinalInSubmit = isFinal;
            RtlCopyMemory(p->Payload, pc->Payload, pc->Header.size);
            if (st->SharedContext != 0u)
            {
                st->PendingCount++;
                vm->PendingCount++;
                (VOID)InterlockedIncrement(&st->PendingQueueHits);
                {
                    LONG curPeak = InterlockedCompareExchange(&st->PendingQueuePeak, 0, 0);
                    if ((LONG)st->PendingCount > curPeak)
                        (VOID)InterlockedExchange(&st->PendingQueuePeak, (LONG)st->PendingCount);
                }
            }
            else
            {
                vm->PendingCount++;
            }
            if (isFinal)
                primaryWrites = NULL;
            queuedAny = TRUE;
        }
    }
    if (deferJob != NULL)
    {
        int dbStatus = agxw_g17_job_flush_doorbell(deferJob);
        deferJob = NULL;
        if (dbStatus != 0)
        {
            if (primaryWrites != NULL)
                AgxwPrimaryWritesQuarantineLocked(Adapter, &primaryWrites);
            (VOID)agxw_vm_g17_fence_push(&st->Fences, SubmissionFenceId, VmId,
                                         AGXW_VM_G17_FENCE_FAULTED);
            AgxwG17rLose(st, vm->Job, dbStatus);
            AgxwG17rDropOutstanding(st);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    }

    /* It is the head already: its clock starts now, and so does the fast poll. */
    if (helperMissing && st->InflightSlot == 0u && st->PendingCount == cmdCount)
        (VOID)AgxwG17rHelperHoldLocked(st);
    if (publishedAny || st->HelperHoldSlot != 0u)
        AgxwG17rSyncFastPollLocked(st, FALSE);
    (VOID)agxw_vm_g17_fence_push(&st->Fences, SubmissionFenceId, VmId,
                                 finalPublished ? AGXW_VM_G17_FENCE_PUBLISHED
                                                : AGXW_VM_G17_FENCE_QUEUED);
    AgxwG17rSyncOutstanding(st);
    AgxwG17rNoteWalkedLocked(st, vm); /* boot 2, M3 (a) */
    *ArmPoll = TRUE;
    if (WakeTaWatch != NULL && publishedAny && AgxwG17RenderHasTaWatch(Adapter))
        *WakeTaWatch = TRUE;
    return STATUS_SUCCESS;
}

/* ---- VidMm page-table changes (BuildPagingBuffer, DeviceLock held) ------------------- */

/* Fix 1c: VidMm rewrote a non-leaf table of `Process`. Any PDE above a table
 * holding driver leaves may now name a different (or no) child: re-assert
 * every driver mapping of every job in that process before anything else
 * runs. The address space is idle (PageTableUpdateRequireAddressSpaceIdle). */
_Use_decl_annotations_
VOID AgxwG17RenderPageTableChangedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, UINT Level)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || Process == NULL || Level == 0u ||
        InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
        return;
    for (ULONG v = 1; v < AGXW_VM_CONTEXT_COUNT; v++)
    {
        AGXW_G17R_VM *vm = &st->Vm[v];

        /* Fast path: if every root/mid PDE covering this VM's driver VA
         * subtree is bit-for-bit identical to the verified snapshot, a client
         * non-leaf PDE update could not have altered any driver leaf table. */
        if (vm->Assigned && vm->Process == Process &&
            AgxwG17rDriverPdesIntactLocked(st, vm))
        {
            (VOID)InterlockedIncrement(&st->ObjectsCheckSkipped);
            continue;
        }
        /* Any non-leaf PDE change touching the driver subtree invalidates
         * cached UAT object verification for ALL VMs of Process, forcing
         * re-verification before their next submit. */
        if (vm->Assigned && vm->Process == Process)
        {
            vm->ObjectsVerified = FALSE;
            vm->VerifiedObjectCount = 0u;
            AgxwG17rClearDriverPdeSnapLocked(vm);
        }
        /* A11: a job not yet rebound to this VM has no objects under it. */
        if (!vm->Assigned || vm->Process != Process || vm->Job == NULL || vm->JobBroken ||
            vm->Stale || vm->Redirected || vm->HandOff)
            continue;
        (VOID)InterlockedIncrement(&st->ObjectsCheckFull);
        if (AgxwG17rObjectsIntactLocked(st, vm, v, AGXW_G17_DDI_BUILD_PAGING,
                                        AGXW_G17_VM_CHECK_REASSERT_ON_MISMATCH))
        {
            vm->ObjectsVerified = TRUE;
            vm->VerifiedObjectCount = vm->ObjectCount;
            AgxwG17rCaptureDriverPdesLocked(st, vm);
            continue;
        }
        /* Queued behind a held head, nothing of it is with the firmware: its
         * next hand-off or publication verifies again and refuses it alone. */
        if (AgxwG17RenderProcessHeldLocked(Adapter, Process))
            continue;
        if (vm->Inflight || vm->PendingCount != 0u)
        {
            /* Work the firmware may still run through a hole: terminal. The
             * running generation is reported as a fault, never left to time out. */
            struct agxw_vm_g17_fence *f =
                vm->Inflight ? agxw_vm_g17_fence_find(&st->Fences, vm->InflightFence, v) : NULL;

            if (f != NULL)
                f->state = AGXW_VM_G17_FENCE_FAULTED;
            AgxwG17rLose(st, vm->Job, AGXW_G17_JOB_ERR_MAPPING); /* boot 2: the GPU off first */
            AgxwG17rDropOutstanding(st);
            return;
        }
    }
}

static UCHAR AgxwG17LeafEditState(const uint64_t *Entries, ULONG Index, ULONG SkipFirst, ULONG SkipCount)
{
    if (Index - SkipFirst < SkipCount)
        return 2u;
    return Entries != NULL && (Entries[Index] & NTASI_AGX_UAT_PTE_VALID) != 0u;
}

VOID AgxwG17TraceLeafEdit(PAGXW_ADAPTER Adapter, PAGXW_PAGE_TABLE_SHADOW Twin,
                          uint64_t FirstVa, ULONG Count, UCHAR Operation, UCHAR Flags,
                          const uint64_t *Entries, ULONG SkipFirst, ULONG SkipCount)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    if (st == NULL || Twin == NULL || Twin->OwnerProcess == NULL || !Count)
        return;
    ULONG64 owner = AgxwProcessOrdinalLocked(Adapter, Twin->OwnerProcess);
    if (!owner)
        return;
    ULONG slot = (ULONG)(Twin - Adapter->PageTableShadows) + 1u;
    if (st->LeafEditCount && (Operation == 'T' || Operation == 'A')) {
        AGXW_LEAF_EDIT *prev = &st->LeafEdits[(st->LeafEditCount - 1u) % RTL_NUMBER_OF(st->LeafEdits)];
        if (prev->OwnerOrdinal == owner && prev->TwinSlot == slot && prev->Operation == Operation &&
            prev->Flags == Flags && prev->FirstVa + (uint64_t)prev->Count * NTASI_AGX_UAT_PAGE_SIZE == FirstVa) {
            prev->Count += Count;
            return;
        }
    }
    ULONG start = 0u;
    while (start < Count) {
        UCHAR state = AgxwG17LeafEditState(Entries, start, SkipFirst, SkipCount);
        ULONG end = start + 1u;
        while (end < Count && AgxwG17LeafEditState(Entries, end, SkipFirst, SkipCount) == state)
            end++;
        AGXW_LEAF_EDIT *edit = &st->LeafEdits[st->LeafEditCount++ % RTL_NUMBER_OF(st->LeafEdits)];
        edit->OwnerOrdinal = owner;
        edit->FirstVa = FirstVa + (uint64_t)start * NTASI_AGX_UAT_PAGE_SIZE;
        edit->Count = end - start;
        edit->TwinSlot = slot;
        edit->Operation = Operation;
        edit->Flags = Flags;
        edit->State = state;
        start = end;
    }
}

VOID AgxwG17TraceLeafHistory(PAGXW_ADAPTER Adapter, ULONG VmId, uint64_t Va, BOOLEAN Control)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    if (st == NULL || VmId >= AGXW_VM_CONTEXT_COUNT || !Va)
        return;
    ULONG64 owner = AgxwProcessOrdinalLocked(Adapter, st->Vm[VmId].Process);
    ULONG64 at = st->LeafEditCount;
    ULONG inspected = 0u, matches = 0u;
    ULONG tag = (Control ? 0x58u : 0x57u) << 24;
    while (at && inspected < RTL_NUMBER_OF(st->LeafEdits) && matches < 5u) {
        inspected++;
        const AGXW_LEAF_EDIT *e = &st->LeafEdits[--at % RTL_NUMBER_OF(st->LeafEdits)];
        if (e->OwnerOrdinal != owner || Va < e->FirstVa ||
            (Va - e->FirstVa) / NTASI_AGX_UAT_PAGE_SIZE >= e->Count)
            continue;
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                       (LONG)((e->TwinSlot << 16) | e->Count),
                       tag | ((ULONG)e->Operation << 16) | ((ULONG)e->Flags << 8) | e->State,
                       e->FirstVa);
        matches++;
    }
    if (!matches)
        AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_PLAN_REFUSED,
                       (LONG)inspected, tag, Va);
}

/* Fix 1b: the paging path skipped VidMm leaf writes that landed in the driver
 * range. Valid ones would mean VidMm placed a client page there. */
_Use_decl_annotations_
VOID AgxwG17RenderNoteLeafSkip(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Skipped,
                               ULONG ValidSkipped, ULONGLONG FirstVa)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG detail;

    AGXW_UNUSED(Process);
    if (st == NULL || Skipped == 0u)
        return;
    if (ValidSkipped != 0u && Process != NULL)
    {
        for (ULONG v = 1u; v < AGXW_VM_CONTEXT_COUNT; v++)
        {
            if (st->Vm[v].Assigned && st->Vm[v].Process == Process)
            {
                st->Vm[v].ObjectsVerified = FALSE;
                st->Vm[v].VerifiedObjectCount = 0u;
                AgxwG17rClearDriverPdeSnapLocked(&st->Vm[v]);
            }
        }
    }
    if (ValidSkipped == 0u &&
        InterlockedIncrement(&st->LeafSkipsJournaled) > AGXW_G17R_SKIP_JOURNAL)
        return;
    detail = (FirstVa & UINT64_C(0x3ffffffffff)) |
             ((ULONGLONG)(Skipped > 0x7ffu ? 0x7ffu : Skipped) << 42) |
             ((ULONGLONG)(ValidSkipped > 0x7ffu ? 0x7ffu : ValidSkipped) << 53);
    AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_DRIVER_RANGE_SKIP,
                   ValidSkipped != 0u ? STATUS_CONFLICTING_ADDRESSES : STATUS_SUCCESS, 0, detail);
}

_Use_decl_annotations_
VOID AgxwG17RenderNotePartialLeaf(PAGXW_ADAPTER Adapter, ULONG StartIndex, ULONG Count,
                                  ULONG Valid, ULONGLONG FirstVa)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG detail;

    if (st == NULL || Count == 0u)
        return;
    detail = (FirstVa & UINT64_C(0x3ffffffffff)) |
             ((ULONGLONG)(Count > 0x7ffu ? 0x7ffu : Count) << 42) |
             ((ULONGLONG)(Valid > 0x7ffu ? 0x7ffu : Valid) << 53);
    AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PARTIAL_LEAF,
                   STATUS_SUCCESS, StartIndex, detail);
}

/* ---- Never-fail paging (0.19.17.0, FAILURE-MODES-singlepage.md B) -------------------- */

/* Dropped updates journaled per boot before only powers of two of the adapter
 * count are (FAILURE-MODES D8). */
#define AGXW_G17R_DROP_JOURNAL 16

/* BuildPagingBuffer dropped a level-0 update of `Process`: journal it and, if
 * any of the process's VMs still has a generation running or queued (VidMm
 * should have idled the address space first), treat it like fix 1c's lost
 * mapping: fault the running fence, drop the outstanding work, adapter lost
 * (FAILURE-MODES D6). A VM with dropped binds never reaches the GPU. */
_Use_decl_annotations_
VOID AgxwG17RenderNoteDroppedLocked(PAGXW_ADAPTER Adapter, HANDLE Process, ULONG Where,
                                    LONG Status, ULONGLONG Detail, LONG AdapterCount)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || Process == NULL)
        return;
    /* Every process's first drop (the one its submit refusals name), the
     * first AGXW_G17R_DROP_JOURNAL of the boot, then powers of two. */
    if (((Where >> 22) & 0x3ffu) == 1u || AdapterCount <= AGXW_G17R_DROP_JOURNAL ||
        (AdapterCount & (AdapterCount - 1)) == 0)
        AgxwG17rRecord(st, AGXW_G17_DDI_BUILD_PAGING, AGXW_G17_REASON_PAGING_DROPPED, Status,
                       Where, Detail);
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
        return;
    for (ULONG v = 1; v < AGXW_VM_CONTEXT_COUNT; v++)
    {
        AGXW_G17R_VM *vm = &st->Vm[v];
        struct agxw_vm_g17_fence *f;

        if (!vm->Assigned || vm->Process != Process ||
            (!vm->Inflight && vm->PendingCount == 0u))
            continue;
        /* Queued behind a held head, nothing of it is with the firmware: the
         * drain refuses all of it. */
        if (AgxwG17RenderProcessHeldLocked(Adapter, Process))
        {
            AgxwG17rContainLocked(st, vm, v, AGXW_G17_DDI_BUILD_PAGING,
                                  AGXW_G17R_CONTAIN_HELPER_PAGE, Status, st->HelperHoldFence,
                                  FALSE);
            continue;
        }
        f = vm->Inflight ? agxw_vm_g17_fence_find(&st->Fences, vm->InflightFence, v) : NULL;
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED;
        AgxwG17rLose(st, vm->Job, AGXW_G17_JOB_ERR_MAPPING); /* boot 2: the GPU off first */
        AgxwG17rDropOutstanding(st);
        return;
    }
}

/* SubmitCommandVirtual, DeviceLock held, after the context resolved: refuse
 * every G17 submit of a process whose binds were dropped (FAILURE-MODES D4).
 * The line names the drop: status = the process's count, detail = its first
 * drop (agxw_g17_ddi_binds_dropped_detail). */
_Use_decl_annotations_
NTSTATUS AgxwG17RenderBindsDroppedLocked(PAGXW_ADAPTER Adapter, PAGXW_CONTEXT Context,
                                         uint32_t VmId, UINT SubmissionFenceId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    HANDLE process = NULL;
    uint64_t va = 0u;
    ULONG detail = 0u, operation = 0u, level = 0u, flags = 0u;
    LONG count = 0;
    BOOLEAN dropped;

    AGXW_UNUSED(SubmissionFenceId);
    if (st == NULL || VmId == 0u || VmId >= AGXW_VM_CONTEXT_COUNT)
        return STATUS_SUCCESS;
    if (Context != NULL && Context->Device != NULL)
        process = Context->Device->KmdProcess;
    dropped = AgxwProcessDroppedUpdatesLocked(Adapter, process, &count, &va, &detail,
                                              &operation, &level, &flags);
    if (!dropped && st->Vm[VmId].Assigned && st->Vm[VmId].Process != process)
        dropped = AgxwProcessDroppedUpdatesLocked(Adapter, st->Vm[VmId].Process, &count, &va,
                                                  &detail, &operation, &level, &flags);
    if (!dropped)
        return STATUS_SUCCESS;
    AgxwG17rRecord(st, AGXW_G17_DDI_SUBMIT, AGXW_G17_REASON_BINDS_DROPPED, count,
                   AGXW_G17R_WHERE(VmId, st->Vm[VmId].Context,
                                   Context != NULL ? Context->ContextId : 0u),
                   agxw_g17_ddi_binds_dropped_detail(va, detail, operation, flags, level));
    return STATUS_INVALID_DEVICE_STATE;
}

_Use_decl_annotations_
VOID AgxwG17RenderShadowCounters(PAGXW_ADAPTER Adapter, LONG *Leases, LONG *Live)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    *Leases = st != NULL ? InterlockedCompareExchange(&st->ShadowLeases, 0, 0) : 0;
    *Live = st != NULL ? InterlockedCompareExchange(&st->ShadowLive, 0, 0) : 0;
}

/* ---- Completion (the 2 ms poll worker) ---------------------------------------------- */

/* DeviceLock held: CPU access requires real retirement, including retained
 * owner slots, not only a zero software fence counter. */
BOOLEAN AgxwG17RenderCpuAccessReadyLocked(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    if (st == NULL || st->Boot == NULL || !st->Boot->running || st->Boot->faulted ||
        InterlockedCompareExchange(&st->Lost, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->TimeoutPending, 0, 0) != 0 ||
        Adapter->G17PrimaryWriteQuarantineCount != 0)
        return FALSE;
    if (st->SharedJob != NULL && !agxw_g17_job_retirement_proven(st->SharedJob))
        return FALSE;
    for (ULONG i = 0; i < AGXW_G17R_SLOTS; i++) {
        AGXW_G17R_VM *vm = &st->Vm[i];
        /* Containment: a broken but drained VM does not hold CPU access back
         * for the whole adapter (AgxwG17RenderProcessInflightLocked). */
        if (vm->Inflight || vm->PendingCount != 0 || AgxwG17rVmHasPrimaryWrites(vm) ||
            (vm->JobBroken && st->LegacyGlobalLose && !vm->Recovered) ||
            (vm->Job != NULL && !agxw_g17_job_retirement_proven(vm->Job)))
            return FALSE;
    }
    return TRUE;
}

_Use_decl_annotations_
LONG AgxwG17RenderOutstandingCount(PAGXW_ADAPTER Adapter)
{
    /* Producer S1: copies_with_gpu_outstanding (AgxwSnapshotCopyV2). */
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL ? InterlockedCompareExchange(&st->Outstanding, 0, 0) : 0;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderWorkOutstanding(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL && (InterlockedCompareExchange(&st->Outstanding, 0, 0) > 0 ||
                          InterlockedCompareExchange(&st->TimeoutPending, 0, 0) != 0 ||
                          (st->IdleServiceMs != 0u && !AgxwG17rSocHeld(st) &&
                           InterlockedCompareExchange(&st->Lost, 0, 0) == 0 &&
                           InterlockedCompareExchange(&st->PowerSuspended, 0, 0) == 0 &&
                           InterlockedCompareExchange(&st->DisplayOff, 0, 0) == 0 &&
                           st->Boot != NULL && st->Boot->running && !st->Boot->faulted));
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderFencesOutstanding(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL && InterlockedCompareExchange(&st->Outstanding, 0, 0) > 0;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderIdlePollDue(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG now;
    ULONGLONG lastWork;
    ULONGLONG lastPoll;

    if (st == NULL)
        return FALSE;
    if (InterlockedCompareExchange(&st->TimeoutPending, 0, 0) != 0)
        return TRUE;
    if (InterlockedCompareExchange(&st->PowerSuspended, 0, 0) != 0)
        return FALSE;
    if (InterlockedCompareExchange(&st->JournalUrgent, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->PersistPending, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->RefusalRecordPending, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->RefusalCountPending, 0, 0) != 0)
        return TRUE;
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0 ||
        AgxwG17rSocHeld(st) ||
        st->Boot == NULL || !st->Boot->running || st->Boot->faulted)
        return FALSE;
    now = KeQueryInterruptTime();
    lastWork = (ULONGLONG)InterlockedCompareExchange64(&st->LastWorkTime, 0, 0);
    lastPoll = (ULONGLONG)InterlockedCompareExchange64(&st->LastIdlePoll, 0, 0);
    if (st->Boot->current_effort != 0u)
    {
        ULONGLONG lastBoost = (ULONGLONG)InterlockedCompareExchange64(&st->LastBoostWorkTime, 0, 0);
        ULONGLONG lastCompute = (ULONGLONG)InterlockedCompareExchange64(&st->LastComputeTime, 0, 0);
        ULONGLONG refBoost = (lastBoost != 0ULL) ? lastBoost : lastWork;
        ULONG holdMs = st->IdleEffortHoldMs;
        if (lastCompute != 0ULL && lastCompute >= refBoost && holdMs < 1000u)
            holdMs = 1000u;
        if (InterlockedCompareExchange(&st->ThermalLevel, 0, 0) >= 2 && holdMs > 32u)
            holdMs = 32u;
        if (now >= refBoost && now - refBoost >= (ULONGLONG)holdMs * 10000ULL)
            return TRUE;
    }
    if (st->IdleServiceMs != 0u &&
        InterlockedCompareExchange(&st->DisplayOff, 0, 0) == 0)
    {
        ULONGLONG refTime = lastPoll > lastWork ? lastPoll : lastWork;
        if (now >= refTime && now - refTime >= (ULONGLONG)st->IdleServiceMs * 10000ULL)
            return TRUE;
    }
    return FALSE;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderIsPowerSuspended(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL &&
           (InterlockedCompareExchange(&st->PowerSuspended, 0, 0) != 0 || AgxwG17rSocHeld(st));
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderIsDisplayOff(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL &&
           InterlockedCompareExchange(&st->DisplayOff, 0, 0) != 0;
}

static VOID AgxwG17rCancelThermalTimer(AGXW_G17R_STATE *St)
{
    KIRQL oldIrql;
    PEX_TIMER coolTimer;

    if (St == NULL)
        return;
    KeAcquireSpinLock(&St->ThermalCoolLock, &oldIrql);
    coolTimer = St->ThermalCoolTimer;
    if (coolTimer != NULL)
        (VOID)ExCancelTimer(coolTimer, NULL);
    KeReleaseSpinLock(&St->ThermalCoolLock, oldIrql);
    (VOID)KeSetEvent(&St->ThermalCoolEvent, IO_NO_INCREMENT, FALSE);
}

_Use_decl_annotations_
VOID AgxwG17RenderSetDisplayOff(PAGXW_ADAPTER Adapter, BOOLEAN DisplayOff)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL)
        return;
    (VOID)InterlockedExchange(&st->DisplayOff, DisplayOff ? 1 : 0);
    if (DisplayOff)
    {
        BOOLEAN idle = FALSE;

        AgxwG17rCancelThermalTimer(st);
        AgxwG17rNotifyPmpBusy(st, FALSE);
        if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
            InterlockedCompareExchange(&st->Lost, 0, 0) == 0)
        {
            ULONGLONG deadline = KeQueryInterruptTime() + 500ULL * 10000ULL;

            /* Drain any in-flight GPU work so effort=0 lets firmware
             * idle_power_off cut GFX/GPX/AFR core rails autonomously, then
             * cancel the 250 ms completion watchdog while idle. */
            while (KeQueryInterruptTime() < deadline)
            {
                AgxwG17RenderService(Adapter);
                KeEnterCriticalRegion();
                ExAcquirePushLockExclusive(&Adapter->DeviceLock);
                idle = (st->InflightSlot == 0u && st->PendingCount == 0u &&
                        InterlockedCompareExchange(&st->Outstanding, 0, 0) == 0);
                if (idle)
                {
                    if (st->Boot != NULL && st->Boot->running && !st->Boot->faulted)
                    {
                        if (st->Boot->current_effort != 0u)
                            (VOID)agxw_g17_boot_set_effort(st->Boot, 0u);
                        AgxwG17rPollLocked(st);
                    }
                    AgxwCompletionPausePollForSuspend(Adapter);
                }
                ExReleasePushLockExclusive(&Adapter->DeviceLock);
                KeLeaveCriticalRegion();
                if (idle)
                    break;
                {
                    LARGE_INTEGER step;
                    step.QuadPart = -20000LL; /* 2 ms */
                    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &step);
                }
            }
            if (!idle)
            {
                KeEnterCriticalRegion();
                ExAcquirePushLockExclusive(&Adapter->DeviceLock);
                idle = (st->InflightSlot == 0u && st->PendingCount == 0u &&
                        InterlockedCompareExchange(&st->Outstanding, 0, 0) == 0);
                if (st->Boot != NULL && st->Boot->running && !st->Boot->faulted)
                {
                    if (st->Boot->current_effort != 0u)
                        (VOID)agxw_g17_boot_set_effort(st->Boot, 0u);
                    AgxwG17rPollLocked(st);
                }
                if (idle)
                    AgxwCompletionPausePollForSuspend(Adapter);
                ExReleasePushLockExclusive(&Adapter->DeviceLock);
                KeLeaveCriticalRegion();
            }
            AgxwG17rNotifyPmpBusy(st, FALSE);
        }
    }
    else
    {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
            InterlockedCompareExchange(&st->Lost, 0, 0) == 0)
        {
            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            (VOID)InterlockedExchange64(&st->LastIdlePoll, (LONG64)KeQueryInterruptTime());
            if (st->Boot != NULL && st->Boot->running && !st->Boot->faulted)
                AgxwG17rPollLocked(st);
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();
        }
        if (AgxwG17IrqRingHasPending(Adapter))
            (VOID)AgxwCompletionWakeFromG17Irq(Adapter);
        (VOID)AgxwCompletionArmPoll(Adapter);
    }
}

_Use_decl_annotations_
NTSTATUS AgxwG17RenderSuspend(PAGXW_ADAPTER Adapter, POWER_ACTION ActionType)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    ULONGLONG deadline;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)
        return STATUS_SUCCESS;

    AgxwG17rCancelThermalTimer(st);

    /* Drain any in-flight or queued GPU commands cleanly before marking the
     * adapter power-suspended so firmware is idle with effort floor 0. */
    deadline = KeQueryInterruptTime() + 2000ULL * 10000ULL;
    while (KeQueryInterruptTime() < deadline)
    {
        BOOLEAN idle;
        NTSTATUS offStatus = STATUS_SUCCESS;

        AgxwG17RenderService(Adapter);
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        idle = (st->InflightSlot == 0u && st->PendingCount == 0u &&
                InterlockedCompareExchange(&st->Outstanding, 0, 0) == 0);
        if (idle)
        {
            if (st->Boot != NULL && st->Boot->running && !st->Boot->faulted)
            {
                if (st->Boot->current_effort != 0u)
                    (VOID)agxw_g17_boot_set_effort(st->Boot, 0u);
                AgxwG17rPollLocked(st);
            }
            (VOID)InterlockedExchange(&st->PowerSuspended, 1);
            (VOID)AgxwG17rSocReleaseLocked(st);
            offStatus = AgxwG17SessionSuspendLocked(Adapter, ActionType);
        }
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (idle)
        {
            AgxwG17rNotifyPmpBusy(st, FALSE);
            AgxwCompletionPausePollForSuspend(Adapter);
            return offStatus;
        }
        {
            LARGE_INTEGER step;
            step.QuadPart = -20000LL; /* 2 ms */
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &step);
        }
    }

    {
        BOOLEAN idle;
        NTSTATUS offStatus = STATUS_SUCCESS;

        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        idle = (st->InflightSlot == 0u && st->PendingCount == 0u &&
                InterlockedCompareExchange(&st->Outstanding, 0, 0) == 0);
        (VOID)InterlockedExchange(&st->PowerSuspended, 1);
        (VOID)AgxwG17rSocReleaseLocked(st);
        if (st->Boot != NULL && st->Boot->running && !st->Boot->faulted &&
            st->Boot->current_effort != 0u)
            (VOID)agxw_g17_boot_set_effort(st->Boot, 0u);
        if (idle)
            offStatus = AgxwG17SessionSuspendLocked(Adapter, ActionType);
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (idle)
            AgxwCompletionPausePollForSuspend(Adapter);
        return idle ? offStatus : STATUS_IO_TIMEOUT;
    }
}

_Use_decl_annotations_
NTSTATUS AgxwG17RenderResume(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN wasSuspended;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_SUCCESS;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    status = AgxwG17rSocReleaseLocked(st);
    if (AgxwG17rPowerLostLocked(st))
        status = AgxwG17rColdRestartLocked(st);
    wasSuspended = (InterlockedExchange(&st->PowerSuspended, 0) != 0);
    if (wasSuspended && InterlockedCompareExchange(&st->Lost, 0, 0) == 0 &&
        st->Boot != NULL && st->Boot->running && !st->Boot->faulted)
    {
        (VOID)InterlockedExchange64(&st->LastIdlePoll, (LONG64)KeQueryInterruptTime());
        AgxwG17rPollLocked(st);
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (wasSuspended)
        (VOID)AgxwCompletionArmPoll(Adapter);
    return status;
}

/* DeviceLock held: anything that still runs, waits or was not reported, or
 * that ended less than AGXW_G17R_SOC_QUIET_100NS ago (W7). */
static BOOLEAN AgxwG17rSocBusyLocked(AGXW_G17R_STATE *St)
{
    const ULONGLONG now = KeQueryInterruptTime();
    const ULONGLONG work = (ULONGLONG)InterlockedCompareExchange64(&St->LastWorkTime, 0, 0);
    const ULONGLONG retire = (ULONGLONG)InterlockedCompareExchange64(&St->LastRetireTime, 0, 0);
    const ULONGLONG last = work > retire ? work : retire;

    return St->InflightSlot != 0u || St->PendingCount != 0u || St->Fences.count != 0u ||
           InterlockedCompareExchange(&St->Outstanding, 0, 0) != 0 ||
           InterlockedCompareExchange(&St->TimeoutPending, 0, 0) != 0 ||
           InterlockedCompareExchange(&St->TaWatchActive, 0, 0) != 0 ||
           now < last || now - last < AGXW_G17R_SOC_QUIET_100NS;
}

_Use_decl_annotations_
NTSTATUS AgxwG17RenderSocHold(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    NTSTATUS status;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (AgxwG17rSocHeld(st))
        status = STATUS_SUCCESS;
    else if (Adapter->Stopping || Adapter->PnpRetainedStop || st->Boot == NULL ||
             !st->Boot->running || st->Boot->faulted ||
             InterlockedCompareExchange(&st->PowerSuspended, 0, 0) != 0 ||
             InterlockedCompareExchange(&st->Lost, 0, 0) != 0 ||
             InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) != 0)
        status = STATUS_INVALID_DEVICE_STATE;
    else if (AgxwG17rSocBusyLocked(st))
        status = STATUS_DEVICE_BUSY;
    else if (st->Boot->current_effort != 0u)
    {
        (VOID)agxw_g17_boot_set_effort(st->Boot, 0u);
        status = STATUS_DEVICE_BUSY; /* the firmware is given its time to see it */
    }
    else if (!AgxwG17rIdlePollLocked(st, KeQueryInterruptTime())) /* W4 */
        status = STATUS_INVALID_DEVICE_STATE;
    else
        status = AgxwG17SessionSocHoldLocked(Adapter);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return status;
}

_Use_decl_annotations_
VOID AgxwG17RenderSocRelease(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    (VOID)AgxwG17rSocReleaseLocked(st);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderNeedsFastPoll(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL &&
           (InterlockedCompareExchange(&st->FastPollNeeded, 0, 0) != 0 ||
            InterlockedCompareExchange(&st->HeadNotifyPending, 0, 0) != 0);
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderNeedsTimerFastPoll(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL &&
           (InterlockedCompareExchange(&st->FastPollNeeded, 0, 0) >= 2 ||
            InterlockedCompareExchange(&st->HeadNotifyPending, 0, 0) != 0);
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderHasTaWatch(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL && st->TaThreadPollMaxUs != 0u &&
           InterlockedCompareExchange(&st->TaWatchActive, 0, 0) != 0;
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderPeekTaReady(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    struct agxw_g17_job *job;
    uint32_t outerHead;

    if (st == NULL || InterlockedCompareExchange(&st->TaWatchActive, 0, 0) == 0)
        return FALSE;
    KeMemoryBarrier();
    job = st->TaWatchJob;
    outerHead = (uint32_t)InterlockedCompareExchange(&st->TaWatchOuterHead, 0, 0);
    if (job == NULL)
        return FALSE;
    return agxw_g17_job_ta_split_ready_at(job, outerHead) != 0;
}

_Use_decl_annotations_
ULONG AgxwG17RenderTaPollMaxUs(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    return st != NULL ? st->TaThreadPollMaxUs : 0u;
}

_Use_decl_annotations_
VOID AgxwG17RenderNoteTaPollOutcome(PAGXW_ADAPTER Adapter, BOOLEAN Hit)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL)
        return;
    if (Hit)
        (VOID)InterlockedIncrement(&st->TaPollHits);
    else
        (VOID)InterlockedIncrement(&st->TaPollMisses);
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderHoldsFence(PAGXW_ADAPTER Adapter, UINT Fence)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    uint64_t snapshot;

    if (st == NULL)
        return FALSE;
    snapshot = (uint64_t)InterlockedCompareExchange64(&st->FenceSnapshot, 0, 0);
    if (!agxw_vm_g17_fence_holds(snapshot, (uint32_t)Fence))
        return FALSE;
    if (InterlockedExchange(&st->LastHeldFence, (LONG)Fence) != (LONG)Fence)
        AgxwG17rRecord(st, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_FENCE_REFUSED,
                       AGXW_G17_FENCE_HELD, 0,
                       ((ULONGLONG)(uint32_t)snapshot << 32) | (uint32_t)Fence);
    return TRUE;
}

/* DeviceLock held. Wave 5 (Option 2A): while Slot has room in its depth-8
 * hardware pipeline, pull contiguous same-VM, same-geometry paired renders
 * from the head of St->PendingQueue straight onto the live hardware ring. */
static int AgxwG17rRefillPipelineLocked(AGXW_G17R_STATE *St, ULONG Slot)
{
    AGXW_G17R_VM *vm;
    BOOLEAN published = FALSE;
    struct agxw_g17_job *deferJob = NULL;

    if (St->SharedContext == 0u || Slot == 0u || Slot >= AGXW_VM_CONTEXT_COUNT)
        return 0;
    vm = &St->Vm[Slot];
    if (!vm->Assigned || !vm->Published || vm->Job == NULL ||
        vm->JobBroken || vm->Stale || vm->Redirected ||
        St->InflightSlot != Slot || St->SharedJobOwner != Slot ||
        St->ActiveSlot != Slot || AgxwG17rVmHasStandardPrimaryInflight(vm))
        return 0;
    if (!vm->Job->defer_doorbell &&
        St->Boot != NULL && !St->Boot->config.is_g14_v27_2 &&
        !St->Boot->config.is_g16x && !St->Boot->config.is_g18g &&
        !(agxw_g17_profile_is_m5_graph(St->Boot->profile) && St->M5NoDeferDoorbell) &&
        St->PendingCount > 1u)
    {
        deferJob = vm->Job;
        deferJob->defer_doorbell = 1u;
    }
    while (St->PendingCount != 0u && vm->InflightCount > 0u &&
           !AgxwG17rVmHasStandardPrimaryInflight(vm) &&
           vm->InflightCount < (AgxwG17rIsV27Recoverable(St->Boot)
                                    ? AGXW_G17R_MAX_INFLIGHT
                                    : AGXW_G17_JOB_MAX_INFLIGHT))
    {
        AGXW_G17R_PENDING_SUBMIT *p = &St->PendingQueue[St->PendingHead];
        AGXW_PRIMARY_WRITE_SET *primaryWrites;
        struct agxw_vm_g17_fence *f;
        BOOLEAN lost = FALSE;
        NTSTATUS status;

        const BOOLEAN pCompute = p->Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE;
        const BOOLEAN pFinal = p->FinalInSubmit;
        const BOOLEAN allowStandardFinal =
            AgxwPrimaryWritesIsPublished(p->PrimaryWrites);
        const ULONG pSlot = p->Slot;
        const BOOLEAN sameSlot = (pSlot == Slot);
        const BOOLEAN sameRootAlias =
            !sameSlot && AgxwG17rSameRootPipelineAllowedLocked(St, Slot, pSlot);
        AGXW_G17R_VM *ownerVm =
            (pSlot != 0u && pSlot < AGXW_VM_CONTEXT_COUNT) ? &St->Vm[pSlot] : NULL;
        if ((!sameSlot && !sameRootAlias) || ownerVm == NULL ||
            (p->Header.cmd_type != NTASI_KMD_UAPI_CMD_RENDER && !pCompute) ||
            (AgxwPrimaryWritesHasStandardPrimary(p->PrimaryWrites) && !allowStandardFinal) ||
            p->PrepPrimaryWrites != NULL ||
            (pCompute && AgxwG17rComputeTouchesQueries(p->Payload, p->Bytes) &&
             AgxwG17rVmHasTimestampInflight(vm)) ||
            (pCompute ? (agxw_g17_job_can_pipeline_compute_cmd(vm->Job, p->Payload, p->Bytes) == 0)
                      : (agxw_g17_job_can_pipeline(vm->Job, p->Payload, p->Bytes) == 0)))
        {
            if ((sameSlot || sameRootAlias) && ownerVm != NULL &&
                ((AgxwPrimaryWritesHasStandardPrimary(p->PrimaryWrites) && !allowStandardFinal) ||
                 p->PrepPrimaryWrites != NULL))
                (VOID)InterlockedIncrement(&St->StdPrimPipeBlocks);
            break;
        }
        /* The drain holds it once the work in flight is done. */
        if (St->HelperHoldMs != 0u && !AgxwG17rHelperPageReadyLocked(St, ownerVm, pSlot, p->Fence))
            break;
        if (sameRootAlias)
            (VOID)InterlockedIncrement(&St->SameRootPipeHits);
        primaryWrites = p->PrimaryWrites;
        p->PrimaryWrites = NULL;
        St->PendingHead = (St->PendingHead + 1u) % AGXW_G17R_PENDING_GLOBAL;
        St->PendingCount--;
        if (ownerVm->PendingCount != 0u)
            ownerVm->PendingCount--;
        f = agxw_vm_g17_fence_find(&St->Fences, p->Fence, pSlot);
        status = AgxwG17rPublish(St, vm, Slot, pSlot, &p->Header, p->Payload, p->Bytes,
                                 pCompute ? &p->ComputeResourcePlan : NULL,
                                 pCompute ? NULL : &p->RenderResourcePlan,
                                 p->Fence, p->ContextId, p->ContextGen, p->UscExecBase, primaryWrites,
                                 allowStandardFinal, pFinal, &lost);
        if (NT_SUCCESS(status))
        {
            if (f != NULL && pFinal)
                f->state = AGXW_VM_G17_FENCE_PUBLISHED;
            AgxwG17rNoteRanLocked(ownerVm, p->Fence, pFinal);
            (VOID)InterlockedIncrement(&St->PipelineHits);
            St->LastServiceDrainedPending = TRUE;
            published = TRUE;
            continue;
        }
        /* Containment: a refusal (not lost) of one VM's queued command. */
        if (!lost && AgxwG17rContainableLocked(St, vm->Job) &&
            AgxwG17rContainWritesLocked(St, vm, pSlot, p->Fence,
                                        AgxwG17rFenceRanLocked(ownerVm, p->Fence), &primaryWrites))
        {
            int dbStatus = 0;
            if (deferJob != NULL)
            {
                dbStatus = agxw_g17_job_flush_doorbell(deferJob);
                deferJob = NULL;
            }
            if (dbStatus == 0)
            {
                AgxwG17rContainLocked(St, ownerVm, pSlot, AGXW_G17_DDI_SERVICE,
                                      AGXW_G17R_CONTAIN_REFILL, (LONG)status, p->Fence, TRUE);
                AgxwG17rAbandonFenceLocked(St, vm, pSlot, p->Fence);
                if (published)
                    AgxwG17rSyncFastPollLocked(St, FALSE);
                return 0; /* the rest of its queue is refused at the drain */
            }
            lost = TRUE;
            status = dbStatus;
        }
        if (deferJob != NULL)
        {
            deferJob->defer_doorbell = 0u;
            deferJob->doorbell_pending = 0u;
            deferJob = NULL;
        }
        vm->JobBroken = TRUE;
        if (lost)
            AgxwPrimaryWritesQuarantineLocked(St->Adapter, &primaryWrites);
        else
            AgxwPrimaryWritesCancelLocked(St->Adapter, &primaryWrites);
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED;
        AgxwG17rLose(St, St->SharedJob, (LONG)status);
        AgxwG17rDropOutstanding(St);
        return lost ? AGXW_G17_JOB_ERR_FIRMWARE : AGXW_G17_JOB_ERR_STATE;
    }
    if (deferJob != NULL)
    {
        int dbStatus = agxw_g17_job_flush_doorbell(deferJob);
        deferJob = NULL;
        if (dbStatus != 0)
        {
            vm->JobBroken = TRUE;
            AgxwG17rLose(St, St->SharedJob, dbStatus);
            AgxwG17rDropOutstanding(St);
            return AGXW_G17_JOB_ERR_FIRMWARE;
        }
    }
    if (published)
        AgxwG17rSyncFastPollLocked(St, FALSE);
    return 0;
}

/* DeviceLock held. Drain global FIFO pending submits (Item 50) while nothing
 * is in flight, handing off the shared job & TTBAT slot between VMs in strict
 * submission order, then filling up to depth-16 same-VM pipelined slots.
 * Returns 0, or a negative job result after terminal loss. */
static int AgxwG17rDrainPendingLocked(AGXW_G17R_STATE *St)
{
    const BOOLEAN waited = St->HelperHoldSlot != 0u;
    BOOLEAN published = FALSE;
    while (St->PendingCount != 0u && St->InflightSlot == 0u)
    {
        AGXW_G17R_PENDING_SUBMIT *p = &St->PendingQueue[St->PendingHead];
        ULONG nextSlot = p->Slot;
        AGXW_G17R_VM *nextVm =
            (nextSlot != 0u && nextSlot < AGXW_VM_CONTEXT_COUNT) ? &St->Vm[nextSlot] : NULL;
        AGXW_PRIMARY_WRITE_SET *primaryWrites = p->PrimaryWrites;
        AGXW_PRIMARY_WRITE_SET *prepPrimary = p->PrepPrimaryWrites;
        const BOOLEAN pFinal = p->FinalInSubmit;
        const BOOLEAN pCompute = p->Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE;
        struct agxw_vm_g17_fence *f;
        struct agxw_g17_job *deferJob = NULL;
        BOOLEAN lost = FALSE;
        BOOLEAN replayFirst = FALSE;
        NTSTATUS status;
        const AGXW_G17R_HELPER_HOLD hold = AgxwG17rHelperHoldLocked(St);

        if (hold == AGXW_G17R_HELPER_WAIT)
            break;
        p->PrimaryWrites = NULL;
        p->PrepPrimaryWrites = NULL;
        St->PendingHead = (St->PendingHead + 1u) % AGXW_G17R_PENDING_GLOBAL;
        St->PendingCount--;
        if (nextVm != NULL && nextVm->PendingCount != 0u)
            nextVm->PendingCount--;
        f = agxw_vm_g17_fence_find(&St->Fences, p->Fence, nextSlot);
        if (nextVm != NULL && nextVm->JobBroken &&
            (AgxwG17rIsV27Recoverable(St->Boot) || nextVm->Recovered))
        {
            /* prepPrimary only names the set the submit's final entry owns,
             * still queued behind: released there, once. */
            AgxwPrimaryWritesCancelLocked(St->Adapter, &primaryWrites);
            if (f != NULL && f->state != AGXW_VM_G17_FENCE_FAULTED)
                f->state = AGXW_VM_G17_FENCE_DROPPED;
            continue;
        }
        if (nextVm == NULL || !nextVm->Assigned || !nextVm->Published)
        {
            status = STATUS_INVALID_DEVICE_STATE;
        }
        else if (hold == AGXW_G17R_HELPER_REFUSE)
        {
            status = STATUS_IO_TIMEOUT;
        }
        else
        {
            status = STATUS_SUCCESS;
            if (St->SharedJob == NULL)
            {
                /* It was queued before there was a job, so it opens the job, as
                 * the submit would have: generation 1 replays the command. What
                 * can refuse it afterwards is asked first, its VM and the pages
                 * it writes: a job left without generation 1 serves nobody. */
                status = nextVm->JobBroken || nextVm->Stale || nextVm->Redirected
                             ? STATUS_INVALID_DEVICE_STATE
                             : AgxwPrimaryWritesValidateLocked(
                                   St->Adapter, prepPrimary != NULL ? prepPrimary : primaryWrites, TRUE);
                if (NT_SUCCESS(status))
                    status = AgxwG17rOpenJob(St, nextVm, nextSlot, p->ContextId, &p->Header, p->Payload,
                                             p->Bytes, pCompute ? NULL : &p->RenderResourcePlan,
                                             p->Fence);
                replayFirst = NT_SUCCESS(status) && !pCompute;
                lost = InterlockedCompareExchange(&St->Lost, 0, 0) != 0;
            }
            else if (St->SharedJobOwner != nextSlot || St->ActiveSlot != nextSlot)
                status = AgxwG17rHandOffToVmLocked(St, nextVm, nextSlot, AGXW_G17_DDI_SERVICE,
                                                   p->ContextId, &lost);
            if (NT_SUCCESS(status) && prepPrimary != NULL)
                status = AgxwPrimaryWritesValidateLocked(St->Adapter, prepPrimary, TRUE);
            /* GPU is idle (St->InflightSlot == 0): publish command 0 with an
             * immediate doorbell so the GPU starts executing right away while
             * AgxwG17rRefillPipelineLocked() batches doorbells and runs CPU
             * render-unit scrubs for queued commands 1..N-1 in parallel. */
            if (NT_SUCCESS(status))
                status = AgxwG17rPublish(
                    St, nextVm, nextSlot, nextSlot, &p->Header,
                    replayFirst ? NULL : p->Payload, replayFirst ? 0u : p->Bytes,
                    pCompute ? &p->ComputeResourcePlan : NULL,
                    pCompute ? NULL : &p->RenderResourcePlan,
                    p->Fence, p->ContextId, p->ContextGen, p->UscExecBase, primaryWrites,
                    AgxwPrimaryWritesIsPublished(primaryWrites), pFinal, &lost);
        }
        if (NT_SUCCESS(status))
        {
            int refill;
            if (prepPrimary != NULL)
                AgxwPrimaryWritesPublishedLocked(prepPrimary);
            if (f != NULL && pFinal)
                f->state = AGXW_VM_G17_FENCE_PUBLISHED;
            AgxwG17rNoteRanLocked(nextVm, p->Fence, pFinal);
            St->LastServiceDrainedPending = TRUE;
            published = TRUE;
            refill = AgxwG17rRefillPipelineLocked(St, nextSlot);
            if (refill < 0)
            {
                if (deferJob != NULL)
                {
                    deferJob->defer_doorbell = 0u;
                    deferJob->doorbell_pending = 0u;
                }
                return refill;
            }
            if (deferJob != NULL)
            {
                int dbStatus = agxw_g17_job_flush_doorbell(deferJob);
                deferJob = NULL;
                if (dbStatus != 0)
                {
                    nextVm->JobBroken = TRUE;
                    if (f != NULL)
                        f->state = AGXW_VM_G17_FENCE_FAULTED;
                    AgxwG17rLose(St, St->SharedJob, dbStatus);
                    AgxwG17rDropOutstanding(St);
                    return AGXW_G17_JOB_ERR_FIRMWARE;
                }
            }
            continue;
        }
        if (deferJob != NULL)
        {
            deferJob->defer_doorbell = 0u;
            deferJob->doorbell_pending = 0u;
            deferJob = NULL;
        }
        if (!lost)
            AgxwG17rFirstRenderRefusedLocked(St, (LONG)status);
        /* Containment: a hand-off or publication refused for one VM's queued
         * command (not lost). Nothing is in flight (InflightSlot == 0), so
         * its write set, found in the fence's final entry when it is not its
         * own (prepPrimary only names that one), is finished and its fence
         * completes at once. A VM that is gone (NULL, unassigned) only drops
         * the command. */
        if (!lost && AgxwG17rContainableLocked(St, St->SharedJob) &&
            AgxwG17rContainWritesLocked(St, nextVm, nextSlot, p->Fence,
                                        AgxwG17rFenceRanLocked(nextVm, p->Fence), &primaryWrites))
        {
            AgxwG17rContainLocked(St, nextVm != NULL && nextVm->Assigned ? nextVm : NULL,
                                  nextSlot, AGXW_G17_DDI_SERVICE,
                                  hold == AGXW_G17R_HELPER_REFUSE ? AGXW_G17R_CONTAIN_HELPER_PAGE
                                                                  : AGXW_G17R_CONTAIN_DRAIN,
                                  (LONG)status, p->Fence, TRUE);
            AgxwG17rAbandonFenceLocked(St, nextVm, nextSlot, p->Fence);
            continue;
        }
        /* An accepted packet the job could not run: report it as a fault (TDR)
         * rather than as work that ran. Terminal either way (H8: GPU off). */
        if (nextVm != NULL)
            nextVm->JobBroken = TRUE;
        if (lost)
            AgxwPrimaryWritesQuarantineLocked(St->Adapter, &primaryWrites);
        else
            AgxwPrimaryWritesCancelLocked(St->Adapter, &primaryWrites);
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED;
        /* An open that lost the adapter did both itself. */
        if (InterlockedCompareExchange(&St->Lost, 0, 0) == 0)
        {
            AgxwG17rLose(St, St->SharedJob, (LONG)status);
            AgxwG17rDropOutstanding(St);
        }
        return lost ? AGXW_G17_JOB_ERR_FIRMWARE : AGXW_G17_JOB_ERR_STATE;
    }
    if (published || waited || St->HelperHoldSlot != 0u)
        AgxwG17rSyncFastPollLocked(St, FALSE);
    return 0;
}

/* DeviceLock held. One bounded service step for one slot (live or retained).
 * Retires all completed oldest pipelined slots, refills open pipeline slots
 * from same-VM pending submits, or drains pending work when idle.
 * Returns 0, or a negative job result after which the adapter is lost. */
static int AgxwG17rServiceSlotLocked(AGXW_G17R_STATE *St, ULONG Slot, BOOLEAN DeferCrossVmDrain)
{
    AGXW_G17R_VM *vm = &St->Vm[Slot];
    BOOLEAN retiredAny = FALSE;

    if (!vm->Inflight || vm->Job == NULL)
        return 0;
    while (vm->InflightCount > 0u && vm->Job != NULL)
    {
        AGXW_G17R_INFLIGHT_SLOT *headSlot = &vm->InflightSlots[vm->InflightHead];
        const UINT headFence = headSlot->Fence;
        const uint32_t headGen = headSlot->Generation;
        const BOOLEAN wasTa = (vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_TA);
        const BOOLEAN wasDraw = (vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_DRAW);
        const BOOLEAN wasCompute = (vm->Job->inflight_phase == AGXW_G17_JOB_PHASE_COMPUTE);
        struct agxw_vm_g17_fence *f;
        uint64_t tag = 0;
        int result;

        result = agxw_g17_job_service(vm->Job, &tag);
        if (wasTa && result >= 0 && vm->Job->inflight_phase != AGXW_G17_JOB_PHASE_TA)
        {
            const struct agxw_g17_job_generation *genRec =
                agxw_g17_job_generation_record(vm->Job, headGen);
            uint64_t hwTaDelta = AgxwG17rReadHwTimestampDelta(
                vm->Job, headGen, FALSE, genRec != NULL ? genRec->split_ta_end : 0u);
            if (hwTaDelta != 0u)
            {
                (VOID)InterlockedIncrement64(&St->HwTaCount);
                (VOID)InterlockedExchangeAdd64(&St->HwTaTotalTicks, (LONG64)hwTaDelta);
            }
            headSlot->SplitTaRecorded = TRUE;
            if (headSlot->SubmitQpc != 0 && headSlot->FragQpc == 0)
            {
                LARGE_INTEGER taFreq = {0};
                LARGE_INTEGER taQpc = KeQueryPerformanceCounter(&taFreq);
                if (taFreq.QuadPart > 0 && taQpc.QuadPart > headSlot->SubmitQpc)
                {
                    LONG64 taUs = ((taQpc.QuadPart - headSlot->SubmitQpc) * 1000000ll) /
                                  taFreq.QuadPart;
                    (VOID)InterlockedIncrement64(&St->TaCount);
                    (VOID)InterlockedExchangeAdd64(&St->TaTotalUs, taUs);
                }
                headSlot->FragQpc = taQpc.QuadPart;
                AgxwG17rVmSyncHead(vm);
            }
        }
        /* Watchdog-race killer: when AIC 1126 delivers the GFX completion IRQ
         * slightly before all GPU completion memory fields finish settling across
         * the SoC fabric, spin briefly (<= 50 us) to retire immediately rather
         * than waiting for the fallback timer. */
        if ((wasDraw || wasCompute) && result == AGXW_G17_JOB_SERVICE_PENDING &&
            agxw_g17_job_needs_settle(vm->Job) != 0)
        {
            for (ULONG settle = 0u; settle < 25u; settle++)
            {
                KeStallExecutionProcessor(2u);
                result = agxw_g17_job_service(vm->Job, &tag);
                if (result != AGXW_G17_JOB_SERVICE_PENDING)
                {
                    if (result == AGXW_G17_JOB_SERVICE_RETIRED)
                        (VOID)InterlockedIncrement(&St->DrawSettleHits);
                    break;
                }
            }
        }
        if (St->Boot != NULL && St->Boot->config.is_g14_v27_2 != 0u)
            AgxwG17rSyncG14ObjectsLocked(St, vm, Slot);
        agxw_g17_stall_serviced(&St->Stall, Slot, headFence, result);
        if (result == AGXW_G17_JOB_SERVICE_PENDING)
        {
            AgxwG17rSyncFastPollLocked(St, TRUE);
            break;
        }
        if (!headSlot->Compute && result == AGXW_G17_JOB_SERVICE_RETIRED)
        {
            uint64_t taStart = 0u, taEnd = 0u, fragStart = 0u, fragEnd = 0u;
            BOOLEAN haveHwTs;
            KeMemoryBarrier();
            haveHwTs = (agxw_g17_job_read_timestamps(vm->Job, headGen, &taStart, &taEnd,
                                                     &fragStart, &fragEnd) != 0);
            if (haveHwTs)
            {
                if (!headSlot->SplitTaRecorded && taStart != 0u && taEnd > taStart &&
                    (taEnd - taStart) < UINT64_C(0x100000000))
                {
                    (VOID)InterlockedIncrement64(&St->HwTaCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwTaTotalTicks, (LONG64)(taEnd - taStart));
                }
                if (fragStart != 0u && fragEnd > fragStart &&
                    (fragEnd - fragStart) < UINT64_C(0x100000000))
                {
                    (VOID)InterlockedIncrement64(&St->HwFragCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwFragTotalTicks,
                                                   (LONG64)(fragEnd - fragStart));
                }
                if (taEnd != 0u && fragStart > taEnd &&
                    (fragStart - taEnd) < UINT64_C(0x100000000))
                {
                    (VOID)InterlockedIncrement64(&St->HwTaToFragGapCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwTaToFragGapTotalTicks,
                                                   (LONG64)(fragStart - taEnd));
                }
                if (taStart != 0u && fragEnd > taStart &&
                    (fragEnd - taStart) < UINT64_C(0x100000000))
                {
                    (VOID)InterlockedIncrement64(&St->HwSpanCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwSpanTotalTicks,
                                                   (LONG64)(fragEnd - taStart));
                }
            }
            if (headSlot->HasTs)
            {
                const uint64_t ticks4[4] = {
                    taStart,
                    taEnd != 0u ? taEnd : taStart,
                    fragStart != 0u ? fragStart : (taEnd != 0u ? taEnd : taStart),
                    fragEnd != 0u ? fragEnd : (fragStart != 0u ? fragStart : taEnd)
                };
                for (uint32_t ti = 0u; ti < 4u; ti++)
                {
                    if (headSlot->TsPa[ti] != 0u)
                    {
                        uint64_t ns = 0u;
                        if (!haveHwTs || ticks4[ti] == 0u ||
                            agxw_clock_ticks_to_ns(24000000u, ticks4[ti], &ns) != 0 || ns == 0u)
                            ns = 1u;
                        AgxwG17rWriteTimestampPa(headSlot->TsPa[ti], ns);
                    }
                }
            }
        }
        if (headSlot->Compute && result == AGXW_G17_JOB_SERVICE_RETIRED)
        {
            uint64_t cStart = 0u, cEnd = 0u;
            BOOLEAN haveHwTs;
            KeMemoryBarrier();
            haveHwTs = (agxw_g17_job_read_compute_timestamps(vm->Job, headGen, &cStart, &cEnd) != 0);
            if (headSlot->HasTs)
            {
                const uint64_t ticks2[2] = { cStart, cEnd != 0u ? cEnd : cStart };
                for (uint32_t ti = 0u; ti < 2u; ti++)
                {
                    if (headSlot->TsPa[ti] != 0u)
                    {
                        uint64_t ns = 0u;
                        if (!haveHwTs || ticks2[ti] == 0u ||
                            agxw_clock_ticks_to_ns(24000000u, ticks2[ti], &ns) != 0 || ns == 0u)
                            ns = 1u;
                        AgxwG17rWriteTimestampPa(headSlot->TsPa[ti], ns);
                    }
                }
            }
            if (cStart != 0u && cEnd > cStart && (cEnd - cStart) < UINT64_C(0x100000000))
            {
                const LONG64 ticks = (LONG64)(cEnd - cStart);
                (VOID)InterlockedIncrement64(&St->HwComputeCount);
                (VOID)InterlockedExchangeAdd64(&St->HwComputeTotalTicks, ticks);
                if (headSlot->ComputeClass == 2u)
                {
                    LONG64 curMax = InterlockedCompareExchange64(&St->HwRtComputeMaxTicks, 0, 0);
                    (VOID)InterlockedIncrement64(&St->HwRtComputeCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwRtComputeTotalTicks, ticks);
                    if (ticks > curMax)
                        (VOID)InterlockedCompareExchange64(&St->HwRtComputeMaxTicks, ticks, curMax);
                }
                else if (headSlot->ComputeClass == 1u)
                {
                    LONG64 curMax = InterlockedCompareExchange64(&St->HwAsComputeMaxTicks, 0, 0);
                    (VOID)InterlockedIncrement64(&St->HwAsComputeCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwAsComputeTotalTicks, ticks);
                    if (ticks > curMax)
                        (VOID)InterlockedCompareExchange64(&St->HwAsComputeMaxTicks, ticks, curMax);
                }
                else
                {
                    LONG64 curMax = InterlockedCompareExchange64(&St->HwOtherComputeMaxTicks, 0, 0);
                    (VOID)InterlockedIncrement64(&St->HwOtherComputeCount);
                    (VOID)InterlockedExchangeAdd64(&St->HwOtherComputeTotalTicks, ticks);
                    if (ticks > curMax)
                        (VOID)InterlockedCompareExchange64(&St->HwOtherComputeMaxTicks, ticks, curMax);
                    /* 24 MHz G15C ticks: 100us=2400, 500us=12000, 2000us=48000 */
                    if (ticks < 2400ll)
                        (VOID)InterlockedIncrement64(&St->HwOtherComputeB0);
                    else if (ticks < 12000ll)
                        (VOID)InterlockedIncrement64(&St->HwOtherComputeB1);
                    else if (ticks < 48000ll)
                        (VOID)InterlockedIncrement64(&St->HwOtherComputeB2);
                    else
                        (VOID)InterlockedIncrement64(&St->HwOtherComputeB3);
                }
            }
        }
        if (headSlot->PrimaryWrites != NULL && result >= 0)
        {
            const BOOLEAN retiredProven =
                vm->InflightCount > 1u
                    ? ((headSlot->Compute
                            ? agxw_g17_job_compute_generation_retired_proven(vm->Job, headGen)
                            : agxw_g17_job_generation_retired_proven(vm->Job, headGen)) != 0)
                    : (agxw_g17_job_retirement_proven(vm->Job) != 0);
            if (result != AGXW_G17_JOB_SERVICE_RETIRED || tag != headFence ||
                !retiredProven ||
                !NT_SUCCESS(AgxwPrimaryWritesCompleteLocked(St->Adapter, &headSlot->PrimaryWrites)))
                result = AGXW_G17_JOB_ERR_STATE;
        }
        const ULONG ownerSlot = (headSlot->OwnerSlot != 0u) ? headSlot->OwnerSlot : Slot;
        f = agxw_vm_g17_fence_find(&St->Fences, headFence, ownerSlot);
        if (result < 0)
        {
            if (AgxwG17rRecoverG15FaultLocked(St, Slot, vm, headFence, result, TRUE))
                return 0;
            if (St->InflightSlot == Slot)
            {
                St->InflightSlot = 0u;
                St->LastPublishedSlot = 0u;
            }
            vm->JobBroken = TRUE;
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_JOB_FAULTED, result,
                           AGXW_G17R_WHERE(ownerSlot, vm->Context, 0),
                           ((ULONGLONG)vm->Job->trace.failed_stage << 32) | headFence);
            if (f != NULL)
                f->state = AGXW_VM_G17_FENCE_FAULTED; /* reported; everything else dropped */
            AgxwG17rLose(St, vm->Job, result); /* boot 2: the GPU off first */
            AgxwG17rDropOutstanding(St);
            return result;
        }
        /* RETIRED, or IDLE (nothing in flight after all): the generation is done. */
        if (result != AGXW_G17_JOB_SERVICE_RETIRED || tag != headFence)
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_ARGUMENT, result,
                           AGXW_G17R_WHERE(ownerSlot, vm->Context, 0), (tag << 32) | headFence);
        if (f != NULL && headSlot->FinalInSubmit)
            f->state = AGXW_VM_G17_FENCE_RETIRED;
        if (headSlot->SubmitQpc != 0)
        {
            LARGE_INTEGER freq = {0};
            LARGE_INTEGER nowQpc = KeQueryPerformanceCounter(&freq);
            if (nowQpc.QuadPart > headSlot->SubmitQpc && freq.QuadPart > 0)
            {
                LONG64 deltaUs = ((nowQpc.QuadPart - headSlot->SubmitQpc) * 1000000ll) / freq.QuadPart;
                LONG curMax = InterlockedCompareExchange(&St->SubmitRetireMaxUs, 0, 0);
                (VOID)InterlockedIncrement64(&St->SubmitRetireCount);
                (VOID)InterlockedExchangeAdd64(&St->SubmitRetireTotalUs, deltaUs);
                if (deltaUs > (LONG64)curMax)
                    (VOID)InterlockedExchange(&St->SubmitRetireMaxUs,
                                              deltaUs > (LONG64)MAXLONG ? MAXLONG : (LONG)deltaUs);
                if (headSlot->Compute && deltaUs > 500000ll)
                {
                    AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_TIB,
                                   (LONG)(deltaUs / 1000ll), headFence, headSlot->CdmBase);
                }
                if (headSlot->FragQpc != 0 && nowQpc.QuadPart > headSlot->FragQpc)
                {
                    LONG64 fragUs = ((nowQpc.QuadPart - headSlot->FragQpc) * 1000000ll) / freq.QuadPart;
                    LONG64 lastIrq = InterlockedCompareExchange64(&St->LastIrqQpc, 0, 0);
                    (VOID)InterlockedIncrement64(&St->FragCount);
                    (VOID)InterlockedExchangeAdd64(&St->FragTotalUs, fragUs);
                    if (lastIrq > headSlot->FragQpc && lastIrq <= nowQpc.QuadPart)
                    {
                        LONG64 dbIrqUs = ((lastIrq - headSlot->FragQpc) * 1000000ll) / freq.QuadPart;
                        (VOID)InterlockedIncrement64(&St->FragDbToIrqCount);
                        (VOID)InterlockedExchangeAdd64(&St->FragDbToIrqTotalUs, dbIrqUs);
                    }
                }
            }
        }
        AgxwG17rVmPopInflight(St, vm, Slot);
        if (vm->InflightCount == 0u && St->InflightSlot == Slot)
        {
            St->InflightSlot = 0u;
            St->LastPublishedSlot = 0u;
        }
        retiredAny = TRUE;
        if (vm->Retired++ == 0u)
            AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                           AGXW_G17R_WHERE(Slot, vm->Context, 0),
                           ((ULONGLONG)vm->Job->generation << 32) | headFence);
    }
    if (retiredAny)
    {
        const LONG64 retiredTime = (LONG64)KeQueryInterruptTime();
        (VOID)InterlockedExchange64(&St->LastWorkTime, retiredTime);
        (VOID)InterlockedExchange64(&St->LastIdlePoll, retiredTime);
        (VOID)KeSetEvent(&St->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
        AgxwG17rSyncFastPollLocked(St, TRUE);
    }
    if (vm->InflightCount > 0u)
    {
        if (St->SharedContext != 0u && St->PendingCount != 0u)
            return AgxwG17rRefillPipelineLocked(St, Slot);
        return 0;
    }
    if (St->SharedContext != 0u && St->PendingCount != 0u)
    {
        ULONG nextSlot = St->PendingQueue[St->PendingHead].Slot;
        BOOLEAN fastCrossVm = FALSE;
        if (nextSlot != 0u && nextSlot < AGXW_G17R_SLOTS && St->SharedObjectCount != 0u)
        {
            const AGXW_G17R_VM *nextVm = &St->Vm[nextSlot];
            fastCrossVm = nextVm->Assigned && nextVm->Published && !nextVm->Stale &&
                          !nextVm->JobBroken && nextVm->PoolsAliased &&
                          nextVm->ObjectsVerified &&
                          nextVm->VerifiedObjectCount == St->SharedObjectCount;
        }
        if (!DeferCrossVmDrain || fastCrossVm ||
            (nextSlot == Slot && St->SharedJobOwner == nextSlot &&
             St->ActiveSlot == nextSlot))
            return AgxwG17rDrainPendingLocked(St);
        /* Slow cross-VM pending submit (needs UAT rebind + full verification):
         * let AgxwG17RenderService notify job N's DMA_COMPLETED first so job N's
         * Node 0 busy interval is not inflated by slow UAT walks. */
        St->DeferredCrossVmDrain = TRUE;
        return 0;
    }
    while (vm->Pending != NULL && vm->PendingCount != 0u &&
           (!vm->Inflight ||
            (vm->InflightCount < (AgxwG17rIsV27Recoverable(St->Boot)
                                      ? AGXW_G17R_MAX_INFLIGHT
                                      : AGXW_G17_JOB_MAX_INFLIGHT) &&
             (!AgxwPrimaryWritesHasStandardPrimary(vm->Pending[vm->PendingHead].PrimaryWrites) ||
              AgxwPrimaryWritesIsPublished(vm->Pending[vm->PendingHead].PrimaryWrites)) &&
             vm->Pending[vm->PendingHead].PrepPrimaryWrites == NULL &&
             !AgxwG17rVmHasStandardPrimaryInflight(vm) &&
             (vm->Pending[vm->PendingHead].Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE
                  ? (agxw_g17_job_can_pipeline_compute_cmd(vm->Job,
                                                           vm->Pending[vm->PendingHead].Payload,
                                                           vm->Pending[vm->PendingHead].Bytes) != 0)
                  : (vm->Pending[vm->PendingHead].Header.cmd_type == NTASI_KMD_UAPI_CMD_RENDER &&
                     agxw_g17_job_can_pipeline(vm->Job, vm->Pending[vm->PendingHead].Payload,
                                               vm->Pending[vm->PendingHead].Bytes) != 0)))))
    {
        AGXW_G17R_PENDING_SUBMIT *p = &vm->Pending[vm->PendingHead];
        AGXW_PRIMARY_WRITE_SET *primaryWrites = p->PrimaryWrites;
        AGXW_PRIMARY_WRITE_SET *prepPrimary = p->PrepPrimaryWrites;
        const BOOLEAN wasPipelined = vm->InflightCount > 0u;
        const BOOLEAN pCompute = p->Header.cmd_type == NTASI_KMD_UAPI_CMD_COMPUTE;
        const BOOLEAN pFinal = p->FinalInSubmit;
        struct agxw_vm_g17_fence *f;
        BOOLEAN lost = FALSE;
        NTSTATUS status = STATUS_SUCCESS;

        p->PrimaryWrites = NULL;
        p->PrepPrimaryWrites = NULL;
        vm->PendingHead = (vm->PendingHead + 1u) % AGXW_G17R_PENDING;
        vm->PendingCount--;
        f = agxw_vm_g17_fence_find(&St->Fences, p->Fence, Slot);
        if (prepPrimary != NULL)
            status = AgxwPrimaryWritesValidateLocked(St->Adapter, prepPrimary, TRUE);
        if (NT_SUCCESS(status))
            status = AgxwG17rPublish(St, vm, Slot, Slot, &p->Header, p->Payload, p->Bytes,
                                     pCompute ? &p->ComputeResourcePlan : NULL,
                                     pCompute ? NULL : &p->RenderResourcePlan, p->Fence,
                                     p->ContextId, p->ContextGen, p->UscExecBase, primaryWrites,
                                     AgxwPrimaryWritesIsPublished(primaryWrites), pFinal,
                                     &lost);
        if (NT_SUCCESS(status))
        {
            if (prepPrimary != NULL)
                AgxwPrimaryWritesPublishedLocked(prepPrimary);
            if (f != NULL && pFinal)
                f->state = AGXW_VM_G17_FENCE_PUBLISHED;
            AgxwG17rNoteRanLocked(vm, p->Fence, pFinal);
            if (wasPipelined)
                (VOID)InterlockedIncrement(&St->PipelineHits);
            St->LastServiceDrainedPending = TRUE;
            continue;
        }
        /* Containment, as at the cross-VM drain. */
        if (!lost && AgxwG17rContainableLocked(St, vm->Job) &&
            AgxwG17rContainWritesLocked(St, vm, Slot, p->Fence,
                                        AgxwG17rFenceRanLocked(vm, p->Fence), &primaryWrites))
        {
            AgxwG17rContainLocked(St, vm, Slot, AGXW_G17_DDI_SERVICE,
                                  AGXW_G17R_CONTAIN_VM_PENDING, (LONG)status, p->Fence, TRUE);
            AgxwG17rAbandonFenceLocked(St, vm, Slot, p->Fence);
            continue;
        }
        /* An accepted packet the job could not run: report it as a fault (TDR)
         * rather than as work that ran. Terminal either way. */
        vm->JobBroken = TRUE;
        if (lost) AgxwPrimaryWritesQuarantineLocked(St->Adapter, &primaryWrites);
        else AgxwPrimaryWritesCancelLocked(St->Adapter, &primaryWrites);
        if (f != NULL)
            f->state = AGXW_VM_G17_FENCE_FAULTED;
        AgxwG17rLose(St, vm->Job, (LONG)status); /* boot 2: the GPU off first */
        AgxwG17rDropOutstanding(St);
        return lost ? AGXW_G17_JOB_ERR_FIRMWARE : AGXW_G17_JOB_ERR_STATE;
    }
    if (St->LastServiceDrainedPending)
        AgxwG17rSyncFastPollLocked(St, FALSE);
    return 0;
}

/* Item 50, DeviceLock held: service whichever slot is currently running on the
 * shared job (or any legacy stand-in in-flight slot), draining the global FIFO
 * pending queue if idle. */
static int AgxwG17rServiceActiveLocked(AGXW_G17R_STATE *St, BOOLEAN DeferCrossVmDrain)
{
    if (St->InflightSlot != 0u)
        return AgxwG17rServiceSlotLocked(St, St->InflightSlot, DeferCrossVmDrain);
    if (St->SharedContext != 0u && St->PendingCount != 0u)
        return AgxwG17rDrainPendingLocked(St);
    for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
    {
        if (St->Vm[v].Inflight && St->Vm[v].Job != NULL)
            return AgxwG17rServiceSlotLocked(St, v, DeferCrossVmDrain);
    }
    return 0;
}

/* A9, DeviceLock held, after a service pass that did not lose the adapter.
 * The head is the oldest G17 fence not yet reported, queued, running, or
 * retired and waiting for its notify. One SERVICE / OK record for the first
 * pass after a job's journaled JOB_SUBMIT (proof that the poll runs after
 * the submit; written at once), and one SERVICE / STALL per threshold:
 * urgent, with the job trace refreshed and persisted, so both reach the
 * registry before a TDR at TdrDelay (2 s). Both records carry the same
 * status and detail encoding (agxw_agx3_boot.h). */
/* G15H, DeviceLock held, after every service pass (from AgxwG17rStallLocked).
 * (1) Evidence: the oldest any head got, and a heartbeat (JournalDirty, so the
 * 1 Hz flush rewrites AgxwG15HangDiag) while a head is older than 1 s or a
 * DMA_PREEMPTED is owed. (2) The hand-off: a head older than HangHandoffMs
 * that is still queued or on the firmware, with the firmware not halted (a
 * halt is the service path's in-place recovery), is marked FAULTED without
 * context_fault, so AgxwG17rNotifyHeads reports DMA_PAGE_FAULTED with
 * DXGK_PAGE_FAULT_ADAPTER_RESET_REQUIRED and dxgkrnl starts its TDR at once:
 * DxgkDdiResetFromTimeout -> AgxwG17RenderTimeout, whose in-place recovery
 * (AgxwG17rTryRecoverTimeoutLocked) or fail-stop owns the GPU from there.
 * Without it a hang the firmware never halts stays invisible to dxgkrnl until
 * its own TdrDelay (60 s on these machines), or forever with TdrLevel 0.
 * Once per head; never during a reset or after a loss. Reads only. */
static VOID AgxwG17rHangWatchLocked(AGXW_G17R_STATE *St)
{
    struct agxw_g17_stall_probe *p = &St->Stall;
    struct agxw_vm_g17_fence *f;
    struct agxw_g17_job *job;
    ULONGLONG now, ageMs64;
    ULONG ageMs;
    uint32_t phase;

    if (!AgxwG17rIsV27Recoverable(St->Boot))
        return;
    if (*(volatile ULONG *)&St->Adapter->PreemptNotificationCount != 0u)
        (VOID)InterlockedExchange(&St->JournalDirty, 1);
    if (!p->armed || p->slot == 0u || p->slot >= AGXW_G17R_SLOTS)
        return;
    now = KeQueryInterruptTime();
    ageMs64 = now > p->since ? (now - p->since) / 10000u : 0u;
    ageMs = ageMs64 > (ULONGLONG)MAXULONG ? MAXULONG : (ULONG)ageMs64;
    if (ageMs > St->HdHeadAgeMaxMs)
    {
        St->HdHeadAgeMaxMs = ageMs;
        St->HdHeadAgeMaxFence = p->fence;
        St->HdHeadAgeMaxSlot = p->slot;
    }
    if (ageMs >= 1000u)
        (VOID)InterlockedExchange(&St->JournalDirty, 1);
    if (St->HangHandoffMs == 0u || ageMs < St->HangHandoffMs || !St->Boot->running ||
        St->Boot->faulted || InterlockedCompareExchange(&St->Lost, 0, 0) != 0 ||
        InterlockedCompareExchange(&St->TimeoutPending, 0, 0) != 0 ||
        (St->HangHandoffDone && St->HangHandoffFence == p->fence))
        return;
    phase = AgxwG17rV27Phase(St->Boot);
    if (phase != 0u)
        return;
    f = agxw_vm_g17_fence_find(&St->Fences, p->fence, p->slot);
    if (f == NULL ||
        (f->state != AGXW_VM_G17_FENCE_QUEUED && f->state != AGXW_VM_G17_FENCE_PUBLISHED))
        return;
    St->HangHandoffDone = TRUE;
    St->HangHandoffFence = p->fence;
    f->state = AGXW_VM_G17_FENCE_FAULTED;
    f->context_fault = 0u; /* ADAPTER_RESET_REQUIRED: dxgkrnl's TDR path */
    (VOID)InterlockedIncrement(&St->HdHangHandoffs);
    St->HdHangLastFence = p->fence;
    St->HdHangLastSlot = p->slot;
    St->HdHangLastAgeMs = ageMs;
    St->HdHangLastResult = p->last_result;
    St->HdHangLastFwPhase = phase;
    St->HdHangLastTime = (LONG64)now;
    AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_TIMEOUT, STATUS_IO_TIMEOUT,
                   AGXW_G17R_WHERE(p->slot, St->Vm[p->slot].Context, p->fence),
                   ((ULONGLONG)ageMs << 32) | p->fence);
    AgxwG17rSyncHeadNotifyLocked(St);
    (VOID)InterlockedExchange(&St->JournalDirty, 1);
    (VOID)InterlockedExchange(&St->JournalUrgent, 1);
    job = St->Vm[p->slot].Job != NULL ? St->Vm[p->slot].Job : St->SharedJob;
    if (job != NULL)
        AgxwG17rSchedulePersist(St, job, AGXW_G17_JOB_ERR_TIMEOUT);
    (VOID)AgxwCompletionWakeFromG17Irq(St->Adapter);
}

static VOID AgxwG17rStallLocked(AGXW_G17R_STATE *St)
{
    struct agxw_g17_stall_probe *p = &St->Stall;
    struct agxw_g17_stall_progress progress;
    struct agxw_g17_job *job;
    AGXW_G17R_VM *vm;
    uint32_t crossed, elapsedMs = 0;
    ULONG where;

    AgxwG17rHangWatchLocked(St);
    if (!p->armed || p->slot == 0u || p->slot >= AGXW_G17R_SLOTS)
        return;
    crossed = agxw_g17_stall_pass(p, KeQueryInterruptTime(), &elapsedMs);
    vm = &St->Vm[p->slot];
    job = vm->Job != NULL ? vm->Job : St->SharedJob;
    where = AGXW_G17R_WHERE(p->slot, vm->Context, p->fence);
    if (!vm->FirstPassJournaled && vm->Submits != 0u && vm->JournaledFence == p->fence)
    {
        vm->FirstPassJournaled = TRUE;
        agxw_g17_job_stall_progress(job, 0, &progress);
        AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_OK,
                       agxw_g17_ddi_stall_status(p, elapsedMs), where,
                       agxw_g17_ddi_stall_detail(&progress));
    }
    if (crossed == 0u)
        return;
    agxw_g17_job_stall_progress(job, 1, &progress);
    AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_STALL,
                   agxw_g17_ddi_stall_status(p, elapsedMs), where,
                   agxw_g17_ddi_stall_detail(&progress));
    /* AgxwJobTrace (FINAL snapshot = the state at the stall), the boot
     * trace and AgxwJobResult = the last service result. */
    if (job != NULL)
        AgxwG17rSchedulePersist(St, job, p->last_result);
}

/* DeviceLock held. A TDR with G17 work outstanding (AgxwG17RenderTimeout set
 * TimeoutPending). Without a recovery: stop both firmware CPUs, keep
 * everything, report nothing further. Every path that services a slot calls
 * this first (FAILURE-MODES-g17-compute.md N6 F110: the poll, and
 * DestroyDevice's wait), so nothing retires or is published between the
 * reset and the loss. TRUE when it consumed a pending TDR. */
static BOOLEAN AgxwG17rTakeTimeoutLocked(AGXW_G17R_STATE *St)
{
    struct agxw_g17_job *jobSnap;
    ULONG whereSnap;
    ULONGLONG detailSnap;

    if (InterlockedCompareExchange(&St->TimeoutPending, 0, 0) == 0)
        return FALSE;
    (VOID)InterlockedExchange(&St->TimeoutPending, 0);
    jobSnap = St->SharedJob;
    if (jobSnap == NULL && St->InflightSlot > 0u && St->InflightSlot < AGXW_G17R_SLOTS)
        jobSnap = St->Vm[St->InflightSlot].Job;
    whereSnap = (St->InflightSlot & 0xffu) | ((St->PendingCount & 0xffu) << 8) |
                ((St->Stall.armed ? 1u : 0u) << 16) | ((St->ActiveSlot & 0xffu) << 24);
    detailSnap = (ULONGLONG)(ULONG)InterlockedCompareExchange(&St->Outstanding, 0, 0) |
                 ((ULONGLONG)St->Stall.fence << 32);
    AgxwG17rRecord(St, AGXW_G17_DDI_RESET, AGXW_G17_REASON_TIMEOUT, STATUS_IO_TIMEOUT,
                   whereSnap, detailSnap);
    if (AgxwG17rCanRecover(St->Boot) && St->Boot->running && !St->Boot->faulted)
    {
        ULONG fSlot = St->InflightSlot != 0u ? St->InflightSlot : St->ActiveSlot;
        AGXW_G17R_VM *fVm =
            (fSlot != 0u && fSlot < AGXW_G17R_SLOTS) ? &St->Vm[fSlot] : NULL;
        if (fVm != NULL && fVm->Job != NULL &&
            AgxwG17rRecoverG15FaultLocked(St, fSlot, fVm, fVm->InflightFence,
                                          AGXW_G17_JOB_ERR_TIMEOUT, FALSE))
            return TRUE;
    }
    if (St->Boot->running && !St->Boot->faulted)
        agxw_g17_boot_fault(St->Boot, AGXW_G17_JOB_ERR_TIMEOUT, 0x544452u /* 'TDR' */);
    AgxwG17rDropOutstanding(St);
    AgxwG17rLose(St, jobSnap, AGXW_G17_JOB_ERR_TIMEOUT);
    return TRUE;
}

/* DeviceLock held, nothing in flight. The job knows where each queue goes on. */
static int AgxwG17rRecoverIdleLocked(AGXW_G17R_STATE *St)
{
    int result;

    if (agxw_g17_boot_recoverable(St->Boot) && St->SharedJob != NULL && St->SharedJob->published)
        result = AgxwG17rV27JobRecover(St->SharedJob);
    else
        result = AgxwG17rV27BootRecover(St->Boot);
    AgxwG17rDescribeRecoveryLocked(St);
    return result;
}

/* DeviceLock held, nothing in flight: take what the firmware said. FALSE: it
 * recovered, or the session is lost; nothing more to do in this pass. */
static BOOLEAN AgxwG17rIdlePollLocked(AGXW_G17R_STATE *St, ULONGLONG Now)
{
    const int result = agxw_g17_boot_poll(St->Boot);

    (VOID)InterlockedExchange64(&St->LastIdlePoll, (LONG64)Now);
    St->IdlePolls++;
    if (result == 0)
        return TRUE;
    if (AgxwG17rCanRecover(St->Boot) && AgxwG17rRecoverIdleLocked(St) == 0)
    {
        (VOID)InterlockedIncrement(&St->G15Recoveries);
        (VOID)InterlockedExchange(&St->JournalDirty, 1);
        AgxwG17rSchedulePersist(St, St->SharedJob, result);
        return FALSE;
    }
    /* A recovery report or a crash with nothing in flight. */
    if (!St->Boot->faulted) /* a failed recovery stopped it already */
        agxw_g17_boot_fault(St->Boot, result, 0x49444c45u /* 'IDLE' */);
    AgxwG17rRecord(St, AGXW_G17_DDI_SERVICE, AGXW_G17_REASON_JOB_FAULTED, result, 0,
                   ((ULONGLONG)0x49444c45u << 32) | St->IdlePolls);
    AgxwG17rDropOutstanding(St);
    AgxwG17rLose(St, NULL, result);
    return FALSE;
}

/* DeviceLock held. A poll outside the service path (display and power changes).
 * A halted GPU is reset here when nothing runs; otherwise the service path,
 * which sees the halt again, ends the work it belongs to. */
static VOID AgxwG17rPollLocked(AGXW_G17R_STATE *St)
{
    (VOID)agxw_g17_boot_poll(St->Boot);
    if (!agxw_g17_boot_recovery_pending(St->Boot) || St->InflightSlot != 0u)
        return;
    for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
    {
        if (St->Vm[v].Inflight)
            return;
    }
    (VOID)AgxwG17rIdlePollLocked(St, KeQueryInterruptTime());
}

/* DeviceLock held. */
static VOID AgxwG17rServiceLocked(AGXW_G17R_STATE *St, BOOLEAN DeferCrossVmDrain)
{
    BOOLEAN busy = (St->InflightSlot != 0u || (St->SharedContext != 0u && St->PendingCount != 0u));

    if (AgxwG17rTakeTimeoutLocked(St))
        return;
    if (InterlockedCompareExchange(&St->Lost, 0, 0) != 0)
        return;
    /* Held for a SoC sleep: nothing to service but a message (W1, W6). */
    if (AgxwG17rSocHeld(St) && (!AgxwG17IrqRingHasPending(St->Adapter) ||
                                !NT_SUCCESS(AgxwG17rSocReleaseLocked(St))))
        return;
    if (St->Boot != NULL && St->Boot->current_effort != 0u)
    {
        ULONG cap = (ULONG)InterlockedCompareExchange(&St->ThermalEffortCap, 0, 0);
        if (cap < St->Boot->current_effort)
            (VOID)agxw_g17_boot_set_effort(St->Boot, cap);
    }
    if (St->Boot != NULL)
    {
        ULONG pCap = (ULONG)InterlockedCompareExchange(&St->ThermalPstateCap, 0, 0);
        ULONG pwrCap = (ULONG)InterlockedCompareExchange(&St->ThermalPowerCapMw, 0, 0);
        (VOID)agxw_g17_boot_set_pstate_cap(St->Boot, pCap, pwrCap);
        AgxwG17SessionFollowPowerCap(St->Adapter);
        if (pCap != 0u || pwrCap != 0u ||
            InterlockedCompareExchange(&St->ThermalLevel, 0, 0) >= 1)
        {
            struct agxw_g17_perf_snapshot pSnap;
            if (agxw_g17_boot_read_perf(St->Boot, &pSnap) == AGXW_G17_BOOT_OK)
                (VOID)InterlockedExchange(&St->LastActualPstate, (LONG)pSnap.actual_pstate);
        }
        else
        {
            (VOID)InterlockedExchange(&St->LastActualPstate, 0);
        }
    }
    for (ULONG v = 1; v < AGXW_G17R_SLOTS && !busy; v++)
        busy = St->Vm[v].Inflight && St->Vm[v].Job != NULL;
    if (!busy)
    {
        ULONGLONG now = KeQueryInterruptTime();
        ULONGLONG lastWork = (ULONGLONG)InterlockedCompareExchange64(&St->LastWorkTime, 0, 0);
        ULONGLONG lastIdle = (ULONGLONG)InterlockedCompareExchange64(&St->LastIdlePoll, 0, 0);

        if (InterlockedCompareExchange(&St->PowerSuspended, 0, 0) != 0)
            return;

        /* Drop host effort floor back to 0 after IdleEffortHoldMs (default 120 ms
         * for graphics, 1000 ms for compute inter-dispatch gaps, capped to 32 ms
         * when Warm/Hot/Critical) so GFX1 returns to P1/power-off when idle. */
        if (St->Boot != NULL && St->Boot->current_effort != 0u)
        {
            ULONGLONG lastBoost =
                (ULONGLONG)InterlockedCompareExchange64(&St->LastBoostWorkTime, 0, 0);
            ULONGLONG lastCompute =
                (ULONGLONG)InterlockedCompareExchange64(&St->LastComputeTime, 0, 0);
            ULONGLONG refBoost = (lastBoost != 0ULL) ? lastBoost : lastWork;
            ULONG holdMs = St->IdleEffortHoldMs;
            if (lastCompute != 0ULL && lastCompute >= refBoost && holdMs < 1000u)
                holdMs = 1000u;
            if (InterlockedCompareExchange(&St->ThermalLevel, 0, 0) >= 2 && holdMs > 32u)
                holdMs = 32u;
            if (InterlockedCompareExchange(&St->DisplayOff, 0, 0) != 0 ||
                (now >= refBoost && now - refBoost >= (ULONGLONG)holdMs * 10000ULL))
            {
                (VOID)agxw_g17_boot_set_effort(St->Boot, 0u);
                AgxwG17rNotifyPmpBusy(St, FALSE);
            }
        }

        if (St->Boot->running && !St->Boot->faulted &&
            (AgxwG17IrqRingHasPending(St->Adapter) ||
             agxw_g17_boot_reports_need_wake(St->Boot) ||
             (St->IdleServiceMs != 0u &&
              InterlockedCompareExchange(&St->DisplayOff, 0, 0) == 0 &&
              now >= lastIdle &&
              now - lastIdle >= (ULONGLONG)St->IdleServiceMs * 10000u)))
        {
            if (!AgxwG17rIdlePollLocked(St, now))
                return;
        }
    }
    else if (St->SharedContext != 0u)
    {
        if (AgxwG17rServiceActiveLocked(St, DeferCrossVmDrain) < 0)
            return;
    }
    else
    {
        /* Legacy stand-in multi-slot poll. */
        for (ULONG v = 1; v < AGXW_G17R_SLOTS; v++)
        {
            if (AgxwG17rServiceSlotLocked(St, v, FALSE) < 0)
                return;
        }
    }
    /* Also with nothing running: a retired head still waiting for its
     * notify is the stall dxgkrnl sees. */
    AgxwG17rStallLocked(St);
}

/* DeviceLock held. Pops any DROP/STALE heads and returns TRUE with *HeadOut
 * populated when the ring head is ready for AGXW_VM_G17_REPORT_SEND. */
static BOOLEAN AgxwG17rNextReportableLocked(AGXW_G17R_STATE *St,
                                            struct agxw_vm_g17_fence *HeadOut,
                                            BOOLEAN *PoppedOut)
{
    PAGXW_ADAPTER adapter = St->Adapter;

    for (;;)
    {
        UINT completed = (UINT)InterlockedCompareExchange(&adapter->LastCompletedFence, 0, 0);
        uint32_t report = agxw_vm_g17_fence_report(&St->Fences, completed, HeadOut);
        if (report == AGXW_VM_G17_REPORT_DROP || report == AGXW_VM_G17_REPORT_STALE)
        {
            (VOID)agxw_vm_g17_fence_pop(&St->Fences, HeadOut->fence);
            AgxwG17rSyncOutstanding(St);
            (VOID)KeSetEvent(&St->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
            if (PoppedOut != NULL)
                *PoppedOut = TRUE;
            if (report == AGXW_VM_G17_REPORT_STALE)
                AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_FENCE_REFUSED,
                               AGXW_G17_FENCE_STALE, HeadOut->slot,
                               ((ULONGLONG)completed << 32) | HeadOut->fence);
            continue;
        }
        if (report == AGXW_VM_G17_REPORT_SEND)
        {
            /* WDDM DMA_COMPLETED fences are cumulative: coalesce any contiguous
             * run of RETIRED (succeeded) heads so one DxgkCbSynchronizeExecution
             * + one DxgkCbQueueDpc completes the whole retired pipelined burst.
             * Faulted heads are never coalesced so their exact fence is reported. */
            if (HeadOut->state == AGXW_VM_G17_FENCE_RETIRED)
            {
                for (uint32_t k = 1u; k < St->Fences.count; k++)
                {
                    const struct agxw_vm_g17_fence *e =
                        &St->Fences.entries[(St->Fences.head + k) % AGXW_VM_G17_FENCES];
                    if (e->state != AGXW_VM_G17_FENCE_RETIRED ||
                        !agxw_vm_g17_fence_newer(e->fence, HeadOut->fence) ||
                        !agxw_vm_g17_fence_newer(e->fence, completed))
                        break;
                    *HeadOut = *e;
                }
            }
            return TRUE;
        }
        return FALSE;
    }
}

/* No lock held. Reports fences strictly in submission order, and only the
 * ring's head (the oldest outstanding G17 fence) when it is newer than every
 * fence dxgkrnl was already told completed (A8). Anything else is journaled
 * and popped without calling DxgkCbNotifyInterrupt. Returns TRUE when an
 * entry left the ring. Accepts an initial reportable head peeked under the
 * caller's DeviceLock to collapse 4 exclusive lock acquisitions down to 2. */
static BOOLEAN AgxwG17rNotifyHeads(AGXW_G17R_STATE *St, BOOLEAN HasInitialHead,
                                   const struct agxw_vm_g17_fence *InitialHead,
                                   BOOLEAN InitialPopped)
{
    PAGXW_ADAPTER adapter = St->Adapter;
    BOOLEAN popped = InitialPopped;
    BOOLEAN haveHead = HasInitialHead;
    struct agxw_vm_g17_fence head;

    if (haveHead && InitialHead != NULL)
        head = *InitialHead;
    else
        haveHead = FALSE;

    while (haveHead)
    {
        struct agxw_completion_notification n;
        struct agxw_vm_g17_fence nextHead;
        BOOLEAN nextHasHead = FALSE;
        BOOLEAN dpc = FALSE, dpcCalled = FALSE, subsumed = FALSE;
        NTSTATUS status;

        RtlZeroMemory(&n, sizeof(n));
        n.token = 1u; /* no G14 completion-store owner: the fence is the identity */
        n.submission_fence_id = head.fence;
        n.succeeded = head.state == AGXW_VM_G17_FENCE_RETIRED;
        n.fault = n.succeeded ? NTASI_AGX_QUEUE_FAULT_NONE : NTASI_AGX_QUEUE_FAULT_FIRMWARE;
        if (!n.succeeded && head.context_fault != 0u)
        {
            /* G15C in-place recovery: no reset, only the owner device is removed. */
            n.context_fault = true;
            n.fault_va = St->G15ContextFaultVa;
        }
        /* The same check again where it is atomic with LastCompletedFence:
         * a legacy terminal may have landed since the snapshot above.
         * Wave 4: when ExTryToAcquireFastMutex loses a transient collision with
         * CRTC_VSYNC (which holds the mutex for only a few us during DIRQL
         * DxgkCbSynchronizeExecution), retry briefly at PASSIVE_LEVEL (up to
         * 24 * 15 us = 360 us, matching AgxwDisplayVsyncWorker's 320 us window)
         * instead of dropping a retired fence onto the 50 ms watchdog. */
        {
            ULONG syncTry;
            for (syncTry = 0u; ; syncTry++)
            {
                subsumed = FALSE;
                status = AgxwCompletionNotifySchedulerEx(adapter, &n, &subsumed);
                if (status != STATUS_DEVICE_BUSY || syncTry >= 24u ||
                    adapter->Stopping || adapter->PnpRetainedStop || !adapter->Started)
                    break;
                KeStallExecutionProcessor(15u);
            }
        }
        if (NT_SUCCESS(status) && !subsumed)
        {
            dpcCalled = TRUE;
            dpc = AgxwCompletionQueueDpc(adapter);
        }
        if (!subsumed)
            AgxwG17rNoteNotify(St, status, dpcCalled, dpc, !n.succeeded);
        if (NT_SUCCESS(status) && !subsumed && n.context_fault)
        {
            (VOID)InterlockedIncrement(&St->G15ContextFaults);
            (VOID)InterlockedExchange(&St->JournalDirty, 1);
        }
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        if (St->Fences.count != 0u)
        {
            if (NT_SUCCESS(status))
            {
                BOOLEAN poppedBatch = FALSE;
                while (St->Fences.count != 0u)
                {
                    const struct agxw_vm_g17_fence *cur = &St->Fences.entries[St->Fences.head];
                    const UINT curFence = cur->fence;
                    if (n.succeeded)
                    {
                        if (cur->state != AGXW_VM_G17_FENCE_RETIRED)
                            break;
                        if (curFence != head.fence &&
                            !agxw_vm_g17_fence_newer(head.fence, curFence))
                            break;
                        (VOID)agxw_vm_g17_fence_pop(&St->Fences, curFence);
                        poppedBatch = TRUE;
                        if (curFence == head.fence)
                            break;
                    }
                    else
                    {
                        if (curFence != head.fence)
                            break;
                        (VOID)agxw_vm_g17_fence_pop(&St->Fences, curFence);
                        poppedBatch = TRUE;
                        break;
                    }
                }
                if (poppedBatch)
                {
                    AgxwG17rSyncOutstanding(St);
                    AgxwG17rSyncHeadNotifyLocked(St);
                    (VOID)KeSetEvent(&St->WorkRetiredEvent, IO_NO_INCREMENT, FALSE);
                    popped = TRUE;
                    if (St->Fences.count == 0u)
                        (VOID)InterlockedExchange(&St->JournalDirty, 1); /* quiescent: background flush */
                }
            }
            else if (St->Fences.entries[St->Fences.head].fence == head.fence ||
                     (n.succeeded &&
                      St->Fences.entries[St->Fences.head].state == AGXW_VM_G17_FENCE_RETIRED &&
                      agxw_vm_g17_fence_newer(head.fence,
                                              St->Fences.entries[St->Fences.head].fence)))
            {
                St->Fences.entries[St->Fences.head].notify_failed = 1;
                AgxwG17rSyncHeadNotifyLocked(St);
            }
        }
        if (NT_SUCCESS(status))
            nextHasHead = AgxwG17rNextReportableLocked(St, &nextHead, &popped);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (!NT_SUCCESS(status))
        {
            /* C4: retried at the next poll, never dropped. Journal once per fence.
             * Wave 4: arm the 250 us fast timer (ForceFast=TRUE) so an already-
             * retired fence never falls back to the 50 ms watchdog. */
            if (!head.notify_failed)
                AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_NOTIFY_FAILED, status,
                               head.slot, head.fence);
            (VOID)AgxwCompletionArmFastPoll(adapter);
            return popped;
        }
        if (subsumed)
        {
            AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY, AGXW_G17_REASON_FENCE_REFUSED,
                           AGXW_G17_FENCE_SUBSUMED, head.slot,
                           ((ULONGLONG)(UINT)InterlockedCompareExchange(
                                &adapter->LastCompletedFence, 0, 0) << 32) |
                               head.fence);
        }
        else if (!n.succeeded ||
                 InterlockedCompareExchange(&St->FirstNotifyJournaled, 1, 0) == 0)
        {
            AgxwG17rRecord(St, AGXW_G17_DDI_NOTIFY,
                           n.succeeded ? AGXW_G17_REASON_OK : AGXW_G17_REASON_JOB_FAULTED,
                           status, head.slot, ((ULONGLONG)dpc << 32) | head.fence);
        }
        haveHead = nextHasHead;
        if (haveHead)
            head = nextHead;
    }
    return popped;
}

static BOOLEAN AgxwG17rNotify(AGXW_G17R_STATE *St, BOOLEAN HasInitialHead,
                              const struct agxw_vm_g17_fence *InitialHead,
                              BOOLEAN InitialPopped)
{
    /* CPU-completed fences held behind the fences just reported (A8) may go. */
    if (!AgxwG17rNotifyHeads(St, HasInitialHead, InitialHead, InitialPopped))
        return FALSE;
    (VOID)AgxwCompletionRetryLegacyNotification(St->Adapter);
    return TRUE;
}

_Use_decl_annotations_
VOID AgxwG17RenderService(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    LARGE_INTEGER freq = {0}, start = {0};
    LONGLONG budget_ticks;
    UINT pass;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    start = KeQueryPerformanceCounter(&freq);
    {
        LONG64 irqQpc = InterlockedExchange64(&Adapter->G17LastIrqQpc, 0);
        if (irqQpc > 0)
            (VOID)InterlockedExchange64(&st->LastIrqQpc, irqQpc);
        if (irqQpc > 0 && start.QuadPart > irqQpc && freq.QuadPart > 0)
        {
            LONG64 irqUs = ((start.QuadPart - irqQpc) * 1000000ll) / freq.QuadPart;
            (VOID)InterlockedIncrement64(&st->IrqToSvcCount);
            (VOID)InterlockedExchangeAdd64(&st->IrqToSvcTotalUs, irqUs);
        }
    }
    budget_ticks = freq.QuadPart / 1000ll; /* 1 ms bounded burst-drain budget */
    {
        BOOLEAN retiredAny = FALSE;
        for (pass = 0u; pass < 8u; ++pass)
        {
            struct agxw_vm_g17_fence firstHead;
            BOOLEAN hasHead = FALSE;
            BOOLEAN droppedAny = FALSE;
            BOOLEAN drainedNewJob = FALSE;
            BOOLEAN deferredCrossVm = FALSE;
            BOOLEAN more_inflight;
            BOOLEAN notified = FALSE;

            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&Adapter->DeviceLock);
            st->LastServiceDrainedPending = FALSE;
            st->DeferredCrossVmDrain = FALSE;
            AgxwG17rServiceLocked(st, (BOOLEAN)(pass + 1u < 8u));
            drainedNewJob = st->LastServiceDrainedPending;
            deferredCrossVm = st->DeferredCrossVmDrain;
            hasHead = AgxwG17rNextReportableLocked(st, &firstHead, &droppedAny);
            more_inflight = st->InflightSlot != 0u ||
                            (st->SharedContext != 0u && st->PendingCount != 0u);
            ExReleasePushLockExclusive(&Adapter->DeviceLock);
            KeLeaveCriticalRegion();
            if (hasHead || droppedAny)
                notified = AgxwG17rNotify(st, hasHead, &firstHead, droppedAny);
            if (notified)
                retiredAny = TRUE;
            if (deferredCrossVm)
                continue;
            if (!notified || !more_inflight || budget_ticks <= 0)
                break;
            /* Skip the wasted pass=1 re-poll right after AgxwG17rDrainPendingLocked
             * doorbelled a fresh job unless an IRQ message already arrived. */
            if (drainedNewJob && !AgxwG17IrqRingHasPending(Adapter))
                break;
            {
                const LONGLONG elapsed =
                    KeQueryPerformanceCounter(NULL).QuadPart - start.QuadPart;
                if (elapsed <= 0 || elapsed >= budget_ticks)
                    break;
            }
        }
        if (retiredAny)
            (VOID)InterlockedExchange64(&st->LastRetireTime, (LONG64)KeQueryInterruptTime());
        /* Queue low-priority 1 Hz M5 SMC Tg04/TVD0 poll onto DelayedWorkQueue
         * so this priority-16 completion thread never blocks on SMC IOCTLs,
         * and smoothly pace sustained fanless GPU duty cycle at Hot/Critical
         * using a high-resolution EX_TIMER (proportional 2.5..14 ms curve,
         * avoiding Windows's 15.625 ms KeDelayExecutionThread tick spikes while
         * keeping fanless die temperature safely below Windows's 105 C _CRT). */
        AgxwG17rQueueSmcThermal(st);
        if (retiredAny && InterlockedCompareExchange(&st->SmcPollStopping, 0, 0) == 0)
        {
            LONG thermLvl = InterlockedCompareExchange(&st->ThermalLevel, 0, 0);
            LONG dieDc = InterlockedCompareExchange(&st->DieTempDeciC, 0, 0);
            LONG actPs = InterlockedCompareExchange(&st->LastActualPstate, 0, 0);
            LONG thermPcap = InterlockedCompareExchange(&st->ThermalPstateCap, 0, 0);
            const struct agxw_boot_backend_ops *coolBe = agxw_boot_ops(st->Boot);
            uint32_t activeFans = agxw_boot_has_active_fans(
                (int32_t)InterlockedCompareExchange(&st->SmcMaxFanRpm, 0, 0),
                (int32_t)InterlockedCompareExchange(&st->SmcFanRpm, 0, 0));
            LONGLONG cool100ns = (LONGLONG)agxw_boot_thermal_cool_delay_100ns(
                (int32_t)thermLvl, (int32_t)dieDc, (int32_t)actPs,
                (thermPcap > 0) ? (uint32_t)thermPcap : 0u,
                (coolBe != NULL && coolBe->is_m5_regionc_dvfs != 0u) ? 1u : 0u,
                activeFans);

            if (cool100ns < 0)
            {
                KIRQL oldIrql;
                PEX_TIMER coolTimer;
                BOOLEAN armed;

                /* Reset and arm together so stop cannot delete the timer or
                 * signal the teardown wakeup between lookup and ExSetTimer. */
                KeAcquireSpinLock(&st->ThermalCoolLock, &oldIrql);
                coolTimer = st->ThermalCoolTimer;
                armed = (coolTimer != NULL &&
                         InterlockedCompareExchange(&st->PowerSuspended, 0, 0) == 0 &&
                         InterlockedCompareExchange(&st->DisplayOff, 0, 0) == 0);
                if (armed)
                {
                    (VOID)KeResetEvent(&st->ThermalCoolEvent);
                    (VOID)ExSetTimer(coolTimer, cool100ns, 0, NULL);
                }
                KeReleaseSpinLock(&st->ThermalCoolLock, oldIrql);
                if (armed)
                {
                    LARGE_INTEGER waitCap;
                    waitCap.QuadPart = cool100ns - 50000ll; /* +5 ms teardown safety cap */
                    (VOID)KeWaitForSingleObject(
                        &st->ThermalCoolEvent, Executive, KernelMode, FALSE, &waitCap);
                }
            }
        }
    }
    /* Clear any G17LastIrqQpc stamped by an IRQ that arrived mid-service and
     * whose ring entry was already popped by pump_mailbox above; otherwise
     * that old QPC would sit stale until the next frame and inflate
     * AgxwIrqToSvcAvgUs by an entire frame period (~8.3 ms). */
    {
        LONG64 postIrqQpc = InterlockedCompareExchange64(&Adapter->G17LastIrqQpc, 0, 0);
        KeMemoryBarrier();
        if (postIrqQpc != 0 && !AgxwG17IrqRingHasPending(Adapter))
            (VOID)InterlockedCompareExchange64(&Adapter->G17LastIrqQpc, 0, postIrqQpc);
    }
    /* Pillar 1 / Wave 3: if drain_reports hit REPORT_LIMIT (128) on GFX (or
     * GFX1 channel 0 / heavily backed-up channel 1) or new IRQ messages landed
     * during notify, re-queue the completion worker immediately; if an inflight
     * job entered a no-IRQ phase, shorten the timer to 250 us. When fences
     * drain to zero, let the armed 250 ms watchdog stay quiet without churning
     * ExCancelTimer/ExSetTimer per frame. */
    if (!AgxwG17RenderIsPowerSuspended(Adapter) &&
        InterlockedCompareExchange(&st->Lost, 0, 0) == 0)
    {
        if (AgxwG17IrqRingHasPending(Adapter) || agxw_g17_boot_reports_need_wake(st->Boot))
            (VOID)AgxwCompletionWakeFromG17Irq(Adapter);
        if (!(AgxwG17RenderIsDisplayOff(Adapter) &&
              !AgxwG17RenderFencesOutstanding(Adapter)))
        {
            if (AgxwG17RenderNeedsTimerFastPoll(Adapter))
                (VOID)AgxwCompletionArmFastPoll(Adapter);
            else if (AgxwG17RenderNeedsFastPoll(Adapter))
                (VOID)AgxwCompletionArmPoll(Adapter);
            else if (AgxwG17RenderFencesOutstanding(Adapter) &&
                     InterlockedCompareExchange(
                         &Adapter->HardwareCompletionPollTimerArmed, 0, 0) == 0)
                (VOID)AgxwCompletionArmPoll(Adapter);
        }
    }
    /* Urgent fault/refusal/job-trace persists run immediately; routine dirty
     * telemetry is offloaded to DelayedWorkQueue at the 1 s rate limit. */
    AgxwG17RenderFlushJournalDeferred(Adapter);
}

/* ---- TDR ------------------------------------------------------------------------------ */

_Use_decl_annotations_
/*
 * PASSIVE_LEVEL, DeviceLock held. G15C same-boot TDR recovery inside
 * DxgkDdiResetFromTimeout: if the GPU already recovered in-place (or finishes
 * cleanly / hits its 4s firmware watchdog Phase 1 within 6.5s), recover in-place,
 * drop all pre-TDR WDDM fences/pending work, keep St->Lost == 0 and Boot->running == 1,
 * and return TRUE. Returns FALSE only if the firmware failed to recover, letting
 * the caller fall back to hard fail-stop (AgxwG17rTakeTimeoutLocked).
 */
static BOOLEAN AgxwG17rTryRecoverTimeoutLocked(AGXW_G17R_STATE *St)
{
    ULONGLONG since;

    if (St == NULL || St->Boot == NULL || !St->Boot->running ||
        St->Boot->faulted || InterlockedCompareExchange(&St->Lost, 0, 0) != 0)
        return FALSE;

    /* Case 1: GPU is already idle (recovered earlier in ServiceSlotLocked or benign TDR).
     * Profiles without firmware halt-recovery (e.g. T6050 M5_GRAPH) still recover
     * cleanly from benign idle TDRs once agxw_g17_boot_poll proves firmware alive. */
    if (St->InflightSlot == 0u)
    {
        if (!AgxwG17rCanRecover(St->Boot))
        {
            if (agxw_g17_boot_poll(St->Boot) != AGXW_G17_BOOT_OK || St->Boot->faulted)
                return FALSE;
        }
        else if (AgxwG17rV27Halted(St->Boot))
        {
            int rst = (St->SharedJob != NULL && St->SharedJob->published)
                          ? AgxwG17rV27JobRecover(St->SharedJob)
                          : AgxwG17rV27BootRecover(St->Boot);
            AgxwG17rDescribeRecoveryLocked(St);
            if (rst != 0)
                return FALSE;
            (VOID)InterlockedIncrement(&St->G15Recoveries);
        }
        (VOID)InterlockedExchange(&St->TimeoutPending, 0);
        AgxwG17rDropAfterRecoveryLocked(St, TRUE, 0u);
        if (St->ActiveSlot != 0u && !AgxwG17rKeepsRoot(St))
        {
            ULONG oldActive = St->ActiveSlot;
            if (AgxwG17rRetractActiveLocked(St, AGXW_G17_DDI_RESET, 0u) == 0 &&
                oldActive < AGXW_G17R_SLOTS)
                St->Vm[oldActive].Redirected = TRUE;
        }
        if (St->SharedJobOwner != 0u)
            AgxwG17rParkSharedJobLocked(St, St->SharedJobOwner);
        AgxwG17rRecord(St, AGXW_G17_DDI_RESET, AGXW_G17_REASON_OK, STATUS_SUCCESS, 0u,
                       (ULONGLONG)(ULONG)InterlockedCompareExchange(&St->G15Recoveries, 0, 0));
        (VOID)InterlockedExchange(&St->JournalDirty, 1);
        AgxwG17rSchedulePersist(St, St->SharedJob, STATUS_SUCCESS);
        return TRUE;
    }

    /* Case 2: A G15C job is still in flight when TdrDelay expired. Wait up to 6.5s
     * for either (a) clean completion or (b) firmware watchdog Phase 1 recovery. */
    ULONG slot = St->InflightSlot;
    if (slot == 0u || slot >= AGXW_G17R_SLOTS || St->Vm[slot].Job == NULL)
        return FALSE;
    AGXW_G17R_VM *vm = &St->Vm[slot];
    since = KeQueryInterruptTime();
    for (ULONG ms = 0u; ms < 6500u; ms++)
    {
        uint64_t tag = 0u;
        ULONGLONG elapsed = KeQueryInterruptTime() - since;
        /* Firmware that halts a GPU without progress does so long before
         * TdrDelay: what is not halted by now gets only the time to finish.
         * Bound by real interrupt time too (KeDelayExecutionThread(1ms) rounds
         * up to the system timer tick, ~15.6 ms). */
        if (elapsed >= 6500ull * 10000ull)
            break;
        if (!AgxwG17rIsV27Recoverable(St->Boot) &&
            elapsed >= AGXW_G17R_TDR_FINISH_100NS)
            break;
        int r = AgxwG17rV27JobService(vm->Job, &tag);
        if (r == AGXW_G17_JOB_SERVICE_RETIRED)
        {
            if (vm->InflightCount > 0u)
            {
                AGXW_G17R_INFLIGHT_SLOT *headSlot = &vm->InflightSlots[vm->InflightHead];
                if (headSlot->PrimaryWrites != NULL)
                    (VOID)AgxwPrimaryWritesCompleteLocked(St->Adapter, &headSlot->PrimaryWrites);
                AgxwG17rVmPopInflight(St, vm, slot);
            }
            if (vm->InflightCount == 0u)
            {
                (VOID)InterlockedIncrement(&St->G15Recoveries);
                (VOID)InterlockedExchange(&St->TimeoutPending, 0);
                AgxwG17rDropAfterRecoveryLocked(St, TRUE, 0u);
                if (St->ActiveSlot != 0u && !AgxwG17rKeepsRoot(St))
                    (VOID)AgxwG17rRetractActiveLocked(St, AGXW_G17_DDI_RESET,
                                                      AGXW_G17R_WHERE(slot, vm->Context, 0));
                if (St->SharedJobOwner != 0u)
                    AgxwG17rParkSharedJobLocked(St, St->SharedJobOwner);
                AgxwG17rRecord(St, AGXW_G17_DDI_RESET, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                               AGXW_G17R_WHERE(slot, vm->Context, 0), ms);
                (VOID)InterlockedExchange(&St->JournalDirty, 1);
                AgxwG17rSchedulePersist(St, St->SharedJob, STATUS_SUCCESS);
                return TRUE;
            }
            continue;
        }
        if (r == AGXW_G17_JOB_SERVICE_IDLE)
        {
            (VOID)InterlockedExchange(&St->TimeoutPending, 0);
            AgxwG17rDropAfterRecoveryLocked(St, TRUE, 0u);
            if (St->ActiveSlot != 0u && !AgxwG17rKeepsRoot(St))
                (VOID)AgxwG17rRetractActiveLocked(St, AGXW_G17_DDI_RESET,
                                                  AGXW_G17R_WHERE(slot, vm->Context, 0));
            if (St->SharedJobOwner != 0u)
                AgxwG17rParkSharedJobLocked(St, St->SharedJobOwner);
            AgxwG17rRecord(St, AGXW_G17_DDI_RESET, AGXW_G17_REASON_OK, STATUS_SUCCESS,
                           AGXW_G17R_WHERE(slot, vm->Context, 0), ms);
            (VOID)InterlockedExchange(&St->JournalDirty, 1);
            AgxwG17rSchedulePersist(St, St->SharedJob, STATUS_SUCCESS);
            return TRUE;
        }
        if (r < 0)
        {
            UINT headFence = (vm->InflightCount > 0u) ? vm->InflightSlots[vm->InflightHead].Fence : 0u;
            if (!AgxwG17rRecoverG15FaultLocked(St, slot, vm, headFence, r, FALSE))
                return FALSE;
            (VOID)InterlockedExchange(&St->TimeoutPending, 0);
            AgxwG17rDropAfterRecoveryLocked(St, TRUE, 0u);
            return TRUE;
        }
        {
            LARGE_INTEGER due;
            due.QuadPart = -10000ll; /* 1 ms */
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &due);
        }
    }
    return FALSE;
}

NTSTATUS AgxwG17RenderTimeout(PAGXW_ADAPTER Adapter, BOOLEAN Restart)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    /* Boot 2, H1 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md
     * H1-1..H1-4): nothing of ours calls this handler from an interrupt, DPC
     * or synchronized routine, and dxgkrnl is expected to call both TDR DDIs
     * at PASSIVE; that expectation is not established (no Microsoft
     * documentation or binary says so; the delta reader at 22fd4848, L-2). So
     * the handler assumes no IRQL: no branch entered above DISPATCH_LEVEL
     * takes the journal's spin lock (AgxwG17rRecord) or arms the poll
     * (KeSetTimer), since at DIRQL either would be an IRQL bugcheck or a hang.
     * At or below DISPATCH every branch records. */
    const KIRQL irql = KeGetCurrentIrql();
    const BOOLEAN journal = irql <= DISPATCH_LEVEL;

    if (st == NULL)
        return STATUS_SUCCESS;
    /* G15H: every entry, before anything can block (interlocked only). */
    (VOID)InterlockedIncrement(Restart ? &st->HdTdrRestarts : &st->HdTdrResets);
    if (!Restart)
        (VOID)InterlockedExchange64(&st->HdTdrLastResetTime, (LONG64)KeQueryInterruptTime());
    (VOID)InterlockedExchange(&st->JournalDirty, 1);
    /* Ruling 10 (M4): the J813 unified owner has no GPU producer (its gate
     * refuses every submit), so nothing is on the firmware and a timeout
     * changes no session state. It is recorded and reported as success:
     * no TimeoutPending, no Lost, no fault, no poll armed. The deferred step
     * (AgxwG17rTakeTimeoutLocked: agxw_g17_boot_fault, cpu_stop_all) is never
     * armed, and AgxwG17RenderCpuAccessReadyLocked, which the CDD blt, the
     * snapshot refill, primary paging transfers and the unified stop's
     * stage 0 require, stays as it was.
     * First-draw experiment (FAILURE-MODES-first-draw-lift.md D1-D3): under
     * the lift submits reach the firmware, so the split path below applies. */
    if (AgxwIsUnifiedOwner(Adapter) && !Adapter->J813FirstDrawLift)
    {
        if (journal) /* H1-3 */
            AgxwG17rRecord(st, Restart ? AGXW_G17_DDI_RESTART : AGXW_G17_DDI_RESET,
                           AGXW_G17_REASON_TIMEOUT, STATUS_SUCCESS, 0,
                           (ULONGLONG)InterlockedCompareExchange(&st->Outstanding, 0, 0) |
                               ((ULONGLONG)InterlockedCompareExchange(&st->Lost, 0, 0) << 32));
        return STATUS_SUCCESS;
    }
    /* Boot 2 (integration/j813-paging-model/FAILURE-MODES-boot2-fence.md
     * T1-T8): the reset reports success only with the GPU off. Once it
     * returns, dxgkrnl treats every outstanding packet as finished with the
     * GPU and VidMm may move or free its memory, so the reset consumes the
     * TDR itself rather than leave it to the next poll.
     * - At PASSIVE it takes DeviceLock and runs the deferred step now
     *   (AgxwG17rTakeTimeoutLocked: the boot fault, then the halt, which
     *   confirms the GPU off or stops the system, then the drop and the
     *   loss). Every DeviceLock holder is bounded and none waits on dxgkrnl
     *   while holding it: notifications go out with it released.
     * - Entered above PASSIVE (which nothing shows dxgkrnl does; were it
     *   nested inside DxgkCbNotifyInterrupt, at DIRQL) it can take no lock
     *   and wait for nothing. A GPU that is already off (every fault
     *   reported since the halt) reports success at once; above DISPATCH it
     *   records and arms nothing, and only the interlocked TimeoutPending
     *   below may be set. One that may still run is a deliberate system
     *   stop.
     * - A session whose firmware never started has nothing to stop: as
     *   before, the next service step faults the session. */
    if (!Restart && InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) == 0 &&
        st->Boot != NULL && st->Boot->attempted && st->Boot->trace.cpu_started_mask != 0u)
    {
        if (irql != PASSIVE_LEVEL)
        {
            /* H1-1: the line only where the lock may be taken; P3 names the
             * IRQL. At APC or DISPATCH it reaches only the journal's
             * in-memory ring: its registry flush is a queued work item that
             * cannot run before KeBugCheckEx, and km registers no bugcheck
             * callback, so the 'G17T' line survives only in a kernel memory
             * dump (the delta reader at 22fd4848, L-2). */
            if (journal)
                AgxwG17rRecord(st, AGXW_G17_DDI_RESET, AGXW_G17_REASON_TIMEOUT,
                               STATUS_INVALID_DEVICE_STATE, irql,
                               (ULONGLONG)InterlockedCompareExchange(&st->Outstanding, 0, 0) |
                                   ((ULONGLONG)InterlockedCompareExchange(&st->Lost, 0, 0) << 32));
            KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)Adapter, AGXW_G17R_HALT_TDR_BUGCHECK, irql, 0u);
        }
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        if (!AgxwG17rTryRecoverTimeoutLocked(st))
        {
            (VOID)InterlockedExchange(&st->TimeoutPending, 1);
            (VOID)AgxwG17rTakeTimeoutLocked(st);
        }
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
    }
    else if (!Restart && InterlockedCompareExchange(&st->Lost, 0, 0) == 0)
        (VOID)InterlockedExchange(&st->TimeoutPending, 1);
    /* H1-2: above DISPATCH, success over a GPU already off: nothing recorded
     * or armed; the branch above may have set TimeoutPending (an interlocked
     * flag, no lock). */
    if (!journal)
        return STATUS_SUCCESS;
    AgxwG17rRecord(st, Restart ? AGXW_G17_DDI_RESTART : AGXW_G17_DDI_RESET,
                   AGXW_G17_REASON_TIMEOUT, STATUS_SUCCESS, 0,
                   (ULONGLONG)InterlockedCompareExchange(&st->Outstanding, 0, 0) |
                       ((ULONGLONG)InterlockedCompareExchange(&st->Lost, 0, 0) << 32));
    (VOID)AgxwCompletionArmPoll(Adapter);
    return STATUS_SUCCESS;
}

/* G3.3: Per-engine Node 0 reset/containment before full adapter TDR escalation.
 * Runs at PASSIVE_LEVEL. Contains/faults only the affected VM/context while
 * preserving desktop/DWM/display; returns STATUS_DEVICE_HARDWARE_ERROR if
 * firmware is unrecoverable or stays hung so dxgkrnl escalates cleanly to
 * AgxwResetFromTimeout. */
NTSTATUS AgxwG17RenderResetEngine(PAGXW_ADAPTER Adapter, UINT NodeOrdinal,
                                  UINT *LastAbortedFenceId)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    NTSTATUS status = STATUS_DEVICE_HARDWARE_ERROR;

    if (LastAbortedFenceId != NULL)
        *LastAbortedFenceId = 0u;
    if (st == NULL || NodeOrdinal != 0u || LastAbortedFenceId == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_DEVICE_HARDWARE_ERROR;
    if (AgxwIsUnifiedOwner(Adapter) && !Adapter->J813FirstDrawLift)
    {
        *LastAbortedFenceId =
            (UINT)InterlockedCompareExchange(&Adapter->LastCompletedFence, 0, 0);
        return STATUS_SUCCESS;
    }
    if (InterlockedCompareExchange(&Adapter->G17GpuOff, 0, 0) != 0)
        return STATUS_DEVICE_HARDWARE_ERROR;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0 ||
        st->Boot == NULL || !st->Boot->running || st->Boot->faulted)
    {
        status = STATUS_DEVICE_HARDWARE_ERROR;
        goto unlock;
    }

    if (st->InflightSlot == 0u)
    {
        if (!AgxwG17rCanRecover(st->Boot))
        {
            if (agxw_g17_boot_poll(st->Boot) != AGXW_G17_BOOT_OK || st->Boot->faulted)
            {
                status = STATUS_DEVICE_HARDWARE_ERROR;
                goto unlock;
            }
        }
        else if (AgxwG17rV27Halted(st->Boot))
        {
            int rst = (st->SharedJob != NULL && st->SharedJob->published)
                          ? AgxwG17rV27JobRecover(st->SharedJob)
                          : AgxwG17rV27BootRecover(st->Boot);
            AgxwG17rDescribeRecoveryLocked(st);
            if (rst != 0)
            {
                status = STATUS_DEVICE_HARDWARE_ERROR;
                goto unlock;
            }
            (VOID)InterlockedIncrement(&st->G15Recoveries);
        }
        *LastAbortedFenceId =
            (UINT)InterlockedCompareExchange(&Adapter->LastCompletedFence, 0, 0);
        status = STATUS_SUCCESS;
        goto unlock;
    }

    {
        ULONG slot = st->InflightSlot;
        AGXW_G17R_VM *vm;
        ULONGLONG start;

        if (slot == 0u || slot >= AGXW_G17R_SLOTS || st->Vm[slot].Job == NULL)
        {
            status = STATUS_DEVICE_HARDWARE_ERROR;
            goto unlock;
        }
        vm = &st->Vm[slot];
        start = KeQueryInterruptTime();
        for (ULONG iter = 0u; iter < 500u; iter++)
        {
            uint64_t tag = 0u;
            int r = AgxwG17rV27JobService(vm->Job, &tag);

            if (r == AGXW_G17_JOB_SERVICE_RETIRED)
            {
                if (vm->InflightCount > 0u)
                {
                    AGXW_G17R_INFLIGHT_SLOT *headSlot = &vm->InflightSlots[vm->InflightHead];
                    UINT doneFence = headSlot->Fence;
                    ULONG fSlot = headSlot->OwnerSlot != 0u ? headSlot->OwnerSlot : slot;
                    struct agxw_vm_g17_fence *f =
                        agxw_vm_g17_fence_find(&st->Fences, doneFence, fSlot);
                    if (headSlot->FinalInSubmit && f != NULL &&
                        f->state == AGXW_VM_G17_FENCE_PUBLISHED)
                        f->state = AGXW_VM_G17_FENCE_RETIRED;
                    if (headSlot->PrimaryWrites != NULL)
                        (VOID)AgxwPrimaryWritesCompleteLocked(Adapter, &headSlot->PrimaryWrites);
                    AgxwG17rVmPopInflight(st, vm, slot);
                    if (vm->InflightCount == 0u && st->InflightSlot == slot)
                    {
                        st->InflightSlot = 0u;
                        st->LastPublishedSlot = 0u;
                    }
                    *LastAbortedFenceId = doneFence;
                }
                if (vm->InflightCount == 0u)
                {
                    status = STATUS_SUCCESS;
                    break;
                }
                continue;
            }
            if (r == AGXW_G17_JOB_SERVICE_IDLE)
            {
                *LastAbortedFenceId =
                    (UINT)InterlockedCompareExchange(&Adapter->LastCompletedFence, 0, 0);
                status = STATUS_SUCCESS;
                break;
            }
            if (r < 0)
            {
                UINT headFence =
                    (vm->InflightCount > 0u) ? vm->InflightSlots[vm->InflightHead].Fence : 0u;
                if (AgxwG17rRecoverG15FaultLocked(st, slot, vm, headFence, r, TRUE))
                {
                    *LastAbortedFenceId = headFence;
                    status = STATUS_SUCCESS;
                }
                else
                {
                    status = STATUS_DEVICE_HARDWARE_ERROR;
                }
                break;
            }
            if (KeQueryInterruptTime() - start >= 5000000ULL) /* 500 ms bounded wait */
                break;
            {
                LARGE_INTEGER due;
                due.QuadPart = -10000ll; /* 1 ms */
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &due);
            }
        }
    }

unlock:
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (NT_SUCCESS(status))
        (VOID)AgxwCompletionWakeFromG17Irq(Adapter);
    return status;
}

/* G6.4: PoFx engine component F-state notification (called at <= DISPATCH_LEVEL).
 * Lock-free and non-blocking: hints the idle/effort policy when transitioning
 * into F1 idle without taking DeviceLock or touching hardware MMIO. */
VOID AgxwG17RenderOnEngineFState(PAGXW_ADAPTER Adapter, UINT FState)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    if (st == NULL)
        return;
    if (FState != 0u)
    {
        if (InterlockedCompareExchange(&st->Outstanding, 0, 0) == 0)
            (VOID)InterlockedExchange64(&st->LastBoostWorkTime, 0);
    }
}

/* ---- A driver update without a restart (FAILURE-MODES-live-update.md) ------------------ */

VOID AgxwG17RenderHandoverSizes(uint32_t *Job, uint32_t *Tables)
{
    *Job = (uint32_t)sizeof(struct agxw_g17_job);
    *Tables = (uint32_t)(AGXW_G17R_TABLES * sizeof(AGXW_G17R_TABLE));
}

_Use_decl_annotations_
PVOID AgxwG17RenderHandoverState(PAGXW_ADAPTER Adapter, SIZE_T *Bytes)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);

    *Bytes = st != NULL ? sizeof(*st) : 0u;
    return st;
}

/* DeviceLock held (U5): a session another driver can go on with. */
static BOOLEAN AgxwG17rHandoverReadyLocked(AGXW_G17R_STATE *St)
{
    return St->Boot != NULL && St->SharedContext != 0u && St->Tables != NULL &&
           InterlockedCompareExchange(&St->PowerSuspended, 0, 0) == 0 &&
           InterlockedCompareExchange(&St->Lost, 0, 0) == 0 &&
           AgxwG17SessionHandoverReadyLocked(St->Adapter);
}

_Use_decl_annotations_
BOOLEAN AgxwG17RenderHandoverReady(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    BOOLEAN ready;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    ready = AgxwG17rHandoverReadyLocked(st);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return ready;
}

/* DeviceLock held, one try. No client's root stays published (U19): the shared
 * context names the empty root, which goes along. */
static NTSTATUS AgxwG17rHandoverHoldLocked(AGXW_G17R_STATE *St)
{
    int result;

    if (!AgxwG17rHandoverReadyLocked(St))
        return STATUS_INVALID_DEVICE_STATE;
    if (AgxwG17rSocBusyLocked(St))
        return STATUS_DEVICE_BUSY;
    if (St->Boot->current_effort != 0u)
    {
        (VOID)agxw_g17_boot_set_effort(St->Boot, 0u);
        return STATUS_DEVICE_BUSY; /* the firmware is given its time to see it */
    }
    if (!AgxwG17rIdlePollLocked(St, KeQueryInterruptTime()))
        return STATUS_INVALID_DEVICE_STATE;
    if (St->SharedJob != NULL && !agxw_g17_job_handoff_ready(St->SharedJob))
        return STATUS_DEVICE_BUSY;
    result = AgxwG17rRetractActiveLocked(St, AGXW_G17_DDI_SERVICE, 0);
    if (result != 0)
        return result == AGXW_G17_BOOT_ERR_BUSY ? STATUS_DEVICE_BUSY
                                                : STATUS_INVALID_DEVICE_STATE;
    return AgxwG17SessionHandoverHoldLocked(St->Adapter);
}

/* PASSIVE, no lock held, in a stop whose completion thread is closed (U9): up
 * to 2 s for the quiet state a SoC sleep waits for too. Failure leaves the
 * session as it was, for the usual stop. */
_Use_decl_annotations_
NTSTATUS AgxwG17RenderHandoverHold(PAGXW_ADAPTER Adapter)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    const ULONGLONG deadline = KeQueryInterruptTime() + AGXW_G17R_HANDOVER_WAIT_100NS;
    LARGE_INTEGER step;
    NTSTATUS status;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    step.QuadPart = -50000ll; /* 5 ms */
    for (;;)
    {
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        status = AgxwG17rHandoverHoldLocked(st);
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (status != STATUS_DEVICE_BUSY || KeQueryInterruptTime() >= deadline)
            return status;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &step);
    }
}

/* PASSIVE, no lock held, behind every callback of this driver: the shared job,
 * the empty root and the client page tables leave. Nothing here frees memory
 * the firmware may know. */
_Use_decl_annotations_
NTSTATUS AgxwG17RenderHandoverRelease(PAGXW_ADAPTER Adapter, PAGXW_G17_HANDOVER Out)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    AGXW_G17_UMA_CHUNK *empty = NULL, *deferred = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    ULONGLONG deadline;
    ULONG slabs = 0u;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    /* A flush reads the job without the lock. What waits is written now; then
     * this function owns the flush and never gives it back. */
    AgxwG17RenderFlushJournal(Adapter);
    deadline = KeQueryInterruptTime() + AGXW_G17R_HANDOVER_WAIT_100NS;
    while (InterlockedCompareExchange(&st->FlushOwner, 1, 0) != 0)
        if (!AgxwG17rDrained(&st->FlushOwner, deadline))
            return STATUS_DEVICE_BUSY;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (!AgxwG17rHandoverReadyLocked(st) || !AgxwG17rSocHeld(st) || st->ActiveSlot != 0u ||
        st->InflightSlot != 0u || st->PendingCount != 0u ||
        InterlockedCompareExchange(&st->Outstanding, 0, 0) != 0 ||
        InterlockedCompareExchange(&st->TaWatchActive, 0, 0) != 0 ||
        (st->SharedJob != NULL &&
         (st->EmptyRootCpu == NULL ||
          agxw_g17_job_handover_detach(st->SharedJob) != AGXW_G17_JOB_OK)))
        status = STATUS_INVALID_DEVICE_STATE;
    else
    {
        Out->Job = st->SharedJob;
        Out->EmptyRoot = st->EmptyRoot;
        Out->EmptyRootCpu = st->EmptyRootCpu;
        Out->TtbatPublished = st->TtbatPublished ? 1u : 0u;
        Out->Tables = st->Tables;
        Out->TableCount = st->TableCount;
        for (ULONG v = 0u; v < AGXW_G17R_SLOTS; v++)
            st->Vm[v].Job = NULL;
        st->TaWatchJob = NULL;
        st->PersistJob = NULL;
        st->TibJob = NULL;
        st->SharedJob = NULL;
        st->Tables = NULL;
        st->TableCount = 0u;
        st->TableFreeCount = 0u;
        st->EmptyRootCpu = NULL;
        st->Boot = NULL;
        empty = AgxwG17rUmaTakeEmptyLocked(st, 0u, &slabs);
        deferred = st->UmaDeferredFreeHead;
        st->UmaDeferredFreeHead = NULL;
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    AgxwG17RenderFreePrewarmedUmaChunksUnlocked(empty);
    AgxwG17RenderFreePrewarmedUmaChunksUnlocked(deferred);
    return status;
}

/* PASSIVE, no lock held, after AgxwG17RenderInitialize of the next driver: the
 * job goes on parked, as between two clients, and the first submit hands it to
 * its VM. Every table is free again; the first one used flushes (U19). */
_Use_decl_annotations_
NTSTATUS AgxwG17RenderHandoverAdopt(PAGXW_ADAPTER Adapter, const AGXW_G17_HANDOVER *In)
{
    AGXW_G17R_STATE *st = AgxwG17rState(Adapter);
    AGXW_G17R_TABLE *fresh = NULL;
    struct agxw_g17_job *job = (struct agxw_g17_job *)In->Job;
    NTSTATUS status = STATUS_SUCCESS;

    if (st == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL || In->Tables == NULL ||
        In->TableCount > AGXW_G17R_TABLES || (job != NULL && In->EmptyRootCpu == NULL))
        return STATUS_INVALID_DEVICE_STATE;
    if (job != NULL)
    {
        st->PendingQueue = (AGXW_G17R_PENDING_SUBMIT *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, AGXW_G17R_PENDING_GLOBAL * sizeof(AGXW_G17R_PENDING_SUBMIT),
            AGXW_G17R_TAG);
        st->SharedObjects = (struct agxw_g17_vm_object *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECTS * sizeof(struct agxw_g17_vm_object),
            AGXW_G17R_TAG);
        st->SharedCheckPages = (uint64_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, AGXW_G17R_OBJECT_PAGES * sizeof(uint64_t), AGXW_G17R_TAG);
        st->SharedCheckJournal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            AGXW_G17R_OBJECT_PAGES * sizeof(struct ntasi_agx_uat_path_snapshot), AGXW_G17R_TAG);
        if (st->PendingQueue == NULL || st->SharedObjects == NULL ||
            st->SharedCheckPages == NULL || st->SharedCheckJournal == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (st->SharedJob != NULL || st->TableCount != 0u || st->EmptyRootCpu != NULL ||
        (job != NULL && agxw_g17_job_handover_adopt(job, st->Boot, &st->JobOps, st->GfxData) !=
                            AGXW_G17_JOB_OK))
        status = STATUS_INVALID_DEVICE_STATE;
    else
    {
        fresh = st->Tables;
        st->Tables = (AGXW_G17R_TABLE *)In->Tables;
        st->TableCount = In->TableCount;
        st->TableFreeCount = In->TableCount;
        st->TableFreeTlbiNeeded = TRUE;
        for (ULONG i = 0u; i < st->TableCount; i++)
        {
            st->Tables[i].OwnerProcess = NULL;
            st->Tables[i].Free = TRUE;
            st->Tables[i].Reachable = FALSE;
            AgxwG17rTableHashInsertLocked(st, i, st->Tables[i].Physical);
        }
        st->EmptyRoot = In->EmptyRoot;
        st->EmptyRootCpu = (PUCHAR)In->EmptyRootCpu;
        st->TtbatPublished = In->TtbatPublished != 0u;
        if (job != NULL)
        {
            st->PublishedJobSeen = TRUE;
            st->SharedJob = job;
            st->SharedObjectCount =
                AgxwG17rCollectObjects(Adapter, job, st->SharedObjects, AGXW_G17R_OBJECTS);
            AgxwG17rParkSharedJobLocked(st, 0u);
        }
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (fresh != NULL)
        ExFreePoolWithTag(fresh, AGXW_G17R_TAG);
    return status;
}
