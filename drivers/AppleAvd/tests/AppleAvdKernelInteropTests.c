/* SPDX-License-Identifier: MIT */
/*
 * Host E2E tests directly compiling and executing drivers/AppleAvd/AppleAvd.c
 * against a deterministic WDF / NT kernel / PMGR / T8110 v2.4 DART / CM3 AVQ1
 * hardware simulator (plain C11 + Clang ASan/UBSan).
 *
 * Covers every failure mode in drivers/AppleAvd/FAILURE-MODES-avd-sandbox-multi.md:
 *   - FM-SM1: SY/BA/AU/AC/LPAC DACL on FDO+PDO, NULL guard, caller-context
 *             admin enforcement + multi-handle busy rejection on IOCTL_AVD_RESET
 *   - FM-SM2: GUID_DEVINTERFACE_APPLE_AVD registration alongside \\.\AppleAvd
 *   - FM-SM3: Handle cap (256), per-handle DMA cap (1024 MiB, 4K 10-bit 16-slot),
 *             global DMA cap (2048 MiB), global buffer cap (1024), checkerboard IOVA coalescing
 *   - FM-SM4: HW-quiesced buffer teardown (HwLock -> DartLock), strict lock
 *             order verification, and no spurious wake of an idle decoder
 *   - FM-SM5: UserMode check, cross-process handle rejection, Closing flag race
 *             vs ALLOC_BUF/SUBMIT, duplicated-handle KeStackAttachProcess unmap
 *   - FM-SM6: Cross-generation HwGen isolation across ReleaseHardware -> PrepareHardware
 *   - FM-SM7: HVCI NX flags on MmAllocateContiguousNodeMemory & MmMapLockedPages,
 *             non-stalling AvdQfwStreamWordsLocked, and 5000 ms timeout clamp
 *   - FM-SM8: Idle power-off invariance, rapid wakeup, transient failure power-off
 *             (no continuous-submit livelock), wedged MBOX0 recovery, T6041 permanent park
 *   - FM-SM9: T8110 v2.2+ CTC flush preservation + multi-SID fault ack +
 *             EXCEPTION0 W1C + DIAG_LOCK -> FLUSH_UNLOCK (0x400, no bit 15)
 *   - FM-SM10: DART IOVA arena sizing (>= 2048 MiB + 12 MiB FIFO across all M3-M6 SoCs),
 *             dynamic L2 table scaling without overflow, and VA-width bounds enforcement
 *   - FM-SM11: M6 (T8152 dart,gen3) 42-bit PA PTE encoder selection (ntasi_dart_params_gen3)
 *             and explicit DartPaLimit fail-closed checks on both map paths
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

/* Include the real kernel driver source directly via tests/shim/ headers. */
#include "../AppleAvd.c"

static int g_checks = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, (msg)); \
            exit(1);                                                          \
        }                                                                     \
    } while (0)

/* --------------------------------------------------------- Simulated Hardware & NT Kernel */

struct _SHIM_WDF_DEVICE_INIT {
    int HasName;
    int HasSddl;
    WCHAR Sddl[128];
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_FILEOBJECT_CONFIG FileCfg;
    PFN_WDF_IO_IN_CALLER_CONTEXT InCallerCtx;
};

struct _SHIM_WDF_DEVICE {
    DEVICE_OBJECT Fdo;
    DEVICE_OBJECT Pdo;
    int HasSymLink;
    int HasInterface;
    GUID InterfaceGuid;
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_FILEOBJECT_CONFIG FileCfg;
    PFN_WDF_IO_IN_CALLER_CONTEXT InCallerCtx;
    PFN_WDF_IO_QUEUE_IO_DEVICE_CONTROL EvtIoctl;
};

struct _SHIM_WDF_FILEOBJECT {
    AVD_FILE_CTX Ctx;
};

struct _SHIM_WDF_REQUEST {
    WDF_REQUEST_TYPE Type;
    ULONG IoctlCode;
    KPROCESSOR_MODE RequestorMode;
    WDFFILEOBJECT FileObj;
    PVOID InBuf;
    size_t InLen;
    PVOID OutBuf;
    size_t OutLen;
    int Completed;
    int Enqueued;
    NTSTATUS Status;
    ULONG_PTR Info;
};

typedef struct _SHIM_HW {
    uint32_t ChipId;
    uint32_t PmgrRegs[0x4000 / 4];
    uint32_t DartRegs[0x20000 / 4];
    uint32_t CodeRegs[0x14000 / 4];
    uint32_t SramRegs[0x14000 / 4];
    uint32_t MboxRegs[0x4000 / 4];
    uint32_t CtrlRegs[0x10000 / 4];
    uint32_t WrapCtrlRegs[0x4000 / 4];
    uint32_t PioDmaRegs[0x4000 / 4];

    /* Behavioral fault injection knobs */
    int FailFwBoot;
    int FailPmgrReset;
    int FailPmgrPowerOn;
    int ProbeDartFlushDuringReset;
    int DomainDisabledOrInReset;
    int MmioWhileDomainDisabled;
    int DartOobAccess;
    int HwLockAcquireCount;
    AVD_HANDLE_CTX *CloseCtxOnNextHwLock;
    int StallStream;
    int WedgeMbox0;
    int ForceTimeout;
    int FailNextContigAlloc;
    uint64_t ForceNextContigPhys;
    int PmgrResetCount;
    int PmgrPowerOnCount;
    int PmgrPowerOffCount;
    int DartCtcFlushCount;
    int DartTlbV2FlushCount;
    int DartFlushUnlockCount;
    int DartBadDiagLockWrite;
    int FreeHwLockObserved;
    int FreeLockOrderViolation;
    int StackAttachCount;
    int StackDetachCount;
    int WrongProcessUnmap;
    int NonNxAllocCount;
    int NonNxUserMapCount;
    int ActiveUserMaps;
    int ActiveContigAllocs;
    int ActiveMdls;
    int ActivePageLists;
    int FailNextPageList;
    int BreakNextPageRun;
    int ActivePoolAllocs;
    int DelayCalls;
    uint64_t StallUsTotal;
    uint64_t QpcTicks;
    ULONGLONG InterruptTime;
    uint32_t LastMboxSend;
    uint32_t LastSubmitNotify;
} SHIM_HW;

static SHIM_HW g_Hw;
static struct _SHIM_WDF_DEVICE g_DevObj;
static struct _SHIM_WDF_DEVICE_INIT g_DevInit;
static int g_DriverRuntimeNxInit = 0;

/* Current thread / process / security / IRQL state */
static EPROCESS g_ProcA = { .Pid = 1001u, .RefCount = 1, .ExitStatus = STATUS_PENDING };
static EPROCESS g_ProcB = { .Pid = 2002u, .RefCount = 1, .ExitStatus = STATUS_PENDING };
static PEPROCESS g_CurrentProc = &g_ProcA;
static ACCESS_TOKEN g_PrimaryToken = { .IsAdmin = TRUE };
static ACCESS_TOKEN g_ClientToken = { .IsAdmin = FALSE };
static BOOLEAN g_UseClientToken = FALSE;
static SECURITY_IMPERSONATION_LEVEL g_ImpLevel = SecurityImpersonation;
static KIRQL g_CurrentIrql = PASSIVE_LEVEL;
static int g_HeldCtxLocks = 0;
static int g_HeldHwLocks = 0;
static int g_HeldDartLocks = 0;

/* Track fake physical addresses for contiguous allocations */
typedef struct _CONTIG_REC {
    void *Va;
    uint64_t Phys;
    size_t Size;
    int InUse;
} CONTIG_REC;
static CONTIG_REC g_ContigRecs[4096];
static uint64_t g_NextPhys = 0x10000000ULL;

static PVOID g_ThreadTypeSentinel = (PVOID)0x54485244ULL;
PVOID *PsThreadType = &g_ThreadTypeSentinel;

/* --------------------------------------------------------- Shim Implementations */

uint32_t AppleAdtWinDetectChipId(void) { return g_Hw.ChipId; }
BOOLEAN AppleAdtWinMapForChip(uint32_t ChipId, APPLE_ADT_WIN_MAP *OutMap)
{
    (void)ChipId;
    (void)OutMap;
    return FALSE; /* Use built-in verified profile descriptor */
}
void AppleAdtWinUnmap(APPLE_ADT_WIN_MAP *Map) { (void)Map; }

void ExInitializeDriverRuntime(ULONG Flags)
{
    if (Flags == DrvRtPoolNxOptIn)
        g_DriverRuntimeNxInit = 1;
}

PVOID ExAllocatePool2(ULONGLONG Flags, SIZE_T Bytes, ULONG Tag)
{
    (void)Tag;
    CHECK(Flags == POOL_FLAG_NON_PAGED || Flags == POOL_FLAG_PAGED,
          "ExAllocatePool2 uses explicit NX pool flag");
    if (Flags == POOL_FLAG_PAGED)
        CHECK(g_CurrentIrql <= APC_LEVEL, "paged pool allocated at <= APC_LEVEL");
    void *p = calloc(1u, Bytes ? Bytes : 1u);
    if (p)
        g_Hw.ActivePoolAllocs++;
    return p;
}

void ExFreePoolWithTag(PVOID Ptr, ULONG Tag)
{
    (void)Tag;
    if (Ptr) {
        g_Hw.ActivePoolAllocs--;
        free(Ptr);
    }
}

void ExInitializeFastMutex(PFAST_MUTEX M)
{
    M->Held = 0;
    if (M == &g_Avd.HwLock) M->LockKind = 1;
    else if (M == &g_Avd.DartLock) M->LockKind = 2;
    else M->LockKind = 0;
}

void ExAcquireFastMutex(PFAST_MUTEX M)
{
    CHECK(!M->Held, "no recursive FAST_MUTEX acquisition");
    if (M == &g_Avd.HwLock) {
        /* Lock hierarchy: ctx->Lock and HwLock MUST NEVER be nested; DartLock NEVER before HwLock. */
        if (g_HeldCtxLocks > 0 || g_HeldDartLocks > 0)
            g_Hw.FreeLockOrderViolation++;
        g_HeldHwLocks++;
        g_Hw.HwLockAcquireCount++;
        if (g_Hw.CloseCtxOnNextHwLock != NULL) {
            /* Simulate EvtFileCleanup finishing while SUBMIT waited on HwLock. */
            g_Hw.CloseCtxOnNextHwLock->Closing = TRUE;
            g_Hw.CloseCtxOnNextHwLock = NULL;
        }
    } else if (M == &g_Avd.DartLock) {
        if (g_HeldHwLocks > 0)
            g_Hw.FreeHwLockObserved++;
        g_HeldDartLocks++;
    } else {
        if (g_HeldHwLocks > 0 || g_HeldDartLocks > 0)
            g_Hw.FreeLockOrderViolation++;
        g_HeldCtxLocks++;
    }
    M->Held = 1;
    g_CurrentIrql = APC_LEVEL;
}

void ExReleaseFastMutex(PFAST_MUTEX M)
{
    CHECK(M->Held, "releasing held FAST_MUTEX");
    M->Held = 0;
    if (M == &g_Avd.HwLock) g_HeldHwLocks--;
    else if (M == &g_Avd.DartLock) g_HeldDartLocks--;
    else g_HeldCtxLocks--;
    if (g_HeldCtxLocks == 0 && g_HeldHwLocks == 0 && g_HeldDartLocks == 0)
        g_CurrentIrql = PASSIVE_LEVEL;
}

void ExInitializeRundownProtection(PEX_RUNDOWN_REF R) { R->Active = 1; R->Count = 0; }
void ExReInitializeRundownProtection(PEX_RUNDOWN_REF R) { R->Active = 1; R->Count = 0; }
BOOLEAN ExAcquireRundownProtection(PEX_RUNDOWN_REF R)
{
    if (!R->Active) return FALSE;
    R->Count++;
    return TRUE;
}
void ExReleaseRundownProtection(PEX_RUNDOWN_REF R)
{
    CHECK(R->Count > 0, "rundown release balanced");
    R->Count--;
}
void ExWaitForRundownProtectionRelease(PEX_RUNDOWN_REF R)
{
    R->Active = 0;
    CHECK(R->Count == 0, "all rundown refs drained");
}

KIRQL KeGetCurrentIrql(void) { return g_CurrentIrql; }

void KeStallExecutionProcessor(ULONG Us)
{
    g_Hw.StallUsTotal += Us;
    g_Hw.QpcTicks += (uint64_t)Us * 24ULL; /* 24 MHz QPC */
    g_Hw.InterruptTime += (ULONGLONG)Us * 10ULL;
}

NTSTATUS KeDelayExecutionThread(KPROCESSOR_MODE Mode, BOOLEAN Alertable, const LARGE_INTEGER *Interval)
{
    (void)Mode;
    (void)Alertable;
    CHECK(g_CurrentIrql <= APC_LEVEL, "KeDelayExecutionThread called at <= APC_LEVEL");
    g_Hw.DelayCalls++;
    int64_t ticks100ns = (Interval && Interval->QuadPart < 0) ? -Interval->QuadPart : 10000LL;
    uint64_t us = (uint64_t)(ticks100ns / 10LL);
    if (us == 0u) us = 1u;
    g_Hw.QpcTicks += us * 24ULL;
    g_Hw.InterruptTime += (ULONGLONG)ticks100ns;
    return STATUS_SUCCESS;
}

LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *Freq)
{
    if (Freq) Freq->QuadPart = 24000000LL;
    LARGE_INTEGER r;
    r.QuadPart = (LONGLONG)g_Hw.QpcTicks;
    return r;
}

ULONGLONG KeQueryInterruptTime(void) { return g_Hw.InterruptTime; }
void KeInitializeTimerEx(PKTIMER Timer, TIMER_TYPE Type) { (void)Type; Timer->Armed = 0; Timer->Due = 0; }
BOOLEAN KeSetTimer(PKTIMER Timer, LARGE_INTEGER DueTime, PVOID Dpc) { (void)Dpc; Timer->Armed = 1; Timer->Due = DueTime.QuadPart; return TRUE; }
BOOLEAN KeCancelTimer(PKTIMER Timer) { Timer->Armed = 0; return TRUE; }
void KeInitializeEvent(PKEVENT Event, EVENT_TYPE Type, BOOLEAN State) { Event->Type = (int)Type; Event->Set = State; }
LONG KeSetEvent(PKEVENT Event, LONG Inc, BOOLEAN Wait) { (void)Inc; (void)Wait; Event->Set = 1; return 0; }
NTSTATUS KeWaitForMultipleObjects(ULONG Count, PVOID Object[], WAIT_TYPE WaitType, KWAIT_REASON Reason,
                                  KPROCESSOR_MODE Mode, BOOLEAN Alertable, const LARGE_INTEGER *Timeout, PVOID WaitBlock)
{
    (void)Count; (void)Object; (void)WaitType; (void)Reason; (void)Mode; (void)Alertable; (void)Timeout; (void)WaitBlock;
    return STATUS_WAIT_0;
}
NTSTATUS KeWaitForSingleObject(PVOID Object, KWAIT_REASON Reason, KPROCESSOR_MODE Mode,
                               BOOLEAN Alertable, const LARGE_INTEGER *Timeout)
{
    (void)Object; (void)Reason; (void)Mode; (void)Alertable; (void)Timeout;
    return STATUS_SUCCESS;
}

PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Pa, SIZE_T Size, ULONG Protect)
{
    (void)Size;
    CHECK((Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) == 0u,
          "MmMapIoSpaceEx is strictly non-executable");
    uint64_t p = (uint64_t)Pa.QuadPart;
    if (p == g_Avd.ActiveProfile.PmgrBase) return g_Hw.PmgrRegs;
    if (p == g_Avd.ActiveProfile.DartBase) return g_Hw.DartRegs;
    if (p == g_Avd.ActiveProfile.CodeBase) return g_Hw.CodeRegs;
    if (p == g_Avd.ActiveProfile.SramBase) return g_Hw.SramRegs;
    if (p == g_Avd.ActiveProfile.MboxBase) return g_Hw.MboxRegs;
    if (p == g_Avd.ActiveProfile.CtrlBase) return g_Hw.CtrlRegs;
    if (p == g_Avd.ActiveProfile.WrapCtrlBase) return g_Hw.WrapCtrlRegs;
    if (p == g_Avd.ActiveProfile.PioDmaBase) return g_Hw.PioDmaRegs;
    return NULL;
}
void MmUnmapIoSpace(PVOID Base, SIZE_T Size) { (void)Base; (void)Size; }

PVOID MmAllocateContiguousNodeMemory(SIZE_T Bytes, PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High,
                                     PHYSICAL_ADDRESS Boundary, ULONG Protect, NODE_REQUIREMENT Node)
{
    (void)Low; (void)High; (void)Node;
    if ((Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) != 0u ||
        (Protect & PAGE_READWRITE) == 0u) {
        g_Hw.NonNxAllocCount++;
    }
    if (g_Hw.FailNextContigAlloc) {
        g_Hw.FailNextContigAlloc = 0;
        return NULL;
    }
    /* Allocate backing memory (aligned for 16 KiB) */
    size_t align = (Boundary.QuadPart >= AVD_DART_PAGE_SIZE) ? (size_t)Boundary.QuadPart : AVD_DART_PAGE_SIZE;
    void *va = NULL;
    if (posix_memalign(&va, align, Bytes) != 0)
        return NULL;
    uint64_t phys;
    if (g_Hw.ForceNextContigPhys != 0ULL) {
        phys = g_Hw.ForceNextContigPhys;
        g_Hw.ForceNextContigPhys = 0ULL;
    } else {
        phys = (g_NextPhys + align - 1ULL) & ~(uint64_t)(align - 1ULL);
        g_NextPhys = phys + ((Bytes + AVD_DART_PAGE_SIZE - 1ULL) & ~(uint64_t)(AVD_DART_PAGE_SIZE - 1ULL));
    }
    for (size_t i = 0; i < sizeof(g_ContigRecs) / sizeof(g_ContigRecs[0]); ++i) {
        if (!g_ContigRecs[i].InUse) {
            g_ContigRecs[i].InUse = 1;
            g_ContigRecs[i].Va = va;
            g_ContigRecs[i].Phys = phys;
            g_ContigRecs[i].Size = Bytes;
            g_Hw.ActiveContigAllocs++;
            return va;
        }
    }
    free(va);
    return NULL;
}

void MmFreeContiguousMemory(PVOID Base)
{
    if (!Base) return;
    for (size_t i = 0; i < sizeof(g_ContigRecs) / sizeof(g_ContigRecs[0]); ++i) {
        if (g_ContigRecs[i].InUse && g_ContigRecs[i].Va == Base) {
            g_ContigRecs[i].InUse = 0;
            g_Hw.ActiveContigAllocs--;
            free(Base);
            return;
        }
    }
    CHECK(0, "MmFreeContiguousMemory called on unknown pointer");
}

PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID Base)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = 0;
    for (size_t i = 0; i < sizeof(g_ContigRecs) / sizeof(g_ContigRecs[0]); ++i) {
        if (g_ContigRecs[i].InUse &&
            (uintptr_t)Base >= (uintptr_t)g_ContigRecs[i].Va &&
            (uintptr_t)Base < (uintptr_t)g_ContigRecs[i].Va + g_ContigRecs[i].Size) {
            pa.QuadPart = (LONGLONG)(g_ContigRecs[i].Phys +
                                     ((uintptr_t)Base - (uintptr_t)g_ContigRecs[i].Va));
            return pa;
        }
    }
    CHECK(0, "MmGetPhysicalAddress on untracked pointer");
    return pa;
}

PMDL IoAllocateMdl(PVOID Va, ULONG Length, BOOLEAN Secondary, BOOLEAN ChargeQuota, PVOID Irp)
{
    (void)Secondary; (void)ChargeQuota; (void)Irp;
    PMDL m = (PMDL)calloc(1u, sizeof(MDL));
    if (m) {
        m->StartVa = Va;
        m->ByteCount = Length;
        g_Hw.ActiveMdls++;
    }
    return m;
}
/* Deliberately scatter 16 KiB runs to exercise the decoder's DART mapping. */
PMDL MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High, PHYSICAL_ADDRESS Skip,
                             SIZE_T Bytes, MEMORY_CACHING_TYPE Cache, ULONG Flags)
{
    CHECK(Low.QuadPart == 0 && (uint64_t)High.QuadPart == g_Avd.DartPaLimit - 1,
          "page list follows the hardware PA limit");
    CHECK(Skip.QuadPart == AVD_DART_PAGE_SIZE && Bytes % AVD_DART_PAGE_SIZE == 0 &&
          Cache == MmCached && Flags == (MM_ALLOCATE_FULLY_REQUIRED | MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS),
          "request whole, zeroed, cached DART pages");
    if (g_Hw.FailNextPageList) {
        g_Hw.FailNextPageList = 0;
        return NULL;
    }
    PMDL m = IoAllocateMdl(NULL, (ULONG)Bytes, FALSE, FALSE, NULL);
    if (!m) return NULL;
    m->OwnsPages = TRUE;
    g_Hw.ActivePageLists++;
    for (size_t i = 0; i < Bytes / PAGE_SIZE; ++i) {
        m->Pfns[i] = (PFN_NUMBER)(g_NextPhys >> PAGE_SHIFT);
        g_NextPhys += PAGE_SIZE;
        if ((i + 1) % (AVD_DART_PAGE_SIZE / PAGE_SIZE) == 0)
            g_NextPhys += AVD_DART_PAGE_SIZE;
    }
    if (g_Hw.BreakNextPageRun) {
        m->Pfns[Bytes / PAGE_SIZE - 1]++;
        g_Hw.BreakNextPageRun = 0;
    }
    return m;
}
void MmFreePagesFromMdl(PMDL Mdl)
{
    CHECK(Mdl->OwnsPages && !Mdl->MappedUserVa, "unmap before freeing page list");
    Mdl->OwnsPages = FALSE;
    g_Hw.ActivePageLists--;
}
void ExFreePool(PVOID Ptr) { IoFreeMdl((PMDL)Ptr); }
void IoFreeMdl(PMDL Mdl)
{
    if (Mdl) {
        CHECK(!Mdl->OwnsPages && Mdl->MappedUserVa == NULL, "MDL freed only after UserVa unmapped");
        g_Hw.ActiveMdls--;
        free(Mdl);
    }
}
void MmBuildMdlForNonPagedPool(PMDL Mdl) { Mdl->MdlFlags |= MDL_PAGES_LOCKED; }

PVOID MmMapLockedPagesSpecifyCache(PMDL Mdl, KPROCESSOR_MODE Mode, MEMORY_CACHING_TYPE Cache,
                                   PVOID ReqAddr, ULONG BugCheck, ULONG Priority)
{
    (void)Cache; (void)ReqAddr; (void)BugCheck;
    CHECK(Mode == UserMode, "user mapping uses UserMode");
    if ((Priority & MdlMappingNoExecute) == 0u)
        g_Hw.NonNxUserMapCount++;
    Mdl->MappedPriority = Priority;
    Mdl->MappedInProcess = g_CurrentProc;
    Mdl->MappedUserVa = Mdl->StartVa ? Mdl->StartVa : (PVOID)(uintptr_t)0x70000000ULL;
    g_Hw.ActiveUserMaps++;
    return Mdl->MappedUserVa;
}

void MmUnmapLockedPages(PVOID Base, PMDL Mdl)
{
    CHECK(Mdl->MappedUserVa == Base, "MmUnmapLockedPages matches mapped VA");
    if (Mdl->MappedInProcess != g_CurrentProc)
        g_Hw.WrongProcessUnmap++;
    Mdl->MappedUserVa = NULL;
    Mdl->MappedInProcess = NULL;
    g_Hw.ActiveUserMaps--;
}

PEPROCESS PsGetCurrentProcess(void) { return g_CurrentProc; }
NTSTATUS PsGetProcessExitStatus(PEPROCESS Process) { return Process ? Process->ExitStatus : STATUS_SUCCESS; }
void KeStackAttachProcess(PEPROCESS Process, PKAPC_STATE ApcState)
{
    CHECK(g_CurrentIrql == PASSIVE_LEVEL, "KeStackAttachProcess called at PASSIVE_LEVEL");
    ApcState->PrevProcess = g_CurrentProc;
    g_CurrentProc = Process;
    g_Hw.StackAttachCount++;
}
void KeUnstackDetachProcess(PKAPC_STATE ApcState)
{
    g_CurrentProc = ApcState->PrevProcess;
    g_Hw.StackDetachCount++;
}
void ObReferenceObject(PVOID Obj)
{
    if (Obj == &g_ProcA || Obj == &g_ProcB)
        ((PEPROCESS)Obj)->RefCount++;
}
void ObDereferenceObject(PVOID Obj)
{
    if (Obj == &g_ProcA || Obj == &g_ProcB) {
        PEPROCESS p = (PEPROCESS)Obj;
        CHECK(p->RefCount > 0, "EPROCESS refcount > 0 on deref");
        p->RefCount--;
    }
}

static KTHREAD g_FakeIdleThread;
NTSTATUS PsCreateSystemThread(HANDLE *ThreadHandle, ACCESS_MASK Access, PVOID ObjAttrs,
                              HANDLE ProcessHandle, PVOID ClientId,
                              PKSTART_ROUTINE StartRoutine, PVOID StartContext)
{
    (void)Access; (void)ObjAttrs; (void)ProcessHandle; (void)ClientId; (void)StartRoutine; (void)StartContext;
    *ThreadHandle = &g_FakeIdleThread;
    return STATUS_SUCCESS;
}
NTSTATUS PsTerminateSystemThread(NTSTATUS ExitStatus) { return ExitStatus; }
NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, ACCESS_MASK Access, PVOID ObjectType,
                                   KPROCESSOR_MODE Mode, PVOID *Object, PVOID HandleInfo)
{
    (void)Access; (void)ObjectType; (void)Mode; (void)HandleInfo;
    *Object = Handle;
    return STATUS_SUCCESS;
}

NTSTATUS ObOpenObjectByPointer(PVOID Object, ULONG Attrs, PVOID AccessState, ACCESS_MASK Access,
                               PVOID ObjectType, KPROCESSOR_MODE Mode, HANDLE *Handle)
{
    (void)Attrs; (void)AccessState; (void)Access; (void)ObjectType; (void)Mode;
    *Handle = Object;
    return STATUS_SUCCESS;
}

NTSTATUS ZwSetSecurityObject(HANDLE Handle, ULONG Info, PSECURITY_DESCRIPTOR Sd)
{
    (void)Info;
    PDEVICE_OBJECT dev = (PDEVICE_OBJECT)Handle;
    CHECK(dev != NULL && Sd != NULL && Sd->Dacl != NULL, "valid DACL set on device");
    dev->DaclSetCount++;
    dev->LastDaclProtected = (Sd->Control & SE_DACL_PROTECTED) != 0u;
    dev->LastAceCount = Sd->Dacl->AceCount;
    for (uint32_t i = 0; i < dev->LastAceCount && i < 8u; ++i) {
        memcpy(dev->LastAceSids[i], Sd->Dacl->ShimSids[i], sizeof(dev->LastAceSids[i]));
        dev->LastAceMasks[i] = Sd->Dacl->ShimMasks[i];
    }
    return STATUS_SUCCESS;
}
NTSTATUS ZwWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, const LARGE_INTEGER *Timeout)
{
    (void)Handle; (void)Alertable; (void)Timeout;
    return STATUS_SUCCESS;
}
NTSTATUS ZwClose(HANDLE Handle) { (void)Handle; return STATUS_SUCCESS; }
NTSTATUS ZwCreateFile(HANDLE *FileHandle, ACCESS_MASK Access, POBJECT_ATTRIBUTES Oa,
                      PIO_STATUS_BLOCK Iosb, LARGE_INTEGER *AllocSize, ULONG FileAttrs,
                      ULONG ShareAccess, ULONG Disp, ULONG CreateOpts, PVOID Ea, ULONG EaLen)
{
    (void)FileHandle; (void)Access; (void)Oa; (void)Iosb; (void)AllocSize; (void)FileAttrs;
    (void)ShareAccess; (void)Disp; (void)CreateOpts; (void)Ea; (void)EaLen;
    return STATUS_NOT_FOUND;
}
NTSTATUS ZwQueryInformationFile(HANDLE Handle, PIO_STATUS_BLOCK Iosb, PVOID Info,
                                ULONG Length, FILE_INFORMATION_CLASS Class)
{
    (void)Handle; (void)Iosb; (void)Info; (void)Length; (void)Class;
    return STATUS_NOT_FOUND;
}
NTSTATUS ZwReadFile(HANDLE Handle, HANDLE Event, PVOID Apc, PVOID ApcCtx, PIO_STATUS_BLOCK Iosb,
                    PVOID Buffer, ULONG Length, LARGE_INTEGER *ByteOffset, PULONG Key)
{
    (void)Handle; (void)Event; (void)Apc; (void)ApcCtx; (void)Iosb; (void)Buffer; (void)Length;
    (void)ByteOffset; (void)Key;
    return STATUS_NOT_FOUND;
}

NTSTATUS RtlInitializeSid(PSID Sid, const SID_IDENTIFIER_AUTHORITY *Auth, UCHAR SubCount)
{
    Sid->Revision = 1u;
    Sid->SubAuthorityCount = SubCount;
    Sid->IdentifierAuthority = *Auth;
    return STATUS_SUCCESS;
}
PULONG RtlSubAuthoritySid(PSID Sid, ULONG SubIndex) { return &Sid->SubAuthority[SubIndex]; }
ULONG RtlLengthSid(PSID Sid) { return 8u + 4u * (ULONG)Sid->SubAuthorityCount; }
NTSTATUS RtlCreateAcl(PACL Acl, ULONG AclLength, ULONG AclRevision)
{
    memset(Acl, 0, sizeof(*Acl));
    Acl->AclRevision = (uint8_t)AclRevision;
    Acl->AclSize = (uint16_t)AclLength;
    return STATUS_SUCCESS;
}
NTSTATUS RtlAddAccessAllowedAce(PACL Acl, ULONG AceRevision, ACCESS_MASK Mask, PSID Sid)
{
    (void)AceRevision;
    CHECK(Acl->AceCount < 8u, "ACL ACE capacity");
    uint32_t idx = Acl->AceCount++;
    Acl->ShimSids[idx][0] = Sid->IdentifierAuthority.Value[5];
    Acl->ShimSids[idx][1] = Sid->SubAuthorityCount;
    Acl->ShimSids[idx][2] = (Sid->SubAuthorityCount >= 1u) ? Sid->SubAuthority[0] : 0u;
    Acl->ShimSids[idx][3] = (Sid->SubAuthorityCount >= 2u) ? Sid->SubAuthority[1] : 0u;
    Acl->ShimMasks[idx] = Mask;
    return STATUS_SUCCESS;
}
NTSTATUS RtlCreateSecurityDescriptor(PSECURITY_DESCRIPTOR Sd, ULONG Rev)
{
    memset(Sd, 0, sizeof(*Sd));
    Sd->Revision = (uint8_t)Rev;
    return STATUS_SUCCESS;
}
NTSTATUS RtlSetDaclSecurityDescriptor(PSECURITY_DESCRIPTOR Sd, BOOLEAN Present, PACL Dacl, BOOLEAN Defaulted)
{
    (void)Present; (void)Defaulted;
    Sd->Dacl = Dacl;
    return STATUS_SUCCESS;
}

