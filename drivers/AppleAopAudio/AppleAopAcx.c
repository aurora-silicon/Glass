/* SPDX-License-Identifier: MIT */
/*
 * AppleAopAudio ACX layer: one CAPTURE circuit, one host pin, one bridge pin,
 * one data format.
 *
 * ==========================================================================
 * WHY ACX AND NOT PORTCLS
 * ==========================================================================
 * ../AppleMcaAudio/README.md argued for PortCls WaveRT, and for the speaker
 * path that argument still stands.  It does not transfer here.  PortCls's
 * miniports are COM-lite interfaces whose C form needs hand-written vtables
 * (`THIS_` expands to `INTERFACE FAR* This`), and the MCA README documents the
 * exact vtable orders it had to read out of portcls.h to get that right.  ACX
 * is plain C: every entry point is a function taking WDF object handles, the
 * pinned WDK ships acxstub.lib for ARM64, and a capture-only circuit with a
 * single fixed format is close to the smallest thing ACX can express.
 *
 * ==========================================================================
 * THE FORMAT IS NOT NEGOTIABLE
 * ==========================================================================
 * The AOP publishes exactly one: 48 kHz, exactly 3 channels, 32-bit IEEE float
 * little-endian, interleaved.  There is no rate conversion in the coprocessor,
 * so the format list has exactly one entry and EvtCircuitCreateStream refuses
 * anything else instead of substituting.  Windows' audio engine will resample
 * and downmix above this; that is its job, not the driver's.
 *
 * NOTHING HERE CAN RENDER.  There is no ACX render circuit, the circuit type is
 * AcxCircuitTypeCapture, and EvtAcxStreamSetRenderPacket is deliberately left
 * NULL so that a mistaken render request fails rather than being serviced.
 */

#include <initguid.h>

#include "AppleAopAudio.h"

/*
 * ks.h's DEFINE_GUIDSTRUCT expands through wdm.h's DEFINE_GUIDEX, which spells
 * the storage class `EXTERN_C const CDECL GUID name`.  CDECL is a windef.h
 * artefact of the x86 calling conventions and is defined nowhere in the ARM64
 * kernel headers, so every GUID declaration in ks.h fails to parse.  On ARM64
 * there is exactly one calling convention, so the correct expansion is empty.
 */
#ifndef CDECL
#define CDECL
#endif

/*
 * The pinned WDK ships no Include/km/ks.h, so the SDK's Include/shared copy is
 * what gets used.  That copy leans on three Win32 spellings the kernel headers
 * never define.  They are supplied here rather than by pulling in windef.h,
 * because windef.h would drag the whole user-mode type system into a kernel
 * translation unit.  All three are unambiguous:
 *   BOOL   is a 32-bit int in every Windows ABI;
 *   FLOAT  is IEEE binary32 -- it appears only in KS structures this driver
 *          never instantiates (DirectSound 3D), and never in one it does;
 *   WINAPI is __stdcall, which on ARM64 is the one and only convention.
 * Defining these does NOT make the driver touch the FPU: no FLOAT-bearing
 * structure is declared, passed or returned anywhere in AppleAopAudio.
 */
#ifndef BOOL
typedef int BOOL;
#endif
#ifndef FLOAT
typedef float FLOAT;
#endif
typedef unsigned long DWORD;
typedef unsigned short WORD;
typedef unsigned char BYTE;
#ifndef WINAPI
#define WINAPI __stdcall
#endif
#ifndef CALLBACK
#define CALLBACK __stdcall
#endif
#ifndef APIENTRY
#define APIENTRY WINAPI
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif
/*
 * ksmedia.h also declares the KS *video* structures, which reach for the GDI
 * geometry types.  This driver is audio-only and never names one of these;
 * they exist purely so the header parses.  Layouts are the documented Win32
 * ones (four LONGs for RECT, two for SIZE and POINT).
 */
