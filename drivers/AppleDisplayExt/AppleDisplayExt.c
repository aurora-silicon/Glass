/* SPDX-License-Identifier: MIT */
/* Jackson Sparks was here.. */
/*
 * AppleDisplayExt.c -- External DisplayPort (dcpext) KMDF driver for Apple Silicon.
 *
 * Drives an external Display Coprocessor (e.g. dcpext1 on T8142 / J813 Port 1)
 * over RTKit + AFK/EPIC (EP 0x23 disp0-service + EP 0x2a dcpdptx-port-epic:0),
 * coordinating DP Alt Mode PHY/AUX/AUSPLL/DPXBAR state with \Device\AppleTypeC
 * and exposing scanout/mode IOCTLs for the IddCx indirect display driver.
 */

#include <ntddk.h>
#include <wdf.h>
#include <intrin.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <ntstrsafe.h>

#include "AppleAdtWin.h"
#include "AppleDisplayExtIoctl.h"
#include "../AppleTypeC/AppleTypeCIoctl.h"
#include "../AppleUsb4/AppleUsb4Ioctl.h"
#include "../../common/display/AppleDisplayDartPlatform.h"
#include "../AppleRtkit/AppleAscCore.h"
#include "../AppleRtkit/AppleRtkitCore.h"
#include "../AppleRtkit/AppleRtkitRuntimeCore.h"
#include "../AppleRtkit/AppleAfkCore.h"
#include "../AppleRtkit/AppleAfkRuntimeCore.h"
#include "../../common/dcp/AppleDcpRtkitTransportCore.h"
#include "../../common/dcp/AppleDcpAfkTransportCore.h"
#include "../../common/dcp/AppleDcpServiceCore.h"
#include "../../common/dcp/AppleDcpIbootCore.h"
#include "../../common/dcp/AppleDcpIbootRuntimeCore.h"
#include "../../common/dcp/AppleDcpDptxCore.h"
#include "../../common/dcp/AppleDcpAvAudioCore.h"
#include "../../common/dcp/AppleDcpExtBridge.h"
#include "../../include/AppleSocSleepGate.h"
#include "AppleDisplayExtAdtCore.h"
#include "AppleDisplayExtSleepCore.h"
#include "AppleDisplayExtHandoverCore.h"

#define DISPEXT_TAG 'txED'

#define DISPEXT_EP_SYSTEM           0x20u
#define DISPEXT_EP_IBOOT            0x23u
#define DISPEXT_EP_DPTX_CTRL        0x24u
#define DISPEXT_EP_AV_LEGACY        0x29u
#define DISPEXT_EP_DPTX             0x2au
#define DISPEXT_EP_AV_AUDIO_V27     0x2bu
#define DISPEXT_EP_DPTX_DESKTOP     0x2cu
#define DISPEXT_EP_REMOTE_ALLOC     0x2du

#define DISPEXT_MAX_AUX_AFK         9u

/* Byte of a raw timing mode that marks one the sink's EDID does not have */
#define DISPEXT_TIMING_FLAGS        16u
#define DISPEXT_TIMING_SYNTHETIC    0x40u

#define DISPEXT_DART_PAGE_SIZE      0x4000u
#define DISPEXT_OOL_BUF_SIZE        0x4000u
/* Standard monitors fit in 32 KiB; multi-format HDMI TVs/AVRs can exceed 100 KiB. */
#define DISPEXT_AV_BUF_SIZE         0x40000u
#define DISPEXT_AV_MSG_SIZE         0x41000u /* the largest call in its message framing */
#define DISPEXT_AV_ELEMENTS_INIT    0x8000u
#define DISPEXT_AV_ELEMENTS_MED     0x20000u
#define DISPEXT_AV_ELEMENTS_MAX     0x3C000u
#define DISPEXT_AV_QUEUE_LEN        8u
#define DISPEXT_AV_REPLY_MAX        (ASI_DCP_AV_FRAG_BODY_MAX - 16u)
#define DISPEXT_AV_CALL_TIMEOUT_MS  3000ULL
#define DISPEXT_AV_SPACE_TIMEOUT_MS 5000ULL
#define DISPEXT_AV_REPLACE_MS       1000ULL
#define DISPEXT_RBEP_SPACE_AVAILABLE 0xa7u
#define DISPEXT_RBEP_WAIT_FOR_SPACE  0xa8u
/* Triple-buffered scanout so a rapid animation burst never overwrites a live scanning buffer */
#define DISPEXT_FB_SIZE             (36u * 1024u * 1024u)
#define DISPEXT_FB_COUNT            3u

/* One engine per dcpext slot (dcpext + its DARTs). Each serves the USB-C ports
 * that AppleTypeC routes to its slot, one display at a time. An engine is mapped
 * and booted when the first display appears behind one of its ports, then stays
 * up: the firmware does not come back from a second boot. */
#define DISPEXT_ENGINE_COUNT        DISPEXT_ADT_MAX_SLOTS
#define DISPEXT_PORT_COUNT          APPLE_DISPEXT_MAX_PORTS
#define DISPEXT_AV_PROBE_TRIES      6u
#define DISPEXT_HPD_LOW_MS          150ULL   /* > 100 ms max DP HPD attention pulse */
#define DISPEXT_NO_HPD_TRY_MS       3000ULL
#define DISPEXT_NO_HPD_TRIES        3u

/* Bringup step markers for telemetry */
#define STEP_NONE                   0u
#define STEP_MAP_MMIO               1u
#define STEP_ATTACH_DARTS           2u
#define STEP_RTKIT_BOOT             3u
#define STEP_START_AFK              4u
#define STEP_DISCOVER_SERVICES      5u
#define STEP_DPTX_CONNECT           6u
#define STEP_DPTX_REQUEST_DISP      7u
#define STEP_DPTX_SET_HPD           8u
#define STEP_IBOOT_SET_POWER        9u
#define STEP_IBOOT_WAIT_HPD         10u
#define STEP_IBOOT_GET_MODES        11u
#define STEP_IBOOT_SET_MODE         12u
#define STEP_ALLOC_FB               13u
#define STEP_INITIAL_SWAP           14u
#define STEP_STREAMING              15u

typedef struct _DISPEXT_DMA_BUF {
    uint8_t  *CpuVa;
    uint64_t *PhysPages;
    size_t    PageCount;
    size_t    Size;
    uint64_t  Iova;
    uint64_t  MappedLength;
    BOOLEAN   Mapped;
    PMDL      Mdl;            /* set when the pages came from 16 KiB chunks */
} DISPEXT_DMA_BUF;

struct _DISPEXT_DEVICE;

/* Per-slot engine */
typedef struct _DISPEXT_CONTEXT {
    struct _DISPEXT_DEVICE *Parent;
    WDFDEVICE Device;
    KMUTEX Lock;

    /* Resolved hardware aperture & DART parameters */
    uint64_t CoprocPa;
    uint64_t DcpDartPa;
    uint64_t DispDartPa;
    uint32_t MboxOffset;
    uint32_t DcpDartSid;
    uint32_t DispDartSid;
    DISPEXT_DART_KIND DcpDartKind;
    DISPEXT_DART_KIND DispDartKind;
    uint32_t ChipId;
    uint32_t HwSource;
    uint32_t PmgrPsCount;     /* power gates of the slot, parents first */
    uint64_t PmgrPsPas[APPLE_ADT_PMGR_MAX_CHAIN];

    /* Mapped MMIO regions */
    PUCHAR CoprocBase;
    SIZE_T CoprocSize;
    PUCHAR DcpDartBase;
    SIZE_T DcpDartSize;
    PUCHAR DispDartBase;
    SIZE_T DispDartSize;

    /* DART platforms */
    APPLE_DISPLAY_DART_PLATFORM DcpDart;
    APPLE_DISPLAY_DART_PLATFORM DispDart;

    /* RTKit + AFK + iBoot runtimes */
    struct ntasi_asc_transport Asc;
    struct asi_dcp_rtkit_transport Rtkit;
    struct asi_dcp_afk_transport AfkSystem;
    struct asi_dcp_afk_transport AfkIboot;
    struct asi_dcp_afk_transport AfkDptxCtrl;
    struct asi_dcp_afk_transport AfkAvAudio;
    struct asi_dcp_afk_transport AfkDptx;
    struct asi_dcp_iboot_runtime Iboot;

    /* Diagnostic RX counters & headers */
    uint32_t SysRxCount;
    uint32_t CtrlRxCount;
    uint32_t DptxRxCount;
    uint32_t DptxOobCount;
    uint32_t DptxOobOkCount;
    uint32_t DptxOobFailCount;
    uint32_t DptxRejectCount;
    uint32_t DptxTraceCount;
    uint32_t LastSetRateSt;
    uint32_t LastXbarUpSt;
    uint32_t LastUsb4ActSt;
    uint32_t LastSetRateMbps;
    struct {
        uint16_t Group;
        uint16_t Flags;    /* bit 0 = OOB, bit 1 = rejected, bit 2 = dart-fail */
        uint32_t CallType;
        uint32_t CallLen;
        uint32_t ReplyLen;
        uint32_t InArg;
        uint32_t Status;
    } DptxTrace[64];
    uint64_t FirstDptxHdr;
    uint64_t FirstCtrlHdr;

    /* The other services of the firmware: opened, and their calls refused */
    struct {
        struct asi_dcp_afk_transport Afk;
        uint8_t  Endpoint;
        uint16_t Seq;
    } AuxAfk[DISPEXT_MAX_AUX_AFK];
    uint32_t AuxAfkCount;
    uint16_t SysSeq;

    /* EP 0x23 iBoot AFKV2 state */
    BOOLEAN  IbootAnnounced;
    BOOLEAN  IbootWireV2;
    uint32_t IbootChannel;
    uint16_t IbootSeq;
    uint8_t  IbootCmdId;
    DISPEXT_DMA_BUF IbootTxBuf;
    DISPEXT_DMA_BUF IbootRxBuf;
    BOOLEAN  IbootReplyReceived;
    uint32_t IbootReplyRetcode;
    uint32_t IbootReplyLen;

    /* EP 0x2a (0x2c on desktop chips with firmware 27) DPTX state */
    uint8_t  DptxEp;
    BOOLEAN  DptxAnnounced;
    BOOLEAN  DptxWireV2;
    uint32_t DptxChannel;
    uint16_t DptxSeq;
    uint16_t CtrlSeq;
    uint8_t  DptxCmdId;
    DISPEXT_DMA_BUF DptxTxBuf;
    DISPEXT_DMA_BUF DptxRxBuf;
    BOOLEAN  DptxReplyReceived;
    uint32_t DptxReplyRetcode;
    uint32_t DptxReplyLen;
    uint8_t  DptxReplyData[256];

    uint32_t SlotIndex;       /* dcpext slot, fixed */
    uint32_t PortMask;        /* USB-C ports routed to this slot */

    /* Cached DP link settings */
    uint32_t PortIndex;       /* the port served now; changes only without a link */
    uint32_t LinkRateEnum;    /* ASI_DCPDPTX_LINK_RATE_* */
    uint32_t LinkRateMbps;
    uint32_t ActiveLanes;
    uint32_t MaxLanes;
    BOOLEAN  IsDp2Hdmi;       /* built-in HDMI port behind a DP-to-HDMI converter */
    BOOLEAN  IsTunneled;      /* DisplayPort tunneled over USB4/Thunderbolt */
    uint32_t TunnelDpIn;      /* Host DP IN instance index (0..3 -> dpin0..3) */
    uint32_t TunnelMaxRateMbps;
    uint8_t  DriveVolt[4];
    uint8_t  DrivePre[4];
    BOOLEAN  DownSpread;

    /* Raw timing/color modes from disp0-service */
    uint8_t  RawTimingModes[APPLE_DISPEXT_MAX_MODES][ASI_DCP_TIMING_MODE_SIZE];
    uint32_t TimingModeCount;
    uint8_t  RawColorModes[16][ASI_DCP_COLOR_MODE_SIZE];
    uint32_t ColorModeCount;
    uint32_t ActiveTimingIdx;
    uint32_t ActiveColorIdx;
    uint32_t LastCommittedPort;
    uint32_t LastCommittedWidth;
    uint32_t LastCommittedHeight;
    uint32_t LastCommittedFps;
    uint32_t LayerFmt;
    uint32_t LayerColorspace;
    uint32_t LayerEotf;
    uint32_t UseSetSurface;

    /* Triple-buffered linear BGRA scanout in dart-dispext SID 0 */
    DISPEXT_DMA_BUF Fb[DISPEXT_FB_COUNT];
    ULONGLONG FbSupersededUs[DISPEXT_FB_COUNT];
    uint32_t FrontFb;

    /* EP 0x2b (v27) / 0x29 (legacy) AV Audio (dcpav-audio-interface-epic) + AppleDpAudio bridge */
    uint8_t  AvAudioEp;
    uint32_t AvAudioRxCount;
    uint32_t AvAudioPlugCount;
    BOOLEAN  AvAudioEpStarted;
    BOOLEAN  AvAudioAnnounced;
    BOOLEAN  AvAudioWireV2;
    BOOLEAN  AvAudioNeedsProbe;
    BOOLEAN  AvAudioNeedsNotifyPlug;
    BOOLEAN  AvAudioNeedsNotifyUnplug;
    BOOLEAN  AvAudioOpen;
    BOOLEAN  AvAudioPrepared;
    BOOLEAN  AvAudioLinkRunning;
    BOOLEAN  AvAudioTerminating;
    uint32_t AvAudioProbeTries;
    ULONGLONG AvAudioNextProbeMs;
    uint32_t AvAudioChannel;
    uint16_t AvAudioSeq;
    uint8_t  AvAudioCmdId;
    DISPEXT_DMA_BUF AvAudioTxBuf;
    DISPEXT_DMA_BUF AvAudioRxBuf;
    BOOLEAN  AvAudioReplyReceived;
    uint32_t AvAudioReplyRetcode;
    uint32_t AvAudioReplyLen;

    /* Messages of the compact wire format, cut over several ring entries */
    uint8_t *AvMsgTx;
    uint8_t *AvMsgRx;
    struct asi_dcp_av_rx_msg AvRxMsg;
    BOOLEAN  AvAudioInline;      /* calls travel in the message, not in the DMA buffers */
    BOOLEAN  AvAudioTxBusy;      /* a message is half sent: nothing else may go out */
    BOOLEAN  AvAudioTxBroken;    /* a message stayed half sent */
    BOOLEAN  AvAudioCallPending;
    uint16_t AvAudioCallIface;
    uint16_t AvAudioCallGroup;
    uint32_t AvAudioCallCommand;
    uint32_t AvAudioCallTag;
    uint32_t AvAudioTagCounter;
    uint32_t AvAudioAnnounceCount;
    uint16_t AvOpenQueue[DISPEXT_AV_QUEUE_LEN]; /* interfaces waiting for their open */
    uint32_t AvOpenQueued;
    uint16_t AvReplyIface;       /* the answer to a call of the firmware's */
    uint32_t AvReplyLen;
    uint8_t  AvReply[DISPEXT_AV_REPLY_MAX];

    /* AV telemetry, published by the worker */
    BOOLEAN  AvAudioTelemetryDirty;
    ULONGLONG AvAudioNextTelemetryMs;
    char     AvAudioWireName[ASI_DCP_AV_WIRE_NAME_LEN + 1u];
    uint32_t AvAudioBadFrames;
    uint32_t AvAudioLastCall;    /* group << 16 | command */
    uint32_t AvAudioLastStatus;
    uint32_t AvAudioLastIoReturn;
    uint32_t AvAudioFwCalls;
    uint32_t AvAudioLastFwCall;
    uint32_t AvAudioElementsLen;
    uint32_t AvAudioElementsResult;
    struct asi_dcp_av_element_table AvElements;
    struct asi_dcp_av_sink_caps     AvCaps;
    /* The link's format: what PREPARE took, and what the later commands repeat. */
    uint32_t AvLinkChannels;
    uint32_t AvLinkBits;
    uint32_t AvLinkRate;
    BOOLEAN  AvAudioUseCookie;   /* older firmware takes the element's cookie instead */
    uint8_t  AvLinkCookie[ASI_DCP_AV_COOKIE_SIZE_V27];
    uint8_t  AvLinkCookieLen;
    uint32_t AvAudioLastLinkOp;
    uint32_t AvAudioLastLinkReply;
    uint32_t AvAudioQueryState;
    /* Background worker thread */
    PKTHREAD WorkerThread;
    KEVENT   StopEvent;
    KEVENT   ReconnectEvent;
    KEVENT   WakeEvent;          /* ends the wait of a worker that sleeps with the display */
    volatile LONG Stopping;      /* worker stopped: unloading, or parked for sleep */

    /* Public telemetry snapshot */
    APPLE_DISPEXT_STATUS Status;
    APPLE_DISPEXT_BOOT_RECORD BootRecord;

    /* Hotplug policy (worker thread, under Lock) */
    BOOLEAN   LinkAsserted;      /* connect/HPD was sent to the firmware */
    BOOLEAN   HpdSeen;           /* sink HPD was high on this connection */
    uint32_t  ConnGen;           /* AppleTypeC connection generation last seen */
    uint32_t  LinkConnGen;       /* generation the running link was made on */
    uint32_t  ConnectRetries;
    ULONGLONG NextConnectMs;
    ULONGLONG DpSinceMs;         /* DP alt mode present since */
    BOOLEAN   BootTried;         /* the one firmware boot was used */
    BOOLEAN   BootFailed;
    ULONGLONG HpdLowSinceMs;

    /* This slot's hardware was used since its last power loss, so its firmware may be running. */
    BOOLEAN   HardwareUsed;

    /* SoC sleep state for this slot (dcpext0/1, AppleDisplayExtSleepCore.h). Worker is sole owner. */
    APPLE_SOC_SLEEP_MEMBER  SleepMember; /* Role = COUNT until the ADT showed the slot (D8) */
    struct ntasi_dext_sleep SleepCore;
    uint32_t                SleepVotes;  /* holds that voted with a generation */
} DISPEXT_CONTEXT, *PDISPEXT_CONTEXT;

/* The gate has a role for dcpext0 and dcpext1 (AppleSocSleepGate.h). */
#define DISPEXT_SLEEP_SLOTS 2u

typedef struct _DISPEXT_DEVICE {
    WDFDEVICE Device;

    /* Live ADT, read once before the workers start */
    BOOLEAN               AdtScanned;
    DISPEXT_ADT_INVENTORY Adt;

    /* PnP _CRS memory descriptors captured in PrepareHardware (optional) */
    PHYSICAL_ADDRESS PnpMemPa[4];
    ULONG            PnpMemLen[4];
    ULONG            PnpMemCount;

    /* AppleDpAudio bridge: one callback object for all ports */
    PCALLBACK_OBJECT AvCallbackObj;
    PVOID            AvCallbackReg;

    /* AppleTypeC DP hotplug push callback (wakes matching engine immediately) */
    PCALLBACK_OBJECT TypecCallbackObj;
    PVOID            TypecCallbackReg;

    /* Inverted-call notification queue for AppleDisplayExtIdd */
    WDFQUEUE         DefaultQueue;
    WDFQUEUE         EventQueue;
    KSPIN_LOCK       EventLock;
    uint32_t         EventSeq;
    volatile LONG    Unloading;

    /* Refcounted 0.5 ms timer resolution active only during transitions */
    KMUTEX           TimerResLock;
    LONG             HiResRefCount;
    BOOLEAN          TimerResDisabled;

    volatile LONG    PreferredPort;  /* SELECT_PORT, -1 = automatic */
    volatile LONG    ActiveSlot;     /* engine used by handles without a port */

    PVOID            DisplayStateHandle;
    volatile LONG    DisplayOff;          /* console display state */
    BOOLEAN          ParkedForSleep;      /* D0Exit stopped the workers, D0Entry restarts them */
    BOOLEAN          ParkedForHibernate;

    /* SoC sleep (D11: DcpExtSocSleep in the service's Parameters key, else as Aura says) */
    BOOLEAN          SleepEnabled;
    PCALLBACK_OBJECT SleepGateObject;
    PVOID            SleepGateRegistration;

    DISPEXT_CONTEXT  Engine[DISPEXT_ENGINE_COUNT];
} DISPEXT_DEVICE, *PDISPEXT_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DISPEXT_DEVICE, DispExtGetDevice)

/* AppleDisplayExt\<port> addresses one port, a handle without a suffix the active one */
typedef struct _DISPEXT_FILE {
    LONG Port;
} DISPEXT_FILE, *PDISPEXT_FILE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DISPEXT_FILE, DispExtGetFile)

/* -------------------------------------------------------------------------
 * Helpers: delays, cache maintenance, contiguous 16 KiB DMA allocation
 * ------------------------------------------------------------------------- */

static VOID DispExtSleepMs(_In_ ULONG Milliseconds)
{
    LARGE_INTEGER Interval;
    Interval.QuadPart = -((LONGLONG)Milliseconds * 10000LL);
    KeDelayExecutionThread(KernelMode, FALSE, &Interval);
}

static BOOLEAN DispExtTimerResAcquire(_Inout_ PDISPEXT_DEVICE Dev)
{
    BOOLEAN Acquired = FALSE;

    if (Dev == NULL) {
        return FALSE;
    }
    KeWaitForSingleObject(&Dev->TimerResLock, Executive, KernelMode, FALSE, NULL);
    if (!Dev->TimerResDisabled) {
        if (Dev->HiResRefCount == 0) {
            (VOID)ExSetTimerResolution(5000u, TRUE);
        }
        Dev->HiResRefCount++;
        Acquired = TRUE;
    }
    KeReleaseMutex(&Dev->TimerResLock, FALSE);
    return Acquired;
}

static VOID DispExtTimerResRelease(_Inout_ PDISPEXT_DEVICE Dev, _In_ BOOLEAN Acquired)
{
    if (Dev == NULL || !Acquired) {
        return;
    }
    KeWaitForSingleObject(&Dev->TimerResLock, Executive, KernelMode, FALSE, NULL);
    if (Dev->HiResRefCount > 0) {
        Dev->HiResRefCount--;
        if (Dev->HiResRefCount == 0) {
            (VOID)ExSetTimerResolution(0u, FALSE);
        }
    }
    KeReleaseMutex(&Dev->TimerResLock, FALSE);
}

static uint32_t DispExtComputeOnlineMask(_In_ const DISPEXT_DEVICE *Dev)
{
    uint32_t Mask = 0u;
    uint32_t i;
    for (i = 0u; i < DISPEXT_ENGINE_COUNT; i++) {
        const DISPEXT_CONTEXT *E = &Dev->Engine[i];
        if (E->PortMask != 0u &&
            E->PortIndex < DISPEXT_PORT_COUNT &&
            ReadAcquire((volatile LONG *)&E->Stopping) == 0 &&
            ReadULongAcquire((volatile ULONG *)&E->Status.State) == APPLE_DISPEXT_STATE_STREAMING &&
            ReadULongAcquire((volatile ULONG *)&E->Status.Hpd) != 0u) {
            Mask |= (1u << E->PortIndex);
        }
    }
    return Mask;
}

static VOID DispExtNotifyEvent(_Inout_ PDISPEXT_DEVICE Dev)
{
    KIRQL OldIrql;
    uint32_t Seq;
    uint32_t Mask;

    if (Dev == NULL || Dev->EventQueue == NULL) {
        return;
    }

    KeAcquireSpinLock(&Dev->EventLock, &OldIrql);
    Seq = ++Dev->EventSeq;
    Mask = DispExtComputeOnlineMask(Dev);
    KeReleaseSpinLock(&Dev->EventLock, OldIrql);

    for (;;) {
        WDFREQUEST Req = NULL;
        NTSTATUS St;

        KeAcquireSpinLock(&Dev->EventLock, &OldIrql);
        St = WdfIoQueueRetrieveNextRequest(Dev->EventQueue, &Req);
        Mask = DispExtComputeOnlineMask(Dev);
        Seq = Dev->EventSeq;
        KeReleaseSpinLock(&Dev->EventLock, OldIrql);

        if (!NT_SUCCESS(St) || Req == NULL) {
            break;
        }
        {
            APPLE_DISPEXT_WAIT_EVENT_RESP *Out = NULL;
            size_t Bytes = 0;
            NTSTATUS BufSt = WdfRequestRetrieveOutputBuffer(Req, sizeof(*Out), (PVOID *)&Out, NULL);
            if (NT_SUCCESS(BufSt) && Out != NULL) {
                Out->EventSeq = Seq;
                Out->OnlineMask = Mask;
                Bytes = sizeof(*Out);
            }
            WdfRequestCompleteWithInformation(Req, BufSt, Bytes);
        }
    }
}

static ULONGLONG DispExtNowMs(VOID)
{
    return (ULONGLONG)KeQueryInterruptTime() / 10000ULL;
}

static ULONGLONG DispExtNowUs(VOID)
{
    ULONG64 Qpc = 0ULL;
    return (ULONGLONG)KeQueryInterruptTimePrecise(&Qpc) / 10ULL;
}

static __forceinline VOID DispExtDrainWriteCombine(VOID)
{
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

/* Wait (without holding Ctx->Lock) until Fb[Back] has been off active scanout
 * for at least one full display refresh period after being superseded. Under
 * triple buffering, steady 60/120 Hz pacing incurs zero wait; only bursts that
 * queue 3+ frames inside a single VSync wait briefly to avoid mid-scanout tear. */
static NTSTATUS DispExtWaitBackBufferRetiredLocked(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _Out_ uint32_t *OutBack)
{
    for (;;) {
        uint32_t Back;
        ULONGLONG SupersededUs;
        ULONGLONG NowUs;
        ULONGLONG FrameUs;
        ULONGLONG SafeRetireUs;

        if (Ctx->Status.State != APPLE_DISPEXT_STATE_STREAMING ||
            InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
            return STATUS_DEVICE_NOT_READY;
        }
        Back = (Ctx->FrontFb + 1u) % DISPEXT_FB_COUNT;
        SupersededUs = Ctx->FbSupersededUs[Back];
        if (SupersededUs == 0ULL) {
            *OutBack = Back;
            return STATUS_SUCCESS;
        }
        FrameUs = (Ctx->Status.ActiveFps >= 24u && Ctx->Status.ActiveFps <= 240u)
                      ? (1000000ULL / (ULONGLONG)Ctx->Status.ActiveFps)
                      : 16667ULL;
        SafeRetireUs = FrameUs + 1000ULL;
        NowUs = DispExtNowUs();
        if (NowUs >= SupersededUs && (NowUs - SupersededUs) >= SafeRetireUs) {
            *OutBack = Back;
            return STATUS_SUCCESS;
        }
        {
            ULONGLONG RemUs = (NowUs >= SupersededUs) ? (SafeRetireUs - (NowUs - SupersededUs)) : SafeRetireUs;
            LARGE_INTEGER WaitInt;
            LARGE_INTEGER LockTmo;
            if (RemUs > 25000ULL) RemUs = 25000ULL;
            if (RemUs < 250ULL)   RemUs = 250ULL;
            KeReleaseMutex(&Ctx->Lock, FALSE);
            WaitInt.QuadPart = -((LONGLONG)RemUs * 10LL);
            KeDelayExecutionThread(KernelMode, FALSE, &WaitInt);
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                return STATUS_DEVICE_BUSY;
            }
        }
    }
}

static uint32_t DispExtRateEnumToMbps(uint32_t RateEnum)
{
    switch (RateEnum) {
    case ASI_DCPDPTX_LINK_RATE_RBR:    return 1620u;
    case ASI_DCPDPTX_LINK_RATE_HBR:    return 2700u;
    case ASI_DCPDPTX_LINK_RATE_HBR2:   return 5400u;
    case ASI_DCPDPTX_LINK_RATE_HBR3:   return 8100u;
    case ASI_DCPDPTX_LINK_RATE_UHBR10: return 10000u;
    case ASI_DCPDPTX_LINK_RATE_UHBR20: return 20000u;
    default:                           return 0u;
    }
}

static uint32_t DispExtMbpsToRateEnum(uint32_t Mbps)
{
    if (Mbps >= 20000u) return ASI_DCPDPTX_LINK_RATE_UHBR20;
    if (Mbps >= 10000u) return ASI_DCPDPTX_LINK_RATE_UHBR10;
    if (Mbps >= 8100u)  return ASI_DCPDPTX_LINK_RATE_HBR3;
    if (Mbps >= 5400u)  return ASI_DCPDPTX_LINK_RATE_HBR2;
    if (Mbps >= 2700u)  return ASI_DCPDPTX_LINK_RATE_HBR;
    if (Mbps >= 1620u)  return ASI_DCPDPTX_LINK_RATE_RBR;
    return ASI_DCPDPTX_LINK_RATE_HBR2;
}

#define DISPEXT_ALLOC_KIND_CONTIG       0ULL
#define DISPEXT_ALLOC_KIND_SINGLE_MDL   1ULL
#define DISPEXT_ALLOC_KIND_CHUNKED_MDL  2ULL
#define DISPEXT_ALLOC_KIND_ADOPTED      3ULL    /* pages of an earlier driver: mapped here, not ours to free */
#define DISPEXT_SMALL_CONTIG_LIMIT      (256u * 1024u)

typedef struct _DISPEXT_ALLOC_BACKING {
    uint64_t            Kind;
    MEMORY_CACHING_TYPE CacheType;
    PMDL                Mdl;
    PVOID               MappedVa;
    PVOID              *Chunks;
    SIZE_T             *ChunkSizes;
    size_t              ChunkCount;
} DISPEXT_ALLOC_BACKING;

static VOID DispExtFreeBacking(_In_opt_ DISPEXT_ALLOC_BACKING *Backing)
{
    size_t i;

    if (Backing == NULL) {
        return;
    }
    if (Backing->Kind == DISPEXT_ALLOC_KIND_SINGLE_MDL) {
        if (Backing->MappedVa != NULL && Backing->Mdl != NULL) {
            MmUnmapLockedPages(Backing->MappedVa, Backing->Mdl);
        }
        if (Backing->Mdl != NULL) {
            MmFreePagesFromMdl(Backing->Mdl);
            ExFreePool(Backing->Mdl);
        }
    } else {
        if (Backing->MappedVa != NULL && Backing->Mdl != NULL) {
            MmUnmapLockedPages(Backing->MappedVa, Backing->Mdl);
        }
        if (Backing->Mdl != NULL) {
            IoFreeMdl(Backing->Mdl);
        }
        if (Backing->Chunks != NULL) {
            for (i = 0; i < Backing->ChunkCount; i++) {
                if (Backing->Chunks[i] != NULL) {
                    SIZE_T sz = (Backing->ChunkSizes != NULL && Backing->ChunkSizes[i] != 0)
                        ? Backing->ChunkSizes[i]
                        : DISPEXT_DART_PAGE_SIZE;
                    MmFreeContiguousMemorySpecifyCache(
                        Backing->Chunks[i], sz, Backing->CacheType);
                }
            }
            ExFreePoolWithTag(Backing->Chunks, DISPEXT_TAG);
        }
        if (Backing->ChunkSizes != NULL) {
            ExFreePoolWithTag(Backing->ChunkSizes, DISPEXT_TAG);
        }
    }
    ExFreePoolWithTag(Backing, DISPEXT_TAG);
}

/* Map 16 KiB pages as one piece, through an MDL of the backing. */
static BOOLEAN DispExtStitchPages(
    _Inout_ DISPEXT_ALLOC_BACKING *Backing,
    _In_reads_(Pages) const uint64_t *PhysPages,
    _In_ size_t Pages)
{
    const ULONG PagesPerDart = (ULONG)(DISPEXT_DART_PAGE_SIZE / PAGE_SIZE);
    PPFN_NUMBER Pfns;
    size_t i;

    Backing->Mdl = IoAllocateMdl(NULL, (ULONG)(Pages * DISPEXT_DART_PAGE_SIZE), FALSE, FALSE, NULL);
    if (Backing->Mdl == NULL) {
        return FALSE;
    }
    Backing->Mdl->MdlFlags |= MDL_PAGES_LOCKED;
    Pfns = MmGetMdlPfnArray(Backing->Mdl);
    for (i = 0; i < Pages; i++) {
        PFN_NUMBER BasePfn = (PFN_NUMBER)(PhysPages[i] >> PAGE_SHIFT);
        ULONG Sub;

        for (Sub = 0; Sub < PagesPerDart; Sub++) {
            *Pfns++ = BasePfn + Sub;
        }
    }
    Backing->MappedVa = MmMapLockedPagesSpecifyCache(
        Backing->Mdl, KernelMode, Backing->CacheType, NULL, FALSE,
        NormalPagePriority | MdlMappingNoExecute);
    return Backing->MappedVa != NULL;
}

static int DispExtAllocContigPages(
    _In_ size_t Size,
    _In_ MEMORY_CACHING_TYPE CacheType,
    _Out_ uint8_t **OutCpuVa,
    _Out_ uint64_t **OutPhysPages,
    _Out_ size_t *OutPageCount,
    _Out_ size_t *OutRoundedSize)
{
    PHYSICAL_ADDRESS Low = { 0 };
    PHYSICAL_ADDRESS High;
    PHYSICAL_ADDRESS Boundary = { 0 };
    size_t Rounded;
    size_t Pages;
    uint64_t *PhysArr;
    size_t i;

    High.QuadPart = -1LL;
    Rounded = (Size + DISPEXT_DART_PAGE_SIZE - 1u) & ~((size_t)DISPEXT_DART_PAGE_SIZE - 1u);
    if (Rounded == 0) {
        Rounded = DISPEXT_DART_PAGE_SIZE;
    }
    if (Rounded > (size_t)MAXULONG) {
        return -1;
    }
    Pages = Rounded / DISPEXT_DART_PAGE_SIZE;

    /* Fast path for small RTKit/AFK/DPTX control buffers: single contiguous allocation */
    if (Rounded <= DISPEXT_SMALL_CONTIG_LIMIT) {
        size_t AllocSize = Rounded + DISPEXT_DART_PAGE_SIZE;
        uint8_t *RawVa = (uint8_t *)MmAllocateContiguousMemorySpecifyCache(
            AllocSize, Low, High, Boundary, CacheType);
        if (RawVa != NULL) {
            uint64_t RawPa = (uint64_t)MmGetPhysicalAddress(RawVa).QuadPart;
            uint64_t AlignedPa = (RawPa + DISPEXT_DART_PAGE_SIZE - 1u) &
                                 ~((uint64_t)DISPEXT_DART_PAGE_SIZE - 1u);
            size_t Offset = (size_t)(AlignedPa - RawPa);
            uint8_t *AlignedVa = RawVa + Offset;

            RtlZeroMemory(RawVa, AllocSize);
            DispExtDrainWriteCombine();

            PhysArr = (uint64_t *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, (Pages + 2u) * sizeof(uint64_t), DISPEXT_TAG);
            if (PhysArr == NULL) {
                MmFreeContiguousMemorySpecifyCache(RawVa, AllocSize, CacheType);
                return -1;
            }
            for (i = 0; i < Pages; i++) {
                PhysArr[i] = AlignedPa + (uint64_t)i * DISPEXT_DART_PAGE_SIZE;
            }
            PhysArr[Pages] = (uint64_t)(uintptr_t)RawVa;
            PhysArr[Pages + 1u] = DISPEXT_ALLOC_KIND_CONTIG;

            *OutCpuVa = AlignedVa;
            *OutPhysPages = PhysArr;
            *OutPageCount = Pages;
            *OutRoundedSize = Rounded;
            return 0;
        }
    }

    /* Fragmentation-proof DART-page allocation (used for 36 MiB scanout framebuffers
     * and any large or fragmented buffer): DART maps independent 16 KiB physical pages,
     * so we never require a multi-megabyte physically contiguous run.
     *
     * Phase 1: Single-call 16 KiB-chunked MDL via MmAllocatePagesForMdlEx. */
    if (PAGE_SIZE <= DISPEXT_DART_PAGE_SIZE && (DISPEXT_DART_PAGE_SIZE % PAGE_SIZE) == 0u) {
        const ULONG PagesPerDart = (ULONG)(DISPEXT_DART_PAGE_SIZE / PAGE_SIZE);
        PHYSICAL_ADDRESS SkipBytes;
        PMDL Mdl;

        SkipBytes.QuadPart = (LONGLONG)DISPEXT_DART_PAGE_SIZE;
        Mdl = MmAllocatePagesForMdlEx(
            Low, High, SkipBytes, Rounded, CacheType,
            MM_ALLOCATE_FULLY_REQUIRED | MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS);
        if (Mdl != NULL) {
            BOOLEAN Valid = (MmGetMdlByteOffset(Mdl) == 0u &&
                             MmGetMdlByteCount(Mdl) == (ULONG)Rounded);
            PPFN_NUMBER Pfns = MmGetMdlPfnArray(Mdl);

            if (Valid) {
                for (i = 0; i < Pages; i++) {
                    uint64_t P0 = (uint64_t)Pfns[i * PagesPerDart];
                    ULONG Sub;
                    if (P0 == 0u || (P0 & (uint64_t)(PagesPerDart - 1u)) != 0u) {
                        Valid = FALSE;
                        break;
                    }
                    for (Sub = 1u; Sub < PagesPerDart; Sub++) {
                        if ((uint64_t)Pfns[i * PagesPerDart + Sub] != P0 + (uint64_t)Sub) {
                            Valid = FALSE;
                            break;
                        }
                    }
                    if (!Valid) {
                        break;
                    }
                }
            }

            if (Valid) {
                PVOID Mapped = MmMapLockedPagesSpecifyCache(
                    Mdl, KernelMode, CacheType, NULL, FALSE,
                    NormalPagePriority | MdlMappingNoExecute);
                if (Mapped != NULL) {
                    DISPEXT_ALLOC_BACKING *Backing = (DISPEXT_ALLOC_BACKING *)ExAllocatePool2(
                        POOL_FLAG_NON_PAGED, sizeof(*Backing), DISPEXT_TAG);
                    PhysArr = (uint64_t *)ExAllocatePool2(
                        POOL_FLAG_NON_PAGED, (Pages + 2u) * sizeof(uint64_t), DISPEXT_TAG);
                    if (Backing != NULL && PhysArr != NULL) {
                        RtlZeroMemory(Backing, sizeof(*Backing));
                        Backing->Kind = DISPEXT_ALLOC_KIND_SINGLE_MDL;
                        Backing->CacheType = CacheType;
                        Backing->Mdl = Mdl;
                        Backing->MappedVa = Mapped;

                        for (i = 0; i < Pages; i++) {
                            PhysArr[i] = ((uint64_t)Pfns[i * PagesPerDart]) << PAGE_SHIFT;
                        }
                        PhysArr[Pages] = 0ULL;
                        PhysArr[Pages + 1u] = (uint64_t)(uintptr_t)Backing;
                        DispExtDrainWriteCombine();

                        *OutCpuVa = (uint8_t *)Mapped;
                        *OutPhysPages = PhysArr;
                        *OutPageCount = Pages;
                        *OutRoundedSize = Rounded;
                        return 0;
                    }
                    if (Backing != NULL) {
                        ExFreePoolWithTag(Backing, DISPEXT_TAG);
                    }
                    if (PhysArr != NULL) {
                        ExFreePoolWithTag(PhysArr, DISPEXT_TAG);
                    }
                    MmUnmapLockedPages(Mapped, Mdl);
                }
            }

            MmFreePagesFromMdl(Mdl);
            ExFreePool(Mdl);
        }
    }

    /* Phase 2: Per-16 KiB contiguous chunk fallback stitched into one virtual MDL. */
    if (PAGE_SIZE <= DISPEXT_DART_PAGE_SIZE && (DISPEXT_DART_PAGE_SIZE % PAGE_SIZE) == 0u) {
        DISPEXT_ALLOC_BACKING *Backing;

        Backing = (DISPEXT_ALLOC_BACKING *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(*Backing), DISPEXT_TAG);
        PhysArr = (uint64_t *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, (Pages + 2u) * sizeof(uint64_t), DISPEXT_TAG);
        if (Backing == NULL || PhysArr == NULL) {
            if (Backing != NULL) ExFreePoolWithTag(Backing, DISPEXT_TAG);
            if (PhysArr != NULL) ExFreePoolWithTag(PhysArr, DISPEXT_TAG);
            return -1;
        }
        RtlZeroMemory(Backing, sizeof(*Backing));
        Backing->Kind = DISPEXT_ALLOC_KIND_CHUNKED_MDL;
        Backing->CacheType = CacheType;
        Backing->Chunks = (PVOID *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, Pages * sizeof(PVOID), DISPEXT_TAG);
        Backing->ChunkSizes = (SIZE_T *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, Pages * sizeof(SIZE_T), DISPEXT_TAG);
        if (Backing->Chunks == NULL || Backing->ChunkSizes == NULL) {
            DispExtFreeBacking(Backing);
            ExFreePoolWithTag(PhysArr, DISPEXT_TAG);
            return -1;
        }
        RtlZeroMemory(Backing->Chunks, Pages * sizeof(PVOID));
        RtlZeroMemory(Backing->ChunkSizes, Pages * sizeof(SIZE_T));

        Boundary.QuadPart = (LONGLONG)DISPEXT_DART_PAGE_SIZE;
        for (i = 0; i < Pages; i++) {
            SIZE_T ChunkSz = DISPEXT_DART_PAGE_SIZE;
            PVOID Ch = MmAllocateContiguousMemorySpecifyCache(
                ChunkSz, Low, High, Boundary, CacheType);
            uint64_t AlignedPa = 0;

            if (Ch != NULL) {
                uint64_t Pa = (uint64_t)MmGetPhysicalAddress(Ch).QuadPart;
                if ((Pa & (DISPEXT_DART_PAGE_SIZE - 1u)) == 0u) {
                    AlignedPa = Pa;
                } else {
                    MmFreeContiguousMemorySpecifyCache(Ch, ChunkSz, CacheType);
                    Ch = NULL;
                }
            }
            if (Ch == NULL) {
                PHYSICAL_ADDRESS ZeroBoundary = { 0 };
                ChunkSz = 2u * DISPEXT_DART_PAGE_SIZE;
                Ch = MmAllocateContiguousMemorySpecifyCache(
                    ChunkSz, Low, High, ZeroBoundary, CacheType);
                if (Ch == NULL) {
                    DispExtFreeBacking(Backing);
                    ExFreePoolWithTag(PhysArr, DISPEXT_TAG);
                    return -1;
                }
                {
                    uint64_t RawPa = (uint64_t)MmGetPhysicalAddress(Ch).QuadPart;
                    AlignedPa = (RawPa + DISPEXT_DART_PAGE_SIZE - 1u) &
                                ~((uint64_t)DISPEXT_DART_PAGE_SIZE - 1u);
                }
            }
            RtlZeroMemory(Ch, ChunkSz);
            Backing->Chunks[i] = Ch;
            Backing->ChunkSizes[i] = ChunkSz;
            Backing->ChunkCount = i + 1u;
            PhysArr[i] = AlignedPa;
        }

        if (!DispExtStitchPages(Backing, PhysArr, Pages)) {
            DispExtFreeBacking(Backing);
            ExFreePoolWithTag(PhysArr, DISPEXT_TAG);
            return -1;
        }
        DispExtDrainWriteCombine();

        PhysArr[Pages] = 0ULL;
        PhysArr[Pages + 1u] = (uint64_t)(uintptr_t)Backing;

        *OutCpuVa = (uint8_t *)Backing->MappedVa;
        *OutPhysPages = PhysArr;
        *OutPageCount = Pages;
        *OutRoundedSize = Rounded;
        return 0;
    }

    return -1;
}

static VOID DispExtFreeContigPages(
    _In_opt_ uint8_t *CpuVa,
    _In_opt_ uint64_t *PhysPages,
    _In_ size_t PageCount)
{
    uint8_t *RawVa = CpuVa;
    if (PhysPages != NULL) {
        if (PageCount > 0 && PhysPages[PageCount] == 0ULL &&
            PhysPages[PageCount + 1u] != DISPEXT_ALLOC_KIND_CONTIG) {
            DISPEXT_ALLOC_BACKING *Backing =
                (DISPEXT_ALLOC_BACKING *)(uintptr_t)PhysPages[PageCount + 1u];
            DispExtFreeBacking(Backing);
            ExFreePoolWithTag(PhysPages, DISPEXT_TAG);
            return;
        }
        if (PageCount > 0 && PhysPages[PageCount] != 0ULL) {
            RawVa = (uint8_t *)(uintptr_t)PhysPages[PageCount];
        }
        ExFreePoolWithTag(PhysPages, DISPEXT_TAG);
    }
    if (RawVa != NULL) {
        MmFreeContiguousMemory(RawVa);
    }
}

/*
 * Let go of pages without freeing them: the firmware goes on using them and the next driver maps
 * them again. A contiguous allocation keeps its mapping too, which Windows only takes back with
 * the memory.
 */
static VOID DispExtForgetContigPages(_In_opt_ uint64_t *PhysPages, _In_ size_t PageCount)
{
    if (PhysPages == NULL) {
        return;
    }
    if (PageCount > 0 && PhysPages[PageCount] == 0ULL &&
        PhysPages[PageCount + 1u] != DISPEXT_ALLOC_KIND_CONTIG) {
        DISPEXT_ALLOC_BACKING *Backing =
            (DISPEXT_ALLOC_BACKING *)(uintptr_t)PhysPages[PageCount + 1u];

        if (Backing->Mdl != NULL) {
            if (Backing->MappedVa != NULL) {
                MmUnmapLockedPages(Backing->MappedVa, Backing->Mdl);
            }
            if (Backing->Kind == DISPEXT_ALLOC_KIND_SINGLE_MDL) {
                ExFreePool(Backing->Mdl);   /* MmAllocatePagesForMdlEx: the list, not its pages */
            } else {
                IoFreeMdl(Backing->Mdl);
            }
        }
        if (Backing->Chunks != NULL) {
            ExFreePoolWithTag(Backing->Chunks, DISPEXT_TAG);
        }
        if (Backing->ChunkSizes != NULL) {
            ExFreePoolWithTag(Backing->ChunkSizes, DISPEXT_TAG);
        }
        ExFreePoolWithTag(Backing, DISPEXT_TAG);
    }
    ExFreePoolWithTag(PhysPages, DISPEXT_TAG);
}

/* The pages an earlier driver mapped at Iova, as DispExtAllocContigPages would return them */
static int DispExtMapAdoptedPages(
    _In_ const struct ntasi_dart_handoff_runtime *Dart,
    _In_ uint64_t Iova,
    _In_ uint64_t Length,
    _In_ MEMORY_CACHING_TYPE CacheType,
    _Out_ uint8_t **OutCpuVa,
    _Out_ uint64_t **OutPhysPages)
{
    DISPEXT_ALLOC_BACKING *Backing;
    uint64_t *PhysArr;
    size_t Pages;
    size_t i;

    if (Length == 0u || Length > DISPEXT_FB_SIZE || (Length & (DISPEXT_DART_PAGE_SIZE - 1u)) != 0u) {
        return -1;
    }
    Pages = (size_t)(Length / DISPEXT_DART_PAGE_SIZE);
    Backing = (DISPEXT_ALLOC_BACKING *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*Backing), DISPEXT_TAG);
    PhysArr = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, (Pages + 2u) * sizeof(uint64_t), DISPEXT_TAG);
    if (Backing != NULL && PhysArr != NULL) {
        Backing->Kind = DISPEXT_ALLOC_KIND_ADOPTED;
        Backing->CacheType = CacheType;
        for (i = 0; i < Pages; i++) {
            if (ntasi_dart_handoff_lookup(Dart, Iova + (uint64_t)i * DISPEXT_DART_PAGE_SIZE,
                                          &PhysArr[i]) != NTASI_DART_HANDOFF_OK) {
                break;
            }
        }
        if (i == Pages && DispExtStitchPages(Backing, PhysArr, Pages)) {
            PhysArr[Pages] = 0ULL;
            PhysArr[Pages + 1u] = (uint64_t)(uintptr_t)Backing;
            *OutCpuVa = (uint8_t *)Backing->MappedVa;
            *OutPhysPages = PhysArr;
            return 0;
        }
    }
    DispExtFreeBacking(Backing);
    if (PhysArr != NULL) {
        ExFreePoolWithTag(PhysArr, DISPEXT_TAG);
    }
    return -1;
}

/*
 * Physically contiguous memory for a framebuffer may no longer exist when a
 * display is plugged in hours after boot. The DART only needs 16 KiB chunks.
 */
static int DispExtAllocChunkedPages(
    _In_ size_t Size,
    _In_ MEMORY_CACHING_TYPE CacheType,
    _Inout_ DISPEXT_DMA_BUF *Buf)
{
    PHYSICAL_ADDRESS Low = { 0 };
    PHYSICAL_ADDRESS High;
    PHYSICAL_ADDRESS Skip;
    size_t Rounded = (Size + DISPEXT_DART_PAGE_SIZE - 1u) & ~((size_t)DISPEXT_DART_PAGE_SIZE - 1u);
    size_t Pages = Rounded / DISPEXT_DART_PAGE_SIZE;
    const size_t PerChunk = DISPEXT_DART_PAGE_SIZE / PAGE_SIZE;
    PPFN_NUMBER Pfns;
    size_t i;

    High.QuadPart = -1LL;
    Skip.QuadPart = DISPEXT_DART_PAGE_SIZE;
    Buf->Mdl = MmAllocatePagesForMdlEx(
        Low, High, Skip, Rounded, CacheType,
        MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS | MM_ALLOCATE_FULLY_REQUIRED);
    if (Buf->Mdl == NULL) {
        return -1;
    }
    Buf->PhysPages = (uint64_t *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, (Pages + 1u) * sizeof(uint64_t), DISPEXT_TAG);
    if (Buf->PhysPages != NULL && MmGetMdlByteCount(Buf->Mdl) >= Rounded) {
        Pfns = MmGetMdlPfnArray(Buf->Mdl);
        for (i = 0; i < Pages; i++) {
            Buf->PhysPages[i] = (uint64_t)Pfns[i * PerChunk] << PAGE_SHIFT;
            if ((Buf->PhysPages[i] & (DISPEXT_DART_PAGE_SIZE - 1u)) != 0u) {
                break;
            }
        }
        if (i == Pages) {
            Buf->CpuVa = (uint8_t *)MmMapLockedPagesSpecifyCache(
                Buf->Mdl, KernelMode, CacheType, NULL, FALSE,
                NormalPagePriority | MdlMappingNoExecute);
        }
    }
    if (Buf->CpuVa == NULL) {
        if (Buf->PhysPages != NULL) {
            ExFreePoolWithTag(Buf->PhysPages, DISPEXT_TAG);
        }
        MmFreePagesFromMdl(Buf->Mdl);
        ExFreePool(Buf->Mdl);
        RtlZeroMemory(Buf, sizeof(*Buf));
        return -1;
    }
    Buf->PageCount = Pages;
    Buf->Size = Rounded;
    return 0;
}

static VOID DispExtReleaseBufPages(_Inout_ DISPEXT_DMA_BUF *Buf)
{
    if (Buf->Mdl != NULL) {
        if (Buf->CpuVa != NULL) {
            MmUnmapLockedPages(Buf->CpuVa, Buf->Mdl);
        }
        if (Buf->PhysPages != NULL) {
            ExFreePoolWithTag(Buf->PhysPages, DISPEXT_TAG);
        }
        MmFreePagesFromMdl(Buf->Mdl);
        ExFreePool(Buf->Mdl);
    } else if (Buf->CpuVa != NULL || Buf->PhysPages != NULL) {
        DispExtFreeContigPages(Buf->CpuVa, Buf->PhysPages, Buf->PageCount);
    }
    RtlZeroMemory(Buf, sizeof(*Buf));
}

static VOID DispExtForgetBufPages(_Inout_ DISPEXT_DMA_BUF *Buf)
{
    if (Buf->Mdl != NULL) {
        if (Buf->CpuVa != NULL) {
            MmUnmapLockedPages(Buf->CpuVa, Buf->Mdl);
        }
        if (Buf->PhysPages != NULL) {
            ExFreePoolWithTag(Buf->PhysPages, DISPEXT_TAG);
        }
        ExFreePool(Buf->Mdl);   /* the list, not its pages */
    } else {
        DispExtForgetContigPages(Buf->PhysPages, Buf->PageCount);
    }
    RtlZeroMemory(Buf, sizeof(*Buf));
}

/* Buf is zeroed, or keeps the pages of an earlier session: those are mapped again. */
static NTSTATUS DispExtAllocAndMapDmaBuf(
    _Inout_ struct ntasi_dart_handoff_runtime *Dart,
    _In_ size_t Size,
    _In_ MEMORY_CACHING_TYPE CacheType,
    _Inout_ DISPEXT_DMA_BUF *Buf)
{
    int rc;

    if (Buf->CpuVa != NULL && Buf->PhysPages != NULL && Buf->Size >= Size) {
        if (Buf->Mapped) {
            return STATUS_SUCCESS;
        }
        RtlZeroMemory(Buf->CpuVa, Buf->Size);
        rc = ntasi_dart_handoff_map_pages(
            Dart, Buf->PhysPages, Buf->PageCount, &Buf->Iova);
        if (rc != 0) {
            Buf->Iova = 0u;
            return STATUS_UNSUCCESSFUL;
        }
        Buf->MappedLength = Buf->Size;
        Buf->Mapped = TRUE;
        return STATUS_SUCCESS;
    }
    RtlZeroMemory(Buf, sizeof(*Buf));
    if (DispExtAllocContigPages(Size, CacheType, &Buf->CpuVa, &Buf->PhysPages,
                                &Buf->PageCount, &Buf->Size) != 0 &&
        DispExtAllocChunkedPages(Size, CacheType, Buf) != 0) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    rc = ntasi_dart_handoff_map_pages(
        Dart, Buf->PhysPages, Buf->PageCount, &Buf->Iova);
    Buf->MappedLength = Buf->Size;
    if (rc != 0) {
        DispExtReleaseBufPages(Buf);
        return STATUS_UNSUCCESSFUL;
    }
    Buf->Mapped = TRUE;
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Kernel-to-kernel IOCTL client for \Device\AppleTypeC
 * ------------------------------------------------------------------------- */

static NTSTATUS DispExtCallTypeCIoctl(
    _In_ ULONG IoControlCode,
    _In_reads_bytes_opt_(InLen) PVOID InBuf,
    _In_ ULONG InLen,
    _Out_writes_bytes_opt_(OutLen) PVOID OutBuf,
    _In_ ULONG OutLen)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Attr;
    IO_STATUS_BLOCK Iosb;
    HANDLE Handle = NULL;
    NTSTATUS Status;

    RtlInitUnicodeString(&Name, APPLE_TYPEC_NT_DEVICE_NAME);
    InitializeObjectAttributes(&Attr, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = ZwCreateFile(
        &Handle,
        GENERIC_READ | GENERIC_WRITE,
        &Attr,
        &Iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT,
        NULL,
        0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    RtlZeroMemory(&Iosb, sizeof(Iosb));
    Status = ZwDeviceIoControlFile(
        Handle,
        NULL,
        NULL,
        NULL,
        &Iosb,
        IoControlCode,
        InBuf,
        InLen,
        OutBuf,
        OutLen);

    ZwClose(Handle);
    return Status;
}

static NTSTATUS DispExtCallUsb4DpActive(
    _In_ uint32_t PortIndex,
    _In_ uint32_t DpInIndex,
    _In_ BOOLEAN Active)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Attr;
    IO_STATUS_BLOCK Iosb;
    HANDLE Handle = NULL;
    NTSTATUS Status;
    APPLE_USB4_DP_ACTIVE_REQUEST Req;

    RtlInitUnicodeString(&Name, APPLE_USB4_DEVICE_NAME);
    InitializeObjectAttributes(&Attr, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = ZwCreateFile(
        &Handle,
        GENERIC_READ | GENERIC_WRITE,
        &Attr,
        &Iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT,
        NULL,
        0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    RtlZeroMemory(&Req, sizeof(Req));
    Req.PortIndex = PortIndex;
    Req.DpInIndex = DpInIndex;
    Req.Active    = Active ? 1u : 0u;

    RtlZeroMemory(&Iosb, sizeof(Iosb));
    Status = ZwDeviceIoControlFile(
        Handle,
        NULL,
        NULL,
        NULL,
        &Iosb,
        IOCTL_APPLE_USB4_DP_SET_ACTIVE,
        &Req,
        sizeof(Req),
        NULL,
        0);

    ZwClose(Handle);
    return Status;
}

/* -------------------------------------------------------------------------
 * ASC / RTKit / AFK / iBoot callbacks
 * ------------------------------------------------------------------------- */

static uint32_t DispExtAscCpuRead32(void *Opaque, uint32_t Offset)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->CoprocBase + Offset));
}

static void DispExtAscCpuWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->CoprocBase + Offset), Value);
}

static uint32_t DispExtAscMboxRead32(void *Opaque, uint32_t Offset)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;
    uint32_t Val = READ_REGISTER_ULONG((volatile ULONG *)(Ctx->CoprocBase + Ctx->MboxOffset + Offset));
    if (Offset == NTASI_ASC_MBOX_I2A_CONTROL && (Val & NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u) {
        KeStallExecutionProcessor(5u);
    }
    return Val;
}

static uint64_t DispExtAscMboxRead64(void *Opaque, uint32_t Offset)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Ctx->CoprocBase + Ctx->MboxOffset + Offset));
}

static void DispExtAscMboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Ctx->CoprocBase + Ctx->MboxOffset + Offset), Value);
}

static void DispExtAscMboxWritePair(void *Opaque, uint32_t Offset, uint64_t Lo, uint64_t Hi)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;
    PUCHAR Base = Ctx->CoprocBase + Ctx->MboxOffset + Offset;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)Base, Lo);
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Base + 8u), Hi);
}

static void DispExtAscService(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(1u);
}

static int DispExtRtkitAllocPages(
    void *Opaque, uint8_t Endpoint, size_t Size, size_t Alignment,
    struct asi_dcp_rtkit_page_allocation *Alloc)
{
    uint8_t *Va = NULL;
    uint64_t *Phys = NULL;
    size_t Pages = 0, Rounded = 0;
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    UNREFERENCED_PARAMETER(Alignment);

    if (DispExtAllocContigPages(Size, MmNonCached, &Va, &Phys, &Pages, &Rounded) != 0) {
        return -1;
    }
    Alloc->cpu_address = Va;
    Alloc->size = Rounded;
    Alloc->physical_pages = Phys;
    Alloc->page_count = Pages;
    Alloc->cookie = Phys;
    return 0;
}

static void DispExtRtkitReleasePages(
    void *Opaque, uint8_t Endpoint,
    struct asi_dcp_rtkit_page_allocation *Alloc)
{
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    DispExtFreeContigPages(Alloc->cpu_address, (uint64_t *)Alloc->cookie, Alloc->page_count);
    RtlZeroMemory(Alloc, sizeof(*Alloc));
}

static void DispExtRtkitCrashed(
    void *Opaque, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;
    UNREFERENCED_PARAMETER(Crashlog);
    Ctx->Status.State = APPLE_DISPEXT_STATE_ERROR;
    Ctx->Status.LastError = -999;
    Ctx->Status.DpConnected = 0u;
    Ctx->Status.Hpd = 0u;
    Ctx->AvAudioAnnounced = FALSE;
    Ctx->AvAudioNeedsNotifyUnplug = TRUE;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleDisplayExt: port %u: dcpext%u firmware crashed\n",
               Ctx->PortIndex, Ctx->SlotIndex);
}

static int DispExtAfkAllocPages(
    void *Opaque, size_t Size, size_t Alignment,
    struct asi_dcp_afk_page_allocation *Alloc)
{
    uint8_t *Va = NULL;
    uint64_t *Phys = NULL;
    size_t Pages = 0, Rounded = 0;
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Alignment);

    if (DispExtAllocContigPages(Size, MmNonCached, &Va, &Phys, &Pages, &Rounded) != 0) {
        return -1;
    }
    Alloc->cpu_address = Va;
    Alloc->size = Rounded;
    Alloc->physical_pages = Phys;
    Alloc->page_count = Pages;
    Alloc->cookie = Phys;
    return 0;
}

static void DispExtAfkReleasePages(
    void *Opaque, struct asi_dcp_afk_page_allocation *Alloc)
{
    UNREFERENCED_PARAMETER(Opaque);
    DispExtFreeContigPages(Alloc->cpu_address, (uint64_t *)Alloc->cookie, Alloc->page_count);
    RtlZeroMemory(Alloc, sizeof(*Alloc));
}

static int DispExtAfkSend(void *Opaque, uint8_t Endpoint, uint64_t Payload)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;
    return ntasi_rtkit_runtime_send_application(&Ctx->Rtkit.rtkit, Endpoint, Payload);
}

static void DispExtMemoryBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static int DispExtIbootAllocPages(
    void *Opaque, size_t Size, size_t Alignment,
    struct asi_dcp_iboot_page_allocation *Alloc)
{
    uint8_t *Va = NULL;
    uint64_t *Phys = NULL;
    size_t Pages = 0, Rounded = 0;
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Alignment);

    if (DispExtAllocContigPages(Size, MmNonCached, &Va, &Phys, &Pages, &Rounded) != 0) {
        return -1;
    }
    Alloc->cpu_address = Va;
    Alloc->size = Rounded;
    Alloc->physical_pages = Phys;
    Alloc->page_count = Pages;
    Alloc->cookie = Phys;
    return 0;
}

static void DispExtIbootReleasePages(
    void *Opaque, struct asi_dcp_iboot_page_allocation *Alloc)
{
    UNREFERENCED_PARAMETER(Opaque);
    DispExtFreeContigPages(Alloc->cpu_address, (uint64_t *)Alloc->cookie, Alloc->page_count);
    RtlZeroMemory(Alloc, sizeof(*Alloc));
}

/* Forward declaration for pump */
static int DispExtPumpOnce(void *Opaque);

/* -------------------------------------------------------------------------
 * AFKV2 (Firmware 27.x / H17P / T8142) minimal wire codec (MIT)
 * ------------------------------------------------------------------------- */

#define DISPEXT_AFKV2_HDR_SIZE      24u
#define DISPEXT_AFKV2_CMD_SIZE      8u
#define DISPEXT_AFKV2_OOB_SIZE      24u
#define DISPEXT_AFKV2_OOB_MAX       16384u
#define DISPEXT_AFKV2_SVCCALL_SIZE  64u
#define DISPEXT_DPTX_TRACE_CAP      64u
#define DISPEXT_AFKV2_CAT_REPORT    0u
#define DISPEXT_AFKV2_CAT_COMMAND   1u
#define DISPEXT_AFKV2_CAT_RESPONSE  2u
#define DISPEXT_AFKV2_TYPE_ANNOUNCE 0x11u
#define DISPEXT_AFKV2_TYPE_OPEN     0x12u
#define DISPEXT_AFKV2_TYPE_STD_SVC  0xc0u

typedef struct _DISPEXT_AFKV2_FRAME {
    uint8_t  Seq;
    uint16_t Iface;
    uint64_t Token;
    uint8_t  Type;
    uint8_t  Category;
    uint16_t Flags;
    const uint8_t *Payload;
    size_t   PayloadSize;
} DISPEXT_AFKV2_FRAME;

static uint16_t DispExtGet16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t DispExtGet32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t DispExtGet64(const uint8_t *p) { return (uint64_t)DispExtGet32(p) | ((uint64_t)DispExtGet32(p + 4) << 32); }
static void DispExtPut16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void DispExtPut32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void DispExtPut64(uint8_t *p, uint64_t v) { DispExtPut32(p, (uint32_t)v); DispExtPut32(p + 4, (uint32_t)(v >> 32)); }

static BOOLEAN DispExtAfkV2DecodeFrame(const uint8_t *Buf, size_t Size, DISPEXT_AFKV2_FRAME *Out)
{
    uint32_t Len;
    if (Buf == NULL || Out == NULL || Size < DISPEXT_AFKV2_HDR_SIZE) return FALSE;
    Len = DispExtGet32(Buf + 4u);
    if (Len < 16u || Len > Size - 8u || Buf[17] > DISPEXT_AFKV2_CAT_RESPONSE) return FALSE;
    Out->Seq = Buf[0];
    Out->Iface = DispExtGet16(Buf + 2u);
    Out->Token = DispExtGet64(Buf + 8u);
    Out->Type = Buf[16];
    Out->Category = Buf[17];
    Out->Flags = DispExtGet16(Buf + 18u);
    Out->Payload = Buf + DISPEXT_AFKV2_HDR_SIZE;
    Out->PayloadSize = (size_t)(Len - 16u);
    return TRUE;
}

static size_t DispExtAfkV2EncodeFrame(
    uint8_t *Out, size_t Cap, uint8_t Seq, uint16_t Iface, uint64_t Token,
    uint8_t Type, uint8_t Category, uint16_t Flags,
    const void *Payload, size_t PayloadSize)
{
    if (Cap < DISPEXT_AFKV2_HDR_SIZE + PayloadSize) return 0;
    if (PayloadSize > 0 && Payload != NULL) {
        RtlMoveMemory(Out + DISPEXT_AFKV2_HDR_SIZE, Payload, PayloadSize);
    }
    RtlZeroMemory(Out, DISPEXT_AFKV2_HDR_SIZE);
    Out[0] = Seq;
    DispExtPut16(Out + 2u, Iface);
    DispExtPut32(Out + 4u, (uint32_t)(PayloadSize + 16u));
    DispExtPut64(Out + 8u, Token);
    Out[16] = Type;
    Out[17] = Category;
    DispExtPut16(Out + 18u, Flags);
    return DISPEXT_AFKV2_HDR_SIZE + PayloadSize;
}

static VOID DispExtAfkV2SendOpen(
    struct asi_dcp_afk_transport *Afk, uint16_t *SeqPtr, uint16_t Iface)
{
    uint8_t Buf[DISPEXT_AFKV2_HDR_SIZE];
    size_t Len = DispExtAfkV2EncodeFrame(
        Buf, sizeof(Buf), (uint8_t)((*SeqPtr)++), Iface, 0ULL,
        DISPEXT_AFKV2_TYPE_OPEN, DISPEXT_AFKV2_CAT_REPORT, 1u, NULL, 0u);
    if (Len > 0) {
        (void)asi_dcp_afk_transport_tx(Afk, 0u, 0u, Buf, (uint32_t)Len);
    }
}

/* Reject unsupported firmware->AP AFKv2 peer commands with kIOReturnUnsupported
 * so firmware service threads never deadlock waiting for a reply. */
static BOOLEAN DispExtAfkV2RejectCmd(
    struct asi_dcp_afk_transport *Afk,
    uint16_t *SeqPtr,
    const DISPEXT_AFKV2_FRAME *Frame)
{
    uint8_t RejPay[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE];
    uint8_t RejBuf[DISPEXT_AFKV2_HDR_SIZE + sizeof(RejPay)];
    uint8_t Flags;
    uint8_t CmdId;
    size_t PayLen;
    size_t RejLen;

    if (Frame->Category != DISPEXT_AFKV2_CAT_COMMAND ||
        Frame->Iface == 0u ||
        Frame->Payload == NULL ||
        Frame->PayloadSize < DISPEXT_AFKV2_CMD_SIZE) {
        return FALSE;
    }
    Flags = Frame->Payload[0];
    CmdId = Frame->Payload[1];
    if ((Flags & ~1u) != 0u) {
        return FALSE;
    }
    if ((Flags & 1u) != 0u &&
        Frame->PayloadSize < DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE) {
        return FALSE;
    }
    RtlZeroMemory(RejPay, sizeof(RejPay));
    RejPay[0] = Flags;
    RejPay[1] = CmdId;
    DispExtPut32(RejPay + 4u, 0xE00002C7u); /* kIOReturnUnsupported */
    PayLen = DISPEXT_AFKV2_CMD_SIZE;
    if ((Flags & 1u) != 0u) {
        RtlCopyMemory(RejPay + 8u, Frame->Payload + 8u, 16u);
        PayLen += DISPEXT_AFKV2_OOB_SIZE;
    }
    RejLen = DispExtAfkV2EncodeFrame(
        RejBuf, sizeof(RejBuf), (uint8_t)((*SeqPtr)++), Frame->Iface,
        Frame->Token, Frame->Type, DISPEXT_AFKV2_CAT_RESPONSE, 0u,
        RejPay, PayLen);
    if (RejLen > 0u) {
        (void)asi_dcp_afk_transport_tx(Afk, 0u, 0u, RejBuf, (uint32_t)RejLen);
        return TRUE;
    }
    return FALSE;
}

/* -------------------------------------------------------------------------
 * EP 0x2a / 0x2c (dcpdptx-port-epic:0) AP callback handler + service call client
 * ------------------------------------------------------------------------- */

static BOOLEAN DispExtPaIsOsOwned(_In_opt_ PPHYSICAL_MEMORY_RANGE Ranges, _In_ uint64_t Pa);

static VOID DispExtRecordDptxTrace(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ uint16_t Group,
    _In_ uint16_t Flags,
    _In_ uint32_t CallType,
    _In_ uint32_t CallLen,
    _In_ uint32_t ReplyLen,
    _In_ uint32_t InArg,
    _In_ uint32_t Status)
{
    uint32_t Idx = Ctx->DptxTraceCount % DISPEXT_DPTX_TRACE_CAP;
    Ctx->DptxTrace[Idx].Group    = Group;
    Ctx->DptxTrace[Idx].Flags    = Flags;
    Ctx->DptxTrace[Idx].CallType = CallType;
    Ctx->DptxTrace[Idx].CallLen  = CallLen;
    Ctx->DptxTrace[Idx].ReplyLen = ReplyLen;
    Ctx->DptxTrace[Idx].InArg    = InArg;
    Ctx->DptxTrace[Idx].Status   = Status;
    Ctx->DptxTraceCount++;
}

/* Check whether [Dva, Dva + Size) lies inside a driver-owned DcpDart DMA buffer
 * so we never create a duplicate mapping for an OS-owned page. */
static uint8_t *DispExtDcpFindOwnedIova(
    _In_ const DISPEXT_CONTEXT *Ctx,
    _In_ uint64_t Dva,
    _In_ size_t Size)
{
    const DISPEXT_DMA_BUF *DmaBufs[4];
    uint32_t i;

    DmaBufs[0] = &Ctx->DptxTxBuf;
    DmaBufs[1] = &Ctx->DptxRxBuf;
    DmaBufs[2] = &Ctx->IbootTxBuf;
    DmaBufs[3] = &Ctx->IbootRxBuf;
    for (i = 0u; i < ARRAYSIZE(DmaBufs); i++) {
        const DISPEXT_DMA_BUF *B = DmaBufs[i];
        if (B->Mapped && B->CpuVa != NULL && B->MappedLength >= Size &&
            Dva >= B->Iova && (Dva - B->Iova) <= B->MappedLength - Size) {
            return B->CpuVa + (size_t)(Dva - B->Iova);
        }
    }
    for (i = 0u; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++) {
        const struct asi_dcp_rtkit_buffer *B = &Ctx->Rtkit.buffers[i];
        if (B->mapping_owned && B->allocation.cpu_address != NULL &&
            B->mapped_length >= Size &&
            Dva >= B->iova && (Dva - B->iova) <= B->mapped_length - Size) {
            return B->allocation.cpu_address + (size_t)(Dva - B->iova);
        }
    }
    if (Ctx->Rtkit.application.mapping_owned &&
        Ctx->Rtkit.application.allocation.cpu_address != NULL &&
        Ctx->Rtkit.application.mapped_length >= Size &&
        Dva >= Ctx->Rtkit.application.iova &&
        (Dva - Ctx->Rtkit.application.iova) <= Ctx->Rtkit.application.mapped_length - Size) {
        return Ctx->Rtkit.application.allocation.cpu_address +
               (size_t)(Dva - Ctx->Rtkit.application.iova);
    }
    return NULL;
}

static BOOLEAN DispExtComputeRamBounds(
    _In_opt_ PPHYSICAL_MEMORY_RANGE Ranges,
    _In_ uint32_t PaWidth,
    _Out_ uint64_t *OutMinPa,
    _Out_ uint64_t *OutMaxPa)
{
    uint64_t MinBase = UINT64_MAX;
    uint64_t MaxEnd = 0u;
    uint64_t PaLimit;

    if (Ranges == NULL) {
        return FALSE;
    }
    for (; Ranges->BaseAddress.QuadPart != 0 || Ranges->NumberOfBytes.QuadPart != 0; Ranges++) {
        uint64_t Base = (uint64_t)Ranges->BaseAddress.QuadPart;
        uint64_t Len  = (uint64_t)Ranges->NumberOfBytes.QuadPart;
        if (Len == 0u || Base > UINT64_MAX - Len) {
            continue;
        }
        if (Base < MinBase) {
            MinBase = Base;
        }
        if (Base + Len > MaxEnd) {
            MaxEnd = Base + Len;
        }
    }
    if (MinBase == UINT64_MAX || MaxEnd <= MinBase) {
        return FALSE;
    }
    /* Apple Silicon DRAM starts at >= 0x800000000 (T8xxx) or 0x10000000000 (T6xxx);
     * firmware carveouts sit directly above OS-managed RAM at the top of DRAM. */
    MinBase &= ~UINT64_C(0x3FFFFFFF);
    if (MinBase < UINT64_C(0x800000000)) {
        return FALSE;
    }
    PaLimit = (PaWidth >= 63u) ? UINT64_MAX : (UINT64_C(1) << PaWidth);
    MaxEnd = ((MaxEnd + UINT64_C(0x3FFFFFFF)) & ~UINT64_C(0x3FFFFFFF)) + UINT64_C(0x40000000);
    if (MaxEnd > PaLimit) {
        MaxEnd = PaLimit;
    }
    *OutMinPa = MinBase;
    *OutMaxPa = MaxEnd;
    return (MaxEnd > MinBase) ? TRUE : FALSE;
}

static BOOLEAN DispExtDcpDartTranslatePage(
    _In_ const DISPEXT_CONTEXT *Ctx,
    _In_ uint64_t PageDva,
    _In_opt_ PPHYSICAL_MEMORY_RANGE Ranges,
    _In_ uint64_t RamMinPa,
    _In_ uint64_t RamMaxPa,
    _Out_ uint64_t *OutPagePa)
{
    const struct ntasi_dart_params *Params;
    uint64_t L1Pte = 0u;
    uint64_t L2Pa = 0u;
    uint64_t L2Pte = 0u;
    uint64_t PagePa = 0u;
    uint32_t L1Idx;
    uint32_t L2Idx;
    BOOLEAN FourLevel;
    uint32_t w;

    BOOLEAN DcpIsT8020;

    if (!Ctx->DcpDart.Attached || Ctx->DcpDart.RootVa == NULL) {
        return FALSE;
    }
    DcpIsT8020 = (Ctx->DcpDartKind == DispExtDartT8020) ? TRUE : FALSE;
    if (DcpIsT8020) {
        Params = &ntasi_dart_params_t8020;
    } else if (Ctx->DcpDart.IsT6000) {
        Params = &ntasi_dart_params_t6000;
    } else {
        Params = &ntasi_dart_params_t8110;
    }
    FourLevel = (!Ctx->DcpDart.IsT6000 && !DcpIsT8020 &&
                 (Ctx->DcpDart.Snapshot.tcr & NTASI_DART_T8110_HANDOFF_TCR_FOUR_LEVELS) != 0u)
                    ? TRUE : FALSE;

    L1Idx = (uint32_t)((PageDva >> 25) & (DcpIsT8020 ? 0x7Fu : 0x7FFu));
    L2Idx = (uint32_t)((PageDva >> 14) & 0x7FFu);

    if (FourLevel) {
        uint32_t L0Idx = (uint32_t)((PageDva >> 36) & 0x7FFu);
        if (L0Idx == (uint32_t)(APPLE_DISPLAY_DCP_DVA_PREFIX >> 36)) {
            L1Pte = READ_REGISTER_ULONG64(
                (volatile ULONG64 *)&((uint64_t *)Ctx->DcpDart.RootVa)[L1Idx]);
        } else {
            uint64_t L0Pa = (uint64_t)((Ctx->DcpDart.Snapshot.ttbr &
                                        NTASI_DART_T8110_HANDOFF_TTBR_ADDRESS_MASK) >> 2) << 14;
            uint64_t L0Pte = 0u;
            uint64_t L1Pa = 0u;
            PHYSICAL_ADDRESS Pa;
            uint64_t *Tbl;

            if (L0Pa < RamMinPa || L0Pa > RamMaxPa - NTASI_DART_PAGE_SIZE ||
                DispExtPaIsOsOwned(Ranges, L0Pa)) {
                return FALSE;
            }
            Pa.QuadPart = (LONGLONG)L0Pa;
            Tbl = (uint64_t *)MmMapIoSpaceEx(Pa, NTASI_DART_PAGE_SIZE,
                                             PAGE_READONLY | PAGE_WRITECOMBINE);
            if (Tbl == NULL) {
                return FALSE;
            }
            L0Pte = READ_REGISTER_ULONG64((volatile ULONG64 *)&Tbl[L0Idx]);
            MmUnmapIoSpace((PVOID)Tbl, NTASI_DART_PAGE_SIZE);
            if (!ntasi_dart_pte_is_valid(L0Pte) ||
                ntasi_dart_pte_decode(Params, L0Pte, &L1Pa) != NTASI_DART_OK ||
                L1Pa < RamMinPa || L1Pa > RamMaxPa - NTASI_DART_PAGE_SIZE ||
                DispExtPaIsOsOwned(Ranges, L1Pa)) {
                return FALSE;
            }
            Pa.QuadPart = (LONGLONG)L1Pa;
            Tbl = (uint64_t *)MmMapIoSpaceEx(Pa, NTASI_DART_PAGE_SIZE,
                                             PAGE_READONLY | PAGE_WRITECOMBINE);
            if (Tbl == NULL) {
                return FALSE;
            }
            L1Pte = READ_REGISTER_ULONG64((volatile ULONG64 *)&Tbl[L1Idx]);
            MmUnmapIoSpace((PVOID)Tbl, NTASI_DART_PAGE_SIZE);
        }
    } else {
        L1Pte = READ_REGISTER_ULONG64(
            (volatile ULONG64 *)&((uint64_t *)Ctx->DcpDart.RootVa)[L1Idx]);
    }

    if (!ntasi_dart_pte_is_valid(L1Pte) ||
        ntasi_dart_pte_decode(Params, L1Pte, &L2Pa) != NTASI_DART_OK) {
        return FALSE;
    }

    /* Check our own Runtime-owned L2 tables first to avoid remapping OS RAM. */
    for (w = 0u; w < Ctx->DcpDart.Runtime.window_count; w++) {
        if (Ctx->DcpDart.Runtime.tables[w].owned &&
            Ctx->DcpDart.Runtime.tables[w].physical_address == L2Pa &&
            Ctx->DcpDart.Runtime.tables[w].cpu_address != NULL) {
            L2Pte = Ctx->DcpDart.Runtime.tables[w].cpu_address[L2Idx];
            goto HaveL2Pte;
        }
    }

    if (L2Pa < RamMinPa || L2Pa > RamMaxPa - NTASI_DART_PAGE_SIZE ||
        DispExtPaIsOsOwned(Ranges, L2Pa)) {
        return FALSE;
    }
    {
        PHYSICAL_ADDRESS Pa;
        uint64_t *L2Va;

        Pa.QuadPart = (LONGLONG)L2Pa;
        L2Va = (uint64_t *)MmMapIoSpaceEx(Pa, NTASI_DART_PAGE_SIZE,
                                          PAGE_READONLY | PAGE_WRITECOMBINE);
        if (L2Va == NULL) {
            return FALSE;
        }
        L2Pte = READ_REGISTER_ULONG64((volatile ULONG64 *)&L2Va[L2Idx]);
        MmUnmapIoSpace((PVOID)L2Va, NTASI_DART_PAGE_SIZE);
    }

HaveL2Pte:
    if (!ntasi_dart_pte_is_valid(L2Pte) ||
        ntasi_dart_pte_decode(Params, L2Pte, &PagePa) != NTASI_DART_OK) {
        return FALSE;
    }
    if (PagePa < RamMinPa || PagePa > RamMaxPa - NTASI_DART_PAGE_SIZE ||
        DispExtPaIsOsOwned(Ranges, PagePa)) {
        return FALSE;
    }
    *OutPagePa = PagePa;
    return TRUE;
}

/* Read from or write to an IOP-owned buffer mapped in DcpDart (AFKv2 OOB calls).
 * Every 16 KiB page must resolve through the live DART tables into DRAM carveout
 * (or a driver-owned DcpDart DMA buffer). Passing Buffer == NULL only validates. */
static BOOLEAN DispExtDcpDartAccessRemote(
    _In_ const DISPEXT_CONTEXT *Ctx,
    _In_ uint64_t Dva,
    _Inout_updates_bytes_opt_(Size) void *Buffer,
    _In_ size_t Size,
    _In_ BOOLEAN ToIop)
{
    uint8_t *OwnedVa;
    PPHYSICAL_MEMORY_RANGE Ranges;
    uint64_t RamMinPa = 0u, RamMaxPa = 0u;
    uint32_t PaWidth;
    size_t Offset;

    if (Size == 0u || Size > DISPEXT_AFKV2_OOB_MAX || Dva > UINT64_MAX - (uint64_t)Size) {
        return FALSE;
    }

    OwnedVa = DispExtDcpFindOwnedIova(Ctx, Dva, Size);
    if (OwnedVa != NULL) {
        if (Buffer != NULL) {
            if (ToIop) {
                RtlCopyMemory(OwnedVa, Buffer, Size);
                DispExtDrainWriteCombine();
            } else {
                KeMemoryBarrier();
                RtlCopyMemory(Buffer, OwnedVa, Size);
            }
        }
        return TRUE;
    }

    Ranges = MmGetPhysicalMemoryRanges();
    PaWidth = Ctx->DcpDart.Snapshot.pa_width ? Ctx->DcpDart.Snapshot.pa_width : 42u;
    if (!DispExtComputeRamBounds(Ranges, PaWidth, &RamMinPa, &RamMaxPa)) {
        if (Ranges != NULL) {
            ExFreePool(Ranges);
        }
        return FALSE;
    }

    /* Pass 1: validate every page of the remote range before any copy. */
    for (Offset = 0u; Offset < Size;) {
        uint64_t Addr = Dva + (uint64_t)Offset;
        uint64_t PageDva = Addr & ~((uint64_t)NTASI_DART_PAGE_SIZE - 1u);
        size_t PageOff = (size_t)(Addr & ((uint64_t)NTASI_DART_PAGE_SIZE - 1u));
        size_t Chunk = min(Size - Offset, (size_t)NTASI_DART_PAGE_SIZE - PageOff);
        uint64_t PagePa = 0u;

        if (!DispExtDcpDartTranslatePage(Ctx, PageDva, Ranges, RamMinPa, RamMaxPa, &PagePa)) {
            ExFreePool(Ranges);
            return FALSE;
        }
        Offset += Chunk;
    }

    if (Buffer == NULL) {
        ExFreePool(Ranges);
        return TRUE;
    }

    /* Pass 2: copy chunk-by-chunk through Normal-NC (PAGE_WRITECOMBINE) mappings. */
    for (Offset = 0u; Offset < Size;) {
        uint64_t Addr = Dva + (uint64_t)Offset;
        uint64_t PageDva = Addr & ~((uint64_t)NTASI_DART_PAGE_SIZE - 1u);
        size_t PageOff = (size_t)(Addr & ((uint64_t)NTASI_DART_PAGE_SIZE - 1u));
        size_t Chunk = min(Size - Offset, (size_t)NTASI_DART_PAGE_SIZE - PageOff);
        uint64_t PagePa = 0u;
        PHYSICAL_ADDRESS Pa;
        uint8_t *Mapped;

        if (!DispExtDcpDartTranslatePage(Ctx, PageDva, Ranges, RamMinPa, RamMaxPa, &PagePa)) {
            ExFreePool(Ranges);
            return FALSE;
        }
        Pa.QuadPart = (LONGLONG)PagePa;
        Mapped = (uint8_t *)MmMapIoSpaceEx(
            Pa, NTASI_DART_PAGE_SIZE,
            ToIop ? (PAGE_READWRITE | PAGE_WRITECOMBINE)
                  : (PAGE_READONLY | PAGE_WRITECOMBINE));
        if (Mapped == NULL) {
            ExFreePool(Ranges);
            return FALSE;
        }
        if (ToIop) {
            RtlCopyMemory(Mapped + PageOff, (const uint8_t *)Buffer + Offset, Chunk);
            DispExtDrainWriteCombine();
        } else {
            KeMemoryBarrier();
            RtlCopyMemory((uint8_t *)Buffer + Offset, Mapped + PageOff, Chunk);
        }
        MmUnmapIoSpace(Mapped, NTASI_DART_PAGE_SIZE);
        Offset += Chunk;
    }

    if (ToIop) {
        DispExtDrainWriteCombine();
    }
    ExFreePool(Ranges);
    return TRUE;
}

static uint32_t DispExtDispatchDptxApCall(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ BOOLEAN IsV2,
    _In_ BOOLEAN IsOob,
    _In_ uint16_t Group,
    _In_ uint32_t CallType,
    _In_reads_bytes_(CallBodyLen) const uint8_t *CallBody,
    _In_ size_t CallBodyLen,
    _Out_writes_bytes_(ReplyCap) uint8_t *ReplyBody,
    _In_ size_t ReplyCap,
    _Inout_ size_t *ReplyBodyLenOut)
{
    size_t ReplyBodyLen = *ReplyBodyLenOut;
    uint32_t RateEnum = 0;
    uint32_t InArg = 0;
    uint32_t RetStatus = 0u;
    APPLE_TYPEC_DP_STATE_REQUEST StateReq;
    APPLE_TYPEC_DP_STATE_RESPONSE StateResp;
    APPLE_TYPEC_DP_RATE_REQUEST RateReq;
    APPLE_TYPEC_DP_DRIVE_REQUEST DriveReq;
    APPLE_TYPEC_DP_XBAR_REQUEST XbarReq;
    NTSTATUS St;

    Ctx->Status.DptxApCallCount++;
    if (ReplyBodyLen > ReplyCap) {
        ReplyBodyLen = ReplyCap;
    }
    if (CallBodyLen >= 20u) {
        InArg = DispExtGet32(CallBody + 16u);
    } else if (CallBodyLen >= 4u) {
        InArg = DispExtGet32(CallBody);
    }

    /* Default: echo request body with retcode=0 (matching m1n1 ECHO_ACK) */
    RtlZeroMemory(ReplyBody, ReplyCap);
    if (CallBodyLen > 0u && ReplyBodyLen > 0u) {
        size_t CopyLen = (CallBodyLen < ReplyBodyLen) ? CallBodyLen : ReplyBodyLen;
        RtlCopyMemory(ReplyBody, CallBody, CopyLen);
    }
    if (ReplyBodyLen >= 4u) {
        RtlZeroMemory(ReplyBody, 4u);
    }

    KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplayExt: DPTX AP call oob=%u grp=%u type=%u bodyLen=%Iu repLen=%Iu\n",
               IsOob ? 1u : 0u, Group, CallType, CallBodyLen, ReplyBodyLen));

    /* Firmware 27 on EP 0x2c: commands 3 and 4 of group 1 are link records with firmware
     * pointers. On EP 0x2a they are the drive settings handled below. */
    if (IsV2 && Ctx->DptxEp == DISPEXT_EP_DPTX_DESKTOP && Group == 1u && (CallType == 3u || CallType == 4u)) {
        size_t n = min(CallBodyLen, ReplyBodyLen);
        size_t ResultOff = (CallType == 3u) ? 0u : 16u;

        if (n < ResultOff + 4u) {
            RetStatus = 0xE00002C2u; /* kIOReturnBadArgument */
            goto Done;
        }
        RtlCopyMemory(ReplyBody, CallBody, n);
        RtlZeroMemory(ReplyBody + ResultOff, 4u);
        if (n > 32u) {
            RtlZeroMemory(ReplyBody + 32u, n - 32u);
        }
        goto Done;
    }
    if (IsV2 && Ctx->DptxEp == DISPEXT_EP_DPTX_DESKTOP && Group != 0u) {
        RetStatus = 0xE00002C7u; /* kIOReturnUnsupported */
        goto Done;
    }

    /* Firmware 27 (AFKv2) on EP 0x2a: group 1 carries SET/GET_DRIVE_SETTINGS. */
    uint16_t EffGroup = IsV2 ? (uint16_t)(Group & ~1u) : Group;

    if (EffGroup == 0u) switch (CallType) {
    case ASI_DCPDPTX_APCALL_ACTIVATE:
        RtlZeroMemory(Ctx->DriveVolt, sizeof(Ctx->DriveVolt));
        RtlZeroMemory(Ctx->DrivePre, sizeof(Ctx->DrivePre));
        RtlZeroMemory(&StateReq, sizeof(StateReq));
        RtlZeroMemory(&StateResp, sizeof(StateResp));
        StateReq.PortIndex = Ctx->PortIndex;
        St = DispExtCallTypeCIoctl(
            IOCTL_APPLE_TYPEC_DP_GET_STATE,
            &StateReq, sizeof(StateReq),
            &StateResp, sizeof(StateResp));
        if (NT_SUCCESS(St)) {
            Ctx->IsTunneled        = (StateResp.IsTunneled != 0u) ? TRUE : FALSE;
            Ctx->TunnelDpIn        = StateResp.TunnelDpIn;
            Ctx->TunnelMaxRateMbps = StateResp.TunnelMaxRateMbps;
            Ctx->MaxLanes = (StateResp.MaxLanes >= 1u && StateResp.MaxLanes <= 4u)
                                ? StateResp.MaxLanes : (Ctx->IsTunneled ? 4u : 2u);
            Ctx->ActiveLanes = Ctx->MaxLanes;
            if (StateResp.LinkRateMbps != 0u) {
                Ctx->LinkRateMbps = StateResp.LinkRateMbps;
                Ctx->LinkRateEnum = DispExtMbpsToRateEnum(StateResp.LinkRateMbps);
            }
        }
        if (Ctx->IsTunneled) {
            /* Tunneled DP: route DPXBAR (no clocks yet), then activate dpin. */
            RtlZeroMemory(&XbarReq, sizeof(XbarReq));
            XbarReq.PortIndex = Ctx->PortIndex;
            XbarReq.Up = 2u;
            (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
            (VOID)DispExtCallUsb4DpActive(Ctx->PortIndex, Ctx->TunnelDpIn, TRUE);
            Ctx->Status.ActiveLanes = Ctx->ActiveLanes ? Ctx->ActiveLanes : 4u;
        } else {
            /* Bring up DPXBAR + AUX + AUSPLL at initial rate */
            RtlZeroMemory(&RateReq, sizeof(RateReq));
            RateReq.PortIndex = Ctx->PortIndex;
            RateReq.LinkRateMbps = (Ctx->LinkRateMbps != 0u) ? Ctx->LinkRateMbps : 5400u;
            RateReq.BringXbarUp = 1u;
            Ctx->Status.LinkRateMbps = RateReq.LinkRateMbps;
            Ctx->Status.ActiveLanes  = Ctx->ActiveLanes ? Ctx->ActiveLanes : (Ctx->MaxLanes ? Ctx->MaxLanes : 2u);
            (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RateReq, sizeof(RateReq), NULL, 0);
        }
        break;

    case ASI_DCPDPTX_APCALL_DEACTIVATE:
        RtlZeroMemory(Ctx->DriveVolt, sizeof(Ctx->DriveVolt));
        RtlZeroMemory(Ctx->DrivePre, sizeof(Ctx->DrivePre));
        if (Ctx->IsTunneled) {
            (VOID)DispExtCallUsb4DpActive(Ctx->PortIndex, Ctx->TunnelDpIn, FALSE);
        }
        RtlZeroMemory(&XbarReq, sizeof(XbarReq));
        XbarReq.PortIndex = Ctx->PortIndex;
        XbarReq.Up = 0u;
        (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
        if (Ctx->IsTunneled) {
            RtlZeroMemory(&RateReq, sizeof(RateReq));
            RateReq.PortIndex = Ctx->PortIndex;
            RateReq.LinkRateMbps = 0u;
            RateReq.BringXbarUp = 0u;
            (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RateReq, sizeof(RateReq), NULL, 0);
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_MAX_DRIVE_SETTINGS:
        if (IsV2 && ReplyBodyLen >= 28u) {
            /* Firmware 27: {retcode=0 at +0, type=0 at +16, max_voltage=3 at +20, max_pre=3 at +24} */
            uint32_t Zero = 0u, MaxLvl = 3u;
            RtlZeroMemory(ReplyBody, ReplyBodyLen);
            RtlCopyMemory(ReplyBody + 16u, &Zero, 4u);
            RtlCopyMemory(ReplyBody + 20u, &MaxLvl, 4u);
            RtlCopyMemory(ReplyBody + 24u, &MaxLvl, 4u);
        } else if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE) {
            asi_dcpdptx_apcall_max_drive_settings_pack(0u, 3u, 3u, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_SET_DRIVE_SETTINGS:
        /* Firmware 27: count at +16, 12-byte {type, volt, pre} entries at +32; status=0 at +0 */
        if (CallBodyLen >= 32u) {
            uint32_t LaneCnt = 0;
            uint32_t i;
            RtlCopyMemory(&LaneCnt, CallBody + 16u, 4u);
            if (!IsV2 && LaneCnt == 0u) {
                LaneCnt = Ctx->ActiveLanes ? Ctx->ActiveLanes : 2u;
            }
            if (LaneCnt > 4u) {
                if (IsV2) {
                    RetStatus = 0xE00002C2u;
                    goto Done;
                }
                LaneCnt = 4u;
            }
            if (LaneCnt > 0u && CallBodyLen >= 32u + LaneCnt * 12u) {
                RtlZeroMemory(&DriveReq, sizeof(DriveReq));
                DriveReq.PortIndex = Ctx->PortIndex;
                DriveReq.LaneCount = LaneCnt;
                for (i = 0; i < LaneCnt; i++) {
                    uint32_t Fmt = 0, Volt = 0, Pre = 0;
                    RtlCopyMemory(&Fmt,  CallBody + 32u + i * 12u + 0u, 4u);
                    RtlCopyMemory(&Volt, CallBody + 32u + i * 12u + 4u, 4u);
                    RtlCopyMemory(&Pre,  CallBody + 32u + i * 12u + 8u, 4u);
                    if (IsV2 && (Fmt != 0u || Volt > 3u || Pre > 3u || (Volt + Pre) > 3u)) {
                        RetStatus = 0xE00002C2u;
                        goto Done;
                    }
                    if (Volt > 3u) Volt = 3u;
                    if (Pre > 3u) Pre = 3u;
                    if (Volt + Pre > 3u) Pre = 3u - Volt;
                    Ctx->DriveVolt[i] = (uint8_t)Volt;
                    Ctx->DrivePre[i]  = (uint8_t)Pre;
                    DriveReq.Voltage[i] = (uint8_t)Volt;
                    DriveReq.PreEmph[i] = (uint8_t)Pre;
                }
                if (!Ctx->IsTunneled) {
                    (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_DRIVE, &DriveReq, sizeof(DriveReq), NULL, 0);
                }
            } else if (IsV2 && LaneCnt > 0u) {
                RetStatus = 0xE00002C2u;
                goto Done;
            }
            if (IsV2 && ReplyBodyLen >= 32u + LaneCnt * 12u) {
                RtlZeroMemory(ReplyBody, ReplyBodyLen);
                RtlCopyMemory(ReplyBody + 16u, &LaneCnt, 4u);
                for (i = 0; i < LaneCnt; i++) {
                    uint32_t Type = 0u;
                    uint32_t Volt = Ctx->DriveVolt[i];
                    uint32_t Pre  = Ctx->DrivePre[i];
                    RtlCopyMemory(ReplyBody + 32u + i * 12u + 0u, &Type, 4u);
                    RtlCopyMemory(ReplyBody + 32u + i * 12u + 4u, &Volt, 4u);
                    RtlCopyMemory(ReplyBody + 32u + i * 12u + 8u, &Pre,  4u);
                }
            }
        } else if (IsV2) {
            RetStatus = 0xE00002C2u;
            goto Done;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_DRIVE_SETTINGS:
        /* Firmware 27: count at +0 (preserved!), status=0 at +16, 12-byte entries at +32 */
        if (ReplyBodyLen >= 32u) {
            uint32_t LaneCnt = Ctx->ActiveLanes ? Ctx->ActiveLanes : 2u;
            uint32_t i;
            if (IsV2 && CallBodyLen >= 4u) {
                RtlCopyMemory(&LaneCnt, CallBody + 0u, 4u);
            }
            if (LaneCnt > 4u) {
                if (IsV2) {
                    RetStatus = 0xE00002C2u;
                    goto Done;
                }
                LaneCnt = 4u;
            }
            RtlZeroMemory(ReplyBody, ReplyBodyLen);
            RtlCopyMemory(ReplyBody + 0u, &LaneCnt, 4u);
            for (i = 0; i < LaneCnt && (32u + (i + 1u) * 12u) <= ReplyBodyLen; i++) {
                uint32_t Type = 0u;
                uint32_t Volt = Ctx->DriveVolt[i];
                uint32_t Pre  = Ctx->DrivePre[i];
                RtlCopyMemory(ReplyBody + 32u + i * 12u + 0u, &Type, 4u);
                RtlCopyMemory(ReplyBody + 32u + i * 12u + 4u, &Volt, 4u);
                RtlCopyMemory(ReplyBody + 32u + i * 12u + 8u, &Pre,  4u);
            }
        } else if (IsV2) {
            RetStatus = 0xE00002C2u;
            goto Done;
        }
        break;

    case ASI_DCPDPTX_APCALL_WILL_CHANGE_LINK_CONFIG:
        RtlZeroMemory(&XbarReq, sizeof(XbarReq));
        XbarReq.PortIndex = Ctx->PortIndex;
        XbarReq.Up = 0u;
        (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
        break;

    case ASI_DCPDPTX_APCALL_DID_CHANGE_LINK_CONFIG:
        if (Ctx->IsTunneled) {
            if (Ctx->LinkRateMbps != 0u) {
                RtlZeroMemory(&XbarReq, sizeof(XbarReq));
                XbarReq.PortIndex = Ctx->PortIndex;
                XbarReq.Up = 1u;
                Ctx->LastXbarUpSt = (uint32_t)DispExtCallTypeCIoctl(
                    IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
                DispExtSleepMs(5u);
                Ctx->LastUsb4ActSt = (uint32_t)DispExtCallUsb4DpActive(Ctx->PortIndex, Ctx->TunnelDpIn, TRUE);
            }
        } else {
            DispExtSleepMs(10u);
            if (Ctx->LinkRateMbps != 0u) {
                RtlZeroMemory(&XbarReq, sizeof(XbarReq));
                XbarReq.PortIndex = Ctx->PortIndex;
                XbarReq.Up = 1u;
                Ctx->LastXbarUpSt = (uint32_t)DispExtCallTypeCIoctl(
                    IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
            }
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_MAX_LINK_RATE:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LINK_RATE_SIZE) {
            uint32_t TunMbps = Ctx->TunnelMaxRateMbps ? Ctx->TunnelMaxRateMbps : 8100u;
            /* Cap advertised max link rate at verified HBR3 (8100 Mbps x 4 = 32.4 Gbps,
             * which supports 4K@144Hz with DSC) until DCP v27 UHBR wire codes are verified. */
            if (TunMbps > 8100u) {
                TunMbps = 8100u;
            }
            uint32_t MaxRate = Ctx->IsTunneled
                ? DispExtMbpsToRateEnum(TunMbps)
                : ASI_DCPDPTX_LINK_RATE_HBR3;
            asi_dcpdptx_apcall_link_rate_pack(0u, MaxRate, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LINK_RATE_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_LINK_RATE:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LINK_RATE_SIZE) {
            asi_dcpdptx_apcall_link_rate_pack(0u, Ctx->LinkRateEnum, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LINK_RATE_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_SET_LINK_RATE:
        if (CallBodyLen >= 17u) {
            RateEnum = (uint32_t)CallBody[16u];
            uint32_t Mbps = DispExtRateEnumToMbps(RateEnum);
            InArg = RateEnum;
            if (RateEnum == 0u || Mbps != 0u) {
                Ctx->LinkRateEnum = RateEnum;
                Ctx->LinkRateMbps = Mbps;
                Ctx->Status.LinkRateMbps = Mbps;
                if (Mbps == 0u) {
                    RtlZeroMemory(&XbarReq, sizeof(XbarReq));
                    XbarReq.PortIndex = Ctx->PortIndex;
                    XbarReq.Up = 0u;
                    (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
                }
                RtlZeroMemory(&RateReq, sizeof(RateReq));
                RateReq.PortIndex = Ctx->PortIndex;
                RateReq.LinkRateMbps = Mbps;
                RateReq.BringXbarUp = ((!Ctx->IsTunneled || Ctx->ChipId == 0x6050u) && Mbps != 0u) ? 1u : 0u;
                Ctx->LastSetRateMbps = Mbps;
                Ctx->LastSetRateSt = (uint32_t)DispExtCallTypeCIoctl(
                    IOCTL_APPLE_TYPEC_DP_SET_RATE, &RateReq, sizeof(RateReq), NULL, 0);
            }
        }
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LINK_RATE_SIZE) {
            asi_dcpdptx_apcall_link_rate_pack(0u, Ctx->LinkRateEnum, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LINK_RATE_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_MAX_LANE_COUNT:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE) {
            asi_dcpdptx_apcall_lane_count_pack(0u, (uint64_t)(Ctx->MaxLanes ? Ctx->MaxLanes : 2u), ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_ACTIVE_LANE_COUNT:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE) {
            asi_dcpdptx_apcall_lane_count_pack(0u, (uint64_t)Ctx->ActiveLanes, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_SET_ACTIVE_LANE_COUNT:
        if (CallBodyLen >= 20u) {
            uint32_t LaneCnt = 0u;
            RtlCopyMemory(&LaneCnt, CallBody + 16u, 4u);
            InArg = LaneCnt;
            if (LaneCnt <= 4u && LaneCnt != 3u) {
                Ctx->ActiveLanes = LaneCnt;
                Ctx->Status.ActiveLanes = LaneCnt;
            }
        }
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE) {
            asi_dcpdptx_apcall_lane_count_pack(0u, (uint64_t)Ctx->ActiveLanes, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_SET_DOWN_SPREAD:
        if (CallBodyLen < 17u) {
            RetStatus = 0xE00002C2u;
        } else {
            InArg = (uint32_t)CallBody[16u];
            RetStatus = (CallBody[16u] != 0u) ? 0xE00002C7u : 0u;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_SUPPORTS_DOWN_SPREAD:
    case ASI_DCPDPTX_APCALL_GET_DOWN_SPREAD:
    case 26u: /* GetVirtualDeviceMode: physical display path */
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_SUPPORT_SIZE) {
            asi_dcpdptx_apcall_support_pack(0u, 0u, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_SUPPORT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_SUPPORTS_LANE_MAPPING:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_SUPPORT_SIZE) {
            asi_dcpdptx_apcall_support_pack(0u, 0u, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_SUPPORT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_GET_SUPPORTS_HPD:
        if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_SUPPORT_SIZE) {
            /* Behind a DP-to-HDMI converter the driver reports HPD itself. */
            asi_dcpdptx_apcall_support_pack(0u, Ctx->IsDp2Hdmi ? 0u : 1u, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_SUPPORT_SIZE;
        }
        break;

    case ASI_DCPDPTX_APCALL_SET_TILED_DISPLAY_HINTS:
        if (IsV2 && CallBodyLen == 160u && ReplyBodyLen >= 160u) {
            /* Firmware 27 160-byte hints record: preserve hints[0] at +0, clear completion status at +0x90. */
            RtlCopyMemory(ReplyBody, CallBody, 160u);
            RtlZeroMemory(ReplyBody + 0x90u, 4u);
            ReplyBodyLen = 160u;
        } else if (ReplyBodyLen >= ASI_DCPDPTX_APCALL_TILED_SIZE) {
            asi_dcpdptx_apcall_tiled_reply_pack(ASI_DCPDPTX_TILED_RETCODE_UNSUPPORTED, ReplyBody);
            ReplyBodyLen = ASI_DCPDPTX_APCALL_TILED_SIZE;
        }
        break;

    default:
        break;
    }

Done:
    *ReplyBodyLenOut = ReplyBodyLen;
    DispExtRecordDptxTrace(
        Ctx, Group, IsOob ? 1u : 0u, CallType,
        (uint32_t)CallBodyLen, (uint32_t)ReplyBodyLen, InArg, RetStatus);
    return RetStatus;
}

static VOID DispExtHandleDptxApCall(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ uint32_t Channel,
    _In_ uint16_t SubSeq,
    _In_ BOOLEAN IsV2,
    _In_ uint64_t V2Token,
    _In_ uint8_t V2CmdId,
    _In_reads_bytes_(PayloadLen) const uint8_t *Payload,
    _In_ size_t PayloadLen)
{
    uint32_t Unk0 = 0, Unk1 = 0, CallType = 0, CallLen = 0, CallMagic = 0;
    uint16_t Group = 0;
    const uint8_t *CallBody;
    size_t CallBodyLen;
    uint8_t ReplyBody[256];
    size_t ReplyBodyLen;
    uint8_t ReplyPayload[384];
    size_t ReplyPayloadLen = 0;
    uint8_t AckBuf[512];
    size_t AckLen = 0;
    uint32_t RetStatus;

    if (IsV2) {
        if (PayloadLen < DISPEXT_AFKV2_SVCCALL_SIZE) {
            return;
        }
        Group = DispExtGet16(Payload + 2u);
        CallType = DispExtGet32(Payload + 4u);
        CallLen = DispExtGet32(Payload + 8u);
        CallMagic = DispExtGet32(Payload + 12u);
        if (CallMagic != ASI_DCPDPTX_SVC_CALL_MAGIC) {
            return;
        }
        CallBody = Payload + DISPEXT_AFKV2_SVCCALL_SIZE;
        CallBodyLen = PayloadLen - DISPEXT_AFKV2_SVCCALL_SIZE;
    } else {
        if (PayloadLen < ASI_DCPDPTX_APCALL_HDR_SIZE) {
            return;
        }
        if (asi_dcpdptx_apcall_hdr_parse(Payload, &Unk0, &Unk1, &CallType, &CallLen, &CallMagic) != ASI_DCPDPTX_OK) {
            return;
        }
        CallBody = Payload + ASI_DCPDPTX_APCALL_HDR_SIZE;
        CallBodyLen = PayloadLen - ASI_DCPDPTX_APCALL_HDR_SIZE;
    }

    if (CallLen > sizeof(ReplyBody)) {
        CallLen = sizeof(ReplyBody);
    }
    ReplyBodyLen = (CallLen > 0u) ? CallLen : CallBodyLen;
    if (ReplyBodyLen > sizeof(ReplyBody)) {
        ReplyBodyLen = sizeof(ReplyBody);
    }

    RetStatus = DispExtDispatchDptxApCall(
        Ctx, IsV2, FALSE, Group, CallType, CallBody, CallBodyLen,
        ReplyBody, sizeof(ReplyBody), &ReplyBodyLen);

    if (IsV2) {
        uint8_t CmdReply[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_SVCCALL_SIZE + sizeof(ReplyBody)];
        size_t OutBodyLen = (CallLen > 0u && CallLen <= sizeof(ReplyBody)) ? CallLen : ReplyBodyLen;
        RtlZeroMemory(CmdReply, DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_SVCCALL_SIZE + OutBodyLen);
        CmdReply[0] = 0u;
        CmdReply[1] = V2CmdId;
        DispExtPut32(CmdReply + 4u, RetStatus);
        RtlCopyMemory(CmdReply + DISPEXT_AFKV2_CMD_SIZE, Payload, DISPEXT_AFKV2_SVCCALL_SIZE);
        DispExtPut32(CmdReply + DISPEXT_AFKV2_CMD_SIZE + 8u, (uint32_t)OutBodyLen);
        if (RetStatus == 0u && ReplyBodyLen > 0u) {
            size_t CopyLen = (ReplyBodyLen < OutBodyLen) ? ReplyBodyLen : OutBodyLen;
            RtlCopyMemory(CmdReply + DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_SVCCALL_SIZE, ReplyBody, CopyLen);
        }
        AckLen = DispExtAfkV2EncodeFrame(
            AckBuf, sizeof(AckBuf), (uint8_t)(Ctx->DptxSeq++), (uint16_t)Channel,
            V2Token, DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_RESPONSE, 0u,
            CmdReply, DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_SVCCALL_SIZE + OutBodyLen);
        if (AckLen > 0u) {
            (void)asi_dcp_afk_transport_tx(&Ctx->AfkDptx, 0u, 0u, AckBuf, (uint32_t)AckLen);
        }
        return;
    }

    if (asi_dcpdptx_apcall_reply_payload_pack(
            Payload, ReplyBody, ReplyBodyLen,
            ReplyPayload, sizeof(ReplyPayload), &ReplyPayloadLen) != ASI_DCPDPTX_OK) {
        return;
    }

    if (asi_dcpdptx_notify_ack_pack(
            Ctx->DptxSeq++, SubSeq, ReplyPayload, ReplyPayloadLen,
            AckBuf, sizeof(AckBuf), &AckLen) != ASI_DCPDPTX_OK) {
        return;
    }

    (void)asi_dcp_afk_transport_tx(
        &Ctx->AfkDptx, Channel, NTASI_EPIC_TYPE_NOTIFY_ACK, AckBuf, (uint32_t)AckLen);
}

/* Firmware 27 (e.g. T6050 EP 0x2c) out-of-band DPTX service calls (flags bit 0):
 * request in firmware's txbuf, reply to firmware's rxbuf, both translated through DcpDart. */
static VOID DispExtHandleDptxOobCall(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ const DISPEXT_AFKV2_FRAME *Frame)
{
    uint8_t CmdId;
    uint32_t CmdCap;
    uint64_t RxBuf, TxBuf;
    uint32_t RxLen, TxLen;
    uint8_t *ReqBuf = NULL;
    uint8_t *RespBuf = NULL;
    uint32_t Status = 0xE00002C7u; /* kIOReturnUnsupported */
    uint8_t RespPay[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE];
    uint8_t RespFrame[DISPEXT_AFKV2_HDR_SIZE + sizeof(RespPay)];
    size_t FrameLen;

    Ctx->DptxOobCount++;
    if (Frame->PayloadSize != DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE ||
        Frame->Payload[0] != 1u) {
        Ctx->DptxOobFailCount++;
        Ctx->DptxRejectCount++;
        DispExtRecordDptxTrace(Ctx, 0u, 0x3u, 0xFFFFu, (uint32_t)Frame->PayloadSize, 0u, 0u, 0xE00002C7u);
        (VOID)DispExtAfkV2RejectCmd(&Ctx->AfkDptx, &Ctx->DptxSeq, Frame);
        return;
    }

    CmdId  = Frame->Payload[1];
    CmdCap = DispExtGet32(Frame->Payload + 4u);
    RxBuf  = DispExtGet64(Frame->Payload + 8u);
    TxBuf  = DispExtGet64(Frame->Payload + 16u);
    RxLen  = DispExtGet32(Frame->Payload + 24u);
    TxLen  = DispExtGet32(Frame->Payload + 28u);

    if (TxLen < DISPEXT_AFKV2_SVCCALL_SIZE ||
        RxLen < DISPEXT_AFKV2_SVCCALL_SIZE ||
        TxLen > DISPEXT_AFKV2_OOB_MAX ||
        RxLen > DISPEXT_AFKV2_OOB_MAX ||
        RxLen > CmdCap ||
        !DispExtDcpDartAccessRemote(Ctx, RxBuf, NULL, RxLen, TRUE)) {
        Ctx->DptxOobFailCount++;
        Ctx->DptxRejectCount++;
        DispExtRecordDptxTrace(Ctx, 0u, 0x7u, 0xFFFEu, TxLen, RxLen, CmdCap, 0xE00002C7u);
        (VOID)DispExtAfkV2RejectCmd(&Ctx->AfkDptx, &Ctx->DptxSeq, Frame);
        return;
    }

    ReqBuf  = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, TxLen, DISPEXT_TAG);
    RespBuf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, RxLen, DISPEXT_TAG);
    if (ReqBuf == NULL || RespBuf == NULL) {
        if (ReqBuf != NULL) ExFreePoolWithTag(ReqBuf, DISPEXT_TAG);
        if (RespBuf != NULL) ExFreePoolWithTag(RespBuf, DISPEXT_TAG);
        Ctx->DptxOobFailCount++;
        Ctx->DptxRejectCount++;
        (VOID)DispExtAfkV2RejectCmd(&Ctx->AfkDptx, &Ctx->DptxSeq, Frame);
        return;
    }
    RtlZeroMemory(RespBuf, RxLen);

    if (DispExtDcpDartAccessRemote(Ctx, TxBuf, ReqBuf, TxLen, FALSE)) {
        uint16_t Group     = DispExtGet16(ReqBuf + 2u);
        uint32_t CallType  = DispExtGet32(ReqBuf + 4u);
        uint32_t CallLen   = DispExtGet32(ReqBuf + 8u);
        uint32_t CallMagic = DispExtGet32(ReqBuf + 12u);

        if (CallMagic == ASI_DCPDPTX_SVC_CALL_MAGIC &&
            CallLen == TxLen - DISPEXT_AFKV2_SVCCALL_SIZE) {
            size_t OutBodyLen = RxLen - DISPEXT_AFKV2_SVCCALL_SIZE;
            RtlCopyMemory(RespBuf, ReqBuf, DISPEXT_AFKV2_SVCCALL_SIZE);
            DispExtPut32(RespBuf + 8u, (uint32_t)OutBodyLen);
            Status = DispExtDispatchDptxApCall(
                Ctx, TRUE, TRUE, Group, CallType,
                ReqBuf + DISPEXT_AFKV2_SVCCALL_SIZE, CallLen,
                RespBuf + DISPEXT_AFKV2_SVCCALL_SIZE, OutBodyLen, &OutBodyLen);
            if (Status == 0u &&
                !DispExtDcpDartAccessRemote(Ctx, RxBuf, RespBuf, RxLen, TRUE)) {
                Status = 0xE00002BCu; /* kIOReturnError */
            }
        } else {
            DispExtRecordDptxTrace(Ctx, Group, 0x3u, CallType, CallLen, RxLen, CallMagic, 0xE00002C7u);
        }
    } else {
        DispExtRecordDptxTrace(Ctx, 0u, 0x5u, 0xFFFDu, TxLen, RxLen, 0u, 0xE00002C7u);
    }

    if (Status == 0u) {
        Ctx->DptxOobOkCount++;
    } else {
        Ctx->DptxOobFailCount++;
    }

    RtlZeroMemory(RespPay, sizeof(RespPay));
    RespPay[0] = 1u;
    RespPay[1] = CmdId;
    DispExtPut32(RespPay + 4u, Status);
    DispExtPut64(RespPay + 8u, RxBuf);
    DispExtPut64(RespPay + 16u, TxBuf);
    DispExtPut32(RespPay + 24u, (Status == 0u) ? RxLen : 0u);
    DispExtPut32(RespPay + 28u, TxLen);

    FrameLen = DispExtAfkV2EncodeFrame(
        RespFrame, sizeof(RespFrame), (uint8_t)(Ctx->DptxSeq++), Frame->Iface,
        Frame->Token, Frame->Type, DISPEXT_AFKV2_CAT_RESPONSE, 0u,
        RespPay, sizeof(RespPay));
    if (FrameLen > 0u) {
        (void)asi_dcp_afk_transport_tx(&Ctx->AfkDptx, 0u, 0u, RespFrame, (uint32_t)FrameLen);
    }

    ExFreePoolWithTag(ReqBuf, DISPEXT_TAG);
    ExFreePoolWithTag(RespBuf, DISPEXT_TAG);
}

static VOID DispExtDrainSystemRx(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(&Ctx->AfkSystem, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        Ctx->SysRxCount++;
        if (Entry.channel == 0u && Entry.type == 0u &&
            DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                DispExtAfkV2SendOpen(&Ctx->AfkSystem, &Ctx->SysSeq, Frame.Iface);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                (VOID)DispExtAfkV2RejectCmd(&Ctx->AfkSystem, &Ctx->SysSeq, &Frame);
            }
        }
        (void)asi_dcp_afk_transport_rx_ack(&Ctx->AfkSystem);
    }
}

static VOID DispExtDrainDptxCtrlRx(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(&Ctx->AfkDptxCtrl, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        Ctx->CtrlRxCount++;
        if (DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Ctx->FirstCtrlHdr == 0u) {
                Ctx->FirstCtrlHdr =
                    ((uint64_t)Frame.Iface << 48) |
                    ((uint64_t)Frame.Type << 40) |
                    ((uint64_t)Frame.Category << 32) |
                    (uint32_t)Frame.PayloadSize;
            }
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                DispExtAfkV2SendOpen(&Ctx->AfkDptxCtrl, &Ctx->CtrlSeq, Frame.Iface);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                (VOID)DispExtAfkV2RejectCmd(&Ctx->AfkDptxCtrl, &Ctx->CtrlSeq, &Frame);
            }
        }
        (void)asi_dcp_afk_transport_rx_ack(&Ctx->AfkDptxCtrl);
    }
}

static VOID DispExtDrainAuxRx(_Inout_ PDISPEXT_CONTEXT Ctx, _In_ uint32_t Index)
{
    struct asi_dcp_afk_transport *Afk = &Ctx->AuxAfk[Index].Afk;
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(Afk, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        if (Entry.channel == 0u && Entry.type == 0u &&
            DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                DispExtAfkV2SendOpen(Afk, &Ctx->AuxAfk[Index].Seq, Frame.Iface);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                (VOID)DispExtAfkV2RejectCmd(Afk, &Ctx->AuxAfk[Index].Seq, &Frame);
            }
        }
        (void)asi_dcp_afk_transport_rx_ack(Afk);
    }
}

static VOID DispExtDrainDptxRx(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(&Ctx->AfkDptx, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        Ctx->DptxRxCount++;
        if (Entry.channel == 0u && Entry.type == 0u &&
            DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Ctx->FirstDptxHdr == 0u) {
                Ctx->FirstDptxHdr =
                    ((uint64_t)Frame.Iface << 48) |
                    ((uint64_t)Frame.Type << 40) |
                    ((uint64_t)Frame.Category << 32) |
                    (uint32_t)Frame.PayloadSize;
            }
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                /* Open every announced DPTX port interface on firmware 27.x */
                DispExtAfkV2SendOpen(&Ctx->AfkDptx, &Ctx->DptxSeq, Frame.Iface);
                if (!Ctx->DptxAnnounced) {
                    Ctx->DptxAnnounced = TRUE;
                    Ctx->DptxWireV2 = TRUE;
                    Ctx->DptxChannel = Frame.Iface;
                    if (Frame.PayloadSize >= 8u) {
                        uint64_t Tag = 0;
                        RtlCopyMemory(&Tag, Frame.Payload, sizeof(Tag));
                        Ctx->Status.FbIova[1] = Tag;
                    }
                }
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND &&
                       Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC &&
                       Frame.PayloadSize > DISPEXT_AFKV2_CMD_SIZE &&
                       Frame.Payload[0] == 0u) {
                uint8_t CmdId = Frame.Payload[1];
                DispExtHandleDptxApCall(
                    Ctx, Frame.Iface, Frame.Seq, TRUE, Frame.Token, CmdId,
                    Frame.Payload + DISPEXT_AFKV2_CMD_SIZE,
                    Frame.PayloadSize - DISPEXT_AFKV2_CMD_SIZE);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND &&
                       Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC &&
                       Frame.PayloadSize >= DISPEXT_AFKV2_CMD_SIZE &&
                       Frame.Payload[0] == 1u) {
                DispExtHandleDptxOobCall(Ctx, &Frame);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                Ctx->DptxRejectCount++;
                (VOID)DispExtAfkV2RejectCmd(&Ctx->AfkDptx, &Ctx->DptxSeq, &Frame);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_RESPONSE &&
                       Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC &&
                       Frame.PayloadSize >= DISPEXT_AFKV2_CMD_SIZE) {
                uint8_t Oob = Frame.Payload[0] & 1u;
                uint32_t Ret = DispExtGet32(Frame.Payload + 4u);
                uint32_t RxSz = 0;
                if (Oob && Frame.PayloadSize >= DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE) {
                    RxSz = DispExtGet32(Frame.Payload + 24u);
                }
                Ctx->DptxReplyRetcode = Ret;
                Ctx->DptxReplyLen = (RxSz < sizeof(Ctx->DptxReplyData)) ? RxSz : (uint32_t)sizeof(Ctx->DptxReplyData);
                KeMemoryBarrier();
                if (Ctx->DptxReplyLen > 0 && Ctx->DptxRxBuf.CpuVa != NULL) {
                    RtlCopyMemory(Ctx->DptxReplyData, Ctx->DptxRxBuf.CpuVa, Ctx->DptxReplyLen);
                }
                Ctx->DptxReplyReceived = TRUE;
            }
        } else if (Entry.size >= NTASI_EPIC_HDR_SIZE + NTASI_EPIC_SUB_HDR_SIZE) {
            const struct ntasi_epic_sub_hdr *Sub =
                (const struct ntasi_epic_sub_hdr *)(Entry.payload + NTASI_EPIC_HDR_SIZE);
            const uint8_t *Body = Entry.payload + NTASI_EPIC_HDR_SIZE + NTASI_EPIC_SUB_HDR_SIZE;
            size_t BodyLen = Entry.size - (NTASI_EPIC_HDR_SIZE + NTASI_EPIC_SUB_HDR_SIZE);

            if (Entry.type == NTASI_EPIC_TYPE_NOTIFY &&
                Sub->category == NTASI_EPIC_CAT_REPORT &&
                Sub->type == ASI_DCP_EPIC_SUBTYPE_ANNOUNCE) {
                struct asi_dcp_service_announcement Ann;
                if (asi_dcp_service_announcement_parse(Entry.payload, Entry.size, &Ann) == ASI_DCP_SERVICE_OK) {
                    uint64_t Tag = 0;
                    RtlCopyMemory(&Tag, Ann.name, sizeof(Tag));
                    Ctx->Status.FbIova[1] = Tag;
                    if (!Ctx->DptxAnnounced && Ann.unit == 0) {
                        Ctx->DptxAnnounced = TRUE;
                        Ctx->DptxWireV2 = FALSE;
                        Ctx->DptxChannel = Entry.channel;
                    }
                }
            } else if (Entry.type == NTASI_EPIC_TYPE_NOTIFY &&
                       Sub->category == NTASI_EPIC_CAT_NOTIFY &&
                       Sub->type == ASI_DCPDPTX_EPIC_SUBTYPE_STD_SERVICE) {
                DispExtHandleDptxApCall(Ctx, Entry.channel, Sub->seq, FALSE, 0ULL, 0u, Body, BodyLen);
            } else if (Entry.type == NTASI_EPIC_TYPE_REPLY &&
                       Sub->category == NTASI_EPIC_CAT_REPLY &&
                       BodyLen >= NTASI_EPIC_CMD_SIZE) {
                struct ntasi_epic_cmd Cmd;
                RtlCopyMemory(&Cmd, Body, sizeof(Cmd));
                Ctx->DptxReplyRetcode = Cmd.retcode;
                Ctx->DptxReplyLen = (Cmd.rxlen < sizeof(Ctx->DptxReplyData)) ? Cmd.rxlen : (uint32_t)sizeof(Ctx->DptxReplyData);
                KeMemoryBarrier();
                if (Ctx->DptxReplyLen > 0 && Ctx->DptxRxBuf.CpuVa != NULL) {
                    RtlCopyMemory(Ctx->DptxReplyData, Ctx->DptxRxBuf.CpuVa, Ctx->DptxReplyLen);
                }
                Ctx->DptxReplyReceived = TRUE;
            }
        }
        (void)asi_dcp_afk_transport_rx_ack(&Ctx->AfkDptx);
    }
}

static VOID DispExtDrainIbootRx(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    struct ntasi_afk_runtime_entry Entry;

    while (asi_dcp_afk_transport_rx_peek(&Ctx->AfkIboot, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        DISPEXT_AFKV2_FRAME Frame;
        if (Entry.channel == 0u && Entry.type == 0u &&
            DispExtAfkV2DecodeFrame(Entry.payload, Entry.size, &Frame)) {
            if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
                Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE &&
                Frame.Iface != 0u) {
                DispExtAfkV2SendOpen(&Ctx->AfkIboot, &Ctx->IbootSeq, Frame.Iface);
                if (!Ctx->IbootAnnounced) {
                    Ctx->IbootAnnounced = TRUE;
                    Ctx->IbootWireV2 = TRUE;
                    Ctx->IbootChannel = Frame.Iface;
                }
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND) {
                (VOID)DispExtAfkV2RejectCmd(&Ctx->AfkIboot, &Ctx->IbootSeq, &Frame);
            } else if (Frame.Category == DISPEXT_AFKV2_CAT_RESPONSE &&
                       Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC &&
                       Frame.PayloadSize >= DISPEXT_AFKV2_CMD_SIZE) {
                uint8_t Oob = Frame.Payload[0] & 1u;
                uint32_t Ret = DispExtGet32(Frame.Payload + 4u);
                uint32_t RxSz = 0;
                if (Oob && Frame.PayloadSize >= DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE) {
                    RxSz = DispExtGet32(Frame.Payload + 24u);
                }
                Ctx->IbootReplyRetcode = Ret;
                Ctx->IbootReplyLen = RxSz;
                Ctx->IbootReplyReceived = TRUE;
            }
            (void)asi_dcp_afk_transport_rx_ack(&Ctx->AfkIboot);
        } else {
            /* Legacy AFKv1 EPIC frame: leave queued for asi_dcp_iboot_runtime */
            break;
        }
    }
}

/* The AV audio endpoint has its own drain: its messages span several entries. */
static VOID DispExtDrainAllRx(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    uint32_t i;

    DispExtDrainSystemRx(Ctx);
    DispExtDrainIbootRx(Ctx);
    DispExtDrainDptxCtrlRx(Ctx);
    DispExtDrainDptxRx(Ctx);
    for (i = 0u; i < Ctx->AuxAfkCount; i++) {
        DispExtDrainAuxRx(Ctx, i);
    }
}

/* Send one ring entry of a message: its 8-byte header and the next of its bytes. */
static int DispExtAvTxEntry(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_reads_bytes_(ASI_DCP_AV_FRAG_HDR_SIZE) const uint8_t *Hdr,
    _In_reads_bytes_(Len) const uint8_t *Body,
    _In_ size_t Len)
{
    uint8_t Entry[ASI_DCP_AV_FRAG_HDR_SIZE + ASI_DCP_AV_FRAG_BODY_MAX];
    int rc;

    RtlCopyMemory(Entry, Hdr, ASI_DCP_AV_FRAG_HDR_SIZE);
    Entry[0] = (uint8_t)Ctx->AvAudioSeq;
    RtlCopyMemory(Entry + ASI_DCP_AV_FRAG_HDR_SIZE, Body, Len);
    rc = asi_dcp_afk_transport_tx(&Ctx->AfkAvAudio, 0u, 0u, Entry,
                                  (uint32_t)(ASI_DCP_AV_FRAG_HDR_SIZE + Len));
    if (rc == NTASI_AFK_RUNTIME_OK) {
        Ctx->AvAudioSeq++;
    }
    return rc;
}

/* Opens and answers that came up while receiving: sent between messages only. */
static VOID DispExtAvFlushQueued(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    uint8_t Msg[DISPEXT_AFKV2_HDR_SIZE + DISPEXT_AV_REPLY_MAX];
    size_t Len;

    if (Ctx->AvAudioTxBusy || Ctx->AvAudioTxBroken) {
        return;
    }
    while (Ctx->AvOpenQueued != 0u) {
        Len = DispExtAfkV2EncodeFrame(
            Msg, sizeof(Msg), 0u, Ctx->AvOpenQueue[0], 0ULL,
            DISPEXT_AFKV2_TYPE_OPEN, DISPEXT_AFKV2_CAT_REPORT, 1u, NULL, 0u);
        if (DispExtAvTxEntry(Ctx, Msg, Msg + ASI_DCP_AV_FRAG_HDR_SIZE,
                             Len - ASI_DCP_AV_FRAG_HDR_SIZE) == NTASI_AFK_RUNTIME_ERR_FULL) {
            return; /* the worker comes back */
        }
        Ctx->AvOpenQueued--;
        RtlMoveMemory(Ctx->AvOpenQueue, Ctx->AvOpenQueue + 1,
                      Ctx->AvOpenQueued * sizeof(Ctx->AvOpenQueue[0]));
    }
    if (Ctx->AvReplyLen != 0u) {
        Len = DispExtAfkV2EncodeFrame(
            Msg, sizeof(Msg), 0u, Ctx->AvReplyIface, 0ULL,
            DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_RESPONSE, 0u,
            Ctx->AvReply, Ctx->AvReplyLen);
        if (DispExtAvTxEntry(Ctx, Msg, Msg + ASI_DCP_AV_FRAG_HDR_SIZE,
                             Len - ASI_DCP_AV_FRAG_HDR_SIZE) == NTASI_AFK_RUNTIME_ERR_FULL) {
            return;
        }
        Ctx->AvReplyLen = 0u;
    }
}

static VOID DispExtAvQueueOpen(_Inout_ PDISPEXT_CONTEXT Ctx, _In_ uint16_t Iface)
{
    if (Ctx->AvOpenQueued < ARRAYSIZE(Ctx->AvOpenQueue)) {
        Ctx->AvOpenQueue[Ctx->AvOpenQueued++] = Iface;
    } else {
        Ctx->AvAudioBadFrames++;
    }
}

static VOID DispExtAvHandleAnnounce(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ const DISPEXT_AFKV2_FRAME *Frame)
{
    char WireName[ASI_DCP_AV_WIRE_NAME_LEN + 1u];

    RtlZeroMemory(WireName, sizeof(WireName));
    RtlCopyMemory(WireName, Frame->Payload,
                  (Frame->PayloadSize < ASI_DCP_AV_WIRE_NAME_LEN) ? Frame->PayloadSize
                                                                  : ASI_DCP_AV_WIRE_NAME_LEN);
    if (asi_dcp_av_name_is_audio(WireName)) {
        DispExtAvQueueOpen(Ctx, Frame->Iface);
        RtlCopyMemory(Ctx->AvAudioWireName, WireName, sizeof(WireName));
        Ctx->AvAudioAnnounceCount++;
        Ctx->AvAudioAnnounced = TRUE;
        Ctx->AvAudioWireV2 = TRUE;
        Ctx->AvAudioChannel = Frame->Iface;
        Ctx->AvAudioTagCounter = 0u;
        Ctx->AvAudioOpen = FALSE;
        Ctx->AvAudioPrepared = FALSE;
        Ctx->AvAudioLinkRunning = FALSE;
        Ctx->AvAudioTerminating = FALSE;
        Ctx->AvAudioNeedsProbe = TRUE;
        Ctx->AvAudioProbeTries = 0u;
        Ctx->AvAudioNextProbeMs = 0ULL;
        Ctx->AvAudioTelemetryDirty = TRUE;
        KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplayExt: EP 0x%02x audio announced iface=%u name='%s'\n",
                   Ctx->AvAudioEp, Frame->Iface, WireName));
    } else if (asi_dcp_av_name_is_cec(WireName) || asi_dcp_av_name_is_video(WireName)) {
        /* The firmware expects these to be opened too. */
        DispExtAvQueueOpen(Ctx, Frame->Iface);
    } else if (!Ctx->AvAudioAnnounced) {
        RtlCopyMemory(Ctx->AvAudioWireName, WireName, sizeof(WireName));
        Ctx->AvAudioTelemetryDirty = TRUE;
    }
}

static VOID DispExtAvHandleReply(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ const DISPEXT_AFKV2_FRAME *Frame)
{
    if (!Ctx->AvAudioCallPending || Ctx->AvAudioReplyReceived ||
        Frame->Iface != Ctx->AvAudioCallIface) {
        return; /* the late answer to a call that was given up */
    }

    if (Ctx->AvAudioInline) {
        const uint8_t *Data = NULL;
        size_t Len = 0;
        uint32_t IoReturn = 0;
        int rc = asi_dcp_av_parse_inline_reply(
            Frame->Payload, Frame->PayloadSize, Ctx->AvAudioCallTag,
            Ctx->AvAudioCallGroup, Ctx->AvAudioCallCommand, &Data, &Len, &IoReturn);

        if (rc == ASI_DCP_AV_ERR_NOT_FOUND) {
            return;
        }
        if (rc == ASI_DCP_AV_OK) {
            if (Len > DISPEXT_AV_BUF_SIZE - ASI_DCPDPTX_SVC_CALL_HDR_SIZE) {
                Len = DISPEXT_AV_BUF_SIZE - ASI_DCPDPTX_SVC_CALL_HDR_SIZE;
            }
            RtlCopyMemory(Ctx->AvAudioRxBuf.CpuVa + ASI_DCPDPTX_SVC_CALL_HDR_SIZE, Data, Len);
            Ctx->AvAudioReplyRetcode = 0u;
            Ctx->AvAudioReplyLen = (uint32_t)(ASI_DCPDPTX_SVC_CALL_HDR_SIZE + Len);
        } else {
            Ctx->AvAudioReplyRetcode = (rc == ASI_DCP_AV_ERR_FIRMWARE && IoReturn != 0u)
                                           ? IoReturn : 0xFFFFFFFFu;
            Ctx->AvAudioReplyLen = 0u;
        }
        Ctx->AvAudioReplyReceived = TRUE;
        return;
    }

    if (Frame->PayloadSize >= DISPEXT_AFKV2_CMD_SIZE) {
        uint32_t RxSz = 0;
        if ((Frame->Payload[0] & 1u) != 0u &&
            Frame->PayloadSize >= DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE) {
            RxSz = DispExtGet32(Frame->Payload + 24u);
        }
        Ctx->AvAudioReplyRetcode = DispExtGet32(Frame->Payload + 4u);
        Ctx->AvAudioReplyLen = RxSz;
        Ctx->AvAudioReplyReceived = TRUE;
    }
}

/* The firmware waits for an answer to its own calls; there is nothing here to serve them. */
static VOID DispExtAvHandleFirmwareCall(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ const DISPEXT_AFKV2_FRAME *Frame)
{
    const size_t HdrLen = ASI_DCP_AV_INLINE_DESC_SIZE + ASI_DCP_AV_CALL_HDR_SIZE;

    Ctx->AvAudioFwCalls++;
    Ctx->AvAudioTelemetryDirty = TRUE;
    if (Frame->PayloadSize < HdrLen) {
        Ctx->AvAudioBadFrames++;
        return;
    }
    Ctx->AvAudioLastFwCall =
        ((uint32_t)DispExtGet16(Frame->Payload + ASI_DCP_AV_INLINE_DESC_SIZE + 2u) << 16) |
        (DispExtGet32(Frame->Payload + ASI_DCP_AV_INLINE_DESC_SIZE + 4u) & 0xFFFFu);
    if (Frame->PayloadSize > sizeof(Ctx->AvReply) || Ctx->AvReplyLen != 0u) {
        Ctx->AvAudioBadFrames++;
        return;
    }
    RtlZeroMemory(Ctx->AvReply, sizeof(Ctx->AvReply));
    RtlCopyMemory(Ctx->AvReply, Frame->Payload, HdrLen);
    DispExtPut32(Ctx->AvReply, 0xe00002c7u); /* kIOReturnUnsupported */
    DispExtPut32(Ctx->AvReply + 4u, 0u);
    Ctx->AvReplyIface = Frame->Iface;
    Ctx->AvReplyLen = (uint32_t)Frame->PayloadSize;
}

static VOID DispExtAvHandleMessage(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_reads_bytes_(Size) const uint8_t *Buf,
    _In_ size_t Size)
{
    DISPEXT_AFKV2_FRAME Frame;

    if (!DispExtAfkV2DecodeFrame(Buf, Size, &Frame)) {
        Ctx->AvAudioBadFrames++;
        Ctx->AvAudioTelemetryDirty = TRUE;
        return;
    }
    if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
        Frame.Type == DISPEXT_AFKV2_TYPE_ANNOUNCE && Frame.Iface != 0u) {
        DispExtAvHandleAnnounce(Ctx, &Frame);
    } else if (Frame.Category == DISPEXT_AFKV2_CAT_RESPONSE &&
               Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC) {
        DispExtAvHandleReply(Ctx, &Frame);
    } else if (Frame.Category == DISPEXT_AFKV2_CAT_COMMAND &&
               Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC) {
        DispExtAvHandleFirmwareCall(Ctx, &Frame);
    } else if (Frame.Category == DISPEXT_AFKV2_CAT_REPORT &&
               Frame.Type == DISPEXT_AFKV2_TYPE_STD_SVC &&
               Ctx->AvAudioAnnounced &&
               Frame.Iface == (uint16_t)Ctx->AvAudioChannel) {
        /* Group 2 cmd 1 Terminate report: either bare or after 8-byte compact desc. */
        BOOLEAN IsTerm = asi_dcp_av_is_terminate_report(Frame.Payload, Frame.PayloadSize);
        if (!IsTerm && Frame.PayloadSize > 8u) {
            IsTerm = asi_dcp_av_is_terminate_report(Frame.Payload + 8u, Frame.PayloadSize - 8u);
        }
        if (IsTerm) {
            KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                       "AppleDisplayExt: EP 0x%02x audio Terminate report on iface=%u\n",
                       Ctx->AvAudioEp, Frame.Iface));
            /* The worker closes it; the firmware waits up to 10 s for that. */
            Ctx->AvAudioTerminating = TRUE;
        }
    }
}

static VOID DispExtDrainAvAudioRx(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    struct ntasi_afk_runtime_entry Entry;

    if (!Ctx->AvAudioEpStarted) {
        return;
    }

    while (asi_dcp_afk_transport_rx_peek(&Ctx->AfkAvAudio, &Entry) == NTASI_AFK_RUNTIME_DATA_READY) {
        int rc = ASI_DCP_AV_RX_EMPTY;

        Ctx->AvAudioRxCount++;
        if (Entry.channel == 0u && Entry.type == 0u) {
            rc = asi_dcp_av_rx_fragment(&Ctx->AvRxMsg, Entry.payload, Entry.size);
        } else if (Entry.type == NTASI_EPIC_TYPE_REPLY && Entry.size >= 4u) {
            /* Legacy AFKv1 reply fallback */
            Ctx->AvAudioReplyRetcode = 0u;
            Ctx->AvAudioReplyLen = (uint32_t)Entry.size;
            Ctx->AvAudioReplyReceived = TRUE;
        }
        (void)asi_dcp_afk_transport_rx_ack(&Ctx->AfkAvAudio);

        if (rc == ASI_DCP_AV_RX_COMPLETE) {
            DispExtAvHandleMessage(
                Ctx, Ctx->AvMsgRx,
                ASI_DCP_AV_FRAG_HDR_SIZE + (size_t)DispExtGet32(Ctx->AvMsgRx + 4u));
        } else if (rc < 0) {
            Ctx->AvAudioBadFrames++;
            Ctx->AvAudioTelemetryDirty = TRUE;
        }
    }
    DispExtAvFlushQueued(Ctx);
}

/*
 * Send the message built in AvMsgTx. The firmware assembles one message at a
 * time, so once its first part is out nothing else may be sent until its last.
 */
static NTSTATUS DispExtAvSendMessage(_Inout_ PDISPEXT_CONTEXT Ctx, _In_ size_t Size)
{
    size_t Total = Size - ASI_DCP_AV_FRAG_HDR_SIZE;
    size_t Offset = 0;
    ULONGLONG DeadlineMs = DispExtNowMs() + DISPEXT_AV_SPACE_TIMEOUT_MS;
    BOOLEAN Asked = FALSE;
    NTSTATUS St = STATUS_SUCCESS;

    if (Ctx->AvAudioTxBusy || Ctx->AvAudioTxBroken) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    Ctx->AvAudioTxBusy = TRUE;
    while (Offset < Total) {
        size_t Chunk = Total - Offset;
        int rc;

        if (Chunk > ASI_DCP_AV_FRAG_BODY_MAX) {
            Chunk = ASI_DCP_AV_FRAG_BODY_MAX;
        }
        rc = DispExtAvTxEntry(Ctx, Ctx->AvMsgTx,
                              Ctx->AvMsgTx + ASI_DCP_AV_FRAG_HDR_SIZE + Offset, Chunk);
        if (rc == NTASI_AFK_RUNTIME_OK) {
            Offset += Chunk;
            Asked = FALSE;
            continue;
        }
        if (rc != NTASI_AFK_RUNTIME_ERR_FULL) {
            St = STATUS_IO_DEVICE_ERROR;
            break;
        }
        if (!Asked) {
            (void)DispExtAfkSend(Ctx, Ctx->AvAudioEp,
                                 ((uint64_t)DISPEXT_RBEP_WAIT_FOR_SPACE << 48) |
                                     (ASI_DCP_AV_FRAG_HDR_SIZE + Chunk));
            Asked = TRUE;
        }
        if (DispExtNowMs() >= DeadlineMs || Ctx->Status.State == APPLE_DISPEXT_STATE_ERROR ||
            InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
            St = STATUS_IO_TIMEOUT;
            break;
        }
        /* The firmware may first need its own messages read. */
        DispExtPumpOnce(Ctx);
        DispExtDrainAvAudioRx(Ctx);
        DispExtSleepMs(1u);
    }
    Ctx->AvAudioTxBusy = FALSE;
    if (!NT_SUCCESS(St) && Offset != 0u) {
        Ctx->AvAudioTxBroken = TRUE;
    }
    DispExtAvFlushQueued(Ctx);
    return St;
}

static int DispExtPumpOnceEx(_Inout_ PDISPEXT_CONTEXT Ctx, _Out_opt_ BOOLEAN *OutGotMsg)
{
    struct ntasi_asc_message Msg;
    int rc;

    if (OutGotMsg != NULL) {
        *OutGotMsg = FALSE;
    }
    RtlZeroMemory(&Msg, sizeof(Msg));
    rc = asi_dcp_rtkit_transport_service(&Ctx->Rtkit, &Msg);
    if (rc == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
        if (OutGotMsg != NULL) {
            *OutGotMsg = TRUE;
        }
        if (Msg.endpoint == DISPEXT_EP_SYSTEM) {
            (void)asi_dcp_afk_transport_handle(&Ctx->AfkSystem, Msg.payload);
            DispExtDrainSystemRx(Ctx);
        } else if (Msg.endpoint == DISPEXT_EP_IBOOT) {
            (void)asi_dcp_afk_transport_handle(&Ctx->AfkIboot, Msg.payload);
            DispExtDrainIbootRx(Ctx);
        } else if (Msg.endpoint == DISPEXT_EP_DPTX_CTRL) {
            (void)asi_dcp_afk_transport_handle(&Ctx->AfkDptxCtrl, Msg.payload);
            DispExtDrainDptxCtrlRx(Ctx);
        } else if (Ctx->AvAudioEpStarted && Msg.endpoint == Ctx->AvAudioEp) {
            uint8_t RbType = ntasi_afk_rbep_type(Msg.payload);

            if (RbType == DISPEXT_RBEP_WAIT_FOR_SPACE) {
                /* The firmware's ring is full and it sleeps until told of the space. */
                DispExtDrainAvAudioRx(Ctx);
                (void)DispExtAfkSend(Ctx, Ctx->AvAudioEp,
                                     (uint64_t)DISPEXT_RBEP_SPACE_AVAILABLE << 48);
            } else if (RbType != DISPEXT_RBEP_SPACE_AVAILABLE) {
                (void)asi_dcp_afk_transport_handle(&Ctx->AfkAvAudio, Msg.payload);
                DispExtDrainAvAudioRx(Ctx);
            }
        } else if (Msg.endpoint == (Ctx->DptxEp ? Ctx->DptxEp : DISPEXT_EP_DPTX)) {
            (void)asi_dcp_afk_transport_handle(&Ctx->AfkDptx, Msg.payload);
            DispExtDrainDptxRx(Ctx);
        } else {
            uint32_t i;

            for (i = 0u; i < Ctx->AuxAfkCount; i++) {
                if (Ctx->AuxAfk[i].Endpoint == Msg.endpoint) {
                    (void)asi_dcp_afk_transport_handle(&Ctx->AuxAfk[i].Afk, Msg.payload);
                    DispExtDrainAuxRx(Ctx, i);
                    break;
                }
            }
        }
        /* Silently drop 0x2d / other app messages */
        return 0;
    }
    if (rc == NTASI_RTKIT_RUNTIME_OK && OutGotMsg != NULL) {
        *OutGotMsg = TRUE;
    }
    return (rc >= 0) ? 0 : rc;
}

static int DispExtPumpOnce(void *Opaque)
{
    return DispExtPumpOnceEx((PDISPEXT_CONTEXT)Opaque, NULL);
}

static BOOLEAN DispExtPumpDrainAll(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    BOOLEAN Any = FALSE;
    ULONG Iter;

    for (Iter = 0u; Iter < 64u; Iter++) {
        BOOLEAN Got = FALSE;
        (VOID)DispExtPumpOnceEx(Ctx, &Got);
        if (!Got) {
            break;
        }
        Any = TRUE;
    }
    DispExtDrainAllRx(Ctx);
    return Any;
}

/*
 * Drain mailbox bursts immediately and wait until either QuietMs elapses with
 * no further firmware traffic or MaxMs wall-clock time elapses. Bounding by
 * wall-clock time prevents 15.625 ms idle tick inflation while letting active
 * message bursts complete at full bus speed.
 */
static VOID DispExtPumpWaitQuiet(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ ULONGLONG MaxMs,
    _In_ ULONGLONG QuietMs)
{
    ULONGLONG StartMs = DispExtNowMs();
    ULONGLONG LastActivityMs = StartMs;

    for (;;) {
        ULONGLONG NowMs;
        if (InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
            break;
        }
        if (DispExtPumpDrainAll(Ctx)) {
            LastActivityMs = DispExtNowMs();
            if (LastActivityMs - StartMs >= MaxMs) {
                break;
            }
            continue;
        }
        NowMs = DispExtNowMs();
        if (NowMs - StartMs >= MaxMs || NowMs - LastActivityMs >= QuietMs) {
            break;
        }
        DispExtSleepMs(1u);
    }
}

static int DispExtIbootCmd(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ uint32_t ExpectedOp,
    _In_reads_bytes_(ReqLen) const uint8_t *Req,
    _In_ size_t ReqLen,
    _Out_writes_bytes_opt_(RespCap) uint8_t *Resp,
    _In_ size_t RespCap,
    _Out_opt_ size_t *OutRespLen,
    _In_ BOOLEAN NoResponse)
{
    uint8_t Oob[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE];
    uint8_t FrameBuf[DISPEXT_AFKV2_HDR_SIZE + sizeof(Oob)];
    size_t FrameLen;
    uint8_t CmdId;
    ULONG Polls;

    if (!Ctx->IbootWireV2) {
        if (NoResponse) {
            return asi_dcp_iboot_runtime_command_no_response(&Ctx->Iboot, ExpectedOp, Req, ReqLen);
        }
        return asi_dcp_iboot_runtime_command(&Ctx->Iboot, ExpectedOp, Req, ReqLen, Resp, RespCap, OutRespLen);
    }

    if (!Ctx->IbootAnnounced || Ctx->IbootTxBuf.CpuVa == NULL || Ctx->IbootRxBuf.CpuVa == NULL ||
        Req == NULL || ReqLen == 0 || ReqLen > DISPEXT_OOL_BUF_SIZE) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_STATE;
    }
    if (!NoResponse && (Resp == NULL || OutRespLen == NULL)) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_ARGUMENT;
    }
    if (OutRespLen != NULL) {
        *OutRespLen = 0;
    }

    RtlCopyMemory(Ctx->IbootTxBuf.CpuVa, Req, ReqLen);
    RtlZeroMemory(Ctx->IbootRxBuf.CpuVa, DISPEXT_OOL_BUF_SIZE);
    KeMemoryBarrier();

    Ctx->IbootReplyReceived = FALSE;
    Ctx->IbootReplyRetcode = 0xFFFFFFFFu;
    Ctx->IbootReplyLen = 0;

    CmdId = (uint8_t)((++Ctx->IbootCmdId) & 0xFFu);
    RtlZeroMemory(Oob, sizeof(Oob));
    {
        uint64_t RxIova = NoResponse ? 0ULL : Ctx->IbootRxBuf.Iova;
        uint32_t RxCap  = NoResponse ? 0u   : DISPEXT_OOL_BUF_SIZE;
        Oob[0] = 1u;
        Oob[1] = CmdId;
        DispExtPut32(Oob + 4u, RxCap);
        DispExtPut64(Oob + 8u, RxIova);
        DispExtPut64(Oob + 16u, Ctx->IbootTxBuf.Iova);
        DispExtPut32(Oob + 24u, RxCap);
        DispExtPut32(Oob + 28u, (uint32_t)ReqLen);
    }

    FrameLen = DispExtAfkV2EncodeFrame(
        FrameBuf, sizeof(FrameBuf), (uint8_t)(Ctx->IbootSeq++), (uint16_t)Ctx->IbootChannel,
        0ULL, DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_COMMAND, 0u,
        Oob, sizeof(Oob));
    if (FrameLen == 0 ||
        asi_dcp_afk_transport_tx(&Ctx->AfkIboot, 0u, 0u, FrameBuf, (uint32_t)FrameLen) != NTASI_AFK_OK) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_TRANSPORT;
    }

    {
        ULONGLONG DeadlineMs = DispExtNowMs() + ((ExpectedOp == ASI_DCP_IB_OP_SET_MODE) ? 5000ULL : 2500ULL);
        for (Polls = 0; !Ctx->IbootReplyReceived; Polls++) {
            DispExtPumpOnce(Ctx);
            DispExtDrainAllRx(Ctx);
            if (Ctx->IbootReplyReceived || InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
                break;
            }
            if (Polls < 200u) {
                KeStallExecutionProcessor(10u);
            } else if (DispExtNowMs() >= DeadlineMs) {
                break;
            } else {
                DispExtSleepMs(1u);
            }
        }
    }

    if (!Ctx->IbootReplyReceived) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT;
    }
    if (Ctx->IbootReplyRetcode != 0u) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_FIRMWARE;
    }
    if (NoResponse) {
        return ASI_DCP_IBOOT_RUNTIME_OK;
    }
    if (Ctx->IbootReplyLen < ASI_DCP_IB_RXHDR_SIZE ||
        Ctx->IbootReplyLen > DISPEXT_OOL_BUF_SIZE ||
        Ctx->IbootReplyLen > RespCap) {
        return ASI_DCP_IBOOT_RUNTIME_ERR_RANGE;
    }
    KeMemoryBarrier();
    RtlCopyMemory(Resp, Ctx->IbootRxBuf.CpuVa, Ctx->IbootReplyLen);
    *OutRespLen = Ctx->IbootReplyLen;
    return ASI_DCP_IBOOT_RUNTIME_OK;
}

static NTSTATUS DispExtDptxSvcCall(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ uint16_t Group,
    _In_ uint32_t Command,
    _In_reads_bytes_opt_(DataLen) const void *Data,
    _In_ size_t DataLen,
    _In_ size_t DataPad,
    _In_ size_t OutLen,
    _In_ size_t OutPad)
{
    size_t TotalTx = 0;
    size_t BufLen;
    struct ntasi_epic_cmd_msg CmdMsg;
    ULONG Polls;

    if (!Ctx->DptxAnnounced || Ctx->DptxTxBuf.CpuVa == NULL || Ctx->DptxRxBuf.CpuVa == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    BufLen = asi_dcpdptx_svc_call_buf_len(DataLen, DataPad, OutLen, OutPad);
    if (BufLen > DISPEXT_OOL_BUF_SIZE) {
        return STATUS_BUFFER_OVERFLOW;
    }

    RtlZeroMemory(Ctx->DptxTxBuf.CpuVa, BufLen);
    RtlZeroMemory(Ctx->DptxRxBuf.CpuVa, BufLen);

    if (asi_dcpdptx_svc_call_pack(Group, Command, Data, DataLen, DataPad,
                                  Ctx->DptxTxBuf.CpuVa, DISPEXT_OOL_BUF_SIZE, &TotalTx) != ASI_DCPDPTX_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    KeMemoryBarrier();

    Ctx->DptxReplyReceived = FALSE;
    Ctx->DptxReplyRetcode = 0xFFFFFFFFu;
    Ctx->DptxReplyLen = 0;

    if (Ctx->DptxWireV2) {
        uint8_t Oob[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE];
        uint8_t FrameBuf[DISPEXT_AFKV2_HDR_SIZE + sizeof(Oob)];
        size_t FrameLen;
        uint8_t CmdId = (uint8_t)((++Ctx->DptxCmdId) & 0xFFu);

        RtlZeroMemory(Oob, sizeof(Oob));
        Oob[0] = 1u;
        Oob[1] = CmdId;
        DispExtPut32(Oob + 4u, (uint32_t)BufLen);
        DispExtPut64(Oob + 8u, Ctx->DptxRxBuf.Iova);
        DispExtPut64(Oob + 16u, Ctx->DptxTxBuf.Iova);
        DispExtPut32(Oob + 24u, (uint32_t)BufLen);
        DispExtPut32(Oob + 28u, (uint32_t)BufLen);

        FrameLen = DispExtAfkV2EncodeFrame(
            FrameBuf, sizeof(FrameBuf), (uint8_t)(Ctx->DptxSeq++), (uint16_t)Ctx->DptxChannel,
            0ULL, DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_COMMAND, 0u,
            Oob, sizeof(Oob));
        if (FrameLen == 0 ||
            asi_dcp_afk_transport_tx(&Ctx->AfkDptx, 0u, 0u, FrameBuf, (uint32_t)FrameLen) != NTASI_AFK_OK) {
            return STATUS_IO_DEVICE_ERROR;
        }
    } else {
        RtlZeroMemory(&CmdMsg, sizeof(CmdMsg));
        CmdMsg.hdr.version = 2u;
        CmdMsg.hdr.seq = Ctx->DptxSeq++;
        CmdMsg.sub.length = NTASI_EPIC_CMD_SIZE;
        CmdMsg.sub.version = 4u;
        CmdMsg.sub.category = NTASI_EPIC_CAT_COMMAND;
        CmdMsg.sub.type = ASI_DCPDPTX_EPIC_SUBTYPE_STD_SERVICE;
        CmdMsg.cmd.rxbuf = Ctx->DptxRxBuf.Iova;
        CmdMsg.cmd.txbuf = Ctx->DptxTxBuf.Iova;
        CmdMsg.cmd.rxlen = (uint32_t)BufLen;
        CmdMsg.cmd.txlen = (uint32_t)BufLen;

        if (asi_dcp_afk_transport_tx(
                &Ctx->AfkDptx, Ctx->DptxChannel, NTASI_EPIC_TYPE_COMMAND,
                &CmdMsg, sizeof(CmdMsg)) != NTASI_AFK_OK) {
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    {
        ULONGLONG DeadlineMs = DispExtNowMs() + 2500ULL;
        for (Polls = 0; !Ctx->DptxReplyReceived; Polls++) {
            DispExtPumpOnce(Ctx);
            DispExtDrainAllRx(Ctx);
            if (Ctx->DptxReplyReceived || InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
                break;
            }
            if (Polls < 200u) {
                KeStallExecutionProcessor(10u);
            } else if (DispExtNowMs() >= DeadlineMs) {
                break;
            } else {
                DispExtSleepMs(1u);
            }
        }
    }

    if (!Ctx->DptxReplyReceived) {
        return STATUS_IO_TIMEOUT;
    }
    return (Ctx->DptxReplyRetcode == 0u) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

/* -------------------------------------------------------------------------
 * EP 0x29 AV Audio (dcpav-audio-interface-epic) service calls + bridge
 * ------------------------------------------------------------------------- */

static NTSTATUS DispExtAvAudioSvcCallOnce(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ uint16_t Group,
    _In_ uint32_t Command,
    _In_reads_bytes_opt_(DataLen) const void *Data,
    _In_ size_t DataLen,
    _In_ size_t DataPad,
    _Out_writes_bytes_opt_(OutCap) void *OutBuf,
    _In_ size_t OutCap,
    _Out_opt_ size_t *OutLen)
{
    size_t TotalTx = 0;
    size_t BufLen;
    ULONGLONG DeadlineMs;

    if (OutLen != NULL) {
        *OutLen = 0;
    }
    if (!Ctx->AvAudioEpStarted || !Ctx->AvAudioAnnounced ||
        Ctx->AvAudioTxBuf.CpuVa == NULL || Ctx->AvAudioRxBuf.CpuVa == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    BufLen = asi_dcpdptx_svc_call_buf_len(DataLen, DataPad, OutCap, 0u);
    if (BufLen > DISPEXT_AV_BUF_SIZE) {
        return STATUS_BUFFER_OVERFLOW;
    }

    RtlZeroMemory(Ctx->AvAudioTxBuf.CpuVa, BufLen);
    RtlZeroMemory(Ctx->AvAudioRxBuf.CpuVa, BufLen);

    if (asi_dcpdptx_svc_call_pack(Group, Command, Data, DataLen, DataPad,
                                  Ctx->AvAudioTxBuf.CpuVa, DISPEXT_AV_BUF_SIZE, &TotalTx) != ASI_DCPDPTX_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    KeMemoryBarrier();

    Ctx->AvAudioReplyReceived = FALSE;
    Ctx->AvAudioReplyRetcode = 0xFFFFFFFFu;
    Ctx->AvAudioReplyLen = 0;
    Ctx->AvAudioCallIface = (uint16_t)Ctx->AvAudioChannel;
    Ctx->AvAudioCallGroup = Group;
    Ctx->AvAudioCallCommand = Command;
    Ctx->AvAudioCallPending = TRUE;

    if (Ctx->AvAudioWireV2 && Ctx->AvAudioInline) {
        size_t PayloadLen = 0;
        NTSTATUS St;

        Ctx->AvAudioCallTag = (Ctx->AvAudioTagCounter++) << 8;
        if (asi_dcp_av_pack_inline_call(
                Ctx->AvAudioCallTag, Group, Command, Data, DataLen, DataLen + DataPad,
                BufLen - ASI_DCPDPTX_SVC_CALL_HDR_SIZE, Ctx->AvMsgTx + DISPEXT_AFKV2_HDR_SIZE,
                DISPEXT_AV_MSG_SIZE - DISPEXT_AFKV2_HDR_SIZE, &PayloadLen) != ASI_DCP_AV_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        St = DispExtAvSendMessage(Ctx, DispExtAfkV2EncodeFrame(
            Ctx->AvMsgTx, DISPEXT_AV_MSG_SIZE, 0u, Ctx->AvAudioCallIface, 0ULL,
            DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_COMMAND, 0u, NULL, PayloadLen));
        if (!NT_SUCCESS(St)) {
            return St;
        }
    } else if (Ctx->AvAudioWireV2) {
        uint8_t Oob[DISPEXT_AFKV2_CMD_SIZE + DISPEXT_AFKV2_OOB_SIZE];
        uint8_t FrameBuf[DISPEXT_AFKV2_HDR_SIZE + sizeof(Oob)];
        size_t FrameLen;
        uint8_t CmdId = (uint8_t)((++Ctx->AvAudioCmdId) & 0xFFu);

        RtlZeroMemory(Oob, sizeof(Oob));
        Oob[0] = 1u;
        Oob[1] = CmdId;
        DispExtPut32(Oob + 4u, (uint32_t)BufLen);
        DispExtPut64(Oob + 8u, Ctx->AvAudioRxBuf.Iova);
        DispExtPut64(Oob + 16u, Ctx->AvAudioTxBuf.Iova);
        DispExtPut32(Oob + 24u, (uint32_t)BufLen);
        DispExtPut32(Oob + 28u, (uint32_t)BufLen);

        FrameLen = DispExtAfkV2EncodeFrame(
            FrameBuf, sizeof(FrameBuf), (uint8_t)(Ctx->AvAudioSeq++), (uint16_t)Ctx->AvAudioChannel,
            0ULL, DISPEXT_AFKV2_TYPE_STD_SVC, DISPEXT_AFKV2_CAT_COMMAND, 0u,
            Oob, sizeof(Oob));
        if (FrameLen == 0 ||
            asi_dcp_afk_transport_tx(&Ctx->AfkAvAudio, 0u, 0u, FrameBuf, (uint32_t)FrameLen) != NTASI_AFK_OK) {
            return STATUS_IO_DEVICE_ERROR;
        }
    } else {
        struct ntasi_epic_cmd_msg CmdMsg;
        RtlZeroMemory(&CmdMsg, sizeof(CmdMsg));
        CmdMsg.hdr.version = 2u;
        CmdMsg.hdr.seq = Ctx->AvAudioSeq++;
        CmdMsg.sub.length = NTASI_EPIC_CMD_SIZE;
        CmdMsg.sub.version = 4u;
        CmdMsg.sub.category = NTASI_EPIC_CAT_COMMAND;
        CmdMsg.sub.type = ASI_DCPDPTX_EPIC_SUBTYPE_STD_SERVICE;
        CmdMsg.cmd.rxbuf = Ctx->AvAudioRxBuf.Iova;
        CmdMsg.cmd.txbuf = Ctx->AvAudioTxBuf.Iova;
        CmdMsg.cmd.rxlen = (uint32_t)BufLen;
        CmdMsg.cmd.txlen = (uint32_t)BufLen;

        if (asi_dcp_afk_transport_tx(
                &Ctx->AfkAvAudio, Ctx->AvAudioChannel, NTASI_EPIC_TYPE_COMMAND,
                &CmdMsg, sizeof(CmdMsg)) != NTASI_AFK_OK) {
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    DeadlineMs = DispExtNowMs() + DISPEXT_AV_CALL_TIMEOUT_MS;
    while (!Ctx->AvAudioReplyReceived && DispExtNowMs() < DeadlineMs &&
           Ctx->Status.State != APPLE_DISPEXT_STATE_ERROR) {
        DispExtPumpOnce(Ctx);
        DispExtDrainAvAudioRx(Ctx);
        if (!Ctx->AvAudioReplyReceived) {
            DispExtSleepMs(1u);
        }
    }

    if (!Ctx->AvAudioReplyReceived) {
        return STATUS_IO_TIMEOUT;
    }
    if (Ctx->AvAudioReplyRetcode != 0u) {
        Ctx->AvAudioLastIoReturn = Ctx->AvAudioReplyRetcode;
        return STATUS_UNSUCCESSFUL;
    }

    KeMemoryBarrier();
    if (OutBuf != NULL && OutCap > 0u) {
        size_t CopyLen = OutCap;
        if (Ctx->AvAudioReplyLen > ASI_DCPDPTX_SVC_CALL_HDR_SIZE &&
            (size_t)(Ctx->AvAudioReplyLen - ASI_DCPDPTX_SVC_CALL_HDR_SIZE) < CopyLen) {
            CopyLen = (size_t)(Ctx->AvAudioReplyLen - ASI_DCPDPTX_SVC_CALL_HDR_SIZE);
        }
        RtlCopyMemory(OutBuf, Ctx->AvAudioRxBuf.CpuVa + ASI_DCPDPTX_SVC_CALL_HDR_SIZE, CopyLen);
        if (OutLen != NULL) {
            *OutLen = CopyLen;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DispExtAvAudioSvcCall(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ uint16_t Group,
    _In_ uint32_t Command,
    _In_reads_bytes_opt_(DataLen) const void *Data,
    _In_ size_t DataLen,
    _In_ size_t DataPad,
    _Out_writes_bytes_opt_(OutCap) void *OutBuf,
    _In_ size_t OutCap,
    _Out_opt_ size_t *OutLen)
{
    NTSTATUS St = DispExtAvAudioSvcCallOnce(Ctx, Group, Command, Data, DataLen, DataPad,
                                            OutBuf, OutCap, OutLen);

    Ctx->AvAudioCallPending = FALSE;
    Ctx->AvAudioLastCall = ((uint32_t)Group << 16) | (Command & 0xFFFFu);
    Ctx->AvAudioLastStatus = (uint32_t)St;
    Ctx->AvAudioTelemetryDirty = TRUE;
    return St;
}

/* A format list that could not be read is kept for a look at it. */
static VOID DispExtPublishAvBlob(
    _In_ PDISPEXT_CONTEXT Ctx,
    _In_reads_bytes_(Len) const uint8_t *Blob,
    _In_ size_t Len)
{
    DECLARE_UNICODE_STRING_SIZE(Name, 48);
    WDFKEY Key = NULL;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key)) ||
        Key == NULL) {
        return;
    }
    if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%uAvAudioUnreadElements", Ctx->PortIndex))) {
        (VOID)WdfRegistryAssignValue(Key, &Name, REG_BINARY, (ULONG)Len, (PVOID)Blob);
    }
    WdfRegistryClose(Key);
}

static VOID DispExtAvAudioProbeElementsLocked(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    static const size_t ProbeSizes[] = {
        DISPEXT_AV_ELEMENTS_INIT,
        DISPEXT_AV_ELEMENTS_MED,
        DISPEXT_AV_ELEMENTS_MAX,
    };
    uint8_t ReqHdr[ASI_DCP_AV_OSOBJ_HDR_SIZE];
    uint32_t s;

    Ctx->AvAudioNeedsProbe = FALSE;
    RtlZeroMemory(&Ctx->AvElements, sizeof(Ctx->AvElements));
    asi_dcp_av_default_sink_caps(&Ctx->AvCaps);

    if (!Ctx->AvAudioAnnounced) {
        return;
    }

    for (s = 0u; s < ARRAYSIZE(ProbeSizes); s++) {
        const size_t MaxOut = ProbeSizes[s];
        const size_t ReplyCap = ASI_DCP_AV_OSOBJ_HDR_SIZE + MaxOut;
        uint8_t *ReplyBuf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, ReplyCap, DISPEXT_TAG);
        size_t GotLen = 0;
        int rc = ASI_DCP_AV_ERR_FIRMWARE;
        NTSTATUS St;

        if (ReplyBuf == NULL) {
            break;
        }
        if (asi_dcp_av_pack_osobj_req((uint64_t)MaxOut, ReqHdr) == ASI_DCP_AV_OK) {
            St = DispExtAvAudioSvcCall(Ctx, ASI_DCP_AV_GROUP_INFO, ASI_DCP_AV_V27_CMD_GET_ELEMENTS,
                                       ReqHdr, sizeof(ReqHdr), MaxOut, ReplyBuf, ReplyCap, &GotLen);
            if (NT_SUCCESS(St) && GotLen >= ASI_DCP_AV_OSOBJ_HDR_SIZE) {
                const uint8_t *Blob = NULL;
                size_t BlobLen = 0;
                rc = asi_dcp_av_parse_osobj_reply(ReplyBuf, GotLen, &Blob, &BlobLen);

                if (rc == ASI_DCP_AV_OK) {
                    struct asi_dcp_av_sink_caps ParsedCaps;

                    Ctx->AvAudioElementsLen = (uint32_t)BlobLen;
                    rc = asi_dcp_av_parse_elements_blob(Blob, BlobLen, &Ctx->AvElements, &ParsedCaps);
                    if (rc == ASI_DCP_AV_OK) {
                        Ctx->AvCaps = ParsedCaps;
                        KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                                   "AppleDisplayExt: slot %u port %u: %u audio elements (%u B, maxCh=%u rates=0x%x bits=0x%x)\n",
                                   Ctx->SlotIndex, Ctx->PortIndex, Ctx->AvElements.count,
                                   Ctx->AvAudioElementsLen, Ctx->AvCaps.max_channels,
                                   Ctx->AvCaps.rate_mask, Ctx->AvCaps.bitdepth_mask));
                    } else {
                        DispExtPublishAvBlob(Ctx, Blob, (BlobLen > 4096u) ? 4096u : BlobLen);
                    }
                }
                Ctx->AvAudioElementsResult = (uint32_t)rc;
            }
        }
        ExFreePoolWithTag(ReplyBuf, DISPEXT_TAG);

        /* Step up the GET_ELEMENTS reply buffer only when firmware reports kIOReturnNoSpace. */
        if (rc != ASI_DCP_AV_ERR_NOSPACE) {
            break;
        }
    }

    if (Ctx->AvElements.count != 0u) {
        Ctx->AvAudioNeedsNotifyPlug = TRUE;
    } else if (++Ctx->AvAudioProbeTries < DISPEXT_AV_PROBE_TRIES) {
        /* A sink without speakers stays without elements, a slow one needs a moment. */
        Ctx->AvAudioNeedsProbe = TRUE;
        Ctx->AvAudioNextProbeMs = DispExtNowMs() + 500ULL;
    }
}

static VOID DispExtAvAudioSendNotification(
    _In_ PDISPEXT_CONTEXT Ctx,
    _In_ BOOLEAN Connected,
    _In_ const struct asi_dcp_av_sink_caps *Caps)
{
    AURORA_DCP_AV_AUDIO_CALLBACK_MSG Msg;

    if (Ctx->Parent->AvCallbackObj == NULL) {
        return;
    }

    RtlZeroMemory(&Msg, sizeof(Msg));
    Msg.Magic = AURORA_DCP_AV_AUDIO_MAGIC;
    Msg.Version = AURORA_DCP_EXT_VERSION;
    Msg.Kind = Connected ? AURORA_DCP_AV_MSG_SINK_PLUG : AURORA_DCP_AV_MSG_SINK_UNPLUG;
    /* AppleDpAudio knows the display engines, not the USB-C ports: each has its own SIO channel. */
    Msg.PortIndex = Ctx->SlotIndex;
    Msg.Connected = Connected ? 1u : 0u;
    if (Connected && Caps != NULL) {
        Msg.MaxChannels = Caps->max_channels;
        Msg.RateMask = Caps->rate_mask;
        Msg.BitDepthMask = Caps->bitdepth_mask;
    }
    ExNotifyCallback(Ctx->Parent->AvCallbackObj, &Msg, NULL);
    if (Connected) {
        Ctx->AvAudioPlugCount++;
    }
}

static int32_t DispExtAvAudioExecLinkOpLocked(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _Inout_ AURORA_DCP_AV_AUDIO_CALLBACK_MSG *Msg)
{
    uint32_t Cmd = asi_dcp_av_v27_command((enum asi_dcp_av_link_op)Msg->LinkOp);
    NTSTATUS St;

    if (InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0 ||
        !Ctx->AvAudioAnnounced || Msg->PortIndex != Ctx->SlotIndex ||
        Ctx->Status.State < APPLE_DISPEXT_STATE_DPTX_READY ||
        Ctx->Status.State == APPLE_DISPEXT_STATE_ERROR) {
        return ASI_DCP_AV_ERR_NOT_FOUND;
    }

    if (Msg->LinkOp == ASI_DCP_AV_OP_QUERY) {
        uint8_t Body[ASI_DCP_AV_LINK_BODY_SIZE];
        uint8_t Rep[ASI_DCP_AV_LINK_BODY_SIZE];
        size_t Got = 0;
        uint32_t FwSt = 0;

        Msg->LinkRunning = Ctx->AvAudioLinkRunning ? 1u : 0u;
        if (!Ctx->AvAudioOpen || !Ctx->AvAudioPrepared || Ctx->AvAudioUseCookie) {
            return ASI_DCP_AV_OK;
        }
        /* Asked as the stream starts and before it stops; its answer decides nothing. */
        RtlZeroMemory(Rep, sizeof(Rep));
        if (asi_dcp_av_v27_pack_link_query(Body) == ASI_DCP_AV_OK &&
            NT_SUCCESS(DispExtAvAudioSvcCall(Ctx, ASI_DCP_AV_GROUP_LINK, Cmd, Body, sizeof(Body),
                                             0u, Rep, sizeof(Rep), &Got))) {
            (VOID)asi_dcp_av_v27_check_link_reply(Rep, Got, &FwSt);
            Ctx->AvAudioQueryState = FwSt;
        }
        return ASI_DCP_AV_OK;
    }
    if (Cmd == 0u) {
        return ASI_DCP_AV_ERR_ARGUMENT;
    }

    if (Msg->LinkOp == ASI_DCP_AV_OP_OPEN) {
        uint8_t OpenRep[ASI_DCP_AV_OPEN_SIZE];
        size_t Got = 0;
        BOOLEAN Retried = FALSE;
        if (Ctx->AvAudioOpen) {
            return ASI_DCP_AV_OK;
        }
        for (;;) {
            uint32_t Announced = Ctx->AvAudioAnnounceCount;
            ULONGLONG DeadlineMs = DispExtNowMs() + DISPEXT_AV_REPLACE_MS;

            RtlZeroMemory(OpenRep, sizeof(OpenRep));
            St = DispExtAvAudioSvcCall(Ctx, ASI_DCP_AV_GROUP_LINK, Cmd,
                                       NULL, 0u, ASI_DCP_AV_OPEN_SIZE,
                                       OpenRep, sizeof(OpenRep), &Got);
            if (St != STATUS_UNSUCCESSFUL || Retried ||
                !asi_dcp_av_ioreturn_is_replacing(Ctx->AvAudioReplyRetcode)) {
                break;
            }
            /* The firmware is replacing the interface: use the new one. */
            while (Ctx->AvAudioAnnounceCount == Announced && DispExtNowMs() < DeadlineMs) {
                DispExtPumpOnce(Ctx);
                DispExtDrainAvAudioRx(Ctx);
                DispExtSleepMs(1u);
            }
            if (Ctx->AvAudioAnnounceCount == Announced) {
                break;
            }
            Retried = TRUE;
        }
        if (!NT_SUCCESS(St)) {
            return ASI_DCP_AV_ERR_FIRMWARE;
        }
        if (asi_dcp_av_check_open_reply(OpenRep, Got) != ASI_DCP_AV_OK) {
            return ASI_DCP_AV_ERR_FIRMWARE;
        }
        Ctx->AvAudioOpen = TRUE;
        return ASI_DCP_AV_OK;
    }

    if (Msg->LinkOp == ASI_DCP_AV_OP_CLOSE) {
        uint8_t CloseRep[ASI_DCP_AV_CLOSE_SIZE];
        size_t Got = 0;
        if (!Ctx->AvAudioOpen) {
            return ASI_DCP_AV_OK;
        }
        RtlZeroMemory(CloseRep, sizeof(CloseRep));
        St = DispExtAvAudioSvcCall(Ctx, ASI_DCP_AV_GROUP_LINK, Cmd,
                                   NULL, 0u, ASI_DCP_AV_CLOSE_SIZE,
                                   CloseRep, sizeof(CloseRep), &Got);
        Ctx->AvAudioOpen = FALSE;
        Ctx->AvAudioPrepared = FALSE;
        Ctx->AvAudioLinkRunning = FALSE;
        if (!NT_SUCCESS(St)) {
            return ASI_DCP_AV_ERR_FIRMWARE;
        }
        return asi_dcp_av_check_close_reply(CloseRep, Got);
    }

    /* A sink that went away already took the link down: nothing to undo. */
    if ((Msg->LinkOp == ASI_DCP_AV_OP_STOP && !Ctx->AvAudioLinkRunning) ||
        (Msg->LinkOp == ASI_DCP_AV_OP_UNPREPARE && !Ctx->AvAudioPrepared)) {
        return ASI_DCP_AV_OK;
    }
    if (!Ctx->AvAudioOpen ||
        (Msg->LinkOp == ASI_DCP_AV_OP_START && !Ctx->AvAudioPrepared)) {
        return ASI_DCP_AV_ERR_NOT_FOUND;
    }

    /* PREPARE / START / STOP / UNPREPARE: firmware 27 takes the stream's format at +0,
     * firmware 14.7 the cookie of the sink's element. */
    {
        uint8_t Body[ASI_DCP_AV_LINK_BODY_SIZE];
        uint8_t Rep[ASI_DCP_AV_LINK_BODY_SIZE];
        size_t Got = 0;
        int Rc;

        if (Msg->LinkOp == ASI_DCP_AV_OP_PREPARE) {
            if (Ctx->AvElements.count == 0u) {
                DispExtAvAudioProbeElementsLocked(Ctx);
                Ctx->AvAudioNeedsNotifyPlug = FALSE;
            }
            if (asi_dcp_av_select_cookie(&Ctx->AvElements,
                                         Msg->SampleRate ? Msg->SampleRate : 48000u,
                                         Msg->SampleBits ? Msg->SampleBits : 24u,
                                         Msg->Channels ? Msg->Channels : 2u,
                                         Ctx->AvLinkCookie, &Ctx->AvLinkCookieLen) != ASI_DCP_AV_OK) {
                return ASI_DCP_AV_ERR_NOT_FOUND;
            }
            Ctx->AvLinkChannels = Msg->Channels ? Msg->Channels : 2u;
            Ctx->AvLinkBits = Msg->SampleBits ? Msg->SampleBits : 24u;
            Ctx->AvLinkRate = Msg->SampleRate ? Msg->SampleRate : 48000u;
            Ctx->AvAudioUseCookie = !Ctx->AvAudioWireV2;
        }

        Rc = Ctx->AvAudioUseCookie
            ? asi_dcp_av_pack_link_body(Ctx->AvLinkCookie, Ctx->AvLinkCookieLen, Body)
            : asi_dcp_av_v27_pack_link_format(Ctx->AvLinkChannels, Ctx->AvLinkBits, Ctx->AvLinkRate, Body);
        if (Rc != ASI_DCP_AV_OK) {
            return ASI_DCP_AV_ERR_RANGE;
        }

        RtlZeroMemory(Rep, sizeof(Rep));
        St = DispExtAvAudioSvcCall(Ctx, ASI_DCP_AV_GROUP_LINK, Cmd,
                                   Body, sizeof(Body), 0u,
                                   Rep, sizeof(Rep), &Got);
        Ctx->AvAudioLastLinkOp = Msg->LinkOp;
        Ctx->AvAudioLastLinkReply = 0xFFFFFFFFu;
        if (!NT_SUCCESS(St)) {
            Rc = ASI_DCP_AV_ERR_FIRMWARE;
        } else if (Ctx->AvAudioUseCookie) {
            Rc = asi_dcp_av_check_link_reply(Rep, Got, &Ctx->AvAudioLastLinkReply);
        } else {
            Rc = asi_dcp_av_v27_check_link_reply(Rep, Got, &Ctx->AvAudioLastLinkReply);
        }

        /* A firmware that refuses the format may want the cookie: PREPARE asks once more. */
        if (Rc != ASI_DCP_AV_OK && Msg->LinkOp == ASI_DCP_AV_OP_PREPARE && !Ctx->AvAudioUseCookie &&
            asi_dcp_av_pack_link_body(Ctx->AvLinkCookie, Ctx->AvLinkCookieLen, Body) == ASI_DCP_AV_OK) {
            uint32_t CookieReply = 0xFFFFFFFFu;

            Got = 0;
            RtlZeroMemory(Rep, sizeof(Rep));
            St = DispExtAvAudioSvcCall(Ctx, ASI_DCP_AV_GROUP_LINK, Cmd,
                                       Body, sizeof(Body), 0u,
                                       Rep, sizeof(Rep), &Got);
            if (NT_SUCCESS(St) && asi_dcp_av_check_link_reply(Rep, Got, &CookieReply) == ASI_DCP_AV_OK) {
                Ctx->AvAudioUseCookie = TRUE;
                Ctx->AvAudioLastLinkReply = CookieReply;
                Rc = ASI_DCP_AV_OK;
            }
        }
        if (Rc != ASI_DCP_AV_OK) {
            KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplayExt: slot %u EP 0x%02x link cmd %u failed fw_status=0x%x\n",
                       Ctx->SlotIndex, Ctx->AvAudioEp, Cmd, Ctx->AvAudioLastLinkReply));
            return ASI_DCP_AV_ERR_FIRMWARE;
        }
        if (Msg->LinkOp == ASI_DCP_AV_OP_PREPARE) {
            Ctx->AvAudioPrepared = TRUE;
        } else if (Msg->LinkOp == ASI_DCP_AV_OP_START) {
            Ctx->AvAudioLinkRunning = TRUE;
        } else if (Msg->LinkOp == ASI_DCP_AV_OP_STOP) {
            Ctx->AvAudioLinkRunning = FALSE;
        } else if (Msg->LinkOp == ASI_DCP_AV_OP_UNPREPARE) {
            Ctx->AvAudioPrepared = FALSE;
            Ctx->AvAudioLinkRunning = FALSE;
        }
        return ASI_DCP_AV_OK;
    }
}

/* End the link and close the service, while the sink (or the firmware) goes away. */
static VOID DispExtAvAudioShutdownLocked(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    static const uint32_t Ops[] = {
        ASI_DCP_AV_OP_STOP, ASI_DCP_AV_OP_UNPREPARE, ASI_DCP_AV_OP_CLOSE
    };
    uint32_t i;

    if (Ctx->AvAudioAnnounced && Ctx->AvAudioOpen) {
        for (i = 0; i < ARRAYSIZE(Ops); i++) {
            AURORA_DCP_AV_AUDIO_CALLBACK_MSG Msg;
            RtlZeroMemory(&Msg, sizeof(Msg));
            Msg.PortIndex = Ctx->SlotIndex;
            Msg.LinkOp = Ops[i];
            (VOID)DispExtAvAudioExecLinkOpLocked(Ctx, &Msg);
        }
    }
    Ctx->AvAudioOpen = FALSE;
    Ctx->AvAudioPrepared = FALSE;
    Ctx->AvAudioLinkRunning = FALSE;
    Ctx->AvAudioNeedsNotifyPlug = FALSE;
    Ctx->AvAudioNeedsNotifyUnplug = TRUE;
}

static VOID DispExtAvAudioCallback(
    _In_opt_ PVOID CallbackContext,
    _In_opt_ PVOID Argument1,
    _In_opt_ PVOID Argument2)
{
    PDISPEXT_DEVICE Dev = (PDISPEXT_DEVICE)CallbackContext;
    AURORA_DCP_AV_AUDIO_CALLBACK_MSG *Msg = (AURORA_DCP_AV_AUDIO_CALLBACK_MSG *)Argument1;
    PDISPEXT_CONTEXT Ctx;
    uint32_t i;

    UNREFERENCED_PARAMETER(Argument2);

    if (Dev == NULL || Msg == NULL ||
        Msg->Magic != AURORA_DCP_AV_AUDIO_MAGIC ||
        Msg->Version != AURORA_DCP_EXT_VERSION) {
        return;
    }

    if (Msg->Kind == AURORA_DCP_AV_MSG_QUERY_SINKS) {
        if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
            return;
        }
        for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
            Ctx = &Dev->Engine[i];
            KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
            if (Ctx->AvAudioAnnounced && !Ctx->AvAudioTerminating &&
                Ctx->Status.State == APPLE_DISPEXT_STATE_STREAMING &&
                Ctx->AvElements.count != 0u) {
                Ctx->AvAudioNeedsNotifyPlug = TRUE;
                KeSetEvent(&Ctx->WakeEvent, IO_NO_INCREMENT, FALSE);
            }
            KeReleaseMutex(&Ctx->Lock, FALSE);
        }
        return;
    }

    if (Msg->Kind == AURORA_DCP_AV_MSG_POWER_HOLD) {
        Msg->Status = ASI_DCP_AV_OK;
        return;
    }

    if (Msg->Kind == AURORA_DCP_AV_MSG_LINK_OP) {
        if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
            Msg->Status = ASI_DCP_AV_ERR_RANGE;
            return;
        }
        if (Msg->PortIndex >= DISPEXT_ENGINE_COUNT) {
            Msg->Status = ASI_DCP_AV_ERR_NOT_FOUND;
            return;
        }
        Ctx = &Dev->Engine[Msg->PortIndex];
        KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
        Msg->Status = DispExtAvAudioExecLinkOpLocked(Ctx, Msg);
        /* The worker stays awake while sound plays, also with the display off. */
        KeSetEvent(&Ctx->WakeEvent, IO_NO_INCREMENT, FALSE);
        KeReleaseMutex(&Ctx->Lock, FALSE);
    }
}

/* -------------------------------------------------------------------------
 * Scanout drawing + iBoot swap helpers
 * ------------------------------------------------------------------------- */

static VOID DispExtDrawTestPattern(
    _Out_writes_bytes_(Stride * Height) uint8_t *Buf,
    _In_ uint32_t Width,
    _In_ uint32_t Height,
    _In_ uint32_t Stride,
    _In_ uint32_t Variant)
{
    /* Classic 8-bar SMPTE BGRA (0xAARRGGBB in LE memory: B, G, R, A) */
    static const uint32_t Bars[8] = {
        0xFFEBEBEBu, /* White   */
        0xFFEBEB10u, /* Yellow  */
        0xFF10EBEBu, /* Cyan    */
        0xFF10EB10u, /* Green   */
        0xFFEB10EBu, /* Magenta */
        0xFFEB1010u, /* Red     */
        0xFF1010EBu, /* Blue    */
        0xFF101010u, /* Black   */
    };
    uint32_t y, x;
    uint32_t BarHeight = (Height * 3u) / 4u;

    for (y = 0; y < Height; y++) {
        uint32_t *Row = (uint32_t *)(Buf + (size_t)y * Stride);
        for (x = 0; x < Width; x++) {
            uint32_t Px;
            if (y < BarHeight) {
                uint32_t idx = ((x * 8u) / Width + Variant) & 7u;
                Px = Bars[idx];
            } else {
                uint8_t r = (uint8_t)((x * 255u) / (Width ? Width : 1u));
                uint8_t g = (uint8_t)(((y - BarHeight) * 255u) / ((Height - BarHeight) ? (Height - BarHeight) : 1u));
                uint8_t b = (uint8_t)(255u - r);
                Px = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            }
            Row[x] = Px;
        }
    }
    DispExtDrainWriteCombine();
}

static NTSTATUS DispExtSwapBuffer(_Inout_ PDISPEXT_CONTEXT Ctx, _In_ uint32_t FbIndex)
{
    uint8_t Req[256];
    uint8_t Resp[128];
    size_t ReqLen = 0, RespLen = 0;
    uint8_t Layer[ASI_DCP_LAYER_SIZE];
    uint8_t Src[ASI_DCP_RECT_SIZE];
    uint8_t Dst[ASI_DCP_RECT_SIZE];
    uint32_t SwapId = 0;
    uint32_t PrevFront = Ctx->FrontFb;
    int rc;

    if (FbIndex >= DISPEXT_FB_COUNT || !Ctx->Fb[FbIndex].Mapped) {
        return STATUS_INVALID_PARAMETER;
    }

    uint32_t Fmt = Ctx->LayerFmt ? Ctx->LayerFmt : ASI_DCP_FMT_BGRA;
    uint32_t Cs  = Ctx->LayerFmt ? Ctx->LayerColorspace : 2u;
    uint32_t Eotf = Ctx->LayerEotf ? Ctx->LayerEotf : ASI_DCP_EOTF_GAMMA_SDR;

    if (Ctx->UseSetSurface || Ctx->IbootWireV2) {
        ReqLen = asi_dcp_ib_set_surface_pack(
            Ctx->Fb[FbIndex].Iova,
            Ctx->Status.ActiveStride,
            ASI_DCP_ADDR_PLANAR,
            Ctx->Status.ActiveWidth,
            Ctx->Status.ActiveHeight,
            Fmt,
            Cs,
            Eotf,
            ASI_DCP_XFRM_NONE,
            Req);
        rc = DispExtIbootCmd(
            Ctx, ASI_DCP_IB_OP_SET_SURFACE, Req, ReqLen, NULL, 0u, NULL, TRUE);
        if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
            Ctx->Status.LastError = rc;
            return STATUS_IO_DEVICE_ERROR;
        }
        if (PrevFront < DISPEXT_FB_COUNT && PrevFront != FbIndex) {
            Ctx->FbSupersededUs[PrevFront] = DispExtNowUs();
        }
        Ctx->FbSupersededUs[FbIndex] = 0ULL;
        Ctx->FrontFb = FbIndex;
        Ctx->Status.SwapCount++;
        return STATUS_SUCCESS;
    }

    /* 1. SWAP_BEGIN */
    ReqLen = asi_dcp_ib_swap_begin_pack(Req);
    rc = DispExtIbootCmd(
        Ctx, ASI_DCP_IB_OP_SWAP_BEGIN, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.LastError = rc;
        return STATUS_IO_DEVICE_ERROR;
    }
    if (RespLen >= ASI_DCP_IB_RXHDR_SIZE + ASI_DCP_SWAP_START_RESP_SIZE) {
        (void)asi_dcp_ib_swap_begin_parse(
            Resp + ASI_DCP_IB_RXHDR_SIZE, RespLen - ASI_DCP_IB_RXHDR_SIZE, &SwapId);
    }

    /* 2. SWAP_SET_LAYER (Firmware 27.2 uses v13.3+ 216-byte layout) */
    asi_dcp_layer_pack(
        Ctx->Fb[FbIndex].Iova,
        Ctx->Status.ActiveStride,
        ASI_DCP_ADDR_PLANAR,
        Ctx->Status.ActiveWidth,
        Ctx->Status.ActiveHeight,
        Fmt,
        Cs,
        Eotf,
        ASI_DCP_XFRM_NONE,
        Layer);
    asi_dcp_rect_pack(Ctx->Status.ActiveWidth, Ctx->Status.ActiveHeight, 0u, 0u, Src);
    asi_dcp_rect_pack(Ctx->Status.ActiveWidth, Ctx->Status.ActiveHeight, 0u, 0u, Dst);

    rc = asi_dcp_ib_swap_set_layer_pack(TRUE, 0u, Layer, Src, Dst, Req, sizeof(Req), &ReqLen);
    if (rc != ASI_DCP_OK) {
        Ctx->Status.LastError = rc;
        return STATUS_INVALID_PARAMETER;
    }
    RespLen = 0;
    rc = DispExtIbootCmd(
        Ctx, ASI_DCP_IB_OP_SWAP_SET_LAYER, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.LastError = rc;
        return STATUS_IO_DEVICE_ERROR;
    }

    /* 3. SWAP_END */
    ReqLen = asi_dcp_ib_swap_end_pack(Req);
    RespLen = 0;
    rc = DispExtIbootCmd(
        Ctx, ASI_DCP_IB_OP_SWAP_END, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.LastError = rc;
        return STATUS_IO_DEVICE_ERROR;
    }

    if (PrevFront < DISPEXT_FB_COUNT && PrevFront != FbIndex) {
        Ctx->FbSupersededUs[PrevFront] = DispExtNowUs();
    }
    Ctx->FbSupersededUs[FbIndex] = 0ULL;
    Ctx->FrontFb = FbIndex;
    Ctx->Status.SwapCount++;
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Full dcpext1 bringup pipeline (runs on worker thread)
 * ------------------------------------------------------------------------- */

/* -------------------------------------------------------------------------
 * Multi-SoC fail-closed hardware discovery (PnP _CRS + live Aura EL2 ADT)
 * ------------------------------------------------------------------------- */

static VOID DispExtPublishHwTelemetry(_In_ PDISPEXT_CONTEXT Ctx)
{
    const struct { PCWSTR Name; ULONG Value; } Values[] = {
        { L"HwSource",         Ctx->HwSource },
        { L"SlotIndex",        Ctx->SlotIndex },
        { L"ChipId",           Ctx->ChipId },
        { L"CoprocPaLo",       (ULONG)(Ctx->CoprocPa & 0xFFFFFFFFULL) },
        { L"CoprocPaHi",       (ULONG)(Ctx->CoprocPa >> 32) },
        { L"DcpDartSid",       Ctx->DcpDartSid },
        { L"DispDartSid",      Ctx->DispDartSid },
        { L"DptxOobCount",     Ctx->DptxOobCount },
        { L"DptxOobOkCount",   Ctx->DptxOobOkCount },
        { L"DptxOobFailCount", Ctx->DptxOobFailCount },
        { L"DptxRejectCount",  Ctx->DptxRejectCount },
        { L"DptxTraceCount",   Ctx->DptxTraceCount },
        { L"LastSetRateSt",    Ctx->LastSetRateSt },
        { L"LastXbarUpSt",     Ctx->LastXbarUpSt },
        { L"LastUsb4ActSt",    Ctx->LastUsb4ActSt },
        { L"LastSetRateMbps",  Ctx->LastSetRateMbps },
        { L"AvAudioEp",        (ULONG)Ctx->AvAudioEp },
        { L"AvAudioUseCookie", Ctx->AvAudioUseCookie ? 1u : 0u },
        { L"AvAudioRxCount",   Ctx->AvAudioRxCount },
        { L"AvAudioAnnounced", Ctx->AvAudioAnnounced ? 1u : 0u },
        { L"AvAudioPlugCount", Ctx->AvAudioPlugCount },
        { L"AvAudioElements",  Ctx->AvElements.count },
        { L"AvAudioLinkOp",    Ctx->AvAudioLastLinkOp },
        { L"AvAudioLinkReply", Ctx->AvAudioLastLinkReply },
        { L"AvAudioLinkQuery", Ctx->AvAudioQueryState },
        { L"AvAudioAnnounces", Ctx->AvAudioAnnounceCount },
        { L"AvAudioBadFrames", Ctx->AvAudioBadFrames },
        { L"AvAudioDropped",   Ctx->AvRxMsg.dropped },
        { L"AvAudioTxBroken",  Ctx->AvAudioTxBroken ? 1u : 0u },
        { L"AvAudioLastCall",  Ctx->AvAudioLastCall },
        { L"AvAudioLastStatus", Ctx->AvAudioLastStatus },
        { L"AvAudioLastIoReturn", Ctx->AvAudioLastIoReturn },
        { L"AvAudioFwCalls",   Ctx->AvAudioFwCalls },
        { L"AvAudioLastFwCall", Ctx->AvAudioLastFwCall },
        { L"AvAudioElementsLen", Ctx->AvAudioElementsLen },
        { L"AvAudioElementsResult", Ctx->AvAudioElementsResult },
        { L"AvAudioChannels",  Ctx->AvCaps.max_channels },
        { L"AvAudioRates",     Ctx->AvCaps.rate_mask },
        { L"AvAudioBits",      Ctx->AvCaps.bitdepth_mask },
    };
    WDFKEY Key = NULL;
    ULONG i;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key)) ||
        Key == NULL) {
        return;
    }
    for (i = 0; i < ARRAYSIZE(Values); i++) {
        DECLARE_UNICODE_STRING_SIZE(Name, 48);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%u%ws", Ctx->PortIndex, Values[i].Name))) {
            (VOID)WdfRegistryAssignULong(Key, &Name, Values[i].Value);
        }
    }
    if (Ctx->DptxTraceCount > 0u) {
        DECLARE_UNICODE_STRING_SIZE(Name, 48);
        ULONG Entries = min(Ctx->DptxTraceCount, DISPEXT_DPTX_TRACE_CAP);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%uDptxTrace", Ctx->PortIndex))) {
            (VOID)WdfRegistryAssignValue(
                Key, &Name, REG_BINARY,
                Entries * (ULONG)sizeof(Ctx->DptxTrace[0]),
                (PVOID)Ctx->DptxTrace);
        }
    }
    if (Ctx->AvAudioWireName[0] != '\0') {
        DECLARE_UNICODE_STRING_SIZE(Name, 48);
        DECLARE_UNICODE_STRING_SIZE(Service, 48);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%uAvAudioService", Ctx->PortIndex)) &&
            NT_SUCCESS(RtlUnicodeStringPrintf(&Service, L"%hs", Ctx->AvAudioWireName))) {
            (VOID)WdfRegistryAssignUnicodeString(Key, &Name, &Service);
        }
    }
    WdfRegistryClose(Key);
}

static VOID DispExtEnsureAdtScanned(_Inout_ PDISPEXT_DEVICE Dev)
{
    APPLE_ADT_WIN_MAP AdtFull;
    DISPEXT_ADT_SCAN *Scan;
    uint32_t ChipId;

    if (Dev->AdtScanned) {
        return;
    }
    Dev->AdtScanned = TRUE;
    RtlZeroMemory(&Dev->Adt, sizeof(Dev->Adt));

    ChipId = AppleAdtWinDetectChipId();
    Dev->Adt.ChipId = ChipId;
    if (ChipId == 0u) {
        return;
    }

    if (!AppleAdtWinMapForChip(ChipId, &AdtFull)) {
        return;
    }
    Scan = (DISPEXT_ADT_SCAN *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Scan), DISPEXT_TAG);
    if (Scan != NULL) {
        (VOID)DispExtAdtScanBuffer(AdtFull.Bytes, AdtFull.Size, ChipId, Scan, &Dev->Adt);
        ExFreePoolWithTag(Scan, DISPEXT_TAG);
    }
    AppleAdtWinUnmap(&AdtFull);
}

/* The dcpext slot a USB-C port is routed to, as AppleTypeC and Mu program the crossbar. */
static uint32_t DispExtSelectSlotForPort(_In_ const DISPEXT_DEVICE *Dev, _In_ uint32_t Port)
{
    return DispExtAdtSelectSlotForPort(&Dev->Adt, Port);
}

/* Cache only, no MMIO */
static NTSTATUS DispExtResolveHardware(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    PDISPEXT_DEVICE Dev = Ctx->Parent;
    uint32_t SlotIdx = Ctx->SlotIndex;
    DISPEXT_PNP_MEM PnpMem;
    DISPEXT_RESOLVED_HW Hw;
    DISPEXT_RESOLVE_STATUS Res;
    ULONG i;

    DispExtEnsureAdtScanned(Dev);
    RtlZeroMemory(&PnpMem, sizeof(PnpMem));
    PnpMem.Count = Dev->PnpMemCount;
    for (i = 0u; i < Dev->PnpMemCount && i < ARRAYSIZE(PnpMem.Pa); i++) {
        PnpMem.Pa[i]  = (uint64_t)Dev->PnpMemPa[i].QuadPart;
        PnpMem.Len[i] = (uint64_t)Dev->PnpMemLen[i];
    }

    Res = DispExtAdtResolveSlot(&Dev->Adt, SlotIdx, &PnpMem, &Hw);
    Ctx->ChipId       = Hw.ChipId;
    Ctx->MboxOffset   = Hw.MboxOffset;
    Ctx->DcpDartKind  = Hw.DcpDartKind;
    Ctx->DispDartKind = Hw.DispDartKind;

    if (Res == DispExtResolveErrUnsupported) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleDisplayExt: chip=0x%04x slot=%u uses unsupported/unknown DART kind "
                   "(dcp=%s disp=%s); failing closed\n",
                   Ctx->ChipId, SlotIdx,
                   DispExtDartKindName(Ctx->DcpDartKind),
                   DispExtDartKindName(Ctx->DispDartKind));
        return STATUS_NOT_SUPPORTED;
    }
    if (Res != DispExtResolveOk) {
        const DISPEXT_RESOLVED_SLOT *Adt =
            (SlotIdx < DISPEXT_ADT_MAX_SLOTS && Dev->Adt.Slots[SlotIdx].Valid)
                ? &Dev->Adt.Slots[SlotIdx]
                : NULL;
        if (Adt != NULL && (!Adt->HasDcpSid || !Adt->HasDispSid)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplayExt: chip=0x%04x slot=%u missing explicit ADT DART SID "
                       "(hasDcpSid=%u hasDispSid=%u); failing closed\n",
                       Ctx->ChipId, SlotIdx, Adt->HasDcpSid ? 1u : 0u, Adt->HasDispSid ? 1u : 0u);
        } else {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplayExt: chip=0x%04x slot=%u has no valid live ADT / PnP _CRS "
                       "hardware windows; failing closed\n",
                       Ctx->ChipId, SlotIdx);
        }
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Ctx->CoprocPa     = Hw.CoprocPa;
    Ctx->CoprocSize   = (SIZE_T)Hw.CoprocSize;
    Ctx->DcpDartPa    = Hw.DcpDartPa;
    Ctx->DcpDartSize  = (SIZE_T)Hw.DcpDartSize;
    Ctx->DispDartPa   = Hw.DispDartPa;
    Ctx->DispDartSize = (SIZE_T)Hw.DispDartSize;
    Ctx->DcpDartSid   = Hw.DcpDartSid;
    Ctx->DispDartSid  = Hw.DispDartSid;
    Ctx->PmgrPsCount  = Hw.PmgrPsCount;
    RtlCopyMemory(Ctx->PmgrPsPas, Hw.PmgrPsPas, sizeof(Ctx->PmgrPsPas));
    Ctx->HwSource     = Hw.HwSource;

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplayExt: hw src=%u chip=0x%04x slot=%u port=%u coproc=0x%llx+0x%Ix "
               "dcpDart=0x%llx(sid=%u,kind=%s) dispDart=0x%llx(sid=%u,kind=%s)\n",
               Ctx->HwSource, Ctx->ChipId, Ctx->SlotIndex, Ctx->PortIndex,
               (unsigned long long)Ctx->CoprocPa, Ctx->CoprocSize,
               (unsigned long long)Ctx->DcpDartPa, Ctx->DcpDartSid, DispExtDartKindName(Ctx->DcpDartKind),
               (unsigned long long)Ctx->DispDartPa, Ctx->DispDartSid, DispExtDartKindName(Ctx->DispDartKind));
    DispExtPublishHwTelemetry(Ctx);
    return STATUS_SUCCESS;
}

static BOOLEAN DispExtIsPortSinkConnected(
    _In_ uint32_t PortIndex,
    _Out_opt_ BOOLEAN *OutQueryOk)
{
    APPLE_TYPEC_STATUS_RESPONSE TcSt;
    APPLE_TYPEC_DP_STATE_REQUEST DpReq;
    APPLE_TYPEC_DP_STATE_RESPONSE DpSt;

    if (OutQueryOk != NULL) {
        *OutQueryOk = FALSE;
    }
    if (PortIndex >= APPLE_TYPEC_MAX_PORTS) {
        return FALSE;
    }
    RtlZeroMemory(&DpReq, sizeof(DpReq));
    RtlZeroMemory(&DpSt, sizeof(DpSt));
    DpReq.PortIndex = PortIndex;
    if (NT_SUCCESS(DispExtCallTypeCIoctl(
            IOCTL_APPLE_TYPEC_DP_GET_STATE, &DpReq, sizeof(DpReq), &DpSt, sizeof(DpSt))) &&
        DpSt.IsTunneled != 0u) {
        if (OutQueryOk != NULL) {
            *OutQueryOk = TRUE;
        }
        return (DpSt.DpConn != 0u && (DpSt.HpdValid == 0u || DpSt.HpdLevel != 0u)) ? TRUE : FALSE;
    }
    RtlZeroMemory(&TcSt, sizeof(TcSt));
    if (!NT_SUCCESS(DispExtCallTypeCIoctl(
            IOCTL_APPLE_TYPEC_GET_STATUS, NULL, 0, &TcSt, sizeof(TcSt)))) {
        return FALSE;
    }
    if (OutQueryOk != NULL) {
        *OutQueryOk = TRUE;
    }
    return ntasi_dext_port_has_dp_sink(
        TcSt.Ports[PortIndex].Present,
        TcSt.Ports[PortIndex].DpConn,
        TcSt.Ports[PortIndex].ModeFourCc,
        TcSt.Ports[PortIndex].AceDataStatus) ? TRUE : FALSE;
}

static VOID DispExtQueryEngineSink(
    _In_ const DISPEXT_CONTEXT *Ctx,
    _Out_ BOOLEAN *OutSinkKnown,
    _Out_ BOOLEAN *OutSinkPresent)
{
    APPLE_TYPEC_STATUS_RESPONSE TcSt;
    uint32_t i;

    *OutSinkKnown = FALSE;
    *OutSinkPresent = FALSE;
    RtlZeroMemory(&TcSt, sizeof(TcSt));
    if (!NT_SUCCESS(DispExtCallTypeCIoctl(
            IOCTL_APPLE_TYPEC_GET_STATUS, NULL, 0, &TcSt, sizeof(TcSt)))) {
        return;
    }
    *OutSinkKnown = TRUE;
    for (i = 0u; i < APPLE_TYPEC_MAX_PORTS && i < DISPEXT_PORT_COUNT; i++) {
        APPLE_TYPEC_DP_STATE_REQUEST DpReq;
        APPLE_TYPEC_DP_STATE_RESPONSE DpSt;

        if ((Ctx->PortMask & (1u << i)) == 0u) {
            continue;
        }
        RtlZeroMemory(&DpReq, sizeof(DpReq));
        RtlZeroMemory(&DpSt, sizeof(DpSt));
        DpReq.PortIndex = i;
        if (NT_SUCCESS(DispExtCallTypeCIoctl(
                IOCTL_APPLE_TYPEC_DP_GET_STATE, &DpReq, sizeof(DpReq), &DpSt, sizeof(DpSt))) &&
            DpSt.IsTunneled != 0u && DpSt.DpConn != 0u &&
            (DpSt.HpdValid == 0u || DpSt.HpdLevel != 0u)) {
            *OutSinkPresent = TRUE;
            return;
        }
        if (ntasi_dext_port_has_dp_sink(
                TcSt.Ports[i].Present,
                TcSt.Ports[i].DpConn,
                TcSt.Ports[i].ModeFourCc,
                TcSt.Ports[i].AceDataStatus)) {
            *OutSinkPresent = TRUE;
            return;
        }
    }
}
/* -------------------------------------------------------------------------
 * Bring-up diagnostics (read-only)
 * ------------------------------------------------------------------------- */

#define DISPEXT_T8110_PTE_PA_MASK   UINT64_C(0x3FFFFFFC00)  /* GENMASK(37, 10), PA >> 4 */
#define DISPEXT_DART_ENTRIES        2048u

static uint32_t DispExtDiagRead32(_In_opt_ PUCHAR Base, _In_ SIZE_T Size, _In_ uint32_t Offset)
{
    if (Base == NULL || (SIZE_T)Offset + sizeof(ULONG) > Size) {
        return 0xDEADBEEFu;
    }
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Offset));
}

static BOOLEAN DispExtPaIsOsOwned(_In_opt_ PPHYSICAL_MEMORY_RANGE Ranges, _In_ uint64_t Pa)
{
    if (Ranges == NULL) {
        return FALSE;
    }
    for (; Ranges->BaseAddress.QuadPart != 0 || Ranges->NumberOfBytes.QuadPart != 0; Ranges++) {
        uint64_t Base = (uint64_t)Ranges->BaseAddress.QuadPart;
        if (Pa >= Base && Pa - Base < (uint64_t)Ranges->NumberOfBytes.QuadPart) {
            return TRUE;
        }
    }
    return FALSE;
}

static VOID DispExtDiagDart(
    _In_ uint64_t DartPa, _In_ SIZE_T DartSize, _In_ uint32_t Sid,
    _In_opt_ PPHYSICAL_MEMORY_RANGE Ranges, _Out_ APPLE_DISPEXT_DART_DIAG *Out)
{
    PHYSICAL_ADDRESS Pa;
    PUCHAR Regs;
    const uint64_t *Root;
    APPLE_DISPEXT_DART_RUN Run;
    uint32_t i, j;

    RtlZeroMemory(Out, sizeof(*Out));
    RtlZeroMemory(&Run, sizeof(Run));
    Out->Pa = DartPa;
    Out->Sid = Sid;
    Pa.QuadPart = (LONGLONG)DartPa;
    Regs = (PUCHAR)MmMapIoSpaceEx(Pa, DartSize, PAGE_READWRITE | PAGE_NOCACHE);
    if (Regs == NULL) {
        return;
    }
    Out->Params1      = DispExtDiagRead32(Regs, DartSize, 0x0000u);
    Out->Params3      = DispExtDiagRead32(Regs, DartSize, 0x0008u);
    Out->Params4      = DispExtDiagRead32(Regs, DartSize, 0x000cu);
    Out->TlbCmd       = DispExtDiagRead32(Regs, DartSize, 0x0080u);
    Out->Error        = DispExtDiagRead32(Regs, DartSize, 0x0100u);
    Out->ErrorMask    = DispExtDiagRead32(Regs, DartSize, 0x0104u);
    Out->ErrorAddrLo  = DispExtDiagRead32(Regs, DartSize, 0x0170u);
    Out->ErrorAddrHi  = DispExtDiagRead32(Regs, DartSize, 0x0174u);
    Out->ErrorStreams = DispExtDiagRead32(Regs, DartSize, 0x01c0u);
    Out->Protect      = DispExtDiagRead32(Regs, DartSize, 0x0200u);
    Out->ProtectLock  = DispExtDiagRead32(Regs, DartSize, 0x0208u);
    Out->ErrIrqStatus = DispExtDiagRead32(Regs, DartSize, 0x0704u);
    Out->Tcr          = DispExtDiagRead32(Regs, DartSize, 0x1000u + 4u * Sid);
    Out->Ttbr         = DispExtDiagRead32(Regs, DartSize, 0x1400u + 4u * Sid);
    MmUnmapIoSpace(Regs, DartSize);

    if ((Out->Ttbr & 1u) == 0u || (Out->Tcr & 1u) == 0u) {
        return;
    }
    Out->RootPa = (uint64_t)((Out->Ttbr & 0x3ffffffcu) >> 2) << 14;
    Out->RootOsOwned = DispExtPaIsOsOwned(Ranges, Out->RootPa) ? 1u : 0u;
    Pa.QuadPart = (LONGLONG)Out->RootPa;
    Root = (const uint64_t *)MmMapIoSpaceEx(Pa, NTASI_DART_PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);
    if (Root == NULL) {
        return;
    }
    for (i = 0; i < DISPEXT_DART_ENTRIES; i++) {
        uint64_t L1 = READ_REGISTER_ULONG64((volatile ULONG64 *)&Root[i]);
        uint64_t L2Pa;
        const uint64_t *L2;

        if ((L1 & NTASI_DART_PTE_VALID) == 0u) {
            continue;
        }
        Out->L1Valid++;
        L2Pa = (L1 & DISPEXT_T8110_PTE_PA_MASK) << 4;
        if (DispExtPaIsOsOwned(Ranges, L2Pa)) {
            Out->L2OsOwned++;
        }
        Pa.QuadPart = (LONGLONG)L2Pa;
        L2 = (const uint64_t *)MmMapIoSpaceEx(Pa, NTASI_DART_PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);
        if (L2 == NULL) {
            continue;
        }
        for (j = 0; j < DISPEXT_DART_ENTRIES; j++) {
            uint64_t Pte = READ_REGISTER_ULONG64((volatile ULONG64 *)&L2[j]);
            uint64_t Iova = ((uint64_t)i << 25) | ((uint64_t)j << 14);
            uint64_t PagePa = (Pte & DISPEXT_T8110_PTE_PA_MASK) << 4;
            uint64_t Flags = Pte & ~DISPEXT_T8110_PTE_PA_MASK;
            uint32_t Owned;

            if ((Pte & NTASI_DART_PTE_VALID) == 0u) {
                continue;
            }
            Owned = DispExtPaIsOsOwned(Ranges, PagePa) ? 1u : 0u;
            Out->TotalPages++;
            Out->TotalOsOwnedPages += Owned;
            if (Run.Pages != 0u && Flags == Run.PteFlags &&
                Iova == Run.Iova + ((uint64_t)Run.Pages << 14) &&
                PagePa == Run.Pa + ((uint64_t)Run.Pages << 14)) {
                Run.Pages++;
                Run.OsOwnedPages += Owned;
                continue;
            }
            if (Run.Pages != 0u) {
                if (Out->RunCount < APPLE_DISPEXT_DIAG_MAX_RUNS) {
                    Out->Runs[Out->RunCount] = Run;
                }
                Out->RunCount++;
            }
            Run.Iova = Iova;
            Run.Pa = PagePa;
            Run.Pages = 1u;
            Run.OsOwnedPages = Owned;
            Run.PteFlags = Flags;
        }
        MmUnmapIoSpace((PVOID)L2, NTASI_DART_PAGE_SIZE);
    }
    if (Run.Pages != 0u) {
        if (Out->RunCount < APPLE_DISPEXT_DIAG_MAX_RUNS) {
            Out->Runs[Out->RunCount] = Run;
        }
        Out->RunCount++;
    }
    MmUnmapIoSpace((PVOID)Root, NTASI_DART_PAGE_SIZE);
}

/* Snapshot the dcpext behind a port. Called with Ctx->Lock held. An engine that
 * was never mapped may be powered down, so its registers are not touched. */
static NTSTATUS DispExtCollectHwDiagLocked(
    _In_ PDISPEXT_CONTEXT Ctx, _In_ uint32_t Port, _Out_ APPLE_DISPEXT_HW_DIAG *Out)
{
    PPHYSICAL_MEMORY_RANGE Ranges;

    RtlZeroMemory(Out, sizeof(*Out));
    if (Ctx->CoprocBase == NULL || InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
        return STATUS_DEVICE_NOT_READY;
    }
    DispExtPublishHwTelemetry(Ctx);
    if (Ctx->DcpDartKind != DispExtDartT8110 || Ctx->DispDartKind != DispExtDartT8110) {
        return STATUS_NOT_SUPPORTED;
    }

    Out->Version = 1u;
    Out->PortIndex = Port;
    Out->HwSource = Ctx->HwSource;
    Out->ActivePort = Ctx->Parent->Engine[ReadAcquire(&Ctx->Parent->ActiveSlot)].PortIndex;
    Out->CoprocPa = Ctx->CoprocPa;
    Out->Boot = Ctx->BootRecord;
    Out->CpuControl = DispExtDiagRead32(Ctx->CoprocBase, Ctx->CoprocSize, NTASI_ASC_CPU_CONTROL);
    Out->CpuStatus  = DispExtDiagRead32(Ctx->CoprocBase, Ctx->CoprocSize, 0x48u);
    Out->A2iControl = DispExtDiagRead32(Ctx->CoprocBase, Ctx->CoprocSize, Ctx->MboxOffset + 0x110u);
    Out->I2aControl = DispExtDiagRead32(Ctx->CoprocBase, Ctx->CoprocSize, Ctx->MboxOffset + 0x114u);
    Ranges = MmGetPhysicalMemoryRanges();
    DispExtDiagDart(Ctx->DcpDartPa, Ctx->DcpDartSize, Ctx->DcpDartSid, Ranges, &Out->DcpDart);
    DispExtDiagDart(Ctx->DispDartPa, Ctx->DispDartSize, Ctx->DispDartSid, Ranges, &Out->DispDart);
    if (Ranges != NULL) {
        ExFreePool(Ranges);
    }
    return STATUS_SUCCESS;
}

static VOID DispExtTeardownLink(_Inout_ PDISPEXT_CONTEXT Ctx);

static VOID DispExtFreeAvMessages(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    Ctx->AvAudioEpStarted = FALSE;
    Ctx->AvAudioAnnounced = FALSE;
    RtlZeroMemory(&Ctx->AvRxMsg, sizeof(Ctx->AvRxMsg));
    if (Ctx->AvMsgTx != NULL) {
        ExFreePoolWithTag(Ctx->AvMsgTx, DISPEXT_TAG);
        Ctx->AvMsgTx = NULL;
    }
    if (Ctx->AvMsgRx != NULL) {
        ExFreePoolWithTag(Ctx->AvMsgRx, DISPEXT_TAG);
        Ctx->AvMsgRx = NULL;
    }
}

/* Switch on the power gates of this slot; one that is on already is only read. */
static VOID DispExtEnsurePmgrOn(_In_ const DISPEXT_CONTEXT *Ctx)
{
    uint32_t i;
    for (i = 0u; i < Ctx->PmgrPsCount && i < APPLE_ADT_PMGR_MAX_CHAIN; i++) {
        uint64_t PsPa = Ctx->PmgrPsPas[i];
        uint64_t PagePa;
        uint32_t Off;
        PHYSICAL_ADDRESS Pa;
        volatile ULONG *Reg;
        ULONG Val;
        ULONG Spin;

        if (PsPa == 0ULL) {
            continue;
        }
        PagePa = PsPa & ~0xFFFULL;
        Off    = (uint32_t)(PsPa & 0xFFFULL);
        Pa.QuadPart = (LONGLONG)PagePa;
        Reg = (volatile ULONG *)MmMapIoSpaceEx(Pa, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
        if (Reg == NULL) {
            continue;
        }
        Val = READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Reg + Off));
        if ((Val & 0xF0u) != 0xF0u) {
            WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Reg + Off), (Val & ~0xFu) | 0xFu);
            for (Spin = 0u; Spin < 5000u; Spin++) {
                if ((READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Reg + Off)) & 0xF0u) == 0xF0u) {
                    break;
                }
                KeStallExecutionProcessor(1);
            }
        }
        MmUnmapIoSpace((PVOID)Reg, 0x1000u);
    }
}

/* A driver update hands the session of a running firmware over in this key (AppleDisplayExtHandoverCore.h).
 * It is volatile: gone after a restart, and kept over a hibernation (E1). */
static WDFKEY DispExtHandoverKey(VOID)
{
    DECLARE_CONST_UNICODE_STRING(
        Path, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\AppleDisplayExt\\Handover");
    WDFKEY Key = NULL;

    if (!NT_SUCCESS(WdfRegistryCreateKey(NULL, &Path, KEY_READ | KEY_WRITE, REG_OPTION_VOLATILE,
                                         NULL, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        return NULL;
    }
    return Key;
}

/* The values of one slot */
typedef struct _DISPEXT_HANDOVER_NAMES {
    UNICODE_STRING Used;     /* a driver booted the firmware that runs there (E2, E3) */
    UNICODE_STRING Record;   /* the session it left */
    UNICODE_STRING Result;   /* what the last start found (enum dispext_handover_result) */
} DISPEXT_HANDOVER_NAMES;

static VOID DispExtHandoverNames(_In_ uint32_t Slot, _Out_ DISPEXT_HANDOVER_NAMES *Names)
{
    static const UNICODE_STRING Table[DISPEXT_ENGINE_COUNT][3] = {
        { RTL_CONSTANT_STRING(L"Slot0Used"), RTL_CONSTANT_STRING(L"Slot0Record"), RTL_CONSTANT_STRING(L"Slot0Result") },
        { RTL_CONSTANT_STRING(L"Slot1Used"), RTL_CONSTANT_STRING(L"Slot1Record"), RTL_CONSTANT_STRING(L"Slot1Result") },
        { RTL_CONSTANT_STRING(L"Slot2Used"), RTL_CONSTANT_STRING(L"Slot2Record"), RTL_CONSTANT_STRING(L"Slot2Result") },
        { RTL_CONSTANT_STRING(L"Slot3Used"), RTL_CONSTANT_STRING(L"Slot3Record"), RTL_CONSTANT_STRING(L"Slot3Result") },
    };

    Names->Used = Table[Slot][0];
    Names->Record = Table[Slot][1];
    Names->Result = Table[Slot][2];
}

static VOID DispExtMarkUsed(_In_ const DISPEXT_CONTEXT *Ctx, _In_ BOOLEAN Used)
{
    DISPEXT_HANDOVER_NAMES Names;
    WDFKEY Key = DispExtHandoverKey();

    if (Key != NULL) {
        DispExtHandoverNames(Ctx->SlotIndex, &Names);
        if (Used) {
            (VOID)WdfRegistryAssignULong(Key, &Names.Used, 1u);
        } else {
            (VOID)WdfRegistryRemoveValue(Key, &Names.Used);
        }
        WdfRegistryClose(Key);
    }
}

/* Map the registers DispExtResolveHardware found: the coprocessor and its two DARTs. */
static NTSTATUS DispExtMapRegisters(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    PHYSICAL_ADDRESS Pa;

    Pa.QuadPart = (LONGLONG)Ctx->CoprocPa;
    Ctx->CoprocBase = (PUCHAR)MmMapIoSpaceEx(Pa, Ctx->CoprocSize, PAGE_READWRITE | PAGE_NOCACHE);

    Pa.QuadPart = (LONGLONG)Ctx->DcpDartPa;
    Ctx->DcpDartBase = (PUCHAR)MmMapIoSpaceEx(Pa, Ctx->DcpDartSize, PAGE_READWRITE | PAGE_NOCACHE);

    Pa.QuadPart = (LONGLONG)Ctx->DispDartPa;
    Ctx->DispDartBase = (PUCHAR)MmMapIoSpaceEx(Pa, Ctx->DispDartSize, PAGE_READWRITE | PAGE_NOCACHE);

    if (!Ctx->CoprocBase || !Ctx->DcpDartBase || !Ctx->DispDartBase) {
        if (Ctx->CoprocBase != NULL) {
            MmUnmapIoSpace(Ctx->CoprocBase, Ctx->CoprocSize);
            Ctx->CoprocBase = NULL;
        }
        if (Ctx->DcpDartBase != NULL) {
            MmUnmapIoSpace(Ctx->DcpDartBase, Ctx->DcpDartSize);
            Ctx->DcpDartBase = NULL;
        }
        if (Ctx->DispDartBase != NULL) {
            MmUnmapIoSpace(Ctx->DispDartBase, Ctx->DispDartSize);
            Ctx->DispDartBase = NULL;
        }
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DispExtAttachDart(
    _Out_ PAPPLE_DISPLAY_DART_PLATFORM Dart, _In_ BOOLEAN IsT6000,
    _In_ PUCHAR Base, _In_ SIZE_T Size, _In_ uint32_t Sid)
{
    return IsT6000 ? AppleDisplayDartPlatformAttachT6000Mmio(Dart, Base, Size, Sid)
                   : AppleDisplayDartPlatformAttach(Dart, Base, Size, Sid);
}

/* The mailbox and RTKit of this slot, before a boot or a takeover. No register access. */
static int DispExtInitRtkit(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    struct ntasi_asc_ops AscOps;
    struct asi_dcp_rtkit_transport_ops RtkitOps;
    int rc;

    RtlZeroMemory(&AscOps, sizeof(AscOps));
    AscOps.cpu_read32 = DispExtAscCpuRead32;
    AscOps.cpu_write32 = DispExtAscCpuWrite32;
    AscOps.mailbox_read32 = DispExtAscMboxRead32;
    AscOps.mailbox_read64 = DispExtAscMboxRead64;
    AscOps.mailbox_write64 = DispExtAscMboxWrite64;
    AscOps.mailbox_write_pair = DispExtAscMboxWritePair;
    AscOps.service = DispExtAscService;

    rc = ntasi_asc_init_variant(&Ctx->Asc, &AscOps, &ntasi_asc_hw_v4, Ctx, 200000u);
    if (rc != 0) {
        return rc;
    }

    RtlZeroMemory(&RtkitOps, sizeof(RtkitOps));
    RtkitOps.allocate_pages = DispExtRtkitAllocPages;
    RtkitOps.release_pages = DispExtRtkitReleasePages;
    RtkitOps.crashed = DispExtRtkitCrashed;

    rc = asi_dcp_rtkit_transport_init(&Ctx->Rtkit, &Ctx->DcpDart.Runtime, &Ctx->Asc, &RtkitOps, Ctx, 200000u);
    if (rc == 0) {
        Ctx->Rtkit.rtkit.compat_flags = NTASI_RTKIT_COMPAT_LINUX_DCP_T8142;
    }
    return rc;
}

static VOID DispExtPublishEndpoints(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    Ctx->Status.RtkitEndpointsMask =
        ((uint64_t)Ctx->Rtkit.rtkit.advertised_endpoints[1] << 32) |
        (uint64_t)Ctx->Rtkit.rtkit.advertised_endpoints[0];
}

static struct asi_dcp_afk_transport_ops DispExtAfkOps(VOID)
{
    struct asi_dcp_afk_transport_ops AfkOps;

    RtlZeroMemory(&AfkOps, sizeof(AfkOps));
    AfkOps.allocate_pages = DispExtAfkAllocPages;
    AfkOps.release_pages = DispExtAfkReleasePages;
    AfkOps.send = DispExtAfkSend;
    AfkOps.read_barrier = DispExtMemoryBarrier;
    AfkOps.write_barrier = DispExtMemoryBarrier;
    return AfkOps;
}

static int DispExtInitIboot(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    struct asi_dcp_iboot_runtime_ops IbootOps;

    RtlZeroMemory(&IbootOps, sizeof(IbootOps));
    IbootOps.allocate_pages = DispExtIbootAllocPages;
    IbootOps.release_pages = DispExtIbootReleasePages;
    IbootOps.pump = DispExtPumpOnce;
    IbootOps.read_barrier = DispExtMemoryBarrier;
    IbootOps.write_barrier = DispExtMemoryBarrier;
    return asi_dcp_iboot_runtime_init(&Ctx->Iboot, &Ctx->AfkIboot, &Ctx->DcpDart.Runtime, &IbootOps, Ctx, 200000u);
}

static BOOLEAN DispExtAllocAvMessages(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    Ctx->AvMsgTx = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, DISPEXT_AV_MSG_SIZE, DISPEXT_TAG);
    Ctx->AvMsgRx = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, DISPEXT_AV_MSG_SIZE, DISPEXT_TAG);
    if (Ctx->AvMsgTx == NULL || Ctx->AvMsgRx == NULL) {
        return FALSE;
    }
    Ctx->AvRxMsg.buf = Ctx->AvMsgRx;
    Ctx->AvRxMsg.cap = DISPEXT_AV_MSG_SIZE;
    return TRUE;
}

/* Steps 1-5: boot the firmware of this slot and open its endpoints. Runs once. */
static NTSTATUS DispExtBootEngine(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    NTSTATUS Status;
    int rc;
    ULONG Polls;

    /* Step 1: Resolve MMIO via PnP/ADT and map registers */
    if (Ctx->CoprocBase == NULL) {
        Ctx->Status.LastStep = STEP_MAP_MMIO;
        Status = DispExtResolveHardware(Ctx);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
        /* From here on PMGR/MMIO/firmware may be touched: no vote for a SoC sleep (DispExtSleepHoldLocked). */
        Ctx->HardwareUsed = TRUE;
        DispExtEnsurePmgrOn(Ctx);
        Status = DispExtMapRegisters(Ctx);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
    }

    /* Step 2: Attach DARTs (non-destructive handoff, supporting T8110 and T6000 only) */
    {
        BOOLEAN DcpIsT6000  = (Ctx->DcpDartKind == DispExtDartT6000);
        BOOLEAN DispIsT6000 = (Ctx->DispDartKind == DispExtDartT6000);

        if ((Ctx->DcpDartKind != DispExtDartT8110 && !DcpIsT6000) ||
            (Ctx->DispDartKind != DispExtDartT8110 && !DispIsT6000)) {
            Ctx->Status.LastError = (int32_t)STATUS_NOT_SUPPORTED;
            return STATUS_NOT_SUPPORTED;
        }

        if (!Ctx->DcpDart.Attached || !Ctx->DispDart.Attached ||
            (DcpIsT6000 && Ctx->DcpDart.Runtime.window_count == 0u) ||
            (DispIsT6000 && Ctx->DispDart.Runtime.window_count == 0u)) {
            BOOLEAN RunDcpProbe = !Ctx->DcpDart.Attached ||
                                  (DcpIsT6000 && Ctx->DcpDart.Runtime.window_count == 0u);
            Ctx->Status.LastStep = STEP_ATTACH_DARTS;

            if (!Ctx->DcpDart.Attached) {
                Status = DispExtAttachDart(&Ctx->DcpDart, DcpIsT6000, Ctx->DcpDartBase, Ctx->DcpDartSize, Ctx->DcpDartSid);
                if (!NT_SUCCESS(Status)) {
                    Ctx->Status.LastError = (int32_t)Status;
                    return Status;
                }
            }
            if (!Ctx->DispDart.Attached) {
                Status = DispExtAttachDart(&Ctx->DispDart, DispIsT6000, Ctx->DispDartBase, Ctx->DispDartSize, Ctx->DispDartSid);
                if (!NT_SUCCESS(Status)) {
                    Ctx->Status.LastError = (int32_t)Status;
                    return Status;
                }
            }
            /*
             * AppleDisplayDartPlatformAttachT6000Mmio() maps RootVa without initializing
             * Platform->Runtime; select a mutually free L1 IOVA window across both T6000
             * DART roots and initialize handoff (matching AppleDisplayDcpPlatform.c).
             */
            if ((DcpIsT6000 && Ctx->DcpDart.Runtime.window_count == 0u) ||
                (DispIsT6000 && Ctx->DispDart.Runtime.window_count == 0u)) {
                uint64_t ChosenIovaBase = 0u;
                uint32_t Slot;
                const uint64_t *DcpRoot  = (const uint64_t *)Ctx->DcpDart.RootVa;
                const uint64_t *DispRoot = (const uint64_t *)Ctx->DispDart.RootVa;

                if (DcpRoot == NULL || DispRoot == NULL) {
                    Ctx->Status.LastError = (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                for (Slot = 8u; Slot <= 118u; Slot++) {
                    uint32_t Run;
                    BOOLEAN FreeRun = TRUE;
                    for (Run = 0u; Run < NTASI_DART_HANDOFF_MAX_WINDOWS; Run++) {
                        if (DcpRoot[Slot + Run] != 0u || DispRoot[Slot + Run] != 0u) {
                            FreeRun = FALSE;
                            break;
                        }
                    }
                    if (FreeRun) {
                        ChosenIovaBase = (uint64_t)Slot * NTASI_DART_HANDOFF_WINDOW_SIZE;
                        break;
                    }
                }
                if (ChosenIovaBase == 0u) {
                    Ctx->Status.LastError = (int32_t)STATUS_DEVICE_CONFIGURATION_ERROR;
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                if (DcpIsT6000 && Ctx->DcpDart.Runtime.window_count == 0u) {
                    Status = AppleDisplayDartPlatformInitHandoff(
                        &Ctx->DcpDart, ChosenIovaBase, APPLE_DISPLAY_DART_IOVA_LENGTH);
                    if (!NT_SUCCESS(Status)) {
                        Ctx->Status.LastError = (int32_t)Status;
                        return Status;
                    }
                }
                if (DispIsT6000 && Ctx->DispDart.Runtime.window_count == 0u) {
                    Status = AppleDisplayDartPlatformInitHandoff(
                        &Ctx->DispDart, ChosenIovaBase, APPLE_DISPLAY_DART_IOVA_LENGTH);
                    if (!NT_SUCCESS(Status)) {
                        Ctx->Status.LastError = (int32_t)Status;
                        return Status;
                    }
                }
            }
            if (RunDcpProbe) {
                /* Verify DART handoff map works on dart-dcpext before booting RTKit */
                DISPEXT_DMA_BUF Probe;
                uint8_t *Va = NULL;
                uint64_t *Phys = NULL;
                size_t Pages = 0, Rounded = 0;
                uint64_t TestIova = 0;
                int MapRc;
                RtlZeroMemory(&Probe, sizeof(Probe));
                if (DispExtAllocContigPages(16384u, MmNonCached, &Va, &Phys, &Pages, &Rounded) != 0) {
                    Ctx->Status.LastError = -901;
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
                MapRc = ntasi_dart_handoff_map_pages(&Ctx->DcpDart.Runtime, Phys, Pages, &TestIova);
                Ctx->Status.FbIova[1] = TestIova;
                if (MapRc != 0) {
                    Ctx->Status.LastError = -900 - MapRc;
                    Ctx->Status.ActiveStride = (uint32_t)MapRc;
                    Ctx->Status.FbIova[0] = Phys[0];
                    DispExtFreeContigPages(Va, Phys, Pages);
                    return STATUS_UNSUCCESSFUL;
                }
                (void)ntasi_dart_handoff_unmap(&Ctx->DcpDart.Runtime, TestIova, Rounded);
                DispExtFreeContigPages(Va, Phys, Pages);
            }
        }
    }

    /* Step 3: Wake RTKit (NTASI_RTKIT_BOOT_MODE_WAKE) */
    if (Ctx->Status.State < APPLE_DISPEXT_STATE_RTKIT_UP) {
        const struct asi_dcp_afk_transport_ops AfkOps = DispExtAfkOps();

        Ctx->Status.LastStep = STEP_RTKIT_BOOT;
        rc = DispExtInitRtkit(Ctx);
        if (rc != 0) {
            Ctx->Status.LastError = rc;
            return STATUS_UNSUCCESSFUL;
        }
        Ctx->Rtkit.rtkit.boot_mode =
            ((DispExtAscCpuRead32(Ctx, NTASI_ASC_CPU_CONTROL) & NTASI_ASC_CPU_CONTROL_START) != 0u)
                ? NTASI_RTKIT_BOOT_MODE_WAKE
                : NTASI_RTKIT_BOOT_MODE_COLD;

        {
            /* Keep the very first attempt per port: a failed wake changes the
             * firmware state, so later retries cannot show the original cause. */
            APPLE_DISPEXT_BOOT_RECORD *Rec = &Ctx->BootRecord;
            BOOLEAN First = (Rec->Attempts == 0u);

            if (First) {
                Rec->FirstBootMode    = (uint32_t)Ctx->Rtkit.rtkit.boot_mode;
                Rec->CpuControlBefore = DispExtAscCpuRead32(Ctx, NTASI_ASC_CPU_CONTROL);
                Rec->CpuStatusBefore  = DispExtAscCpuRead32(Ctx, 0x48u);
                Rec->A2iBefore        = DispExtAscMboxRead32(Ctx, 0x110u);
                Rec->I2aBefore        = DispExtAscMboxRead32(Ctx, 0x114u);
                Rec->DartErrorBefore  = DispExtDiagRead32(Ctx->DcpDartBase, Ctx->DcpDartSize, 0x100u);
            }
            DispExtMarkUsed(Ctx, TRUE);
            Ctx->BootTried = TRUE;
            rc = asi_dcp_rtkit_transport_boot(&Ctx->Rtkit);
            if (First) {
                Rec->FirstResult          = rc;
                Rec->FirstBootStep        = (uint32_t)Ctx->Rtkit.rtkit.boot_step;
                Rec->CpuStatusAfter       = DispExtAscCpuRead32(Ctx, 0x48u);
                Rec->A2iAfter             = DispExtAscMboxRead32(Ctx, 0x110u);
                Rec->I2aAfter             = DispExtAscMboxRead32(Ctx, 0x114u);
                Rec->DartErrorAfter       = DispExtDiagRead32(Ctx->DcpDartBase, Ctx->DcpDartSize, 0x100u);
                Rec->DartErrorAddrLoAfter = DispExtDiagRead32(Ctx->DcpDartBase, Ctx->DcpDartSize, 0x170u);
                Rec->DartErrorAddrHiAfter = DispExtDiagRead32(Ctx->DcpDartBase, Ctx->DcpDartSize, 0x174u);
            }
            Rec->LastResult = rc;
            Rec->Attempts++;
        }
        if (rc != 0) {
            /* Encode rtkit boot_step (high 16 bits) + cpu_control (low 16 bits) in ActiveStride for debug */
            Ctx->Status.ActiveStride = ((uint32_t)Ctx->Rtkit.rtkit.boot_step << 16) |
                                       (Ctx->Rtkit.rtkit.cpu_control_before_start & 0xFFFFu);
            Ctx->Status.FbIova[0] = ((uint64_t)Ctx->Rtkit.rtkit.cpu_status_before_start << 32) |
                                    Ctx->Rtkit.rtkit.last_rx_endpoint;
            Ctx->Status.FbIova[1] = Ctx->Rtkit.rtkit.last_rx_payload;
            Ctx->Status.LastError = rc;
            return STATUS_UNSUCCESSFUL;
        }
        DispExtPublishEndpoints(Ctx);
        Ctx->Status.State = APPLE_DISPEXT_STATE_RTKIT_UP;

        /* Step 4: Start AFK on EP 0x20 (System), 0x23 (iBoot), 0x24 (DPTX Ctrl), 0x2a (DPTX) */
        Ctx->Status.LastStep = STEP_START_AFK;
        (void)asi_dcp_afk_transport_init(&Ctx->AfkSystem, &Ctx->DcpDart.Runtime, DISPEXT_EP_SYSTEM, &AfkOps, Ctx);
        (void)asi_dcp_afk_transport_init(&Ctx->AfkIboot, &Ctx->DcpDart.Runtime, DISPEXT_EP_IBOOT, &AfkOps, Ctx);
        (void)asi_dcp_afk_transport_init(&Ctx->AfkDptxCtrl, &Ctx->DcpDart.Runtime, DISPEXT_EP_DPTX_CTRL, &AfkOps, Ctx);
        /* DPTX is on EP 0x2a, on T6050 and desktop chips with firmware 27 on EP 0x2c
         * (on T6050 EP 0x2a is also advertised as DPAVSERV_ENDPOINT_V2). Where DPTX moved
         * to 0x2c, dcpav-audio-interface-epic is on EP 0x2b; elsewhere it is on EP 0x29. */
        Ctx->DptxEp = DISPEXT_EP_DPTX;
        if ((Ctx->Status.RtkitEndpointsMask & (UINT64_C(1) << DISPEXT_EP_DPTX_DESKTOP)) != 0u &&
            (Ctx->ChipId == 0x6050u ||
             (Ctx->Status.RtkitEndpointsMask & (UINT64_C(1) << DISPEXT_EP_DPTX)) == 0u)) {
            Ctx->DptxEp = DISPEXT_EP_DPTX_DESKTOP;
        }
        (void)asi_dcp_afk_transport_init(&Ctx->AfkDptx, &Ctx->DcpDart.Runtime, Ctx->DptxEp, &AfkOps, Ctx);
        if (Ctx->DptxEp == DISPEXT_EP_DPTX_DESKTOP &&
            (Ctx->Status.RtkitEndpointsMask & (UINT64_C(1) << DISPEXT_EP_AV_AUDIO_V27)) != 0u) {
            Ctx->AvAudioEp = DISPEXT_EP_AV_AUDIO_V27;
        } else if ((Ctx->Status.RtkitEndpointsMask & (UINT64_C(1) << DISPEXT_EP_AV_LEGACY)) != 0u) {
            Ctx->AvAudioEp = DISPEXT_EP_AV_LEGACY;
        } else {
            Ctx->AvAudioEp = 0u;
        }
        if (Ctx->AvAudioEp != 0u && !DispExtAllocAvMessages(Ctx)) {
            DispExtFreeAvMessages(Ctx);
            Ctx->AvAudioEp = 0u;
        }
        if (Ctx->AvAudioEp != 0u) {
            /* The service on EP 0x29 takes its calls in the message itself. */
            Ctx->AvAudioInline = (Ctx->AvAudioEp == DISPEXT_EP_AV_LEGACY);
            if (asi_dcp_afk_transport_init(&Ctx->AfkAvAudio, &Ctx->DcpDart.Runtime, Ctx->AvAudioEp,
                                           &AfkOps, Ctx) == ASI_DCP_AFK_TRANSPORT_OK) {
                Ctx->AvAudioEpStarted = TRUE;
            } else {
                DispExtFreeAvMessages(Ctx);
                Ctx->AvAudioEp = 0u;
            }
        }

        /* Start 0x2d remote allocator first if advertised (prevents DART faults on T8142) */
        if ((Ctx->Status.RtkitEndpointsMask & (UINT64_C(1) << DISPEXT_EP_REMOTE_ALLOC)) != 0u) {
            (void)ntasi_rtkit_runtime_start_endpoint(&Ctx->Rtkit.rtkit, DISPEXT_EP_REMOTE_ALLOC);
        }
        (void)ntasi_rtkit_runtime_start_endpoint(&Ctx->Rtkit.rtkit, DISPEXT_EP_SYSTEM);
        (void)ntasi_rtkit_runtime_start_endpoint(&Ctx->Rtkit.rtkit, DISPEXT_EP_IBOOT);
        (void)ntasi_rtkit_runtime_start_endpoint(&Ctx->Rtkit.rtkit, DISPEXT_EP_DPTX_CTRL);
        if (Ctx->AvAudioEpStarted) {
            (void)ntasi_rtkit_runtime_start_endpoint(&Ctx->Rtkit.rtkit, Ctx->AvAudioEp);
        }
        (void)ntasi_rtkit_runtime_start_endpoint(&Ctx->Rtkit.rtkit, Ctx->DptxEp);

        (void)asi_dcp_afk_transport_start(&Ctx->AfkSystem);
        (void)asi_dcp_afk_transport_start(&Ctx->AfkIboot);
        (void)asi_dcp_afk_transport_start(&Ctx->AfkDptxCtrl);
        if (Ctx->AvAudioEpStarted) {
            (void)asi_dcp_afk_transport_start(&Ctx->AfkAvAudio);
        }
        (void)asi_dcp_afk_transport_start(&Ctx->AfkDptx);

        /* The other advertised services: the firmware waits for their opens. */
        {
            static const uint8_t AuxEps[] = { 0x21u, 0x22u, 0x25u, 0x26u, 0x27u, 0x28u, 0x29u, 0x2au, 0x2bu };
            uint32_t a;

            C_ASSERT(ARRAYSIZE(AuxEps) <= DISPEXT_MAX_AUX_AFK);
            Ctx->AuxAfkCount = 0u;
            for (a = 0u; a < ARRAYSIZE(AuxEps); a++) {
                uint32_t Idx = Ctx->AuxAfkCount;

                if ((Ctx->Status.RtkitEndpointsMask & (UINT64_C(1) << AuxEps[a])) == 0u ||
                    AuxEps[a] == Ctx->DptxEp ||
                    (Ctx->AvAudioEpStarted && AuxEps[a] == Ctx->AvAudioEp)) {
                    continue;
                }
                RtlZeroMemory(&Ctx->AuxAfk[Idx], sizeof(Ctx->AuxAfk[Idx]));
                if (asi_dcp_afk_transport_init(&Ctx->AuxAfk[Idx].Afk, &Ctx->DcpDart.Runtime, AuxEps[a],
                                               &AfkOps, Ctx) != ASI_DCP_AFK_TRANSPORT_OK) {
                    continue;
                }
                Ctx->AuxAfk[Idx].Endpoint = AuxEps[a];
                Ctx->AuxAfkCount++;
                if (ntasi_rtkit_runtime_start_endpoint(&Ctx->Rtkit.rtkit, AuxEps[a]) == NTASI_RTKIT_RUNTIME_OK) {
                    (void)asi_dcp_afk_transport_start(&Ctx->AuxAfk[Idx].Afk);
                }
                for (Polls = 0; Polls < 4u; Polls++) {
                    DispExtPumpOnce(Ctx);
                    DispExtDrainAllRx(Ctx);
                }
            }
        }

        /* Wait for core AFK endpoints (and AV Audio if started) to reach STARTED */
        {
            ULONGLONG AfkStartMs = DispExtNowMs();
            while (DispExtNowMs() - AfkStartMs < 3000ULL) {
                BOOLEAN Got = DispExtPumpDrainAll(Ctx);
                if (Ctx->AfkSystem.afk.state == NTASI_AFK_STATE_STARTED &&
                    Ctx->AfkIboot.afk.state == NTASI_AFK_STATE_STARTED &&
                    Ctx->AfkDptxCtrl.afk.state == NTASI_AFK_STATE_STARTED &&
                    Ctx->AfkDptx.afk.state == NTASI_AFK_STATE_STARTED &&
                    (!Ctx->AvAudioEpStarted ||
                     Ctx->AfkAvAudio.afk.state == NTASI_AFK_STATE_STARTED ||
                     DispExtNowMs() - AfkStartMs >= 300ULL)) {
                    break;
                }
                if (!Got) {
                    DispExtSleepMs(1u);
                }
            }
        }
        if (Ctx->AfkSystem.afk.state != NTASI_AFK_STATE_STARTED ||
            Ctx->AfkIboot.afk.state != NTASI_AFK_STATE_STARTED ||
            Ctx->AfkDptxCtrl.afk.state != NTASI_AFK_STATE_STARTED ||
            Ctx->AfkDptx.afk.state != NTASI_AFK_STATE_STARTED) {
            Ctx->Status.ActiveStride =
                ((uint32_t)(Ctx->AfkSystem.afk.state & 0xFFu) << 24) |
                ((uint32_t)(Ctx->AfkIboot.afk.state & 0xFFu) << 16) |
                ((uint32_t)(Ctx->AfkDptxCtrl.afk.state & 0xFFu) << 8) |
                (uint32_t)(Ctx->AfkDptx.afk.state & 0xFFu);
            Ctx->Status.LastError = -152;
            return STATUS_IO_TIMEOUT;
        }
        /* The auxiliary endpoints get a brief bounded window; none of them is required. */
        if (Ctx->AuxAfkCount > 0u) {
            ULONGLONG AuxStartMs = DispExtNowMs();
            ULONGLONG AuxLastActivityMs = AuxStartMs;
            while (DispExtNowMs() - AuxStartMs < 60ULL) {
                uint32_t a;
                BOOLEAN Got = DispExtPumpDrainAll(Ctx);
                if (Got) {
                    AuxLastActivityMs = DispExtNowMs();
                }
                for (a = 0u; a < Ctx->AuxAfkCount; a++) {
                    if (Ctx->AuxAfk[a].Afk.afk.state != NTASI_AFK_STATE_STARTED) {
                        break;
                    }
                }
                if (a == Ctx->AuxAfkCount) {
                    break;
                }
                if (!Got) {
                    if (DispExtNowMs() - AuxLastActivityMs >= 15ULL) {
                        break;
                    }
                    DispExtSleepMs(1u);
                }
            }
        }

        /* Allocate OOL TX/RX buffers for EP 0x2a (DPTX) and EP 0x23 (iBoot AFKV2) */
        Status = DispExtAllocAndMapDmaBuf(&Ctx->DcpDart.Runtime, DISPEXT_OOL_BUF_SIZE, MmNonCached, &Ctx->DptxTxBuf);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
        Status = DispExtAllocAndMapDmaBuf(&Ctx->DcpDart.Runtime, DISPEXT_OOL_BUF_SIZE, MmNonCached, &Ctx->DptxRxBuf);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
        Status = DispExtAllocAndMapDmaBuf(&Ctx->DcpDart.Runtime, DISPEXT_OOL_BUF_SIZE, MmNonCached, &Ctx->IbootTxBuf);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
        Status = DispExtAllocAndMapDmaBuf(&Ctx->DcpDart.Runtime, DISPEXT_OOL_BUF_SIZE, MmNonCached, &Ctx->IbootRxBuf);
        if (!NT_SUCCESS(Status)) {
            Ctx->Status.LastError = (int32_t)Status;
            return Status;
        }
        if (Ctx->AvAudioEpStarted) {
            if (!NT_SUCCESS(DispExtAllocAndMapDmaBuf(&Ctx->DcpDart.Runtime, DISPEXT_AV_BUF_SIZE, MmNonCached, &Ctx->AvAudioTxBuf)) ||
                !NT_SUCCESS(DispExtAllocAndMapDmaBuf(&Ctx->DcpDart.Runtime, DISPEXT_AV_BUF_SIZE, MmNonCached, &Ctx->AvAudioRxBuf))) {
                DispExtFreeAvMessages(Ctx);
                Ctx->AvAudioEp = 0u;
                Ctx->AvAudioRxCount = 0u;
            }
        }

        /* Init iBoot runtime */
        rc = DispExtInitIboot(Ctx);
        if (rc != 0) {
            Ctx->Status.LastError = rc;
            return STATUS_UNSUCCESSFUL;
        }

        /* Step 5: Discover dcpdptx-port-epic:0 (0x2a) and disp0/dispext-service (0x23) */
        Ctx->Status.LastStep = STEP_DISCOVER_SERVICES;
        {
            ULONGLONG DiscStartMs = DispExtNowMs();
            while (!Ctx->DptxAnnounced && DispExtNowMs() - DiscStartMs < 2000ULL) {
                BOOLEAN Got = DispExtPumpDrainAll(Ctx);
                if (!Ctx->DptxAnnounced && !Got) {
                    DispExtSleepMs(1u);
                }
            }
        }
        Ctx->Status.ActiveStride =
            ((Ctx->SysRxCount & 0xFFu) << 24) |
            ((Ctx->CtrlRxCount & 0xFFu) << 16) |
            ((Ctx->DptxRxCount & 0xFFu) << 8) |
            (Ctx->DptxAnnounced ? 0x80u : 0u) |
            (Ctx->DptxChannel & 0x7Fu);
        if (!Ctx->DptxAnnounced) {
            Ctx->Status.FbIova[0] = Ctx->FirstDptxHdr ? Ctx->FirstDptxHdr : Ctx->FirstCtrlHdr;
            Ctx->Status.LastError = -201;
            return STATUS_IO_TIMEOUT;
        }
        /* Settle until service-open replies finish arriving (quiescence-bounded). */
        DispExtPumpWaitQuiet(Ctx, 120ULL, 20ULL);
        /* A fresh iBoot session is powered: switch it off, or the pipe scans out
         * a null surface until the first SET_SURFACE (as iomfb_iboot.c does). */
        if (Ctx->IbootAnnounced) {
            uint8_t Req[ASI_DCP_IB_SET_POWER_MSG_SIZE];
            size_t ReqLen = asi_dcp_ib_set_power_pack(false, Req);

            (VOID)DispExtIbootCmd(Ctx, ASI_DCP_IB_OP_SET_POWER, Req, ReqLen, NULL, 0u, NULL, TRUE);
            DispExtPumpWaitQuiet(Ctx, 25ULL, 5ULL);
        }
        Ctx->Status.State = APPLE_DISPEXT_STATE_DPTX_READY;
    }

    return STATUS_SUCCESS;
}

/* First argument of the connection command (calls 11 & 12):
 * - Built-in HDMI on firmware 27 takes 0 for connect (11), 0x100 for validate (12).
 * - USB4 tunneled DP sets bit 0 (DP IN role) and on T6050 encodes core (1 + dpin) in bits [15:13]. */
static uint32_t DispExtConnectArg(_In_ const DISPEXT_CONTEXT *Ctx, _In_ BOOLEAN IsValidate)
{
    if (Ctx->IsTunneled) {
        uint32_t Core = 1u + Ctx->TunnelDpIn;
        uint32_t Attrs = 0x101u;
        if (Ctx->ChipId == 0x6050u && Core >= 1u && Core <= 4u) {
            Attrs |= (Core << 13);
        }
        return Attrs;
    }
    if (!IsValidate && Ctx->DptxWireV2 && Ctx->IsDp2Hdmi) {
        return 0u;
    }
    return 0x100u;
}

static uint32_t DispExtConnectTarget(_In_ const DISPEXT_CONTEXT *Ctx, _In_ bool Connected)
{
    uint8_t Core = Ctx->IsTunneled ? (uint8_t)(1u + Ctx->TunnelDpIn) : 0u;
    return asi_dcpdptx_target(Core, (uint8_t)Ctx->PortIndex, 0u, Connected);
}

/* Steps 6-15: connect the sink on this port, read its modes and start scanout */
static NTSTATUS DispExtConnectSink(
    _Inout_ PDISPEXT_CONTEXT Ctx, _In_ const APPLE_TYPEC_DP_STATE_RESPONSE *Sink)
{
    NTSTATUS Status;
    int rc;
    uint8_t Req[128];
    uint8_t Resp[4096];
    size_t ReqLen, RespLen;
    uint8_t ConnCmd[ASI_DCPDPTX_CONNECTION_CMD_SIZE];
    uint8_t HpdCmd[ASI_DCPDPTX_HOTPLUG_CMD_SIZE];
    bool Hpd = false;
    uint32_t TimingCnt = 0, ColorCnt = 0;
    uint32_t BestIdx = 0;
    uint32_t BestScore = 0;
    uint32_t i;

    Ctx->IsDp2Hdmi         = (Sink->IsDp2Hdmi != 0u) ? TRUE : FALSE;
    Ctx->IsTunneled        = (Sink->IsTunneled != 0u) ? TRUE : FALSE;
    Ctx->TunnelDpIn        = Sink->TunnelDpIn;
    Ctx->TunnelMaxRateMbps = Sink->TunnelMaxRateMbps;

    /* Step 6: Verify sink is still present; for direct DP Alt Mode bring up AUX/DPXBAR/AUSPLL.
     * For tunneled DP, DCP brings up DPXBAR/dpin/tunnel clocks via ACTIVATE/SET_LINK_RATE/DID_CHANGE. */
    {
        BOOLEAN StatusOk = FALSE;
        BOOLEAN SinkConnected = DispExtIsPortSinkConnected(Ctx->PortIndex, &StatusOk);
        if (StatusOk && !SinkConnected) {
            Ctx->Status.DpConnected = 0u;
            return STATUS_DEVICE_NOT_CONNECTED;
        }
        Ctx->MaxLanes = (Sink->MaxLanes >= 1u && Sink->MaxLanes <= 4u)
                            ? Sink->MaxLanes : (Ctx->IsTunneled ? 4u : 2u);
        Ctx->ActiveLanes = Ctx->MaxLanes;
        Ctx->Status.ActiveLanes = Ctx->ActiveLanes;
        if (!Ctx->IsTunneled) {
            APPLE_TYPEC_DP_RATE_REQUEST RReq;
            RtlZeroMemory(&RReq, sizeof(RReq));
            RReq.PortIndex = Ctx->PortIndex;
            RReq.LinkRateMbps = (Sink->LinkRateMbps != 0u) ? Sink->LinkRateMbps : 5400u;
            RReq.BringXbarUp = 1u;
            (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RReq, sizeof(RReq), NULL, 0);
            Ctx->LinkRateMbps = RReq.LinkRateMbps;
            Ctx->Status.LinkRateMbps = RReq.LinkRateMbps;
            Ctx->LinkRateEnum = DispExtMbpsToRateEnum(RReq.LinkRateMbps);
        } else {
            APPLE_TYPEC_DP_XBAR_REQUEST XbarReq;
            Ctx->LinkRateMbps = 0u;
            Ctx->LinkRateEnum = 0u;
            Ctx->Status.LinkRateMbps = 0u;
            /* Ensure DPXBAR is routed and atc{p}-dpin{k} is active before DPTX CONNECT,
             * including warm reconnects where dcpext does not re-issue APCALL_ACTIVATE. */
            RtlZeroMemory(&XbarReq, sizeof(XbarReq));
            XbarReq.PortIndex = Ctx->PortIndex;
            XbarReq.Up = 2u;
            (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
            Ctx->LastUsb4ActSt = (uint32_t)DispExtCallUsb4DpActive(Ctx->PortIndex, Ctx->TunnelDpIn, TRUE);
        }
    }
    Ctx->LinkAsserted = TRUE;
    Ctx->Status.LastStep = STEP_DPTX_CONNECT;
    asi_dcpdptx_connection_cmd_pack(DispExtConnectArg(Ctx, TRUE), DispExtConnectTarget(Ctx, true), ConnCmd);
    (VOID)DispExtDptxSvcCall(Ctx, 0u, 12u, ConnCmd, sizeof(ConnCmd), 40u, sizeof(ConnCmd), 40u);
    asi_dcpdptx_connection_cmd_pack(DispExtConnectArg(Ctx, FALSE), DispExtConnectTarget(Ctx, true), ConnCmd);
    Status = DispExtDptxSvcCall(Ctx, 0u, 11u, ConnCmd, sizeof(ConnCmd), 24u, sizeof(ConnCmd), 24u);
    if (NT_SUCCESS(Status)) {
        Ctx->Status.DpConnected = 1u;
    }

    /* Step 7: DPTX request_display */
    Ctx->Status.LastStep = STEP_DPTX_REQUEST_DISP;
    (VOID)DispExtDptxSvcCall(Ctx, 0u, 6u, NULL, 0u, 16u, 0u, 16u);

    /* Step 8: DPTX set_hpd(true) + drain initial DP link training callbacks (Step 10 keeps pumping) */
    Ctx->Status.LastStep = STEP_DPTX_SET_HPD;
    asi_dcpdptx_hotplug_cmd_pack(true, HpdCmd);
    (VOID)DispExtDptxSvcCall(Ctx, 8u, 8u, HpdCmd, sizeof(HpdCmd), 12u, sizeof(HpdCmd), 12u);
    DispExtPumpWaitQuiet(Ctx, 30ULL, 10ULL);

    /* Step 9: Discover 0x23 iBoot (AFKV2 or legacy v1). The display stays off until
     * a surface is set (step 13). */
    Ctx->Status.LastStep = STEP_IBOOT_WAIT_HPD;
    if (!Ctx->IbootAnnounced) {
        ULONGLONG IbStartMs = DispExtNowMs();
        while (!Ctx->IbootAnnounced && DispExtNowMs() - IbStartMs < 500ULL) {
            if (!DispExtPumpDrainAll(Ctx) && !Ctx->IbootAnnounced) {
                DispExtSleepMs(1u);
            }
        }
    }
    if (!Ctx->IbootWireV2 && !Ctx->Iboot.service_ready) {
        rc = asi_dcp_iboot_runtime_discover(&Ctx->Iboot);
        if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
            Ctx->Status.LastError = rc;
            return STATUS_IO_TIMEOUT;
        }
    }

    /* Step 10: Wait for HPD + modes (pumping EP 0x2a callbacks while DP link trains!).
     * Space GET_HPD queries ~15 ms apart while continuously draining EP 0x2a so we
     * do not spam EP 0x23 during link training, and allow up to 8 s for slow
     * USB-C DP-to-HDMI PCON hubs (fast monitors still exit on the first poll). */
    {
        ULONGLONG HpdStartMs = DispExtNowMs();
        while (DispExtNowMs() - HpdStartMs < 8000ULL) {
            ULONGLONG PumpEndMs;
            if (InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
                return STATUS_CANCELLED;
            }
            PumpEndMs = DispExtNowMs() + 15ULL;
            do {
                if (!DispExtPumpDrainAll(Ctx)) {
                    DispExtSleepMs(1u);
                }
            } while (DispExtNowMs() < PumpEndMs &&
                     InterlockedCompareExchange(&Ctx->Stopping, 0, 0) == 0);

            ReqLen = asi_dcp_ib_get_hpd_pack(Req);
            RespLen = 0;
            rc = DispExtIbootCmd(
                Ctx, ASI_DCP_IB_OP_GET_HPD, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
            if (rc == ASI_DCP_IBOOT_RUNTIME_OK && RespLen >= ASI_DCP_IB_RXHDR_SIZE + ASI_DCP_GET_HPD_RESP_SIZE) {
                if (asi_dcp_ib_get_hpd_parse(
                        Resp + ASI_DCP_IB_RXHDR_SIZE, RespLen - ASI_DCP_IB_RXHDR_SIZE,
                        &Hpd, &TimingCnt, &ColorCnt) == ASI_DCP_OK) {
                    Ctx->Status.Hpd = Hpd ? 1u : 0u;
                    Ctx->Status.TimingModeCount = TimingCnt;
                    Ctx->Status.ColorModeCount = ColorCnt;
                    if (Hpd && TimingCnt > 0u && ColorCnt > 0u) {
                        break;
                    }
                }
            }
        }
    }

    if (!Hpd || TimingCnt == 0u) {
        Ctx->Status.LastError = -202;
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    Ctx->Status.State = APPLE_DISPEXT_STATE_HPD_HIGH;

    /* Step 11: Query timing & color modes while the display is still off */
    Ctx->Status.LastStep = STEP_IBOOT_GET_MODES;
    ReqLen = asi_dcp_ib_get_timing_modes_pack(Req);
    RespLen = 0;
    rc = DispExtIbootCmd(
        Ctx, ASI_DCP_IB_OP_GET_TIMING_MODES, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK || RespLen <= ASI_DCP_IB_RXHDR_SIZE) {
        Ctx->Status.LastError = rc;
        return STATUS_IO_DEVICE_ERROR;
    }
    {
        const uint8_t *Body = Resp + ASI_DCP_IB_RXHDR_SIZE;
        size_t BodyLen = RespLen - ASI_DCP_IB_RXHDR_SIZE;
        uint32_t Count = 0;
        uint64_t LinkCapBps = 0ULL;
        (void)asi_dcp_ib_timing_modes_count_parse(Body, BodyLen, &Count);
        if (Count > APPLE_DISPEXT_MAX_MODES) Count = APPLE_DISPEXT_MAX_MODES;
        Ctx->TimingModeCount = Count;
        Ctx->Status.TimingModeCount = Count;
        if (Ctx->LinkRateMbps > 0u && Ctx->ActiveLanes > 0u) {
            LinkCapBps = ((uint64_t)Ctx->LinkRateMbps * 1000000ULL * (uint64_t)Ctx->ActiveLanes * 8ULL) / 10ULL;
        }

        /* First pass: parse and preserve every 24-byte timing record (including raw trailing bytes). */
        for (i = 0; i < Count; i++) {
            uint32_t Valid = 0, W = 0, H = 0, Fps = 0;
            if (asi_dcp_timing_mode_at_parse(Body, BodyLen, i, &Valid, &W, &H, &Fps) == ASI_DCP_OK) {
                uint32_t FpsInt = Fps >> 16;
                Ctx->Status.Modes[i].Valid = Valid;
                Ctx->Status.Modes[i].Width = W;
                Ctx->Status.Modes[i].Height = H;
                Ctx->Status.Modes[i].FpsFrac = (uint16_t)(Fps & 0xFFFFu);
                Ctx->Status.Modes[i].FpsInt = (uint16_t)FpsInt;
                /* Preserve exact 24-byte record including firmware-owned trailing bytes */
                RtlCopyMemory(Ctx->RawTimingModes[i], Body + 4u + (size_t)i * ASI_DCP_TIMING_MODE_SIZE, ASI_DCP_TIMING_MODE_SIZE);
                RtlCopyMemory(Ctx->Status.Modes[i].Reserved, Ctx->RawTimingModes[i] + 16u, sizeof(Ctx->Status.Modes[i].Reserved));
            }
        }

        /* Second pass: score candidate modes, avoiding converter-synthetic modes and
         * virtual-mode shadowing (on DP Alt Mode, DCP prepends IsVirtual=True 60.00 Hz
         * CVT modes with pad[0] bit 0x40 set such as 1920x1080 173.1 MHz ahead of real
         * 148.5 MHz CEA-861 modes, and iBoot SET_MODE matches linearly by W/H/Fps
         * ignoring pad[0]). */
        for (i = 0; i < Count; i++) {
            uint32_t Valid = Ctx->Status.Modes[i].Valid;
            uint32_t W = Ctx->Status.Modes[i].Width;
            uint32_t H = Ctx->Status.Modes[i].Height;
            uint32_t FpsInt = Ctx->Status.Modes[i].FpsInt;
            uint32_t FpsFrac = Ctx->Status.Modes[i].FpsFrac;
            uint32_t FpsRound = FpsInt + ((FpsFrac >= 32768u) ? 1u : 0u);
            uint32_t CandStride = ((W * 4u) + 63u) & ~63u;
            uint32_t Score = 0;
            BOOLEAN Synthetic =
                ((Ctx->RawTimingModes[i][DISPEXT_TIMING_FLAGS] & DISPEXT_TIMING_SYNTHETIC) != 0u);
            BOOLEAN Shadowed = FALSE;
            BOOLEAN FitsLink = TRUE;
            uint32_t j;

            if (!Valid || W == 0u || H == 0u || ((uint64_t)CandStride * (uint64_t)H) > DISPEXT_FB_SIZE) {
                continue;
            }
            for (j = 0; j < i; j++) {
                if (!Ctx->Status.Modes[j].Valid) continue;
                if (Ctx->Status.Modes[j].Width == W &&
                    Ctx->Status.Modes[j].Height == H &&
                    Ctx->Status.Modes[j].FpsInt == FpsInt &&
                    Ctx->Status.Modes[j].FpsFrac == FpsFrac) {
                    Shadowed = TRUE;
                    break;
                }
            }
            if (LinkCapBps != 0ULL) {
                uint64_t ReqBps = (uint64_t)W * (uint64_t)H * (uint64_t)(FpsRound ? FpsRound : 60u) * 27ULL;
                if (ReqBps > LinkCapBps) {
                    FitsLink = FALSE;
                }
            }

            if (W == 1920u && H == 1080u && FpsRound == 60u) {
                Score = 20000000u + ((FpsInt == 60u && FpsFrac == 0u) ? 1000u : 0u);
            } else if (W == 1920u && H == 1080u && FpsRound >= 50u && FpsRound <= 60u) {
                Score = 15000000u + FpsRound;
            } else if (W == 1920u && H == 1080u) {
                Score = 10000000u + ((FpsRound <= 60u) ? FpsRound : 0u);
            } else {
                /* Keep DCI 4096x2160 below standard 16:9 modes, and prefer <= 60 Hz at connect time. */
                uint32_t AreaScore = (W == 4096u && H == 2160u) ? 3000000u : (W * H);
                Score = AreaScore + ((FpsRound >= 30u && FpsRound <= 60u) ? (2000000u + FpsRound) : FpsRound);
            }
            if (!Synthetic) {
                Score += 400000000u;
            }
            if (FitsLink) {
                Score += 200000000u;
            }
            if (!Shadowed) {
                /* Tiebreaker within the same resolution class (e.g. unique CEA-861
                 * 59.94 Hz beats a 60.00 Hz mode shadowed by an earlier IsVirtual=True
                 * CVT entry at [0..13], without letting higher-res modes jump ahead
                 * of 1920x1080). */
                Score += 5000u;
            }
            if (!Synthetic && FitsLink && !Shadowed &&
                Ctx->LastCommittedWidth == W && Ctx->LastCommittedHeight == H &&
                Ctx->LastCommittedPort == Ctx->PortIndex) {
                /* On warm replug, prefer the last Windows-committed real unshadowed mode
                 * that fits the trained link so IddEvtAdapterCommitModes hits a zero-cost
                 * no-op instead of forcing a second DCP SET_MODE blackout. */
                uint32_t Diff = (FpsRound >= Ctx->LastCommittedFps)
                                    ? (FpsRound - Ctx->LastCommittedFps)
                                    : (Ctx->LastCommittedFps - FpsRound);
                if (Diff <= 1u) {
                    Score += 100000000u;
                }
            }
            if (Score > BestScore) {
                BestScore = Score;
                BestIdx = i;
            }
        }
    }

    ReqLen = asi_dcp_ib_get_color_modes_pack(Req);
    RespLen = 0;
    rc = DispExtIbootCmd(
        Ctx, ASI_DCP_IB_OP_GET_COLOR_MODES, Req, ReqLen, Resp, sizeof(Resp), &RespLen, FALSE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK || RespLen <= ASI_DCP_IB_RXHDR_SIZE) {
        Ctx->Status.LastError = rc;
        return STATUS_IO_DEVICE_ERROR;
    }
    {
        const uint8_t *Body = Resp + ASI_DCP_IB_RXHDR_SIZE;
        size_t BodyLen = RespLen - ASI_DCP_IB_RXHDR_SIZE;
        uint32_t Count = 0;
        uint32_t BestColor = 0;
        uint32_t BestColorScore = 0;
        (void)asi_dcp_ib_color_modes_count_parse(Body, BodyLen, &Count);
        if (Count > 16u) Count = 16u;
        Ctx->ColorModeCount = Count;
        Ctx->Status.ColorModeCount = Count;

        for (i = 0; i < Count; i++) {
            uint32_t Valid = 0, Col = 0, Eotf = 0, Enc = 0, Bpp = 0;
            if (asi_dcp_color_mode_at_parse(Body, BodyLen, i, &Valid, &Col, &Eotf, &Enc, &Bpp) == ASI_DCP_OK) {
                uint32_t CScore = 0;
                RtlCopyMemory(Ctx->RawColorModes[i], Body + 4u + (size_t)i * ASI_DCP_COLOR_MODE_SIZE, ASI_DCP_COLOR_MODE_SIZE);
                if (Valid) {
                    /*
                     * Strictly prefer SDR BT.601/709 matching DispExtSwapBuffer's
                     * BGRA/SDR layer so HDR/wide-gamut never outscores SDR BT.709.
                     */
                    if (Eotf == ASI_DCP_EOTF_GAMMA_SDR && Col == ASI_DCP_CLR_BT601_709) {
                        if (Enc == ASI_DCP_ENC_RGB) {
                            CScore = (Bpp == 32u) ? 200u : ((Bpp == 24u) ? 190u : 150u);
                        } else if (Enc == ASI_DCP_ENC_YCBCR_444) {
                            CScore = (Bpp == 32u) ? 180u : ((Bpp == 24u) ? 170u : 140u);
                        } else if (Enc == ASI_DCP_ENC_YCBCR_422) {
                            CScore = (Bpp == 32u) ? 160u : ((Bpp == 24u) ? 155u : 130u);
                        } else if (Enc == ASI_DCP_ENC_YCBCR_420) {
                            CScore = (Bpp == 32u) ? 120u : 110u;
                        } else {
                            CScore = 100u;
                        }
                    } else if (Eotf == ASI_DCP_EOTF_GAMMA_SDR) {
                        if (Enc == ASI_DCP_ENC_RGB) {
                            CScore = (Bpp == 32u) ? 90u : ((Bpp == 24u) ? 85u : 70u);
                        } else if (Enc == ASI_DCP_ENC_YCBCR_444) {
                            CScore = 80u;
                        } else {
                            CScore = 60u;
                        }
                    } else {
                        CScore = (Enc == ASI_DCP_ENC_RGB) ? 30u : 10u;
                    }
                    if (CScore > BestColorScore) {
                        BestColorScore = CScore;
                        BestColor = i;
                    }
                }
            }
        }
        Ctx->ActiveColorIdx = BestColor;
    }

    Ctx->ActiveTimingIdx = BestIdx;
    Ctx->Status.ActiveWidth  = Ctx->Status.Modes[BestIdx].Width;
    Ctx->Status.ActiveHeight = Ctx->Status.Modes[BestIdx].Height;
    Ctx->Status.ActiveFps    = Ctx->Status.Modes[BestIdx].FpsInt +
                               ((Ctx->Status.Modes[BestIdx].FpsFrac >= 32768u) ? 1u : 0u);
    /* Align stride to 64 bytes */
    Ctx->Status.ActiveStride = ((Ctx->Status.ActiveWidth * 4u) + 63u) & ~63u;

    /* Step 12: Allocate triple-buffered scanout in dart-dispext SID 0 */
    Ctx->Status.LastStep = STEP_ALLOC_FB;
    for (i = 0; i < DISPEXT_FB_COUNT; i++) {
        if (!Ctx->Fb[i].Mapped) {
            Status = DispExtAllocAndMapDmaBuf(&Ctx->DispDart.Runtime, DISPEXT_FB_SIZE, MmWriteCombined, &Ctx->Fb[i]);
            if (!NT_SUCCESS(Status)) {
                Ctx->Status.LastError = (int32_t)Status;
                return Status;
            }
        }
        Ctx->FbSupersededUs[i] = 0ULL;
        if (i < ARRAYSIZE(Ctx->Status.FbIova)) {
            Ctx->Status.FbIova[i] = Ctx->Fb[i].Iova;
        }
    }

    /* Step 13: Show the test pattern first, then power on, so that the pipe never
     * fetches from a null surface. Reset any 10-bit/HDR layer format left over
     * from a previous sink or port sharing this dcpext engine because
     * DispExtDrawTestPattern always writes 8-bit BGRA pixels. */
    Ctx->LayerFmt        = 0u;
    Ctx->LayerColorspace = 0u;
    Ctx->LayerEotf       = 0u;
    Ctx->UseSetSurface   = 0u;
    if (Ctx->Status.ActiveWidth > 0u && Ctx->Status.ActiveHeight > 0u &&
        (uint64_t)Ctx->Status.ActiveStride * (uint64_t)Ctx->Status.ActiveHeight <= Ctx->Fb[0].Size) {
        DispExtDrawTestPattern(
            Ctx->Fb[0].CpuVa, Ctx->Status.ActiveWidth, Ctx->Status.ActiveHeight, Ctx->Status.ActiveStride, 0u);
    }
    (VOID)DispExtSwapBuffer(Ctx, 0u);
    DispExtPumpWaitQuiet(Ctx, 40ULL, 12ULL);
    Ctx->Status.LastStep = STEP_IBOOT_SET_POWER;
    ReqLen = asi_dcp_ib_set_power_pack(true, Req);
    rc = DispExtIbootCmd(Ctx, ASI_DCP_IB_OP_SET_POWER, Req, ReqLen, NULL, 0u, NULL, TRUE);
    if (rc == ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.PowerOn = 1u;
    } else {
        Ctx->Status.FbIova[1] = ((uint64_t)(uint32_t)rc << 32) | (uint64_t)Ctx->IbootReplyRetcode;
    }
    DispExtPumpWaitQuiet(Ctx, 100ULL, 18ULL);

    /* Step 14: SET_MODE */
    Ctx->Status.LastStep = STEP_IBOOT_SET_MODE;
    ReqLen = asi_dcp_ib_set_mode_pack(
        Ctx->RawTimingModes[Ctx->ActiveTimingIdx],
        Ctx->RawColorModes[Ctx->ActiveColorIdx],
        Req);
    rc = DispExtIbootCmd(Ctx, ASI_DCP_IB_OP_SET_MODE, Req, ReqLen, NULL, 0u, NULL, TRUE);
    if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
        Ctx->Status.LastError = rc;
        return STATUS_IO_DEVICE_ERROR;
    }

    /* Pump the callbacks triggered by SET_MODE so link/xbar settles before the swap */
    DispExtPumpWaitQuiet(Ctx, 30ULL, 8ULL);

    /* Step 15: Swap again now that the mode is set */
    Ctx->Status.LastStep = STEP_INITIAL_SWAP;
    Status = DispExtSwapBuffer(Ctx, 0u);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Ctx->Status.LastStep = STEP_STREAMING;
    Ctx->Status.State = APPLE_DISPEXT_STATE_STREAMING;
    Ctx->Status.LastError = 0;
    /* Wake AppleDisplayExtIdd immediately on transition to STREAMING. */
    DispExtNotifyEvent(Ctx->Parent);
    /* Defer audio element probe briefly so it does not hold Ctx->Lock during
     * Windows' initial CommitModes + first-frame present, and defer registry
     * telemetry writes off Ctx->Lock as well. */
    Ctx->AvAudioNeedsProbe = Ctx->AvAudioAnnounced;
    Ctx->AvAudioProbeTries = 0u;
    Ctx->AvAudioNextProbeMs = DispExtNowMs() + 250ULL;
    Ctx->AvAudioTelemetryDirty = TRUE;
    Ctx->AvAudioNextTelemetryMs = 0ULL;
    return STATUS_SUCCESS;
}

static VOID DispExtTeardownLink(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    uint8_t ConnCmd[ASI_DCPDPTX_CONNECTION_CMD_SIZE];
    uint8_t HpdCmd[ASI_DCPDPTX_HOTPLUG_CMD_SIZE];
    uint8_t PwrReq[ASI_DCP_IB_SET_POWER_MSG_SIZE];
    APPLE_TYPEC_DP_RATE_REQUEST RateReq;

    if (Ctx->Status.State < APPLE_DISPEXT_STATE_DPTX_READY ||
        Ctx->Status.State == APPLE_DISPEXT_STATE_ERROR) {
        Ctx->LinkAsserted = FALSE;
        return;
    }

    DispExtAvAudioShutdownLocked(Ctx);

    /* Power down iBoot display pipeline cleanly before dropping HPD */
    if (Ctx->IbootWireV2 || Ctx->Iboot.service_ready) {
        size_t PwrLen = asi_dcp_ib_set_power_pack(false, PwrReq);
        (VOID)DispExtIbootCmd(Ctx, ASI_DCP_IB_OP_SET_POWER, PwrReq, PwrLen, NULL, 0u, NULL, TRUE);
    }

    /* Drop HPD first (matching Aura/Linux: releasing before dropping HPD ends
     * the link with the sink still reported attached), then unconditionally
     * release the display so shared dcpext engines (such as T6030 Port 0 <->
     * Port 2 on dcpext0 and Port 1 <-> Port 3 on dcpext1) deactivate and unbind
     * the previous DFP before another port connects, then detach the target. */
    asi_dcpdptx_hotplug_cmd_pack(false, HpdCmd);
    (VOID)DispExtDptxSvcCall(Ctx, 8u, 8u, HpdCmd, sizeof(HpdCmd), 12u, sizeof(HpdCmd), 12u);

    (VOID)DispExtDptxSvcCall(Ctx, Ctx->DptxWireV2 ? 8u : 0u, 7u, NULL, 0u, 16u, 0u, 16u);

    asi_dcpdptx_connection_cmd_pack(DispExtConnectArg(Ctx, FALSE), DispExtConnectTarget(Ctx, false), ConnCmd);
    (VOID)DispExtDptxSvcCall(Ctx, 0u, 11u, ConnCmd, sizeof(ConnCmd), 24u, sizeof(ConnCmd), 24u);

    DispExtPumpWaitQuiet(Ctx, 60ULL, 15ULL);

    if (Ctx->IsTunneled) {
        APPLE_TYPEC_DP_XBAR_REQUEST XbarReq;
        (VOID)DispExtCallUsb4DpActive(Ctx->PortIndex, Ctx->TunnelDpIn, FALSE);
        RtlZeroMemory(&XbarReq, sizeof(XbarReq));
        XbarReq.PortIndex = Ctx->PortIndex;
        XbarReq.Up = 0u;
        (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_XBAR_LINK, &XbarReq, sizeof(XbarReq), NULL, 0);
    }

    /* Release DPXBAR + DP link in AppleTypeC so replug starts clean */
    RtlZeroMemory(&RateReq, sizeof(RateReq));
    RateReq.PortIndex = Ctx->PortIndex;
    RateReq.LinkRateMbps = 0u;
    RateReq.BringXbarUp = Ctx->IsTunneled ? 0u : 1u;
    (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RateReq, sizeof(RateReq), NULL, 0);

    /* AvAudioAnnounced stays: only the firmware ends the service (Terminate). */
    Ctx->AvAudioNeedsProbe = FALSE;
    Ctx->LinkAsserted = FALSE;
    Ctx->IsTunneled = FALSE;
    Ctx->TunnelDpIn = 0u;
    Ctx->TunnelMaxRateMbps = 0u;
    Ctx->HpdLowSinceMs = 0ULL;
    if (Ctx->Status.State == APPLE_DISPEXT_STATE_ERROR) {
        return;
    }

    RtlZeroMemory(Ctx->Status.Modes, sizeof(Ctx->Status.Modes));
    Ctx->Status.ActiveWidth = 0u;
    Ctx->Status.ActiveHeight = 0u;
    Ctx->Status.ActiveFps = 0u;
    Ctx->Status.DpConnected = 0u;
    Ctx->Status.Hpd = 0u;
    Ctx->Status.PowerOn = 0u;
    Ctx->Status.LinkRateMbps = 0u;
    Ctx->Status.ActiveLanes = 0u;
    Ctx->Status.TimingModeCount = 0u;
    Ctx->Status.ColorModeCount = 0u;
    Ctx->TimingModeCount = 0u;
    Ctx->ColorModeCount = 0u;
    Ctx->LayerFmt = 0u;
    Ctx->LayerColorspace = 0u;
    Ctx->LayerEotf = 0u;
    Ctx->UseSetSurface = 0u;
    Ctx->Status.State = APPLE_DISPEXT_STATE_DPTX_READY;
    DispExtNotifyEvent(Ctx->Parent);
}

static VOID DispExtRetryLater(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    ULONGLONG Delay = 250ULL << min(Ctx->ConnectRetries, 5u);

    Ctx->ConnectRetries++;
    Ctx->NextConnectMs = DispExtNowMs() + min(Delay, 5000ULL);
}

static BOOLEAN DispExtGetSink(_In_ uint32_t Port, _Out_ APPLE_TYPEC_DP_STATE_RESPONSE *Sink)
{
    APPLE_TYPEC_DP_STATE_REQUEST Req;

    RtlZeroMemory(&Req, sizeof(Req));
    RtlZeroMemory(Sink, sizeof(*Sink));
    Req.PortIndex = Port;
    return NT_SUCCESS(DispExtCallTypeCIoctl(
        IOCTL_APPLE_TYPEC_DP_GET_STATE, &Req, sizeof(Req), Sink, sizeof(*Sink)));
}

/*
 * The state of the port this engine serves. Where several ports share the slot,
 * an engine without a link first moves to the port that has a display: HPD
 * counts more than DP alt mode alone, and the current port wins a tie.
 */
static BOOLEAN DispExtFollowPortLocked(
    _Inout_ PDISPEXT_CONTEXT Ctx, _Out_ APPLE_TYPEC_DP_STATE_RESPONSE *Sink)
{
    BOOLEAN Ok = DispExtGetSink(Ctx->PortIndex, Sink);
    uint32_t Best = (!Ok || Sink->DpConn == 0u) ? 0u : (Sink->HpdLevel != 0u) ? 2u : 1u;
    uint32_t Port = Ctx->PortIndex;
    uint32_t i;

    if (Ctx->LinkAsserted || Best == 2u) {
        return Ok;
    }
    for (i = 0; i < DISPEXT_PORT_COUNT; i++) {
        APPLE_TYPEC_DP_STATE_RESPONSE Other;
        uint32_t Score;

        if (i == Ctx->PortIndex || (Ctx->PortMask & (1u << i)) == 0u ||
            !DispExtGetSink(i, &Other) || Other.DpConn == 0u) {
            continue;
        }
        Score = (Other.HpdLevel != 0u) ? 2u : 1u;
        if (Score > Best) {
            Best = Score;
            Port = i;
            *Sink = Other;
            Ok = TRUE;
        }
    }
    if (Port != Ctx->PortIndex) {
        Ctx->PortIndex = Port;
        Ctx->Status.PortIndex = Port;
        Ctx->HpdSeen = FALSE;
        Ctx->DpSinceMs = 0ULL;
        Ctx->HpdLowSinceMs = 0ULL;
        Ctx->ConnectRetries = 0u;
        Ctx->NextConnectMs = 0ULL;
    }
    return Ok;
}

/*
 * Follow the cable and the sink of this port. DP alt mode alone is not enough:
 * with an adapter left in the port only HPD tells whether a display is behind it.
 */
static VOID DispExtHotplugLocked(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    APPLE_TYPEC_DP_STATE_RESPONSE Sink;
    ULONGLONG Now = DispExtNowMs();
    NTSTATUS Status;

    if (!DispExtFollowPortLocked(Ctx, &Sink)) {
        return;
    }

    if (Ctx->LinkAsserted) {
        BOOLEAN Drop = FALSE;

        if (Sink.DpConn == 0u || Sink.ConnGen != Ctx->LinkConnGen) {
            Drop = TRUE;
        } else if (Sink.HpdLevel != 0u) {
            Ctx->HpdSeen = TRUE;
            Ctx->HpdLowSinceMs = 0ULL;
        } else if (Sink.HpdValid != 0u && Ctx->HpdSeen) {
            /* Sinks pulse HPD low for up to 100 ms to ask for attention. */
            if (Ctx->HpdLowSinceMs == 0ULL) {
                Ctx->HpdLowSinceMs = Now;
            } else if (Now - Ctx->HpdLowSinceMs >= DISPEXT_HPD_LOW_MS) {
                Drop = TRUE;
            }
        }
        if (!Drop) {
            return;
        }
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplayExt: port %u: display disconnected\n", Ctx->PortIndex);
        /* Publish departure to AppleDisplayExtIdd immediately so Windows begins
         * IddCxMonitorDeparture + desktop reflow in parallel with DCP teardown. */
        if (Ctx->Status.State == APPLE_DISPEXT_STATE_STREAMING) {
            Ctx->Status.State = APPLE_DISPEXT_STATE_DPTX_READY;
            Ctx->Status.Hpd = 0u;
            Ctx->Status.DpConnected = 0u;
            DispExtNotifyEvent(Ctx->Parent);
        }
        {
            BOOLEAN TimerResHeld = DispExtTimerResAcquire(Ctx->Parent);
            DispExtTeardownLink(Ctx);
            DispExtTimerResRelease(Ctx->Parent, TimerResHeld);
        }
        Ctx->ConnectRetries = 0u;
        Ctx->NextConnectMs = DispExtNowMs() + 100ULL;
        if (Sink.DpConn == 0u || Sink.ConnGen != Ctx->LinkConnGen) {
            Ctx->HpdSeen = FALSE;
            Ctx->DpSinceMs = 0ULL;
        }
        return;
    }

    if (Sink.DpConn == 0u) {
        Ctx->HpdSeen = FALSE;
        Ctx->DpSinceMs = 0ULL;
        Ctx->ConnectRetries = 0u;
        Ctx->NextConnectMs = 0ULL;
        return;
    }
    if (Ctx->DpSinceMs == 0ULL) {
        Ctx->DpSinceMs = Now;
    }
    if (Sink.HpdLevel != 0u) {
        if (!Ctx->HpdSeen) {
            Ctx->HpdSeen = TRUE;
            Ctx->ConnectRetries = 0u;
            Ctx->NextConnectMs = 0ULL;
        }
    } else if (Sink.HpdValid != 0u) {
        /* No HPD: an adapter without a display. A few late attempts cover
         * adapters whose HPD never reaches the port controller. */
        if (Ctx->HpdSeen || Now - Ctx->DpSinceMs < DISPEXT_NO_HPD_TRY_MS ||
            Ctx->ConnectRetries >= DISPEXT_NO_HPD_TRIES) {
            return;
        }
    }
    if (Now < Ctx->NextConnectMs) {
        return;
    }

    Ctx->LinkConnGen = Sink.ConnGen;
    {
        BOOLEAN TimerResHeld = DispExtTimerResAcquire(Ctx->Parent);
        Status = DispExtConnectSink(Ctx, &Sink);
        if (NT_SUCCESS(Status)) {
            DispExtTimerResRelease(Ctx->Parent, TimerResHeld);
            Ctx->ConnectRetries = 0u;
            Ctx->NextConnectMs = 0ULL;
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                       "AppleDisplayExt: port %u: display connected %ux%u@%u\n", Ctx->PortIndex,
                       Ctx->Status.ActiveWidth, Ctx->Status.ActiveHeight, Ctx->Status.ActiveFps);
        } else {
            int32_t LastError = Ctx->Status.LastError ? Ctx->Status.LastError : (int32_t)Status;
            uint32_t LastStep = Ctx->Status.LastStep;

            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplayExt: port %u: connect failed at step %u: %d\n",
                       Ctx->PortIndex, LastStep, LastError);
            DispExtTeardownLink(Ctx);
            DispExtTimerResRelease(Ctx->Parent, TimerResHeld);
            Ctx->Status.LastError = LastError;
            Ctx->Status.LastStep = LastStep;
            DispExtPublishHwTelemetry(Ctx);
            DispExtRetryLater(Ctx);
        }
    }
}

/* GUID_CONSOLE_DISPLAY_STATE {6fe69556-704a-47a0-8f24-c28d936fda47} */
static const GUID kDispExtGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

/* Setup class System {4d36e97d-e325-11ce-bfc1-08002be10318} */
static const GUID kDispExtSystemClassGuid = {
    0x4d36e97du, 0xe325u, 0x11ceu,
    { 0xbfu, 0xc1u, 0x08u, 0x00u, 0x2bu, 0xe1u, 0x03u, 0x18u }
};

static VOID DispExtTypecDpCallback(
    _In_opt_ PVOID CallbackContext,
    _In_opt_ PVOID Argument1,
    _In_opt_ PVOID Argument2)
{
    PDISPEXT_DEVICE Dev = (PDISPEXT_DEVICE)CallbackContext;
    uint32_t ChangedMask = (uint32_t)(ULONG_PTR)Argument1;
    uint32_t i;

    UNREFERENCED_PARAMETER(Argument2);

    if (Dev == NULL || InterlockedCompareExchange(&Dev->DisplayOff, 0, 0) != 0) {
        return;
    }
    for (i = 0u; i < DISPEXT_ENGINE_COUNT; i++) {
        PDISPEXT_CONTEXT Ctx = &Dev->Engine[i];
        if (Ctx->PortMask == 0u ||
            InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
            continue;
        }
        if (ChangedMask == 0u || (Ctx->PortMask & ChangedMask) != 0u) {
            KeSetEvent(&Ctx->WakeEvent, IO_NO_INCREMENT, FALSE);
        }
    }
}

static NTSTATUS DispExtDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context)
{
    PDISPEXT_DEVICE Dev = (PDISPEXT_DEVICE)Context;
    ULONG i;
    LONG Off;

    if (Dev == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG) ||
        !RtlEqualMemory(SettingGuid, &kDispExtGuidConsoleDisplayState, sizeof(GUID))) {
        return STATUS_SUCCESS;
    }
    Off = (*(const ULONG *)Value == 0u) ? 1 : 0;
    if (InterlockedExchange(&Dev->DisplayOff, Off) != 0 && Off == 0) {
        for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
            KeSetEvent(&Dev->Engine[i].WakeEvent, IO_NO_INCREMENT, FALSE);
        }
    }
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * SoC sleep: the dcpext0/1 roles (AppleDisplayExtSleepCore.h D1-D12)
 *
 * Each engine worker owns its own dcpext slot role (0 or 1). It holds right before the wait
 * that has no timeout (console display off and no active AV audio link) and leaves the hold
 * right after it, whatever ended the wait: nothing else runs in between, and a stopped worker
 * is never held (D9).
 *
 * A dcpext whose hardware was used since its last power loss does not vote. Its firmware keeps
 * running when the link is down, with its own power domains on, and a SoC sleep under a running
 * dcpext firmware hangs the Mac. Such an engine counts as busy (D3) until the firmware can be
 * powered down here; one that no display was ever connected to has never been started (D7).
 * ------------------------------------------------------------------------- */

/* The PEP's ANNOUNCE (gate ready) and QUERY (an epoch starts): bind, and say again what each
 * member's State says. Never a stop or a start here (each engine worker owns its slot). */
static VOID DispExtSleepGateCallback(
    _In_opt_ PVOID Context,
    _In_opt_ PVOID Argument1,
    _In_opt_ PVOID Argument2)
{
    PDISPEXT_DEVICE Dev = (PDISPEXT_DEVICE)Context;
    uint32_t s;

    if (Dev == NULL ||
        (Argument1 != APPLE_SOC_SLEEP_GATE_ANNOUNCE && Argument1 != APPLE_SOC_SLEEP_GATE_QUERY)) {
        return;
    }
    for (s = 0u; s < DISPEXT_SLEEP_SLOTS; s++) {
        AppleSocSleepMemberQuery(&Dev->Engine[s].SleepMember, (APPLE_SOC_SLEEP_GATE *)Argument2);
    }
}

/* D11: Services\AppleDisplayExt\Parameters DcpExtSocSleep (DWORD; 0: off; absent: as Aura says,
 * gate failure mode 30). */
static BOOLEAN DispExtSleepKnob(VOID)
{
    DECLARE_CONST_UNICODE_STRING(Name, L"DcpExtSocSleep");
    WDFKEY Key = NULL;
    ULONG Value = 0u;
    BOOLEAN Present = FALSE;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        Present = NT_SUCCESS(WdfRegistryQueryULong(Key, &Name, &Value)) ? TRUE : FALSE;
        WdfRegistryClose(Key);
    }
    return AppleSocSleepShouldEnable(Present, Value, AppleSocSleepQueryAuraCaps()) ? TRUE : FALSE;
}

/* D11: with the knob on, join the gate. Whatever fails leaves the roles without a vote and the
 * ports as before. PASSIVE_LEVEL, before the workers start. */
static VOID DispExtSleepOpen(_Inout_ PDISPEXT_DEVICE Dev)
{
    APPLE_SOC_SLEEP_GATE *Gate = NULL;
    OBJECT_ATTRIBUTES Attr;
    UNICODE_STRING Name;

    if (Dev->SleepEnabled || !DispExtSleepKnob()) {
        return;
    }
    RtlInitUnicodeString(&Name, APPLE_SOC_SLEEP_GATE_CALLBACK_NAME);
    InitializeObjectAttributes(
        &Attr, &Name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ExCreateCallback(&Dev->SleepGateObject, &Attr, TRUE, TRUE))) {
        Dev->SleepGateObject = NULL;
        return;
    }
    Dev->SleepGateRegistration = ExRegisterCallback(Dev->SleepGateObject, DispExtSleepGateCallback, Dev);
    if (Dev->SleepGateRegistration == NULL) {
        ObDereferenceObject(Dev->SleepGateObject);
        Dev->SleepGateObject = NULL;
        return;
    }
    Dev->SleepEnabled = TRUE;
    ExNotifyCallback(Dev->SleepGateObject, APPLE_SOC_SLEEP_GATE_HELLO, &Gate);
    if (Gate != NULL) {
        DispExtSleepGateCallback(Dev, APPLE_SOC_SLEEP_GATE_ANNOUNCE, Gate);
    }
}

/* After every worker stopped (they left their holds): no more callbacks. */
static VOID DispExtSleepClose(_Inout_ PDISPEXT_DEVICE Dev)
{
    if (!Dev->SleepEnabled) {
        return;
    }
    Dev->SleepEnabled = FALSE;
    ExUnregisterCallback(Dev->SleepGateRegistration);
    Dev->SleepGateRegistration = NULL;
    ObDereferenceObject(Dev->SleepGateObject);
    Dev->SleepGateObject = NULL;
}

/* D8: the role once the ADT showed the slot. It only goes from none to one value, while the slot
 * is not held, so the gate's callback may read it at any time. Caller holds Ctx->Lock. */
static VOID DispExtSleepSetRoleLocked(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    uint32_t Slot = Ctx->SlotIndex;
    APPLE_SOC_SLEEP_MEMBER *Member = &Ctx->SleepMember;
    int Role;

    if (Slot >= DISPEXT_SLEEP_SLOTS) {
        return;
    }
    Role = ntasi_dext_sleep_role(Slot, DispExtAdtSlotIsUsable(&Ctx->Parent->Adt, Slot), Slot);
    if (Role >= 0 && Member->Role >= APPLE_SOC_ROLE_COUNT) {
        WriteULongRelease((volatile ULONG *)&Member->Role,
                          (ULONG)APPLE_SOC_ROLE_DCPEXT0 + (ULONG)Role);
    }
}

/*
 * The console display is off and this engine's worker is about to wait for an event: hold and
 * vote if this slot has no reason against it. AppleTypeC is asked once (D2): a slot that cannot
 * vote now stays up until the next event, because a retry timer would itself keep the SoC awake.
 * Caller is the worker and holds Ctx->Lock.
 */
static VOID DispExtSleepHoldLocked(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    struct ntasi_dext_sleep_inputs In;
    BOOLEAN SinkKnown = FALSE;
    BOOLEAN SinkPresent = FALSE;

    if (!Ctx->Parent->SleepEnabled || Ctx->SlotIndex >= DISPEXT_SLEEP_SLOTS) {
        return;   /* D11, D8 */
    }
    DispExtEnsureAdtScanned(Ctx->Parent);
    DispExtSleepSetRoleLocked(Ctx);
    DispExtQueryEngineSink(Ctx, &SinkKnown, &SinkPresent);

    RtlZeroMemory(&In, sizeof(In));
    In.enabled = Ctx->SleepMember.Role < APPLE_SOC_ROLE_COUNT;
    In.console_off = InterlockedCompareExchange(&Ctx->Parent->DisplayOff, 0, 0) != 0;
    In.wake_asked = InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0;
    In.sink_known = SinkKnown;
    In.sink_present = SinkPresent;
    In.link_asserted = Ctx->LinkAsserted || Ctx->Status.State == APPLE_DISPEXT_STATE_STREAMING;
    In.audio_busy = Ctx->AvAudioLinkRunning;
    In.fw = ntasi_dext_sleep_fw_class(false, Ctx->HardwareUsed, false, false);
    if (ntasi_dext_sleep_veto(&Ctx->SleepCore, &In) != NTASI_DEXT_VETO_NONE) {
        return;
    }
    (VOID)ntasi_dext_sleep_hold(&Ctx->SleepCore, In.fw);
    AppleSocSleepMemberStopped(&Ctx->SleepMember);
    if (APPLE_SOC_GATE_LOAD64(&Ctx->SleepMember.Gen) != 0u) {
        Ctx->SleepVotes++;
    }
}

/* D5, D6: the wait ended. Leave the hold before anything else; only a dcpext that never ran was
 * held (D7), so there is no firmware to look at. Caller is the worker. */
static VOID DispExtSleepRelease(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    if (Ctx->SlotIndex < DISPEXT_SLEEP_SLOTS && Ctx->SleepCore.held) {
        bool Cold = AppleSocSleepMemberStarting(&Ctx->SleepMember) != 0;
        (VOID)ntasi_dext_sleep_release(&Ctx->SleepCore, Cold, false);
    }
}

/* What the sleep side did for this slot, in the device's registry key. Written when the console
 * display comes back on, never while it is off (a registry write wakes the disk). */
static VOID DispExtSleepPublishSlot(_In_ const DISPEXT_CONTEXT *Ctx)
{
    static const PCWSTR Names[DISPEXT_SLEEP_SLOTS][6] = {
        { L"SocSleep0Role", L"SocSleep0Bound", L"SocSleep0Holds",
          L"SocSleep0Votes", L"SocSleep0Cold", L"SocSleep0Veto" },
        { L"SocSleep1Role", L"SocSleep1Bound", L"SocSleep1Holds",
          L"SocSleep1Votes", L"SocSleep1Cold", L"SocSleep1Veto" },
    };
    WDFKEY Key = NULL;
    uint32_t s = Ctx->SlotIndex;
    uint32_t v;

    if (!Ctx->Parent->SleepEnabled || s >= DISPEXT_SLEEP_SLOTS) {
        return;
    }
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        return;
    }
    {
        const ULONG Values[6] = {
            Ctx->SleepMember.Role, Ctx->SleepMember.Gate != NULL ? 1u : 0u, Ctx->SleepCore.holds,
            Ctx->SleepVotes, Ctx->SleepCore.cold, Ctx->SleepCore.last_veto,
        };

        for (v = 0u; v < ARRAYSIZE(Values); v++) {
            UNICODE_STRING Name;

            RtlInitUnicodeString(&Name, Names[s][v]);
            (VOID)WdfRegistryAssignULong(Key, &Name, Values[v]);
        }
    }
    WdfRegistryClose(Key);
}

/* The firmware ended its audio service and waits for the driver to close it. */
static VOID DispExtAvAudioTerminateLocked(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    uint32_t Announced = Ctx->AvAudioAnnounceCount;

    Ctx->AvAudioTerminating = FALSE;
    DispExtAvAudioShutdownLocked(Ctx);
    /* Its replacement may have come while it was closed. */
    if (Ctx->AvAudioAnnounceCount == Announced) {
        Ctx->AvAudioAnnounced = FALSE;
        Ctx->AvAudioNeedsProbe = FALSE;
    }
    Ctx->AvAudioTelemetryDirty = TRUE;
}

static VOID DispExtWorkerThreadRoutine(_In_ PVOID StartContext)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)StartContext;
    uint32_t HotplugTick = 0;

    /* Short initial delay so AppleTypeC is up first */
    DispExtSleepMs(250u);

    while (!InterlockedCompareExchange(&Ctx->Stopping, 0, 0)) {
        PVOID Events[3] = { &Ctx->StopEvent, &Ctx->ReconnectEvent, &Ctx->WakeEvent };
        BOOLEAN Idle = InterlockedCompareExchange(&Ctx->Parent->DisplayOff, 0, 0) != 0 &&
                       !Ctx->AvAudioLinkRunning;
        BOOLEAN NotifyPlug = FALSE;
        BOOLEAN NotifyUnplug = FALSE;
        BOOLEAN PublishTelemetry = FALSE;
        BOOLEAN BootNow = FALSE;
        struct asi_dcp_av_sink_caps NotifyCaps;
        LARGE_INTEGER Timeout;
        PLARGE_INTEGER TimeoutPtr;
        NTSTATUS WaitSt;

        if (Idle) {
            /* Zero timer wakeups during Modern Standby; wake on DisplayOn, Reconnect, or Stop. */
            TimeoutPtr = NULL;
            KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
            DispExtSleepHoldLocked(Ctx);
            KeReleaseMutex(&Ctx->Lock, FALSE);
        } else {
            Timeout.QuadPart = -(10LL * 10000LL); /* 10 ms poll */
            TimeoutPtr = &Timeout;
        }
        WaitSt = KeWaitForMultipleObjects(3, Events, WaitAny, Executive, KernelMode, FALSE, TimeoutPtr, NULL);
        DispExtSleepRelease(Ctx);
        if (WaitSt == STATUS_WAIT_0) {
            break;
        }
        if (WaitSt == STATUS_WAIT_2) {
            HotplugTick = 5u;   /* look at the port at once */
            DispExtSleepPublishSlot(Ctx);
        }

        KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
        if (WaitSt == STATUS_WAIT_1) {
            KeClearEvent(&Ctx->ReconnectEvent);
            if (Ctx->LinkAsserted) {
                if (Ctx->Status.State == APPLE_DISPEXT_STATE_STREAMING) {
                    Ctx->Status.State = APPLE_DISPEXT_STATE_DPTX_READY;
                    Ctx->Status.Hpd = 0u;
                    Ctx->Status.DpConnected = 0u;
                    DispExtNotifyEvent(Ctx->Parent);
                }
                {
                    BOOLEAN TimerResHeld = DispExtTimerResAcquire(Ctx->Parent);
                    DispExtTeardownLink(Ctx);
                    DispExtTimerResRelease(Ctx->Parent, TimerResHeld);
                }
            }
            Ctx->ConnectRetries = 0u;
            Ctx->NextConnectMs = DispExtNowMs() + 100ULL;
        }

        if (Ctx->BootFailed || Ctx->Status.State == APPLE_DISPEXT_STATE_ERROR) {
            /* The firmware only boots once per power cycle: nothing left to do. */
            Ctx->BootFailed = TRUE;
        } else if (Ctx->Status.State < APPLE_DISPEXT_STATE_DPTX_READY) {
            APPLE_TYPEC_DP_STATE_RESPONSE Sink;

            /* Without a display (or with an empty USB-C hub whose HPD is low) the dcpext
             * stays unmapped, as firmware left it, so it does not block SoC sleep. */
            if (++HotplugTick >= 5u) {
                HotplugTick = 0;
                if (DispExtFollowPortLocked(Ctx, &Sink) && Sink.DpConn != 0u &&
                    (Sink.IsDp2Hdmi != 0u || Sink.HpdValid == 0u || Sink.HpdLevel != 0u) &&
                    DispExtNowMs() >= Ctx->NextConnectMs) {
                    BootNow = TRUE;
                }
            }
            if (BootNow) {
                NTSTATUS BootSt;
                BOOLEAN TimerResHeld = DispExtTimerResAcquire(Ctx->Parent);

                BootSt = DispExtBootEngine(Ctx);
                DispExtTimerResRelease(Ctx->Parent, TimerResHeld);

                if (NT_SUCCESS(BootSt)) {
                    Ctx->ConnectRetries = 0u;
                    Ctx->NextConnectMs = 0ULL;
                } else if (Ctx->BootTried ||
                           BootSt == STATUS_NOT_SUPPORTED ||
                           BootSt == STATUS_DEVICE_CONFIGURATION_ERROR) {
                    Ctx->BootFailed = TRUE;
                    Ctx->Status.State = APPLE_DISPEXT_STATE_ERROR;
                } else {
                    DispExtRetryLater(Ctx);
                }
                DbgPrintEx(DPFLTR_IHVDRIVER_ID,
                           NT_SUCCESS(BootSt) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                           "AppleDisplayExt: port %u: dcpext%u boot 0x%08x step %u error %d\n",
                           Ctx->PortIndex, Ctx->SlotIndex, BootSt, Ctx->Status.LastStep, Ctx->Status.LastError);
                if (NT_SUCCESS(BootSt)) {
                    /* Connect the sink immediately instead of waiting another 50 ms hotplug tick. */
                    HotplugTick = 0u;
                    DispExtHotplugLocked(Ctx);
                } else if (Ctx->CoprocPa != 0u) {
                    DispExtPublishHwTelemetry(Ctx);
                }
            }
        } else {
            DispExtPumpDrainAll(Ctx);
            DispExtDrainAvAudioRx(Ctx);

            /* Hotplug poll: 50 ms (5 x 10 ms) */
            if (++HotplugTick >= 5u) {
                HotplugTick = 0;
                DispExtHotplugLocked(Ctx);
            }
            if (Ctx->AvAudioTerminating) {
                DispExtAvAudioTerminateLocked(Ctx);
            }
            if (Ctx->AvAudioNeedsProbe && Ctx->Status.State == APPLE_DISPEXT_STATE_STREAMING &&
                DispExtNowMs() >= Ctx->AvAudioNextProbeMs) {
                DispExtAvAudioProbeElementsLocked(Ctx);
            }
        }

        RtlZeroMemory(&NotifyCaps, sizeof(NotifyCaps));
        if (Ctx->AvAudioNeedsNotifyUnplug) {
            Ctx->AvAudioNeedsNotifyUnplug = FALSE;
            NotifyUnplug = TRUE;
        }
        if (Ctx->AvAudioNeedsNotifyPlug) {
            Ctx->AvAudioNeedsNotifyPlug = FALSE;
            NotifyPlug = TRUE;
            NotifyCaps = Ctx->AvCaps;
        }
        if (Ctx->AvAudioTelemetryDirty && DispExtNowMs() >= Ctx->AvAudioNextTelemetryMs) {
            Ctx->AvAudioTelemetryDirty = FALSE;
            Ctx->AvAudioNextTelemetryMs = DispExtNowMs() + 1000ULL;
            PublishTelemetry = TRUE;
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);

        /* Always fire callbacks outside Ctx->Lock to avoid lock inversion. */
        if (NotifyUnplug) {
            DispExtAvAudioSendNotification(Ctx, FALSE, NULL);
        }
        if (NotifyPlug) {
            DispExtAvAudioSendNotification(Ctx, TRUE, &NotifyCaps);
            PublishTelemetry = TRUE;
        }
        if (PublishTelemetry) {
            DispExtPublishHwTelemetry(Ctx);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* -------------------------------------------------------------------------
 * IOCTL Dispatch
 * ------------------------------------------------------------------------- */

static VOID DispExtEvtFileCreate(
    _In_ WDFDEVICE Device, _In_ WDFREQUEST Request, _In_ WDFFILEOBJECT FileObject)
{
    PUNICODE_STRING Name = WdfFileObjectGetFileName(FileObject);
    NTSTATUS Status = STATUS_SUCCESS;
    LONG Port = -1;

    UNREFERENCED_PARAMETER(Device);
    if (Name != NULL && Name->Length != 0u) {
        if (Name->Length == 2u * sizeof(WCHAR) && Name->Buffer[0] == L'\\' &&
            Name->Buffer[1] >= L'0' && Name->Buffer[1] < L'0' + (LONG)DISPEXT_PORT_COUNT) {
            Port = Name->Buffer[1] - L'0';
        } else {
            Status = STATUS_OBJECT_NAME_NOT_FOUND;
        }
    }
    DispExtGetFile(FileObject)->Port = Port;
    WdfRequestComplete(Request, Status);
}

static PDISPEXT_CONTEXT DispExtPortEngine(_In_ PDISPEXT_DEVICE Dev, _In_ uint32_t Port)
{
    return &Dev->Engine[DispExtSelectSlotForPort(Dev, Port)];
}

/* A handle for a port sees its engine only while the engine serves that port. */
static BOOLEAN DispExtServesPort(_In_ const DISPEXT_CONTEXT *Ctx, _In_ LONG FilePort)
{
    return FilePort < 0 || ReadULongAcquire((volatile ULONG *)&Ctx->PortIndex) == (ULONG)FilePort;
}

static BOOLEAN DispExtStreaming(_In_ const DISPEXT_CONTEXT *Ctx, _In_ LONG FilePort)
{
    return DispExtServesPort(Ctx, FilePort) &&
           ReadAcquire((volatile LONG *)&Ctx->Stopping) == 0 &&
           ReadULongAcquire((volatile ULONG *)&Ctx->Status.State) == APPLE_DISPEXT_STATE_STREAMING;
}

/* Engine for a handle without a port: the selected one if it has a display, else any that has. */
static PDISPEXT_CONTEXT DispExtActiveEngine(_In_ PDISPEXT_DEVICE Dev)
{
    LONG Preferred = ReadAcquire(&Dev->PreferredPort);
    LONG Slot = ReadAcquire(&Dev->ActiveSlot);
    LONG i;

    if (Preferred >= 0) {
        LONG PreferredSlot = (LONG)DispExtSelectSlotForPort(Dev, (uint32_t)Preferred);

        if (DispExtStreaming(&Dev->Engine[PreferredSlot], Preferred) ||
            !DispExtStreaming(&Dev->Engine[Slot], -1)) {
            Slot = PreferredSlot;
        }
    }
    for (i = 0; i < (LONG)DISPEXT_ENGINE_COUNT && !DispExtStreaming(&Dev->Engine[Slot], -1); i++) {
        if (DispExtStreaming(&Dev->Engine[i], -1)) {
            Slot = i;
        }
    }
    InterlockedExchange(&Dev->ActiveSlot, Slot);
    return &Dev->Engine[Slot];
}

static VOID DispExtEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    WDFDEVICE Device = WdfIoQueueGetDevice(Queue);
    PDISPEXT_DEVICE Dev = DispExtGetDevice(Device);
    WDFFILEOBJECT File = WdfRequestGetFileObject(Request);
    LONG FilePort = (File != NULL) ? DispExtGetFile(File)->Port : -1;
    PDISPEXT_CONTEXT Ctx = (FilePort >= 0) ? DispExtPortEngine(Dev, (uint32_t)FilePort)
                                           : DispExtActiveEngine(Dev);
    NTSTATUS Status = STATUS_SUCCESS;
    size_t BytesReturned = 0;

    if (IoControlCode != IOCTL_APPLE_DISPEXT_GET_STATUS &&
        IoControlCode != IOCTL_APPLE_DISPEXT_WAIT_EVENT &&
        InterlockedCompareExchange(&Ctx->Stopping, 0, 0) != 0) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_POWERED_OFF, 0);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPLE_DISPEXT_GET_STATUS: {
        APPLE_DISPEXT_STATUS *OutStatus = NULL;
        if (OutputBufferLength < sizeof(APPLE_DISPEXT_STATUS)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPLE_DISPEXT_STATUS), (PVOID *)&OutStatus, NULL);
        if (!NT_SUCCESS(Status)) break;

        /* Lock-free snapshot so telemetry never blocks on bringup */
        if (DispExtServesPort(Ctx, FilePort)) {
            RtlCopyMemory(OutStatus, &Ctx->Status, sizeof(APPLE_DISPEXT_STATUS));
        } else {
            RtlZeroMemory(OutStatus, sizeof(APPLE_DISPEXT_STATUS));
            OutStatus->Version = 1u;
            OutStatus->PortIndex = (uint32_t)FilePort;
            OutStatus->State = APPLE_DISPEXT_STATE_INIT;
        }
        BytesReturned = sizeof(APPLE_DISPEXT_STATUS);
        break;
    }

    case IOCTL_APPLE_DISPEXT_TEST_PATTERN: {
        uint32_t Variant = 0;
        uint32_t *InVar = NULL;
        if (InputBufferLength >= sizeof(uint32_t) &&
            NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(uint32_t), (PVOID *)&InVar, NULL))) {
            Variant = *InVar;
        }
        {
            LARGE_INTEGER LockTmo;
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                Status = STATUS_DEVICE_BUSY;
                break;
            }
        }
        if (!DispExtStreaming(Ctx, FilePort)) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            uint32_t Back = (Ctx->FrontFb + 1u) % DISPEXT_FB_COUNT;
            Ctx->LayerFmt        = 0u;
            Ctx->LayerColorspace = 0u;
            Ctx->LayerEotf       = 0u;
            Ctx->UseSetSurface   = 0u;
            DispExtDrawTestPattern(
                Ctx->Fb[Back].CpuVa, Ctx->Status.ActiveWidth, Ctx->Status.ActiveHeight,
                Ctx->Status.ActiveStride, Variant);
            Status = DispExtSwapBuffer(Ctx, Back);
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        break;
    }

    case IOCTL_APPLE_DISPEXT_PRESENT_FRAME: {
        APPLE_DISPEXT_PRESENT_REQ *ReqHdr = NULL;
        uint8_t *PixelBuf = NULL;
        size_t PixelLen = 0;

        if (InputBufferLength < sizeof(APPLE_DISPEXT_PRESENT_REQ)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(APPLE_DISPEXT_PRESENT_REQ), (PVOID *)&ReqHdr, NULL);
        if (!NT_SUCCESS(Status)) break;

        if ((ReqHdr->Flags & APPLE_DISPEXT_PRESENT_FLAG_BLANK) != 0u) {
            if (!DispExtStreaming(Ctx, FilePort)) {
                Status = STATUS_DEVICE_NOT_READY;
                break;
            }
            {
            LARGE_INTEGER LockTmo;
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                Status = STATUS_DEVICE_BUSY;
                break;
            }
        }
            if (!DispExtStreaming(Ctx, FilePort)) {
                Status = STATUS_DEVICE_NOT_READY;
            } else {
                uint32_t Back = 0u;
                Status = DispExtWaitBackBufferRetiredLocked(Ctx, &Back);
                if (Status == STATUS_DEVICE_BUSY) {
                    break; /* Lock already released on busy timeout */
                }
                if (NT_SUCCESS(Status)) {
                    uint32_t y, x;
                    uint32_t W = Ctx->Status.ActiveWidth;
                    uint32_t H = Ctx->Status.ActiveHeight;
                    uint32_t Stride = Ctx->Status.ActiveStride;
                    if (!Ctx->Fb[Back].Mapped || Ctx->Fb[Back].CpuVa == NULL ||
                        W == 0u || H == 0u || (uint64_t)W * 4u > (uint64_t)Stride ||
                        (uint64_t)H * (uint64_t)Stride > (uint64_t)Ctx->Fb[Back].Size) {
                        Status = STATUS_DEVICE_NOT_READY;
                    } else {
                        uint32_t BlankPx = (Ctx->LayerFmt == ASI_DCP_FMT_W30R)
                            ? 0xC0000000u : 0xFF000000u;
                        for (y = 0; y < H; y++) {
                            uint32_t *Row = (uint32_t *)(Ctx->Fb[Back].CpuVa + (size_t)y * Stride);
                            for (x = 0; x < W; x++) Row[x] = BlankPx;
                        }
                        DispExtDrainWriteCombine();
                        Status = DispExtSwapBuffer(Ctx, Back);
                    }
                }
            }
            KeReleaseMutex(&Ctx->Lock, FALSE);
            break;
        }

        if (!DispExtStreaming(Ctx, FilePort)) {
            Status = STATUS_DEVICE_NOT_READY;
            break;
        }
        Status = WdfRequestRetrieveOutputBuffer(Request, 4u, (PVOID *)&PixelBuf, &PixelLen);
        if (!NT_SUCCESS(Status)) break;

        {
            LARGE_INTEGER LockTmo;
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                Status = STATUS_DEVICE_BUSY;
                break;
            }
        }
        if (!DispExtStreaming(Ctx, FilePort)) {
            Status = STATUS_DEVICE_NOT_READY;
        } else if (ReqHdr->Width == 0u || ReqHdr->Height == 0u ||
                   Ctx->Status.ActiveWidth == 0u || Ctx->Status.ActiveHeight == 0u) {
            Status = STATUS_INVALID_PARAMETER;
        } else {
            uint32_t Back = 0u;
            Status = DispExtWaitBackBufferRetiredLocked(Ctx, &Back);
            if (Status == STATUS_DEVICE_BUSY) {
                break; /* Lock already released on busy timeout */
            }
            if (NT_SUCCESS(Status)) {
                uint32_t ActiveW = Ctx->Status.ActiveWidth;
                uint32_t ActiveH = Ctx->Status.ActiveHeight;
                uint32_t CopyW = (ReqHdr->Width < ActiveW) ? ReqHdr->Width : ActiveW;
                uint32_t CopyH = (ReqHdr->Height < ActiveH) ? ReqHdr->Height : ActiveH;
                uint64_t SrcPitch64 = ReqHdr->Pitch ? (uint64_t)ReqHdr->Pitch : ((uint64_t)ReqHdr->Width * 4ull);
                uint32_t DstStride = Ctx->Status.ActiveStride;
                uint64_t RowBytes64 = (uint64_t)CopyW * 4ull;
                uint64_t ActiveRowBytes64 = (uint64_t)ActiveW * 4ull;
                uint64_t NeededSrc = (uint64_t)(CopyH - 1u) * SrcPitch64 + RowBytes64;
                uint64_t NeededDst = (uint64_t)ActiveH * (uint64_t)DstStride;
                uint8_t *Dst = Ctx->Fb[Back].CpuVa;
                uint32_t y;

                if (Dst == NULL || !Ctx->Fb[Back].Mapped ||
                    SrcPitch64 < RowBytes64 || ActiveRowBytes64 > (uint64_t)DstStride ||
                    NeededDst > (uint64_t)Ctx->Fb[Back].Size ||
                    NeededSrc > (uint64_t)PixelLen) {
                    Status = STATUS_INVALID_BUFFER_SIZE;
                } else {
                    size_t SrcPitch = (size_t)SrcPitch64;
                    size_t RowBytes = (size_t)RowBytes64;
                    if (CopyW == ActiveW && CopyH == ActiveH &&
                        SrcPitch == (size_t)DstStride && RowBytes == (size_t)DstStride) {
                        RtlCopyMemory(Dst, PixelBuf, (size_t)NeededDst);
                    } else {
                        for (y = 0; y < CopyH; y++) {
                            uint8_t *DstRow = Dst + (size_t)y * DstStride;
                            RtlCopyMemory(DstRow, PixelBuf + (size_t)y * SrcPitch, RowBytes);
                            if (CopyW < ActiveW) {
                                RtlZeroMemory(DstRow + RowBytes, (size_t)(ActiveW - CopyW) * 4u);
                            }
                        }
                        for (y = CopyH; y < ActiveH; y++) {
                            RtlZeroMemory(Dst + (size_t)y * DstStride, (size_t)ActiveW * 4u);
                        }
                    }
                    DispExtDrainWriteCombine();
                    Status = DispExtSwapBuffer(Ctx, Back);
                }
            }
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        break;
    }

    case IOCTL_APPLE_DISPEXT_SET_MODE: {
        APPLE_DISPEXT_SET_MODE_REQ *ModeReq = NULL;
        if (InputBufferLength < sizeof(APPLE_DISPEXT_SET_MODE_REQ)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(APPLE_DISPEXT_SET_MODE_REQ), (PVOID *)&ModeReq, NULL);
        if (!NT_SUCCESS(Status)) break;

        {
            LARGE_INTEGER LockTmo;
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                Status = STATUS_DEVICE_BUSY;
                break;
            }
        }
        if (!DispExtStreaming(Ctx, FilePort)) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            uint32_t i, j, BestIdx = 0xFFFFFFFFu, BestDiff = 0xFFFFFFFFu;
            uint32_t BestRawDiff = 0xFFFFFFFFu;
            BOOLEAN BestSynthetic = TRUE;
            BOOLEAN BestShadowed = TRUE;
            for (i = 0; i < Ctx->TimingModeCount && i < APPLE_DISPEXT_MAX_MODES; i++) {
                uint32_t mw = Ctx->Status.Modes[i].Width;
                uint32_t mh = Ctx->Status.Modes[i].Height;
                uint32_t rawFps = Ctx->Status.Modes[i].FpsInt;
                uint32_t mf = rawFps + ((Ctx->Status.Modes[i].FpsFrac >= 32768u) ? 1u : 0u);
                uint32_t stride = ((mw * 4u) + 63u) & ~63u;
                BOOLEAN Synthetic =
                    ((Ctx->RawTimingModes[i][DISPEXT_TIMING_FLAGS] & DISPEXT_TIMING_SYNTHETIC) != 0u);
                BOOLEAN Shadowed = FALSE;
                if (!Ctx->Status.Modes[i].Valid) continue;
                if (mw != ModeReq->Width || mh != ModeReq->Height) continue;
                if ((uint64_t)stride * (uint64_t)mh > DISPEXT_FB_SIZE) continue;
                for (j = 0; j < i; j++) {
                    if (!Ctx->Status.Modes[j].Valid) continue;
                    if (Ctx->Status.Modes[j].Width == mw &&
                        Ctx->Status.Modes[j].Height == mh &&
                        Ctx->Status.Modes[j].FpsInt == Ctx->Status.Modes[i].FpsInt &&
                        Ctx->Status.Modes[j].FpsFrac == Ctx->Status.Modes[i].FpsFrac) {
                        Shadowed = TRUE;
                        break;
                    }
                }
                uint32_t diff = (mf >= ModeReq->FpsInt) ? (mf - ModeReq->FpsInt) : (ModeReq->FpsInt - mf);
                uint32_t rawDiff = (rawFps >= ModeReq->FpsInt) ? (rawFps - ModeReq->FpsInt) : (ModeReq->FpsInt - rawFps);
                BOOLEAN Better = FALSE;
                if (BestIdx == 0xFFFFFFFFu) {
                    Better = TRUE;
                } else if (Synthetic != BestSynthetic) {
                    Better = !Synthetic;
                } else if (diff != BestDiff) {
                    Better = (diff < BestDiff);
                } else if (Shadowed != BestShadowed) {
                    Better = !Shadowed;
                } else if (rawDiff < BestRawDiff) {
                    Better = TRUE;
                }
                if (Better) {
                    BestSynthetic = Synthetic;
                    BestShadowed = Shadowed;
                    BestDiff = diff;
                    BestRawDiff = rawDiff;
                    BestIdx = i;
                }
            }
            if (BestIdx == 0xFFFFFFFFu) {
                Status = STATUS_NOT_SUPPORTED;
            } else if (BestIdx == Ctx->ActiveTimingIdx) {
                Ctx->LastCommittedPort   = Ctx->PortIndex;
                Ctx->LastCommittedWidth  = Ctx->Status.ActiveWidth;
                Ctx->LastCommittedHeight = Ctx->Status.ActiveHeight;
                Ctx->LastCommittedFps    = Ctx->Status.ActiveFps;
            } else {
                uint8_t Req[128];
                size_t ReqLen = asi_dcp_ib_set_mode_pack(
                    Ctx->RawTimingModes[BestIdx],
                    Ctx->RawColorModes[Ctx->ActiveColorIdx],
                    Req);
                int rc;
                BOOLEAN TimerResHeld = DispExtTimerResAcquire(Ctx->Parent);
                rc = DispExtIbootCmd(Ctx, ASI_DCP_IB_OP_SET_MODE, Req, ReqLen, NULL, 0u, NULL, TRUE);
                if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
                    DispExtTimerResRelease(Ctx->Parent, TimerResHeld);
                    Ctx->Status.LastError = rc;
                    Status = STATUS_IO_DEVICE_ERROR;
                } else {
                    APPLE_TYPEC_DP_STATE_REQUEST SReq;
                    APPLE_TYPEC_DP_STATE_RESPONSE SResp;
                    uint32_t Back = (Ctx->FrontFb + 1u) % DISPEXT_FB_COUNT;
                    Ctx->ActiveTimingIdx     = BestIdx;
                    Ctx->Status.ActiveWidth  = Ctx->Status.Modes[BestIdx].Width;
                    Ctx->Status.ActiveHeight = Ctx->Status.Modes[BestIdx].Height;
                    Ctx->Status.ActiveFps    = Ctx->Status.Modes[BestIdx].FpsInt +
                                               ((Ctx->Status.Modes[BestIdx].FpsFrac >= 32768u) ? 1u : 0u);
                    Ctx->Status.ActiveStride = ((Ctx->Status.ActiveWidth * 4u) + 63u) & ~63u;
                    Ctx->LastCommittedPort   = Ctx->PortIndex;
                    Ctx->LastCommittedWidth  = Ctx->Status.ActiveWidth;
                    Ctx->LastCommittedHeight = Ctx->Status.ActiveHeight;
                    Ctx->LastCommittedFps    = Ctx->Status.ActiveFps;
                    /* Pump EP 0x2a callbacks triggered by SET_MODE so link/xbar settles before swap */
                    DispExtPumpWaitQuiet(Ctx, 40ULL, 10ULL);
                    DispExtTimerResRelease(Ctx->Parent, TimerResHeld);
                    RtlZeroMemory(&SReq, sizeof(SReq));
                    RtlZeroMemory(&SResp, sizeof(SResp));
                    SReq.PortIndex = Ctx->PortIndex;
                    {
                        BOOLEAN StatusOk = FALSE;
                        BOOLEAN SinkConnected = DispExtIsPortSinkConnected(Ctx->PortIndex, &StatusOk);
                        if ((!StatusOk || SinkConnected) &&
                            NT_SUCCESS(DispExtCallTypeCIoctl(
                                IOCTL_APPLE_TYPEC_DP_GET_STATE, &SReq, sizeof(SReq), &SResp, sizeof(SResp))) &&
                            SResp.DpConn != 0u && SResp.IsTunneled == 0u &&
                            (SResp.LinkRateMbps == 0u || SResp.XbarLinkUp == 0u)) {
                            APPLE_TYPEC_DP_RATE_REQUEST RReq;
                            RtlZeroMemory(&RReq, sizeof(RReq));
                            RReq.PortIndex = Ctx->PortIndex;
                            RReq.LinkRateMbps = Ctx->LinkRateMbps ? Ctx->LinkRateMbps : 5400u;
                            RReq.BringXbarUp = 1u;
                            (VOID)DispExtCallTypeCIoctl(IOCTL_APPLE_TYPEC_DP_SET_RATE, &RReq, sizeof(RReq), NULL, 0);
                        }
                    }
                    /* The old frame has the old stride: show black until the next one. */
                    if (Ctx->Fb[Back].CpuVa != NULL &&
                        (uint64_t)Ctx->Status.ActiveHeight * (uint64_t)Ctx->Status.ActiveStride <= Ctx->Fb[Back].Size) {
                        uint32_t y, x;
                        uint32_t BlankPx = (Ctx->LayerFmt == ASI_DCP_FMT_W30R)
                            ? 0xC0000000u : 0xFF000000u;
                        for (y = 0; y < Ctx->Status.ActiveHeight; y++) {
                            uint32_t *Row = (uint32_t *)(Ctx->Fb[Back].CpuVa + (size_t)y * Ctx->Status.ActiveStride);
                            for (x = 0; x < Ctx->Status.ActiveWidth; x++) Row[x] = BlankPx;
                        }
                        DispExtDrainWriteCombine();
                        Status = DispExtSwapBuffer(Ctx, Back);
                    } else {
                        Status = DispExtSwapBuffer(Ctx, Ctx->FrontFb);
                    }
                    if (Ctx->AvAudioAnnounced && Ctx->AvElements.count == 0u) {
                        Ctx->AvAudioNeedsProbe = TRUE;
                        Ctx->AvAudioProbeTries = 0u;
                        Ctx->AvAudioNextProbeMs = DispExtNowMs() + 500ULL;
                    }
                }
            }
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        break;
    }

    case IOCTL_APPLE_DISPEXT_RECONNECT:
        if (!DispExtServesPort(Ctx, FilePort)) {
            Status = STATUS_DEVICE_NOT_READY;
            break;
        }
        KeSetEvent(&Ctx->ReconnectEvent, IO_NO_INCREMENT, FALSE);
        Status = STATUS_SUCCESS;
        break;

    case IOCTL_APPLE_DISPEXT_GET_COLOR_INFO: {
        APPLE_DISPEXT_COLOR_INFO *OutInfo = NULL;
        uint32_t i;
        if (OutputBufferLength < sizeof(APPLE_DISPEXT_COLOR_INFO)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (!DispExtServesPort(Ctx, FilePort)) {
            Status = STATUS_DEVICE_NOT_READY;
            break;
        }
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(APPLE_DISPEXT_COLOR_INFO), (PVOID *)&OutInfo, NULL);
        if (!NT_SUCCESS(Status)) break;
        RtlZeroMemory(OutInfo, sizeof(*OutInfo));
        OutInfo->ActiveColorIdx  = Ctx->ActiveColorIdx;
        OutInfo->ColorModeCount  = Ctx->ColorModeCount;
        OutInfo->LayerFmt        = Ctx->LayerFmt ? Ctx->LayerFmt : ASI_DCP_FMT_BGRA;
        OutInfo->LayerColorspace = Ctx->LayerFmt ? Ctx->LayerColorspace : 2u;
        OutInfo->LayerEotf       = Ctx->LayerEotf ? Ctx->LayerEotf : ASI_DCP_EOTF_GAMMA_SDR;
        OutInfo->UseSetSurface   = Ctx->UseSetSurface;
        for (i = 0; i < Ctx->ColorModeCount && i < 16u; i++) {
            const uint8_t *m = Ctx->RawColorModes[i];
            OutInfo->Modes[i].Valid       = *(const uint32_t *)(m + 0);
            OutInfo->Modes[i].Colorimetry = *(const uint32_t *)(m + 4);
            OutInfo->Modes[i].Eotf        = *(const uint32_t *)(m + 8);
            OutInfo->Modes[i].Encoding    = *(const uint32_t *)(m + 12);
            OutInfo->Modes[i].Bpp         = *(const uint32_t *)(m + 16);
            OutInfo->Modes[i].Pad         = *(const uint32_t *)(m + 20);
        }
        BytesReturned = sizeof(APPLE_DISPEXT_COLOR_INFO);
        break;
    }

    case IOCTL_APPLE_DISPEXT_SET_COLOR_CFG: {
        APPLE_DISPEXT_COLOR_CFG *Cfg = NULL;
        if (InputBufferLength < sizeof(APPLE_DISPEXT_COLOR_CFG)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(APPLE_DISPEXT_COLOR_CFG), (PVOID *)&Cfg, NULL);
        if (!NT_SUCCESS(Status)) break;

        {
            LARGE_INTEGER LockTmo;
            LockTmo.QuadPart = -(5000LL * 10000LL);
            if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
                Status = STATUS_DEVICE_BUSY;
                break;
            }
        }
        if (!DispExtStreaming(Ctx, FilePort)) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            uint32_t OldLayerFmt = Ctx->LayerFmt;
            uint32_t OldLayerColorspace = Ctx->LayerColorspace;
            uint32_t OldLayerEotf = Ctx->LayerEotf;
            uint32_t OldUseSetSurface = Ctx->UseSetSurface;
            uint32_t OldColorIdx = Ctx->ActiveColorIdx;
            BOOLEAN ColorModeChanged = FALSE;

            if (Cfg->LayerFmt != 0u)        Ctx->LayerFmt = Cfg->LayerFmt;
            if (Cfg->LayerColorspace != 0xFFFFFFFFu) {
                if (!Ctx->LayerFmt) Ctx->LayerFmt = ASI_DCP_FMT_BGRA;
                Ctx->LayerColorspace = Cfg->LayerColorspace;
            }
            if (Cfg->LayerEotf != 0u)       Ctx->LayerEotf = Cfg->LayerEotf;
            Ctx->UseSetSurface = Cfg->UseSetSurface;

            if (Cfg->ColorIdx != 0xFFFFFFFFu && Cfg->ColorIdx < Ctx->ColorModeCount &&
                Cfg->ColorIdx != Ctx->ActiveColorIdx) {
                uint8_t Req[128];
                size_t ReqLen = asi_dcp_ib_set_mode_pack(
                    Ctx->RawTimingModes[Ctx->ActiveTimingIdx],
                    Ctx->RawColorModes[Cfg->ColorIdx],
                    Req);
                int rc = DispExtIbootCmd(Ctx, ASI_DCP_IB_OP_SET_MODE, Req, ReqLen, NULL, 0u, NULL, TRUE);
                if (rc != ASI_DCP_IBOOT_RUNTIME_OK) {
                    Ctx->Status.LastError = rc;
                    Status = STATUS_IO_DEVICE_ERROR;
                } else {
                    ULONG Polls;
                    Ctx->ActiveColorIdx = Cfg->ColorIdx;
                    ColorModeChanged = TRUE;
                    for (Polls = 0; Polls < 25u; Polls++) {
                        DispExtPumpOnce(Ctx);
                        DispExtDrainAllRx(Ctx);
                        DispExtSleepMs(2u);
                    }
                }
            }
            if (NT_SUCCESS(Status)) {
                Status = DispExtSwapBuffer(Ctx, Ctx->FrontFb);
            }
            if (!NT_SUCCESS(Status)) {
                /* Roll back atomically so a failed color/format switch never
                 * strands the scanout pipe with an invalid surface tuple. */
                Ctx->LayerFmt = OldLayerFmt;
                Ctx->LayerColorspace = OldLayerColorspace;
                Ctx->LayerEotf = OldLayerEotf;
                Ctx->UseSetSurface = OldUseSetSurface;
                if (ColorModeChanged && OldColorIdx < Ctx->ColorModeCount) {
                    uint8_t Req[128];
                    size_t ReqLen = asi_dcp_ib_set_mode_pack(
                        Ctx->RawTimingModes[Ctx->ActiveTimingIdx],
                        Ctx->RawColorModes[OldColorIdx],
                        Req);
                    if (DispExtIbootCmd(Ctx, ASI_DCP_IB_OP_SET_MODE, Req, ReqLen, NULL, 0u, NULL, TRUE) ==
                        ASI_DCP_IBOOT_RUNTIME_OK) {
                        ULONG Polls;
                        Ctx->ActiveColorIdx = OldColorIdx;
                        for (Polls = 0; Polls < 15u; Polls++) {
                            DispExtPumpOnce(Ctx);
                            DispExtDrainAllRx(Ctx);
                            DispExtSleepMs(2u);
                        }
                        (VOID)DispExtSwapBuffer(Ctx, Ctx->FrontFb);
                    }
                }
            }
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        break;
    }

    case IOCTL_APPLE_DISPEXT_GET_HW_DIAG:
    case IOCTL_APPLE_DISPEXT_SELECT_PORT: {
        uint32_t *InPort = NULL;
        uint32_t Port;
        LARGE_INTEGER LockTmo;

        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(uint32_t), (PVOID *)&InPort, NULL);
        if (!NT_SUCCESS(Status)) break;
        Port = *InPort;
        if (Port >= DISPEXT_PORT_COUNT) {
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        if (IoControlCode == IOCTL_APPLE_DISPEXT_SELECT_PORT) {
            /* Every port stays up; this only picks the one for handles without a port. */
            InterlockedExchange(&Dev->PreferredPort, (LONG)Port);
            (VOID)DispExtActiveEngine(Dev);
            break;
        }
        Ctx = DispExtPortEngine(Dev, Port);
        LockTmo.QuadPart = -(10000LL * 10000LL);
        if (KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, &LockTmo) != STATUS_SUCCESS) {
            Status = STATUS_DEVICE_BUSY;
            break;
        }
        {
            APPLE_DISPEXT_HW_DIAG *OutDiag = NULL;
            /* METHOD_BUFFERED shares one buffer: Port was copied out above. */
            Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*OutDiag), (PVOID *)&OutDiag, NULL);
            if (NT_SUCCESS(Status)) {
                Status = DispExtCollectHwDiagLocked(Ctx, Port, OutDiag);
                if (NT_SUCCESS(Status)) {
                    BytesReturned = sizeof(*OutDiag);
                }
            }
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        break;
    }

    case IOCTL_APPLE_DISPEXT_WAIT_EVENT: {
        APPLE_DISPEXT_WAIT_EVENT_REQ *InReq = NULL;
        APPLE_DISPEXT_WAIT_EVENT_RESP *OutResp = NULL;
        uint32_t LastSeq;
        uint32_t CurSeq;
        uint32_t CurMask;
        KIRQL OldIrql;

        if (InputBufferLength < sizeof(*InReq) || OutputBufferLength < sizeof(*OutResp)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(*InReq), (PVOID *)&InReq, NULL);
        if (!NT_SUCCESS(Status)) break;
        LastSeq = InReq->LastSeq;

        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*OutResp), (PVOID *)&OutResp, NULL);
        if (!NT_SUCCESS(Status)) break;

        if (Dev->EventQueue == NULL) {
            Status = STATUS_INVALID_DEVICE_STATE;
            break;
        }

        KeAcquireSpinLock(&Dev->EventLock, &OldIrql);
        if (InterlockedCompareExchange(&Dev->Unloading, 0, 0) != 0) {
            KeReleaseSpinLock(&Dev->EventLock, OldIrql);
            Status = STATUS_DEVICE_REMOVED;
            break;
        }
        CurSeq = Dev->EventSeq;
        CurMask = DispExtComputeOnlineMask(Dev);
        if (LastSeq == CurSeq) {
            Status = WdfRequestForwardToIoQueue(Request, Dev->EventQueue);
            KeReleaseSpinLock(&Dev->EventLock, OldIrql);
            if (NT_SUCCESS(Status)) {
                return;
            }
            break;
        }
        KeReleaseSpinLock(&Dev->EventLock, OldIrql);

        OutResp->EventSeq = CurSeq;
        OutResp->OnlineMask = CurMask;
        BytesReturned = sizeof(*OutResp);
        Status = STATUS_SUCCESS;
        break;
    }

    default:
        Status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, Status, BytesReturned);
}

/* -------------------------------------------------------------------------
 * WDF Driver / Device Lifecycle
 * ------------------------------------------------------------------------- */

static NTSTATUS DispExtStartWorker(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    HANDLE ThreadHandle = NULL;
    NTSTATUS Status;

    InterlockedExchange(&Ctx->Stopping, 0);
    KeClearEvent(&Ctx->StopEvent);
    KeClearEvent(&Ctx->ReconnectEvent);
    KeSetEvent(&Ctx->WakeEvent, IO_NO_INCREMENT, FALSE);   /* one pass, display on or off */
    Status = PsCreateSystemThread(
        &ThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, DispExtWorkerThreadRoutine, Ctx);
    if (!NT_SUCCESS(Status)) {
        InterlockedExchange(&Ctx->Stopping, 1);
        return Status;
    }
    ObReferenceObjectByHandle(
        ThreadHandle, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&Ctx->WorkerThread, NULL);
    ZwClose(ThreadHandle);
    return STATUS_SUCCESS;
}

static VOID DispExtEndWorkerThread(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
    if (Ctx->WorkerThread != NULL) {
        KeWaitForSingleObject(Ctx->WorkerThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->WorkerThread);
        Ctx->WorkerThread = NULL;
    }
}

/* Only ends the thread: the firmware session and its buffers stay. */
static VOID DispExtStopWorker(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    InterlockedExchange(&Ctx->Stopping, 1);
    DispExtEndWorkerThread(Ctx);
    /* A request or an audio call may still be at the firmware; later ones are refused. */
    KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    KeReleaseMutex(&Ctx->Lock, FALSE);
}

static VOID DispExtUnmapHardware(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    /* Only what this driver mapped: the firmware's session stays as it is. */
    AppleDisplayDartPlatformForget(&Ctx->DcpDart);
    AppleDisplayDartPlatformForget(&Ctx->DispDart);
    if (Ctx->CoprocBase != NULL) {
        MmUnmapIoSpace(Ctx->CoprocBase, Ctx->CoprocSize);
        Ctx->CoprocBase = NULL;
        Ctx->CoprocSize = 0;
    }
    if (Ctx->DcpDartBase != NULL) {
        MmUnmapIoSpace(Ctx->DcpDartBase, Ctx->DcpDartSize);
        Ctx->DcpDartBase = NULL;
        Ctx->DcpDartSize = 0;
    }
    if (Ctx->DispDartBase != NULL) {
        MmUnmapIoSpace(Ctx->DispDartBase, Ctx->DispDartSize);
        Ctx->DispDartBase = NULL;
        Ctx->DispDartSize = 0;
    }
}

/* Does the stream of this DART still use the page table we attached to? */
static BOOLEAN DispExtDartMatchesHardware(_In_ const APPLE_DISPLAY_DART_PLATFORM *Dart)
{
    uint32_t Root = (uint32_t)((uint64_t)Dart->RootPhysical.QuadPart >> 12);
    ULONG TcrOff = Dart->IsT6000 ? 0x100u + Dart->Sid * 4u : 0x1000u + Dart->Sid * 4u;
    ULONG TtbrOff = Dart->IsT6000 ? 0x200u + Dart->Sid * 16u : 0x1400u + Dart->Sid * 4u;
    uint32_t Enable = Dart->IsT6000 ? 0x80u : 0x1u;
    uint32_t Expected = Dart->IsT6000 ? (Root | 0x80000000u) : ((Root & 0x3FFFFFFCu) | 0x1u);

    if (!Dart->Attached || Dart->Registers == NULL || Dart->RootPhysical.QuadPart == 0 ||
        TtbrOff + sizeof(ULONG) > Dart->RegisterLength) {
        return FALSE;
    }
    return (READ_REGISTER_ULONG((volatile ULONG *)(Dart->Registers + TcrOff)) & Enable) != 0u &&
           READ_REGISTER_ULONG((volatile ULONG *)(Dart->Registers + TtbrOff)) == Expected;
}

/* Did the dcpext lose its firmware session in D3? It stays live across Modern Standby. */
static BOOLEAN DispExtIsColdLocked(_In_ const DISPEXT_CONTEXT *Ctx)
{
    if (Ctx->Parent->ParkedForHibernate) {
        return TRUE;
    }
    if (Ctx->CoprocBase == NULL) {
        return FALSE;   /* no display came yet: there is no session to lose */
    }
    return (READ_REGISTER_ULONG((volatile ULONG *)(Ctx->CoprocBase + NTASI_ASC_CPU_CONTROL)) &
            NTASI_ASC_CPU_CONTROL_START) == 0u ||
           !DispExtDartMatchesHardware(&Ctx->DcpDart) ||
           !DispExtDartMatchesHardware(&Ctx->DispDart);
}

/* The buffers of this driver by their place in a record */
static DISPEXT_DMA_BUF *DispExtSessionBuffer(_Inout_ PDISPEXT_CONTEXT Ctx, _In_ uint32_t Index)
{
    switch (Index) {
    case DISPEXT_HANDOVER_DMA_IBOOT_TX: return &Ctx->IbootTxBuf;
    case DISPEXT_HANDOVER_DMA_IBOOT_RX: return &Ctx->IbootRxBuf;
    case DISPEXT_HANDOVER_DMA_DPTX_TX:  return &Ctx->DptxTxBuf;
    case DISPEXT_HANDOVER_DMA_DPTX_RX:  return &Ctx->DptxRxBuf;
    case DISPEXT_HANDOVER_DMA_AUDIO_TX: return &Ctx->AvAudioTxBuf;
    case DISPEXT_HANDOVER_DMA_AUDIO_RX: return &Ctx->AvAudioRxBuf;
    default:                            return &Ctx->Fb[Index - DISPEXT_HANDOVER_DMA_FB];
    }
}

static VOID DispExtDropPages(
    _In_opt_ uint8_t *CpuVa, _In_opt_ void *Cookie, _In_ size_t PageCount, _In_ BOOLEAN Free)
{
    if (Free) {
        DispExtFreeContigPages(CpuVa, (uint64_t *)Cookie, PageCount);
    } else {
        DispExtForgetContigPages((uint64_t *)Cookie, PageCount);
    }
}

static VOID DispExtDropAfk(_Inout_ struct asi_dcp_afk_transport *T, _In_ BOOLEAN Free)
{
    if (T->allocation_active && T->allocation.cpu_address != NULL) {
        DispExtDropPages(T->allocation.cpu_address, T->allocation.cookie, T->allocation.page_count, Free);
    }
    RtlZeroMemory(T, sizeof(*T));
}

/*
 * Forget the session of this slot; the slot and its ports stay. Either the firmware lost power:
 * nothing uses its buffers any more, so they are freed, without touching the page tables of the
 * new boot. The framebuffer pages are kept and mapped again, and the new firmware gets its one
 * boot. Or this driver leaves: the firmware goes on using all of it, and nothing is freed.
 */
static VOID DispExtDropSessionLocked(_Inout_ PDISPEXT_CONTEXT Ctx, _In_ BOOLEAN PowerLost)
{
    struct asi_dcp_iboot_page_allocation *IbootPages[] = {
        Ctx->Iboot.tx.allocation_active ? &Ctx->Iboot.tx.allocation : NULL,
        Ctx->Iboot.rx.allocation_active ? &Ctx->Iboot.rx.allocation : NULL,
    };
    uint32_t i;

    for (i = 0; i < ARRAYSIZE(IbootPages); i++) {
        if (IbootPages[i] != NULL && IbootPages[i]->cpu_address != NULL) {
            DispExtDropPages(IbootPages[i]->cpu_address, IbootPages[i]->cookie,
                             IbootPages[i]->page_count, PowerLost);
        }
    }
    RtlZeroMemory(&Ctx->Iboot, sizeof(Ctx->Iboot));
    for (i = 0; i < ARRAYSIZE(Ctx->AuxAfk); i++) {
        DispExtDropAfk(&Ctx->AuxAfk[i].Afk, PowerLost);
    }
    RtlZeroMemory(&Ctx->AuxAfk, sizeof(Ctx->AuxAfk));
    Ctx->AuxAfkCount = 0u;
    DispExtDropAfk(&Ctx->AfkSystem, PowerLost);
    DispExtDropAfk(&Ctx->AfkIboot, PowerLost);
    DispExtDropAfk(&Ctx->AfkDptxCtrl, PowerLost);
    DispExtDropAfk(&Ctx->AfkDptx, PowerLost);
    DispExtDropAfk(&Ctx->AfkAvAudio, PowerLost);
    for (i = 0; i < ASI_DCP_RTKIT_BUFFER_COUNT; i++) {
        const struct asi_dcp_rtkit_page_allocation *Pages = &Ctx->Rtkit.buffers[i].allocation;

        if (Ctx->Rtkit.buffers[i].allocation_active && Pages->cpu_address != NULL) {
            DispExtDropPages(Pages->cpu_address, Pages->cookie, Pages->page_count, PowerLost);
        }
    }
    if (Ctx->Rtkit.application.allocation_active &&
        Ctx->Rtkit.application.allocation.cpu_address != NULL) {
        DispExtDropPages(Ctx->Rtkit.application.allocation.cpu_address,
                         Ctx->Rtkit.application.allocation.cookie,
                         Ctx->Rtkit.application.allocation.page_count, PowerLost);
    }
    RtlZeroMemory(&Ctx->Rtkit, sizeof(Ctx->Rtkit));
    RtlZeroMemory(&Ctx->Asc, sizeof(Ctx->Asc));
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++) {
        DISPEXT_DMA_BUF *Buf = DispExtSessionBuffer(Ctx, i);

        if (PowerLost && i >= DISPEXT_HANDOVER_DMA_FB) {
            Buf->Mapped = FALSE;
            Buf->Iova = 0u;
            Buf->MappedLength = 0u;
        } else if (PowerLost || !Buf->Mapped) {
            DispExtReleaseBufPages(Buf);
        } else {
            DispExtForgetBufPages(Buf);
        }
    }
    DispExtUnmapHardware(Ctx);
    if (PowerLost) {
        DispExtMarkUsed(Ctx, FALSE);   /* the firmware is as it was found (E2) */
    }

    /* Services: receive counters up to the reply of the last DPTX call */
    RtlZeroMemory(&Ctx->SysRxCount,
                  FIELD_OFFSET(DISPEXT_CONTEXT, SlotIndex) - FIELD_OFFSET(DISPEXT_CONTEXT, SysRxCount));
    RtlZeroMemory(Ctx->RawTimingModes, sizeof(Ctx->RawTimingModes));
    RtlZeroMemory(Ctx->RawColorModes, sizeof(Ctx->RawColorModes));
    Ctx->TimingModeCount = 0u;
    Ctx->ColorModeCount = 0u;
    Ctx->ActiveTimingIdx = 0u;
    Ctx->ActiveColorIdx = 0u;
    RtlZeroMemory(Ctx->FbSupersededUs, sizeof(Ctx->FbSupersededUs));
    Ctx->FrontFb = 0u;
    Ctx->HardwareUsed = FALSE;

    /* DisplayPort audio: the worker tells AppleDpAudio that the sink is gone. */
    {
        BOOLEAN Announced = Ctx->AvAudioAnnounced;

        DispExtFreeAvMessages(Ctx);
        RtlZeroMemory(&Ctx->AvAudioEp,
                      FIELD_OFFSET(DISPEXT_CONTEXT, WorkerThread) - FIELD_OFFSET(DISPEXT_CONTEXT, AvAudioEp));
        Ctx->AvAudioNeedsNotifyUnplug = Announced;
    }

    Ctx->LinkAsserted = FALSE;
    Ctx->HpdSeen = FALSE;
    Ctx->LinkConnGen = 0u;
    Ctx->ConnectRetries = 0u;
    Ctx->NextConnectMs = 0ULL;
    Ctx->DpSinceMs = 0ULL;
    Ctx->HpdLowSinceMs = 0ULL;
    Ctx->BootTried = FALSE;
    Ctx->BootFailed = FALSE;
    RtlZeroMemory(&Ctx->Status, sizeof(Ctx->Status));
    Ctx->Status.Version = 1u;
    Ctx->Status.PortIndex = Ctx->PortIndex;
    Ctx->Status.State = APPLE_DISPEXT_STATE_INIT;
}

/* -------------------------------------------------------------------------
 * Driver update: the session of the running firmware goes from driver to
 * driver (E1-E17 in AppleDisplayExtHandoverCore.h)
 * ------------------------------------------------------------------------- */

C_ASSERT(DISPEXT_HANDOVER_AUX_MAX <= DISPEXT_MAX_AUX_AFK);
C_ASSERT(DISPEXT_FB_COUNT == DISPEXT_HANDOVER_FB_MAX);
C_ASSERT(sizeof(((PDISPEXT_CONTEXT)0)->AvAudioWireName) <=
         sizeof(((struct dispext_handover_services *)0)->audio_wire_name));

static VOID DispExtDescribeSlot(_In_ const DISPEXT_CONTEXT *Ctx, _Out_ struct dispext_handover_slot *Slot)
{
    BOOLEAN DcpIsT6000 = (Ctx->DcpDartKind == DispExtDartT6000);
    BOOLEAN DispIsT6000 = (Ctx->DispDartKind == DispExtDartT6000);

    RtlZeroMemory(Slot, sizeof(*Slot));
    Slot->slot = Ctx->SlotIndex;
    Slot->dart_types = (DcpIsT6000 ? 1u : 0u) | (DispIsT6000 ? 2u : 0u);
    Slot->sid[DISPEXT_HANDOVER_DCP] = Ctx->DcpDartSid;
    Slot->sid[DISPEXT_HANDOVER_DISP] = Ctx->DispDartSid;
    Slot->coproc_pa = Ctx->CoprocPa;
    Slot->dart_pa[DISPEXT_HANDOVER_DCP] = Ctx->DcpDartPa;
    Slot->dart_pa[DISPEXT_HANDOVER_DISP] = Ctx->DispDartPa;
}

/* No message of the audio service is half received or waits to be sent (E12). */
static BOOLEAN DispExtAvAudioIdle(_In_ const DISPEXT_CONTEXT *Ctx)
{
    return Ctx->AvRxMsg.received == 0u && Ctx->AvOpenQueued == 0u && Ctx->AvReplyLen == 0u &&
           !Ctx->AvAudioTerminating;
}

/* The session as the record sees it. AfkOps outlives Session. */
static VOID DispExtDescribeSession(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ const struct asi_dcp_afk_transport_ops *AfkOps,
    _Out_ struct dispext_handover_session *Session)
{
    struct dispext_handover_services *Sv = &Session->services;
    uint32_t i;

    RtlZeroMemory(Session, sizeof(*Session));
    Session->dart[DISPEXT_HANDOVER_DCP] = &Ctx->DcpDart.Runtime;
    Session->dart[DISPEXT_HANDOVER_DISP] = &Ctx->DispDart.Runtime;
    Session->rtkit = &Ctx->Rtkit;
    Session->afk[DISPEXT_HANDOVER_AFK_SYSTEM] = &Ctx->AfkSystem;
    Session->afk[DISPEXT_HANDOVER_AFK_IBOOT] = &Ctx->AfkIboot;
    Session->afk[DISPEXT_HANDOVER_AFK_DPTX_CTRL] = &Ctx->AfkDptxCtrl;
    Session->afk[DISPEXT_HANDOVER_AFK_DPTX] = &Ctx->AfkDptx;
    Session->afk[DISPEXT_HANDOVER_AFK_AUDIO] = &Ctx->AfkAvAudio;
    for (i = 0; i < DISPEXT_HANDOVER_AUX_MAX; i++) {
        Session->afk[DISPEXT_HANDOVER_AFK_AUX + i] = &Ctx->AuxAfk[i].Afk;
        Sv->aux_seq[i] = Ctx->AuxAfk[i].Seq;
    }
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++) {
        const DISPEXT_DMA_BUF *Buf = DispExtSessionBuffer(Ctx, i);

        Session->dma[i].expected = (i >= DISPEXT_HANDOVER_DMA_FB) ? DISPEXT_FB_SIZE
                                   : (i >= DISPEXT_HANDOVER_DMA_AUDIO_TX) ? DISPEXT_AV_BUF_SIZE
                                                                          : DISPEXT_OOL_BUF_SIZE;
        if (Buf->Mapped) {
            Session->dma[i].range.iova = Buf->Iova;
            Session->dma[i].range.length = Buf->MappedLength;
        }
    }
    Session->afk_ops = AfkOps;
    Session->afk_opaque = Ctx;

    Sv->port_index = Ctx->PortIndex;
    Sv->aux_count = Ctx->AuxAfkCount;
    Sv->system_seq = Ctx->SysSeq;
    Sv->ctrl_seq = Ctx->CtrlSeq;
    Sv->iboot_channel = Ctx->IbootChannel;
    Sv->iboot_seq = Ctx->IbootSeq;
    Sv->iboot_announced = Ctx->IbootAnnounced ? 1u : 0u;
    Sv->iboot_wire_v2 = Ctx->IbootWireV2 ? 1u : 0u;
    Sv->iboot_cmd_id = Ctx->IbootCmdId;
    Sv->dptx_channel = Ctx->DptxChannel;
    Sv->dptx_seq = Ctx->DptxSeq;
    Sv->dptx_ep = Ctx->DptxEp;
    Sv->dptx_announced = Ctx->DptxAnnounced ? 1u : 0u;
    Sv->dptx_wire_v2 = Ctx->DptxWireV2 ? 1u : 0u;
    Sv->dptx_cmd_id = Ctx->DptxCmdId;
    Sv->audio_channel = Ctx->AvAudioChannel;
    Sv->audio_tag = Ctx->AvAudioTagCounter;
    Sv->audio_announces = Ctx->AvAudioAnnounceCount;
    Sv->audio_seq = Ctx->AvAudioSeq;
    Sv->audio_ep = Ctx->AvAudioEp;
    Sv->audio_ep_started = Ctx->AvAudioEpStarted ? 1u : 0u;
    Sv->audio_announced = Ctx->AvAudioAnnounced ? 1u : 0u;
    Sv->audio_wire_v2 = Ctx->AvAudioWireV2 ? 1u : 0u;
    Sv->audio_inline = Ctx->AvAudioInline ? 1u : 0u;
    Sv->audio_use_cookie = Ctx->AvAudioUseCookie ? 1u : 0u;
    Sv->audio_broken = (Ctx->AvAudioTxBroken || !DispExtAvAudioIdle(Ctx)) ? 1u : 0u;
    Sv->audio_cmd_id = Ctx->AvAudioCmdId;
    RtlCopyMemory(Sv->audio_wire_name, Ctx->AvAudioWireName, sizeof(Ctx->AvAudioWireName));
}

/* The other way round, for a session that was loaded */
static VOID DispExtAdoptSession(
    _Inout_ PDISPEXT_CONTEXT Ctx, _In_ const struct dispext_handover_session *Session)
{
    const struct dispext_handover_services *Sv = &Session->services;
    uint32_t i;

    for (i = 0; i < DISPEXT_HANDOVER_AUX_MAX; i++) {
        Ctx->AuxAfk[i].Endpoint = Ctx->AuxAfk[i].Afk.afk.endpoint;
        Ctx->AuxAfk[i].Seq = Sv->aux_seq[i];
    }
    for (i = 0; i < DISPEXT_HANDOVER_DMAS; i++) {
        const struct dispext_handover_dma *From = &Session->dma[i];
        DISPEXT_DMA_BUF *Buf = DispExtSessionBuffer(Ctx, i);

        if (From->range.length != 0u) {
            Buf->CpuVa = From->mapping.cpu_address;
            Buf->PhysPages = (uint64_t *)From->mapping.cookie;
            Buf->PageCount = From->mapping.page_count;
            Buf->Size = From->mapping.size;
            Buf->Iova = From->range.iova;
            Buf->MappedLength = From->range.length;
            Buf->Mapped = TRUE;
        }
    }

    if (Sv->port_index < DISPEXT_PORT_COUNT && (Ctx->PortMask & (1u << Sv->port_index)) != 0u) {
        Ctx->PortIndex = Sv->port_index;
        Ctx->Status.PortIndex = Sv->port_index;
    }
    Ctx->AuxAfkCount = Sv->aux_count;
    Ctx->SysSeq = Sv->system_seq;
    Ctx->CtrlSeq = Sv->ctrl_seq;
    Ctx->IbootChannel = Sv->iboot_channel;
    Ctx->IbootSeq = Sv->iboot_seq;
    Ctx->IbootAnnounced = Sv->iboot_announced != 0u;
    Ctx->IbootWireV2 = Sv->iboot_wire_v2 != 0u;
    Ctx->IbootCmdId = Sv->iboot_cmd_id;
    Ctx->DptxChannel = Sv->dptx_channel;
    Ctx->DptxSeq = Sv->dptx_seq;
    Ctx->DptxEp = Sv->dptx_ep;
    Ctx->DptxAnnounced = Sv->dptx_announced != 0u;
    Ctx->DptxWireV2 = Sv->dptx_wire_v2 != 0u;
    Ctx->DptxCmdId = Sv->dptx_cmd_id;
    Ctx->AvAudioChannel = Sv->audio_channel;
    Ctx->AvAudioTagCounter = Sv->audio_tag;
    Ctx->AvAudioAnnounceCount = Sv->audio_announces;
    Ctx->AvAudioSeq = Sv->audio_seq;
    Ctx->AvAudioEp = Sv->audio_ep;
    Ctx->AvAudioEpStarted = Sv->audio_ep_started != 0u;
    Ctx->AvAudioAnnounced = Sv->audio_announced != 0u;
    Ctx->AvAudioWireV2 = Sv->audio_wire_v2 != 0u;
    Ctx->AvAudioInline = Sv->audio_inline != 0u;
    Ctx->AvAudioUseCookie = Sv->audio_use_cookie != 0u;
    Ctx->AvAudioTxBroken = Sv->audio_broken != 0u;
    Ctx->AvAudioCmdId = Sv->audio_cmd_id;
    RtlCopyMemory(Ctx->AvAudioWireName, Sv->audio_wire_name, sizeof(Ctx->AvAudioWireName));
}

/* Is the firmware this driver booted in a state to be handed over (E14, E15)? */
static BOOLEAN DispExtCanHandOverLocked(_In_ const DISPEXT_CONTEXT *Ctx)
{
    return !Ctx->BootFailed && Ctx->Status.State >= APPLE_DISPEXT_STATE_DPTX_READY &&
           Ctx->Status.State != APPLE_DISPEXT_STATE_ERROR && !Ctx->Rtkit.rtkit.crashed &&
           Ctx->DcpDart.Runtime.faulted == 0u && Ctx->DispDart.Runtime.faulted == 0u &&
           Ctx->AuxAfkCount <= DISPEXT_HANDOVER_AUX_MAX &&
           /* The first message format keeps calls and buffers of its own (AppleDcpIbootRuntimeCore). */
           !(Ctx->IbootAnnounced && !Ctx->IbootWireV2) && !Ctx->Iboot.service_ready;
}

/* The record of the session as it is now. NULL: the next driver could not take it. */
static struct dispext_handover_record *DispExtMakeRecordLocked(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    const struct asi_dcp_afk_transport_ops AfkOps = DispExtAfkOps();
    struct dispext_handover_session Session;
    struct dispext_handover_record *Record;
    struct dispext_handover_slot Slot;

    if (!DispExtCanHandOverLocked(Ctx)) {
        return NULL;
    }
    Record = (struct dispext_handover_record *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*Record), DISPEXT_TAG);
    if (Record != NULL) {
        DispExtDescribeSlot(Ctx, &Slot);
        DispExtDescribeSession(Ctx, &AfkOps, &Session);
        if (!dispext_handover_save(Record, &Slot, &Session)) {
            ExFreePoolWithTag(Record, DISPEXT_TAG);
            Record = NULL;
        }
    }
    return Record;
}

/* The last thing this driver does with the firmware. The worker has ended. */
static BOOLEAN DispExtSaveSessionLocked(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    struct dispext_handover_record *Record;
    DISPEXT_HANDOVER_NAMES Names;
    BOOLEAN Saved = FALSE;
    uint32_t Polls;
    WDFKEY Key;

    if (!DispExtCanHandOverLocked(Ctx)) {
        return FALSE;
    }
    if (Ctx->LinkAsserted || Ctx->Status.State != APPLE_DISPEXT_STATE_DPTX_READY) {
        DispExtTeardownLink(Ctx);   /* E13 */
    }
    /* What is under way comes to its end; the rest waits in the rings (E9). */
    for (Polls = 0; Polls < 100u; Polls++) {
        DispExtPumpOnce(Ctx);
        DispExtDrainAllRx(Ctx);
        DispExtDrainAvAudioRx(Ctx);
        if (Ctx->AvAudioTerminating) {
            DispExtAvAudioTerminateLocked(Ctx);
        }
        if (DispExtAvAudioIdle(Ctx)) {
            break;
        }
        DispExtSleepMs(1u);
    }
    Record = DispExtMakeRecordLocked(Ctx);
    if (Record == NULL) {
        return FALSE;
    }
    Key = DispExtHandoverKey();
    if (Key != NULL) {
        DispExtHandoverNames(Ctx->SlotIndex, &Names);
        Saved = NT_SUCCESS(WdfRegistryAssignValue(
            Key, &Names.Record, REG_BINARY, (ULONG)sizeof(*Record), Record));
        if (!Saved) {
            (VOID)WdfRegistryRemoveValue(Key, &Names.Record);
        }
        WdfRegistryClose(Key);
    }
    ExFreePoolWithTag(Record, DISPEXT_TAG);
    return Saved;
}

/*
 * This driver leaves the slot. The worker ends first, but requests to the
 * firmware still work until the session is saved: taking the link down needs
 * their answers. From then on every request is refused (E10).
 */
static VOID DispExtLeaveEngine(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    BOOLEAN NotifyUnplug;

    DispExtEndWorkerThread(Ctx);
    KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    if (InterlockedCompareExchange(&Ctx->Stopping, 0, 0) == 0) {
        if (Ctx->BootTried && !DispExtSaveSessionLocked(Ctx)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplayExt: dcpext%u cannot be handed over, the next driver needs a restart\n",
                       Ctx->SlotIndex);
        }
        InterlockedExchange(&Ctx->Stopping, 1);
    }
    NotifyUnplug = Ctx->AvAudioNeedsNotifyUnplug;
    Ctx->AvAudioNeedsNotifyUnplug = FALSE;
    KeReleaseMutex(&Ctx->Lock, FALSE);
    if (NotifyUnplug) {
        DispExtAvAudioSendNotification(Ctx, FALSE, NULL);
    }
}

static VOID DispExtStopEngine(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    DispExtLeaveEngine(Ctx);   /* after a failed start; otherwise D0Exit did it */
    KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    if (!Ctx->BootTried) {
        /* The firmware never saw our tables: take them out again. */
        (VOID)AppleDisplayDartPlatformRelease(&Ctx->DcpDart);
        (VOID)AppleDisplayDartPlatformRelease(&Ctx->DispDart);
    }
    DispExtDropSessionLocked(Ctx, FALSE);
    KeReleaseMutex(&Ctx->Lock, FALSE);
}

static int DispExtHandoverAdoptTable(void *Opaque, uint32_t Dart, size_t Window)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;

    return NT_SUCCESS(AppleDisplayDartPlatformAdoptTable(
               Dart == DISPEXT_HANDOVER_DISP ? &Ctx->DispDart : &Ctx->DcpDart, Window)) ? 0 : -1;
}

static int DispExtHandoverMap(
    void *Opaque, uint32_t Dart, const struct dispext_handover_range *Range,
    bool WriteCombined, struct dispext_handover_mapping *Mapping)
{
    PDISPEXT_CONTEXT Ctx = (PDISPEXT_CONTEXT)Opaque;
    uint64_t *PhysPages = NULL;

    if (DispExtMapAdoptedPages(
            Dart == DISPEXT_HANDOVER_DISP ? &Ctx->DispDart.Runtime : &Ctx->DcpDart.Runtime,
            Range->iova, Range->length, WriteCombined ? MmWriteCombined : MmNonCached,
            &Mapping->cpu_address, &PhysPages) != 0) {
        return -1;
    }
    Mapping->size = (size_t)Range->length;
    Mapping->physical_pages = PhysPages;
    Mapping->page_count = (size_t)(Range->length / DISPEXT_DART_PAGE_SIZE);
    Mapping->cookie = PhysPages;
    return 0;
}

static void DispExtHandoverUnmap(void *Opaque, struct dispext_handover_mapping *Mapping)
{
    UNREFERENCED_PARAMETER(Opaque);
    DispExtForgetContigPages((uint64_t *)Mapping->cookie, Mapping->page_count);
}

/* Is the slot powered? Only reads: a slot without power runs no firmware, and stays off. */
static NTSTATUS DispExtReadPower(_In_ const DISPEXT_CONTEXT *Ctx, _Out_ BOOLEAN *On)
{
    uint32_t i;

    *On = TRUE;
    for (i = 0u; i < Ctx->PmgrPsCount && i < APPLE_ADT_PMGR_MAX_CHAIN; i++) {
        PHYSICAL_ADDRESS Pa;
        PUCHAR Page;
        ULONG Val;

        if (Ctx->PmgrPsPas[i] == 0ULL) {
            continue;
        }
        Pa.QuadPart = (LONGLONG)(Ctx->PmgrPsPas[i] & ~0xFFFULL);
        Page = (PUCHAR)MmMapIoSpaceEx(Pa, 0x1000u, PAGE_READONLY | PAGE_NOCACHE);
        if (Page == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Val = READ_REGISTER_ULONG((volatile ULONG *)(Page + (Ctx->PmgrPsPas[i] & 0xFFFULL)));
        MmUnmapIoSpace(Page, 0x1000u);
        /* Asked to be on, and not off: the hardware may gate the clock of an idle slot. */
        if ((Val & 0xFu) != 0xFu || (Val & 0xF0u) == 0u) {
            *On = FALSE;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_SUCCESS;
}

/* Steps 1 and 2: compare the record with the hardware. Writes nothing. */
static enum dispext_handover_result DispExtPlanTakeover(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_opt_ const struct dispext_handover_record *Record,
    _In_ ULONG Length,
    _Inout_ struct dispext_handover_session *Session)
{
    enum dispext_handover_result Found = DISPEXT_HANDOVER_NO_RECORD;
    enum dispext_handover_result Result;
    struct dispext_handover_slot Slot;
    BOOLEAN Started = FALSE;
    BOOLEAN On;

    if (!NT_SUCCESS(DispExtResolveHardware(Ctx)) || !NT_SUCCESS(DispExtReadPower(Ctx, &On))) {
        return DISPEXT_HANDOVER_FAILED;
    }
    if (On) {
        if (!NT_SUCCESS(DispExtMapRegisters(Ctx))) {
            return DISPEXT_HANDOVER_FAILED;
        }
        Started = (READ_REGISTER_ULONG((volatile ULONG *)(Ctx->CoprocBase + NTASI_ASC_CPU_CONTROL)) &
                   NTASI_ASC_CPU_CONTROL_START) != 0u;
    }
    if (Record != NULL) {
        DispExtDescribeSlot(Ctx, &Slot);
        Found = dispext_handover_check(Record, Length, &Slot);
    }
    if (Started) {
        BOOLEAN DcpIsT6000 = (Ctx->DcpDartKind == DispExtDartT6000);
        BOOLEAN DispIsT6000 = (Ctx->DispDartKind == DispExtDartT6000);

        if ((Ctx->DcpDartKind != DispExtDartT8110 && !DcpIsT6000) ||
            (Ctx->DispDartKind != DispExtDartT8110 && !DispIsT6000)) {
            return DISPEXT_HANDOVER_FAILED;
        }
        /* A DART that refuses has no runtime, and the plan sees that. */
        if (NT_SUCCESS(DispExtAttachDart(&Ctx->DcpDart, DcpIsT6000,
                                         Ctx->DcpDartBase, Ctx->DcpDartSize, Ctx->DcpDartSid)) &&
            DcpIsT6000 && Found == DISPEXT_HANDOVER_TAKE) {
            (VOID)AppleDisplayDartPlatformInitHandoff(
                &Ctx->DcpDart, Record->dart[DISPEXT_HANDOVER_DCP].iova_base, APPLE_DISPLAY_DART_IOVA_LENGTH);
        }
        if (NT_SUCCESS(DispExtAttachDart(&Ctx->DispDart, DispIsT6000,
                                         Ctx->DispDartBase, Ctx->DispDartSize, Ctx->DispDartSid)) &&
            DispIsT6000 && Found == DISPEXT_HANDOVER_TAKE) {
            (VOID)AppleDisplayDartPlatformInitHandoff(
                &Ctx->DispDart, Record->dart[DISPEXT_HANDOVER_DISP].iova_base, APPLE_DISPLAY_DART_IOVA_LENGTH);
        }
    }
    Result = dispext_handover_plan(Found == DISPEXT_HANDOVER_TAKE ? Record : NULL, Session, Started);
    return (Result == DISPEXT_HANDOVER_NO_RECORD) ? Found : Result;
}

/* Step 3: this driver goes on with the session. */
static BOOLEAN DispExtLoadSession(
    _Inout_ PDISPEXT_CONTEXT Ctx,
    _In_ const struct dispext_handover_record *Record,
    _Inout_ struct dispext_handover_session *Session)
{
    const struct dispext_handover_ops Ops = {
        Ctx, DispExtHandoverAdoptTable, DispExtHandoverMap, DispExtHandoverUnmap
    };

    if (DispExtInitRtkit(Ctx) != 0 || !dispext_handover_load(Record, Session, &Ops)) {
        return FALSE;
    }
    DispExtAdoptSession(Ctx, Session);
    return DispExtInitIboot(Ctx) == 0 && (!Ctx->AvAudioEpStarted || DispExtAllocAvMessages(Ctx));
}

/*
 * The start of this driver, before the workers. A slot no driver used since the
 * machine started is not touched (E2). Otherwise its firmware is either taken
 * over from the driver before, or fresh and gets its boot when a display comes.
 * If neither works, Windows is told that the update needs a restart.
 */
static NTSTATUS DispExtTakeOverEngine(_Inout_ PDISPEXT_CONTEXT Ctx)
{
    const struct asi_dcp_afk_transport_ops AfkOps = DispExtAfkOps();
    enum dispext_handover_result Result = DISPEXT_HANDOVER_FAILED;
    struct dispext_handover_record *Record;
    struct dispext_handover_session Session;
    DISPEXT_HANDOVER_NAMES Names;
    WDFKEY Key = DispExtHandoverKey();
    BOOLEAN Have = FALSE;
    NTSTATUS Status;
    ULONG Used = 0u;
    ULONG Length = 0u;
    ULONG Type = 0u;

    if (Key == NULL) {
        return STATUS_SUCCESS;   /* as if there were no such scheme */
    }
    DispExtHandoverNames(Ctx->SlotIndex, &Names);
    if (!NT_SUCCESS(WdfRegistryQueryULong(Key, &Names.Used, &Used))) {
        Used = 0u;
    }
    Record = (struct dispext_handover_record *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*Record), DISPEXT_TAG);
    if (Record != NULL) {
        Status = WdfRegistryQueryValue(Key, &Names.Record, (ULONG)sizeof(*Record), Record, &Length, &Type);
        Have = NT_SUCCESS(Status) || Status == STATUS_BUFFER_OVERFLOW;
        if (!NT_SUCCESS(Status) || Type != REG_BINARY) {
            Length = 0u;   /* E5 */
        }
    }
    if (Used == 0u && !Have) {
        if (Record != NULL) {
            ExFreePoolWithTag(Record, DISPEXT_TAG);
        }
        WdfRegistryClose(Key);
        return STATUS_SUCCESS;
    }

    KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
    DispExtDescribeSession(Ctx, &AfkOps, &Session);
    if (Record != NULL) {
        Result = DispExtPlanTakeover(Ctx, Have ? Record : NULL, Length, &Session);
    }
    /* A record is used once: it goes before the session does (E4). */
    if (Have && (Result == DISPEXT_HANDOVER_TAKE || Result == DISPEXT_HANDOVER_BOOT) &&
        !NT_SUCCESS(WdfRegistryRemoveValue(Key, &Names.Record)) && Result == DISPEXT_HANDOVER_TAKE) {
        Result = DISPEXT_HANDOVER_KEPT;
    }
    if (Result == DISPEXT_HANDOVER_TAKE && !DispExtLoadSession(Ctx, Record, &Session)) {
        Result = DISPEXT_HANDOVER_FAILED;
        /* Nothing was written to the firmware's memory: the next start may try again (E16). */
        (VOID)WdfRegistryAssignValue(Key, &Names.Record, REG_BINARY, (ULONG)sizeof(*Record), Record);
    }
    if (Result == DISPEXT_HANDOVER_TAKE) {
        Ctx->BootTried = TRUE;
        Ctx->HardwareUsed = TRUE;
        InterlockedExchange(&Ctx->Stopping, 0);
        DispExtPublishEndpoints(Ctx);
        Ctx->Status.LastStep = STEP_DISCOVER_SERVICES;
        Ctx->Status.State = APPLE_DISPEXT_STATE_DPTX_READY;
    } else {
        DispExtDropSessionLocked(Ctx, FALSE);
        if (Result == DISPEXT_HANDOVER_BOOT) {
            (VOID)WdfRegistryRemoveValue(Key, &Names.Used);
        }
    }
    KeReleaseMutex(&Ctx->Lock, FALSE);

    (VOID)WdfRegistryAssignULong(Key, &Names.Result, (ULONG)Result);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID,
               Result <= DISPEXT_HANDOVER_TAKE ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
               "AppleDisplayExt: dcpext%u handover: result %u\n", Ctx->SlotIndex, (ULONG)Result);
    if (Record != NULL) {
        ExFreePoolWithTag(Record, DISPEXT_TAG);
    }
    WdfRegistryClose(Key);
    return Result <= DISPEXT_HANDOVER_TAKE ? STATUS_SUCCESS : STATUS_PNP_REBOOT_REQUIRED;
}

/*
 * May Windows take the running device away, to install a new package for
 * example? Yes, unless the next driver could not go on with a slot: a record is
 * made for each and thrown away. Then this driver stays at work, and the
 * installer asks for a restart. Restart, shutdown and sleep do not ask.
 */
static NTSTATUS DispExtEvtDeviceQueryGoAway(_In_ WDFDEVICE Device)
{
    PDISPEXT_DEVICE Dev = DispExtGetDevice(Device);
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG i;

    for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
        PDISPEXT_CONTEXT Ctx = &Dev->Engine[i];

        KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);   /* waits for a boot under way */
        if (Ctx->BootTried) {
            struct dispext_handover_record *Record = DispExtMakeRecordLocked(Ctx);

            if (Record == NULL) {
                Status = STATUS_DEVICE_BUSY;
            } else {
                ExFreePoolWithTag(Record, DISPEXT_TAG);
            }
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
    }
    return Status;
}

static NTSTATUS DispExtEvtDeviceD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PDISPEXT_DEVICE Dev = DispExtGetDevice(Device);
    ULONG i;

    if (TargetState == WdfPowerDeviceD3Final) {
        for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
            if (Dev->Engine[i].PortMask != 0u) {
                DispExtLeaveEngine(&Dev->Engine[i]);
            }
        }
        return STATUS_SUCCESS;
    }
    if (TargetState != WdfPowerDeviceD3) {
        return STATUS_SUCCESS;
    }
    for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
        if (Dev->Engine[i].PortMask != 0u) {
            DispExtStopWorker(&Dev->Engine[i]);
        }
    }
    DispExtNotifyEvent(Dev);
    /* A shutdown with Fast Startup comes back from a hibernation image too. */
    Dev->ParkedForHibernate = (WdfDeviceGetSystemPowerAction(Device) == PowerActionHibernate ||
                               WdfDeviceGetSystemPowerAction(Device) == PowerActionShutdownOff);
    Dev->ParkedForSleep = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS DispExtEvtDeviceD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PDISPEXT_DEVICE Dev = DispExtGetDevice(Device);
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG i;

    UNREFERENCED_PARAMETER(PreviousState);
    if (!Dev->ParkedForSleep) {
        return STATUS_SUCCESS;   /* PrepareHardware started the workers */
    }
    for (i = 0; i < DISPEXT_ENGINE_COUNT && NT_SUCCESS(Status); i++) {
        PDISPEXT_CONTEXT Ctx = &Dev->Engine[i];

        if (Ctx->PortMask == 0u) {
            continue;
        }
        KeWaitForSingleObject(&Ctx->Lock, Executive, KernelMode, FALSE, NULL);
        if (DispExtIsColdLocked(Ctx)) {
            DispExtDropSessionLocked(Ctx, TRUE);
        }
        KeReleaseMutex(&Ctx->Lock, FALSE);
        Status = DispExtStartWorker(Ctx);
    }
    Dev->ParkedForSleep = FALSE;
    Dev->ParkedForHibernate = FALSE;
    return Status;
}

static VOID DispExtInitEngine(_In_ PDISPEXT_DEVICE Dev, _In_ uint32_t Slot)
{
    PDISPEXT_CONTEXT Ctx = &Dev->Engine[Slot];

    Ctx->Parent = Dev;
    Ctx->Device = Dev->Device;
    KeInitializeMutex(&Ctx->Lock, 0u);
    KeInitializeEvent(&Ctx->StopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Ctx->ReconnectEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Ctx->WakeEvent, SynchronizationEvent, FALSE);
    Ctx->SlotIndex = Slot;
    Ctx->PortIndex = Slot;
    Ctx->LinkRateEnum = ASI_DCPDPTX_LINK_RATE_HBR2;
    Ctx->LinkRateMbps = 5400u;
    Ctx->MaxLanes = 2u;
    Ctx->ActiveLanes = 2u;
    Ctx->Status.Version = 1u;
    Ctx->Status.PortIndex = Slot;
    AppleSocSleepMemberInit(&Ctx->SleepMember, APPLE_SOC_ROLE_COUNT);   /* D8: no role yet */
}

/* Give every USB-C port to the engine of its dcpext slot. */
static VOID DispExtRoutePorts(_Inout_ PDISPEXT_DEVICE Dev)
{
    uint32_t i;

    DispExtEnsureAdtScanned(Dev);
    for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
        Dev->Engine[i].PortMask = 0u;
    }
    if (DispExtAdtUsableSlotCount(&Dev->Adt) == 0u) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleDisplayExt: no usable dcpext slots in live ADT "
                   "(chip=0x%04x rawSlots=%u); failing closed\n",
                   Dev->Adt.ChipId, Dev->Adt.ValidSlotCount);
        return;
    }
    for (i = 0; i < DISPEXT_PORT_COUNT; i++) {
        PDISPEXT_CONTEXT Ctx = DispExtPortEngine(Dev, i);

        if (Ctx->PortMask == 0u) {
            Ctx->PortIndex = i;
            Ctx->Status.PortIndex = i;
        }
        Ctx->PortMask |= 1u << i;
    }
}

static NTSTATUS DispExtEvtDevicePrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PDISPEXT_DEVICE Dev = DispExtGetDevice(Device);
    ULONG ResCount;
    ULONG i;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    if (Dev->EventQueue != NULL) {
        WdfIoQueueStart(Dev->EventQueue);
    }
    {
        KIRQL OldIrql;
        KeAcquireSpinLock(&Dev->EventLock, &OldIrql);
        InterlockedExchange(&Dev->Unloading, 0);
        KeReleaseSpinLock(&Dev->EventLock, OldIrql);
    }
    KeWaitForSingleObject(&Dev->TimerResLock, Executive, KernelMode, FALSE, NULL);
    Dev->TimerResDisabled = FALSE;
    KeReleaseMutex(&Dev->TimerResLock, FALSE);
    if (Dev->DefaultQueue != NULL) {
        WdfIoQueueStart(Dev->DefaultQueue);
    }
    Dev->PnpMemCount = 0u;
    ResCount = (ResourcesTranslated != NULL) ? WdfCmResourceListGetCount(ResourcesTranslated) : 0u;
    for (i = 0; i < ResCount && Dev->PnpMemCount < ARRAYSIZE(Dev->PnpMemPa); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (Desc != NULL && Desc->Type == CmResourceTypeMemory && Desc->u.Memory.Length != 0u) {
            Dev->PnpMemPa[Dev->PnpMemCount]  = Desc->u.Memory.Start;
            Dev->PnpMemLen[Dev->PnpMemCount] = Desc->u.Memory.Length;
            Dev->PnpMemCount++;
        }
    }

    DispExtRoutePorts(Dev);

    if (Dev->DisplayStateHandle == NULL &&
        !NT_SUCCESS(PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(Device), &kDispExtGuidConsoleDisplayState,
            DispExtDisplayStateCallback, Dev, &Dev->DisplayStateHandle))) {
        Dev->DisplayStateHandle = NULL;
    }

    if (Dev->AvCallbackObj == NULL) {
        UNICODE_STRING CbName;
        OBJECT_ATTRIBUTES Oa;
        RtlInitUnicodeString(&CbName, AURORA_DCP_AV_AUDIO_CALLBACK_NAME);
        InitializeObjectAttributes(&Oa, &CbName, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        if (NT_SUCCESS(ExCreateCallback(&Dev->AvCallbackObj, &Oa, TRUE, TRUE))) {
            Dev->AvCallbackReg = ExRegisterCallback(Dev->AvCallbackObj, DispExtAvAudioCallback, Dev);
        }
    }
    if (Dev->TypecCallbackObj == NULL) {
        UNICODE_STRING CbName;
        OBJECT_ATTRIBUTES Oa;
        RtlInitUnicodeString(&CbName, APPLE_TYPEC_DP_CALLBACK_NAME);
        InitializeObjectAttributes(&Oa, &CbName, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        if (NT_SUCCESS(ExCreateCallback(&Dev->TypecCallbackObj, &Oa, TRUE, TRUE))) {
            Dev->TypecCallbackReg = ExRegisterCallback(Dev->TypecCallbackObj, DispExtTypecDpCallback, Dev);
        }
    }

    for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
        if (Dev->Engine[i].PortMask != 0u) {
            NTSTATUS Status = DispExtTakeOverEngine(&Dev->Engine[i]);

            if (!NT_SUCCESS(Status)) {
                return Status;   /* ReleaseHardware leaves the slots already taken over as they were */
            }
        }
    }

    DispExtSleepOpen(Dev);

    for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
        NTSTATUS Status;

        if (Dev->Engine[i].PortMask == 0u) {
            continue;
        }
        Status = DispExtStartWorker(&Dev->Engine[i]);
        if (!NT_SUCCESS(Status)) {
            return Status;   /* ReleaseHardware stops the engines already started */
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DispExtEvtDeviceReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PDISPEXT_DEVICE Dev = DispExtGetDevice(Device);
    ULONG i;

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (Dev->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(Dev->DisplayStateHandle);
        Dev->DisplayStateHandle = NULL;
    }
    if (Dev->TypecCallbackReg != NULL) {
        ExUnregisterCallback(Dev->TypecCallbackReg);
        Dev->TypecCallbackReg = NULL;
    }
    if (Dev->AvCallbackReg != NULL) {
        ExUnregisterCallback(Dev->AvCallbackReg);
        Dev->AvCallbackReg = NULL;
    }
    {
        KIRQL OldIrql;
        KeAcquireSpinLock(&Dev->EventLock, &OldIrql);
        InterlockedExchange(&Dev->Unloading, 1);
        KeReleaseSpinLock(&Dev->EventLock, OldIrql);
    }
    DispExtNotifyEvent(Dev);
    if (Dev->EventQueue != NULL) {
        WdfIoQueuePurgeSynchronously(Dev->EventQueue);
    }
    for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
        DispExtLeaveEngine(&Dev->Engine[i]);
    }
    if (Dev->DefaultQueue != NULL) {
        WdfIoQueuePurgeSynchronously(Dev->DefaultQueue);
    }
    KeWaitForSingleObject(&Dev->TimerResLock, Executive, KernelMode, FALSE, NULL);
    Dev->TimerResDisabled = TRUE;
    if (Dev->HiResRefCount > 0) {
        Dev->HiResRefCount = 0;
        (VOID)ExSetTimerResolution(0u, FALSE);
    }
    KeReleaseMutex(&Dev->TimerResLock, FALSE);
    for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
        DispExtStopEngine(&Dev->Engine[i]);
    }
    DispExtSleepClose(Dev);
    Dev->ParkedForSleep = FALSE;
    if (Dev->TypecCallbackObj != NULL) {
        ObDereferenceObject(Dev->TypecCallbackObj);
        Dev->TypecCallbackObj = NULL;
    }
    if (Dev->AvCallbackObj != NULL) {
        ObDereferenceObject(Dev->AvCallbackObj);
        Dev->AvCallbackObj = NULL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DispExtEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_PNPPOWER_EVENT_CALLBACKS PnpCallbacks;
    WDF_IO_QUEUE_CONFIG QueueConfig;
    WDFDEVICE Device;
    PDISPEXT_DEVICE Dev;
    WDF_FILEOBJECT_CONFIG FileConfig;
    ULONG i;
    DECLARE_CONST_UNICODE_STRING(NtName, APPLE_DISPEXT_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(DosName, APPLE_DISPEXT_DOS_DEVICE_NAME);
    /* SYSTEM, administrators, and LOCAL SERVICE, where AppleDisplayExtIdd runs */
    DECLARE_CONST_UNICODE_STRING(Sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;LS)");
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);

    Status = WdfDeviceInitAssignName(DeviceInit, &NtName);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WdfDeviceInitSetDeviceClass(DeviceInit, &kDispExtSystemClassGuid);
    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, TRUE);
    Status = WdfDeviceInitAssignSDDLString(DeviceInit, &Sddl);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
    PnpCallbacks.EvtDevicePrepareHardware = DispExtEvtDevicePrepareHardware;
    PnpCallbacks.EvtDeviceReleaseHardware = DispExtEvtDeviceReleaseHardware;
    PnpCallbacks.EvtDeviceD0Entry = DispExtEvtDeviceD0Entry;
    PnpCallbacks.EvtDeviceD0Exit = DispExtEvtDeviceD0Exit;
    PnpCallbacks.EvtDeviceQueryStop = DispExtEvtDeviceQueryGoAway;
    PnpCallbacks.EvtDeviceQueryRemove = DispExtEvtDeviceQueryGoAway;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

    WDF_FILEOBJECT_CONFIG_INIT(&FileConfig, DispExtEvtFileCreate, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, DISPEXT_FILE);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &FileConfig, &Attr);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, DISPEXT_DEVICE);
    Status = WdfDeviceCreate(&DeviceInit, &Attr, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Status = WdfDeviceCreateSymbolicLink(Device, &DosName);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Dev = DispExtGetDevice(Device);
    RtlZeroMemory(Dev, sizeof(*Dev));
    Dev->Device = Device;
    Dev->PreferredPort = -1;
    KeInitializeSpinLock(&Dev->EventLock);
    KeInitializeMutex(&Dev->TimerResLock, 0);
    Dev->EventSeq = 1u;
    for (i = 0; i < DISPEXT_ENGINE_COUNT; i++) {
        DispExtInitEngine(Dev, i);
    }

    {
        WDF_IO_QUEUE_CONFIG EventQueueConfig;
        WDF_IO_QUEUE_CONFIG_INIT(&EventQueueConfig, WdfIoQueueDispatchManual);
        EventQueueConfig.PowerManaged = WdfFalse;
        Status = WdfIoQueueCreate(Device, &EventQueueConfig, WDF_NO_OBJECT_ATTRIBUTES, &Dev->EventQueue);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueConfig, WdfIoQueueDispatchParallel);
    QueueConfig.PowerManaged = WdfFalse;   /* a present in flight must not hold up D0Exit */
    QueueConfig.EvtIoDeviceControl = DispExtEvtIoDeviceControl;
    Status = WdfIoQueueCreate(Device, &QueueConfig, WDF_NO_OBJECT_ATTRIBUTES, &Dev->DefaultQueue);
    return Status;
}

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&Config, DispExtEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE);
}
