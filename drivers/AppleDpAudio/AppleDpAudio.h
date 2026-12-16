/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DP_AUDIO_H
#define ASI_APPLE_DP_AUDIO_H

#include <ntddk.h>
#include <wdf.h>
#include <acx.h>

#include "AppleDpAdmacCore.h"
#include "AppleDcpExtBridge.h"
#include "AppleDcpAvAudioCore.h"

#define DP_AUDIO_POOL_TAG           'uApD' /* 'DpAu' */
#define DP_AUDIO_MAX_PORTS          2u
#define DP_AUDIO_ISOC_DART_SID      30u
#define DP_AUDIO_DART_PAGE_SIZE     16384u /* 16 KiB Apple T8110 DART page */
#define DP_AUDIO_DART_MAX_PA        0x3FFFFFFFFFFLL /* 42-bit output addresses */
#define DP_AUDIO_RING_IOVA_BASE     UINT64_C(0x00100000)

/* T8110 DART registers (16 KiB pages, 36-bit 2-level L1->L2 walk).
 * Matches Linux drivers/iommu/apple-dart.c and Glass AppleDartT8110DomainCore.h. */
#define DART_T8110_PARAMS1           0x0000u
#define DART_T8110_PARAMS2           0x0004u
#define DART_T8110_TLB_OP            0x0080u
#define DART_T8110_TLB_OP_FLUSH_SID  (UINT32_C(1) << 8)
#define DART_T8110_TLB_OP_BUSY       (UINT32_C(1) << 31)
#define DART_T8110_STREAM_ENABLE     0x0c00u
#define DART_T8110_TCR(sid)          (0x1000u + (sid) * 4u)
#define DART_T8110_TCR_TXEN          UINT32_C(0x00000001)
#define DART_T8110_TTBR(sid)         (0x1400u + (sid) * 4u)
#define DART_T8110_TTBR_VALID        UINT32_C(0x00000001)
#define DART_T8110_TTBR_PA_SHIFT     14u
#define DART_T8110_TTBR_FIELD_SHIFT  2u
#define DART_T8110_PTE_VALID         UINT64_C(1)
#define DART_T8110_PTE_PA_SHIFT      14u
#define DART_T8110_PTE_OFFSET_SHIFT  10u
#define DART_T8110_PTE_SP_END_FULL   (UINT64_C(0xfff) << 40)

typedef struct _DP_AUDIO_DART_RING {
    PVOID            RingRawVa;
    PVOID            RingVa;
    PHYSICAL_ADDRESS RingPa;
    ULONG            RingBytes;
    PVOID            L1RawVa;
    PVOID            L1Va;
    PHYSICAL_ADDRESS L1Pa;
    PVOID            L2RawVa;
    PVOID            L2Va;
    PHYSICAL_ADDRESS L2Pa;
    UINT64           IovaBase;
    BOOLEAN          Mapped;
} DP_AUDIO_DART_RING, *PDP_AUDIO_DART_RING;

/* The DMA plays its own non-cached ring; the client's packets are ordinary memory.
 * Each finished DMA period copies the client's next chunk this many periods ahead,
 * so a client that runs late is heard as silence, never as a stale period. */
#define DP_AUDIO_DMA_PERIODS        8u
#define DP_AUDIO_LEAD_PERIODS       3u
#define DP_AUDIO_CHUNK_MIN_BYTES    1920u /* 5 ms at 48 kHz */
#define DP_AUDIO_CLIENT_FRAME_BYTES 8u    /* stereo, 24 valid bits in 32 */
#define DP_AUDIO_MAX_RESTARTS       8u

/* A sink needs this long after it connects before its first link holds. */
#define DP_AUDIO_SINK_SETTLE_MS     1500u
/* The service can refuse while the display wakes; it is back within a second. */
#define DP_AUDIO_LINK_RETRIES       10u
#define DP_AUDIO_LINK_RETRY_MS      100u

/* The client's side of a stream. Guarded by the port's HwLock. */
typedef struct _DP_AUDIO_RENDER {
    PMDL      Mdl;
    PUCHAR    Va;
    ULONG     PacketCount;
    ULONG     PacketSize;
    ULONG     ChunkBytes;
    ULONGLONG CopiedBytes;    /* the client's clock; only moves forward */
    ULONGLONG LastQpc;        /* when CopiedBytes last moved */
    ULONG     LastClientPacket;
    BOOLEAN   ClientPacketValid;
    BOOLEAN   EosValid;
    ULONG     EosPacket;
    ULONG     EosLength;
    ULONG     UnderrunChunks;
} DP_AUDIO_RENDER, *PDP_AUDIO_RENDER;

