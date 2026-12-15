/* SPDX-License-Identifier: MIT */
#include <initguid.h>

#include "AppleDpAudio.h"

#ifndef CDECL
#define CDECL
#endif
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
typedef struct tagRECT { LONG left; LONG top; LONG right; LONG bottom; } RECT;
typedef struct tagSIZE { LONG cx; LONG cy; } SIZE;
typedef struct tagPOINT { LONG x; LONG y; } POINT;
typedef DWORD COLORREF;
typedef unsigned int UINT;
typedef int INT;
#ifndef NEAR
#define NEAR
#endif
#ifndef FAR
#define FAR
#endif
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
#include <mmreg.h>
#include <ksmedia.h>

/* {7c4a9101-2d8e-4f12-9a3b-1c8d7e6f5a01} -- USB-C Display Audio 1 (Front) */
DEFINE_GUID(GUID_APPLE_DP_AUDIO_PORT0, 0x7c4a9101, 0x2d8e, 0x4f12, 0x9a, 0x3b,
            0x1c, 0x8d, 0x7e, 0x6f, 0x5a, 0x01);

/* {7c4a9102-2d8e-4f12-9a3b-1c8d7e6f5a02} -- USB-C Display Audio 2 (Rear) */
DEFINE_GUID(GUID_APPLE_DP_AUDIO_PORT1, 0x7c4a9102, 0x2d8e, 0x4f12, 0x9a, 0x3b,
            0x1c, 0x8d, 0x7e, 0x6f, 0x5a, 0x02);

#define DP_AUDIO_PIN_HOST_RENDER 0u
#define DP_AUDIO_PIN_BRIDGE      1u
#define DP_AUDIO_PIN_COUNT       2u

typedef struct _DP_AUDIO_CIRCUIT_CTX {
    PDP_AUDIO_PORT Port;
} DP_AUDIO_CIRCUIT_CTX, *PDP_AUDIO_CIRCUIT_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DP_AUDIO_CIRCUIT_CTX, DpAudioGetCircuitCtx)

typedef struct _DP_AUDIO_STREAM_CTX {
    PDP_AUDIO_PORT Port;
    PACX_RTPACKET  Packets;
    WDFMEMORY     *PacketMemory;
    ULONG          PacketCount;
    ULONG          PacketSize;
    ULONG          SampleRate;
    ULONG          Channels;
    ULONG          SampleBits;
} DP_AUDIO_STREAM_CTX, *PDP_AUDIO_STREAM_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DP_AUDIO_STREAM_CTX, DpAudioGetStreamCtx)

static VOID DpAudioFillPcmFormat(PKSDATAFORMAT_WAVEFORMATEXTENSIBLE Fmt,
                                 ULONG Rate, ULONG Channels, ULONG ValidBits,
                                 ULONG ContainerBits)
{
    RtlZeroMemory(Fmt, sizeof(*Fmt));
    Fmt->DataFormat.FormatSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    Fmt->DataFormat.SampleSize = Channels * (ContainerBits / 8u);
    Fmt->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    Fmt->DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    Fmt->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    Fmt->WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    Fmt->WaveFormatExt.Format.nChannels = (WORD)Channels;
    Fmt->WaveFormatExt.Format.nSamplesPerSec = Rate;
    Fmt->WaveFormatExt.Format.wBitsPerSample = (WORD)ContainerBits;
    Fmt->WaveFormatExt.Format.nBlockAlign = (WORD)(Channels * (ContainerBits / 8u));
    Fmt->WaveFormatExt.Format.nAvgBytesPerSec =
        Rate * Fmt->WaveFormatExt.Format.nBlockAlign;
    Fmt->WaveFormatExt.Format.cbSize =
        sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

    Fmt->WaveFormatExt.Samples.wValidBitsPerSample = (WORD)ValidBits;
    Fmt->WaveFormatExt.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    Fmt->WaveFormatExt.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
}

