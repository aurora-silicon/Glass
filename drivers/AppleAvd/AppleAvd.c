/* SPDX-License-Identifier: MIT */
/*
 * AppleAvd.sys - Apple Silicon (T6030 / T6031 / T8142 / T8152) Hardware Video Decoder Driver.
 *
 * KMDF 1.33 ACPI/ROOT PnP kernel driver (ACPI\AURAAVD0, ROOT\AURAAVD0) exposing \\.\AppleAvd:
 *   - T6031 (M3 Max) / T8142 (M5): PMGR AVD_SYS, v2 dart-avd, MIT CM3 queue
 *     firmware (AVQ1 ABI 2 + AVM2 multi-VP pools)
 *   - T8152 (M6 / J804 / Kopsia): PMGR2 PSD #50, Gen3 dart-avd (TLBI HVC,
 *     1 TiB IOVA window), direct host-driven Kopsia backend (no CM3 firmware)
 *     with cleanroom external tunable blob (\SystemRoot\System32\drivers\apple-avd-t8152.bin)
 *   - Provides zero-copy cached DMA buffers mapped into both DART IOVA and the
 *     caller's user-mode address space (with process-safe IRP_MJ_CLEANUP)
 *   - Executes hardware decode programs with automatic fault diagnostics and
 *     reset recovery.
 *   - Powers the decoder off (T6030 / T6031 / T8142) once it was idle for AVD_IDLE_OFF_MS
 *
 * Idle power-off and SoC sleep. The hypervisor puts the SoC to sleep only while every guest timer
 * is seconds away, and it does not ask this driver. So a powered decoder must always have a short
 * timer pending. What would break that:
 *   1. The timer becomes coalescable or longer, or is armed after the frame was reported done: the
 *      SoC can sleep under a powered decoder. IdleTimer is a plain KTIMER, armed under HwLock before
 *      the power-on and again before a request completes.
 *   2. "Off" is assumed, not seen. DomainOn clears only once PMGR shows the domain off; until then
 *      the timer is armed again and the power-off is retried.
 *   3. The power-off sleeps for long without a timer. It waits 5 ms once; the rest are bounded polls.
 *   4. The next frame trusts registers or firmware memory from before. ColdSuspended forces the
 *      power-on, the DART set-up and a firmware load.
 *   5. A decoder that failed, or whose driver is unloaded, stays on. Both are powered off as well; a
 *      failed one gets a cold start with the next request.
 */

#include <ntifs.h>
#include <wdmsec.h>
#include <wdf.h>
#include <intrin.h>

#include "ApplePmgrCore.h"
#include "AppleDartCore.h"
#include "AppleAdtWin.h"
#include "AppleAvdAdt.h"
#include "AppleAvdIoctl.h"
#include "AppleAvdTunable.h"
#include "avd_fw_v5_t2.h"
#include "avd_fw_v4_t0.h"

#define AVD_POOL_TAG                  'dvAA'
#define AVD_MAX_FABRIC_PARENTS        4u
/* Power the decoder off this long after its last frame, as Linux does (AVD_AUTOSUSPEND_MS). */
#define AVD_IDLE_OFF_MS               100
#define AVD_IDLE_OFF_TICKS            (10000LL * AVD_IDLE_OFF_MS)

/* T8152 (M6) Gen3 DART TLBI HVC contract. */
#define AVD_J804_TLBI_CALL            0x415644544C420001ULL /* "AVDTLB\0\1" */
#define AVD_J804_TLBI_ACK             0x415644544C424F4BULL /* "AVDTLBOK" */

typedef struct _AVD_SOC_PROFILE {
    uint32_t SocId;
    BOOLEAN UsePmgr2Psd;
    BOOLEAN UseDirectHost;
    uint64_t PmgrBase;
    uint32_t PmgrSize;
    uint32_t PsdOffset;
    uint32_t FabricParentCount;
    uint32_t FabricParentOff[AVD_MAX_FABRIC_PARENTS];
    uint32_t AvdSysOff;
    uint64_t DartBase;
    uint32_t DartSize;
    uint64_t CodeBase;
    uint32_t CodeSize;
    uint64_t SramBase;
    uint32_t SramSize;
    uint64_t MboxBase;
    uint32_t MboxSize;
    uint64_t CtrlBase;
    uint32_t CtrlSize;
    uint64_t WrapCtrlBase;
    uint32_t WrapCtrlSize;
    uint64_t PioDmaBase;
    uint32_t PioDmaSize;
    uint64_t IovaBase;
    uint64_t IovaSize;
    uint32_t ExpectedAperture;
    uint32_t ExpectedHwVersion;
    uint32_t DirectFifoSlots;
    uint32_t DirectVpPool[4];
    const uint32_t *FwWords;
    uint32_t FwWordCount;
    uint32_t Quirks;
} AVD_SOC_PROFILE;

/* Default IOVA window floor: 4094 MiB (4 GiB - 2 MiB).
 * On CM3 SoCs (IovaBase = 1 MiB) this spans [1 MiB, 4 GiB - 1 MiB), fitting
 * inside even a 32-bit DartVaWidth while giving ~2x headroom above
 * AVD_MAX_DMA_BYTES_GLOBAL (2 GiB) + AVD_INST_FIFO_BYTES (12 MiB) against
 * multi-tab fragmentation. On T8152 (IovaBase = 1 TiB + 1 MiB, vaWidth = 42),
 * it spans [1 TiB + 1 MiB, 1 TiB + 4 GiB - 1 MiB) inside one L0 entry. */
#define AVD_IOVA_BASE                 APPLE_AVD_DEFAULT_IOVA_BASE
#define AVD_IOVA_SIZE                 APPLE_AVD_DEFAULT_IOVA_SIZE
#define AVD_MIN_IOVA_ARENA_SIZE       0xFFE00000ULL

static void
AvdPopulateProfileFromDesc(
    _In_ const APPLE_AVD_ADT_PROFILE_DESC *Desc,
    _In_ const APPLE_AVD_MMIO_BASES *Bases,
    _Out_ AVD_SOC_PROFILE *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    Out->SocId = Desc->CanonicalSocId;
    Out->UsePmgr2Psd = Desc->UsePmgr2Psd ? TRUE : FALSE;
    Out->UseDirectHost = Desc->UseDirectHost ? TRUE : FALSE;
    Out->PmgrBase = Bases->PmgrBase;
    Out->PmgrSize = Desc->PmgrSize;
    Out->PsdOffset = Desc->PsdOffset;
    Out->FabricParentCount = Desc->FabricParentCount;
    for (uint32_t i = 0u; i < AVD_MAX_FABRIC_PARENTS; ++i)
        Out->FabricParentOff[i] = Desc->FabricParentOff[i];
    Out->AvdSysOff = Desc->AvdSysOff;
    Out->DartBase = Bases->DartBase;
    Out->DartSize = Desc->DartSize;
    Out->CodeBase = Bases->CodeBase;
    Out->CodeSize = Bases->CodeSize;
    Out->SramBase = Bases->SramBase;
    Out->SramSize = Bases->SramSize;
    Out->MboxBase = Bases->MboxBase;
    Out->MboxSize = Bases->MboxSize;
    Out->CtrlBase = Bases->CtrlBase;
    Out->CtrlSize = Bases->CtrlSize;
    Out->WrapCtrlBase = Bases->WrapCtrlBase;
    Out->WrapCtrlSize = Bases->WrapCtrlSize;
    Out->PioDmaBase = Bases->PioDmaBase;
    Out->PioDmaSize = Bases->PioDmaSize;
    Out->IovaBase = Desc->IovaBase;
    Out->IovaSize = (Desc->IovaSize < AVD_MIN_IOVA_ARENA_SIZE)
        ? AVD_MIN_IOVA_ARENA_SIZE
        : Desc->IovaSize;
    Out->ExpectedAperture = Desc->ExpectedAperture;
    Out->ExpectedHwVersion = Desc->ExpectedHwVersion;
    Out->DirectFifoSlots = Desc->DirectFifoSlots;
    for (uint32_t i = 0u; i < 4u; ++i)
        Out->DirectVpPool[i] = Desc->DirectVpPool[i];
    Out->Quirks = Desc->Quirks;

    switch (Desc->BackendKind) {
    case APPLE_AVD_BACKEND_CM3_V4_T0:
        Out->FwWords = g_AppleAvdFwV4T0;
        Out->FwWordCount = APPLE_AVD_FW_V4_T0_WORDS;
        break;
    case APPLE_AVD_BACKEND_CM3_V5_T2:
        Out->FwWords = g_AppleAvdFwV5T2;
        Out->FwWordCount = APPLE_AVD_FW_V5_T2_WORDS;
        break;
    case APPLE_AVD_BACKEND_KOPSIA_DIR:
    default:
        Out->FwWords = NULL;
        Out->FwWordCount = 0u;
        break;
    }
}

#define AVD_DART_SID_COUNT_USED       3u /* SIDs 0, 1, 2 */

/* PMGR additional bits */
#define AVD_PMGR_PS_RESET             (1u << 29)
#define AVD_PMGR_BUSY                 (1u << 11)

/* T8110 / T8142 DART registers */
#define AVD_DART_PARAMS1              0x0000u
#define AVD_DART_PARAMS2              0x0004u
#define AVD_DART_PARAMS2_CTC_FLUSH    (1u << 4)
#define AVD_DART_PARAMS3              0x0008u
#define AVD_DART_PARAMS4              0x000cu
#define AVD_DART_TLB_CMD              0x0080u
#define AVD_DART_TLB_CMD_BUSY         (1u << 31)
#define AVD_DART_TLB_CMD_V2           (1u << 15)
#define AVD_DART_TLB_CMD_FLUSH_SID    (1u << 8)
#define AVD_DART_TLB_CMD_FLUSH_UNLOCK (4u << 8)
#define AVD_DART_CTC_FLUSH            0x0600u
#define AVD_DART_CTC_FLUSH_BUSY       1u
#define AVD_DART_ERROR                0x0100u
#define AVD_DART_ERROR_FLAG           (1u << 31)
#define AVD_DART_ERROR_ADDR_LO        0x0170u
#define AVD_DART_ERROR_ADDR_HI        0x0174u
#define AVD_DART_PROTECT              0x0200u
#define AVD_DART_DIAG_LOCK            0x0210u
#define AVD_DART_DIAG_LOCK_ON_ERR     (1u << 1)
#define AVD_DART_STREAM_ENABLE        0x0c00u
#define AVD_DART_STREAM_DISABLE       0x0c20u
#define AVD_DART_TCR_BASE             0x1000u
#define AVD_DART_TCR_TRANSLATE        (1u << 0)
#define AVD_DART_TCR_FOUR_LEVEL       (1u << 3)
#define AVD_DART_TTBR_BASE            0x1400u
#define AVD_DART_TTBR_VALID           (1u << 0)
#define AVD_DART_V2_EXCEPTION0        0x4000u
#define AVD_DART_V2_ERR_SID_STATUS(s) (0x4100u + 4u * (s))
#define AVD_DART_V2_ERR_ADDR_LO(s)    (0x4500u + 8u * (s))
#define AVD_DART_V2_ERR_ADDR_HI(s)    (0x4504u + 8u * (s))

#define AVD_DART_PAGE_SHIFT           14u
#define AVD_DART_PAGE_SIZE            16384u
#define AVD_DART_ENTRIES_PER_TABLE    2048u
#define AVD_DART2_PADDR_MASK          0x0000003ffffffc00ULL
#define AVD_DART2_PADDR_SHIFT         4u

/* Multi-client & sandbox resource caps (anti-OOM / anti-IOVA-exhaustion). */
#define AVD_MAX_OPEN_HANDLES          256u
#define AVD_MAX_BUFS_GLOBAL           1024u
#define AVD_MAX_DMA_BYTES_PER_HANDLE  (1024ULL * 1024ULL * 1024ULL)
#define AVD_MAX_DMA_BYTES_GLOBAL      (2048ULL * 1024ULL * 1024ULL)
#define AVD_MAX_SUBMIT_TIMEOUT_MS     5000u

/* Strictly > AVD_MAX_BUFS_GLOBAL + 2 so free-span overflow is impossible. */
#define AVD_MAX_IOVA_SPANS            2048u

/* GUID_DEVINTERFACE_APPLE_AVD: {a8b4f310-6e2d-4c89-9f41-72b3e5d0c194}
 * Registered on the PnP FDO so user-mode Media Foundation clients can use
 * CM_Register_Notification for live driver updates without requiring a reboot. */
static const GUID GUID_DEVINTERFACE_APPLE_AVD = {
    0xa8b4f310, 0x6e2d, 0x4c89, { 0x9f, 0x41, 0x72, 0xb3, 0xe5, 0xd0, 0xc1, 0x94 }
};

/* Internal hardware instruction FIFO size (12 MiB, matching Linux fifo_size()) */
#define AVD_INST_FIFO_BYTES           (12u * 1024u * 1024u)
#define AVD_INST_FIFO_CHUNK_BYTES     (64u * 1024u)
#define AVD_INST_FIFO_NUM_CHUNKS      (AVD_INST_FIFO_BYTES / AVD_INST_FIFO_CHUNK_BYTES)

/* AVD mailbox registers */
#define AVD_REG_RUN_CTRL              0x08u
#define AVD_RUN_CTRL_RUN              (1u << 0)
#define AVD_RUN_CTRL_STOP             ((1u << 1) | (1u << 2) | (1u << 3))
#define AVD_REG_MBOX_IRQ_ENABLE       0x48u
#define AVD_REG_MBOX_IRQ_CLR          0x4cu
#define AVD_MBOX1_NOT_EMPTY           (1u << 3)
#define AVD_REG_MBOX0_STATUS          0x50u
#define AVD_REG_MBOX0_SEND            0x54u
#define AVD_REG_MBOX1_STATUS          0x5cu
#define AVD_REG_MBOX1_RETRIEVE        0x64u
#define AVD_MBOX_ENABLE               (1u << 0)
#define AVD_MBOX_STATUS_EMPTY         (1u << 17)
#define AVD_REG_FLAG0_SET             0x90u
#define AVD_REG_FLAG0_CLR             0x98u

/* AVD v5 / Kopsia (T8122 / T8142 / T8152) ctrl registers */
#define AVD_KOPSIA_VP_PUSH_BASE       0x00cu
#define AVD_KOPSIA_PP_KICK            0x040u
#define AVD_KOPSIA_VP_LIMIT_BASE      0x044u
#define AVD_KOPSIA_VP_LEVEL_BASE      0x07cu
#define AVD_KOPSIA_VP_STATUS_BASE     0x194u
#define AVD_KOPSIA_PP_STATUS          0x1c8u
#define AVD_KOPSIA_STATUS_ABORT       (1u << 0)
#define AVD_KOPSIA_STATUS_ERROR       (1u << 1)
#define AVD_KOPSIA_STATUS_DONE        (1u << 2)
#define AVD_KOPSIA_STATUS_ALL         (AVD_KOPSIA_STATUS_ABORT | AVD_KOPSIA_STATUS_ERROR | AVD_KOPSIA_STATUS_DONE)
#define AVD_V5_VP_CTRL_CM3_IRQ_MASK   0x15cu
#define AVD_V5_PP_CTRL_CM3_IRQ_MASK   0x190u
#define AVD_V5_VP_INSN_FIFO_IOVA_LO   0x1d0u
#define AVD_V5_VP_INSN_FIFO_IOVA_HI   0x20cu
#define AVD_V5_VP_INSN_FIFO_MASK      0x248u
#define AVD_V5_VP_INSN_FIFO_CACH      0x284u
#define AVD_V5_VP_INSN_FIFO_XFER      0x2c0u
#define AVD_VP_CM3_MASK               ((1u << 0) | (1u << 1) | (1u << 2))
#define AVD_PP_CM3_MASK               ((1u << 0) | (1u << 2))

/* AVD queue firmware (AVQ1 ABI 2 + AVM2) */
#define AVDQ_MAGIC                    0x41565131u /* "AVQ1" */
#define AVDQ_VERSION                  2u
#define AVDQ_COUNT                    16u
#define AVDQ_DESC_BYTES               64u
#define AVDQ_RING_OFFSET              0x8000u
#define AVDQ_INFO                     0x7fc0u
#define AVDQ_RING_LIMIT               0x6000u
#define AVDQ_INFO_RP                  (AVDQ_INFO + 0x38u)
#define AVDQ_INFO_WP                  (AVDQ_INFO + 0x3cu)
#define AVDQ_FEAT_SRAM_RING           (1u << 0)
#define AVDQ_FEAT_MULTI_KICK          (1u << 1)
#define AVDQ_FEAT_VP_DONE             (1u << 2)
#define AVDQ_FEAT_MULTI_VP            (1u << 3)
#define AVDQ_POOL_OFFSET              0x7f80u
#define AVDQ_POOL_MAGIC               0x41564d32u /* "AVM2" */
#define AVDQ_POOL_VERSION             1u
#define AVDQ_MAX_VPS                  12u
#define AVDQ_FLAG_SRAM                (1u << 0)
#define AVDQ_STATE_SUBMITTED          1u
#define AVDQ_STATE_COMPLETE           2u
#define AVDQ_NOTIFY_MASK              0xffff0000u
#define AVDQ_NOTIFY                   0x54530000u
#define AVDQ_VP_NOTIFY                0x54540000u
#define AVDQ_MAX_PP_EXTRA             255u

/* Descriptor word offsets */
#define D_MAGIC                       0x00u
#define D_TAG                         0x04u
#define D_CODEC                       0x08u
#define D_VP                          0x0cu
#define D_PROG_LO                     0x10u
#define D_PROG_HI                     0x14u
#define D_WORDS                       0x18u
#define D_KICK                        0x1cu
#define D_STATE                       0x20u
#define D_STATUS                      0x24u
#define D_CTAG                        0x28u
#define D_FLAGS                       0x2cu
#define D_PP_EXTRA                    0x30u
#define D_PP_CONT                     0x34u
#define D_RSVD0                       0x38u
#define D_RSVD1                       0x3cu

/* AVD EXEC opcode constants for revision 4 (T8142) */
#define AVD_OP_EXEC                   0x2b000000u
#define AVD_OP_EXEC_FIFO_MASK(v)      ((v) & 0xfu)
#define AVD_OP_EXEC_FIFO_IDX(v)       (((v) & 0xfu) << 4)
#define AVD_OP_EXEC_FLAG_START_REV4   (1u << 9)

typedef struct _AVD_IOVA_SPAN {
    uint64_t Base;
    uint64_t Size;
} AVD_IOVA_SPAN;

typedef struct _AVD_PT_NODE {
    struct _AVD_PT_NODE *Next;
    uint32_t Level;   /* 1 = L1 (under L0), 2 = L2 (leaf table) */
    uint32_t Key;     /* (l0 << 11) | l1 for L2, l0 for L1 */
    volatile uint64_t *Table;
    uint64_t Phys;
} AVD_PT_NODE;

typedef struct _AVD_USER_BUF {
    uint64_t Handle;
    uint64_t Iova;
    uint64_t Size;
    uint64_t HwGen;
    PVOID UserVa;
    PMDL Mdl;
    PEPROCESS MappedProcess;
    BOOLEAN MdlOwnsPages; /* MmAllocatePagesForMdlEx instead of IoAllocateMdl */
    /* Contiguous path */
    PVOID ContigAlloc;
    SIZE_T ContigAllocSize;
    /* Fallback chunked 16 KiB path */
    PVOID *Chunks;
    ULONG ChunkCount;
} AVD_USER_BUF;

typedef struct _AVD_HANDLE_CTX {
    FAST_MUTEX Lock;
    PEPROCESS OwnerProcess;
    uint64_t AllocatedBytes;
    uint64_t DartBufGen;      /* Guarded by g_Avd.DartLock */
    uint32_t DartBufCount;    /* Guarded by g_Avd.DartLock */
    BOOLEAN Closing;
    BOOLEAN CountedOpen;
    /* Lazily allocated on first IOCTL_AVD_ALLOC_BUF so idle pre-opened D3D11/D3D12
     * handles (e.g. DWM/Explorer) do not consume 22 KiB of NonPagedPool each. */
    AVD_USER_BUF *Bufs;
} AVD_HANDLE_CTX;

typedef struct _AVD_FILE_CTX {
    AVD_HANDLE_CTX *Handle;
} AVD_FILE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AVD_FILE_CTX, AvdGetFileCtx)

