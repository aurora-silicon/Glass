/* SPDX-License-Identifier: MIT */
/*
 * AppleCentauriHfpAudio -- the audio half of Bluetooth hands-free voice.
 *
 * Windows' hands-free profile driver negotiates the call side of HFP with the
 * headset and, when an audio driver asks, sets up the voice link.  On a
 * controller whose voice data does not travel over the host's HCI transport
 * ("HCI bypass"), it then expects that audio driver to move the audio itself.
 * It publishes GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS for each paired
 * hands-free device so that one can be found.
 *
 * This driver is that audio driver for the Centauri controller.  It publishes
 * one render and one capture endpoint, 16 kHz mono 16-bit, whose jack is
 * plugged while a paired headset is connected.  Streaming opens
 * the voice link through the profile driver and moves the audio as HCI SCO
 * packets through AppleCentauriBluetooth's internal voice IOCTLs, coded as
 * mSBC on a wideband link and as 8 kHz PCM on a narrowband one.
 *
 * The rate arithmetic is in HfpScoCore.c, host-tested; this is the WDF/ACX
 * shell around it.
 */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <acx.h>

#include "AppleCentauriHfpKsCompat.h"
#include "HfpScoCore.h"

#define HFP_POOL_TAG 'pfHC'

/* At most this many paired headsets are watched. */
#define HFP_MAX_HEADSETS      4u
#define HFP_LINK_NAME_CHARS   256u

/* The engine's packet ring: at most this many packets. */
#define HFP_RT_MAX_PACKETS    16u

/* The pump: a high-resolution period, and the longest it waits without one. */
#define HFP_PUMP_PERIOD_US    4000u
#define HFP_PUMP_TIMEOUT_MS   20u
/* A clock gap longer than this restarts the stream clocks (see hfp_clock_due). */
#define HFP_CLOCK_MAX_GAP_MS  100u
/* How long an open transport may go without being retried after a failure. */
#define HFP_TRANSPORT_RETRY_MS 1000u

/* Transfer buffers: one READ's worth, and the answers plus the primes. */
#define HFP_RX_BUFFER_BYTES   1024u
#define HFP_TX_BUFFER_BYTES   (HFP_RX_BUFFER_BYTES + \
                               HFP_SCO_PRIME_PACKETS * \
                               (HFP_SCO_HEADER_BYTES + HFP_SCO_PRIME_PAYLOAD))
#define HFP_READS_PER_PASS    8u

typedef struct _HFP_ADAPTER HFP_ADAPTER, *PHFP_ADAPTER;

/* One ACX RT stream; render or capture. */
typedef struct _HFP_STREAM {
    PHFP_ADAPTER    Adapter;
    ACXSTREAM       Stream;
    BOOLEAN         Render;

    PACX_RTPACKET   Packets;
    PMDL            Mdls[HFP_RT_MAX_PACKETS];
    PUCHAR          Raw[HFP_RT_MAX_PACKETS];
    uint8_t        *Buffers[HFP_RT_MAX_PACKETS];
    ULONG           PacketCount;
    ULONG           PacketSize;

    /* All below under Adapter->StreamLock; Opened and Pumped change only
     * with Adapter->Lock held as well. */
    BOOLEAN         Running;
    BOOLEAN         ResetFifo;   /* the pump resets this direction's FIFO */
    BOOLEAN         Opened;      /* holds a STREAM_OPEN reference */
    BOOLEAN         Pumped;      /* counted in Adapter->PumpUsers */
    ULONGLONG       Position;    /* monotonic bytes; packet = Position / size */
    ULONGLONG       LastPacketQpc;
    HFP_CLOCK       Clock;
    HFP_RENDER_GATE Gate;
} HFP_STREAM, *PHFP_STREAM;

/*
 * One paired headset.  Its interface is there for as long as it is paired,
 * switched on or not, so every one is opened and watched, and the endpoints
 * follow the one that is connected.
 */