void SeCaptureSubjectContext(PSECURITY_SUBJECT_CONTEXT Ctx)
{
    Ctx->PrimaryToken = &g_PrimaryToken;
    Ctx->ClientToken = g_UseClientToken ? &g_ClientToken : NULL;
    Ctx->ImpersonationLevel = g_ImpLevel;
}
void SeLockSubjectContext(PSECURITY_SUBJECT_CONTEXT Ctx) { (void)Ctx; }
void SeUnlockSubjectContext(PSECURITY_SUBJECT_CONTEXT Ctx) { (void)Ctx; }
void SeReleaseSubjectContext(PSECURITY_SUBJECT_CONTEXT Ctx) { (void)Ctx; }
BOOLEAN SeTokenIsAdmin(PACCESS_TOKEN Token) { return Token ? Token->IsAdmin : FALSE; }

ULONG DbgPrintEx(ULONG ComponentId, ULONG Level, const char *Format, ...)
{
    (void)ComponentId; (void)Level; (void)Format;
    return 0u;
}

/* KMDF shims */
PVOID ShimWdfGetFileContext(WDFFILEOBJECT FileObject) { return FileObject ? &FileObject->Ctx : NULL; }

NTSTATUS WdfDriverCreate(PDRIVER_OBJECT Drv, PCUNICODE_STRING Reg, PWDF_OBJECT_ATTRIBUTES Attrs,
                         WDF_DRIVER_CONFIG *Cfg, WDFDRIVER *Out)
{
    (void)Drv; (void)Reg; (void)Attrs; (void)Cfg; (void)Out;
    return STATUS_SUCCESS;
}
NTSTATUS WdfDeviceInitAssignName(PWDFDEVICE_INIT Init, PCUNICODE_STRING Name)
{
    (void)Name;
    Init->HasName = 1;
    return STATUS_SUCCESS;
}
void WdfDeviceInitSetDeviceType(PWDFDEVICE_INIT Init, ULONG Type) { (void)Init; (void)Type; }
void WdfDeviceInitSetDeviceClass(PWDFDEVICE_INIT Init, const GUID *Guid) { (void)Init; (void)Guid; }
void WdfDeviceInitSetCharacteristics(PWDFDEVICE_INIT Init, ULONG Chars, BOOLEAN AndOr) { (void)Init; (void)Chars; (void)AndOr; }
void WdfDeviceInitSetIoType(PWDFDEVICE_INIT Init, WDF_DEVICE_IO_TYPE IoType) { (void)Init; (void)IoType; }
NTSTATUS WdfDeviceInitAssignSDDLString(PWDFDEVICE_INIT Init, PCUNICODE_STRING Sddl)
{
    Init->HasSddl = 1;
    size_t n = Sddl->Length / sizeof(WCHAR);
    if (n >= 127u) n = 127u;
    memcpy(Init->Sddl, Sddl->Buffer, n * sizeof(WCHAR));
    Init->Sddl[n] = 0;
    return STATUS_SUCCESS;
}
void WdfDeviceInitSetPnpPowerEventCallbacks(PWDFDEVICE_INIT Init, WDF_PNPPOWER_EVENT_CALLBACKS *Cb) { Init->Pnp = *Cb; }
void WdfDeviceInitSetFileObjectConfig(PWDFDEVICE_INIT Init, WDF_FILEOBJECT_CONFIG *Cfg, PWDF_OBJECT_ATTRIBUTES Attrs)
{
    (void)Attrs;
    Init->FileCfg = *Cfg;
}
void WdfDeviceInitSetIoInCallerContextCallback(PWDFDEVICE_INIT Init, PFN_WDF_IO_IN_CALLER_CONTEXT Cb) { Init->InCallerCtx = Cb; }

NTSTATUS WdfDeviceCreate(PWDFDEVICE_INIT *Init, PWDF_OBJECT_ATTRIBUTES Attrs, WDFDEVICE *Out)
{
    (void)Attrs;
    memset(&g_DevObj, 0, sizeof(g_DevObj));
    g_DevObj.Fdo.Tag = "FDO";
    g_DevObj.Pdo.Tag = "PDO";
    g_DevObj.Pnp = (*Init)->Pnp;
    g_DevObj.FileCfg = (*Init)->FileCfg;
    g_DevObj.InCallerCtx = (*Init)->InCallerCtx;
    *Out = &g_DevObj;
    return STATUS_SUCCESS;
}
PDEVICE_OBJECT WdfDeviceWdmGetDeviceObject(WDFDEVICE Dev) { return &Dev->Fdo; }
PDEVICE_OBJECT WdfDeviceWdmGetPhysicalDevice(WDFDEVICE Dev) { return &Dev->Pdo; }
NTSTATUS WdfDeviceCreateSymbolicLink(WDFDEVICE Dev, PCUNICODE_STRING Link) { (void)Link; Dev->HasSymLink = 1; return STATUS_SUCCESS; }
NTSTATUS WdfDeviceCreateDeviceInterface(WDFDEVICE Dev, const GUID *IfaceGuid, PCUNICODE_STRING RefStr)
{
    (void)RefStr;
    Dev->HasInterface = 1;
    Dev->InterfaceGuid = *IfaceGuid;
    return STATUS_SUCCESS;
}
NTSTATUS WdfIoQueueCreate(WDFDEVICE Dev, WDF_IO_QUEUE_CONFIG *Cfg, PWDF_OBJECT_ATTRIBUTES Attrs, WDFQUEUE *Out)
{
    (void)Attrs; (void)Out;
    Dev->EvtIoctl = Cfg->EvtIoDeviceControl;
    return STATUS_SUCCESS;
}
void WdfRequestGetParameters(WDFREQUEST Req, WDF_REQUEST_PARAMETERS *Out)
{
    Out->Type = Req->Type;
    Out->Parameters.DeviceIoControl.IoControlCode = Req->IoctlCode;
    Out->Parameters.DeviceIoControl.InputBufferLength = Req->InLen;
    Out->Parameters.DeviceIoControl.OutputBufferLength = Req->OutLen;
}
KPROCESSOR_MODE WdfRequestGetRequestorMode(WDFREQUEST Req) { return Req->RequestorMode; }
WDFFILEOBJECT WdfRequestGetFileObject(WDFREQUEST Req) { return Req->FileObj; }
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST Req, size_t MinLen, PVOID *Buf, size_t *Len)
{
    if (!Req->InBuf || Req->InLen < MinLen) return STATUS_BUFFER_TOO_SMALL;
    *Buf = Req->InBuf;
    if (Len) *Len = Req->InLen;
    return STATUS_SUCCESS;
}
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST Req, size_t MinLen, PVOID *Buf, size_t *Len)
{
    if (!Req->OutBuf || Req->OutLen < MinLen) return STATUS_BUFFER_TOO_SMALL;
    *Buf = Req->OutBuf;
    if (Len) *Len = Req->OutLen;
    return STATUS_SUCCESS;
}
NTSTATUS WdfDeviceEnqueueRequest(WDFDEVICE Dev, WDFREQUEST Req)
{
    (void)Dev;
    Req->Enqueued = 1;
    return STATUS_SUCCESS;
}
void WdfRequestComplete(WDFREQUEST Req, NTSTATUS Status)
{
    Req->Completed = 1;
    Req->Status = Status;
    Req->Info = 0;
}
void WdfRequestCompleteWithInformation(WDFREQUEST Req, NTSTATUS Status, ULONG_PTR Info)
{
    Req->Completed = 1;
    Req->Status = Status;
    Req->Info = Info;
}

/* --------------------------------------------------------- Hardware Register Simulation */

static void sim_init_cm3_sram_info(void)
{
    uint32_t *info = &g_Hw.SramRegs[AVDQ_INFO / 4u];
    info[0] = AVDQ_MAGIC;
    info[1] = AVDQ_VERSION;
    info[2] = AVDQ_COUNT;
    info[3] = AVDQ_DESC_BYTES;
    info[4] = g_Avd.ActiveProfile.ExpectedAperture;
    info[5] = AVDQ_RING_OFFSET;
    info[8] = 10u; /* VP limit */
    info[9] = APPLE_AVD_CAP_HEVC | APPLE_AVD_CAP_H264 | APPLE_AVD_CAP_VP9 | APPLE_AVD_CAP_AV1;
    info[10] = 15u; /* FIFO slots */
    info[11] = AVDQ_FEAT_SRAM_RING | AVDQ_FEAT_MULTI_KICK | AVDQ_FEAT_MULTI_VP;
    info[12] = 0x1000u; /* RingOff */
    info[13] = 2048u;   /* RingWords */
    info[14] = 0u;      /* RP */
    info[15] = 0u;      /* WP */

    uint32_t *pool = &g_Hw.SramRegs[AVDQ_POOL_OFFSET / 4u];
    pool[0] = AVDQ_POOL_MAGIC;
    pool[1] = AVDQ_POOL_VERSION;
    pool[2] = 0x00fu; /* HEVC VPs 0..3 */
    pool[3] = 0x0f0u; /* H264 VPs 4..7 */
    pool[4] = 0x100u; /* VP9 VP 8 */
    pool[5] = 0x200u; /* AV1 VP 9 */
    pool[6] = info[9];
    pool[7] = 0u;
}

ULONG ShimReadRegisterUlong(const volatile ULONG *Addr)
{
    uintptr_t a = (uintptr_t)Addr;
    if (a >= (uintptr_t)g_Hw.PmgrRegs && a < (uintptr_t)g_Hw.PmgrRegs + sizeof(g_Hw.PmgrRegs)) {
        return g_Hw.PmgrRegs[(a - (uintptr_t)g_Hw.PmgrRegs) / 4u];
    }
    if (g_Hw.DomainDisabledOrInReset)
        g_Hw.MmioWhileDomainDisabled++;
    if (a >= (uintptr_t)g_Hw.DartRegs && a < (uintptr_t)g_Hw.DartRegs + sizeof(g_Hw.DartRegs)) {
        uint32_t off = (uint32_t)(a - (uintptr_t)g_Hw.DartRegs);
        if (g_Avd.Profile && off + 4u > g_Avd.Profile->DartSize)
            g_Hw.DartOobAccess++;
        return g_Hw.DartRegs[off / 4u];
    }
    if (a >= (uintptr_t)g_Hw.SramRegs && a < (uintptr_t)g_Hw.SramRegs + sizeof(g_Hw.SramRegs)) {
        uint32_t off = (uint32_t)(a - (uintptr_t)g_Hw.SramRegs);
        if (off == AVDQ_INFO_RP && !g_Hw.StallStream) {
            /* CM3 drains SRAM ring immediately unless StallStream is injected. */
            g_Hw.SramRegs[AVDQ_INFO_RP / 4u] = g_Hw.SramRegs[AVDQ_INFO_WP / 4u];
        }
        return g_Hw.SramRegs[off / 4u];
    }
    if (a >= (uintptr_t)g_Hw.MboxRegs && a < (uintptr_t)g_Hw.MboxRegs + sizeof(g_Hw.MboxRegs)) {
        uint32_t off = (uint32_t)(a - (uintptr_t)g_Hw.MboxRegs);
        if (off == AVD_REG_MBOX0_STATUS)
            return g_Hw.WedgeMbox0 ? 0u : AVD_MBOX_STATUS_EMPTY;
        return g_Hw.MboxRegs[off / 4u];
    }
    if (a >= (uintptr_t)g_Hw.CtrlRegs && a < (uintptr_t)g_Hw.CtrlRegs + sizeof(g_Hw.CtrlRegs)) {
        return g_Hw.CtrlRegs[(a - (uintptr_t)g_Hw.CtrlRegs) / 4u];
    }
    if (a >= (uintptr_t)g_Hw.CodeRegs && a < (uintptr_t)g_Hw.CodeRegs + sizeof(g_Hw.CodeRegs)) {
        return g_Hw.CodeRegs[(a - (uintptr_t)g_Hw.CodeRegs) / 4u];
    }
    if (a >= (uintptr_t)g_Hw.WrapCtrlRegs && a < (uintptr_t)g_Hw.WrapCtrlRegs + sizeof(g_Hw.WrapCtrlRegs)) {
        return g_Hw.WrapCtrlRegs[(a - (uintptr_t)g_Hw.WrapCtrlRegs) / 4u];
    }
    if (a >= (uintptr_t)g_Hw.PioDmaRegs && a < (uintptr_t)g_Hw.PioDmaRegs + sizeof(g_Hw.PioDmaRegs)) {
        return g_Hw.PioDmaRegs[(a - (uintptr_t)g_Hw.PioDmaRegs) / 4u];
    }
    CHECK(0, "MMIO read in valid aperture");
    return 0u;
}