typedef struct _AVD_DEVICE_STATE {
    WDFDEVICE WdfDevice;
    const AVD_SOC_PROFILE *Profile;
    AVD_SOC_PROFILE ActiveProfile;
    FAST_MUTEX HwLock;
    FAST_MUTEX DartLock;
    EX_RUNDOWN_REF HwRundown;
    BOOLEAN RundownActive;
    BOOLEAN HardwarePrepared;

    /* Mapped MMIO apertures */
    PUCHAR Pmgr;
    PUCHAR Dart;
    PUCHAR Code;
    PUCHAR Sram;
    PUCHAR Mbox;
    PUCHAR Ctrl;
    PUCHAR WrapCtrl;
    PUCHAR PioDma;

    /* J804 Gen3 DART TLBI HVC + external direct-mode tunables */
    uint64_t TlbiHvcCall;
    BOOLEAN TunableLoaded;
    APPLE_AVD_INIT_ENTRY *TunableInit;
    uint32_t TunableInitCount;
    APPLE_AVD_RMW_ENTRY *TunableRmw;
    uint32_t TunableRmwCount;

    /* DART geometry and page tables */
    uint32_t DartVersion;
    uint32_t DartVaWidth;
    uint32_t DartPaWidth;
    uint32_t DartPageSize;
    uint32_t DartNumSids;
    BOOLEAN DartFourLevel;
    BOOLEAN DartHasCtcFlush;
    uint64_t DartPaLimit;
    volatile uint64_t *DartRoot;
    uint64_t DartRootPhys;
    volatile uint64_t *DartEmptyRoot;
    uint64_t DartEmptyRootPhys;
    BOOLEAN DartParked;
    AVD_PT_NODE *PtNodes;

    /* IOVA allocator & global user DMA accounting (guarded by DartLock) */
    uint64_t IovaArenaSize;
    AVD_IOVA_SPAN FreeSpans[AVD_MAX_IOVA_SPANS];
    uint32_t FreeSpanCount;
    uint64_t NextBufHandle;
    uint64_t TotalUserDmaBytes;
    uint32_t TotalUserDmaBufs;
    uint64_t HwGen;
    volatile LONG OpenHandleCount;

    /* Internal 12 MiB instruction FIFO */
    uint64_t InstFifoIova;
    PVOID InstFifoChunks[AVD_INST_FIFO_NUM_CHUNKS];
    uint32_t InstFifoChunkCount;

    /* Hardware + firmware negotiated state */
    BOOLEAN Ready;
    uint32_t HwVersion;
    uint32_t Capabilities;
    uint32_t QfwActive;
    uint32_t RingOff;
    uint32_t RingWords;
    uint32_t RingWp;
    uint32_t FifoSlots;
    uint32_t MultiVp;
    uint32_t VpPool[4];
    uint32_t NextVp[4];
    uint32_t TagSeq;

    /* Diagnostics & counters */
    uint32_t LastError;
    uint32_t LastDartError;
    uint64_t LastDartFaultAddr;
    uint64_t FramesDecoded;
    uint64_t FrameErrors;
    uint64_t Resets;

    /* PnP / D0 power-state tracking */
    BOOLEAN Powered;
    BOOLEAN Suspended;
    BOOLEAN ColdSuspended;
    BOOLEAN PermanentPark;

    /* Idle power-off, see the top of this file. HwLock guards all but the thread and its events. */
    BOOLEAN DomainOn;       /* AVD_SYS was turned on and not yet seen off */
    BOOLEAN DomainStuck;    /* ... and the last power-off did not finish */
    ULONGLONG LastUse;      /* interrupt time */
    uint32_t IdleOffs;
    KTIMER IdleTimer;
    KEVENT IdleStop;
    PKTHREAD IdleThread;
} AVD_DEVICE_STATE;

static AVD_DEVICE_STATE g_Avd;

/* Reset per-hardware fields for PrepareHardware while preserving locks, rundown, and WdfDevice. */
static void
AvdResetHwFields(_Inout_ AVD_DEVICE_STATE *Dev)
{
    Dev->Profile = NULL;
    RtlZeroMemory(&Dev->ActiveProfile, sizeof(Dev->ActiveProfile));
    Dev->HardwarePrepared = FALSE;
    Dev->Pmgr = NULL;
    Dev->Dart = NULL;
    Dev->Code = NULL;
    Dev->Sram = NULL;
    Dev->Mbox = NULL;
    Dev->Ctrl = NULL;
    Dev->WrapCtrl = NULL;
    Dev->PioDma = NULL;
    Dev->TlbiHvcCall = 0ULL;
    Dev->TunableLoaded = FALSE;
    Dev->TunableInit = NULL;
    Dev->TunableInitCount = 0u;
    Dev->TunableRmw = NULL;
    Dev->TunableRmwCount = 0u;
    Dev->DartVersion = 0u;
    Dev->DartVaWidth = 0u;
    Dev->DartPaWidth = 0u;
    Dev->DartPageSize = 0u;
    Dev->DartNumSids = 0u;
    Dev->DartFourLevel = FALSE;
    Dev->DartHasCtcFlush = FALSE;
    Dev->DartPaLimit = 0ULL;
    Dev->DartRoot = NULL;
    Dev->DartRootPhys = 0ULL;
    Dev->DartEmptyRoot = NULL;
    Dev->DartEmptyRootPhys = 0ULL;
    Dev->DartParked = FALSE;
    Dev->PtNodes = NULL;
    Dev->IovaArenaSize = 0ULL;
    RtlZeroMemory(Dev->FreeSpans, sizeof(Dev->FreeSpans));
    Dev->FreeSpanCount = 0u;
    Dev->TotalUserDmaBytes = 0ULL;
    Dev->TotalUserDmaBufs = 0u;
    Dev->InstFifoIova = 0ULL;
    RtlZeroMemory(Dev->InstFifoChunks, sizeof(Dev->InstFifoChunks));
    Dev->InstFifoChunkCount = 0u;
    Dev->Ready = FALSE;
    Dev->HwVersion = 0u;
    Dev->Capabilities = 0u;
    Dev->QfwActive = 0u;
    Dev->RingOff = 0u;
    Dev->RingWords = 0u;
    Dev->RingWp = 0u;
    Dev->FifoSlots = 0u;
    Dev->MultiVp = 0u;
    RtlZeroMemory(Dev->VpPool, sizeof(Dev->VpPool));
    RtlZeroMemory(Dev->NextVp, sizeof(Dev->NextVp));
    Dev->TagSeq = 0u;
    Dev->LastError = 0u;
    Dev->LastDartError = 0u;
    Dev->LastDartFaultAddr = 0ULL;
    Dev->FramesDecoded = 0ULL;
    Dev->FrameErrors = 0ULL;
    Dev->Resets = 0ULL;
    Dev->Powered = FALSE;
    Dev->Suspended = FALSE;
    Dev->ColdSuspended = FALSE;
    Dev->PermanentPark = FALSE;
    Dev->DomainOn = FALSE;
    Dev->DomainStuck = FALSE;
    Dev->LastUse = 0ULL;
    Dev->IdleOffs = 0u;
    Dev->IdleThread = NULL;
}

/* --------------------------------------------------------- MMIO helpers */

static __forceinline uint32_t
AvdRead32(_In_ const volatile void *Base, _In_ uint32_t Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)((const volatile UCHAR *)Base + Off));
}

static __forceinline void
AvdWrite32(_In_ volatile void *Base, _In_ uint32_t Off, _In_ uint32_t Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Base + Off), Val);
}

static void
AvdDelayMs(_In_ uint32_t Ms)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -10000LL * (LONGLONG)Ms;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static void
AvdDelayUs(_In_ uint32_t Us)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -10LL * (LONGLONG)Us;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/* --------------------------------------------------------- SoC Detection */

static void
AvdInvokeGen3TlbiHvc(_In_ const AVD_DEVICE_STATE *Dev, _In_ uint32_t Sid)
{
#if defined(_M_ARM64) && defined(__clang__)
    uint64_t callId = (Dev->TlbiHvcCall != 0ULL) ? Dev->TlbiHvcCall : AVD_J804_TLBI_CALL;
    register ULONGLONG x0 __asm__("x0") = callId;
    register ULONGLONG x1 __asm__("x1") = (ULONGLONG)Sid;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1) : : "x2", "x3", "memory");
    UNREFERENCED_PARAMETER(x0);
    UNREFERENCED_PARAMETER(x1);
#else
    UNREFERENCED_PARAMETER(Dev);
    UNREFERENCED_PARAMETER(Sid);
#endif
}

static const AVD_SOC_PROFILE *
AvdSelectProfileFromAdt(_Inout_ AVD_DEVICE_STATE *Dev)
{
    uint32_t chipId = AppleAdtWinDetectChipId();
    uint32_t supportedSoc = AppleAvdAdtSupportedSoc(chipId);
    const APPLE_AVD_ADT_PROFILE_DESC *desc = AppleAvdAdtLookupProfile(chipId);
    if (supportedSoc == 0u || !desc) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleAvd: unsupported SoC chip-id 0x%04x; failing closed\n",
                   chipId);
        return NULL;
    }

    APPLE_AVD_MMIO_BASES bases;
    AppleAvdAdtInitBasesFromDesc(desc, &bases);

    APPLE_ADT_WIN_MAP fullAdt;
    if (AppleAdtWinMapForChip(chipId, &fullAdt)) {
        APPLE_AVD_ADT_MMIO adtMmio;
        if (AppleAvdAdtQueryMmio(fullAdt.Bytes, fullAdt.Size, &adtMmio)) {
            APPLE_AVD_FAIL_REASON failReason = APPLE_AVD_FAIL_NONE;
            if (!AppleAvdAdtValidateMmio(desc, &adtMmio, &failReason)) {
                DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                           "AppleAvd: live ADT validation failed for 0x%04x (reason=%u, dartGen=%u); failing closed\n",
                           chipId, (unsigned)failReason, (unsigned)adtMmio.DartGen);
                AppleAdtWinUnmap(&fullAdt);
                return NULL;
            }
            (void)AppleAvdAdtApplyOverrides(&adtMmio, &bases);
        }
        AppleAdtWinUnmap(&fullAdt);
    }

    Dev->TlbiHvcCall = desc->TlbiHvcCall;
    AvdPopulateProfileFromDesc(desc, &bases, &Dev->ActiveProfile);
    return &Dev->ActiveProfile;
}

/* --------------------------------------------------------- PMGR control */