typedef struct tagRECT { LONG left; LONG top; LONG right; LONG bottom; } RECT;
typedef struct tagSIZE { LONG cx; LONG cy; } SIZE;
typedef struct tagPOINT { LONG x; LONG y; } POINT;
typedef DWORD COLORREF;
typedef unsigned int UINT;
typedef int INT;
/* 16-bit memory-model relics that mmreg.h still spells out.  Empty on ARM64. */
#ifndef NEAR
#define NEAR
#endif
#ifndef FAR
#define FAR
#endif
/*
 * mmreg.h's video-in-a-wave-header union names this.  Documented Win32 layout,
 * 40 bytes; nothing here ever instantiates it.
 */
typedef struct tagBITMAPINFOHEADER {
    DWORD biSize;
    LONG  biWidth;
    LONG  biHeight;
    WORD  biPlanes;
    WORD  biBitCount;
    DWORD biCompression;
    DWORD biSizeImage;
    LONG  biXPelsPerMeter;
    LONG  biYPelsPerMeter;
    DWORD biClrUsed;
    DWORD biClrImportant;
} BITMAPINFOHEADER;

#include <ks.h>
/*
 * mmreg.h must come before ksmedia.h.  ksmedia.h guards
 * KSDATAFORMAT_WAVEFORMATEXTENSIBLE behind
 * `#if defined(_INC_MMSYSTEM) || defined(_INC_MMREG)`, so without this the
 * struct silently does not exist and the error points at an unrelated ACX
 * typedef.
 */
#include <mmreg.h>
#include <ksmedia.h>

/* {2f0a5c31-9d64-4c6b-8b2e-0d1c4e7a6d10} -- AppleAopAudio capture circuit */
DEFINE_GUID(GUID_APPLE_AOP_AUDIO_COMPONENT, 0x2f0a5c31, 0x9d64, 0x4c6b, 0x8b, 0x2e, 0x0d,
            0x1c, 0x4e, 0x7a, 0x6d, 0x10);

/* {5b7e0a92-1c48-4f3d-9a6f-2b8d5c0e7f21} -- telemetry device interface */
DEFINE_GUID(GUID_DEVINTERFACE_APPLE_AOP_AUDIO, 0x5b7e0a92, 0x1c48, 0x4f3d, 0x9a, 0x6f,
            0x2b, 0x8d, 0x5c, 0x0e, 0x7f, 0x21);

#define NTASI_AOP_PIN_HOST_CAPTURE 0u
#define NTASI_AOP_PIN_BRIDGE       1u
#define NTASI_AOP_PIN_COUNT        2u

typedef struct _NTASI_AOP_STREAM_CONTEXT {
    PNTASI_AOP_ADAPTER Adapter;
    PACX_RTPACKET      Packets;
    WDFMEMORY         *PacketMemory;
    ULONG              PacketCount;
    ULONG              PacketSize;
} NTASI_AOP_STREAM_CONTEXT, *PNTASI_AOP_STREAM_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NTASI_AOP_STREAM_CONTEXT, AppleAopGetStreamContext)

/* ------------------------------------------------------- the one format -- */

static VOID AppleAopFillFormat(PKSDATAFORMAT_WAVEFORMATEXTENSIBLE Format)
{
    RtlZeroMemory(Format, sizeof(*Format));

    Format->DataFormat.FormatSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    Format->DataFormat.Flags = 0;
    Format->DataFormat.SampleSize = NTASI_AOP_MIC_CHANNELS * (NTASI_AOP_MIC_SAMPLE_BITS / 8u);
    Format->DataFormat.Reserved = 0;
    Format->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    Format->DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    Format->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    Format->WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    Format->WaveFormatExt.Format.nChannels = (WORD)NTASI_AOP_MIC_CHANNELS;
    Format->WaveFormatExt.Format.nSamplesPerSec = NTASI_AOP_MIC_RATE;
    Format->WaveFormatExt.Format.wBitsPerSample = (WORD)NTASI_AOP_MIC_SAMPLE_BITS;
    Format->WaveFormatExt.Format.nBlockAlign =
        (WORD)(NTASI_AOP_MIC_CHANNELS * (NTASI_AOP_MIC_SAMPLE_BITS / 8u));
    Format->WaveFormatExt.Format.nAvgBytesPerSec =
        NTASI_AOP_MIC_RATE * Format->WaveFormatExt.Format.nBlockAlign;
    Format->WaveFormatExt.Format.cbSize =
        sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

    Format->WaveFormatExt.Samples.wValidBitsPerSample = (WORD)NTASI_AOP_MIC_SAMPLE_BITS;
    /*
     * The three PDM microphones have no standard speaker positions.  The ADT
     * reports enabledChannels = supportedChannels = 7, a 3-bit mask, and the
     * channels are the FourCCs imi1/imi2/imi3.  Front-left / front-right /
     * front-centre is the closest honest KS mapping for a three-element array
     * and is what a mic-array endpoint conventionally advertises.
     */
    Format->WaveFormatExt.dwChannelMask =
        SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER;
    Format->WaveFormatExt.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
}