static NTSTATUS DpAudioPopulateFormatList(WDFDEVICE Device, ACXDATAFORMATLIST List)
{
    static const struct {
        ULONG Rate;
        ULONG ValidBits;
        ULONG ContainerBits;
    } Formats[] = {
        { 48000u, 24u, 32u }, /* Default (matches M5 fw 27 (1,2,24,48000)) */
        { 48000u, 16u, 16u },
        { 44100u, 24u, 32u },
        { 44100u, 16u, 16u },
        { 32000u, 16u, 16u },
    };
    WDF_OBJECT_ATTRIBUTES Attrs;
    NTSTATUS Status;
    ULONG i;

    for (i = 0; i < ARRAYSIZE(Formats); ++i) {
        KSDATAFORMAT_WAVEFORMATEXTENSIBLE Fmt;
        ACX_DATAFORMAT_CONFIG FmtCfg;
        ACXDATAFORMAT DataFmt = NULL;

        DpAudioFillPcmFormat(&Fmt, Formats[i].Rate, 2u,
                             Formats[i].ValidBits, Formats[i].ContainerBits);
        WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
        Attrs.ParentObject = List;
        ACX_DATAFORMAT_CONFIG_INIT_KS(&FmtCfg, &Fmt);
        Status = AcxDataFormatCreate(Device, &Attrs, &FmtCfg, &DataFmt);
        if (!NT_SUCCESS(Status))
            return Status;
        Status = AcxDataFormatListAddDataFormat(List, DataFmt);
        if (!NT_SUCCESS(Status))
            return Status;
        if (i == 0u) {
            Status = AcxDataFormatListAssignDefaultDataFormat(List, DataFmt);
            if (!NT_SUCCESS(Status))
                return Status;
        }
    }

    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioCreateFormatList(WDFDEVICE Device, ACXDATAFORMATLIST *OutList)
{
    ACX_DATAFORMAT_LIST_CONFIG ListCfg;
    WDF_OBJECT_ATTRIBUTES Attrs;
    ACXDATAFORMATLIST List = NULL;
    NTSTATUS Status;

    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Device;
    ACX_DATAFORMAT_LIST_CONFIG_INIT(&ListCfg);
    Status = AcxDataFormatListCreate(Device, &Attrs, &ListCfg, &List);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = DpAudioPopulateFormatList(Device, List);
    if (!NT_SUCCESS(Status))
        return Status;

    *OutList = List;
    return STATUS_SUCCESS;
}

/* ---- ACX Stream callbacks ---- */

static VOID DpAudioFreeStreamPackets(PDP_AUDIO_STREAM_CTX Ctx)
{
    ULONG i;

    if (Ctx->PacketMemory != NULL) {
        for (i = 0; i < Ctx->PacketCount; ++i) {
            if (Ctx->PacketMemory[i] != NULL)
                WdfObjectDelete(Ctx->PacketMemory[i]);
        }
        ExFreePoolWithTag(Ctx->PacketMemory, DP_AUDIO_POOL_TAG);
        Ctx->PacketMemory = NULL;
    }
    if (Ctx->Packets != NULL) {
        ExFreePoolWithTag(Ctx->Packets, DP_AUDIO_POOL_TAG);
        Ctx->Packets = NULL;
    }
    Ctx->PacketCount = 0;
    Ctx->PacketSize = 0;
}

static NTSTATUS DpAudioEvtStreamPrepareHardware(ACXSTREAM Stream)
{
    UNREFERENCED_PARAMETER(Stream);
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamReleaseHardware(ACXSTREAM Stream)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    if (Ctx && Ctx->Port) {
        WdfWaitLockAcquire(Ctx->Port->StreamLock, NULL);
        DpAudioPortStopStream(Ctx->Port);
        WdfWaitLockRelease(Ctx->Port->StreamLock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamRun(ACXSTREAM Stream)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    NTSTATUS Status;

    if (Ctx == NULL || Ctx->Port == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(Ctx->Port->StreamLock, NULL);
    Ctx->Port->ActiveStream = Stream;
    Status = DpAudioPortStartStream(Ctx->Port, Ctx->SampleRate,
                                    Ctx->Channels, Ctx->SampleBits);
    WdfWaitLockRelease(Ctx->Port->StreamLock);
    return Status;
}

static NTSTATUS DpAudioEvtStreamPause(ACXSTREAM Stream)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);

    if (Ctx == NULL || Ctx->Port == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfWaitLockAcquire(Ctx->Port->StreamLock, NULL);
    DpAudioPortStopStream(Ctx->Port);
    WdfWaitLockRelease(Ctx->Port->StreamLock);
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamGetHwLatency(ACXSTREAM Stream, ULONG *FifoSize, ULONG *Delay)
{
    UNREFERENCED_PARAMETER(Stream);
    *FifoSize = 0x1000u; /* DISPLAY_FIFOCTL limit = 4096 bytes */
    *Delay = 100000u;    /* 10 ms nominal */
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamAllocateRtPackets(ACXSTREAM Stream, ULONG PacketCount,
                                                  ULONG PacketSize, PACX_RTPACKET *Packets)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    PDP_AUDIO_PORT Port;
    PACX_RTPACKET Pkts = NULL;
    WDFMEMORY *Mems = NULL;
    NTSTATUS Status;
    ULONG i;

    if (Ctx == NULL || Ctx->Port == NULL || PacketCount == 0u || PacketSize == 0u)
        return STATUS_INVALID_PARAMETER;
    Port = Ctx->Port;

    DpAudioFreeStreamPackets(Ctx);

    WdfWaitLockAcquire(Port->StreamLock, NULL);
    Status = DpAudioPortConfigureRing(Port, PacketSize, PacketCount);
    WdfWaitLockRelease(Port->StreamLock);
    if (!NT_SUCCESS(Status))
        return Status;

    Pkts = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                          sizeof(ACX_RTPACKET) * PacketCount,
                                          DP_AUDIO_POOL_TAG);
    Mems = (WDFMEMORY *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                        sizeof(WDFMEMORY) * PacketCount,
                                        DP_AUDIO_POOL_TAG);
    if (Pkts == NULL || Mems == NULL) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    for (i = 0; i < PacketCount; ++i) {
        WDF_OBJECT_ATTRIBUTES Attrs;
        PUCHAR Slice = (PUCHAR)Port->Ring.RingVa + (SIZE_T)i * PacketSize;

        WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
        Attrs.ParentObject = Stream;
        Status = WdfMemoryCreatePreallocated(&Attrs, Slice, PacketSize, &Mems[i]);
        if (!NT_SUCCESS(Status))
            goto fail;

        ACX_RTPACKET_INIT(&Pkts[i]);
        WDF_MEMORY_DESCRIPTOR_INIT_HANDLE(&Pkts[i].RtPacketBuffer, Mems[i], NULL);
        Pkts[i].RtPacketOffset = 0;
        Pkts[i].RtPacketSize = PacketSize;
    }

    Ctx->Packets = Pkts;
    Ctx->PacketMemory = Mems;
    Ctx->PacketCount = PacketCount;
    Ctx->PacketSize = PacketSize;
    *Packets = Pkts;
    return STATUS_SUCCESS;

fail:
    if (Mems != NULL) {
        for (i = 0; i < PacketCount; ++i) {
            if (Mems[i] != NULL)
                WdfObjectDelete(Mems[i]);
        }
        ExFreePoolWithTag(Mems, DP_AUDIO_POOL_TAG);
    }
    if (Pkts != NULL)
        ExFreePoolWithTag(Pkts, DP_AUDIO_POOL_TAG);
    WdfWaitLockAcquire(Port->StreamLock, NULL);
    DpAudioPortReleaseRing(Port);
    WdfWaitLockRelease(Port->StreamLock);
    return Status;
}

static VOID DpAudioEvtStreamFreeRtPackets(ACXSTREAM Stream, PACX_RTPACKET Packets,
                                         ULONG PacketCount)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);

    UNREFERENCED_PARAMETER(Packets);
    UNREFERENCED_PARAMETER(PacketCount);

    if (Ctx == NULL)
        return;
    DpAudioFreeStreamPackets(Ctx);
    if (Ctx->Port != NULL) {
        WdfWaitLockAcquire(Ctx->Port->StreamLock, NULL);
        DpAudioPortReleaseRing(Ctx->Port);
        WdfWaitLockRelease(Ctx->Port->StreamLock);
    }
}

static NTSTATUS DpAudioEvtStreamSetRenderPacket(ACXSTREAM Stream, ULONG Packet,
                                                ULONG Flags, ULONG EosPacketLength)
{
    UNREFERENCED_PARAMETER(Stream);
    UNREFERENCED_PARAMETER(Packet);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(EosPacketLength);
    /* Packets live directly inside the non-cached ADMAC cyclic DMA ring. */
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamGetCurrentPacket(ACXSTREAM Stream, PULONG CurrentPacket)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);

    if (Ctx == NULL || Ctx->Port == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(Ctx->Port->HwLock);
    *CurrentPacket = (ULONG)Ctx->Port->PacketsCompleted;
    WdfSpinLockRelease(Ctx->Port->HwLock);
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtStreamGetPresentationPosition(ACXSTREAM Stream,
                                                        PULONGLONG PositionInBlocks,
                                                        PULONGLONG QPCPosition)
{
    PDP_AUDIO_STREAM_CTX Ctx = DpAudioGetStreamCtx(Stream);
    ULONGLONG CompletedBytes = 0;
    LARGE_INTEGER Qpc;

    if (Ctx == NULL || Ctx->Port == NULL || Ctx->Port->FrameBytes == 0u)
        return STATUS_INVALID_DEVICE_STATE;

    Qpc = KeQueryPerformanceCounter(NULL);
    (VOID)DpAudioPortGetPosition(Ctx->Port, &CompletedBytes);
    *PositionInBlocks = CompletedBytes / Ctx->Port->FrameBytes;
    *QPCPosition = (ULONGLONG)Qpc.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtCircuitCreateStream(WDFDEVICE Device, ACXCIRCUIT Circuit,
                                              ACXPIN Pin, PACXSTREAM_INIT StreamInit,
                                              ACXDATAFORMAT StreamFormat,
                                              const GUID *SignalProcessingMode,
                                              ACXOBJECTBAG VarArguments)
{
    PDP_AUDIO_CIRCUIT_CTX CirCtx = DpAudioGetCircuitCtx(Circuit);
    ACX_STREAM_CALLBACKS StreamCb;
    ACX_RT_STREAM_CALLBACKS RtCb;
    WDF_OBJECT_ATTRIBUTES Attrs;
    PDP_AUDIO_STREAM_CTX Ctx;
    ACXSTREAM Stream = NULL;
    ULONG Rate, Channels, Bits;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    if (CirCtx == NULL || CirCtx->Port == NULL || !CirCtx->Port->Present)
        return STATUS_DEVICE_NOT_READY;
    if (AcxPinGetId(Pin) != DP_AUDIO_PIN_HOST_RENDER)
        return STATUS_NOT_SUPPORTED;

    Rate = AcxDataFormatGetSampleRate(StreamFormat);
    Channels = AcxDataFormatGetChannelsCount(StreamFormat);
    Bits = AcxDataFormatGetValidBitsPerSample(StreamFormat);
    if (Channels != 2u || (Rate != 32000u && Rate != 44100u && Rate != 48000u) ||
        (Bits != 16u && Bits != 24u)) {
        return STATUS_NOT_SUPPORTED;
    }

    ACX_STREAM_CALLBACKS_INIT(&StreamCb);
    StreamCb.EvtAcxStreamPrepareHardware = DpAudioEvtStreamPrepareHardware;
    StreamCb.EvtAcxStreamReleaseHardware = DpAudioEvtStreamReleaseHardware;
    StreamCb.EvtAcxStreamRun = DpAudioEvtStreamRun;
    StreamCb.EvtAcxStreamPause = DpAudioEvtStreamPause;
    Status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &StreamCb);
    if (!NT_SUCCESS(Status))
        return Status;

    ACX_RT_STREAM_CALLBACKS_INIT(&RtCb);
    RtCb.EvtAcxStreamGetHwLatency = DpAudioEvtStreamGetHwLatency;
    RtCb.EvtAcxStreamAllocateRtPackets = DpAudioEvtStreamAllocateRtPackets;
    RtCb.EvtAcxStreamFreeRtPackets = DpAudioEvtStreamFreeRtPackets;
    RtCb.EvtAcxStreamSetRenderPacket = DpAudioEvtStreamSetRenderPacket;
    RtCb.EvtAcxStreamGetCurrentPacket = DpAudioEvtStreamGetCurrentPacket;
    RtCb.EvtAcxStreamGetPresentationPosition = DpAudioEvtStreamGetPresentationPosition;
    Status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &RtCb);
    if (!NT_SUCCESS(Status))
        return Status;

    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attrs, DP_AUDIO_STREAM_CTX);
    Status = AcxRtStreamCreate(Device, Circuit, &Attrs, &StreamInit, &Stream);
    if (!NT_SUCCESS(Status))
        return Status;

    Ctx = DpAudioGetStreamCtx(Stream);
    RtlZeroMemory(Ctx, sizeof(*Ctx));
    Ctx->Port = CirCtx->Port;
    Ctx->SampleRate = Rate;
    Ctx->Channels = Channels;
    Ctx->SampleBits = Bits;
    return STATUS_SUCCESS;
}