static NTSTATUS
AvdPmgrEnableOne(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint32_t Off, _In_ BOOLEAN AllowResetFallback)
{
    uint32_t old = AvdRead32(Dev->Pmgr, Off);
    uint32_t req = apple_pmgr_set_mode_value(old, APPLE_PMGR_PS_ACTIVE);
    req &= ~(APPLE_PMGR_DEV_DISABLE | AVD_PMGR_PS_RESET | AVD_PMGR_BUSY);

    AvdWrite32(Dev->Pmgr, Off, req);

    for (uint32_t i = 0; i < APPLE_PMGR_POLL_TIMEOUT; ++i) {
        uint32_t cur = AvdRead32(Dev->Pmgr, Off);
        if (apple_pmgr_mode_reached(cur, APPLE_PMGR_PS_ACTIVE) &&
            (cur & AVD_PMGR_BUSY) == 0u) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }

    if (!AllowResetFallback)
        return STATUS_IO_TIMEOUT;

    /* Fallback: clear BUSY latch via PS reset while off, then re-enable. */
    uint32_t cur = AvdRead32(Dev->Pmgr, Off);
    if ((cur & AVD_PMGR_BUSY) != 0u) {
        uint32_t off = (req & ~APPLE_PMGR_PS_TARGET_MASK) | APPLE_PMGR_PS_PWRGATE;
        AvdWrite32(Dev->Pmgr, Off, off);
        for (uint32_t i = 0; i < 2000u; ++i) {
            cur = AvdRead32(Dev->Pmgr, Off);
            if (apple_pmgr_ps_actual(cur) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
        AvdWrite32(Dev->Pmgr, Off, off | AVD_PMGR_PS_RESET);
        for (uint32_t i = 0; i < 2000u; ++i) {
            cur = AvdRead32(Dev->Pmgr, Off);
            if ((cur & AVD_PMGR_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
        AvdWrite32(Dev->Pmgr, Off, off);
        KeStallExecutionProcessor(10);
        AvdWrite32(Dev->Pmgr, Off, req);
        for (uint32_t i = 0; i < APPLE_PMGR_POLL_TIMEOUT; ++i) {
            cur = AvdRead32(Dev->Pmgr, Off);
            if (apple_pmgr_mode_reached(cur, APPLE_PMGR_PS_ACTIVE) &&
                (cur & AVD_PMGR_BUSY) == 0u) {
                return STATUS_SUCCESS;
            }
            KeStallExecutionProcessor(1);
        }
    }

    return STATUS_IO_TIMEOUT;
}

static NTSTATUS
AvdPmgr2PsdSetState(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint32_t TargetState, _In_ uint32_t TimeoutMs)
{
    uint32_t base = Dev->Profile->PsdOffset;
    if ((AvdRead32(Dev->Pmgr, base + 0x80u) & 0x7u) == TargetState)
        return STATUS_SUCCESS;

    AvdWrite32(Dev->Pmgr, base + 0x90u, TargetState);
    for (uint32_t ms = 0; ms < TimeoutMs; ++ms) {
        if ((AvdRead32(Dev->Pmgr, base + 0xBCu) & 1u) != 0u &&
            (AvdRead32(Dev->Pmgr, base + 0x80u) & 0x7u) == TargetState) {
            return STATUS_SUCCESS;
        }
        if (ms < 5u)
            KeStallExecutionProcessor(200);
        else
            AvdDelayMs(1u);
    }
    return STATUS_DEVICE_POWER_FAILURE;
}

static NTSTATUS
AvdPmgrPowerOn(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->Profile->UsePmgr2Psd) {
        /*
         * T8152 PMGR2 PSD #50 (avd): state 0 is active/full-perf (used by
         * Linux t8152-psd); fall back to state 2 if PMP expects state 2.
         * State 6 is OFF.
         */
        uint32_t cur = AvdRead32(Dev->Pmgr, Dev->Profile->PsdOffset + 0x80u) & 0x7u;
        if (cur == 0u || cur == 2u)
            return STATUS_SUCCESS;
        NTSTATUS st = AvdPmgr2PsdSetState(Dev, 0u, 500u);
        if (!NT_SUCCESS(st))
            st = AvdPmgr2PsdSetState(Dev, 2u, 500u);
        if (NT_SUCCESS(st))
            KeStallExecutionProcessor(100);
        return st;
    }

    for (uint32_t i = 0; i < Dev->Profile->FabricParentCount; ++i) {
        NTSTATUS st = AvdPmgrEnableOne(Dev, Dev->Profile->FabricParentOff[i], FALSE);
        if (!NT_SUCCESS(st))
            return st;
    }
    return AvdPmgrEnableOne(Dev, Dev->Profile->AvdSysOff, TRUE);
}

/* TRUE once AVD_SYS reports itself off. */
static BOOLEAN
AvdPmgrPowerOffLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (!Dev->Pmgr || !Dev->Profile)
        return FALSE;

    if (Dev->Profile->UsePmgr2Psd) {
        /* Respect AVD_QUIRK_NO_RECOVERY_RESET: do not power-cycle PSD #50. */
        return FALSE;
    }

    /* Power-gate ONLY AVD_SYS; never touch shared FabricParentOff[] domains. */
    uint32_t sysOff = Dev->Profile->AvdSysOff;
    uint32_t reg = AvdRead32(Dev->Pmgr, sysOff);
    reg &= ~(APPLE_PMGR_WAS_CLKGATED | APPLE_PMGR_WAS_PWRGATED | AVD_PMGR_BUSY);

    AvdWrite32(Dev->Pmgr, sysOff, reg | APPLE_PMGR_DEV_DISABLE);
    for (uint32_t i = 0; i < APPLE_PMGR_POLL_TIMEOUT; ++i) {
        if ((AvdRead32(Dev->Pmgr, sysOff) & AVD_PMGR_BUSY) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }

    uint32_t off = (reg & ~(APPLE_PMGR_PS_TARGET_MASK | APPLE_PMGR_DEV_DISABLE | AVD_PMGR_PS_RESET)) |
                   APPLE_PMGR_PS_PWRGATE;
    AvdWrite32(Dev->Pmgr, sysOff, off);
    BOOLEAN isOff = FALSE;
    for (uint32_t i = 0; i < 2000u && !isOff; ++i) {
        isOff = apple_pmgr_ps_actual(AvdRead32(Dev->Pmgr, sysOff)) == 0u;
        if (!isOff)
            KeStallExecutionProcessor(1);
    }
    if (!isOff && !Dev->DomainStuck) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAvd: the decoder did not power off (ps=0x%08x)\n",
                   AvdRead32(Dev->Pmgr, sysOff));
    }
    Dev->DomainStuck = !isOff;
    KeStallExecutionProcessor(100);
    return isOff;
}

/* --------------------------------------------------------- IOVA allocator */

static NTSTATUS
AvdIovaInit(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (!Dev->Profile || Dev->DartVaWidth < 32u || Dev->DartVaWidth > 42u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    uint64_t vaLimit = 1ULL << Dev->DartVaWidth;
    uint64_t base = Dev->Profile->IovaBase;
    if ((base & (AVD_DART_PAGE_SIZE - 1ULL)) != 0ULL || base >= vaLimit)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    uint64_t maxSpan = (vaLimit - base) & ~(uint64_t)(AVD_DART_PAGE_SIZE - 1ULL);
    uint64_t arenaSize = Dev->Profile->IovaSize;
    if (arenaSize < AVD_MIN_IOVA_ARENA_SIZE)
        arenaSize = AVD_MIN_IOVA_ARENA_SIZE;
    if (arenaSize > maxSpan)
        arenaSize = maxSpan;
    arenaSize &= ~(uint64_t)(AVD_DART_PAGE_SIZE - 1ULL);

    if (arenaSize < (uint64_t)AVD_INST_FIFO_BYTES + AVD_MAX_DMA_BYTES_GLOBAL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Dev->IovaArenaSize = arenaSize;
    Dev->FreeSpans[0].Base = base;
    Dev->FreeSpans[0].Size = arenaSize;
    Dev->FreeSpanCount = 1u;
    return STATUS_SUCCESS;
}

/* Caller holds DartLock. */
static NTSTATUS
AvdIovaAllocLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint64_t Size, _Out_ uint64_t *OutIova)
{
    *OutIova = 0;
    if (Size == 0 || (Size & (AVD_DART_PAGE_SIZE - 1u)) != 0)
        return STATUS_INVALID_PARAMETER;

    for (uint32_t i = 0; i < Dev->FreeSpanCount; ++i) {
        if (Dev->FreeSpans[i].Size >= Size) {
            uint64_t addr = Dev->FreeSpans[i].Base;
            if (Dev->FreeSpans[i].Size == Size) {
                for (uint32_t j = i; j + 1u < Dev->FreeSpanCount; ++j)
                    Dev->FreeSpans[j] = Dev->FreeSpans[j + 1u];
                Dev->FreeSpanCount--;
            } else {
                Dev->FreeSpans[i].Base += Size;
                Dev->FreeSpans[i].Size -= Size;
            }
            *OutIova = addr;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

/* Caller holds DartLock. */
static void
AvdIovaFreeLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint64_t Iova, _In_ uint64_t Size)
{
    if (!Dev->Profile || !Dev->DartRoot || Size == 0 ||
        Iova < Dev->Profile->IovaBase ||
        Size > Dev->IovaArenaSize ||
        Iova - Dev->Profile->IovaBase > Dev->IovaArenaSize - Size)
        return;

    uint32_t pos = 0;
    while (pos < Dev->FreeSpanCount && Dev->FreeSpans[pos].Base < Iova)
        pos++;

    BOOLEAN mergePrev = (pos > 0 &&
                         Dev->FreeSpans[pos - 1u].Base + Dev->FreeSpans[pos - 1u].Size == Iova);
    BOOLEAN mergeNext = (pos < Dev->FreeSpanCount &&
                         Iova + Size == Dev->FreeSpans[pos].Base);

    if (mergePrev && mergeNext) {
        Dev->FreeSpans[pos - 1u].Size += Size + Dev->FreeSpans[pos].Size;
        for (uint32_t j = pos; j + 1u < Dev->FreeSpanCount; ++j)
            Dev->FreeSpans[j] = Dev->FreeSpans[j + 1u];
        Dev->FreeSpanCount--;
    } else if (mergePrev) {
        Dev->FreeSpans[pos - 1u].Size += Size;
    } else if (mergeNext) {
        Dev->FreeSpans[pos].Base = Iova;
        Dev->FreeSpans[pos].Size += Size;
    } else if (Dev->FreeSpanCount < AVD_MAX_IOVA_SPANS) {
        for (uint32_t j = Dev->FreeSpanCount; j > pos; --j)
            Dev->FreeSpans[j] = Dev->FreeSpans[j - 1u];
        Dev->FreeSpans[pos].Base = Iova;
        Dev->FreeSpans[pos].Size = Size;
        Dev->FreeSpanCount++;
    } else {
        /* Defensive fallback if spans ever saturate: keep the larger span. */
        uint32_t smallest = 0u;
        for (uint32_t j = 1u; j < Dev->FreeSpanCount; ++j) {
            if (Dev->FreeSpans[j].Size < Dev->FreeSpans[smallest].Size)
                smallest = j;
        }
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleAvd: IOVA free-span table saturated (%u spans)\n",
                   AVD_MAX_IOVA_SPANS);
        if (Size > Dev->FreeSpans[smallest].Size) {
            for (uint32_t j = smallest; j + 1u < Dev->FreeSpanCount; ++j)
                Dev->FreeSpans[j] = Dev->FreeSpans[j + 1u];
            Dev->FreeSpanCount--;
            pos = 0u;
            while (pos < Dev->FreeSpanCount && Dev->FreeSpans[pos].Base < Iova)
                pos++;
            for (uint32_t j = Dev->FreeSpanCount; j > pos; --j)
                Dev->FreeSpans[j] = Dev->FreeSpans[j - 1u];
            Dev->FreeSpans[pos].Base = Iova;
            Dev->FreeSpans[pos].Size = Size;
            Dev->FreeSpanCount++;
        }
    }
}

/* --------------------------------------------------------- T8110/T8142 DART */

static __forceinline uint64_t
AvdDartTableDesc(_In_ uint64_t Phys)
{
    return ((Phys >> AVD_DART2_PADDR_SHIFT) & AVD_DART2_PADDR_MASK) | 1ULL;
}

static void
AvdDartFlushTlbLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (!Dev->Powered || !Dev->Dart)
        return;

    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    if (Dev->DartVersion >= 0x0300u) {
        /* Gen3 DART (T8152): +0x80 is translation query, not TLBI; use EL2 TLBI HVC for SIDs 0..2. */
        AvdInvokeGen3TlbiHvc(Dev, 0xFFFFu);
        return;
    }

    if (Dev->DartHasCtcFlush) {
        AvdWrite32(Dev->Dart, AVD_DART_CTC_FLUSH, AVD_DART_CTC_FLUSH_BUSY);
        for (uint32_t t = 0; t < 2000u; ++t) {
            if ((AvdRead32(Dev->Dart, AVD_DART_CTC_FLUSH) & AVD_DART_CTC_FLUSH_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
    }

    uint32_t v2Flag = (Dev->DartVersion >= 0x0202u) ? AVD_DART_TLB_CMD_V2 : 0u;
    for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
        for (uint32_t t = 0; t < 2000u; ++t) {
            if ((AvdRead32(Dev->Dart, AVD_DART_TLB_CMD) & AVD_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
        AvdWrite32(Dev->Dart, AVD_DART_TLB_CMD, AVD_DART_TLB_CMD_FLUSH_SID | v2Flag | sid);
        for (uint32_t t = 0; t < 2000u; ++t) {
            if ((AvdRead32(Dev->Dart, AVD_DART_TLB_CMD) & AVD_DART_TLB_CMD_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(1);
        }
    }
}

/* Caller holds DartLock. On T8110 v2.2+, a faulted stream can remain locked
 * until FLUSH_UNLOCK (0x400, intentionally omitting v2 bit 15) is issued. */
static void
AvdDartUnlockLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (!Dev->Powered || !Dev->Dart || !Dev->Profile ||
        Dev->DartVersion < 0x0202u || Dev->DartVersion >= 0x0300u ||
        AVD_DART_DIAG_LOCK + 4u > Dev->Profile->DartSize) {
        return;
    }

    uint32_t diag = AvdRead32(Dev->Dart, AVD_DART_DIAG_LOCK);
    if ((diag & AVD_DART_DIAG_LOCK_ON_ERR) == 0u)
        return;

    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    for (uint32_t t = 0; t < 2000u; ++t) {
        if ((AvdRead32(Dev->Dart, AVD_DART_TLB_CMD) & AVD_DART_TLB_CMD_BUSY) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }
    AvdWrite32(Dev->Dart, AVD_DART_TLB_CMD, AVD_DART_TLB_CMD_FLUSH_UNLOCK);
    for (uint32_t t = 0; t < 2000u; ++t) {
        if ((AvdRead32(Dev->Dart, AVD_DART_TLB_CMD) & AVD_DART_TLB_CMD_BUSY) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }
}

static void
AvdDartCaptureFault(_Inout_ AVD_DEVICE_STATE *Dev, _Out_ uint32_t *OutErr, _Out_ uint64_t *OutAddr)
{
    *OutErr = 0;
    *OutAddr = 0;
    if (!Dev->Dart || !Dev->Powered || !Dev->Profile)
        return;

    BOOLEAN captured = FALSE;
    uint32_t dartSize = Dev->Profile->DartSize;

    if (AVD_DART_ERROR_ADDR_HI + 4u <= dartSize) {
        uint32_t err = AvdRead32(Dev->Dart, AVD_DART_ERROR);
        if ((err & AVD_DART_ERROR_FLAG) != 0u) {
            uint64_t lo = AvdRead32(Dev->Dart, AVD_DART_ERROR_ADDR_LO);
            uint64_t hi = AvdRead32(Dev->Dart, AVD_DART_ERROR_ADDR_HI);
            *OutErr = err;
            *OutAddr = lo | (hi << 32);
            AvdWrite32(Dev->Dart, AVD_DART_ERROR, err);
            Dev->LastDartError = *OutErr;
            Dev->LastDartFaultAddr = *OutAddr;
            captured = TRUE;
        }
    }

    if (Dev->DartVersion >= 0x0202u) {
        if (AVD_DART_V2_EXCEPTION0 + 4u <= dartSize) {
            uint32_t pending = AvdRead32(Dev->Dart, AVD_DART_V2_EXCEPTION0);
            if (pending != 0u) {
                uint32_t maxSid = (Dev->DartVersion >= 0x0300u) ? 16u : 32u;
                for (uint32_t sid = 0; sid < maxSid; ++sid) {
                    if ((pending & (1u << sid)) == 0u)
                        continue;
                    uint32_t st = 0u;
                    uint32_t stOff = 0u;
                    uint64_t lo = 0ULL;
                    uint64_t hi = 0ULL;
                    if (Dev->DartVersion >= 0x0300u) {
                        static const uint32_t kStrides[3] = { 0x40u, 0x100u, 0x400u };
                        uint32_t v2Off = AVD_DART_V2_ERR_SID_STATUS(sid);
                        uint32_t v2St = (v2Off + 4u <= dartSize) ? AvdRead32(Dev->Dart, v2Off) : 0u;
                        if (v2St != 0u) {
                            st = v2St;
                            stOff = v2Off;
                            if (AVD_DART_V2_ERR_ADDR_HI(sid) + 4u <= dartSize) {
                                lo = AvdRead32(Dev->Dart, AVD_DART_V2_ERR_ADDR_LO(sid));
                                hi = AvdRead32(Dev->Dart, AVD_DART_V2_ERR_ADDR_HI(sid));
                            }
                        } else {
                            for (uint32_t k = 0; k < 3u; ++k) {
                                uint32_t base = 0x8000u + kStrides[k] * sid;
                                if (base + 0x10u > dartSize)
                                    continue;
                                uint32_t g3St = AvdRead32(Dev->Dart, base);
                                if (g3St != 0u) {
                                    st = g3St;
                                    stOff = base;
                                    lo = AvdRead32(Dev->Dart, base + 0x08u);
                                    hi = AvdRead32(Dev->Dart, base + 0x0cu);
                                    break;
                                }
                            }
                        }
                        if (st == 0u)
                            continue;
                    } else {
                        stOff = AVD_DART_V2_ERR_SID_STATUS(sid);
                        if (stOff + 4u > dartSize)
                            continue;
                        st = AvdRead32(Dev->Dart, stOff);
                        if (AVD_DART_V2_ERR_ADDR_HI(sid) + 4u <= dartSize) {
                            lo = AvdRead32(Dev->Dart, AVD_DART_V2_ERR_ADDR_LO(sid));
                            hi = AvdRead32(Dev->Dart, AVD_DART_V2_ERR_ADDR_HI(sid));
                        }
                    }
                    AvdWrite32(Dev->Dart, stOff, st);
                    if (!captured) {
                        *OutErr = (st & 0x00ffffffu) | (sid << 24) | 0x80000000u;
                        *OutAddr = lo | (hi << 32);
                        Dev->LastDartError = *OutErr;
                        Dev->LastDartFaultAddr = *OutAddr;
                        captured = TRUE;
                    }
                }
                if (!captured) {
                    *OutErr = (pending & 0x00ffffffu) | 0x80000000u;
                    *OutAddr = (0x4060u + 4u <= dartSize) ? AvdRead32(Dev->Dart, 0x4060u) : 0ULL;
                    Dev->LastDartError = *OutErr;
                    Dev->LastDartFaultAddr = *OutAddr;
                }
                AvdWrite32(Dev->Dart, AVD_DART_V2_EXCEPTION0, pending);
            }
        }
        /* Always check DIAG_LOCK -> FLUSH_UNLOCK on T8110 v2.2+, even if pending == 0. */
        if (Dev->DartVersion < 0x0300u) {
            ExAcquireFastMutex(&Dev->DartLock);
            AvdDartUnlockLocked(Dev);
            ExReleaseFastMutex(&Dev->DartLock);
        }
    }
}

static __forceinline const struct ntasi_dart_params *
AvdDartPteParams(_In_ const AVD_DEVICE_STATE *Dev)
{
    return (Dev->DartVersion >= 0x0300u)
        ? &ntasi_dart_params_gen3
        : &ntasi_dart_params_t8110;
}

static __forceinline BOOLEAN
AvdDartPhysPageInRange(_In_ const AVD_DEVICE_STATE *Dev, _In_ uint64_t Phys)
{
    if (Dev->DartPaLimit < (uint64_t)AVD_DART_PAGE_SIZE)
        return FALSE;
    if (Phys >= Dev->DartPaLimit)
        return FALSE;
    if (Phys > Dev->DartPaLimit - (uint64_t)AVD_DART_PAGE_SIZE)
        return FALSE;
    return TRUE;
}

static NTSTATUS
AvdDartAllocTableLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                        _In_ uint32_t Level,
                        _In_ uint32_t Key,
                        _Out_ volatile uint64_t **OutTable,
                        _Out_ uint64_t *OutPhys)
{
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = AVD_DART_PAGE_SIZE;

    PVOID mem = MmAllocateContiguousNodeMemory(
        AVD_DART_PAGE_SIZE, low, high, boundary,
        PAGE_READWRITE | PAGE_NOCACHE, MM_ANY_NODE_OK);
    if (!mem)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(mem, AVD_DART_PAGE_SIZE);
    PHYSICAL_ADDRESS phys = MmGetPhysicalAddress(mem);
    uint64_t tablePhys = (uint64_t)phys.QuadPart;
    if ((tablePhys & (AVD_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        !AvdDartPhysPageInRange(Dev, tablePhys)) {
        MmFreeContiguousMemory(mem);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    AVD_PT_NODE *node = (AVD_PT_NODE *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(AVD_PT_NODE), AVD_POOL_TAG);
    if (!node) {
        MmFreeContiguousMemory(mem);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    node->Level = Level;
    node->Key = Key;
    node->Table = (volatile uint64_t *)mem;
    node->Phys = tablePhys;
    node->Next = Dev->PtNodes;
    Dev->PtNodes = node;

    *OutTable = node->Table;
    *OutPhys = node->Phys;
    return STATUS_SUCCESS;
}

static volatile uint64_t *
AvdDartFindNodeLocked(_In_ AVD_DEVICE_STATE *Dev, _In_ uint32_t Level, _In_ uint32_t Key)
{
    for (AVD_PT_NODE *n = Dev->PtNodes; n != NULL; n = n->Next) {
        if (n->Level == Level && n->Key == Key)
            return n->Table;
    }
    return NULL;
}

static NTSTATUS
AvdDartGetLeafTableLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                          _In_ uint64_t Iova,
                          _In_ BOOLEAN Create,
                          _Out_ volatile uint64_t **OutL2)
{
    *OutL2 = NULL;
    if (Dev->DartVaWidth < 32u || Dev->DartVaWidth > 42u ||
        (Iova & (AVD_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        Iova >= (1ULL << Dev->DartVaWidth)) {
        return STATUS_INVALID_ADDRESS;
    }

    uint32_t l0Idx = (uint32_t)((Iova >> 36) & 0x7ffu);
    uint32_t l1Idx = (uint32_t)((Iova >> 25) & 0x7ffu);
    volatile uint64_t *l1Table = Dev->DartRoot;

    if (Dev->DartFourLevel) {
        l1Table = AvdDartFindNodeLocked(Dev, 1u, l0Idx);
        if (!l1Table) {
            if (!Create)
                return STATUS_NOT_FOUND;
            uint64_t l1Phys = 0;
            NTSTATUS st = AvdDartAllocTableLocked(Dev, 1u, l0Idx, &l1Table, &l1Phys);
            if (!NT_SUCCESS(st))
                return st;
            KeMemoryBarrier();
            Dev->DartRoot[l0Idx] = AvdDartTableDesc(l1Phys);
            KeMemoryBarrier();
        }
    } else if (l0Idx != 0u) {
        return STATUS_INVALID_ADDRESS;
    }

    uint32_t l2Key = (l0Idx << 11) | l1Idx;
    volatile uint64_t *l2Table = AvdDartFindNodeLocked(Dev, 2u, l2Key);
    if (!l2Table) {
        if (!Create)
            return STATUS_NOT_FOUND;
        uint64_t l2Phys = 0;
        NTSTATUS st = AvdDartAllocTableLocked(Dev, 2u, l2Key, &l2Table, &l2Phys);
        if (!NT_SUCCESS(st))
            return st;
        KeMemoryBarrier();
        l1Table[l1Idx] = AvdDartTableDesc(l2Phys);
        KeMemoryBarrier();
    }

    *OutL2 = l2Table;
    return STATUS_SUCCESS;
}

static void
AvdDartUndoPagesLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                       _In_ uint64_t Iova,
                       _In_ uint32_t PageCount)
{
    for (uint32_t j = 0; j < PageCount; ++j) {
        uint64_t undoIova = Iova + ((uint64_t)j << AVD_DART_PAGE_SHIFT);
        volatile uint64_t *ul2 = NULL;
        if (NT_SUCCESS(AvdDartGetLeafTableLocked(Dev, undoIova, FALSE, &ul2)))
            ul2[(undoIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = 0ULL;
    }
    AvdDartFlushTlbLocked(Dev);
}

static NTSTATUS
AvdDartMapPagesLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                      _In_ uint64_t Iova,
                      _In_ const uint64_t *PhysPages16k,
                      _In_ uint32_t PageCount)
{
    const struct ntasi_dart_params *pteParams = AvdDartPteParams(Dev);

    for (uint32_t i = 0; i < PageCount; ++i) {
        uint64_t off = (uint64_t)i << AVD_DART_PAGE_SHIFT;
        if (Iova > (~0ULL) - off) {
            AvdDartUndoPagesLocked(Dev, Iova, i);
            return STATUS_INVALID_ADDRESS;
        }
        uint64_t curIova = Iova + off;
        uint64_t curPhys = PhysPages16k[i];
        if (!AvdDartPhysPageInRange(Dev, curPhys)) {
            AvdDartUndoPagesLocked(Dev, Iova, i);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        uint64_t pte = 0;
        int enc = ntasi_dart_pte_encode(pteParams, curPhys, 0ULL, &pte);
        if (enc != NTASI_DART_OK) {
            AvdDartUndoPagesLocked(Dev, Iova, i);
            return (enc == NTASI_DART_ERR_RANGE)
                ? STATUS_INSUFFICIENT_RESOURCES
                : STATUS_INVALID_ADDRESS;
        }
        volatile uint64_t *l2 = NULL;
        NTSTATUS st = AvdDartGetLeafTableLocked(Dev, curIova, TRUE, &l2);
        if (!NT_SUCCESS(st)) {
            AvdDartUndoPagesLocked(Dev, Iova, i);
            return st;
        }
        l2[(curIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = pte;
    }

    AvdDartFlushTlbLocked(Dev);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdDartMapContigLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                       _In_ uint64_t Iova,
                       _In_ uint64_t PhysBase,
                       _In_ uint64_t Size)
{
    if ((Size & (AVD_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size >> AVD_DART_PAGE_SHIFT) > 0xffffffffULL) {
        return STATUS_INVALID_PARAMETER;
    }

    const struct ntasi_dart_params *pteParams = AvdDartPteParams(Dev);
    uint32_t pageCount = (uint32_t)(Size >> AVD_DART_PAGE_SHIFT);
    for (uint32_t i = 0; i < pageCount; ++i) {
        uint64_t off = (uint64_t)i << AVD_DART_PAGE_SHIFT;
        if (Iova > (~0ULL) - off) {
            AvdDartUndoPagesLocked(Dev, Iova, i);
            return STATUS_INVALID_ADDRESS;
        }
        if (PhysBase > (~0ULL) - off) {
            AvdDartUndoPagesLocked(Dev, Iova, i);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        uint64_t curIova = Iova + off;
        uint64_t curPhys = PhysBase + off;
        if (!AvdDartPhysPageInRange(Dev, curPhys)) {
            AvdDartUndoPagesLocked(Dev, Iova, i);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        uint64_t pte = 0;
        int enc = ntasi_dart_pte_encode(pteParams, curPhys, 0ULL, &pte);
        if (enc != NTASI_DART_OK) {
            AvdDartUndoPagesLocked(Dev, Iova, i);
            return (enc == NTASI_DART_ERR_RANGE)
                ? STATUS_INSUFFICIENT_RESOURCES
                : STATUS_INVALID_ADDRESS;
        }
        volatile uint64_t *l2 = NULL;
        NTSTATUS st = AvdDartGetLeafTableLocked(Dev, curIova, TRUE, &l2);
        if (!NT_SUCCESS(st)) {
            AvdDartUndoPagesLocked(Dev, Iova, i);
            return st;
        }
        l2[(curIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = pte;
    }

    AvdDartFlushTlbLocked(Dev);
    return STATUS_SUCCESS;
}

static void
AvdDartUnmapLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint64_t Iova, _In_ uint64_t Size)
{
    if (!Dev->Dart || !Dev->DartRoot || Size == 0 ||
        (Size & (AVD_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size >> AVD_DART_PAGE_SHIFT) > 0xffffffffULL)
        return;

    uint32_t pageCount = (uint32_t)(Size >> AVD_DART_PAGE_SHIFT);
    for (uint32_t i = 0; i < pageCount; ++i) {
        uint64_t off = (uint64_t)i << AVD_DART_PAGE_SHIFT;
        if (Iova > (~0ULL) - off)
            break;
        uint64_t curIova = Iova + off;
        volatile uint64_t *l2 = NULL;
        if (NT_SUCCESS(AvdDartGetLeafTableLocked(Dev, curIova, FALSE, &l2)))
            l2[(curIova >> AVD_DART_PAGE_SHIFT) & 0x7ffu] = 0ULL;
    }
    AvdDartFlushTlbLocked(Dev);
}

static void
AvdDartProgramTableLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint64_t RootPhys)
{
    uint32_t ttbr = (uint32_t)((RootPhys >> AVD_DART_PAGE_SHIFT) << 2) |
                    AVD_DART_TTBR_VALID;
    uint32_t tcr = AVD_DART_TCR_TRANSLATE |
                   (Dev->DartFourLevel ? AVD_DART_TCR_FOUR_LEVEL : 0u);

    for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
        AvdWrite32(Dev->Dart, AVD_DART_TTBR_BASE + sid * 4u, ttbr);
        AvdWrite32(Dev->Dart, AVD_DART_TCR_BASE + sid * 4u, tcr);
    }
    KeMemoryBarrier();
    AvdWrite32(Dev->Dart, AVD_DART_STREAM_ENABLE, 0x7u);
    AvdDartFlushTlbLocked(Dev);
}

static void
AvdDartProgramStreamsLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    /* Disable SIDs 0..2 first on initial setup, then attach active root table. */
    AvdWrite32(Dev->Dart, AVD_DART_STREAM_DISABLE, 0x7u);
    KeMemoryBarrier();
    Dev->DartParked = FALSE;
    AvdDartProgramTableLocked(Dev, Dev->DartRootPhys);
}

static void
AvdDartParkLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (!Dev->Dart || !Dev->DartEmptyRootPhys || !Dev->Powered)
        return;
    /*
     * Switch SIDs 0..2 to the empty fault-only root table without disabling
     * the streams or toggling PMGR reset, so any in-flight AVD DMA drains
     * into clean DART faults instead of hanging the SoC fabric.
     */
    AvdDartProgramTableLocked(Dev, Dev->DartEmptyRootPhys);
    Dev->DartParked = TRUE;
}

static NTSTATUS
AvdDartInit(_Inout_ AVD_DEVICE_STATE *Dev)
{
    uint32_t p1 = AvdRead32(Dev->Dart, AVD_DART_PARAMS1);
    uint32_t p2 = AvdRead32(Dev->Dart, AVD_DART_PARAMS2);
    uint32_t p3 = AvdRead32(Dev->Dart, AVD_DART_PARAMS3);
    uint32_t p4 = AvdRead32(Dev->Dart, AVD_DART_PARAMS4);

    uint32_t pageShift = (p1 >> 24) & 0xfu;
    uint32_t paWidth = (p3 >> 24) & 0x3fu;
    uint32_t vaWidth = (p3 >> 16) & 0x3fu;
    uint32_t version = p3 & 0xffffu;
    uint32_t numSids = p4 & 0x1ffu;

    if (pageShift != AVD_DART_PAGE_SHIFT || paWidth < 36u || paWidth > 42u ||
        vaWidth < 32u || vaWidth > 42u || numSids < AVD_DART_SID_COUNT_USED) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Dev->DartPageSize = 1u << pageShift;
    Dev->DartPaWidth = paWidth;
    Dev->DartVaWidth = vaWidth;
    Dev->DartVersion = version;
    Dev->DartNumSids = numSids;
    Dev->DartFourLevel = (vaWidth > 36u) ? TRUE : FALSE;
    Dev->DartHasCtcFlush = ((p2 & AVD_DART_PARAMS2_CTC_FLUSH) != 0u) ? TRUE : FALSE;
    Dev->DartPaLimit = 1ULL << paWidth;

    NTSTATUS iovaSt = AvdIovaInit(Dev);
    if (!NT_SUCCESS(iovaSt))
        return iovaSt;

    /* Allocate 16 KiB root table. */
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = AVD_DART_PAGE_SIZE;

    PVOID rootMem = MmAllocateContiguousNodeMemory(
        AVD_DART_PAGE_SIZE, low, high, boundary,
        PAGE_READWRITE | PAGE_NOCACHE, MM_ANY_NODE_OK);
    if (!rootMem)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(rootMem, AVD_DART_PAGE_SIZE);
    PHYSICAL_ADDRESS rootPhys = MmGetPhysicalAddress(rootMem);
    if (((uint64_t)rootPhys.QuadPart & (AVD_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        !AvdDartPhysPageInRange(Dev, (uint64_t)rootPhys.QuadPart)) {
        MmFreeContiguousMemory(rootMem);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Dev->DartRoot = (volatile uint64_t *)rootMem;
    Dev->DartRootPhys = (uint64_t)rootPhys.QuadPart;

    /* Allocate a zeroed fault-only root table for safe DMA parking on timeout. */
    PVOID emptyMem = MmAllocateContiguousNodeMemory(
        AVD_DART_PAGE_SIZE, low, high, boundary,
        PAGE_READWRITE | PAGE_NOCACHE, MM_ANY_NODE_OK);
    if (!emptyMem) {
        MmFreeContiguousMemory(rootMem);
        Dev->DartRoot = NULL;
        Dev->DartRootPhys = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(emptyMem, AVD_DART_PAGE_SIZE);
    PHYSICAL_ADDRESS emptyPhys = MmGetPhysicalAddress(emptyMem);
    if (((uint64_t)emptyPhys.QuadPart & (AVD_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        !AvdDartPhysPageInRange(Dev, (uint64_t)emptyPhys.QuadPart)) {
        MmFreeContiguousMemory(emptyMem);
        MmFreeContiguousMemory(rootMem);
        Dev->DartRoot = NULL;
        Dev->DartRootPhys = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Dev->DartEmptyRoot = (volatile uint64_t *)emptyMem;
    Dev->DartEmptyRootPhys = (uint64_t)emptyPhys.QuadPart;
    Dev->DartParked = FALSE;

    AvdDartProgramStreamsLocked(Dev);
    return STATUS_SUCCESS;
}

static void
AvdDartTeardown(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->Dart && Dev->Powered) {
        AvdWrite32(Dev->Dart, AVD_DART_STREAM_DISABLE, 0x7u);
        for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
            AvdWrite32(Dev->Dart, AVD_DART_TCR_BASE + sid * 4u, 0u);
            AvdWrite32(Dev->Dart, AVD_DART_TTBR_BASE + sid * 4u, 0u);
        }
        AvdDartFlushTlbLocked(Dev);
    }

    AVD_PT_NODE *n = Dev->PtNodes;
    while (n) {
        AVD_PT_NODE *next = n->Next;
        if (n->Table) {
            MmFreeContiguousMemory((PVOID)(ULONG_PTR)n->Table);
        }
        ExFreePoolWithTag(n, AVD_POOL_TAG);
        n = next;
    }
    Dev->PtNodes = NULL;

    if (Dev->DartEmptyRoot) {
        MmFreeContiguousMemory((PVOID)(ULONG_PTR)Dev->DartEmptyRoot);
        Dev->DartEmptyRoot = NULL;
        Dev->DartEmptyRootPhys = 0;
    }

    if (Dev->DartRoot) {
        MmFreeContiguousMemory((PVOID)(ULONG_PTR)Dev->DartRoot);
        Dev->DartRoot = NULL;
        Dev->DartRootPhys = 0;
    }
}

/* --------------------------------------------------------- Internal 12 MiB FIFO */

static NTSTATUS
AvdAllocInstFifo(_Inout_ AVD_DEVICE_STATE *Dev)
{
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(Dev->DartPaLimit - 1ULL);
    boundary.QuadPart = AVD_INST_FIFO_CHUNK_BYTES; /* guarantees 64 KiB (and 16 KiB) alignment */

    uint64_t iova = 0;
    NTSTATUS st = AvdIovaAllocLocked(Dev, AVD_INST_FIFO_BYTES, &iova);
    if (!NT_SUCCESS(st))
        return st;

    for (uint32_t c = 0; c < AVD_INST_FIFO_NUM_CHUNKS; ++c) {
        PVOID chunk = MmAllocateContiguousNodeMemory(
            AVD_INST_FIFO_CHUNK_BYTES, low, high, boundary,
            PAGE_READWRITE, MM_ANY_NODE_OK);
        if (!chunk) {
            for (uint32_t k = 0; k < c; ++k) {
                MmFreeContiguousMemory(Dev->InstFifoChunks[k]);
                Dev->InstFifoChunks[k] = NULL;
            }
            if (c > 0)
                AvdDartUnmapLocked(Dev, iova, (uint64_t)c * AVD_INST_FIFO_CHUNK_BYTES);
            AvdIovaFreeLocked(Dev, iova, AVD_INST_FIFO_BYTES);
            Dev->InstFifoChunkCount = 0;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(chunk, AVD_INST_FIFO_CHUNK_BYTES);
        PHYSICAL_ADDRESS phys = MmGetPhysicalAddress(chunk);
        st = AvdDartMapContigLocked(
            Dev, iova + (uint64_t)c * AVD_INST_FIFO_CHUNK_BYTES,
            (uint64_t)phys.QuadPart, AVD_INST_FIFO_CHUNK_BYTES);
        if (!NT_SUCCESS(st)) {
            MmFreeContiguousMemory(chunk);
            for (uint32_t k = 0; k < c; ++k) {
                MmFreeContiguousMemory(Dev->InstFifoChunks[k]);
                Dev->InstFifoChunks[k] = NULL;
            }
            if (c > 0)
                AvdDartUnmapLocked(Dev, iova, (uint64_t)c * AVD_INST_FIFO_CHUNK_BYTES);
            AvdIovaFreeLocked(Dev, iova, AVD_INST_FIFO_BYTES);
            Dev->InstFifoChunkCount = 0;
            return st;
        }
        Dev->InstFifoChunks[c] = chunk;
    }

    Dev->InstFifoChunkCount = AVD_INST_FIFO_NUM_CHUNKS;
    Dev->InstFifoIova = iova;
    return STATUS_SUCCESS;
}

static void
AvdFreeInstFifo(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->InstFifoIova != 0) {
        AvdDartUnmapLocked(Dev, Dev->InstFifoIova, AVD_INST_FIFO_BYTES);
        AvdIovaFreeLocked(Dev, Dev->InstFifoIova, AVD_INST_FIFO_BYTES);
        Dev->InstFifoIova = 0;
    }
    for (uint32_t c = 0; c < Dev->InstFifoChunkCount; ++c) {
        if (Dev->InstFifoChunks[c]) {
            MmFreeContiguousMemory(Dev->InstFifoChunks[c]);
            Dev->InstFifoChunks[c] = NULL;
        }
    }
    Dev->InstFifoChunkCount = 0;
}

/* --------------------------------------------------------- CM3 Firmware Boot */

static void
AvdFirmwareShutdownLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->Profile && Dev->Profile->UseDirectHost) {
        if (Dev->Ctrl) {
            for (uint32_t off = AVD_KOPSIA_VP_STATUS_BASE; off <= AVD_KOPSIA_PP_STATUS; off += 4u)
                AvdWrite32(Dev->Ctrl, off, AVD_KOPSIA_STATUS_ALL);
        }
        return;
    }
    if (!Dev->Mbox)
        return;
    AvdWrite32(Dev->Mbox, AVD_REG_RUN_CTRL, AVD_RUN_CTRL_STOP);
    AvdWrite32(Dev->Mbox, AVD_REG_FLAG0_CLR, 1u);
    AvdWrite32(Dev->Mbox, AVD_REG_MBOX_IRQ_ENABLE, 0u);
}

/* --------------------------------------------------------- T8152 Direct Host (Kopsia) */

static void
AvdFreeTunableBlob(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->TunableInit) {
        ExFreePoolWithTag(Dev->TunableInit, AVD_POOL_TAG);
        Dev->TunableInit = NULL;
    }
    if (Dev->TunableRmw) {
        ExFreePoolWithTag(Dev->TunableRmw, AVD_POOL_TAG);
        Dev->TunableRmw = NULL;
    }
    Dev->TunableInitCount = 0u;
    Dev->TunableRmwCount = 0u;
    Dev->TunableLoaded = FALSE;
}

static PUCHAR
AvdKopsiaRegionBase(_In_ const AVD_DEVICE_STATE *Dev,
                    _In_ uint32_t Region,
                    _Out_ uint32_t *OutSize)
{
    *OutSize = 0u;
    if (!Dev->Profile)
        return NULL;
    switch (Region) {
    case APPLE_AVD_REGION_CTRL:
        *OutSize = Dev->Profile->CtrlSize;
        return Dev->Ctrl;
    case APPLE_AVD_REGION_WRAPCTRL:
        *OutSize = Dev->Profile->WrapCtrlSize;
        return Dev->WrapCtrl;
    case APPLE_AVD_REGION_PIODMA:
        *OutSize = Dev->Profile->PioDmaSize;
        return Dev->PioDma;
    default:
        return NULL;
    }
}

static NTSTATUS
AvdLoadTunableBlob(_Inout_ AVD_DEVICE_STATE *Dev, _In_ PCWSTR NtPath)
{
    AvdFreeTunableBlob(Dev);

    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;
    FILE_STANDARD_INFORMATION fsi;

    RtlInitUnicodeString(&path, NtPath);
    InitializeObjectAttributes(&oa, &path,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                               NULL, NULL);

    NTSTATUS st = ZwCreateFile(&hFile,
                               FILE_READ_DATA | SYNCHRONIZE,
                               &oa,
                               &iosb,
                               NULL,
                               FILE_ATTRIBUTE_NORMAL,
                               FILE_SHARE_READ,
                               FILE_OPEN,
                               FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                               NULL,
                               0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(&fsi, sizeof(fsi));
    st = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(st) ||
        fsi.EndOfFile.QuadPart < (LONGLONG)sizeof(APPLE_AVD_TUNABLE_HDR) ||
        (ULONGLONG)fsi.EndOfFile.QuadPart > APPLE_AVD_TUNABLE_MAX_BYTES) {
        ZwClose(hFile);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    SIZE_T size = (SIZE_T)fsi.EndOfFile.QuadPart;
    uint8_t *raw = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, size, AVD_POOL_TAG);
    if (!raw) {
        ZwClose(hFile);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    LARGE_INTEGER offset;
    offset.QuadPart = 0LL;
    st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb, raw, (ULONG)size, &offset, NULL);
    ZwClose(hFile);
    if (!NT_SUCCESS(st) || iosb.Information != size) {
        ExFreePoolWithTag(raw, AVD_POOL_TAG);
        return NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
    }

    APPLE_AVD_TUNABLE_HDR hdr;
    RtlCopyMemory(&hdr, raw, sizeof(hdr));
    if (hdr.Magic != APPLE_AVD_TUNABLE_MAGIC ||
        hdr.Version != APPLE_AVD_TUNABLE_VERSION ||
        hdr.SocId != Dev->Profile->SocId ||
        hdr.InitCount > APPLE_AVD_TUNABLE_MAX_INIT ||
        hdr.RmwCount > APPLE_AVD_TUNABLE_MAX_RMW) {
        ExFreePoolWithTag(raw, AVD_POOL_TAG);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    SIZE_T initBytes = (SIZE_T)hdr.InitCount * sizeof(APPLE_AVD_INIT_ENTRY);
    SIZE_T rmwBytes = (SIZE_T)hdr.RmwCount * sizeof(APPLE_AVD_RMW_ENTRY);
    SIZE_T expectedSize = sizeof(hdr) + initBytes + rmwBytes;
    if (size != expectedSize) {
        ExFreePoolWithTag(raw, AVD_POOL_TAG);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    uint32_t calcCrc = AppleAvdCrc32(raw + sizeof(hdr), (uint32_t)(initBytes + rmwBytes));
    if (calcCrc != hdr.PayloadCrc32) {
        ExFreePoolWithTag(raw, AVD_POOL_TAG);
        return STATUS_CRC_ERROR;
    }

    const APPLE_AVD_INIT_ENTRY *inits = (const APPLE_AVD_INIT_ENTRY *)(raw + sizeof(hdr));
    const APPLE_AVD_RMW_ENTRY *rmws = (const APPLE_AVD_RMW_ENTRY *)(raw + sizeof(hdr) + initBytes);

    /* Bounds-check every register offset before committing the table. */
    for (uint32_t i = 0; i < hdr.InitCount; ++i) {
        uint32_t rSize = 0u;
        if (!AvdKopsiaRegionBase(Dev, inits[i].Region, &rSize) ||
            (inits[i].Offset & 3u) != 0u ||
            inits[i].Offset + 4u > rSize) {
            ExFreePoolWithTag(raw, AVD_POOL_TAG);
            return STATUS_INVALID_IMAGE_FORMAT;
        }
    }
    for (uint32_t i = 0; i < hdr.RmwCount; ++i) {
        uint32_t rSize = 0u;
        if (!AvdKopsiaRegionBase(Dev, rmws[i].Region, &rSize) ||
            (rmws[i].Offset & 3u) != 0u ||
            rmws[i].Offset + 4u > rSize) {
            ExFreePoolWithTag(raw, AVD_POOL_TAG);
            return STATUS_INVALID_IMAGE_FORMAT;
        }
    }

    if (initBytes > 0u) {
        Dev->TunableInit = (APPLE_AVD_INIT_ENTRY *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, initBytes, AVD_POOL_TAG);
        if (!Dev->TunableInit) {
            ExFreePoolWithTag(raw, AVD_POOL_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(Dev->TunableInit, inits, initBytes);
    }
    if (rmwBytes > 0u) {
        Dev->TunableRmw = (APPLE_AVD_RMW_ENTRY *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, rmwBytes, AVD_POOL_TAG);
        if (!Dev->TunableRmw) {
            AvdFreeTunableBlob(Dev);
            ExFreePoolWithTag(raw, AVD_POOL_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(Dev->TunableRmw, rmws, rmwBytes);
    }

    Dev->TunableInitCount = hdr.InitCount;
    Dev->TunableRmwCount = hdr.RmwCount;
    Dev->TunableLoaded = TRUE;
    ExFreePoolWithTag(raw, AVD_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdKopsiaBootLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    Dev->Ready = FALSE;
    Dev->QfwActive = 0u;
    Dev->MultiVp = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
        Dev->VpPool[i] = 0u;
        Dev->NextVp[i] = 0u;
    }

    Dev->HwVersion = AvdRead32(Dev->Ctrl, 0u);
    if (Dev->Profile->ExpectedHwVersion != 0u &&
        Dev->HwVersion != Dev->Profile->ExpectedHwVersion) {
        Dev->LastError = STATUS_REVISION_MISMATCH;
        return STATUS_REVISION_MISMATCH;
    }

    if (!Dev->TunableLoaded) {
        NTSTATUS loadSt = AvdLoadTunableBlob(Dev, APPLE_AVD_TUNABLE_NT_PATH_T8152);
        if (!NT_SUCCESS(loadSt)) {
            Dev->LastError = (uint32_t)loadSt;
            return loadSt;
        }
    }

    /* Ordered unconditional bring-up writes (AVDWRAPCTRL, PIODMA, ctrl/DMAINTRATOP). */
    for (uint32_t i = 0; i < Dev->TunableInitCount; ++i) {
        uint32_t rSize = 0u;
        PUCHAR base = AvdKopsiaRegionBase(Dev, Dev->TunableInit[i].Region, &rSize);
        if (!base || Dev->TunableInit[i].Offset + 4u > rSize) {
            Dev->LastError = STATUS_INVALID_IMAGE_FORMAT;
            return STATUS_INVALID_IMAGE_FORMAT;
        }
        AvdWrite32(base, Dev->TunableInit[i].Offset, Dev->TunableInit[i].Value);
    }
    KeMemoryBarrier();

    /* Ordered masked RMW register tunables (ctrl first, then AVDWRAPCTRL & PIODMA). */
    for (uint32_t i = 0; i < Dev->TunableRmwCount; ++i) {
        uint32_t rSize = 0u;
        PUCHAR base = AvdKopsiaRegionBase(Dev, Dev->TunableRmw[i].Region, &rSize);
        if (!base || Dev->TunableRmw[i].Offset + 4u > rSize) {
            Dev->LastError = STATUS_INVALID_IMAGE_FORMAT;
            return STATUS_INVALID_IMAGE_FORMAT;
        }
        uint32_t off = Dev->TunableRmw[i].Offset;
        uint32_t mask = Dev->TunableRmw[i].Mask;
        uint32_t val = Dev->TunableRmw[i].Value;
        uint32_t cur = AvdRead32(base, off);
        AvdWrite32(base, off, (cur & ~mask) | (val & mask));
    }
    KeMemoryBarrier();

    /* W1C-clear all 14 direct VP/PP completion & error status registers (0x194..0x1C8). */
    for (uint32_t off = AVD_KOPSIA_VP_STATUS_BASE; off <= AVD_KOPSIA_PP_STATUS; off += 4u)
        AvdWrite32(Dev->Ctrl, off, AVD_KOPSIA_STATUS_ALL);
    KeMemoryBarrier();

    Dev->Capabilities = APPLE_AVD_CAP_HEVC | APPLE_AVD_CAP_H264 |
                        APPLE_AVD_CAP_VP9 | APPLE_AVD_CAP_AV1;
    Dev->FifoSlots = Dev->Profile->DirectFifoSlots;
    Dev->MultiVp = 1u;
    for (uint32_t c = 0; c < 4u; ++c)
        Dev->VpPool[c] = Dev->Profile->DirectVpPool[c];
    Dev->QfwActive = 1u; /* Keep IOCTL_AVD_GET_CAPS contract compatible with avd-test */
    Dev->Ready = TRUE;
    Dev->LastError = 0u;
    return STATUS_SUCCESS;
}

static BOOLEAN
AvdPoolValid(_In_ const uint32_t *Pool, _In_ uint32_t Limit, _In_ uint32_t Codecs)
{
    uint32_t used = 0;
    if (Pool[0] != AVDQ_POOL_MAGIC || Pool[1] != AVDQ_POOL_VERSION ||
        Limit == 0u || Limit > AVDQ_MAX_VPS || Pool[7] != 0u ||
        (Pool[6] & ~Codecs) != 0u)
        return FALSE;

    for (uint32_t c = 0; c < 4u; ++c) {
        uint32_t mask = Pool[2u + c];
        if ((mask != 0u) != ((Codecs & (1u << c)) != 0u))
            return FALSE;
        if ((mask >> Limit) != 0u || (mask & used) != 0u)
            return FALSE;
        used |= mask;
    }
    return TRUE;
}

static NTSTATUS
AvdFirmwareBootLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    AvdFirmwareShutdownLocked(Dev);
    KeStallExecutionProcessor(50);

    Dev->HwVersion = AvdRead32(Dev->Ctrl, 0u);

    /* Clear stale AVQ1 magic before reloading CM3 code. */
    AvdWrite32(Dev->Sram, AVDQ_INFO, 0u);

    /* Copy MIT CM3 queue firmware into code SRAM using 32-bit writes,
     * clamped to the mapped code aperture size. */
    uint32_t copyWords = Dev->Profile->FwWordCount;
    uint32_t maxCodeWords = Dev->Profile->CodeSize / 4u;
    if (copyWords > maxCodeWords)
        copyWords = maxCodeWords;
    for (uint32_t i = 0; i < copyWords; ++i) {
        AvdWrite32(Dev->Code, i * 4u, Dev->Profile->FwWords[i]);
    }
    KeMemoryBarrier();

    AvdWrite32(Dev->Mbox, AVD_REG_MBOX1_STATUS, AVD_MBOX_ENABLE);
    AvdWrite32(Dev->Mbox, AVD_REG_MBOX_IRQ_ENABLE, AVD_MBOX1_NOT_EMPTY);
    AvdWrite32(Dev->Mbox, AVD_REG_RUN_CTRL, AVD_RUN_CTRL_RUN);

    /* Wait up to 50 ms for CM3 to set FLAG0 == 1. */
    BOOLEAN booted = FALSE;
    for (uint32_t i = 0; i < 5000u; ++i) {
        if (AvdRead32(Dev->Mbox, AVD_REG_FLAG0_SET) == 1u) {
            booted = TRUE;
            break;
        }
        KeStallExecutionProcessor(10);
    }
    if (!booted) {
        Dev->LastError = STATUS_DEVICE_NOT_READY;
        return STATUS_DEVICE_NOT_READY;
    }

    /* Enable AP -> CM3 doorbell mailbox 0. */
    AvdWrite32(Dev->Mbox, AVD_REG_MBOX0_STATUS, AVD_MBOX_ENABLE);

    /* Drain any stale mailbox1 words. */
    for (uint32_t i = 0; i < 16u; ++i) {
        uint32_t st = AvdRead32(Dev->Mbox, AVD_REG_MBOX1_STATUS);
        if ((st & AVD_MBOX_STATUS_EMPTY) != 0u)
            break;
        (void)AvdRead32(Dev->Mbox, AVD_REG_MBOX1_RETRIEVE);
        AvdWrite32(Dev->Mbox, AVD_REG_MBOX_IRQ_CLR, AVD_MBOX1_NOT_EMPTY);
    }

    /* Negotiate AVQ1 ABI 2 info block at SRAM + 0x7fc0. */
    uint32_t info[16];
    for (uint32_t i = 0; i < 16u; ++i)
        info[i] = AvdRead32(Dev->Sram, AVDQ_INFO + i * 4u);

    Dev->QfwActive = 0u;
    Dev->MultiVp = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
        Dev->VpPool[i] = 0u;
        Dev->NextVp[i] = 0u;
    }

    if (info[0] != AVDQ_MAGIC || info[1] != AVDQ_VERSION ||
        info[2] != AVDQ_COUNT || info[3] != AVDQ_DESC_BYTES ||
        info[4] != Dev->Profile->ExpectedAperture || info[5] != AVDQ_RING_OFFSET ||
        (info[11] & AVDQ_FEAT_SRAM_RING) == 0u ||
        (info[11] & AVDQ_FEAT_MULTI_KICK) == 0u ||
        info[13] < 1024u || (info[12] & 3u) != 0u ||
        (uint64_t)info[12] + 4ULL * info[13] > AVDQ_RING_LIMIT ||
        info[10] == 0u || info[10] > AVDQ_COUNT) {
        Dev->LastError = STATUS_REVISION_MISMATCH;
        return STATUS_REVISION_MISMATCH;
    }

    Dev->RingOff = info[12];
    Dev->RingWords = info[13];
    Dev->RingWp = 0u;
    Dev->FifoSlots = (info[10] < 15u) ? info[10] : 15u;
    Dev->Capabilities = info[9] & (APPLE_AVD_CAP_HEVC | APPLE_AVD_CAP_H264 |
                                   APPLE_AVD_CAP_VP9 | APPLE_AVD_CAP_AV1);
    Dev->QfwActive = 1u;

    if ((info[11] & AVDQ_FEAT_MULTI_VP) != 0u) {
        uint32_t pool[8];
        for (uint32_t i = 0; i < 8u; ++i)
            pool[i] = AvdRead32(Dev->Sram, AVDQ_POOL_OFFSET + i * 4u);
        if (AvdPoolValid(pool, info[8], info[9])) {
            for (uint32_t c = 0; c < 4u; ++c)
                Dev->VpPool[c] = pool[2u + c];
            Dev->MultiVp = 1u;
        }
    }

    Dev->Ready = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdPmgrResetSafe(_Inout_ AVD_DEVICE_STATE *Dev)
{
    uint32_t sysOff = Dev->Profile->AvdSysOff;
    uint32_t reg = AvdRead32(Dev->Pmgr, sysOff);
    reg &= ~(APPLE_PMGR_WAS_CLKGATED | APPLE_PMGR_WAS_PWRGATED | AVD_PMGR_BUSY);

    /* Step 1: Quiesce via DEV_DISABLE alone, then wait for !BUSY (Linux pmgr-pwrstate.c). */
    AvdWrite32(Dev->Pmgr, sysOff, reg | APPLE_PMGR_DEV_DISABLE);
    BOOLEAN quiesced = FALSE;
    for (uint32_t i = 0; i < APPLE_PMGR_POLL_TIMEOUT; ++i) {
        uint32_t cur = AvdRead32(Dev->Pmgr, sysOff);
        if ((cur & AVD_PMGR_BUSY) == 0u) {
            quiesced = TRUE;
            break;
        }
        KeStallExecutionProcessor(1);
    }
    if (!quiesced) {
        /* Never assert RESET while BUSY is stuck. */
        return STATUS_IO_TIMEOUT;
    }

    /* Step 2: Assert RESET while DEV_DISABLE is held. */
    AvdWrite32(Dev->Pmgr, sysOff,
               reg | APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET);
    KeStallExecutionProcessor(50);

    /* Step 3: Deassert RESET, then DEV_DISABLE. */
    AvdWrite32(Dev->Pmgr, sysOff,
               (reg | APPLE_PMGR_DEV_DISABLE) & ~APPLE_PMGR_RESET);
    KeStallExecutionProcessor(20);

    AvdWrite32(Dev->Pmgr, sysOff,
               reg & ~(APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET));
    KeStallExecutionProcessor(20);
    return STATUS_SUCCESS;
}

static void AvdPowerDownLocked(_Inout_ AVD_DEVICE_STATE *Dev);

static NTSTATUS
AvdResetAndRebootLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (Dev->Profile && Dev->Profile->UseDirectHost) {
        Dev->Resets++;
        AvdFirmwareShutdownLocked(Dev);

        /* Respect AVD_QUIRK_NO_RECOVERY_RESET: do not power-cycle PSD #50.
         * Clear any latched DART faults, re-flush Gen3 TLB, and re-apply
         * the direct-host Kopsia init/tunable sequence. */
        uint32_t dErr = 0u;
        uint64_t dAddr = 0ULL;
        AvdDartCaptureFault(Dev, &dErr, &dAddr);

        ExAcquireFastMutex(&Dev->DartLock);
        Dev->DartParked = FALSE;
        AvdDartProgramTableLocked(Dev, Dev->DartRootPhys);
        ExReleaseFastMutex(&Dev->DartLock);

        NTSTATUS kst = AvdKopsiaBootLocked(Dev);
        if (!NT_SUCCESS(kst)) {
            Dev->Ready = FALSE;
            Dev->LastError = (uint32_t)kst;
        }
        return kst;
    }

    Dev->Resets++;
    AvdFirmwareShutdownLocked(Dev);
    KeStallExecutionProcessor(1000);

    /*
     * Linux avd_pm_park() + avd_pm_recover() sequence:
     * 1) Park DART SIDs 0..2 onto the empty fault-only root table so any
     *    in-flight AVD DMA drains cleanly into DART faults.
     * 2) Wait 5 ms for DMA drain, then clear DART fault latches.
     * 3) Quiesce PMGR (DEV_DISABLE -> wait !BUSY) and pulse RESET safely.
     * 4) Restore normal DART root table and cold-boot CM3 firmware.
     */
    ExAcquireFastMutex(&Dev->DartLock);
    AvdDartParkLocked(Dev);
    ExReleaseFastMutex(&Dev->DartLock);

    AvdDelayMs(5u);

    if (Dev->Powered && Dev->Dart && Dev->Profile) {
        uint32_t dartSize = Dev->Profile->DartSize;
        if (AVD_DART_ERROR + 4u <= dartSize) {
            uint32_t err = AvdRead32(Dev->Dart, AVD_DART_ERROR);
            if (err != 0u)
                AvdWrite32(Dev->Dart, AVD_DART_ERROR, err);
        }
        if (Dev->DartVersion >= 0x0202u && AVD_DART_V2_EXCEPTION0 + 4u <= dartSize) {
            uint32_t pending = AvdRead32(Dev->Dart, AVD_DART_V2_EXCEPTION0);
            if (pending != 0u) {
                for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
                    if ((pending & (1u << sid)) != 0u) {
                        uint32_t stOff = AVD_DART_V2_ERR_SID_STATUS(sid);
                        if (stOff + 4u <= dartSize) {
                            uint32_t st = AvdRead32(Dev->Dart, stOff);
                            AvdWrite32(Dev->Dart, stOff, st);
                        }
                    }
                }
                AvdWrite32(Dev->Dart, AVD_DART_V2_EXCEPTION0, pending);
            }
        }
    }

    if (Dev->Profile && (Dev->Profile->Quirks & APPLE_AVD_QUIRK_NO_RECOVERY_RESET) != 0u) {
        /* Linux avd-pm.c: on T6041 (M4 Max / J616c), PMGR reset after a timeout
         * hangs the fabric while restoring DART; stay parked and fail closed. */
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAvd: staying parked without PMGR recovery reset (SocId=0x%04x)\n",
                   Dev->Profile->SocId);
        Dev->PermanentPark = TRUE;
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)STATUS_IO_DEVICE_ERROR;
        return STATUS_IO_DEVICE_ERROR;
    }

    /*
     * Mark hardware unpowered under DartLock BEFORE quiescing/resetting AVD_SYS so:
     *   - concurrent IOCTL_AVD_ALLOC_BUF (holding Ctx->Lock -> DartLock) skips
     *     DART TLB/CTC MMIO while AVD_SYS is disabled or in reset, and
     *   - if AvdPmgrResetSafe or AvdPmgrPowerOn fails, AvdPowerDownLocked skips
     *     Mbox/DART MMIO against a disabled/unpowered domain (preventing SError).
     */
    ExAcquireFastMutex(&Dev->DartLock);
    Dev->Powered = FALSE;
    ExReleaseFastMutex(&Dev->DartLock);

    NTSTATUS st = AvdPmgrResetSafe(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)st;
        AvdPowerDownLocked(Dev);
        return st;
    }

    st = AvdPmgrPowerOn(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)st;
        AvdPowerDownLocked(Dev);
        return st;
    }

    ExAcquireFastMutex(&Dev->DartLock);
    Dev->Powered = TRUE;
    Dev->DartParked = FALSE;
    AvdDartProgramTableLocked(Dev, Dev->DartRootPhys);
    ExReleaseFastMutex(&Dev->DartLock);

    st = AvdFirmwareBootLocked(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)st;
        AvdPowerDownLocked(Dev);
    }
    return st;
}

/* Caller holds Dev->HwLock. The decoder is in use: AVD_IDLE_OFF_MS counts from now. */
static void
AvdTouchLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    LARGE_INTEGER due;

    if (!Dev->IdleThread)
        return;
    due.QuadPart = -AVD_IDLE_OFF_TICKS;
    Dev->LastUse = KeQueryInterruptTime();
    (void)KeSetTimer(&Dev->IdleTimer, due, NULL);
}

/*
 * Caller holds Dev->HwLock, so no frame is in flight. Stops the firmware, parks and disables the
 * DART streams and power-gates AVD_SYS. AvdEnsureResumedLocked() brings it all back. If the domain
 * does not go off, DomainOn stays set and the idle timer retries that part.
 */
static void
AvdPowerDownLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    Dev->ColdSuspended = TRUE;
    if (Dev->Powered) {
        AvdFirmwareShutdownLocked(Dev);
        KeStallExecutionProcessor(1000);

        ExAcquireFastMutex(&Dev->DartLock);
        AvdDartParkLocked(Dev);
        ExReleaseFastMutex(&Dev->DartLock);

        AvdDelayMs(5u);

        ExAcquireFastMutex(&Dev->DartLock);
        if (Dev->Dart) {
            AvdWrite32(Dev->Dart, AVD_DART_STREAM_DISABLE, 0x7u);
            for (uint32_t sid = 0; sid < AVD_DART_SID_COUNT_USED; ++sid) {
                AvdWrite32(Dev->Dart, AVD_DART_TCR_BASE + sid * 4u, 0u);
                AvdWrite32(Dev->Dart, AVD_DART_TTBR_BASE + sid * 4u, 0u);
            }
            AvdDartFlushTlbLocked(Dev);
        }
        /* From here on buffer frees only edit the page tables; the DART gets them at power-on. */
        Dev->Powered = FALSE;
        ExReleaseFastMutex(&Dev->DartLock);
    }
    if (Dev->DomainOn) {
        Dev->DomainOn = !AvdPmgrPowerOffLocked(Dev);
        if (Dev->DomainOn)
            AvdTouchLocked(Dev);
    }
}

/*
 * Powers the decoder off once it was idle for AVD_IDLE_OFF_MS. Ready and the negotiated state stay
 * as they are: only the next frame needs the hardware, and it starts the decoder cold.
 */
static VOID
AvdIdleThread(_In_ PVOID Context)
{
    AVD_DEVICE_STATE *dev = (AVD_DEVICE_STATE *)Context;
    PVOID wait[2] = { &dev->IdleStop, &dev->IdleTimer };

    while (KeWaitForMultipleObjects(2, wait, WaitAny, Executive, KernelMode, FALSE, NULL, NULL) ==
           STATUS_WAIT_1) {
        ExAcquireFastMutex(&dev->HwLock);
        if (dev->DomainOn) {
            LARGE_INTEGER due;

            due.QuadPart = (LONGLONG)(KeQueryInterruptTime() - dev->LastUse) - AVD_IDLE_OFF_TICKS;
            if (due.QuadPart < 0) {
                /* A frame came in between the timer and the lock. */
                (void)KeSetTimer(&dev->IdleTimer, due, NULL);
            } else {
                AvdPowerDownLocked(dev);
                if (!dev->DomainOn)
                    dev->IdleOffs++;
            }
        }
        ExReleaseFastMutex(&dev->HwLock);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS
AvdIdleStart(_Inout_ AVD_DEVICE_STATE *Dev)
{
    HANDLE thread = NULL;
    PVOID object = NULL;

    /* A PMGR2 PSD decoder is never power-cycled (AvdPmgrPowerOffLocked), so it has no idle state. */
    if (Dev->Profile->UsePmgr2Psd)
        return STATUS_SUCCESS;

    KeInitializeTimerEx(&Dev->IdleTimer, SynchronizationTimer);
    KeInitializeEvent(&Dev->IdleStop, NotificationEvent, FALSE);
    NTSTATUS st = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                       AvdIdleThread, Dev);
    if (!NT_SUCCESS(st))
        return st;
    st = ObReferenceObjectByHandle(thread, SYNCHRONIZE, *PsThreadType, KernelMode, &object, NULL);
    if (!NT_SUCCESS(st)) {
        KeSetEvent(&Dev->IdleStop, IO_NO_INCREMENT, FALSE);
        (void)ZwWaitForSingleObject(thread, FALSE, NULL);
    }
    ZwClose(thread);
    if (!NT_SUCCESS(st))
        return st;

    ExAcquireFastMutex(&Dev->HwLock);
    Dev->IdleThread = (PKTHREAD)object;
    AvdTouchLocked(Dev);
    ExReleaseFastMutex(&Dev->HwLock);
    return STATUS_SUCCESS;
}

static void
AvdIdleEnd(_Inout_ AVD_DEVICE_STATE *Dev)
{
    ExAcquireFastMutex(&Dev->HwLock);
    PKTHREAD thread = Dev->IdleThread;
    Dev->IdleThread = NULL;
    ExReleaseFastMutex(&Dev->HwLock);

    if (!thread)
        return;
    KeSetEvent(&Dev->IdleStop, IO_NO_INCREMENT, FALSE);
    (void)KeWaitForSingleObject(thread, Executive, KernelMode, FALSE, NULL);
    (void)KeCancelTimer(&Dev->IdleTimer);
    ObDereferenceObject(thread);
}

/*
 * Caller holds Dev->HwLock. Re-powers AVD, restores DART streams, and cold-boots FW after S4 or an
 * idle power-off.
 */
static NTSTATUS
AvdEnsureResumedLocked(_Inout_ AVD_DEVICE_STATE *Dev)
{
    if (!Dev->HardwarePrepared || Dev->Suspended)
        return STATUS_DEVICE_NOT_READY;
    if (Dev->PermanentPark)
        return STATUS_IO_DEVICE_ERROR;
    if (!Dev->ColdSuspended && Dev->Ready)
        return STATUS_SUCCESS;

    /* If a previous boot/reset failed while still powered, force a clean cold cycle. */
    if (!Dev->ColdSuspended)
        AvdPowerDownLocked(Dev);

    Dev->DomainOn = TRUE;
    AvdTouchLocked(Dev);
    NTSTATUS st = AvdPmgrPowerOn(Dev);
    if (!NT_SUCCESS(st)) {
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)st;
        AvdPowerDownLocked(Dev);
        return st;
    }

    ExAcquireFastMutex(&Dev->DartLock);
    Dev->Powered = TRUE;
    Dev->DartParked = FALSE;
    AvdDartProgramStreamsLocked(Dev);
    ExReleaseFastMutex(&Dev->DartLock);

    /* Clear any stale DART fault latches from cold power-on. */
    uint32_t dErr = 0u;
    uint64_t dAddr = 0ULL;
    AvdDartCaptureFault(Dev, &dErr, &dAddr);

    if (Dev->Profile && Dev->Profile->UseDirectHost) {
        /* Guard ZwCreateFile against APC_LEVEL if tunable blob was not loaded at PrepareHardware. */
        if (!Dev->TunableLoaded && KeGetCurrentIrql() != PASSIVE_LEVEL) {
            st = STATUS_DEVICE_NOT_READY;
        } else {
            st = AvdKopsiaBootLocked(Dev);
        }
    } else {
        st = AvdFirmwareBootLocked(Dev);
        if (!NT_SUCCESS(st)) {
            st = AvdResetAndRebootLocked(Dev);
        }
    }

    if (!NT_SUCCESS(st)) {
        Dev->Ready = FALSE;
        Dev->LastError = (uint32_t)st;
        if (!Dev->PermanentPark)
            AvdPowerDownLocked(Dev);
        return st;
    }

    Dev->ColdSuspended = FALSE;
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- AVD Submit */

static void
AvdConfigureStreamV5(_Inout_ AVD_DEVICE_STATE *Dev,
                     _In_ uint64_t FifoIova,
                     _In_ uint32_t FifoIdx,
                     _In_ uint32_t VpSlot)
{
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_IOVA_HI + FifoIdx * 4u,
               (uint32_t)(FifoIova >> 32));
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_IOVA_LO + FifoIdx * 4u,
               (uint32_t)(FifoIova & 0xffffffffu));
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_MASK + FifoIdx * 4u, 0u);
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_CACH + FifoIdx * 4u, 0u);
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_INSN_FIFO_XFER + FifoIdx * 4u, 0u);

    uint32_t vpMask = AvdRead32(Dev->Ctrl, AVD_V5_VP_CTRL_CM3_IRQ_MASK + VpSlot * 4u);
    AvdWrite32(Dev->Ctrl, AVD_V5_VP_CTRL_CM3_IRQ_MASK + VpSlot * 4u, vpMask | AVD_VP_CM3_MASK);
    uint32_t ppMask = AvdRead32(Dev->Ctrl, AVD_V5_PP_CTRL_CM3_IRQ_MASK);
    AvdWrite32(Dev->Ctrl, AVD_V5_PP_CTRL_CM3_IRQ_MASK, ppMask | AVD_PP_CM3_MASK);
}

static uint32_t
AvdPickVpLocked(_Inout_ AVD_DEVICE_STATE *Dev, _In_ uint32_t Codec)
{
    static const uint32_t fallback[4] = { 0u, 4u, 8u, 9u };
    if (!Dev->MultiVp || Dev->VpPool[Codec] == 0u)
        return fallback[Codec];

    for (uint32_t n = 0; n < AVDQ_MAX_VPS; ++n) {
        uint32_t vp = (Dev->NextVp[Codec] + n) % AVDQ_MAX_VPS;
        if ((Dev->VpPool[Codec] & (1u << vp)) != 0u) {
            Dev->NextVp[Codec] = (vp + 1u) % AVDQ_MAX_VPS;
            return vp;
        }
    }
    return fallback[Codec];
}

static NTSTATUS
AvdQfwStreamWordsLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                        _In_ const uint32_t *Words,
                        _In_ uint32_t Count)
{
    uint32_t done = 0u;
    uint32_t spinUs = 0u;
    uint32_t fallbackWaitedUs = 0u;
    LARGE_INTEGER freq, t0;
    t0 = KeQueryPerformanceCounter(&freq);
    LONGLONG deadlineTicks = (freq.QuadPart > 0)
        ? (t0.QuadPart + freq.QuadPart) /* 1000 ms wall-clock deadline */
        : 0LL;

    while (done < Count) {
        uint32_t rp = AvdRead32(Dev->Sram, AVDQ_INFO_RP);
        uint32_t used = Dev->RingWp - rp;
        if (used > Dev->RingWords)
            return STATUS_IO_DEVICE_ERROR;

        uint32_t space = Dev->RingWords - used;
        if (rp > Dev->RingWp) {
            uint32_t skip = (Dev->RingWords - (uint32_t)((1ULL << 32) % Dev->RingWords)) %
                            Dev->RingWords;
            space = (space > skip) ? (space - skip) : 0u;
        }
        if (space == 0u) {
            if (spinUs < 3000u) {
                KeStallExecutionProcessor(20);
                spinUs += 20u;
                fallbackWaitedUs += 20u;
            } else {
                if (deadlineTicks > 0) {
                    LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
                    if (now.QuadPart >= deadlineTicks)
                        return STATUS_IO_TIMEOUT;
                } else if (fallbackWaitedUs >= 1000000u) {
                    return STATUS_IO_TIMEOUT;
                }
                AvdDelayUs(200u);
                fallbackWaitedUs += 200u;
            }
            continue;
        }

        uint32_t pos = Dev->RingWp % Dev->RingWords;
        uint32_t rem = Count - done;
        uint32_t tail = Dev->RingWords - pos;
        uint32_t chunk = space;
        if (rem < chunk) chunk = rem;
        if (tail < chunk) chunk = tail;
        uint64_t toWrap = (1ULL << 32) - (uint64_t)Dev->RingWp;
        if (toWrap < (uint64_t)chunk) chunk = (uint32_t)toWrap;

        for (uint32_t i = 0; i < chunk; ++i) {
            AvdWrite32(Dev->Sram, Dev->RingOff + (pos + i) * 4u, Words[done + i]);
        }
        Dev->RingWp += chunk;
        done += chunk;
        KeMemoryBarrier();
        AvdWrite32(Dev->Sram, AVDQ_INFO_WP, Dev->RingWp);
    }

    return STATUS_SUCCESS;
}

static void
AvdReadVpStatus(_In_ AVD_DEVICE_STATE *Dev, _In_ uint32_t Vp, _Out_ uint32_t Out[8])
{
    uint32_t base = 0x1000u | (Vp << 8);
    for (uint32_t i = 0; i < 8u; ++i)
        Out[i] = AvdRead32(Dev->Ctrl, base + i * 4u);
}

static NTSTATUS
AvdKopsiaSubmitLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                      _In_ const AVD_SUBMIT_IN *In,
                      _Out_ AVD_SUBMIT_OUT *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));

    if (!Dev->Ready || !Dev->QfwActive)
        return STATUS_DEVICE_NOT_READY;
    if (In->Codec > APPLE_AVD_CODEC_AV1 ||
        In->ProgWords == 0u || In->ProgWords > APPLE_AVD_MAX_PROG_WORDS)
        return STATUS_INVALID_PARAMETER;
    if ((Dev->Capabilities & (1u << In->Codec)) == 0u)
        return STATUS_NOT_SUPPORTED;

    uint32_t ppKicks = (In->PpKicks == 0u) ? 1u : In->PpKicks;
    uint32_t extra = ppKicks - 1u;
    if (extra > AVDQ_MAX_PP_EXTRA)
        return STATUS_INVALID_PARAMETER;

    uint32_t timeoutMs = (In->TimeoutMs == 0u) ? 2000u : In->TimeoutMs;
    if (timeoutMs > AVD_MAX_SUBMIT_TIMEOUT_MS)
        timeoutMs = AVD_MAX_SUBMIT_TIMEOUT_MS;

    const uint32_t slot = 0u;
    uint32_t vp = AvdPickVpLocked(Dev, In->Codec);
    Out->VpUsed = vp;

    uint32_t cont = AVD_OP_EXEC | AVD_OP_EXEC_FIFO_IDX(slot) |
                    AVD_OP_EXEC_FIFO_MASK(Dev->FifoSlots);
    uint32_t kick = cont | AVD_OP_EXEC_FLAG_START_REV4;

    uint32_t vpPushOff = AVD_KOPSIA_VP_PUSH_BASE + vp * 4u;
    uint32_t vpLimitOff = AVD_KOPSIA_VP_LIMIT_BASE + vp * 4u;
    uint32_t vpLevelOff = AVD_KOPSIA_VP_LEVEL_BASE + vp * 4u;
    uint32_t vpStOff = AVD_KOPSIA_VP_STATUS_BASE + vp * 4u;

    LARGE_INTEGER freq, t0, t1;
    t0 = KeQueryPerformanceCounter(&freq);
    LONGLONG deadlineTicks = (freq.QuadPart > 0)
        ? (t0.QuadPart + ((LONGLONG)timeoutMs * freq.QuadPart) / 1000LL)
        : 0LL;

    AvdConfigureStreamV5(Dev, Dev->InstFifoIova, slot, vp);

    /* Mandatory pre-clear of stale VP & PP status bits before pushing program words. */
    AvdWrite32(Dev->Ctrl, vpStOff, AVD_KOPSIA_STATUS_ALL);
    AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS, AVD_KOPSIA_STATUS_ALL);
    KeMemoryBarrier();

    /* Push instruction words directly into the hardware VP FIFO, pacing on limit/level. */
    uint32_t fifoLimit = AvdRead32(Dev->Ctrl, vpLimitOff);
    for (uint32_t i = 0; i < In->ProgWords; ++i) {
        if (fifoLimit != 0u) {
            uint32_t spins = 0u;
            while (AvdRead32(Dev->Ctrl, vpLevelOff) >= fifoLimit) {
                KeStallExecutionProcessor(1);
                if ((++spins & 0xFFu) == 0u && deadlineTicks > 0) {
                    LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
                    if (now.QuadPart >= deadlineTicks) {
                        Dev->FrameErrors++;
                        Out->Status = 2u;
                        AvdReadVpStatus(Dev, vp, Out->VpStatus);
                        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
                        return STATUS_SUCCESS;
                    }
                }
            }
        }
        AvdWrite32(Dev->Ctrl, vpPushOff, In->Words[i]);
    }
    KeMemoryBarrier();

    /* Two-stage polled completion: VP done -> kick PP -> PP done. */
    BOOLEAN ppKicked = FALSE;
    BOOLEAN completed = FALSE;
    BOOLEAN hwError = FALSE;
    uint32_t lastVps = 0u;
    uint32_t lastPps = 0u;
    uint32_t spinUs = 0u;

    for (;;) {
        uint32_t vps = AvdRead32(Dev->Ctrl, vpStOff);
        uint32_t pps = AvdRead32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS);
        lastVps = vps;
        lastPps = pps;

        if (((vps | pps) & (AVD_KOPSIA_STATUS_ABORT | AVD_KOPSIA_STATUS_ERROR)) != 0u) {
            AvdWrite32(Dev->Ctrl, vpStOff, vps & AVD_KOPSIA_STATUS_ALL);
            AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS, pps & AVD_KOPSIA_STATUS_ALL);
            hwError = TRUE;
            break;
        }

        if (!ppKicked && (vps & AVD_KOPSIA_STATUS_DONE) != 0u) {
            AvdWrite32(Dev->Ctrl, vpStOff, AVD_KOPSIA_STATUS_DONE);
            AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_KICK, kick);
            for (uint32_t k = 0; k < extra; ++k)
                AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_KICK, cont);
            KeMemoryBarrier();
            ppKicked = TRUE;
            continue;
        }

        if (ppKicked && (pps & AVD_KOPSIA_STATUS_DONE) != 0u) {
            AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS, AVD_KOPSIA_STATUS_DONE);
            completed = TRUE;
            break;
        }

        if (spinUs < 5000u) {
            KeStallExecutionProcessor(5);
            spinUs += 5u;
        } else {
            LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
            if (deadlineTicks > 0 && now.QuadPart >= deadlineTicks)
                break;
            AvdDelayUs(200u);
        }
    }

    t1 = KeQueryPerformanceCounter(NULL);
    if (freq.QuadPart > 0) {
        Out->ElapsedUs = (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / freq.QuadPart);
    }
    Out->NotifyWord = ((lastPps & 0xffffu) << 16) | (lastVps & 0xffffu);

    if (hwError) {
        Dev->FrameErrors++;
        Out->Status = 1u;
        Out->DescStatus = 1u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        return STATUS_SUCCESS;
    }

    if (!completed) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdWrite32(Dev->Ctrl, vpStOff, AVD_KOPSIA_STATUS_ALL);
        AvdWrite32(Dev->Ctrl, AVD_KOPSIA_PP_STATUS, AVD_KOPSIA_STATUS_ALL);
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        return STATUS_SUCCESS;
    }

    AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
    Dev->FramesDecoded++;
    Out->Status = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdSubmitLocked(_Inout_ AVD_DEVICE_STATE *Dev,
                _In_ const AVD_SUBMIT_IN *In,
                _Out_ AVD_SUBMIT_OUT *Out)
{
    if (Dev->Profile && Dev->Profile->UseDirectHost)
        return AvdKopsiaSubmitLocked(Dev, In, Out);

    RtlZeroMemory(Out, sizeof(*Out));

    if (!Dev->Ready || !Dev->QfwActive)
        return STATUS_DEVICE_NOT_READY;
    if (In->Codec > APPLE_AVD_CODEC_AV1 ||
        In->ProgWords == 0u || In->ProgWords > APPLE_AVD_MAX_PROG_WORDS)
        return STATUS_INVALID_PARAMETER;
    if ((Dev->Capabilities & (1u << In->Codec)) == 0u)
        return STATUS_NOT_SUPPORTED;

    uint32_t ppKicks = (In->PpKicks == 0u) ? 1u : In->PpKicks;
    uint32_t extra = ppKicks - 1u;
    if (extra > AVDQ_MAX_PP_EXTRA)
        return STATUS_INVALID_PARAMETER;

    uint32_t timeoutMs = (In->TimeoutMs == 0u) ? 2000u : In->TimeoutMs;
    if (timeoutMs > AVD_MAX_SUBMIT_TIMEOUT_MS)
        timeoutMs = AVD_MAX_SUBMIT_TIMEOUT_MS;

    /* Ensure AP -> CM3 mailbox 0 has room. */
    for (uint32_t i = 0; i < 500u; ++i) {
        if ((AvdRead32(Dev->Mbox, AVD_REG_MBOX0_STATUS) & AVD_MBOX_STATUS_EMPTY) != 0u)
            break;
        KeStallExecutionProcessor(10);
    }
    if ((AvdRead32(Dev->Mbox, AVD_REG_MBOX0_STATUS) & AVD_MBOX_STATUS_EMPTY) == 0u) {
        uint32_t vp = AvdPickVpLocked(Dev, In->Codec);
        Dev->FrameErrors++;
        Out->Status = 2u;
        Out->VpUsed = vp;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS;
    }

    /* Use slot 0 / FIFO 0 (serialized under HwLock). */
    const uint32_t slot = 0u;
    uint32_t vp = AvdPickVpLocked(Dev, In->Codec);
    Dev->TagSeq++;
    if ((Dev->TagSeq & 0x0fffffffu) == 0u)
        Dev->TagSeq = 1u;
    uint32_t tag = (Dev->TagSeq << 4) | slot;

    uint32_t cont = AVD_OP_EXEC | AVD_OP_EXEC_FIFO_IDX(slot) |
                    AVD_OP_EXEC_FIFO_MASK(Dev->FifoSlots);
    uint32_t kick = cont | AVD_OP_EXEC_FLAG_START_REV4;

    LARGE_INTEGER freq, t0, t1;
    t0 = KeQueryPerformanceCounter(&freq);

    AvdConfigureStreamV5(Dev, Dev->InstFifoIova, slot, vp);

    uint32_t descOff = AVDQ_RING_OFFSET + slot * AVDQ_DESC_BYTES;
    AvdWrite32(Dev->Sram, descOff + D_MAGIC, AVDQ_MAGIC);
    AvdWrite32(Dev->Sram, descOff + D_TAG, tag);
    AvdWrite32(Dev->Sram, descOff + D_CODEC, In->Codec);
    AvdWrite32(Dev->Sram, descOff + D_VP, vp);
    AvdWrite32(Dev->Sram, descOff + D_PROG_LO, Dev->RingWp);
    AvdWrite32(Dev->Sram, descOff + D_PROG_HI, 0u);
    AvdWrite32(Dev->Sram, descOff + D_WORDS, In->ProgWords);
    AvdWrite32(Dev->Sram, descOff + D_KICK, kick);
    AvdWrite32(Dev->Sram, descOff + D_STATUS, 0u);
    AvdWrite32(Dev->Sram, descOff + D_CTAG, 0u);
    AvdWrite32(Dev->Sram, descOff + D_FLAGS, AVDQ_FLAG_SRAM);
    AvdWrite32(Dev->Sram, descOff + D_PP_EXTRA, extra);
    AvdWrite32(Dev->Sram, descOff + D_PP_CONT, extra ? cont : 0u);
    AvdWrite32(Dev->Sram, descOff + D_RSVD0, 0u);
    AvdWrite32(Dev->Sram, descOff + D_RSVD1, 0u);
    AvdWrite32(Dev->Sram, descOff + D_STATE, AVDQ_STATE_SUBMITTED);
    KeMemoryBarrier();
    (void)AvdRead32(Dev->Sram, descOff + D_STATE);

    /* Ring CM3 doorbell with descriptor aperture address. */
    AvdWrite32(Dev->Mbox, AVD_REG_MBOX0_SEND, Dev->Profile->ExpectedAperture + descOff);

    /* Stream instruction words into SRAM ring while CM3 feeds VP FIFO. */
    NTSTATUS streamSt = AvdQfwStreamWordsLocked(Dev, In->Words, In->ProgWords);

    Out->VpUsed = vp;

    if (!NT_SUCCESS(streamSt)) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS; /* return rich diagnostics in Out */
    }

    /* Poll mailbox 1 for PP completion notification using wall-clock QPC deadline. */
    BOOLEAN gotFinal = FALSE;
    uint32_t notifyWord = 0u;
    uint32_t spinUs = 0u;
    LONGLONG deadlineTicks = (freq.QuadPart > 0)
        ? (t0.QuadPart + ((LONGLONG)timeoutMs * freq.QuadPart) / 1000LL)
        : 0LL;

    for (;;) {
        uint32_t mboxSt = AvdRead32(Dev->Mbox, AVD_REG_MBOX1_STATUS);
        if ((mboxSt & AVD_MBOX_STATUS_EMPTY) == 0u) {
            uint32_t w = AvdRead32(Dev->Mbox, AVD_REG_MBOX1_RETRIEVE);
            AvdWrite32(Dev->Mbox, AVD_REG_MBOX_IRQ_CLR, AVD_MBOX1_NOT_EMPTY);
            if ((w & AVDQ_NOTIFY_MASK) == AVDQ_VP_NOTIFY) {
                /* Optional VP-done notice; keep waiting for PP completion. */
                continue;
            }
            notifyWord = w;
            gotFinal = TRUE;
            break;
        }

        if (spinUs < 3000u) {
            KeStallExecutionProcessor(5);
            spinUs += 5u;
        } else {
            LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
            if (deadlineTicks > 0 && now.QuadPart >= deadlineTicks)
                break;
            AvdDelayMs(1u);
        }
    }

    t1 = KeQueryPerformanceCounter(NULL);
    if (freq.QuadPart > 0) {
        Out->ElapsedUs = (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / freq.QuadPart);
    }

    if (!gotFinal) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS;
    }

    Out->NotifyWord = notifyWord;

    if ((notifyWord & AVDQ_NOTIFY_MASK) != AVDQ_NOTIFY || (notifyWord & 0xfu) != slot) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS;
    }

    uint32_t dState = AvdRead32(Dev->Sram, descOff + D_STATE);
    uint32_t dStatus = AvdRead32(Dev->Sram, descOff + D_STATUS);
    uint32_t dCtag = AvdRead32(Dev->Sram, descOff + D_CTAG);
    Out->DescStatus = dStatus;

    if (dState != AVDQ_STATE_COMPLETE || dCtag != tag || ((dCtag ^ notifyWord) & 0xfff0u) != 0u) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS;
    }

    AvdWrite32(Dev->Sram, descOff + D_STATE, 0u);

    if (dStatus > 1u) {
        Dev->FrameErrors++;
        Out->Status = 2u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        (void)AvdResetAndRebootLocked(Dev);
        return STATUS_SUCCESS;
    }

    if (dStatus == 1u) {
        Dev->FrameErrors++;
        Out->Status = 1u;
        AvdReadVpStatus(Dev, vp, Out->VpStatus);
        AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
        return STATUS_SUCCESS;
    }

    /* Check if any silent DART fault occurred during decode. */
    AvdDartCaptureFault(Dev, &Out->DartError, &Out->DartFaultAddr);
    Dev->FramesDecoded++;
    Out->Status = 0u;
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- User DMA Buffers */