static NTSTATUS AppleAopCreateFormatList(WDFDEVICE Device, ACXDATAFORMATLIST *OutList)
{
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE format;
    ACX_DATAFORMAT_CONFIG formatConfig;
    ACX_DATAFORMAT_LIST_CONFIG listConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    ACXDATAFORMAT dataFormat = NULL;
    ACXDATAFORMATLIST list = NULL;
    NTSTATUS status;

    AppleAopFillFormat(&format);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&listConfig);
    status = AcxDataFormatListCreate(Device, &attributes, &listConfig, &list);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = list;
    ACX_DATAFORMAT_CONFIG_INIT_KS(&formatConfig, &format);
    status = AcxDataFormatCreate(Device, &attributes, &formatConfig, &dataFormat);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxDataFormatListAddDataFormat(list, dataFormat);
    if (!NT_SUCCESS(status))
        return status;
    status = AcxDataFormatListAssignDefaultDataFormat(list, dataFormat);
    if (!NT_SUCCESS(status))
        return status;

    *OutList = list;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------ stream callbacks - */

static NTSTATUS AppleAopEvtStreamPrepareHardware(ACXSTREAM Stream)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    /*
     * Nothing to do: the coprocessor and the PDM front end were configured in
     * the device's PrepareHardware, and the ring is programmed when ACX asks
     * for its packets.  Keeping this empty is deliberate -- an ACX stream
     * transition must not be able to re-run an AOP bring-up.
     */
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAopEvtStreamReleaseHardware(ACXSTREAM Stream)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_SUCCESS;

    /*
      * PASSIVE_LEVEL, transport lock, no spin lock: AppleAopCaptureStop waits
      * for the poll timer and then issues EPIC power calls.
      */
    WdfWaitLockAcquire(ctx->Adapter->TransportLock, NULL);
    AppleAopCaptureStop(ctx->Adapter);
    WdfWaitLockRelease(ctx->Adapter->TransportLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAopEvtStreamRun(ACXSTREAM Stream)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);
    NTSTATUS status;

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(ctx->Adapter->TransportLock, NULL);
    ctx->Adapter->Stream = Stream;
    status = AppleAopCaptureStart(ctx->Adapter);
    /*
     * Only claim RUN if the capture path actually started.  This used to be
     * assigned unconditionally, one line after a status it ignored, so a
     * failed start still reported StreamState = Run -- a telemetry field
     * asserting a hardware state that had just failed to be reached.
     */
    if (NT_SUCCESS(status))
        ctx->Adapter->Telemetry.StreamState = AcxStreamStateRun;
    ctx->Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_STREAM;
    WdfWaitLockRelease(ctx->Adapter->TransportLock);
    return status;
}

static NTSTATUS AppleAopEvtStreamPause(ACXSTREAM Stream)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(ctx->Adapter->TransportLock, NULL);
    AppleAopCaptureStop(ctx->Adapter);
    ctx->Adapter->Telemetry.StreamState = AcxStreamStatePause;
    ctx->Adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_STREAM;
    WdfWaitLockRelease(ctx->Adapter->TransportLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAopEvtStreamGetHwLatency(ACXSTREAM Stream, ULONG *FifoSize,
                                              ULONG *Delay)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);
    ULONG pollMs = NTASI_AOP_CAPTURE_POLL_MS;

    if (ctx != NULL && ctx->Adapter != NULL && ctx->Adapter->AdmacIrqConnected &&
        InterlockedCompareExchange(&ctx->Adapter->AdmacIrqCount, 0, 0) > 0) {
        pollMs = 0u;
    }

    *FifoSize = NTASI_AOP_MIC_FIFO_SIZE;
    *Delay = pollMs * 10000u;
    return STATUS_SUCCESS;
}