struct _DP_AUDIO_DEVICE;

typedef struct _DP_AUDIO_PORT {
    struct _DP_AUDIO_DEVICE *Device;
    ULONG                    PortIndex; /* 0 = front (dcpext0), 1 = rear (dcpext1) */
    BOOLEAN                  Present;

    /* MMIO mappings (order matches AuraDcpExtAcpiPublisher.c:
     * admac, isoc-dart, ced, ssw, pmgr) */
    volatile UINT32 *AdmacVa;
    ULONG            AdmacLen;
    volatile UINT32 *DartVa;
    ULONG            DartLen;
    volatile UINT32 *CedVa;
    ULONG            CedLen;
    volatile UINT32 *SswVa;
    ULONG            SswLen;
    volatile UINT32 *PmgrVa;
    ULONG            PmgrLen;

    WDFINTERRUPT     Interrupt;
    WDFSPINLOCK      HwLock;
    WDFWAITLOCK      StreamLock;

    struct dp_admac_state AdmacState;
    DP_AUDIO_DART_RING    Ring;
    AURORA_DPAU_PORT_TUNABLES Tunables;
    BOOLEAN               HasTunables;

    /* Live sink + stream state */
    volatile LONG    SinkConnected;
    ULONG            SampleRate;
    ULONG            Channels;
    ULONG            SampleBits;
    ULONG            PeriodBytes;
    ULONGLONG        PeriodsCompleted;
    ULONGLONG        SinkConnectMs;
    DP_AUDIO_RENDER  Render;
    volatile LONG    PendingCause;  /* acknowledged in the ISR, handled in the DPC */
    BOOLEAN          Powered;
    BOOLEAN          LinkOpen;
    BOOLEAN          LinkPrepared;
    BOOLEAN          LinkStarted;

    /* Telemetry (device registry key, Port<N>...) */
    ULONG            Starts;
    ULONG            StartStatus;
    ULONG            Restarts;
    ULONG            DmaErrors;
    ULONG            LastErrorCause;

    /* ACX 1.1 objects */
    ACXCIRCUIT       Circuit;
    ACXPIN           HostPin;
    ACXPIN           BridgePin;
    ACXJACK          Jack;
    ACXSTREAM        ActiveStream;
} DP_AUDIO_PORT, *PDP_AUDIO_PORT;

typedef struct _DP_AUDIO_DEVICE {
    WDFDEVICE        WdfDevice;
    BOOLEAN          HardwareReady;
    BOOLEAN          CircuitsCreated;
    PCALLBACK_OBJECT AvCallbackObj;
    PVOID            AvCallbackReg;
    DP_AUDIO_PORT    Ports[DP_AUDIO_MAX_PORTS];
} DP_AUDIO_DEVICE, *PDP_AUDIO_DEVICE;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DP_AUDIO_DEVICE, DpAudioGetContext)

/* Hardware + bridge helpers implemented in AppleDpAudio.c */
NTSTATUS DpAudioPortConfigureRing(PDP_AUDIO_PORT Port, ULONG PeriodBytes);
VOID     DpAudioPortReleaseRing(PDP_AUDIO_PORT Port);
NTSTATUS DpAudioPortStartStream(PDP_AUDIO_PORT Port, ULONG SampleRate,
                                ULONG Channels, ULONG SampleBits);
VOID     DpAudioPortStopStream(PDP_AUDIO_PORT Port);
VOID     DpAudioPortUpdateJackState(PDP_AUDIO_PORT Port, BOOLEAN Connected);

/* ACX 1.1 helpers implemented in AppleDpAcx.c */
/* One DMA period finished: copy the client's next chunk. HwLock held, DISPATCH_LEVEL.
 * Returns TRUE when that completed a client packet, and which one. */
BOOLEAN  DpAudioRenderPeriodLocked(PDP_AUDIO_PORT Port, ULONGLONG Qpc, ULONG *CompletedPacket);
NTSTATUS DpAudioAcxInitializeDevice(WDFDEVICE Device);
NTSTATUS DpAudioAcxCreateCircuits(PDP_AUDIO_DEVICE Dev);
VOID     DpAudioAcxNotifyJackChange(PDP_AUDIO_PORT Port, BOOLEAN Connected);

#endif