static BOOLEAN
AvdCallerIsAdmin(VOID)
{
    SECURITY_SUBJECT_CONTEXT subject;
    PACCESS_TOKEN token;
    BOOLEAN isAdmin = FALSE;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;

    SeCaptureSubjectContext(&subject);
    SeLockSubjectContext(&subject);
    token = (subject.ClientToken != NULL) ? subject.ClientToken : subject.PrimaryToken;
    if (token != NULL &&
        (subject.ClientToken == NULL || subject.ImpersonationLevel >= SecurityImpersonation)) {
        isAdmin = SeTokenIsAdmin(token);
    }
    SeUnlockSubjectContext(&subject);
    SeReleaseSubjectContext(&subject);
    return isAdmin;
}

/* Caller holds Ctx->Lock in the caller's process context (<= APC_LEVEL). */
static void
AvdUnmapUserBufInCallerCtx(_Inout_ AVD_USER_BUF *Buf)
{
    if (Buf->UserVa && Buf->Mdl &&
        Buf->MappedProcess != NULL &&
        Buf->MappedProcess == PsGetCurrentProcess()) {
        MmUnmapLockedPages(Buf->UserVa, Buf->Mdl);
        Buf->UserVa = NULL;
    }
}

/*
 * Releases a detached AVD_USER_BUF. When QuiesceHw is TRUE, the caller must NOT
 * hold Ctx->Lock; this acquires HwLock -> DartLock to guarantee any in-flight
 * decode finishes before unmapping DART PTEs, recycling the IOVA, or freeing
 * physical backing pages, without waking an idle-powered-off decoder.
 */