static VOID AppleAopFreePacketArray(PNTASI_AOP_STREAM_CONTEXT Context)
{
    ULONG index;

    if (Context->PacketMemory != NULL) {
        for (index = 0; index < Context->PacketCount; index++) {
            if (Context->PacketMemory[index] != NULL)
                WdfObjectDelete(Context->PacketMemory[index]);
        }
        ExFreePoolWithTag(Context->PacketMemory, NTASI_AOP_POOL_TAG);
        Context->PacketMemory = NULL;
    }
    if (Context->Packets != NULL) {
        ExFreePoolWithTag(Context->Packets, NTASI_AOP_POOL_TAG);
        Context->Packets = NULL;
    }
    Context->PacketCount = 0;
    Context->PacketSize = 0;
}

/*
 * ACX asks for PacketCount buffers of PacketSize bytes; the AOP wants one
 * contiguous cyclic ring.  Those are the same thing as long as the packets are
 * consecutive slices of the ring, which is exactly how the capture plan is
 * laid out: period_bytes == PacketSize and periods == PacketCount.
 *
 * The plan is what validates the request.  A PacketSize the ADMAC cannot carry,
 * or a ring past the DART-page ceiling, is refused here rather than clamped,
 * because an audio client that silently gets a different period than it asked
 * for produces glitches nobody can attribute.
 */
static NTSTATUS AppleAopEvtStreamAllocateRtPackets(ACXSTREAM Stream, ULONG PacketCount,
                                                   ULONG PacketSize,
                                                   PACX_RTPACKET *Packets)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);
    PNTASI_AOP_ADAPTER adapter;
    PACX_RTPACKET packets = NULL;
    WDFMEMORY *memory = NULL;
    NTSTATUS status;
    ULONG index;

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    adapter = ctx->Adapter;

    AppleAopFreePacketArray(ctx);

    status = AppleAopCaptureConfigure(adapter, PacketSize, PacketCount);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * The capture plan is allowed to round a requested period DOWN to a whole
     * frame or to clamp it to the hardware maximum, and every packet below is
     * sliced at the plan's period rather than the requested one.  When the two
     * differ the driver would be handing ACX packets that are not the size ACX
     * asked for -- which is not something to paper over, because the audio
     * engine sizes its own timing from the number it requested.
     *
     * Refuse instead, so the engine renegotiates.  In practice this never
     * fires: the engine derives its request from nBlockAlign, which is the
     * frame size the plan rounds to.
     */
    if (adapter->Plan.period_bytes != PacketSize) {
        AppleAopCaptureRelease(adapter);
        return STATUS_INVALID_PARAMETER;
    }

    packets = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             sizeof(ACX_RTPACKET) * PacketCount,
                                             NTASI_AOP_POOL_TAG);
    memory = (WDFMEMORY *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                          sizeof(WDFMEMORY) * PacketCount,
                                          NTASI_AOP_POOL_TAG);
    if (packets == NULL || memory == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    for (index = 0; index < PacketCount; index++) {
        WDF_OBJECT_ATTRIBUTES attributes;
        PUCHAR slice = (PUCHAR)adapter->Ring.Virtual +
                       (SIZE_T)index * adapter->Plan.period_bytes;

        WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
        attributes.ParentObject = Stream;
        status = WdfMemoryCreatePreallocated(&attributes, slice,
                                             adapter->Plan.period_bytes,
                                             &memory[index]);
        if (!NT_SUCCESS(status))
            goto fail;

        ACX_RTPACKET_INIT(&packets[index]);
        WDF_MEMORY_DESCRIPTOR_INIT_HANDLE(&packets[index].RtPacketBuffer, memory[index],
                                          NULL);
        packets[index].RtPacketOffset = 0;
        packets[index].RtPacketSize = adapter->Plan.period_bytes;
    }

    ctx->Packets = packets;
    ctx->PacketMemory = memory;
    ctx->PacketCount = PacketCount;
    ctx->PacketSize = adapter->Plan.period_bytes;
    adapter->StreamPacketCount = PacketCount;
    adapter->StreamPacketSize = adapter->Plan.period_bytes;

    *Packets = packets;
    return STATUS_SUCCESS;

fail:
    if (memory != NULL) {
        for (index = 0; index < PacketCount; index++) {
            if (memory[index] != NULL)
                WdfObjectDelete(memory[index]);
        }
        ExFreePoolWithTag(memory, NTASI_AOP_POOL_TAG);
    }
    if (packets != NULL)
        ExFreePoolWithTag(packets, NTASI_AOP_POOL_TAG);
    AppleAopCaptureRelease(adapter);
    return status;
}