void ShimWriteRegisterUlong(volatile ULONG *Addr, ULONG Val)
{
    uintptr_t a = (uintptr_t)Addr;
    if (a >= (uintptr_t)g_Hw.PmgrRegs && a < (uintptr_t)g_Hw.PmgrRegs + sizeof(g_Hw.PmgrRegs)) {
        uint32_t off = (uint32_t)(a - (uintptr_t)g_Hw.PmgrRegs);
        uint32_t target = Val & APPLE_PMGR_PS_TARGET_MASK;
        if ((Val & APPLE_PMGR_RESET) != 0u)
            g_Hw.PmgrResetCount++;
        if (off == g_Avd.ActiveProfile.AvdSysOff) {
            if (g_Hw.FailPmgrReset && (Val & APPLE_PMGR_DEV_DISABLE) != 0u) {
                /* Keep BUSY stuck to simulate quiesce timeout while AVD_SYS is disabled */
                g_Hw.DomainDisabledOrInReset = 1;
                g_Hw.PmgrRegs[off / 4u] = Val | AVD_PMGR_BUSY;
                return;
            }
            if (g_Hw.FailPmgrPowerOn && target == APPLE_PMGR_PS_ACTIVE) {
                /* Leave actual mode OFF (0) so AvdPmgrPowerOn times out */
                g_Hw.DomainDisabledOrInReset = 1;
                g_Hw.PmgrRegs[off / 4u] = (Val & ~APPLE_PMGR_PS_ACTUAL_MASK);
                return;
            }
            if ((Val & (APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET)) != 0u ||
                target != APPLE_PMGR_PS_ACTIVE) {
                g_Hw.DomainDisabledOrInReset = 1;
            } else {
                g_Hw.DomainDisabledOrInReset = 0;
            }
            if (target == APPLE_PMGR_PS_ACTIVE &&
                (Val & (APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET)) == 0u) {
                g_Hw.PmgrPowerOnCount++;
            } else if (target == APPLE_PMGR_PS_PWRGATE) {
                g_Hw.PmgrPowerOffCount++;
            }
        }
        /* Reflect target into actual immediately */
        g_Hw.PmgrRegs[off / 4u] = (Val & ~APPLE_PMGR_PS_ACTUAL_MASK) | (target << APPLE_PMGR_PS_ACTUAL_SHIFT);
        if (off == g_Avd.ActiveProfile.AvdSysOff &&
            (Val & APPLE_PMGR_RESET) != 0u &&
            g_Hw.ProbeDartFlushDuringReset) {
            /* Simulate concurrent IOCTL_AVD_ALLOC_BUF flushing DART while AVD_SYS is in reset. */
            g_Hw.ProbeDartFlushDuringReset = 0;
            ExAcquireFastMutex(&g_Avd.DartLock);
            AvdDartFlushTlbLocked(&g_Avd);
            ExReleaseFastMutex(&g_Avd.DartLock);
        }
        return;
    }
    if (g_Hw.DomainDisabledOrInReset)
        g_Hw.MmioWhileDomainDisabled++;
    if (a >= (uintptr_t)g_Hw.DartRegs && a < (uintptr_t)g_Hw.DartRegs + sizeof(g_Hw.DartRegs)) {
        uint32_t off = (uint32_t)(a - (uintptr_t)g_Hw.DartRegs);
        if (g_Avd.Profile && off + 4u > g_Avd.Profile->DartSize)
            g_Hw.DartOobAccess++;
        if (off == AVD_DART_CTC_FLUSH) {
            g_Hw.DartCtcFlushCount++;
            g_Hw.DartRegs[off / 4u] = 0u; /* completes immediately */
            return;
        }
        if (off == AVD_DART_TLB_CMD) {
            if (Val == AVD_DART_TLB_CMD_FLUSH_UNLOCK) {
                g_Hw.DartFlushUnlockCount++;
                g_Hw.DartRegs[AVD_DART_DIAG_LOCK / 4u] &= ~AVD_DART_DIAG_LOCK_ON_ERR;
            } else if ((Val & AVD_DART_TLB_CMD_V2) != 0u) {
                g_Hw.DartTlbV2FlushCount++;
            }
            g_Hw.DartRegs[off / 4u] = 0u;
            return;
        }
        if (off == AVD_DART_DIAG_LOCK) {
            /* T8110 v2.4 forbids direct writes to DIAG_LOCK; must use FLUSH_UNLOCK 0x400 */
            g_Hw.DartBadDiagLockWrite++;
            return;
        }
        if (off == AVD_DART_V2_EXCEPTION0 ||
            (off >= AVD_DART_V2_ERR_SID_STATUS(0) && off < AVD_DART_V2_ERR_SID_STATUS(32))) {
            /* W1C */
            g_Hw.DartRegs[off / 4u] &= ~Val;
            return;
        }
        if (off == AVD_DART_ERROR) {
            g_Hw.DartRegs[off / 4u] &= ~Val;
            return;
        }
        g_Hw.DartRegs[off / 4u] = Val;
        return;
    }
    if (a >= (uintptr_t)g_Hw.MboxRegs && a < (uintptr_t)g_Hw.MboxRegs + sizeof(g_Hw.MboxRegs)) {
        uint32_t off = (uint32_t)(a - (uintptr_t)g_Hw.MboxRegs);
        g_Hw.MboxRegs[off / 4u] = Val;
        if (off == AVD_REG_RUN_CTRL) {
            if (Val == AVD_RUN_CTRL_RUN && !g_Hw.FailFwBoot) {
                sim_init_cm3_sram_info();
                g_Hw.MboxRegs[AVD_REG_FLAG0_SET / 4u] = 1u;
                g_Hw.MboxRegs[AVD_REG_MBOX1_STATUS / 4u] = AVD_MBOX_STATUS_EMPTY;
            } else if (Val == AVD_RUN_CTRL_STOP) {
                g_Hw.MboxRegs[AVD_REG_FLAG0_SET / 4u] = 0u;
            }
        } else if (off == AVD_REG_MBOX0_SEND) {
            g_Hw.LastMboxSend = Val;
            if (!g_Hw.ForceTimeout) {
                uint32_t descOff = Val - g_Avd.ActiveProfile.ExpectedAperture;
                uint32_t tag = g_Hw.SramRegs[(descOff + D_TAG) / 4u];
                g_Hw.SramRegs[(descOff + D_STATE) / 4u] = AVDQ_STATE_COMPLETE;
                g_Hw.SramRegs[(descOff + D_STATUS) / 4u] = 0u;
                g_Hw.SramRegs[(descOff + D_CTAG) / 4u] = tag;
                g_Hw.MboxRegs[AVD_REG_MBOX1_RETRIEVE / 4u] = AVDQ_NOTIFY | (tag & 0xffffu);
                g_Hw.MboxRegs[AVD_REG_MBOX1_STATUS / 4u] = 0u; /* non-empty */
            }
        } else if (off == AVD_REG_MBOX_IRQ_CLR) {
            g_Hw.MboxRegs[AVD_REG_MBOX1_STATUS / 4u] = AVD_MBOX_STATUS_EMPTY;
        }
        return;
    }
    if (a >= (uintptr_t)g_Hw.SramRegs && a < (uintptr_t)g_Hw.SramRegs + sizeof(g_Hw.SramRegs)) {
        g_Hw.SramRegs[(a - (uintptr_t)g_Hw.SramRegs) / 4u] = Val;
        return;
    }
    if (a >= (uintptr_t)g_Hw.CtrlRegs && a < (uintptr_t)g_Hw.CtrlRegs + sizeof(g_Hw.CtrlRegs)) {
        g_Hw.CtrlRegs[(a - (uintptr_t)g_Hw.CtrlRegs) / 4u] = Val;
        return;
    }
    if (a >= (uintptr_t)g_Hw.CodeRegs && a < (uintptr_t)g_Hw.CodeRegs + sizeof(g_Hw.CodeRegs)) {
        g_Hw.CodeRegs[(a - (uintptr_t)g_Hw.CodeRegs) / 4u] = Val;
        return;
    }
    if (a >= (uintptr_t)g_Hw.WrapCtrlRegs && a < (uintptr_t)g_Hw.WrapCtrlRegs + sizeof(g_Hw.WrapCtrlRegs)) {
        g_Hw.WrapCtrlRegs[(a - (uintptr_t)g_Hw.WrapCtrlRegs) / 4u] = Val;
        return;
    }
    if (a >= (uintptr_t)g_Hw.PioDmaRegs && a < (uintptr_t)g_Hw.PioDmaRegs + sizeof(g_Hw.PioDmaRegs)) {
        g_Hw.PioDmaRegs[(a - (uintptr_t)g_Hw.PioDmaRegs) / 4u] = Val;
        return;
    }
    CHECK(0, "MMIO write in valid aperture");
}

/* --------------------------------------------------------- Test Helpers */

static void setup_driver_ex(uint32_t chipId, uint32_t dartVersion,
                            uint32_t dartVaWidth, uint32_t dartPaWidth)
{
    memset(&g_Hw, 0, sizeof(g_Hw));
    memset(&g_DevInit, 0, sizeof(g_DevInit));
    memset(&g_DevObj, 0, sizeof(g_DevObj));
    memset(g_ContigRecs, 0, sizeof(g_ContigRecs));
    g_NextPhys = 0x10000000ULL;
    g_CurrentProc = &g_ProcA;
    g_ProcA.RefCount = 1; g_ProcA.ExitStatus = STATUS_PENDING;
    g_ProcB.RefCount = 1; g_ProcB.ExitStatus = STATUS_PENDING;
    g_PrimaryToken.IsAdmin = TRUE;
    g_UseClientToken = FALSE;
    g_ImpLevel = SecurityImpersonation;
    g_CurrentIrql = PASSIVE_LEVEL;
    g_HeldCtxLocks = g_HeldHwLocks = g_HeldDartLocks = 0;

    g_Hw.ChipId = chipId;
    g_Hw.DomainDisabledOrInReset = (chipId == 0x8152u) ? 0 : 1;
    g_Hw.DartRegs[AVD_DART_PARAMS1 / 4u] = (14u << 24);
    g_Hw.DartRegs[AVD_DART_PARAMS2 / 4u] = (dartVersion < 0x0300u) ? AVD_DART_PARAMS2_CTC_FLUSH : 0u;
    g_Hw.DartRegs[AVD_DART_PARAMS3 / 4u] =
        ((dartPaWidth & 0x3fu) << 24) | ((dartVaWidth & 0x3fu) << 16) | (dartVersion & 0xffffu);
    g_Hw.DartRegs[AVD_DART_PARAMS4 / 4u] = 16u;
    g_Hw.CtrlRegs[0] = (chipId == 0x8152u) ? 0x40030u : 0x40020u;
    g_Hw.QpcTicks = 24000000ULL;
    g_Hw.InterruptTime = 10000000ULL;

    DRIVER_OBJECT drvObj = { 0 };
    DECLARE_CONST_UNICODE_STRING(regPath, L"\\Registry\\Machine\\AppleAvd");
    CHECK(NT_SUCCESS(DriverEntry(&drvObj, (PUNICODE_STRING)&regPath)), "DriverEntry succeeds");
    CHECK(g_DriverRuntimeNxInit == 1, "DriverEntry calls ExInitializeDriverRuntime(DrvRtPoolNxOptIn)");

    WDFDEVICE dev = NULL;
    CHECK(NT_SUCCESS(AvdEvtDeviceAdd(NULL, &g_DevInit)), "AvdEvtDeviceAdd succeeds");
    dev = g_Avd.WdfDevice;
    CHECK(dev != NULL, "WdfDevice populated");
    CHECK(NT_SUCCESS(AvdEvtDevicePrepareHardware(dev, NULL, NULL)), "PrepareHardware succeeds");
    CHECK(NT_SUCCESS(AvdEvtDeviceD0Entry(dev, WdfPowerDeviceD3Final)), "D0Entry succeeds");
}

static void setup_driver(uint32_t chipId)
{
    /* T8110 v2.4 DART with CTC_FLUSH bit set (Glass#330) */
    setup_driver_ex(chipId, 0x0204u, 36u, 42u);
}

static void teardown_driver(void)
{
    WDFDEVICE dev = g_Avd.WdfDevice;
    if (dev) {
        CHECK(NT_SUCCESS(AvdEvtDeviceD0Exit(dev, WdfPowerDeviceD3Final)), "D0Exit succeeds");
        CHECK(NT_SUCCESS(AvdEvtDeviceReleaseHardware(dev, NULL)), "ReleaseHardware succeeds");
        AvdEvtDeviceCleanup((WDFOBJECT)dev);
    }
    CHECK(g_Hw.ActiveUserMaps == 0, "no leaked user VA mappings at teardown");
    CHECK(g_Hw.ActiveMdls == 0, "no leaked MDLs at teardown");
    CHECK(g_Hw.ActiveContigAllocs == 0, "no leaked contiguous allocations at teardown");
    CHECK(g_Hw.ActivePoolAllocs == 0, "no leaked pool allocations at teardown");
    CHECK(g_Hw.FreeLockOrderViolation == 0, "zero lock-order violations");
    CHECK(g_Hw.NonNxAllocCount == 0, "zero non-NX contiguous allocations");
    CHECK(g_Hw.NonNxUserMapCount == 0, "zero non-NX user mappings");
    CHECK(g_Hw.WrongProcessUnmap == 0, "zero cross-process MmUnmapLockedPages bugchecks");
    CHECK(g_Hw.MmioWhileDomainDisabled == 0, "zero Mbox/DART/Ctrl MMIO while AVD_SYS disabled or in reset");
    CHECK(g_Hw.DartOobAccess == 0, "zero out-of-bounds DART register accesses");
}

static NTSTATUS open_handle(struct _SHIM_WDF_FILEOBJECT *fo)
{
    memset(fo, 0, sizeof(*fo));
    struct _SHIM_WDF_REQUEST req;
    memset(&req, 0, sizeof(req));
    AvdEvtDeviceFileCreate(g_Avd.WdfDevice, &req, fo);
    CHECK(req.Completed, "FileCreate completed");
    return req.Status;
}

static void close_handle(struct _SHIM_WDF_FILEOBJECT *fo)
{
    AvdEvtFileCleanup(fo);
    AvdEvtFileClose(fo);
}

static NTSTATUS send_ioctl(struct _SHIM_WDF_FILEOBJECT *fo, ULONG code,
                           KPROCESSOR_MODE mode, PVOID inBuf, size_t inLen,
                           PVOID outBuf, size_t outLen, ULONG_PTR *outInfo)
{
    struct _SHIM_WDF_REQUEST req;
    memset(&req, 0, sizeof(req));
    req.Type = WdfRequestTypeDeviceControl;
    req.IoctlCode = code;
    req.RequestorMode = mode;
    req.FileObj = fo;
    req.InBuf = inBuf;
    req.InLen = inLen;
    req.OutBuf = outBuf;
    req.OutLen = outLen;

    AvdEvtIoInCallerContext(g_Avd.WdfDevice, &req);
    if (!req.Completed) {
        CHECK(req.Enqueued, "non-completed request enqueued to parallel queue");
        /* Simulate KMDF parallel passive queue potentially running on SYSTEM worker thread! */
        ACCESS_TOKEN savedTok = g_PrimaryToken;
        BOOLEAN savedUseClient = g_UseClientToken;
        g_PrimaryToken.IsAdmin = TRUE;
        g_UseClientToken = FALSE;
        AvdEvtIoDeviceControl(NULL, &req, outLen, inLen, code);
        g_PrimaryToken = savedTok;
        g_UseClientToken = savedUseClient;
    }
    CHECK(req.Completed, "IOCTL request completed");
    if (outInfo) *outInfo = req.Info;
    return req.Status;
}

/* --------------------------------------------------------- Test Cases */

static void verify_lpac_dacl(const DEVICE_OBJECT *d)
{
    CHECK(d->DaclSetCount >= 2, "FM-SM1: LPAC DACL applied in DeviceAdd and PrepareHardware");
    CHECK(d->LastDaclProtected == 1, "FM-SM1: DACL has SE_DACL_PROTECTED");
    CHECK(d->LastAceCount == 5u, "FM-SM1: DACL has 5 ACEs (SY, BA, AU, AC, LPAC)");
    /* SY: auth=5, subcnt=1, sub0=18 */
    CHECK(d->LastAceSids[0][0] == 5u && d->LastAceSids[0][2] == SECURITY_LOCAL_SYSTEM_RID &&
          d->LastAceMasks[0] == FILE_ALL_ACCESS, "FM-SM1: SY FILE_ALL_ACCESS");
    /* BA: auth=5, subcnt=2, sub0=32, sub1=544 */
    CHECK(d->LastAceSids[1][0] == 5u && d->LastAceSids[1][2] == SECURITY_BUILTIN_DOMAIN_RID &&
          d->LastAceSids[1][3] == DOMAIN_ALIAS_RID_ADMINS &&
          d->LastAceMasks[1] == FILE_ALL_ACCESS, "FM-SM1: BA FILE_ALL_ACCESS");
    /* AU: auth=5, subcnt=1, sub0=11 */
    CHECK(d->LastAceSids[2][0] == 5u && d->LastAceSids[2][2] == SECURITY_AUTHENTICATED_USER_RID &&
          d->LastAceMasks[2] == (FILE_GENERIC_READ | FILE_GENERIC_WRITE), "FM-SM1: AU RW");
    /* AC: S-1-15-2-1 */
    CHECK(d->LastAceSids[3][0] == 15u && d->LastAceSids[3][1] == 2u &&
          d->LastAceSids[3][2] == 2u && d->LastAceSids[3][3] == 1u &&
          d->LastAceMasks[3] == (FILE_GENERIC_READ | FILE_GENERIC_WRITE), "FM-SM1: AC S-1-15-2-1 RW");
    /* LPAC: S-1-15-2-2 */
    CHECK(d->LastAceSids[4][0] == 15u && d->LastAceSids[4][1] == 2u &&
          d->LastAceSids[4][2] == 2u && d->LastAceSids[4][3] == 2u &&
          d->LastAceMasks[4] == (FILE_GENERIC_READ | FILE_GENERIC_WRITE), "FM-SM1: LPAC S-1-15-2-2 RW");
}