static void
AvdFreeUserBufHardware(_Inout_ AVD_DEVICE_STATE *Dev,
                       _Inout_opt_ AVD_HANDLE_CTX *OwnerCtx,
                       _Inout_ AVD_USER_BUF *Buf,
                       _In_ BOOLEAN HardwareActive,
                       _In_ BOOLEAN QuiesceHw)
{
    if (Buf->Handle == 0u)
        return;

    if (Buf->UserVa && Buf->Mdl) {
        if (Buf->MappedProcess != NULL && Buf->MappedProcess == PsGetCurrentProcess()) {
            MmUnmapLockedPages(Buf->UserVa, Buf->Mdl);
            Buf->UserVa = NULL;
        } else if (Buf->MappedProcess != NULL &&
                   KeGetCurrentIrql() == PASSIVE_LEVEL &&
                   PsGetProcessExitStatus(Buf->MappedProcess) == STATUS_PENDING) {
            KAPC_STATE apcState;
            KeStackAttachProcess(Buf->MappedProcess, &apcState);
            MmUnmapLockedPages(Buf->UserVa, Buf->Mdl);
            KeUnstackDetachProcess(&apcState);
            Buf->UserVa = NULL;
        }
    }

    if (Buf->Iova != 0u) {
        if (HardwareActive) {
            if (QuiesceHw)
                ExAcquireFastMutex(&Dev->HwLock);
            ExAcquireFastMutex(&Dev->DartLock);
            if (Buf->HwGen == Dev->HwGen) {
                if (Dev->Dart && Dev->DartRoot) {
                    AvdDartUnmapLocked(Dev, Buf->Iova, Buf->Size);
                    AvdIovaFreeLocked(Dev, Buf->Iova, Buf->Size);
                }
                if (Dev->TotalUserDmaBytes >= Buf->Size)
                    Dev->TotalUserDmaBytes -= Buf->Size;
                else
                    Dev->TotalUserDmaBytes = 0ULL;
                if (Dev->TotalUserDmaBufs > 0u)
                    Dev->TotalUserDmaBufs--;
                if (OwnerCtx && OwnerCtx->DartBufGen == Dev->HwGen && OwnerCtx->DartBufCount > 0u)
                    OwnerCtx->DartBufCount--;
            }
            ExReleaseFastMutex(&Dev->DartLock);
            if (QuiesceHw)
                ExReleaseFastMutex(&Dev->HwLock);
        }
        Buf->Iova = 0u;
    }

    if (Buf->Mdl) {
        if (Buf->MdlOwnsPages) {
            MmFreePagesFromMdl(Buf->Mdl);
            ExFreePool(Buf->Mdl);
        } else {
            IoFreeMdl(Buf->Mdl);
        }
        Buf->Mdl = NULL;
    }
    if (Buf->ContigAlloc) {
        MmFreeContiguousMemory(Buf->ContigAlloc);
        Buf->ContigAlloc = NULL;
        Buf->ContigAllocSize = 0;
    }
    if (Buf->Chunks) {
        for (ULONG i = 0; i < Buf->ChunkCount; ++i) {
            if (Buf->Chunks[i]) {
                MmFreeContiguousMemory(Buf->Chunks[i]);
            }
        }
        ExFreePoolWithTag(Buf->Chunks, AVD_POOL_TAG);
        Buf->Chunks = NULL;
        Buf->ChunkCount = 0;
    }
    if (Buf->MappedProcess) {
        ObDereferenceObject(Buf->MappedProcess);
        Buf->MappedProcess = NULL;
    }

    RtlZeroMemory(Buf, sizeof(*Buf));
}