static VOID AppleAopEvtStreamFreeRtPackets(ACXSTREAM Stream, PACX_RTPACKET Packets,
                                           ULONG PacketCount)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);

    UNREFERENCED_PARAMETER(Packets);
    UNREFERENCED_PARAMETER(PacketCount);

    if (ctx == NULL)
        return;

    AppleAopFreePacketArray(ctx);
    if (ctx->Adapter != NULL) {
        WdfWaitLockAcquire(ctx->Adapter->TransportLock, NULL);
        AppleAopCaptureRelease(ctx->Adapter);
        WdfWaitLockRelease(ctx->Adapter->TransportLock);
    }
}

static NTSTATUS AppleAopEvtStreamGetCapturePacket(ACXSTREAM Stream,
                                                  PULONG LastCapturePacket,
                                                  PULONGLONG QPCPacketStart,
                                                  PBOOLEAN MoreData)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);
    LARGE_INTEGER qpc;

    if (ctx == NULL || ctx->Adapter == NULL || ctx->PacketCount == 0)
        return STATUS_INVALID_DEVICE_STATE;

    qpc = KeQueryPerformanceCounter(NULL);

    /*
     * MONOTONIC, not modulo the packet count.  The OS derives both the buffer
     * offset and the stream position from this index, so wrapping it reports a
     * stream whose position walks backwards every PacketCount packets.
     *
     * The last captured packet is the one before the current one, as
     * Microsoft's own sample computes it.  Before anything has completed that
     * underflows to 0xFFFFFFFF, left that way deliberately: answering 0 would
     * claim packet 0 holds captured audio when nothing has been captured.
     */
    WdfSpinLockAcquire(ctx->Adapter->HwLock);
    *LastCapturePacket = (ULONG)ctx->Adapter->PacketsCompleted - 1u;
    WdfSpinLockRelease(ctx->Adapter->HwLock);

    *QPCPacketStart = (ULONGLONG)qpc.QuadPart;
    *MoreData = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAopEvtStreamGetCurrentPacket(ACXSTREAM Stream, PULONG CurrentPacket)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);

    if (ctx == NULL || ctx->Adapter == NULL || ctx->PacketCount == 0)
        return STATUS_INVALID_DEVICE_STATE;

    /*
     * The monotonic count of completed packets, which is the index of the one
     * being filled now.  NOT LastPeriodIndex: that is a slot within the DMA
     * ring, so it wraps at the ring depth and is not a packet index at all.
     */
    WdfSpinLockAcquire(ctx->Adapter->HwLock);
    *CurrentPacket = (ULONG)ctx->Adapter->PacketsCompleted;
    WdfSpinLockRelease(ctx->Adapter->HwLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAopEvtStreamGetPresentationPosition(ACXSTREAM Stream,
                                                         PULONGLONG PositionInBlocks,
                                                         PULONGLONG QPCPosition)
{
    PNTASI_AOP_STREAM_CONTEXT ctx = AppleAopGetStreamContext(Stream);
    LARGE_INTEGER qpc;
    ULONG position = 0;
    ULONGLONG completedBytes;

    if (ctx == NULL || ctx->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    qpc = KeQueryPerformanceCounter(NULL);

    WdfSpinLockAcquire(ctx->Adapter->HwLock);
    if (!NT_SUCCESS(AppleAopCapturePosition(ctx->Adapter, &position))) {
        WdfSpinLockRelease(ctx->Adapter->HwLock);
        return STATUS_DEVICE_NOT_READY;
    }
    completedBytes = ctx->Adapter->PacketsCompleted *
                     (ULONGLONG)ctx->Adapter->Plan.period_bytes;
    WdfSpinLockRelease(ctx->Adapter->HwLock);

    /*
     * "Blocks" are frames.  frame_bytes is 12 here and is never zero for a plan
     * that passed ntasi_aop_capture_plan, but the guard costs nothing.
     */
    if (ctx->Adapter->Plan.frame_bytes == 0)
        return STATUS_DEVICE_NOT_READY;

    *PositionInBlocks = completedBytes / ctx->Adapter->Plan.frame_bytes;
    *QPCPosition = (ULONGLONG)qpc.QuadPart;
    return STATUS_SUCCESS;
}

NTSTATUS AppleAopEvtCircuitCreateStream(WDFDEVICE Device, ACXCIRCUIT Circuit, ACXPIN Pin,
                                        PACXSTREAM_INIT StreamInit,
                                        ACXDATAFORMAT StreamFormat,
                                        const GUID *SignalProcessingMode,
                                        ACXOBJECTBAG VarArguments)
{
    PNTASI_AOP_ADAPTER adapter = AppleAopGetContext(Device);
    ACX_STREAM_CALLBACKS streamCallbacks;
    ACX_RT_STREAM_CALLBACKS rtCallbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    PNTASI_AOP_STREAM_CONTEXT ctx;
    ACXSTREAM stream = NULL;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Circuit);
    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    if (adapter == NULL || !adapter->HardwareReady)
        return STATUS_DEVICE_NOT_READY;
    if (AcxPinGetId(Pin) != NTASI_AOP_PIN_HOST_CAPTURE)
        return STATUS_NOT_SUPPORTED;

    /*
     * Refuse anything but the one format.  The AOP does not convert, so a
     * mismatch here is not a negotiation the driver can win by trying.
     */
    if (AcxDataFormatGetSampleRate(StreamFormat) != NTASI_AOP_MIC_RATE ||
        AcxDataFormatGetChannelsCount(StreamFormat) != NTASI_AOP_MIC_CHANNELS ||
        AcxDataFormatGetBitsPerSample(StreamFormat) != NTASI_AOP_MIC_SAMPLE_BITS)
        return STATUS_NOT_SUPPORTED;

    ACX_STREAM_CALLBACKS_INIT(&streamCallbacks);
    streamCallbacks.EvtAcxStreamPrepareHardware = AppleAopEvtStreamPrepareHardware;
    streamCallbacks.EvtAcxStreamReleaseHardware = AppleAopEvtStreamReleaseHardware;
    streamCallbacks.EvtAcxStreamRun = AppleAopEvtStreamRun;
    streamCallbacks.EvtAcxStreamPause = AppleAopEvtStreamPause;
    status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &streamCallbacks);
    if (!NT_SUCCESS(status))
        return status;

    ACX_RT_STREAM_CALLBACKS_INIT(&rtCallbacks);
    rtCallbacks.EvtAcxStreamGetHwLatency = AppleAopEvtStreamGetHwLatency;
    rtCallbacks.EvtAcxStreamAllocateRtPackets = AppleAopEvtStreamAllocateRtPackets;
    rtCallbacks.EvtAcxStreamFreeRtPackets = AppleAopEvtStreamFreeRtPackets;
    rtCallbacks.EvtAcxStreamGetCapturePacket = AppleAopEvtStreamGetCapturePacket;
    rtCallbacks.EvtAcxStreamGetCurrentPacket = AppleAopEvtStreamGetCurrentPacket;
    rtCallbacks.EvtAcxStreamGetPresentationPosition =
        AppleAopEvtStreamGetPresentationPosition;
    /* EvtAcxStreamSetRenderPacket stays NULL.  This circuit cannot render. */
    status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &rtCallbacks);
    if (!NT_SUCCESS(status))
        return status;

    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, NTASI_AOP_STREAM_CONTEXT);
    status = AcxRtStreamCreate(Device, Circuit, &attributes, &StreamInit, &stream);
    if (!NT_SUCCESS(status))
        return status;

    ctx = AppleAopGetStreamContext(stream);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Adapter = adapter;
    adapter->Stream = stream;
    adapter->Telemetry.StreamState = AcxStreamStateAcquire;
    adapter->Telemetry.Sampled |= NTASI_AOP_SAMPLED_STREAM;
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------- the circuit -- */