typedef struct _HFP_HEADSET {
    PHFP_ADAPTER    Adapter;

    /* The interface, under InterfaceLock: copied out of the PnP callback. */
    BOOLEAN         Present;
    BOOLEAN         Failed;   /* not opened again until it arrives again */
    USHORT          Length;   /* bytes */
    ULONG           Arrival;  /* a re-arrival is a new device */
    WCHAR           Name[HFP_LINK_NAME_CHARS];

    /* The profile driver behind it, under Lock; NULL while not open. */
    WDFIOTARGET     Target;
    ULONG           TargetArrival;
    BOOLEAN         Connected;

    /* Connection status: one request kept pending with the profile driver. */
    WDFREQUEST      StatusRequest;
    WDFMEMORY       StatusIn;
    WDFMEMORY       StatusOut;
    BOOL            StatusImmediate;
    BOOL            StatusConnected;
    KEVENT          StatusIdle;      /* signalled while nothing is pending */
    volatile LONG   StatusDone;      /* completed, not yet looked at */
    NTSTATUS        StatusResult;
} HFP_HEADSET, *PHFP_HEADSET;

/* Everything the pump thread alone touches. */
typedef struct _HFP_PUMP {
    PKTHREAD        Thread;
    KEVENT          Stop;
    KEVENT          Tick;
    PEX_TIMER       Timer;

    WDFIOTARGET     Transport;
    ULONGLONG       TransportRetryQpc;

    HFP_SCO_SESSION Session;
    HFP_FIFO        RenderFifo;
    HFP_FIFO        CaptureFifo;
    uint8_t         Rx[HFP_RX_BUFFER_BYTES];
    uint8_t         Tx[HFP_TX_BUFFER_BYTES];
} HFP_PUMP, *PHFP_PUMP;

struct _HFP_ADAPTER {
    WDFDEVICE       Device;

    ACXCIRCUIT      RenderCircuit;
    ACXCIRCUIT      CaptureCircuit;
    ACXJACK         RenderJack;
    ACXJACK         CaptureJack;

    WDFWAITLOCK     InterfaceLock;
    HFP_HEADSET     Headsets[HFP_MAX_HEADSETS];
    ULONG           Arrivals;
    PVOID           NotificationEntry;
    WDFWORKITEM     WorkItem;
    volatile LONG   Stopping;

    /*
     * The headset the endpoints belong to; NULL while none is connected.  Lock
     * is a wait lock held across the profile driver's IOCTLs, which can take
     * seconds; nothing at DISPATCH takes it.
     */
    WDFWAITLOCK     Lock;
    PHFP_HEADSET    Active;
    WCHAR           OpenName[HFP_LINK_NAME_CHARS];
    LONG            StreamOpens;     /* STREAM_OPEN references */
    BOOLEAN         StreamOpenSent;
    LONG            PumpUsers;       /* prepared streams */

    /* Active != NULL, for the jack callbacks; written under Lock. */
    volatile LONG   Plugged;

    /* The two streams, under StreamLock. */
    WDFSPINLOCK     StreamLock;
    PHFP_STREAM     RenderStream;
    PHFP_STREAM     CaptureStream;

    LARGE_INTEGER   QpcFrequency;
    HFP_PUMP        Pump;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HFP_ADAPTER, HfpGetAdapter)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HFP_STREAM, HfpGetStream)

typedef struct _HFP_JACK_CONTEXT {
    PHFP_ADAPTER Adapter;
} HFP_JACK_CONTEXT, *PHFP_JACK_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HFP_JACK_CONTEXT, HfpGetJack)

/* AppleCentauriHfpAcx.c */
NTSTATUS HfpAcxCreateCircuits(PHFP_ADAPTER Adapter);
VOID     HfpAcxNotifyJacks(PHFP_ADAPTER Adapter);

/* AppleCentauriHfpAudio.c, for the stream callbacks */
NTSTATUS HfpStreamAcquire(PHFP_ADAPTER Adapter, PHFP_STREAM Stream);
VOID     HfpStreamRelease(PHFP_ADAPTER Adapter, PHFP_STREAM Stream);