/* DART needs consecutive PFNs within each 16 KiB page, not across pages. */
static NTSTATUS
AvdMapUserMdl(_Inout_ AVD_DEVICE_STATE *Dev, _In_ const AVD_USER_BUF *Buf)
{
    const uint32_t perPage = AVD_DART_PAGE_SIZE / PAGE_SIZE;
    const uint32_t count = (uint32_t)(Buf->Size / AVD_DART_PAGE_SIZE);
    PMDL mdl = Buf->Mdl;
    if (MmGetMdlByteOffset(mdl) != 0 || MmGetMdlByteCount(mdl) != Buf->Size)
        return STATUS_INVALID_ADDRESS;

    uint64_t *phys = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*phys) * count, AVD_POOL_TAG);
    if (!phys)
        return STATUS_INSUFFICIENT_RESOURCES;

    NTSTATUS st = STATUS_INVALID_ADDRESS;
    PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
    for (uint32_t i = 0; i < count; ++i) {
        PPFN_NUMBER run = pfns + i * perPage;
        uint64_t first = (uint64_t)run[0];
        if ((first % perPage) != 0 || first > (~0ULL >> PAGE_SHIFT))
            goto out;
        for (uint32_t j = 1; j < perPage; ++j) {
            if ((uint64_t)run[j] != first + j)
                goto out;
        }
        phys[i] = first << PAGE_SHIFT;
    }

    ExAcquireFastMutex(&Dev->DartLock);
    st = AvdDartMapPagesLocked(Dev, Buf->Iova, phys, count);
    ExReleaseFastMutex(&Dev->DartLock);
out:
    ExFreePoolWithTag(phys, AVD_POOL_TAG);
    return st;
}