NTSTATUS AppleAopAcxCreateCircuit(PNTASI_AOP_ADAPTER Adapter)
{
    WDFDEVICE device = Adapter->Device;
    PACXCIRCUIT_INIT circuitInit = NULL;
    ACX_PIN_CONFIG pinConfig;
    ACXDATAFORMATLIST formatList = NULL;
    ACXPIN pins[NTASI_AOP_PIN_COUNT];
    WDF_OBJECT_ATTRIBUTES attributes;
    ACXCIRCUIT circuit = NULL;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(circuitName, L"Apple Internal Microphone Array");

    circuitInit = AcxCircuitInitAllocate(device);
    if (circuitInit == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    AcxCircuitInitSetComponentId(circuitInit, &GUID_APPLE_AOP_AUDIO_COMPONENT);
    status = AcxCircuitInitAssignName(circuitInit, &circuitName);
    if (!NT_SUCCESS(status))
        goto fail;

    AcxCircuitInitSetCircuitType(circuitInit, AcxCircuitTypeCapture);

    status = AcxCircuitInitAssignAcxCreateStreamCallback(circuitInit,
                                                         AppleAopEvtCircuitCreateStream);
    if (!NT_SUCCESS(status))
        goto fail;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = AcxCircuitCreate(device, &attributes, &circuitInit, &circuit);
    if (!NT_SUCCESS(status))
        goto fail;
    circuitInit = NULL; /* AcxCircuitCreate consumed it. */

    status = AppleAopCreateFormatList(device, &formatList);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 0: the host-facing capture pin.  Data leaves the circuit here. */
    ACX_PIN_CONFIG_INIT_ID(&pinConfig, NTASI_AOP_PIN_HOST_CAPTURE);
    pinConfig.Type = AcxPinTypeSource;
    pinConfig.Communication = AcxPinCommunicationSink;
    pinConfig.Category = &KSCATEGORY_AUDIO;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attributes, &pinConfig, &pins[0]);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxPinAssignModeDataFormatList(pins[0], &AUDIO_SIGNALPROCESSINGMODE_DEFAULT,
                                            formatList);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 1: the bridge to the physical microphone array. */
    ACX_PIN_CONFIG_INIT_ID(&pinConfig, NTASI_AOP_PIN_BRIDGE);
    pinConfig.Type = AcxPinTypeSink;
    pinConfig.Communication = AcxPinCommunicationNone;
    pinConfig.Category = &KSNODETYPE_MICROPHONE_ARRAY;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attributes, &pinConfig, &pins[1]);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxCircuitAddPins(circuit, pins, NTASI_AOP_PIN_COUNT);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxDeviceAddCircuit(device, circuit);
    if (!NT_SUCCESS(status))
        return status;

    Adapter->Circuit = circuit;
    Adapter->CapturePin = pins[0];
    Adapter->BridgePin = pins[1];
    Adapter->Telemetry.CircuitCreated = 1;
    return STATUS_SUCCESS;

fail:
    if (circuitInit != NULL)
        AcxCircuitInitFree(circuitInit);
    return status;
}

/* ---------------------------------------------------------- device init -- */

NTSTATUS AppleAopAcxAddDevice(WDFDEVICE Device)
{
    ACX_DEVICE_CONFIG config;

    ACX_DEVICE_CONFIG_INIT(&config);
    return AcxDeviceInitialize(Device, &config);
}