static void test_fm_sm1_and_sm2_dacl_interface_reset_auth(void)
{
    setup_driver(0x8142u);

    /* FM-SM1: DACL on both FDO and PDO + NULL guard */
    verify_lpac_dacl(&g_DevObj.Fdo);
    verify_lpac_dacl(&g_DevObj.Pdo);
    AvdApplyLpacDeviceDacl(NULL);

    /* FM-SM2: GUID_DEVINTERFACE_APPLE_AVD registered alongside symbolic link */
    CHECK(g_DevObj.HasSymLink == 1, "FM-SM2: \\DosDevices\\AppleAvd registered");
    CHECK(g_DevObj.HasInterface == 1, "FM-SM2: GUID_DEVINTERFACE_APPLE_AVD registered");
    CHECK(memcmp(&g_DevObj.InterfaceGuid, &GUID_DEVINTERFACE_APPLE_AVD, sizeof(GUID)) == 0,
          "FM-SM2: exact GUID_DEVINTERFACE_APPLE_AVD");

    struct _SHIM_WDF_FILEOBJECT h1, h2;
    CHECK(NT_SUCCESS(open_handle(&h1)), "open h1");

    /* Non-admin / AppContainer / LPAC caller MUST be denied IOCTL_AVD_RESET in caller context
     * even though the simulated KMDF parallel queue switches to a SYSTEM worker thread! */
    g_PrimaryToken.IsAdmin = FALSE;
    uint64_t resetsBefore = g_Avd.Resets;
    CHECK(send_ioctl(&h1, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_ACCESS_DENIED,
          "FM-SM1: unprivileged/LPAC caller denied IOCTL_AVD_RESET");
    CHECK(g_Avd.Resets == resetsBefore, "FM-SM1: hardware untouched on denied reset");

    /* Low-impersonation token (SecurityIdentification) with Admin SID MUST be denied */
    g_PrimaryToken.IsAdmin = TRUE;
    g_UseClientToken = TRUE;
    g_ClientToken.IsAdmin = TRUE;
    g_ImpLevel = SecurityIdentification;
    CHECK(send_ioctl(&h1, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_ACCESS_DENIED,
          "FM-SM1: identification-level impersonation denied IOCTL_AVD_RESET");
    g_UseClientToken = FALSE;
    g_ImpLevel = SecurityImpersonation;

    /* Idle 0-buffer handles (simulating DWM/Explorer D3D11/D3D12 pre-open handles!)
     * MUST NOT block elevated admin IOCTL_AVD_RESET, and must not allocate Bufs[] eagerly. */
    struct _SHIM_WDF_FILEOBJECT hIdleDesktop;
    CHECK(NT_SUCCESS(open_handle(&hIdleDesktop)), "open idle desktop handle");
    CHECK(hIdleDesktop.Ctx.Handle->Bufs == NULL,
          "FM-SM3: idle pre-opened handle lazily defers Bufs[] allocation");

    AVD_ALLOC_BUF_IN ain = { .Size = 65536u };
    AVD_ALLOC_BUF_OUT aout1, aout2;
    CHECK(send_ioctl(&h1, IOCTL_AVD_ALLOC_BUF, UserMode, &ain, sizeof(ain),
                     &aout1, sizeof(aout1), NULL) == STATUS_SUCCESS, "alloc on h1");

    /* Elevated Admin reset succeeds while h1 is the sole active DMA client even though
     * hIdleDesktop holds an open 0-buffer handle! */
    CHECK(send_ioctl(&h1, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_SUCCESS,
          "FM-SM1: admin reset succeeds with idle 0-buffer D3D11 desktop handle open");
    CHECK(g_Avd.Resets == resetsBefore + 1u, "FM-SM1: hardware reset incremented");
    resetsBefore = g_Avd.Resets;

    /* Once a 2nd handle (h2) allocates an active DMA buffer, reset MUST get STATUS_DEVICE_BUSY */
    CHECK(NT_SUCCESS(open_handle(&h2)), "open h2");
    CHECK(send_ioctl(&h2, IOCTL_AVD_ALLOC_BUF, UserMode, &ain, sizeof(ain),
                     &aout2, sizeof(aout2), NULL) == STATUS_SUCCESS, "alloc active buf on h2");
    CHECK(send_ioctl(&h1, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_DEVICE_BUSY,
          "FM-SM1: admin reset rejected with STATUS_DEVICE_BUSY while peer holds active DMA buffer");
    CHECK(send_ioctl(&hIdleDesktop, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_DEVICE_BUSY,
          "FM-SM1: 0-buffer admin handle also blocked when any peer holds active DMA buffers");
    CHECK(g_Avd.Resets == resetsBefore, "FM-SM1: hardware untouched while active peer exists");

    /* Close h2 (AvdEvtFileCleanup synchronously drains h2's buffers and decrements DartBufCount) ->
     * admin reset on h1 succeeds even with hIdleDesktop still open! */
    AvdEvtFileCleanup(&h2);
    CHECK(g_Avd.OpenHandleCount == 2, "FM-SM1: EvtFileCleanup synchronously decrements OpenHandleCount");
    CHECK(send_ioctl(&h1, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_SUCCESS,
          "FM-SM1: admin reset succeeds once active peer closes (idle peer still open)");
    CHECK(g_Avd.Resets == resetsBefore + 1u, "FM-SM1: hardware reset incremented");
    AvdEvtFileClose(&h2);
    close_handle(&hIdleDesktop);
    close_handle(&h1);

    teardown_driver();
}

static void test_fm_sm3_caps_and_iova_coalescing(void)
{
    setup_driver(0x8142u);

    /* Handle cap = AVD_MAX_OPEN_HANDLES (256) */
    struct _SHIM_WDF_FILEOBJECT handles[AVD_MAX_OPEN_HANDLES + 1u];
    for (uint32_t i = 0; i < AVD_MAX_OPEN_HANDLES; ++i)
        CHECK(NT_SUCCESS(open_handle(&handles[i])), "FM-SM3: open handle within cap");
    CHECK(open_handle(&handles[AVD_MAX_OPEN_HANDLES]) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM3: handle beyond AVD_MAX_OPEN_HANDLES rejected");
    close_handle(&handles[AVD_MAX_OPEN_HANDLES - 1u]);
    CHECK(NT_SUCCESS(open_handle(&handles[AVD_MAX_OPEN_HANDLES - 1u])),
          "FM-SM3: handle slot reused after close");
    for (uint32_t i = 0; i < AVD_MAX_OPEN_HANDLES; ++i)
        close_handle(&handles[i]);
    CHECK(g_Avd.OpenHandleCount == 0, "FM-SM3: OpenHandleCount returns to 0");

    /* FM-SM3 / FM-SM10: 4K 10-bit 16-slot single-handle allocation (>256 MiB, <=1024 MiB),
     * exact per-handle 1024 MiB cap, exact global 2048 MiB cap, and DART L2 / IOVA scaling */
    uint64_t arenaBefore = g_Avd.FreeSpans[0].Size;
    CHECK(g_Avd.IovaArenaSize >= (uint64_t)AVD_INST_FIFO_BYTES + AVD_MAX_DMA_BYTES_GLOBAL,
          "FM-SM10: DART IOVA arena covers internal FIFO + full 2048 MiB global quota");
    CHECK(g_Avd.FreeSpanCount == 1u && arenaBefore >= AVD_MAX_DMA_BYTES_GLOBAL,
          "FM-SM10: free IOVA after 12 MiB FIFO covers full 2048 MiB global quota");

    struct _SHIM_WDF_FILEOBJECT h[3];
    for (int i = 0; i < 3; ++i)
        CHECK(NT_SUCCESS(open_handle(&h[i])), "open cap test handle");

    AVD_ALLOC_BUF_IN slot4k10 = { .Size = 52ULL * 1024ULL * 1024ULL };
    AVD_ALLOC_BUF_IN chunk64m = { .Size = 64ULL * 1024ULL * 1024ULL };
    AVD_ALLOC_BUF_IN tiny = { .Size = 16384u };
    AVD_ALLOC_BUF_OUT aout;
    AVD_ALLOC_BUF_OUT tracked[35];
    uint32_t trackedCount = 0u;

    AVD_ALLOC_BUF_IN probe = { .Size = 1024 * 1024 };
    g_Hw.BreakNextPageRun = 1;
    CHECK(!NT_SUCCESS(send_ioctl(&h[0], IOCTL_AVD_ALLOC_BUF, UserMode, &probe, sizeof(probe),
                                 &aout, sizeof(aout), NULL)), "reject a split DART page");
    CHECK(g_Hw.ActivePageLists == 0 && g_Avd.TotalUserDmaBytes == 0 &&
          g_Avd.FreeSpans[0].Size == arenaBefore, "release broken page list, quota and IOVA");
    g_Hw.FailNextPageList = 1; /* First large surface falls back to the old allocator. */
    /* 16 x 52 MiB = 832 MiB (full 4K 10-bit P010 16-slot DPB > 256 MiB, <= 1024 MiB) on h[0] */
    for (int s = 0; s < 16; ++s) {
        CHECK(send_ioctl(&h[0], IOCTL_AVD_ALLOC_BUF, UserMode, &slot4k10, sizeof(slot4k10),
                         &aout, sizeof(aout), NULL) == STATUS_SUCCESS,
              "FM-SM3: 4K 10-bit 16-slot DPB allocation succeeds on a single handle");
        tracked[trackedCount++] = aout;
    }
    CHECK(g_Hw.ActivePageLists == 15, "one contiguous fallback and 15 scattered surfaces");
    CHECK(h[0].Ctx.Handle->AllocatedBytes == 832ULL * 1024ULL * 1024ULL,
          "FM-SM3: single handle holds 832 MiB (16x 52 MiB 4K 10-bit slots)");

    /* Top up h[0] by 3 x 64 MiB = 192 MiB -> exactly 1024 MiB (AVD_MAX_DMA_BYTES_PER_HANDLE) */
    for (int b = 0; b < 3; ++b) {
        CHECK(send_ioctl(&h[0], IOCTL_AVD_ALLOC_BUF, UserMode, &chunk64m, sizeof(chunk64m),
                         &aout, sizeof(aout), NULL) == STATUS_SUCCESS,
              "FM-SM3: alloc up to 1024 MiB per-handle cap");
        tracked[trackedCount++] = aout;
    }
    CHECK(h[0].Ctx.Handle->AllocatedBytes == AVD_MAX_DMA_BYTES_PER_HANDLE,
          "FM-SM3: per-handle 1024 MiB reached cleanly");
    CHECK(send_ioctl(&h[0], IOCTL_AVD_ALLOC_BUF, UserMode, &tiny, sizeof(tiny),
                     &aout, sizeof(aout), NULL) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM3: >1024 MiB per-handle fails closed");

    /* Fill h[1] with 16 x 64 MiB = 1024 MiB -> exactly 2048 MiB (AVD_MAX_DMA_BYTES_GLOBAL) */
    for (int b = 0; b < 16; ++b) {
        CHECK(send_ioctl(&h[1], IOCTL_AVD_ALLOC_BUF, UserMode, &chunk64m, sizeof(chunk64m),
                         &aout, sizeof(aout), NULL) == STATUS_SUCCESS,
              "FM-SM3: 2nd handle alloc up to 2048 MiB global cap");
        tracked[trackedCount++] = aout;
    }
    CHECK(h[1].Ctx.Handle->AllocatedBytes == AVD_MAX_DMA_BYTES_PER_HANDLE,
          "FM-SM3: 2nd handle reached 1024 MiB");
    CHECK(g_Avd.TotalUserDmaBytes == AVD_MAX_DMA_BYTES_GLOBAL,
          "FM-SM3: global 2048 MiB reached cleanly");

    /* Both h[1] and a fresh 3rd handle h[2] MUST fail closed beyond 2048 MiB global cap */
    CHECK(send_ioctl(&h[1], IOCTL_AVD_ALLOC_BUF, UserMode, &tiny, sizeof(tiny),
                     &aout, sizeof(aout), NULL) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM3: 2nd handle blocked beyond 1024 MiB per-handle / 2048 MiB global cap");
    CHECK(send_ioctl(&h[2], IOCTL_AVD_ALLOC_BUF, UserMode, &tiny, sizeof(tiny),
                     &aout, sizeof(aout), NULL) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM3: 3rd handle blocked beyond 2048 MiB global cap");

    /* FM-SM10: verify DART L2 tables and leaf PTEs cover the entire 2048 MiB allocation cleanly */
    uint32_t l2Count = 0u;
    ExAcquireFastMutex(&g_Avd.DartLock);
    for (AVD_PT_NODE *n = g_Avd.PtNodes; n != NULL; n = n->Next) {
        if (n->Level == 2u)
            l2Count++;
    }
    CHECK(l2Count >= 64u, "FM-SM10: >= 64 L2 tables (32 MiB each) allocated across 2048 MiB quota");
    uint64_t arenaBase = g_Avd.ActiveProfile.IovaBase;
    uint64_t arenaEnd = arenaBase + g_Avd.IovaArenaSize;
    for (uint32_t i = 0; i < trackedCount; ++i) {
        uint64_t startIova = tracked[i].Iova;
        uint64_t lastIova = tracked[i].Iova + tracked[i].Size - AVD_DART_PAGE_SIZE;
        CHECK(startIova >= arenaBase && tracked[i].Iova + tracked[i].Size <= arenaEnd,
              "FM-SM10: buffer IOVA lies within [IovaBase, IovaBase + IovaArenaSize)");
        volatile uint64_t *l2Start = NULL;
        volatile uint64_t *l2Last = NULL;
        CHECK(NT_SUCCESS(AvdDartGetLeafTableLocked(&g_Avd, startIova, FALSE, &l2Start)) &&
              ntasi_dart_pte_is_valid(l2Start[(startIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu]),
              "FM-SM10: first page leaf PTE valid across full 2 GiB quota");
        CHECK(NT_SUCCESS(AvdDartGetLeafTableLocked(&g_Avd, lastIova, FALSE, &l2Last)) &&
              ntasi_dart_pte_is_valid(l2Last[(lastIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu]),
              "FM-SM10: last page leaf PTE valid across full 2 GiB quota");
    }
    ExReleaseFastMutex(&g_Avd.DartLock);

    for (int i = 0; i < 3; ++i)
        close_handle(&h[i]);
    CHECK(g_Avd.TotalUserDmaBytes == 0ULL && g_Avd.TotalUserDmaBufs == 0u,
          "FM-SM3: all DMA counters zeroed after close");
    CHECK(g_Avd.FreeSpanCount == 1u && g_Avd.FreeSpans[0].Size == arenaBefore,
          "FM-SM10: full 2048 MiB IOVA space coalesced cleanly with zero leak");

    /* Global 1024 buffer cap + checkerboard fragmentation (>512 disjoint free spans) */
    struct _SHIM_WDF_FILEOBJECT fh[5];
    uint64_t allIds[AVD_MAX_BUFS_GLOBAL];
    int allOwners[AVD_MAX_BUFS_GLOBAL];
    for (int i = 0; i < 5; ++i)
        CHECK(NT_SUCCESS(open_handle(&fh[i])), "open checkerboard handle");

    uint64_t freeBefore = g_Avd.FreeSpans[0].Size;
    CHECK(g_Avd.FreeSpanCount == 1u, "FM-SM3: single coalesced free span before checkerboard");

    uint32_t total = 0u;
    for (uint32_t i = 0; i < AVD_MAX_BUFS_GLOBAL; ++i) {
        int hi = (int)(i % 5u);
        CHECK(send_ioctl(&fh[hi], IOCTL_AVD_ALLOC_BUF, UserMode, &tiny, sizeof(tiny),
                         &aout, sizeof(aout), NULL) == STATUS_SUCCESS,
              "FM-SM3: alloc within 1024 global buffer cap");
        allIds[i] = aout.Handle;
        allOwners[i] = hi;
        total++;
    }
    CHECK(total == AVD_MAX_BUFS_GLOBAL && g_Avd.TotalUserDmaBufs == AVD_MAX_BUFS_GLOBAL,
          "FM-SM3: reached 1024 global buffers");
    CHECK(send_ioctl(&fh[0], IOCTL_AVD_ALLOC_BUF, UserMode, &tiny, sizeof(tiny),
                     &aout, sizeof(aout), NULL) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM3: 1025th global buffer rejected");

    /* Free every globally even-indexed buffer -> creates 513 disjoint free spans! */
    uint32_t peakSpans = 0u;
    for (uint32_t i = 0; i < AVD_MAX_BUFS_GLOBAL; i += 2u) {
        AVD_FREE_BUF_IN fin = { .Handle = allIds[i] };
        CHECK(send_ioctl(&fh[allOwners[i]], IOCTL_AVD_FREE_BUF, UserMode, &fin, sizeof(fin),
                         NULL, 0, NULL) == STATUS_SUCCESS, "FM-SM3: free even buffer");
        if (g_Avd.FreeSpanCount > peakSpans)
            peakSpans = g_Avd.FreeSpanCount;
    }
    CHECK(peakSpans == 513u && peakSpans < AVD_MAX_IOVA_SPANS,
          "FM-SM3: survived 513 disjoint checkerboard spans without overflow");

    for (int hi = 0; hi < 5; ++hi)
        close_handle(&fh[hi]);

    CHECK(g_Avd.FreeSpanCount == 1u && g_Avd.FreeSpans[0].Size == freeBefore,
          "FM-SM3: 100% of IOVA space coalesced back with zero leaked bytes");

    teardown_driver();
}

static void test_fm_sm4_sm5_sm6_sm7_userva_process_hwgen_hvci(void)
{
    setup_driver(0x8142u);

    struct _SHIM_WDF_FILEOBJECT h1;
    CHECK(NT_SUCCESS(open_handle(&h1)), "open h1 in ProcA");

    /* FM-SM5: KernelMode ALLOC_BUF / FREE_BUF rejected */
    AVD_ALLOC_BUF_IN ain = { .Size = 65536u };
    AVD_ALLOC_BUF_OUT aout;
    CHECK(send_ioctl(&h1, IOCTL_AVD_ALLOC_BUF, KernelMode, &ain, sizeof(ain),
                     &aout, sizeof(aout), NULL) == STATUS_ACCESS_DENIED,
          "FM-SM5: KernelMode ALLOC_BUF denied");

    /* Normal UserMode alloc in ProcA (also exercise fallback chunked path once!) */
    g_Hw.FailNextContigAlloc = 1;
    CHECK(send_ioctl(&h1, IOCTL_AVD_ALLOC_BUF, UserMode, &ain, sizeof(ain),
                     &aout, sizeof(aout), NULL) == STATUS_SUCCESS,
          "FM-SM7: chunked fallback alloc succeeds with NX pages + MdlMappingNoExecute");
    CHECK(g_Hw.ActiveUserMaps == 1, "one user map active");

    /* Cross-process (ProcB) ALLOC_BUF and FREE_BUF on ProcA's handle MUST be denied */
    g_CurrentProc = &g_ProcB;
    CHECK(send_ioctl(&h1, IOCTL_AVD_ALLOC_BUF, UserMode, &ain, sizeof(ain),
                     &aout, sizeof(aout), NULL) == STATUS_ACCESS_DENIED,
          "FM-SM5: cross-process ALLOC_BUF denied");
    AVD_FREE_BUF_IN fin = { .Handle = aout.Handle };
    CHECK(send_ioctl(&h1, IOCTL_AVD_FREE_BUF, UserMode, &fin, sizeof(fin),
                     NULL, 0, NULL) == STATUS_ACCESS_DENIED,
          "FM-SM5: cross-process FREE_BUF denied");

    /* Duplicated handle closes last in ProcB while ProcA is still alive -> KeStackAttachProcess unmap */
    AvdEvtFileCleanup(&h1);
    CHECK(g_Hw.StackAttachCount == 1 && g_Hw.StackDetachCount == 1,
          "FM-SM5: cross-process cleanup attached to OwnerProcess to unmap UserVa");
    CHECK(g_Hw.ActiveUserMaps == 0 && g_Hw.WrongProcessUnmap == 0,
          "FM-SM5: UserVa cleanly unmapped in OwnerProcess");

    /* After EvtFileCleanup (Closing == TRUE), concurrent ALLOC_BUF & SUBMIT fail with STATUS_FILE_CLOSED */
    g_CurrentProc = &g_ProcA;
    CHECK(send_ioctl(&h1, IOCTL_AVD_ALLOC_BUF, UserMode, &ain, sizeof(ain),
                     &aout, sizeof(aout), NULL) == STATUS_FILE_CLOSED,
          "FM-SM5: post-cleanup ALLOC_BUF rejected with STATUS_FILE_CLOSED");
    AVD_SUBMIT_IN sin = { .Codec = APPLE_AVD_CODEC_H264, .ProgWords = 1u, .PpKicks = 1u, .Words = { 0x2b000400u } };
    AVD_SUBMIT_OUT sout;
    CHECK(send_ioctl(&h1, IOCTL_AVD_SUBMIT, UserMode, &sin, sizeof(sin),
                     &sout, sizeof(sout), NULL) == STATUS_FILE_CLOSED,
          "FM-SM5: post-cleanup SUBMIT rejected with STATUS_FILE_CLOSED");
    AvdEvtFileClose(&h1);

    /* FM-SM4: Free while idle-powered-off must NOT wake hardware */
    struct _SHIM_WDF_FILEOBJECT hIdle;
    CHECK(NT_SUCCESS(open_handle(&hIdle)), "open hIdle");
    CHECK(send_ioctl(&hIdle, IOCTL_AVD_ALLOC_BUF, UserMode, &ain, sizeof(ain),
                     &aout, sizeof(aout), NULL) == STATUS_SUCCESS, "alloc before idle");
    ExAcquireFastMutex(&g_Avd.HwLock);
    AvdPowerDownLocked(&g_Avd);
    ExReleaseFastMutex(&g_Avd.HwLock);
    CHECK(g_Avd.ColdSuspended && !g_Avd.Powered && !g_Avd.DomainOn && g_Avd.Ready,
          "FM-SM4: decoder idle-powered-off");
    int powerOnsBefore = g_Hw.PmgrPowerOnCount;
    AVD_CAPS_OUT caps;
    CHECK(send_ioctl(&hIdle, IOCTL_AVD_GET_CAPS, UserMode, NULL, 0, &caps, sizeof(caps), NULL) == STATUS_SUCCESS,
          "FM-SM8: GET_CAPS succeeds while idle");
    AVD_ALLOC_BUF_OUT aout2;
    CHECK(send_ioctl(&hIdle, IOCTL_AVD_ALLOC_BUF, UserMode, &ain, sizeof(ain),
                     &aout2, sizeof(aout2), NULL) == STATUS_SUCCESS, "FM-SM8: ALLOC_BUF succeeds while idle");
    fin.Handle = aout.Handle;
    int hwLockSyncBefore = g_Hw.FreeHwLockObserved;
    CHECK(send_ioctl(&hIdle, IOCTL_AVD_FREE_BUF, UserMode, &fin, sizeof(fin),
                     NULL, 0, NULL) == STATUS_SUCCESS, "FM-SM4: FREE_BUF succeeds while idle");
    CHECK(g_Hw.FreeHwLockObserved == hwLockSyncBefore + 1,
          "FM-SM4: FREE_BUF synchronized HwLock -> DartLock before DART unmap & IOVA recycle");
    CHECK(g_Hw.PmgrPowerOnCount == powerOnsBefore && !g_Avd.Powered && !g_Avd.DomainOn,
          "FM-SM4/SM8: GET_CAPS + ALLOC_BUF + FREE_BUF never woke idle decoder");
    close_handle(&hIdle);

    /* FM-SM6: Cross-generation HwGen safety across ReleaseHardware -> PrepareHardware */
    struct _SHIM_WDF_FILEOBJECT hOld, hNew;
    CHECK(NT_SUCCESS(open_handle(&hOld)), "open Gen-1 handle");
    CHECK(send_ioctl(&hOld, IOCTL_AVD_ALLOC_BUF, UserMode, &ain, sizeof(ain),
                     &aout, sizeof(aout), NULL) == STATUS_SUCCESS, "alloc Gen-1 buf");
    uint64_t gen1Iova = aout.Iova;
    uint64_t gen1Id = g_Avd.HwGen;

    /* Simulate PnP ReleaseHardware -> PrepareHardware (Gen 2) while hOld is still open */
    CHECK(NT_SUCCESS(AvdEvtDeviceD0Exit(g_Avd.WdfDevice, WdfPowerDeviceD3Final)), "D0Exit Gen-1");
    CHECK(NT_SUCCESS(AvdEvtDeviceReleaseHardware(g_Avd.WdfDevice, NULL)), "ReleaseHardware Gen-1");
    CHECK(NT_SUCCESS(AvdEvtDevicePrepareHardware(g_Avd.WdfDevice, NULL, NULL)), "PrepareHardware Gen-2");
    CHECK(NT_SUCCESS(AvdEvtDeviceD0Entry(g_Avd.WdfDevice, WdfPowerDeviceD3Final)), "D0Entry Gen-2");
    CHECK(g_Avd.HwGen == gen1Id + 1u, "FM-SM6: HwGen incremented across PrepareHardware");

    CHECK(NT_SUCCESS(open_handle(&hNew)), "open Gen-2 handle");
    CHECK(send_ioctl(&hNew, IOCTL_AVD_ALLOC_BUF, UserMode, &ain, sizeof(ain),
                     &aout2, sizeof(aout2), NULL) == STATUS_SUCCESS, "alloc Gen-2 buf");
    CHECK(aout2.Iova == gen1Iova, "FM-SM6: Gen-2 reused same starting IOVA");
    uint64_t gen2BytesBefore = g_Avd.TotalUserDmaBytes;
    uint32_t gen2BufsBefore = g_Avd.TotalUserDmaBufs;

    /* Closing stale Gen-1 handle MUST NOT corrupt Gen-2 DART/IOVA/quota! */
    close_handle(&hOld);
    CHECK(g_Avd.TotalUserDmaBytes == gen2BytesBefore && g_Avd.TotalUserDmaBufs == gen2BufsBefore,
          "FM-SM6: closing stale Gen-1 handle preserved Gen-2 DMA counters");
    volatile uint64_t *l2 = NULL;
    ExAcquireFastMutex(&g_Avd.DartLock);
    CHECK(NT_SUCCESS(AvdDartGetLeafTableLocked(&g_Avd, aout2.Iova, FALSE, &l2)) &&
          l2[(aout2.Iova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] != 0ULL,
          "FM-SM6: Gen-2 DART PTE still intact after stale Gen-1 handle closed");
    ExReleaseFastMutex(&g_Avd.DartLock);
    close_handle(&hNew);

    teardown_driver();
}

static void test_fm_sm7_sm8_sm9_idle_recovery_dart_unlock(void)
{
    /* Part A: T8142 (M5) rapid wakeup, stream yield, failed reset recovery, wedged MBOX0, DART FLUSH_UNLOCK */
    setup_driver(0x8142u);

    /* FM-SM9: Verify Glass#330 CTC flush + v2 TLB flush occurred during DART init */
    CHECK(g_Avd.DartHasCtcFlush == TRUE && g_Hw.DartCtcFlushCount > 0 && g_Hw.DartTlbV2FlushCount > 0,
          "FM-SM9: T8110 v2.4 DartHasCtcFlush and v2 TLB flush preserved");

    /* FM-SM9: Multi-SID fault ack + EXCEPTION0 W1C + DIAG_LOCK -> FLUSH_UNLOCK (0x400, no bit 15) */
    g_Hw.DartRegs[AVD_DART_V2_EXCEPTION0 / 4u] = (1u << 0) | (1u << 2);
    g_Hw.DartRegs[AVD_DART_V2_ERR_SID_STATUS(0) / 4u] = 0x123u;
    g_Hw.DartRegs[AVD_DART_V2_ERR_ADDR_LO(0) / 4u] = 0xdead0000u;
    g_Hw.DartRegs[AVD_DART_V2_ERR_SID_STATUS(2) / 4u] = 0x456u;
    g_Hw.DartRegs[AVD_DART_DIAG_LOCK / 4u] = AVD_DART_DIAG_LOCK_ON_ERR;
    uint32_t dErr = 0u;
    uint64_t dAddr = 0ULL;
    ExAcquireFastMutex(&g_Avd.HwLock);
    AvdDartCaptureFault(&g_Avd, &dErr, &dAddr);
    ExReleaseFastMutex(&g_Avd.HwLock);
    CHECK(dErr != 0u && dAddr == 0xdead0000ULL, "FM-SM9: captured first faulting SID error & address");
    CHECK(g_Hw.DartRegs[AVD_DART_V2_ERR_SID_STATUS(0) / 4u] == 0u &&
          g_Hw.DartRegs[AVD_DART_V2_ERR_SID_STATUS(2) / 4u] == 0u &&
          g_Hw.DartRegs[AVD_DART_V2_EXCEPTION0 / 4u] == 0u,
          "FM-SM9: all pending SID status regs and EXCEPTION0 cleared");
    CHECK(g_Hw.DartFlushUnlockCount == 1 && g_Hw.DartBadDiagLockWrite == 0 &&
          (g_Hw.DartRegs[AVD_DART_DIAG_LOCK / 4u] & AVD_DART_DIAG_LOCK_ON_ERR) == 0u,
          "FM-SM9: FLUSH_UNLOCK (0x400, no bit 15) unlocked DIAG_LOCK without writing DIAG_LOCK");
    /* Second capture must see zero stale faults */
    ExAcquireFastMutex(&g_Avd.HwLock);
    AvdDartCaptureFault(&g_Avd, &dErr, &dAddr);
    ExReleaseFastMutex(&g_Avd.HwLock);
    CHECK(dErr == 0u, "FM-SM9: zero stale fault leaked to next client");

    /* FM-SM9 (review fix #3): Legacy AVD_DART_ERROR + v2 EXCEPTION0 + DIAG_LOCK simultaneous ->
     * must NOT early-return before clearing EXCEPTION0 and issuing FLUSH_UNLOCK! */
    g_Hw.DartRegs[AVD_DART_ERROR / 4u] = AVD_DART_ERROR_FLAG | 0x55u;
    g_Hw.DartRegs[AVD_DART_ERROR_ADDR_LO / 4u] = 0x11110000u;
    g_Hw.DartRegs[AVD_DART_V2_EXCEPTION0 / 4u] = (1u << 1);
    g_Hw.DartRegs[AVD_DART_V2_ERR_SID_STATUS(1) / 4u] = 0x777u;
    g_Hw.DartRegs[AVD_DART_DIAG_LOCK / 4u] = AVD_DART_DIAG_LOCK_ON_ERR;
    int unlocksBefore = g_Hw.DartFlushUnlockCount;
    ExAcquireFastMutex(&g_Avd.HwLock);
    AvdDartCaptureFault(&g_Avd, &dErr, &dAddr);
    ExReleaseFastMutex(&g_Avd.HwLock);
    CHECK(dErr == (AVD_DART_ERROR_FLAG | 0x55u) && dAddr == 0x11110000ULL,
          "FM-SM9: captured legacy DART_ERROR while still draining v2");
    CHECK(g_Hw.DartRegs[AVD_DART_ERROR / 4u] == 0u &&
          g_Hw.DartRegs[AVD_DART_V2_ERR_SID_STATUS(1) / 4u] == 0u &&
          g_Hw.DartRegs[AVD_DART_V2_EXCEPTION0 / 4u] == 0u &&
          g_Hw.DartFlushUnlockCount == unlocksBefore + 1,
          "FM-SM9: v2 EXCEPTION0, SID status, and DIAG_LOCK cleared despite AVD_DART_ERROR");

    /* FM-SM9 (review fix #3): DIAG_LOCK latched with pending == 0 MUST still issue FLUSH_UNLOCK! */
    g_Hw.DartRegs[AVD_DART_V2_EXCEPTION0 / 4u] = 0u;
    g_Hw.DartRegs[AVD_DART_DIAG_LOCK / 4u] = AVD_DART_DIAG_LOCK_ON_ERR;
    unlocksBefore = g_Hw.DartFlushUnlockCount;
    ExAcquireFastMutex(&g_Avd.HwLock);
    AvdDartCaptureFault(&g_Avd, &dErr, &dAddr);
    ExReleaseFastMutex(&g_Avd.HwLock);
    CHECK(dErr == 0u && g_Hw.DartFlushUnlockCount == unlocksBefore + 1 &&
          (g_Hw.DartRegs[AVD_DART_DIAG_LOCK / 4u] & AVD_DART_DIAG_LOCK_ON_ERR) == 0u,
          "FM-SM9: unconditional FLUSH_UNLOCK clears DIAG_LOCK even when EXCEPTION0 == 0");

    /* FM-SM9 (review fix #3): Small DartSize bounds-guard prevents OOB 0x4000+ MMIO */
    uint32_t savedDartSize = g_Avd.ActiveProfile.DartSize;
    g_Avd.ActiveProfile.DartSize = 0x2000u;
    ExAcquireFastMutex(&g_Avd.HwLock);
    AvdDartCaptureFault(&g_Avd, &dErr, &dAddr);
    ExReleaseFastMutex(&g_Avd.HwLock);
    g_Avd.ActiveProfile.DartSize = savedDartSize;
    CHECK(g_Hw.DartOobAccess == 0, "FM-SM9: DartSize guard prevented OOB v2 register access");

    struct _SHIM_WDF_FILEOBJECT h;
    CHECK(NT_SUCCESS(open_handle(&h)), "open submit handle");
    AVD_SUBMIT_IN sin = { .Codec = APPLE_AVD_CODEC_H264, .ProgWords = 1u, .PpKicks = 1u,
                          .TimeoutMs = 99999u, .Words = { 0x2b000400u } };
    AVD_SUBMIT_OUT sout;

    /* Review fix #2: SUBMIT Closing TOCTOU closed by re-check under HwLock + 0-buffer cleanup sync */
    {
        struct _SHIM_WDF_FILEOBJECT hRace;
        CHECK(NT_SUCCESS(open_handle(&hRace)), "open hRace");
        uint64_t decodedBefore = g_Avd.FramesDecoded;
        /* Arm hook so ctx->Closing flips TRUE after line-3224 pre-check, right when HwLock is acquired. */
        g_Hw.CloseCtxOnNextHwLock = hRace.Ctx.Handle;
        CHECK(send_ioctl(&hRace, IOCTL_AVD_SUBMIT, UserMode, &sin, sizeof(sin),
                         &sout, sizeof(sout), NULL) == STATUS_FILE_CLOSED,
              "FM-SM5: SUBMIT re-checking Closing under HwLock closes parallel-dispatch TOCTOU");
        CHECK(g_Avd.FramesDecoded == decodedBefore, "FM-SM5: TOCTOU-rejected SUBMIT never touched hardware");

        /* Also verify closing a 0-buffer handle still synchronizes HwLock once */
        hRace.Ctx.Handle->Closing = FALSE;
        int hwLocksBefore = g_Hw.HwLockAcquireCount;
        close_handle(&hRace);
        CHECK(g_Hw.HwLockAcquireCount >= hwLocksBefore + 1,
              "FM-SM5: 0-buffer AvdDrainHandleBufs synchronizes HwLock to drain/fence SUBMIT");
    }

    /* Review fix #1 + #3: Reset with EXCEPTION0 latched + concurrent DART flush during reset +
     * AvdPmgrResetSafe failure + AvdPmgrPowerOn failure must do ZERO MMIO while AVD_SYS disabled! */
    g_Hw.DartRegs[AVD_DART_V2_EXCEPTION0 / 4u] = (1u << 0);
    g_Hw.DartRegs[AVD_DART_V2_ERR_SID_STATUS(0) / 4u] = 0x99u;
    g_Hw.ProbeDartFlushDuringReset = 1;
    CHECK(send_ioctl(&h, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_SUCCESS,
          "FM-SM8/SM9: reset succeeds while clearing v2 EXCEPTION0 and shielding concurrent DART flush");
    CHECK(g_Hw.DartRegs[AVD_DART_V2_EXCEPTION0 / 4u] == 0u &&
          g_Hw.DartRegs[AVD_DART_V2_ERR_SID_STATUS(0) / 4u] == 0u,
          "FM-SM9: AvdResetAndRebootLocked W1C-cleared AVD_DART_V2_EXCEPTION0");
    CHECK(g_Hw.MmioWhileDomainDisabled == 0 && g_Hw.ProbeDartFlushDuringReset == 0,
          "FM-SM8: zero DART MMIO during AVD_SYS reset when concurrent ALLOC_BUF flushes");

    /* Review fix #1A: AvdPmgrResetSafe failure -> AvdPowerDownLocked MUST do zero Mbox/DART MMIO */
    g_Hw.FailPmgrReset = 1;
    CHECK(send_ioctl(&h, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_IO_TIMEOUT,
          "FM-SM8: AvdPmgrResetSafe timeout propagates cleanly");
    CHECK(!g_Avd.Powered && !g_Avd.Ready && g_Avd.ColdSuspended && g_Hw.MmioWhileDomainDisabled == 0,
          "FM-SM8: AvdPmgrResetSafe failure leaves Powered=FALSE with zero disabled-domain MMIO");
    g_Hw.FailPmgrReset = 0;

    /* Recover from cold suspend, then test Review fix #1B: AvdPmgrPowerOn failure */
    CHECK(send_ioctl(&h, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_SUCCESS,
          "FM-SM8: clean recovery after AvdPmgrResetSafe failure");
    g_Hw.FailPmgrPowerOn = 1;
    CHECK(send_ioctl(&h, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_IO_TIMEOUT,
          "FM-SM8: AvdPmgrPowerOn failure propagates cleanly");
    CHECK(!g_Avd.Powered && !g_Avd.Ready && g_Avd.ColdSuspended && g_Hw.MmioWhileDomainDisabled == 0,
          "FM-SM8: AvdPmgrPowerOn failure leaves Powered=FALSE with zero disabled-domain MMIO");
    g_Hw.FailPmgrPowerOn = 0;
    CHECK(send_ioctl(&h, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_SUCCESS,
          "FM-SM8: clean cold recovery after AvdPmgrPowerOn failure");

    /* Normal decode wakes idle decoder */
    ExAcquireFastMutex(&g_Avd.HwLock);
    AvdPowerDownLocked(&g_Avd);
    ExReleaseFastMutex(&g_Avd.HwLock);
    CHECK(send_ioctl(&h, IOCTL_AVD_SUBMIT, UserMode, &sin, sizeof(sin),
                     &sout, sizeof(sout), NULL) == STATUS_SUCCESS && sout.Status == 0u,
          "FM-SM8: SUBMIT wakes idle decoder and decodes cleanly");
    CHECK(!g_Avd.ColdSuspended && g_Avd.Powered && g_Avd.FramesDecoded == 1u,
          "FM-SM8: decoder active after wakeup");

    /* FM-SM7: AvdQfwStreamWordsLocked yields instead of spinning 1 full second */
    g_Hw.StallStream = 1;
    g_Hw.SramRegs[AVDQ_INFO_RP / 4u] = g_Avd.RingWp - g_Avd.RingWords; /* full ring */
    g_Hw.StallUsTotal = 0ULL;
    g_Hw.DelayCalls = 0;
    uint32_t dummyWord = 0u;
    ExAcquireFastMutex(&g_Avd.HwLock);
    CHECK(AvdQfwStreamWordsLocked(&g_Avd, &dummyWord, 1u) == STATUS_IO_TIMEOUT,
          "FM-SM7: stalled SRAM ring times out cleanly");
    ExReleaseFastMutex(&g_Avd.HwLock);
    CHECK(g_Hw.StallUsTotal <= 3100ULL && g_Hw.DelayCalls > 10,
          "FM-SM7: stream timeout stalled <=3ms then yielded via KeDelayExecutionThread");
    g_Hw.StallStream = 0;

    /* FM-SM8: Wedged MBOX0 triggers reset recovery instead of permanent STATUS_DEVICE_BUSY */
    g_Hw.WedgeMbox0 = 1;
    uint64_t resetsBefore = g_Avd.Resets;
    CHECK(send_ioctl(&h, IOCTL_AVD_SUBMIT, UserMode, &sin, sizeof(sin),
                     &sout, sizeof(sout), NULL) == STATUS_SUCCESS && sout.Status == 2u,
          "FM-SM8: wedged MBOX0 reports Status=2 and recovers via reset");
    CHECK(g_Avd.Resets == resetsBefore + 1u, "FM-SM8: wedged MBOX0 triggered reset");
    g_Hw.WedgeMbox0 = 0;
    CHECK(send_ioctl(&h, IOCTL_AVD_SUBMIT, UserMode, &sin, sizeof(sin),
                     &sout, sizeof(sout), NULL) == STATUS_SUCCESS && sout.Status == 0u,
          "FM-SM8: next frame succeeds immediately after MBOX0 recovery");

    /* FM-SM8: Failed reset powers decoder off (ColdSuspended=TRUE) so rapid 60fps submits recover */
    g_Hw.ForceTimeout = 1;
    g_Hw.FailFwBoot = 1;
    CHECK(send_ioctl(&h, IOCTL_AVD_SUBMIT, UserMode, &sin, sizeof(sin),
                     &sout, sizeof(sout), NULL) == STATUS_SUCCESS && sout.Status == 2u,
          "FM-SM8: timeout + failed reboot returns diagnostics");
    CHECK(!g_Avd.Ready && g_Avd.ColdSuspended && !g_Avd.DomainOn,
          "FM-SM8: failed recovery powered off decoder and set ColdSuspended=TRUE");
    /* Next frame arrives 16ms later (60 fps) with hardware healthy again -> MUST cold-recover! */
    g_Hw.ForceTimeout = 0;
    g_Hw.FailFwBoot = 0;
    g_Hw.InterruptTime += 160000ULL;
    CHECK(send_ioctl(&h, IOCTL_AVD_SUBMIT, UserMode, &sin, sizeof(sin),
                     &sout, sizeof(sout), NULL) == STATUS_SUCCESS && sout.Status == 0u,
          "FM-SM8: 16ms-later 60fps submit cold-recovers instead of livelocking");
    CHECK(g_Avd.Ready && !g_Avd.ColdSuspended, "FM-SM8: decoder back to Ready after cold recovery");

    close_handle(&h);
    teardown_driver();

    /* Part B: T6041 (M4 Max, APPLE_AVD_QUIRK_NO_RECOVERY_RESET) stays parked and never toggles PMGR reset */
    setup_driver(0x6041u);
    CHECK((g_Avd.ActiveProfile.Quirks & APPLE_AVD_QUIRK_NO_RECOVERY_RESET) != 0u,
          "FM-SM8: T6041 carries NO_RECOVERY_RESET");
    CHECK(NT_SUCCESS(open_handle(&h)), "open T6041 handle");
    g_Hw.PmgrResetCount = 0;
    g_Hw.ForceTimeout = 1;
    CHECK(send_ioctl(&h, IOCTL_AVD_SUBMIT, UserMode, &sin, sizeof(sin),
                     &sout, sizeof(sout), NULL) == STATUS_SUCCESS && sout.Status == 2u,
          "FM-SM8: T6041 timeout captured");
    CHECK(g_Avd.PermanentPark == TRUE && !g_Avd.Ready && g_Hw.PmgrResetCount == 0,
          "FM-SM8: T6041 entered PermanentPark with zero PMGR reset toggles");
    g_Hw.ForceTimeout = 0;
    CHECK(send_ioctl(&h, IOCTL_AVD_SUBMIT, UserMode, &sin, sizeof(sin),
                     &sout, sizeof(sout), NULL) == STATUS_IO_DEVICE_ERROR,
          "FM-SM8: T6041 subsequent submit fails closed without touching PMGR");
    CHECK(send_ioctl(&h, IOCTL_AVD_RESET, UserMode, NULL, 0, NULL, 0, NULL) == STATUS_IO_DEVICE_ERROR,
          "FM-SM8: T6041 subsequent admin reset fails closed without touching PMGR");
    CHECK(g_Hw.PmgrResetCount == 0, "FM-SM8: zero PMGR resets on T6041");
    close_handle(&h);
    teardown_driver();
}

static void test_fm_sm10_sm11_gen3_dart_pte_and_iova_bounds(void)
{
    /* Part A: Verify all 9 verified M3-M6 SoC profiles expand IovaSize to support >= 2048 MiB + 12 MiB FIFO */
    static const uint32_t kAllSocs[] = {
        0x8122u, 0x6030u, 0x6031u, 0x6034u, 0x6040u, 0x6041u, 0x8142u, 0x6050u, 0x8152u
    };
    for (size_t i = 0; i < sizeof(kAllSocs) / sizeof(kAllSocs[0]); ++i) {
        const APPLE_AVD_ADT_PROFILE_DESC *desc = AppleAvdAdtLookupProfile(kAllSocs[i]);
        CHECK(desc != NULL, "FM-SM10: verified SoC descriptor exists");
        APPLE_AVD_MMIO_BASES bases;
        AppleAvdAdtInitBasesFromDesc(desc, &bases);
        AVD_SOC_PROFILE prof;
        AvdPopulateProfileFromDesc(desc, &bases, &prof);
        CHECK(prof.IovaSize >= AVD_MIN_IOVA_ARENA_SIZE &&
              prof.IovaSize >= (uint64_t)AVD_INST_FIFO_BYTES + AVD_MAX_DMA_BYTES_GLOBAL,
              "FM-SM10: every M3-M6 SoC profile sizes IOVA arena >= FIFO + 2048 MiB global quota");
        uint32_t minVa = (kAllSocs[i] == 0x8152u) ? 42u : 32u;
        CHECK(prof.IovaBase + prof.IovaSize <= (1ULL << minVa),
              "FM-SM10: every M3-M6 SoC IOVA window fits cleanly inside its hardware DartVaWidth");
    }

    /* Part B: M6 (T8152 dart,gen3, DartVersion=0x0300, 42-bit VA, 42-bit PA, 4-level DART) */
    setup_driver_ex(0x8152u, 0x0300u, 42u, 42u);
    CHECK(g_Avd.DartVersion == 0x0300u && g_Avd.DartFourLevel == TRUE &&
          g_Avd.DartPaLimit == (1ULL << 42) && g_Avd.DartVaWidth == 42u,
          "FM-SM11: T8152 initialized with Gen3 4-level 42-bit PA/VA DART");
    CHECK(g_Avd.IovaArenaSize == AVD_MIN_IOVA_ARENA_SIZE &&
          g_Avd.ActiveProfile.IovaBase == APPLE_AVD_T8152_IOVA_BASE,
          "FM-SM10: T8152 active IOVA arena is 4094 MiB at 1 TiB + 1 MiB");

    /* Verify both AvdDartMapPagesLocked and AvdDartMapContigLocked encode exact
     * ntasi_dart_params_gen3 leaf PTEs right up to the top of 42-bit PA space. */
    ExAcquireFastMutex(&g_Avd.DartLock);
    uint64_t testIova1 = 0ULL;
    uint64_t testIova2 = 0ULL;
    CHECK(NT_SUCCESS(AvdIovaAllocLocked(&g_Avd, 2ULL * AVD_DART_PAGE_SIZE, &testIova1)),
          "FM-SM11: alloc IOVA1 on T8152 Gen3 DART");
    CHECK(NT_SUCCESS(AvdIovaAllocLocked(&g_Avd, 2ULL * AVD_DART_PAGE_SIZE, &testIova2)),
          "FM-SM11: alloc IOVA2 on T8152 Gen3 DART");

    uint64_t hiPages[2] = {
        (1ULL << 42) - 2ULL * AVD_DART_PAGE_SIZE,
        (1ULL << 42) - 1ULL * AVD_DART_PAGE_SIZE
    };
    CHECK(NT_SUCCESS(AvdDartMapPagesLocked(&g_Avd, testIova1, hiPages, 2u)),
          "FM-SM11: AvdDartMapPagesLocked accepts top valid 42-bit PAs on Gen3 DART");

    for (uint32_t i = 0; i < 2u; ++i) {
        uint64_t curIova = testIova1 + ((uint64_t)i << AVD_DART_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        CHECK(NT_SUCCESS(AvdDartGetLeafTableLocked(&g_Avd, curIova, FALSE, &l2)),
              "FM-SM11: locate L2 leaf table on T8152 4-level DART");
        uint64_t actualPte = l2[(curIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu];
        uint64_t expectedPte = 0ULL;
        CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_gen3, hiPages[i], 0ULL, &expectedPte) == NTASI_DART_OK,
              "FM-SM11: reference ntasi_dart_params_gen3 encode succeeds");
        CHECK(actualPte == expectedPte,
              "FM-SM11: AvdDartMapPagesLocked leaf PTE matches ntasi_dart_params_gen3 bit-for-bit");
        CHECK((actualPte & (3ULL << 38)) == 0ULL,
              "FM-SM11: Gen3 PTE bits [39:38] remain zero (42-bit PA mask GENMASK(37,10))");
        uint64_t decodedPa = 0ULL;
        CHECK(ntasi_dart_pte_decode(&ntasi_dart_params_gen3, actualPte, &decodedPa) == NTASI_DART_OK &&
              decodedPa == hiPages[i],
              "FM-SM11: Gen3 PTE decodes back to exact 42-bit PA");
    }

    CHECK(NT_SUCCESS(AvdDartMapContigLocked(&g_Avd, testIova2, hiPages[0], 2ULL * AVD_DART_PAGE_SIZE)),
          "FM-SM11: AvdDartMapContigLocked accepts top valid 42-bit PA range on Gen3 DART");
    for (uint32_t i = 0; i < 2u; ++i) {
        uint64_t curIova = testIova2 + ((uint64_t)i << AVD_DART_PAGE_SHIFT);
        volatile uint64_t *l2 = NULL;
        CHECK(NT_SUCCESS(AvdDartGetLeafTableLocked(&g_Avd, curIova, FALSE, &l2)),
              "FM-SM11: locate contig L2 leaf table on T8152");
        uint64_t actualPte = l2[(curIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu];
        uint64_t expectedPte = 0ULL;
        CHECK(ntasi_dart_pte_encode(&ntasi_dart_params_gen3, hiPages[i], 0ULL, &expectedPte) == NTASI_DART_OK,
              "FM-SM11: reference Gen3 contig encode");
        CHECK(actualPte == expectedPte,
              "FM-SM11: AvdDartMapContigLocked leaf PTE matches ntasi_dart_params_gen3 bit-for-bit");
    }
    AvdDartUnmapLocked(&g_Avd, testIova1, 2ULL * AVD_DART_PAGE_SIZE);
    AvdDartUnmapLocked(&g_Avd, testIova2, 2ULL * AVD_DART_PAGE_SIZE);

    /* Reject PA >= 1ULL << 42 on BOTH AvdDartMapPagesLocked and AvdDartMapContigLocked,
     * with complete rollback of earlier pages in the same map call. */
    uint64_t oobPages[2] = { hiPages[1], (1ULL << 42) };
    CHECK(AvdDartMapPagesLocked(&g_Avd, testIova1, oobPages, 2u) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: AvdDartMapPagesLocked rejects PA == 1ULL << 42 with STATUS_INSUFFICIENT_RESOURCES");
    {
        volatile uint64_t *l2 = NULL;
        CHECK(NT_SUCCESS(AvdDartGetLeafTableLocked(&g_Avd, testIova1, FALSE, &l2)) &&
              l2[(testIova1 >> AVD_DART_PAGE_SHIFT) & 0x7ffu] == 0ULL,
              "FM-SM11: AvdDartMapPagesLocked rolled back page 0 PTE when page 1 exceeded 42-bit PA");
    }

    CHECK(AvdDartMapContigLocked(&g_Avd, testIova2, hiPages[1], 2ULL * AVD_DART_PAGE_SIZE) ==
          STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: AvdDartMapContigLocked rejects span crossing 1ULL << 42");
    {
        volatile uint64_t *l2 = NULL;
        CHECK(NT_SUCCESS(AvdDartGetLeafTableLocked(&g_Avd, testIova2, FALSE, &l2)) &&
              l2[(testIova2 >> AVD_DART_PAGE_SHIFT) & 0x7ffu] == 0ULL,
              "FM-SM11: AvdDartMapContigLocked rolled back page 0 PTE when page 1 crossed 1ULL << 42");
    }

    CHECK(AvdDartMapContigLocked(&g_Avd, testIova2, (1ULL << 42), AVD_DART_PAGE_SIZE) ==
          STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: AvdDartMapContigLocked rejects PhysBase == 1ULL << 42");
    CHECK(AvdDartMapContigLocked(&g_Avd, testIova2, 0xFFFFFFFFFFFFC000ULL, 2ULL * AVD_DART_PAGE_SIZE) ==
          STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: AvdDartMapContigLocked rejects uint64 wraparound PhysBase");
    /* Unaligned PA within 16 KiB of limit (phys < DartPaLimit, phys + pageSize > DartPaLimit) */
    uint64_t straddlePa = (1ULL << 42) - 4096ULL;
    CHECK(AvdDartMapPagesLocked(&g_Avd, testIova1, &straddlePa, 1u) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: AvdDartMapPagesLocked rejects phys + pageSize > DartPaLimit");
    CHECK(AvdDartMapContigLocked(&g_Avd, testIova2, straddlePa, AVD_DART_PAGE_SIZE) ==
          STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: AvdDartMapContigLocked rejects phys + pageSize > DartPaLimit");

    /* Prove ntasi_dart_params_gen3 (42-bit) — NOT ntasi_dart_params_t8110 (44-bit) — is selected
     * even if DartPaLimit were hypothetically widened to 1ULL << 44 while DartVersion == 0x0300. */
    uint64_t savedPaLimit = g_Avd.DartPaLimit;
    g_Avd.DartPaLimit = 1ULL << 44;
    uint64_t pa42 = 1ULL << 42;
    CHECK(AvdDartMapPagesLocked(&g_Avd, testIova1, &pa42, 1u) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: Gen3 PTE encoder itself rejects 1ULL << 42 (proving gen3 params, not t8110)");
    CHECK(AvdDartMapContigLocked(&g_Avd, testIova2, pa42, AVD_DART_PAGE_SIZE) ==
          STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: Gen3 contig PTE encoder itself rejects 1ULL << 42 (proving gen3 params, not t8110)");
    g_Avd.DartPaLimit = savedPaLimit;

    /* FM-SM10: Out-of-range IOVA (>= 1ULL << DartVaWidth) and unaligned IOVA fail closed */
    volatile uint64_t *oobL2 = NULL;
    CHECK(AvdDartGetLeafTableLocked(&g_Avd, (1ULL << 42), TRUE, &oobL2) == STATUS_INVALID_ADDRESS,
          "FM-SM10: AvdDartGetLeafTableLocked rejects IOVA == 1ULL << DartVaWidth");
    CHECK(AvdDartGetLeafTableLocked(&g_Avd, testIova1 + 4096ULL, TRUE, &oobL2) == STATUS_INVALID_ADDRESS,
          "FM-SM10: AvdDartGetLeafTableLocked rejects non-16KiB-aligned IOVA");

    /* FM-SM10: Full 2048 MiB IOVA allocation span on T8152 4-level DART (at 1 TiB + 1 MiB) */
    uint64_t hiSpanIova = 0ULL;
    CHECK(NT_SUCCESS(AvdIovaAllocLocked(&g_Avd, AVD_MAX_DMA_BYTES_GLOBAL, &hiSpanIova)),
          "FM-SM10: T8152 allocates full 2048 MiB IOVA span cleanly");
    uint64_t hiSpanLast = hiSpanIova + AVD_MAX_DMA_BYTES_GLOBAL - AVD_DART_PAGE_SIZE;
    CHECK(NT_SUCCESS(AvdDartMapContigLocked(&g_Avd, hiSpanLast, hiPages[1], AVD_DART_PAGE_SIZE)),
          "FM-SM10: T8152 maps leaf PTE at top of 2048 MiB span cleanly");
    AvdDartUnmapLocked(&g_Avd, hiSpanLast, AVD_DART_PAGE_SIZE);
    AvdIovaFreeLocked(&g_Avd, hiSpanIova, AVD_MAX_DMA_BYTES_GLOBAL);

    /* Out-of-arena AvdIovaFreeLocked call is safely ignored */
    uint32_t spansBeforeBadFree = g_Avd.FreeSpanCount;
    AvdIovaFreeLocked(&g_Avd, APPLE_AVD_T8152_IOVA_BASE + g_Avd.IovaArenaSize, AVD_DART_PAGE_SIZE);
    CHECK(g_Avd.FreeSpanCount == spansBeforeBadFree,
          "FM-SM10: AvdIovaFreeLocked ignores out-of-arena IOVA");

    AvdIovaFreeLocked(&g_Avd, testIova1, 2ULL * AVD_DART_PAGE_SIZE);
    AvdIovaFreeLocked(&g_Avd, testIova2, 2ULL * AVD_DART_PAGE_SIZE);
    ExReleaseFastMutex(&g_Avd.DartLock);

    /* End-to-end IOCTL_AVD_ALLOC_BUF PA-limit fail-closed rollback (both contiguous & chunked) */
    g_Avd.Ready = TRUE; /* simulate post-tunable ready state on T8152 */
    struct _SHIM_WDF_FILEOBJECT hG3;
    CHECK(NT_SUCCESS(open_handle(&hG3)), "open T8152 handle");
    AVD_ALLOC_BUF_IN g3In = { .Size = 65536u };
    AVD_ALLOC_BUF_OUT g3Out;
    g_Hw.ForceNextContigPhys = (1ULL << 42);
    CHECK(send_ioctl(&hG3, IOCTL_AVD_ALLOC_BUF, UserMode, &g3In, sizeof(g3In),
                     &g3Out, sizeof(g3Out), NULL) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: IOCTL_AVD_ALLOC_BUF contig path fails closed on PA >= 1ULL << 42");
    CHECK(g_Avd.TotalUserDmaBytes == 0ULL && g_Avd.TotalUserDmaBufs == 0u,
          "FM-SM11: contig OOB PA rolled back global DMA counters completely");

    g_Hw.FailNextContigAlloc = 1;
    g_Hw.ForceNextContigPhys = (1ULL << 42);
    CHECK(send_ioctl(&hG3, IOCTL_AVD_ALLOC_BUF, UserMode, &g3In, sizeof(g3In),
                     &g3Out, sizeof(g3Out), NULL) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: IOCTL_AVD_ALLOC_BUF chunked path fails closed on PA >= 1ULL << 42");
    CHECK(g_Avd.TotalUserDmaBytes == 0ULL && g_Avd.TotalUserDmaBufs == 0u,
          "FM-SM11: chunked OOB PA rolled back global DMA counters completely");
    close_handle(&hG3);
    teardown_driver();

    /* Part C: Narrower T8110 paWidth=36 and vaWidth=32 bounds verification */
    setup_driver_ex(0x8142u, 0x0204u, 32u, 36u);
    CHECK(g_Avd.DartPaLimit == (1ULL << 36) && g_Avd.DartVaWidth == 32u &&
          g_Avd.IovaArenaSize == AVD_MIN_IOVA_ARENA_SIZE,
          "FM-SM10/SM11: 32-bit VA / 36-bit PA T8110 still fits full 4094 MiB IOVA arena");
    ExAcquireFastMutex(&g_Avd.DartLock);
    uint64_t narrowIova = 0ULL;
    CHECK(NT_SUCCESS(AvdIovaAllocLocked(&g_Avd, AVD_DART_PAGE_SIZE, &narrowIova)),
          "alloc IOVA on 36-bit PA T8110");
    uint64_t pa36 = 1ULL << 36;
    CHECK(AvdDartMapPagesLocked(&g_Avd, narrowIova, &pa36, 1u) == STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: T8110 rejects PA >= DartPaLimit (1ULL << 36) even though t8110 mask is 44-bit");
    CHECK(AvdDartMapContigLocked(&g_Avd, narrowIova, pa36, AVD_DART_PAGE_SIZE) ==
          STATUS_INSUFFICIENT_RESOURCES,
          "FM-SM11: T8110 contig rejects PA >= DartPaLimit (1ULL << 36)");
    CHECK(AvdDartGetLeafTableLocked(&g_Avd, (1ULL << 32), TRUE, &oobL2) == STATUS_INVALID_ADDRESS,
          "FM-SM10: 32-bit VA DART rejects IOVA == 4 GiB cleanly without L1 OOB");
    AvdIovaFreeLocked(&g_Avd, narrowIova, AVD_DART_PAGE_SIZE);
    ExReleaseFastMutex(&g_Avd.DartLock);
    teardown_driver();
}

int main(void)
{
    test_fm_sm1_and_sm2_dacl_interface_reset_auth();
    test_fm_sm3_caps_and_iova_coalescing();
    test_fm_sm4_sm5_sm6_sm7_userva_process_hwgen_hvci();
    test_fm_sm7_sm8_sm9_idle_recovery_dart_unlock();
    test_fm_sm10_sm11_gen3_dart_pte_and_iova_bounds();

    printf("AppleAvd kernel interop tests: OK (%d checks)\n", g_checks);
    return 0;
}