static NTSTATUS
AvdAllocUserBuf(_Inout_ AVD_DEVICE_STATE *Dev,
                _Inout_ AVD_HANDLE_CTX *Ctx,
                _In_ uint64_t ReqSize,
                _Out_ AVD_ALLOC_BUF_OUT *Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    if (!Dev->HardwarePrepared || !Dev->Ready)
        return STATUS_DEVICE_NOT_READY;
    if (ReqSize == 0u || ReqSize > (64ULL * 1024ULL * 1024ULL))
        return STATUS_INVALID_PARAMETER;

    uint64_t rounded = (ReqSize + AVD_DART_PAGE_SIZE - 1ULL) & ~(uint64_t)(AVD_DART_PAGE_SIZE - 1ULL);
    uint32_t pages16k = (uint32_t)(rounded >> AVD_DART_PAGE_SHIFT);

    ExAcquireFastMutex(&Ctx->Lock);
    if (Ctx->Closing) {
        ExReleaseFastMutex(&Ctx->Lock);
        return STATUS_FILE_CLOSED;
    }
    if (Ctx->OwnerProcess != NULL && Ctx->OwnerProcess != PsGetCurrentProcess()) {
        ExReleaseFastMutex(&Ctx->Lock);
        return STATUS_ACCESS_DENIED;
    }
    if (rounded > AVD_MAX_DMA_BYTES_PER_HANDLE ||
        Ctx->AllocatedBytes > AVD_MAX_DMA_BYTES_PER_HANDLE - rounded) {
        ExReleaseFastMutex(&Ctx->Lock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (!Ctx->Bufs) {
        Ctx->Bufs = (AVD_USER_BUF *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            sizeof(AVD_USER_BUF) * APPLE_AVD_MAX_BUFS_PER_HANDLE,
            AVD_POOL_TAG);
        if (!Ctx->Bufs) {
            ExReleaseFastMutex(&Ctx->Lock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    AVD_USER_BUF *slot = NULL;
    for (uint32_t i = 0; i < APPLE_AVD_MAX_BUFS_PER_HANDLE; ++i) {
        if (Ctx->Bufs[i].Handle == 0u) {
            slot = &Ctx->Bufs[i];
            break;
        }
    }
    if (!slot) {
        ExReleaseFastMutex(&Ctx->Lock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    AVD_USER_BUF tmp;
    RtlZeroMemory(&tmp, sizeof(tmp));
    tmp.Size = rounded;

    NTSTATUS st = STATUS_SUCCESS;
    uint64_t iova = 0;
    uint64_t paLimit = 0ULL;
    uint64_t handle = 0ULL;
    uint64_t hwGen = 0ULL;

    ExAcquireFastMutex(&Dev->DartLock);
    if (!Dev->HardwarePrepared || !Dev->Dart || !Dev->DartRoot || !Dev->Profile ||
        Dev->DartPaLimit == 0ULL) {
        st = STATUS_DEVICE_NOT_READY;
    } else if (Dev->TotalUserDmaBufs >= AVD_MAX_BUFS_GLOBAL ||
               rounded > AVD_MAX_DMA_BYTES_GLOBAL ||
               Dev->TotalUserDmaBytes > AVD_MAX_DMA_BYTES_GLOBAL - rounded) {
        st = STATUS_INSUFFICIENT_RESOURCES;
    } else {
        paLimit = Dev->DartPaLimit;
        st = AvdIovaAllocLocked(Dev, rounded, &iova);
        if (NT_SUCCESS(st)) {
            handle = ++Dev->NextBufHandle;
            hwGen = Dev->HwGen;
            Dev->TotalUserDmaBytes += rounded;
            Dev->TotalUserDmaBufs++;
            if (Ctx->DartBufGen != hwGen) {
                Ctx->DartBufGen = hwGen;
                Ctx->DartBufCount = 0u;
            }
            Ctx->DartBufCount++;
        }
    }
    ExReleaseFastMutex(&Dev->DartLock);
    if (!NT_SUCCESS(st)) {
        ExReleaseFastMutex(&Ctx->Lock);
        return st;
    }
    tmp.Iova = iova;
    tmp.Handle = handle;
    tmp.HwGen = hwGen;

    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(paLimit - 1ULL);
    boundary.QuadPart = 0;

    /* A large contiguous allocation can spend multiple frame intervals looking
     * for a run at decoder startup. Request zeroed, aligned DART pages in one
     * call. Keep the old allocator for small buffers and low-memory fallback. */
    if (rounded >= 1024ULL * 1024ULL) {
        PHYSICAL_ADDRESS chunk;
        chunk.QuadPart = AVD_DART_PAGE_SIZE;
        tmp.Mdl = MmAllocatePagesForMdlEx(
            low, high, chunk, (SIZE_T)rounded, MmCached,
            MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS | MM_ALLOCATE_FULLY_REQUIRED);
    }

    SIZE_T allocBytes = (SIZE_T)(rounded + AVD_DART_PAGE_SIZE);
    PVOID contig = NULL;
    if (tmp.Mdl) {
        tmp.MdlOwnsPages = TRUE;
        st = AvdMapUserMdl(Dev, &tmp);
        if (!NT_SUCCESS(st)) {
            AvdFreeUserBufHardware(Dev, Ctx, &tmp, TRUE, FALSE);
            ExReleaseFastMutex(&Ctx->Lock);
            return st;
        }
    } else if ((contig = MmAllocateContiguousNodeMemory(
                    allocBytes, low, high, boundary, PAGE_READWRITE, MM_ANY_NODE_OK)) != NULL) {
        RtlZeroMemory(contig, allocBytes);
        PHYSICAL_ADDRESS p = MmGetPhysicalAddress(contig);
        uint64_t alignedPhys = ((uint64_t)p.QuadPart + AVD_DART_PAGE_SIZE - 1ULL) &
                               ~(uint64_t)(AVD_DART_PAGE_SIZE - 1ULL);
        uint64_t delta = alignedPhys - (uint64_t)p.QuadPart;
        PVOID alignedVa = (PUCHAR)contig + delta;

        tmp.ContigAlloc = contig;
        tmp.ContigAllocSize = allocBytes;

        ExAcquireFastMutex(&Dev->DartLock);
        st = AvdDartMapContigLocked(Dev, iova, alignedPhys, rounded);
        ExReleaseFastMutex(&Dev->DartLock);
        if (!NT_SUCCESS(st)) {
            AvdFreeUserBufHardware(Dev, Ctx, &tmp, TRUE, FALSE);
            ExReleaseFastMutex(&Ctx->Lock);
            return st;
        }

        tmp.Mdl = IoAllocateMdl(alignedVa, (ULONG)rounded, FALSE, FALSE, NULL);
        if (!tmp.Mdl) {
            AvdFreeUserBufHardware(Dev, Ctx, &tmp, TRUE, FALSE);
            ExReleaseFastMutex(&Ctx->Lock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        MmBuildMdlForNonPagedPool(tmp.Mdl);
    } else {
        /* Fragmentation-proof fallback: individual 16 KiB aligned NX chunks + single PFN MDL. */
        boundary.QuadPart = AVD_DART_PAGE_SIZE;
        tmp.Chunks = (PVOID *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(PVOID) * pages16k, AVD_POOL_TAG);
        uint64_t *physArr = (uint64_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(uint64_t) * pages16k, AVD_POOL_TAG);
        if (!tmp.Chunks || !physArr) {
            if (physArr) ExFreePoolWithTag(physArr, AVD_POOL_TAG);
            AvdFreeUserBufHardware(Dev, Ctx, &tmp, TRUE, FALSE);
            ExReleaseFastMutex(&Ctx->Lock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        for (uint32_t i = 0; i < pages16k; ++i) {
            PVOID ch = MmAllocateContiguousNodeMemory(
                AVD_DART_PAGE_SIZE, low, high, boundary, PAGE_READWRITE, MM_ANY_NODE_OK);
            if (!ch) {
                ExFreePoolWithTag(physArr, AVD_POOL_TAG);
                AvdFreeUserBufHardware(Dev, Ctx, &tmp, TRUE, FALSE);
                ExReleaseFastMutex(&Ctx->Lock);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            RtlZeroMemory(ch, AVD_DART_PAGE_SIZE);
            tmp.Chunks[i] = ch;
            tmp.ChunkCount = i + 1u;
            physArr[i] = (uint64_t)MmGetPhysicalAddress(ch).QuadPart;
        }

        ExAcquireFastMutex(&Dev->DartLock);
        st = AvdDartMapPagesLocked(Dev, iova, physArr, pages16k);
        ExReleaseFastMutex(&Dev->DartLock);
        if (!NT_SUCCESS(st)) {
            ExFreePoolWithTag(physArr, AVD_POOL_TAG);
            AvdFreeUserBufHardware(Dev, Ctx, &tmp, TRUE, FALSE);
            ExReleaseFastMutex(&Ctx->Lock);
            return st;
        }

        tmp.Mdl = IoAllocateMdl(NULL, (ULONG)rounded, FALSE, FALSE, NULL);
        if (!tmp.Mdl) {
            ExFreePoolWithTag(physArr, AVD_POOL_TAG);
            AvdFreeUserBufHardware(Dev, Ctx, &tmp, TRUE, FALSE);
            ExReleaseFastMutex(&Ctx->Lock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        PPFN_NUMBER pfnArray = MmGetMdlPfnArray(tmp.Mdl);
        for (uint32_t i = 0; i < pages16k; ++i) {
            PFN_NUMBER basePfn = (PFN_NUMBER)(physArr[i] >> PAGE_SHIFT);
            for (uint32_t sub = 0; sub < (AVD_DART_PAGE_SIZE / PAGE_SIZE); ++sub) {
                pfnArray[i * (AVD_DART_PAGE_SIZE / PAGE_SIZE) + sub] = basePfn + sub;
            }
        }
        tmp.Mdl->MdlFlags |= MDL_PAGES_LOCKED;
        ExFreePoolWithTag(physArr, AVD_POOL_TAG);
    }

    __try {
        tmp.UserVa = MmMapLockedPagesSpecifyCache(
            tmp.Mdl, UserMode, MmCached, NULL, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        tmp.UserVa = NULL;
        st = GetExceptionCode();
    }

    if (!tmp.UserVa) {
        if (NT_SUCCESS(st)) st = STATUS_INSUFFICIENT_RESOURCES;
        AvdFreeUserBufHardware(Dev, Ctx, &tmp, TRUE, FALSE);
        ExReleaseFastMutex(&Ctx->Lock);
        return st;
    }

    tmp.MappedProcess = PsGetCurrentProcess();
    if (tmp.MappedProcess)
        ObReferenceObject(tmp.MappedProcess);

    *slot = tmp;
    Ctx->AllocatedBytes += tmp.Size;
    Out->Handle = tmp.Handle;
    Out->Iova = tmp.Iova;
    Out->UserVa = (uint64_t)(uintptr_t)tmp.UserVa;
    Out->Size = tmp.Size;

    ExReleaseFastMutex(&Ctx->Lock);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- KMDF File & I/O Dispatch */

static VOID
AvdDrainHandleBufs(_Inout_ AVD_HANDLE_CTX *Ctx,
                   _In_ BOOLEAN InProcessCtx,
                   _In_ BOOLEAN HardwareActive)
{
    BOOLEAN syncedHw = FALSE;

    ExAcquireFastMutex(&Ctx->Lock);
    Ctx->Closing = TRUE;
    if (Ctx->CountedOpen) {
        Ctx->CountedOpen = FALSE;
        InterlockedDecrement(&g_Avd.OpenHandleCount);
    }
    for (;;) {
        AVD_USER_BUF local;
        BOOLEAN found = FALSE;
        if (Ctx->Bufs != NULL) {
            for (uint32_t i = 0; i < APPLE_AVD_MAX_BUFS_PER_HANDLE; ++i) {
                if (Ctx->Bufs[i].Handle != 0u) {
                    if (InProcessCtx)
                        AvdUnmapUserBufInCallerCtx(&Ctx->Bufs[i]);
                    local = Ctx->Bufs[i];
                    RtlZeroMemory(&Ctx->Bufs[i], sizeof(Ctx->Bufs[i]));
                    if (Ctx->AllocatedBytes >= local.Size)
                        Ctx->AllocatedBytes -= local.Size;
                    else
                        Ctx->AllocatedBytes = 0ULL;
                    found = TRUE;
                    break;
                }
            }
        }
        ExReleaseFastMutex(&Ctx->Lock);
        if (!found)
            break;
        AvdFreeUserBufHardware(&g_Avd, Ctx, &local, HardwareActive, TRUE);
        syncedHw = TRUE;
        ExAcquireFastMutex(&Ctx->Lock);
    }

    /* Guarantee visibility of Ctx->Closing and drain any in-flight SUBMIT on
     * this handle even when it held zero buffers at cleanup time. */
    if (!syncedHw && HardwareActive) {
        ExAcquireFastMutex(&g_Avd.HwLock);
        ExReleaseFastMutex(&g_Avd.HwLock);
    }
}

static VOID
AvdEvtDeviceFileCreate(_In_ WDFDEVICE Device,
                       _In_ WDFREQUEST Request,
                       _In_ WDFFILEOBJECT FileObject)
{
    UNREFERENCED_PARAMETER(Device);

    LONG openCount = InterlockedIncrement(&g_Avd.OpenHandleCount);
    if (openCount > (LONG)AVD_MAX_OPEN_HANDLES) {
        InterlockedDecrement(&g_Avd.OpenHandleCount);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    AVD_HANDLE_CTX *ctx = (AVD_HANDLE_CTX *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(AVD_HANDLE_CTX), AVD_POOL_TAG);
    if (!ctx) {
        InterlockedDecrement(&g_Avd.OpenHandleCount);
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    ExInitializeFastMutex(&ctx->Lock);
    ctx->OwnerProcess = PsGetCurrentProcess();
    if (ctx->OwnerProcess)
        ObReferenceObject(ctx->OwnerProcess);
    ctx->CountedOpen = TRUE;
    AvdGetFileCtx(FileObject)->Handle = ctx;
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID
AvdEvtFileCleanup(_In_ WDFFILEOBJECT FileObject)
{
    AVD_FILE_CTX *fctx = AvdGetFileCtx(FileObject);
    AVD_HANDLE_CTX *ctx = fctx ? fctx->Handle : NULL;
    if (!ctx)
        return;

    BOOLEAN hasHw = ExAcquireRundownProtection(&g_Avd.HwRundown);
    /* Runs in the closing process context: unmap all user views synchronously. */
    AvdDrainHandleBufs(ctx, TRUE, hasHw);
    if (hasHw)
        ExReleaseRundownProtection(&g_Avd.HwRundown);
}

static VOID
AvdEvtFileClose(_In_ WDFFILEOBJECT FileObject)
{
    AVD_FILE_CTX *fctx = AvdGetFileCtx(FileObject);
    AVD_HANDLE_CTX *ctx = fctx ? fctx->Handle : NULL;
    if (!ctx)
        return;

    fctx->Handle = NULL;
    BOOLEAN hasHw = ExAcquireRundownProtection(&g_Avd.HwRundown);
    AvdDrainHandleBufs(ctx, FALSE, hasHw);
    if (hasHw)
        ExReleaseRundownProtection(&g_Avd.HwRundown);

    if (ctx->OwnerProcess) {
        ObDereferenceObject(ctx->OwnerProcess);
        ctx->OwnerProcess = NULL;
    }
    if (ctx->Bufs) {
        ExFreePoolWithTag(ctx->Bufs, AVD_POOL_TAG);
        ctx->Bufs = NULL;
    }
    ExFreePoolWithTag(ctx, AVD_POOL_TAG);
}

static VOID
AvdEvtIoInCallerContext(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);

    if (params.Type != WdfRequestTypeDeviceControl) {
        NTSTATUS enqSt = WdfDeviceEnqueueRequest(Device, Request);
        if (!NT_SUCCESS(enqSt))
            WdfRequestComplete(Request, enqSt);
        return;
    }

    ULONG code = params.Parameters.DeviceIoControl.IoControlCode;
    if (code == IOCTL_AVD_RESET) {
        /* Enforce caller privilege in caller thread context (never on a SYSTEM queue worker). */
        if (WdfRequestGetRequestorMode(Request) != KernelMode && !AvdCallerIsAdmin()) {
            WdfRequestCompleteWithInformation(Request, STATUS_ACCESS_DENIED, 0);
            return;
        }
        NTSTATUS enqSt = WdfDeviceEnqueueRequest(Device, Request);
        if (!NT_SUCCESS(enqSt))
            WdfRequestComplete(Request, enqSt);
        return;
    }

    if (code != IOCTL_AVD_ALLOC_BUF && code != IOCTL_AVD_FREE_BUF) {
        NTSTATUS enqSt = WdfDeviceEnqueueRequest(Device, Request);
        if (!NT_SUCCESS(enqSt))
            WdfRequestComplete(Request, enqSt);
        return;
    }

    if (WdfRequestGetRequestorMode(Request) != UserMode) {
        WdfRequestCompleteWithInformation(Request, STATUS_ACCESS_DENIED, 0);
        return;
    }

    WDFFILEOBJECT fo = WdfRequestGetFileObject(Request);
    AVD_HANDLE_CTX *ctx = fo ? AvdGetFileCtx(fo)->Handle : NULL;
    if (!ctx) {
        WdfRequestCompleteWithInformation(Request, STATUS_INVALID_HANDLE, 0);
        return;
    }
    if (ctx->OwnerProcess != NULL && ctx->OwnerProcess != PsGetCurrentProcess()) {
        WdfRequestCompleteWithInformation(Request, STATUS_ACCESS_DENIED, 0);
        return;
    }

    NTSTATUS status = STATUS_INVALID_PARAMETER;
    ULONG_PTR info = 0;

    if (code == IOCTL_AVD_ALLOC_BUF) {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(AVD_ALLOC_BUF_IN), &inBuf, NULL)) ||
            !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(AVD_ALLOC_BUF_OUT), &outBuf, NULL))) {
            WdfRequestCompleteWithInformation(Request, STATUS_INVALID_PARAMETER, 0);
            return;
        }

        AVD_ALLOC_BUF_IN req = *(const AVD_ALLOC_BUF_IN *)inBuf;
        AVD_ALLOC_BUF_OUT res;

        if (!ExAcquireRundownProtection(&g_Avd.HwRundown)) {
            WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0);
            return;
        }

        /* A buffer needs only the page tables, so an idle decoder stays off. */
        ExAcquireFastMutex(&g_Avd.HwLock);
        if (!g_Avd.HardwarePrepared || g_Avd.Suspended) {
            status = STATUS_DEVICE_NOT_READY;
        } else {
            status = STATUS_SUCCESS;
            if (!g_Avd.Ready)
                status = AvdEnsureResumedLocked(&g_Avd);
        }
        ExReleaseFastMutex(&g_Avd.HwLock);

        if (NT_SUCCESS(status))
            status = AvdAllocUserBuf(&g_Avd, ctx, req.Size, &res);

        ExReleaseRundownProtection(&g_Avd.HwRundown);

        if (NT_SUCCESS(status)) {
            *(AVD_ALLOC_BUF_OUT *)outBuf = res;
            info = sizeof(AVD_ALLOC_BUF_OUT);
        }
        WdfRequestCompleteWithInformation(Request, status, info);
        return;
    }

    /* IOCTL_AVD_FREE_BUF: unmaps UserVa in caller context, then quiesces HW before DART unmap. */
    PVOID inBuf = NULL;
    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(AVD_FREE_BUF_IN), &inBuf, NULL))) {
        WdfRequestCompleteWithInformation(Request, STATUS_INVALID_PARAMETER, 0);
        return;
    }

    uint64_t handle = ((const AVD_FREE_BUF_IN *)inBuf)->Handle;
    BOOLEAN hasHw = ExAcquireRundownProtection(&g_Avd.HwRundown);
    AVD_USER_BUF local;
    BOOLEAN found = FALSE;
    RtlZeroMemory(&local, sizeof(local));

    ExAcquireFastMutex(&ctx->Lock);
    if (ctx->Bufs != NULL) {
        for (uint32_t i = 0; i < APPLE_AVD_MAX_BUFS_PER_HANDLE; ++i) {
            if (ctx->Bufs[i].Handle == handle && handle != 0u) {
                AvdUnmapUserBufInCallerCtx(&ctx->Bufs[i]);
                local = ctx->Bufs[i];
                RtlZeroMemory(&ctx->Bufs[i], sizeof(ctx->Bufs[i]));
                if (ctx->AllocatedBytes >= local.Size)
                    ctx->AllocatedBytes -= local.Size;
                else
                    ctx->AllocatedBytes = 0ULL;
                found = TRUE;
                break;
            }
        }
    }
    ExReleaseFastMutex(&ctx->Lock);

    if (found) {
        AvdFreeUserBufHardware(&g_Avd, ctx, &local, hasHw, TRUE);
        status = STATUS_SUCCESS;
    } else {
        status = STATUS_NOT_FOUND;
    }

    if (hasHw)
        ExReleaseRundownProtection(&g_Avd.HwRundown);

    WdfRequestCompleteWithInformation(Request, status, 0);
}

static VOID
AvdEvtIoDeviceControl(_In_ WDFQUEUE Queue,
                      _In_ WDFREQUEST Request,
                      _In_ size_t OutputBufferLength,
                      _In_ size_t InputBufferLength,
                      _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (!ExAcquireRundownProtection(&g_Avd.HwRundown)) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_AVD_GET_CAPS: {
        PVOID outBuf = NULL;
        if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(AVD_CAPS_OUT), &outBuf, NULL))) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        AVD_CAPS_OUT *out = (AVD_CAPS_OUT *)outBuf;
        RtlZeroMemory(out, sizeof(*out));
        ExAcquireFastMutex(&g_Avd.HwLock);
        /* Every D3D11 device asks: a decoder that is only idle answers without being turned on. */
        if (g_Avd.HardwarePrepared && !g_Avd.Ready)
            (void)AvdEnsureResumedLocked(&g_Avd);
        out->AbiVersion = 1u;
        out->HwVersion = g_Avd.HwVersion;
        out->Capabilities = g_Avd.Capabilities;
        out->Quirks = g_Avd.Profile ? g_Avd.Profile->Quirks : 0u;
        out->QfwActive = g_Avd.QfwActive;
        out->FifoSlots = g_Avd.FifoSlots;
        out->MultiVp = g_Avd.MultiVp;
        for (uint32_t i = 0; i < 4u; ++i)
            out->VpPool[i] = g_Avd.VpPool[i];
        out->DartVersion = g_Avd.DartVersion;
        out->DartVaWidth = g_Avd.DartVaWidth;
        out->DartPaWidth = g_Avd.DartPaWidth;
        out->DartPageSize = g_Avd.DartPageSize;
        out->Ready = g_Avd.Ready ? 1u : 0u;
        out->LastError = g_Avd.LastError;
        out->LastDartError = g_Avd.LastDartError;
        out->LastDartFaultAddr = g_Avd.LastDartFaultAddr;
        out->FramesDecoded = g_Avd.FramesDecoded;
        out->FrameErrors = g_Avd.FrameErrors;
        out->Resets = g_Avd.Resets;
        out->IdleOffs = g_Avd.IdleOffs;
        ExReleaseFastMutex(&g_Avd.HwLock);
        info = sizeof(AVD_CAPS_OUT);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_AVD_SUBMIT: {
        WDFFILEOBJECT fo = WdfRequestGetFileObject(Request);
        AVD_HANDLE_CTX *ctx = fo ? AvdGetFileCtx(fo)->Handle : NULL;
        if (!ctx) {
            status = STATUS_INVALID_HANDLE;
            break;
        }
        if (*(const volatile BOOLEAN *)&ctx->Closing) {
            status = STATUS_FILE_CLOSED;
            break;
        }

        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        size_t inLen = 0;
        if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(
                Request, offsetof(AVD_SUBMIT_IN, Words), &inBuf, &inLen)) ||
            !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(
                Request, sizeof(AVD_SUBMIT_OUT), &outBuf, NULL))) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        const AVD_SUBMIT_IN *in = (const AVD_SUBMIT_IN *)inBuf;
        if (in->ProgWords == 0u || in->ProgWords > APPLE_AVD_MAX_PROG_WORDS) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        SIZE_T expectedIn = offsetof(AVD_SUBMIT_IN, Words) + (SIZE_T)in->ProgWords * sizeof(uint32_t);
        if (inLen < expectedIn) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        /* Copy input out before writing output into the same buffered SystemBuffer. */
        AVD_SUBMIT_IN *inCopy = (AVD_SUBMIT_IN *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, expectedIn, AVD_POOL_TAG);
        if (!inCopy) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        RtlCopyMemory(inCopy, in, expectedIn);

        AVD_SUBMIT_OUT res;
        ExAcquireFastMutex(&g_Avd.HwLock);
        /* Re-check Closing under HwLock to close parallel-dispatch TOCTOU with EvtFileCleanup. */
        if (*(const volatile BOOLEAN *)&ctx->Closing) {
            status = STATUS_FILE_CLOSED;
        } else if (!g_Avd.HardwarePrepared || g_Avd.Suspended) {
            status = STATUS_DEVICE_NOT_READY;
        } else {
            status = AvdEnsureResumedLocked(&g_Avd);
            if (NT_SUCCESS(status)) {
                status = AvdSubmitLocked(&g_Avd, inCopy, &res);
            }
            if (g_Avd.DomainOn)
                AvdTouchLocked(&g_Avd);
        }
        ExReleaseFastMutex(&g_Avd.HwLock);

        ExFreePoolWithTag(inCopy, AVD_POOL_TAG);

        if (NT_SUCCESS(status)) {
            *(AVD_SUBMIT_OUT *)outBuf = res;
            info = sizeof(AVD_SUBMIT_OUT);
        }
        break;
    }

    case IOCTL_AVD_RESET: {
        WDFFILEOBJECT fo = WdfRequestGetFileObject(Request);
        AVD_HANDLE_CTX *ctx = fo ? AvdGetFileCtx(fo)->Handle : NULL;

        ExAcquireFastMutex(&g_Avd.HwLock);
        if (!g_Avd.HardwarePrepared || g_Avd.Suspended) {
            status = STATUS_DEVICE_NOT_READY;
        } else {
            /*
             * Block reset if any OTHER handle owns active DMA buffers (active decode
             * client), while allowing reset when desktop processes (e.g. DWM/Explorer
             * D3D11/D3D12 pre-open handles) merely hold idle 0-buffer handles.
             * Both TotalUserDmaBufs and ctx->DartBufCount are mutated under DartLock.
             */
            ExAcquireFastMutex(&g_Avd.DartLock);
            uint32_t callerBufs = (ctx && ctx->DartBufGen == g_Avd.HwGen) ? ctx->DartBufCount : 0u;
            BOOLEAN otherClientsBusy = (g_Avd.TotalUserDmaBufs > callerBufs) ? TRUE : FALSE;
            ExReleaseFastMutex(&g_Avd.DartLock);

            if (otherClientsBusy) {
                status = STATUS_DEVICE_BUSY;
            } else if (g_Avd.PermanentPark) {
                status = STATUS_IO_DEVICE_ERROR;
            } else if (g_Avd.ColdSuspended) {
                status = AvdEnsureResumedLocked(&g_Avd);
                if (g_Avd.DomainOn)
                    AvdTouchLocked(&g_Avd);
            } else {
                status = AvdResetAndRebootLocked(&g_Avd);
                if (g_Avd.DomainOn)
                    AvdTouchLocked(&g_Avd);
            }
        }
        ExReleaseFastMutex(&g_Avd.HwLock);
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    ExReleaseRundownProtection(&g_Avd.HwRundown);
    WdfRequestCompleteWithInformation(Request, status, info);
}

/* --------------------------------------------------------- KMDF PnP / Power Lifecycle */

static PVOID
AvdMapMmio(_In_ uint64_t Phys, _In_ SIZE_T Size)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)Phys;
    return MmMapIoSpaceEx(pa, Size, PAGE_READWRITE | PAGE_NOCACHE);
}

static void
AvdUnmapAllMmio(_Inout_ AVD_DEVICE_STATE *Dev)
{
    const AVD_SOC_PROFILE *p = Dev->Profile;
    if (!p)
        return;
    if (Dev->PioDma) { MmUnmapIoSpace(Dev->PioDma, p->PioDmaSize); Dev->PioDma = NULL; }
    if (Dev->WrapCtrl) { MmUnmapIoSpace(Dev->WrapCtrl, p->WrapCtrlSize); Dev->WrapCtrl = NULL; }
    if (Dev->Ctrl) { MmUnmapIoSpace(Dev->Ctrl, p->CtrlSize); Dev->Ctrl = NULL; }
    if (Dev->Mbox) { MmUnmapIoSpace(Dev->Mbox, p->MboxSize); Dev->Mbox = NULL; }
    if (Dev->Sram) { MmUnmapIoSpace(Dev->Sram, p->SramSize); Dev->Sram = NULL; }
    if (Dev->Code) { MmUnmapIoSpace(Dev->Code, p->CodeSize); Dev->Code = NULL; }
    if (Dev->Dart) { MmUnmapIoSpace(Dev->Dart, p->DartSize); Dev->Dart = NULL; }
    if (Dev->Pmgr) { MmUnmapIoSpace(Dev->Pmgr, p->PmgrSize); Dev->Pmgr = NULL; }
}

static VOID AvdApplyLpacDeviceDacl(PDEVICE_OBJECT DevObj)
{
    if (!DevObj)
        return;

    /* Apply a protected DACL granting SY/BA full access and AU/AC/LPAC
     * (S-1-15-2-2, ALL RESTRICTED APPLICATION PACKAGES) RW access so Chromium
     * and Edge LPAC GPU sandboxes can open \\.\AppleAvd directly without
     * relying on the limited WDM SDDL subset in WdfDeviceInitAssignSDDLString. */
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    SID_IDENTIFIER_AUTHORITY appPkgAuth = { { 0, 0, 0, 0, 0, 15 } };
    UCHAR sidSy[SECURITY_MAX_SID_SIZE];
    UCHAR sidBa[SECURITY_MAX_SID_SIZE];
    UCHAR sidAu[SECURITY_MAX_SID_SIZE];
    UCHAR sidAc[SECURITY_MAX_SID_SIZE];
    UCHAR sidLpac[SECURITY_MAX_SID_SIZE];
    PSID sids[5] = {
        (PSID)sidSy, (PSID)sidBa, (PSID)sidAu, (PSID)sidAc, (PSID)sidLpac
    };
    ACCESS_MASK masks[5] = {
        FILE_ALL_ACCESS,
        FILE_ALL_ACCESS,
        FILE_GENERIC_READ | FILE_GENERIC_WRITE,
        FILE_GENERIC_READ | FILE_GENERIC_WRITE,
        FILE_GENERIC_READ | FILE_GENERIC_WRITE
    };

    RtlZeroMemory(sidSy, sizeof(sidSy));
    RtlZeroMemory(sidBa, sizeof(sidBa));
    RtlZeroMemory(sidAu, sizeof(sidAu));
    RtlZeroMemory(sidAc, sizeof(sidAc));
    RtlZeroMemory(sidLpac, sizeof(sidLpac));

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidSy, &ntAuth, 1))) return;
    *RtlSubAuthoritySid((PSID)sidSy, 0) = SECURITY_LOCAL_SYSTEM_RID;

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidBa, &ntAuth, 2))) return;
    *RtlSubAuthoritySid((PSID)sidBa, 0) = SECURITY_BUILTIN_DOMAIN_RID;
    *RtlSubAuthoritySid((PSID)sidBa, 1) = DOMAIN_ALIAS_RID_ADMINS;

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidAu, &ntAuth, 1))) return;
    *RtlSubAuthoritySid((PSID)sidAu, 0) = SECURITY_AUTHENTICATED_USER_RID;

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidAc, &appPkgAuth, 2))) return;
    *RtlSubAuthoritySid((PSID)sidAc, 0) = 2u; /* SECURITY_APP_PACKAGE_BASE_RID */
    *RtlSubAuthoritySid((PSID)sidAc, 1) = 1u; /* S-1-15-2-1 (AC) */

    if (!NT_SUCCESS(RtlInitializeSid((PSID)sidLpac, &appPkgAuth, 2))) return;
    *RtlSubAuthoritySid((PSID)sidLpac, 0) = 2u; /* SECURITY_APP_PACKAGE_BASE_RID */
    *RtlSubAuthoritySid((PSID)sidLpac, 1) = 2u; /* S-1-15-2-2 (LPAC) */

    ULONG aclLen = (ULONG)sizeof(ACL);
    for (ULONG i = 0u; i < 5u; ++i) {
        aclLen += (ULONG)sizeof(ACCESS_ALLOWED_ACE) - (ULONG)sizeof(ULONG) +
                  RtlLengthSid(sids[i]);
    }
    aclLen = (aclLen + 3u) & ~3u;

    PACL dacl = (PACL)ExAllocatePool2(POOL_FLAG_PAGED, aclLen, AVD_POOL_TAG);
    if (!dacl) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleAvd: LPAC DACL allocation failed (aclLen=%lu)\n", aclLen);
        return;
    }

    SECURITY_DESCRIPTOR sd;
    NTSTATUS st = RtlCreateAcl(dacl, aclLen, ACL_REVISION);
    for (ULONG i = 0u; NT_SUCCESS(st) && i < 5u; ++i) {
        st = RtlAddAccessAllowedAce(dacl, ACL_REVISION, masks[i], sids[i]);
    }
    if (NT_SUCCESS(st))
        st = RtlCreateSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    if (NT_SUCCESS(st))
        st = RtlSetDaclSecurityDescriptor(&sd, TRUE, dacl, FALSE);
    if (NT_SUCCESS(st)) {
        sd.Control |= SE_DACL_PROTECTED;
        HANDLE hDev = NULL;
        st = ObOpenObjectByPointer(
            DevObj, OBJ_KERNEL_HANDLE, NULL, WRITE_DAC, NULL, KernelMode, &hDev);
        if (NT_SUCCESS(st)) {
            st = ZwSetSecurityObject(hDev, DACL_SECURITY_INFORMATION, &sd);
            ZwClose(hDev);
        }
    }
    if (!NT_SUCCESS(st)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleAvd: failed to apply LPAC device DACL (st=0x%08x)\n", (unsigned)st);
    }
    ExFreePoolWithTag(dacl, AVD_POOL_TAG);
}