/* ---- Jack dynamic presence ---- */

static NTSTATUS DpAudioEvtJackRetrievePresenceState(ACXJACK Jack, PBOOLEAN IsConnected)
{
    PDP_AUDIO_CIRCUIT_CTX JackCtx = DpAudioGetCircuitCtx(Jack);

    if (IsConnected == NULL)
        return STATUS_INVALID_PARAMETER;
    *IsConnected = (JackCtx && JackCtx->Port &&
                    InterlockedCompareExchange(&JackCtx->Port->SinkConnected, 0, 0) != 0)
                       ? TRUE
                       : FALSE;
    return STATUS_SUCCESS;
}

VOID DpAudioAcxNotifyJackChange(PDP_AUDIO_PORT Port, BOOLEAN Connected)
{
    UNREFERENCED_PARAMETER(Connected);
    if (Port != NULL && Port->Jack != NULL)
        AcxJackChangeStateNotification(Port->Jack);
}

/* ---- Circuit creation (2 USB-C Display Audio render endpoints) ---- */

static NTSTATUS DpAudioCreateOneCircuit(PDP_AUDIO_DEVICE Dev, ULONG PortIdx)
{
    WDFDEVICE Device = Dev->WdfDevice;
    PDP_AUDIO_PORT Port = &Dev->Ports[PortIdx];
    PACXCIRCUIT_INIT CirInit = NULL;
    ACX_PIN_CONFIG PinCfg;
    ACX_JACK_CONFIG JackCfg;
    ACX_JACK_CALLBACKS JackCb;
    ACXDATAFORMATLIST FmtList = NULL;
    ACXPIN Pins[DP_AUDIO_PIN_COUNT];
    ACXJACK Jack = NULL;
    ACXCIRCUIT Circuit = NULL;
    WDF_OBJECT_ATTRIBUTES Attrs;
    PDP_AUDIO_CIRCUIT_CTX CirCtx;
    UNICODE_STRING Name;
    NTSTATUS Status;

    if (PortIdx == 0u)
        RtlInitUnicodeString(&Name, L"Apple USB-C Display Audio 1");
    else
        RtlInitUnicodeString(&Name, L"Apple USB-C Display Audio 2");

    CirInit = AcxCircuitInitAllocate(Device);
    if (CirInit == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    AcxCircuitInitSetComponentId(CirInit,
                                 (PortIdx == 0u) ? &GUID_APPLE_DP_AUDIO_PORT0
                                                 : &GUID_APPLE_DP_AUDIO_PORT1);
    Status = AcxCircuitInitAssignName(CirInit, &Name);
    if (!NT_SUCCESS(Status))
        goto fail;

    AcxCircuitInitSetCircuitType(CirInit, AcxCircuitTypeRender);
    Status = AcxCircuitInitAssignAcxCreateStreamCallback(CirInit,
                                                         DpAudioEvtCircuitCreateStream);
    if (!NT_SUCCESS(Status))
        goto fail;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attrs, DP_AUDIO_CIRCUIT_CTX);
    Attrs.ParentObject = Device;
    Status = AcxCircuitCreate(Device, &Attrs, &CirInit, &Circuit);
    if (!NT_SUCCESS(Status))
        goto fail;
    CirInit = NULL;

    CirCtx = DpAudioGetCircuitCtx(Circuit);
    CirCtx->Port = Port;

    Status = DpAudioCreateFormatList(Device, &FmtList);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Pin 0: Host-facing render sink pin. */
    ACX_PIN_CONFIG_INIT_ID(&PinCfg, DP_AUDIO_PIN_HOST_RENDER);
    PinCfg.Type = AcxPinTypeSink;
    PinCfg.Communication = AcxPinCommunicationSink;
    PinCfg.Category = &KSCATEGORY_AUDIO;
    PinCfg.MaxStreams = 1u;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Circuit;
    Status = AcxPinCreate(Circuit, &Attrs, &PinCfg, &Pins[0]);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Populate both RAW and DEFAULT format lists (matching AppleAopT8152Acx). */
    {
        ACXDATAFORMATLIST RawList = AcxPinGetRawDataFormatList(Pins[0]);
        if (RawList != NULL) {
            Status = DpAudioPopulateFormatList(Device, RawList);
            if (!NT_SUCCESS(Status))
                return Status;
        }
    }

    Status = AcxPinAssignModeDataFormatList(Pins[0], &AUDIO_SIGNALPROCESSINGMODE_DEFAULT,
                                            FmtList);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Pin 1: Bridge pin to HDMI / DisplayPort external sink with dynamic ACXJACK. */
    ACX_PIN_CONFIG_INIT_ID(&PinCfg, DP_AUDIO_PIN_BRIDGE);
    PinCfg.Type = AcxPinTypeSource;
    PinCfg.Communication = AcxPinCommunicationNone;
    PinCfg.Category = &KSNODETYPE_HDMI_INTERFACE;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Circuit;
    Status = AcxPinCreate(Circuit, &Attrs, &PinCfg, &Pins[1]);
    if (!NT_SUCCESS(Status))
        return Status;

    ACX_JACK_CALLBACKS_INIT(&JackCb);
    JackCb.EvtAcxJackRetrievePresenceState = DpAudioEvtJackRetrievePresenceState;
    ACX_JACK_CONFIG_INIT(&JackCfg);
    JackCfg.Description.ChannelMapping = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    JackCfg.Description.Color = 0x00000000;
    JackCfg.Description.ConnectionType = AcxConnTypeOtherDigital;
    JackCfg.Description.GeoLocation = AcxGeoLocHDMI;
    JackCfg.Description.GenLocation = AcxGenLocPrimaryBox;
    JackCfg.Description.PortConnection = AcxPortConnJack;
    JackCfg.Flags = AcxJackConfigJackDetection;
    JackCfg.Callbacks = &JackCb;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attrs, DP_AUDIO_CIRCUIT_CTX);
    Attrs.ParentObject = Pins[1];
    Status = AcxJackCreate(Pins[1], &Attrs, &JackCfg, &Jack);
    if (!NT_SUCCESS(Status))
        return Status;
    DpAudioGetCircuitCtx(Jack)->Port = Port;

    Status = AcxPinAddJacks(Pins[1], &Jack, 1u);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = AcxCircuitAddPins(Circuit, Pins, DP_AUDIO_PIN_COUNT);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = AcxDeviceAddCircuit(Device, Circuit);
    if (!NT_SUCCESS(Status))
        return Status;

    Port->Circuit = Circuit;
    Port->HostPin = Pins[0];
    Port->BridgePin = Pins[1];
    Port->Jack = Jack;
    return STATUS_SUCCESS;

fail:
    if (CirInit != NULL)
        AcxCircuitInitFree(CirInit);
    return Status;
}

NTSTATUS DpAudioAcxInitializeDevice(WDFDEVICE Device)
{
    ACX_DEVICE_CONFIG Cfg;
    ACX_DEVICE_CONFIG_INIT(&Cfg);
    return AcxDeviceInitialize(Device, &Cfg);
}

NTSTATUS DpAudioAcxCreateCircuits(PDP_AUDIO_DEVICE Dev)
{
    NTSTATUS Status;
    ULONG i;

    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        Status = DpAudioCreateOneCircuit(Dev, i);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    return STATUS_SUCCESS;
}