static NTSTATUS
AvdEvtDevicePrepareHardware(_In_ WDFDEVICE Device,
                            _In_ WDFCMRESLIST ResourcesRaw,
                            _In_ WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    AvdResetHwFields(&g_Avd);

    /* Re-apply LPAC DACL to FDO and PDO after PnP device configuration. */
    AvdApplyLpacDeviceDacl(WdfDeviceWdmGetDeviceObject(Device));
    {
        PDEVICE_OBJECT pdo = WdfDeviceWdmGetPhysicalDevice(Device);
        if (pdo)
            AvdApplyLpacDeviceDacl(pdo);
    }

    g_Avd.Profile = AvdSelectProfileFromAdt(&g_Avd);
    if (!g_Avd.Profile)
        return STATUS_NOT_SUPPORTED;

    /* Map MMIO apertures for the detected SoC's PMGR/PSD, dart-avd, and AVD. */
    g_Avd.Pmgr = (PUCHAR)AvdMapMmio(g_Avd.Profile->PmgrBase, g_Avd.Profile->PmgrSize);
    g_Avd.Dart = (PUCHAR)AvdMapMmio(g_Avd.Profile->DartBase, g_Avd.Profile->DartSize);
    g_Avd.Ctrl = (PUCHAR)AvdMapMmio(g_Avd.Profile->CtrlBase, g_Avd.Profile->CtrlSize);
    if (g_Avd.Profile->UseDirectHost) {
        g_Avd.WrapCtrl = (PUCHAR)AvdMapMmio(g_Avd.Profile->WrapCtrlBase, g_Avd.Profile->WrapCtrlSize);
        g_Avd.PioDma = (PUCHAR)AvdMapMmio(g_Avd.Profile->PioDmaBase, g_Avd.Profile->PioDmaSize);
        if (!g_Avd.Pmgr || !g_Avd.Dart || !g_Avd.Ctrl || !g_Avd.WrapCtrl || !g_Avd.PioDma) {
            AvdUnmapAllMmio(&g_Avd);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    } else {
        g_Avd.Code = (PUCHAR)AvdMapMmio(g_Avd.Profile->CodeBase, g_Avd.Profile->CodeSize);
        g_Avd.Sram = (PUCHAR)AvdMapMmio(g_Avd.Profile->SramBase, g_Avd.Profile->SramSize);
        g_Avd.Mbox = (PUCHAR)AvdMapMmio(g_Avd.Profile->MboxBase, g_Avd.Profile->MboxSize);
        if (!g_Avd.Pmgr || !g_Avd.Dart || !g_Avd.Code || !g_Avd.Sram || !g_Avd.Mbox || !g_Avd.Ctrl) {
            AvdUnmapAllMmio(&g_Avd);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    /* Power on AVD domain first so dart-avd and AVD registers respond. */
    NTSTATUS status = AvdPmgrPowerOn(&g_Avd);
    if (!NT_SUCCESS(status)) {
        AvdUnmapAllMmio(&g_Avd);
        return status;
    }
    g_Avd.Powered = TRUE;
    g_Avd.DomainOn = TRUE;

    /* Initialize dart-avd and internal 12 MiB instruction FIFO. */
    status = AvdDartInit(&g_Avd);
    if (!NT_SUCCESS(status)) {
        AvdPowerDownLocked(&g_Avd);
        AvdUnmapAllMmio(&g_Avd);
        return status;
    }

    status = AvdAllocInstFifo(&g_Avd);
    if (!NT_SUCCESS(status)) {
        AvdPowerDownLocked(&g_Avd);
        AvdDartTeardown(&g_Avd);
        AvdUnmapAllMmio(&g_Avd);
        return status;
    }

    /* Boot AVD backend (Kopsia direct host on T8152, MIT CM3 queue FW on T6030/T6031/T8142). */
    if (g_Avd.Profile->UseDirectHost) {
        status = AvdKopsiaBootLocked(&g_Avd);
        if (!NT_SUCCESS(status)) {
            /* Keep device loaded so IOCTL_AVD_GET_CAPS can report diagnostics. */
            g_Avd.LastError = (uint32_t)status;
        }
    } else {
        status = AvdFirmwareBootLocked(&g_Avd);
        if (!NT_SUCCESS(status)) {
            status = AvdResetAndRebootLocked(&g_Avd);
            if (!NT_SUCCESS(status)) {
                /* Keep device loaded so IOCTL_AVD_GET_CAPS can report diagnostics. */
                g_Avd.LastError = (uint32_t)status;
            }
        }
    }

    status = AvdIdleStart(&g_Avd);
    if (!NT_SUCCESS(status)) {
        AvdPowerDownLocked(&g_Avd);
        AvdFreeTunableBlob(&g_Avd);
        AvdFreeInstFifo(&g_Avd);
        AvdDartTeardown(&g_Avd);
        AvdUnmapAllMmio(&g_Avd);
        return status;
    }

    ExAcquireFastMutex(&g_Avd.HwLock);
    ExAcquireFastMutex(&g_Avd.DartLock);
    g_Avd.HwGen++;
    ExReleaseFastMutex(&g_Avd.DartLock);
    g_Avd.HardwarePrepared = TRUE;
    g_Avd.Suspended = FALSE;
    ExReleaseFastMutex(&g_Avd.HwLock);

    ExReInitializeRundownProtection(&g_Avd.HwRundown);
    g_Avd.RundownActive = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdEvtDeviceD0Entry(_In_ WDFDEVICE Device,
                    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    /* On initial WdfPowerDeviceD3Final, hardware was just started in PrepareHardware;
     * on resume from Dx/S4, ColdSuspended stays TRUE and next IOCTL lazily re-powers/reboots. */
    ExAcquireFastMutex(&g_Avd.HwLock);
    g_Avd.Suspended = FALSE;
    ExReleaseFastMutex(&g_Avd.HwLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdEvtDeviceD0Exit(_In_ WDFDEVICE Device,
                   _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(TargetState);

    ExAcquireFastMutex(&g_Avd.HwLock);
    g_Avd.Suspended = TRUE;
    g_Avd.Ready = FALSE;
    g_Avd.QfwActive = 0u;
    if (g_Avd.HardwarePrepared)
        AvdPowerDownLocked(&g_Avd);
    ExReleaseFastMutex(&g_Avd.HwLock);
    return STATUS_SUCCESS;
}

static NTSTATUS
AvdEvtDeviceReleaseHardware(_In_ WDFDEVICE Device,
                            _In_ WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    ExAcquireFastMutex(&g_Avd.HwLock);
    g_Avd.HardwarePrepared = FALSE;
    ExReleaseFastMutex(&g_Avd.HwLock);

    if (g_Avd.RundownActive) {
        ExWaitForRundownProtectionRelease(&g_Avd.HwRundown);
        g_Avd.RundownActive = FALSE;
    }

    AvdIdleEnd(&g_Avd);

    ExAcquireFastMutex(&g_Avd.HwLock);
    g_Avd.Ready = FALSE;
    g_Avd.QfwActive = 0u;
    AvdPowerDownLocked(&g_Avd);
    AvdFreeTunableBlob(&g_Avd);
    ExReleaseFastMutex(&g_Avd.HwLock);

    ExAcquireFastMutex(&g_Avd.DartLock);
    AvdFreeInstFifo(&g_Avd);
    AvdDartTeardown(&g_Avd);
    ExReleaseFastMutex(&g_Avd.DartLock);

    AvdUnmapAllMmio(&g_Avd);
    g_Avd.Profile = NULL;
    return STATUS_SUCCESS;
}

static VOID
AvdEvtDeviceCleanup(_In_ WDFOBJECT Object)
{
    if (g_Avd.WdfDevice == (WDFDEVICE)Object)
        g_Avd.WdfDevice = NULL;
}

static NTSTATUS
AvdEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);

    if (g_Avd.WdfDevice != NULL)
        return STATUS_DEVICE_ALREADY_ATTACHED;

    DECLARE_CONST_UNICODE_STRING(devName, APPLE_AVD_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(symLink, APPLE_AVD_SYMLINK_NAME);
    /* Allow Authenticated Users and AppContainer (UWP/Store/sandboxed media apps) RW access. */
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)(A;;GRGW;;;AC)");
    static const GUID devClassGuid = {
        0x4c9e7a21, 0x3b18, 0x4e64, { 0xa5, 0x19, 0x62, 0x84, 0x1f, 0xd0, 0x2c, 0x73 }
    };

    NTSTATUS status = WdfDeviceInitAssignName(DeviceInit, &devName);
    if (!NT_SUCCESS(status))
        return status;

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_APPLE_AVD);
    WdfDeviceInitSetDeviceClass(DeviceInit, &devClassGuid);
    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, FALSE);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    status = WdfDeviceInitAssignSDDLString(DeviceInit, &sddl);
    if (!NT_SUCCESS(status))
        return status;

    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = AvdEvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = AvdEvtDeviceReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry = AvdEvtDeviceD0Entry;
    pnpCallbacks.EvtDeviceD0Exit = AvdEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, AvdEvtDeviceFileCreate, AvdEvtFileClose, AvdEvtFileCleanup);
    fileCfg.FileObjectClass = WdfFileObjectWdfCanUseFsContext2;
    fileCfg.AutoForwardCleanupClose = WdfFalse;

    WDF_OBJECT_ATTRIBUTES fileAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttrs, AVD_FILE_CTX);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileCfg, &fileAttrs);

    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, AvdEvtIoInCallerContext);

    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&devAttrs);
    devAttrs.EvtCleanupCallback = AvdEvtDeviceCleanup;

    WDFDEVICE device = NULL;
    status = WdfDeviceCreate(&DeviceInit, &devAttrs, &device);
    if (!NT_SUCCESS(status))
        return status;

    g_Avd.WdfDevice = device;
    AvdApplyLpacDeviceDacl(WdfDeviceWdmGetDeviceObject(device));
    {
        PDEVICE_OBJECT pdo = WdfDeviceWdmGetPhysicalDevice(device);
        if (pdo)
            AvdApplyLpacDeviceDacl(pdo);
    }

    status = WdfDeviceCreateSymbolicLink(device, &symLink);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_AVD, NULL);
    if (!NT_SUCCESS(status))
        return status;

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.PowerManaged = WdfTrue;
    qCfg.EvtIoDeviceControl = AvdEvtIoDeviceControl;

    WDF_OBJECT_ATTRIBUTES qAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&qAttrs);
    qAttrs.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfIoQueueCreate(device, &qCfg, &qAttrs, WDF_NO_HANDLE);
    return status;
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    RtlZeroMemory(&g_Avd, sizeof(g_Avd));
    ExInitializeFastMutex(&g_Avd.HwLock);
    ExInitializeFastMutex(&g_Avd.DartLock);
    ExInitializeRundownProtection(&g_Avd.HwRundown);
    ExWaitForRundownProtectionRelease(&g_Avd.HwRundown);

    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, AvdEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}
