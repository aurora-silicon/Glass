/* SPDX-License-Identifier: MIT */
/*
 * AppleCentauriHfpAudio ACX layer: a render circuit and a capture circuit,
 * each with one host pin, one bridge pin and one format, 16 kHz mono 16-bit.
 *
 * ACX only lets a driver add circuits while the device prepares its hardware,
 * so the two circuits are always there.  What follows the headset is the jack
 * on each bridge pin: plugged while a paired headset's service-level
 * connection is up, unplugged otherwise.  Windows shows an
 * unplugged endpoint as disconnected and does not offer it.
 *
 * The streams keep their own clock.  The pump thread advances each stream's
 * byte position against the system clock and completes the packets it
 * crosses, whether or not the voice link is moving audio, so the audio engine
 * never waits on the radio.  The jitter FIFOs between the rings and the link
 * absorb the difference (HfpScoCore.c).
 */

#include <initguid.h>

#include "AppleCentauriHfpAudio.h"

#include <ks.h>
#include <mmreg.h>
#include <ksmedia.h>

/* {6f0b3c52-9d47-4e1a-a2c8-5b7e19d0c4f1} -- hands-free render circuit */
DEFINE_GUID(GUID_APPLE_CENTAURI_HFP_RENDER, 0x6f0b3c52, 0x9d47, 0x4e1a, 0xa2, 0xc8, 0x5b,
            0x7e, 0x19, 0xd0, 0xc4, 0xf1);
/* {c1e85a07-4b2d-4f96-8e3a-0d6f72b94a18} -- hands-free capture circuit */
DEFINE_GUID(GUID_APPLE_CENTAURI_HFP_CAPTURE, 0xc1e85a07, 0x4b2d, 0x4f96, 0x8e, 0x3a, 0x0d,
            0x6f, 0x72, 0xb9, 0x4a, 0x18);

#define HFP_PIN_HOST   0u
#define HFP_PIN_BRIDGE 1u
#define HFP_PIN_COUNT  2u

#define HFP_CHANNELS    1u
#define HFP_SAMPLE_BITS 16u

/* ------------------------------------------------------------ the format -- */

static NTSTATUS HfpCreateFormatList(WDFDEVICE Device, ACXDATAFORMATLIST *OutList)
{
    KSDATAFORMAT_WAVEFORMATEXTENSIBLE format;
    ACX_DATAFORMAT_CONFIG formatConfig;
    ACX_DATAFORMAT_LIST_CONFIG listConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    ACXDATAFORMAT dataFormat = NULL;
    ACXDATAFORMATLIST list = NULL;
    NTSTATUS status;

    RtlZeroMemory(&format, sizeof(format));
    format.DataFormat.FormatSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    format.DataFormat.SampleSize = HFP_PCM_FRAME_BYTES;
    format.DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    format.DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    format.DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    format.WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    format.WaveFormatExt.Format.nChannels = (WORD)HFP_CHANNELS;
    format.WaveFormatExt.Format.nSamplesPerSec = HFP_PCM_RATE;
    format.WaveFormatExt.Format.wBitsPerSample = (WORD)HFP_SAMPLE_BITS;
    format.WaveFormatExt.Format.nBlockAlign = (WORD)HFP_PCM_FRAME_BYTES;
    format.WaveFormatExt.Format.nAvgBytesPerSec = HFP_PCM_BYTES_PER_SEC;
    format.WaveFormatExt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    format.WaveFormatExt.Samples.wValidBitsPerSample = (WORD)HFP_SAMPLE_BITS;
    format.WaveFormatExt.dwChannelMask = SPEAKER_FRONT_CENTER;
    format.WaveFormatExt.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;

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

/* --------------------------------------------------------------- packets -- */

static VOID HfpFreePackets(PHFP_STREAM Stream)
{
    ULONG i;

    for (i = 0; i < HFP_RT_MAX_PACKETS; i++) {
        if (Stream->Mdls[i] != NULL) {
            IoFreeMdl(Stream->Mdls[i]);
            Stream->Mdls[i] = NULL;
        }
        if (Stream->Raw[i] != NULL) {
            ExFreePoolWithTag(Stream->Raw[i], HFP_POOL_TAG);
            Stream->Raw[i] = NULL;
        }
        Stream->Buffers[i] = NULL;
    }
    if (Stream->Packets != NULL) {
        ExFreePoolWithTag(Stream->Packets, HFP_POOL_TAG);
        Stream->Packets = NULL;
    }
}

/* Takes the ring away from the pump, then frees it. */
static VOID HfpRetirePackets(PHFP_STREAM Stream)
{
    PHFP_ADAPTER adapter = Stream->Adapter;

    if (adapter != NULL) {
        WdfSpinLockAcquire(adapter->StreamLock);
        Stream->Running = FALSE;
        Stream->PacketCount = 0;
        Stream->PacketSize = 0;
        Stream->Gate.Count = 0;
        WdfSpinLockRelease(adapter->StreamLock);
    } else {
        Stream->Running = FALSE;
        Stream->PacketCount = 0;
        Stream->PacketSize = 0;
    }
    HfpFreePackets(Stream);
}

static NTSTATUS HfpEvtStreamAllocateRtPackets(ACXSTREAM AcxStream, ULONG PacketCount,
                                              ULONG PacketSize, PACX_RTPACKET *Packets)
{
    PHFP_STREAM s = HfpGetStream(AcxStream);
    PACX_RTPACKET packets;
    ULONG allocBytes;
    ULONG first;
    ULONG i;

    if (s->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;
    /* Whole frames only, so no sample straddles two packets. */
    if (PacketCount == 0u || PacketCount > HFP_RT_MAX_PACKETS || PacketSize == 0u ||
        (PacketSize % HFP_PCM_FRAME_BYTES) != 0u || PacketSize > (1u << 20))
        return STATUS_INVALID_PARAMETER;

    HfpRetirePackets(s);

    packets = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             sizeof(ACX_RTPACKET) * PacketCount,
                                             HFP_POOL_TAG);
    if (packets == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    s->Packets = packets;

    allocBytes = (ULONG)ROUND_TO_PAGES((SIZE_T)PacketSize);
    first = allocBytes - PacketSize;
    for (i = 0; i < PacketCount; i++) {
        ULONG offset = (i == 0u) ? first : 0u;

        s->Raw[i] = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, allocBytes, HFP_POOL_TAG);
        if (s->Raw[i] == NULL)
            goto fail;
        s->Mdls[i] = IoAllocateMdl(s->Raw[i], allocBytes, FALSE, FALSE, NULL);
        if (s->Mdls[i] == NULL)
            goto fail;
        MmBuildMdlForNonPagedPool(s->Mdls[i]);
        s->Buffers[i] = s->Raw[i] + offset;

        ACX_RTPACKET_INIT(&packets[i]);
        WDF_MEMORY_DESCRIPTOR_INIT_MDL(&packets[i].RtPacketBuffer, s->Mdls[i], allocBytes);
        packets[i].RtPacketOffset = offset;
        packets[i].RtPacketSize = PacketSize;
    }

    WdfSpinLockAcquire(s->Adapter->StreamLock);
    s->PacketCount = PacketCount;
    s->PacketSize = PacketSize;
    s->Position = 0;
    RtlZeroMemory(&s->Gate, sizeof(s->Gate));
    s->Gate.Count = PacketCount;
    WdfSpinLockRelease(s->Adapter->StreamLock);

    *Packets = packets;
    return STATUS_SUCCESS;

fail:
    HfpFreePackets(s);
    return STATUS_INSUFFICIENT_RESOURCES;
}

static VOID HfpEvtStreamFreeRtPackets(ACXSTREAM AcxStream, PACX_RTPACKET Packets,
                                      ULONG PacketCount)
{
    UNREFERENCED_PARAMETER(Packets);
    UNREFERENCED_PARAMETER(PacketCount);
    HfpRetirePackets(HfpGetStream(AcxStream));
}

/* ------------------------------------------------------- stream states -- */

static NTSTATUS HfpEvtStreamPrepareHardware(ACXSTREAM AcxStream)
{
    PHFP_STREAM s = HfpGetStream(AcxStream);
    NTSTATUS status;

    if (s->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    /* Opens the voice link: no connected headset, no stream. */
    status = HfpStreamAcquire(s->Adapter, s);
    if (!NT_SUCCESS(status)) {
        HfpStreamRelease(s->Adapter, s); /* undoes whatever half was taken */
        return status;
    }

    WdfSpinLockAcquire(s->Adapter->StreamLock);
    s->Running = FALSE;
    s->Position = 0;
    s->LastPacketQpc = 0;
    RtlZeroMemory(&s->Gate, sizeof(s->Gate));
    s->Gate.Count = s->PacketCount;
    WdfSpinLockRelease(s->Adapter->StreamLock);
    return STATUS_SUCCESS;
}

static NTSTATUS HfpEvtStreamReleaseHardware(ACXSTREAM AcxStream)
{
    PHFP_STREAM s = HfpGetStream(AcxStream);

    if (s->Adapter == NULL)
        return STATUS_SUCCESS;

    WdfSpinLockAcquire(s->Adapter->StreamLock);
    s->Running = FALSE;
    WdfSpinLockRelease(s->Adapter->StreamLock);

    HfpStreamRelease(s->Adapter, s);
    return STATUS_SUCCESS;
}

static NTSTATUS HfpEvtStreamRun(ACXSTREAM AcxStream)
{
    PHFP_STREAM s = HfpGetStream(AcxStream);
    LARGE_INTEGER now;

    if (s->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    now = KeQueryPerformanceCounter(NULL);
    WdfSpinLockAcquire(s->Adapter->StreamLock);
    hfp_clock_start(&s->Clock, (uint64_t)now.QuadPart);
    s->ResetFifo = TRUE;
    s->Running = TRUE;
    WdfSpinLockRelease(s->Adapter->StreamLock);
    return STATUS_SUCCESS;
}

static NTSTATUS HfpEvtStreamPause(ACXSTREAM AcxStream)
{
    PHFP_STREAM s = HfpGetStream(AcxStream);

    if (s->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(s->Adapter->StreamLock);
    s->Running = FALSE;
    WdfSpinLockRelease(s->Adapter->StreamLock);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------- RT positions -- */

static NTSTATUS HfpEvtStreamGetHwLatency(ACXSTREAM AcxStream, ULONG *FifoSize, ULONG *Delay)
{
    UNREFERENCED_PARAMETER(AcxStream);

    /* The jitter FIFO's fill target, plus a pump period, in 100 ns units. */
    *FifoSize = HFP_FIFO_TARGET;
    *Delay = (ULONG)((ULONGLONG)HFP_FIFO_TARGET * 10000000ull / HFP_PCM_BYTES_PER_SEC) +
             HFP_PUMP_PERIOD_US * 10u;
    return STATUS_SUCCESS;
}

static NTSTATUS HfpEvtStreamGetCurrentPacket(ACXSTREAM AcxStream, PULONG CurrentPacket)
{
    PHFP_STREAM s = HfpGetStream(AcxStream);
    NTSTATUS status = STATUS_SUCCESS;

    if (s->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    /* Monotonic, not reduced modulo the packet count. */
    WdfSpinLockAcquire(s->Adapter->StreamLock);
    if (s->PacketSize == 0u)
        status = STATUS_INVALID_DEVICE_STATE;
    else
        *CurrentPacket = (ULONG)(s->Position / s->PacketSize);
    WdfSpinLockRelease(s->Adapter->StreamLock);
    return status;
}

static NTSTATUS HfpEvtStreamGetCapturePacket(ACXSTREAM AcxStream, PULONG LastCapturePacket,
                                             PULONGLONG QpcPacketStart, PBOOLEAN MoreData)
{
    PHFP_STREAM s = HfpGetStream(AcxStream);
    NTSTATUS status = STATUS_SUCCESS;

    if (s->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    /* The packet before the one being filled; before the first completes this
     * is 0xffffffff, which claims nothing. */
    WdfSpinLockAcquire(s->Adapter->StreamLock);
    if (s->PacketSize == 0u) {
        status = STATUS_INVALID_DEVICE_STATE;
    } else {
        *LastCapturePacket = (ULONG)(s->Position / s->PacketSize) - 1u;
        *QpcPacketStart = s->LastPacketQpc;
    }
    WdfSpinLockRelease(s->Adapter->StreamLock);
    *MoreData = FALSE;
    return status;
}

static NTSTATUS HfpEvtStreamGetPresentationPosition(ACXSTREAM AcxStream,
                                                    PULONGLONG PositionInBlocks,
                                                    PULONGLONG QpcPosition)
{
    PHFP_STREAM s = HfpGetStream(AcxStream);
    LARGE_INTEGER now;

    if (s->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    now = KeQueryPerformanceCounter(NULL);
    WdfSpinLockAcquire(s->Adapter->StreamLock);
    *PositionInBlocks = s->Position / HFP_PCM_FRAME_BYTES;
    WdfSpinLockRelease(s->Adapter->StreamLock);
    *QpcPosition = (ULONGLONG)now.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS HfpEvtStreamSetRenderPacket(ACXSTREAM AcxStream, ULONG Packet, ULONG Flags,
                                            ULONG EosPacketLength)
{
    PHFP_STREAM s = HfpGetStream(AcxStream);
    NTSTATUS status;
    int verdict;

    if (s->Adapter == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    WdfSpinLockAcquire(s->Adapter->StreamLock);
    if (s->PacketSize == 0u) {
        verdict = HFP_RENDER_PACKET_OVERRUN;
    } else {
        verdict = hfp_render_packet_verdict(&s->Gate, (uint32_t)(s->Position / s->PacketSize),
                                            s->Position != 0u, Packet, Flags);
        if (verdict == HFP_RENDER_PACKET_OK)
            hfp_render_packet_accept(&s->Gate, Packet, Flags, EosPacketLength,
                                     s->PacketSize);
    }
    WdfSpinLockRelease(s->Adapter->StreamLock);

    switch (verdict) {
    case HFP_RENDER_PACKET_OK:        status = STATUS_SUCCESS; break;
    case HFP_RENDER_PACKET_LATE:      status = STATUS_DATA_LATE_ERROR; break;
    case HFP_RENDER_PACKET_OVERRUN:   status = STATUS_DATA_OVERRUN; break;
    case HFP_RENDER_PACKET_AFTER_EOS: status = STATUS_INVALID_DEVICE_STATE; break;
    default:                          status = STATUS_INVALID_PARAMETER; break;
    }
    return status;
}

/* ------------------------------------------------------ stream lifetime -- */

static VOID HfpEvtStreamCleanup(WDFOBJECT Object)
{
    PHFP_STREAM s = HfpGetStream((ACXSTREAM)Object);
    PHFP_ADAPTER adapter = s->Adapter;
    BOOLEAN held;

    if (adapter == NULL)
        return;

    /* The pump reaches the stream through these pointers; clear them first. */
    WdfSpinLockAcquire(adapter->StreamLock);
    s->Running = FALSE;
    s->PacketCount = 0;
    s->PacketSize = 0;
    if (adapter->RenderStream == s)
        adapter->RenderStream = NULL;
    if (adapter->CaptureStream == s)
        adapter->CaptureStream = NULL;
    held = s->Opened || s->Pumped;
    WdfSpinLockRelease(adapter->StreamLock);

    /* ACX releases the hardware before it deletes a stream; this is only for
     * a stream that went away without that. */
    if (held && KeGetCurrentIrql() == PASSIVE_LEVEL)
        HfpStreamRelease(adapter, s);

    /* The packets stay: this runs before ACX's own cleanup, which still has
     * their MDLs mapped into the audio engine.  ACX unmaps them and then calls
     * HfpEvtStreamFreeRtPackets. */
    s->Adapter = NULL;
}

/* After ACX's cleanup.  Frees what no HfpEvtStreamFreeRtPackets took. */
static VOID HfpEvtStreamDestroy(WDFOBJECT Object)
{
    HfpFreePackets(HfpGetStream((ACXSTREAM)Object));
}

static NTSTATUS HfpEvtCircuitCreateStream(WDFDEVICE Device, ACXCIRCUIT Circuit, ACXPIN Pin,
                                          PACXSTREAM_INIT StreamInit,
                                          ACXDATAFORMAT StreamFormat,
                                          const GUID *SignalProcessingMode,
                                          ACXOBJECTBAG VarArguments)
{
    PHFP_ADAPTER adapter = HfpGetAdapter(Device);
    ACX_STREAM_CALLBACKS streamCallbacks;
    ACX_RT_STREAM_CALLBACKS rtCallbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    ACXSTREAM stream = NULL;
    PHFP_STREAM s;
    BOOLEAN render;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(SignalProcessingMode);
    UNREFERENCED_PARAMETER(VarArguments);

    if (ReadAcquire(&adapter->Plugged) == 0)
        return STATUS_DEVICE_NOT_READY;
    if (AcxPinGetId(Pin) != HFP_PIN_HOST)
        return STATUS_NOT_SUPPORTED;
    if (AcxDataFormatGetSampleRate(StreamFormat) != HFP_PCM_RATE ||
        AcxDataFormatGetChannelsCount(StreamFormat) != HFP_CHANNELS ||
        AcxDataFormatGetBitsPerSample(StreamFormat) != HFP_SAMPLE_BITS)
        return STATUS_NOT_SUPPORTED;
    render = (Circuit == adapter->RenderCircuit) ? TRUE : FALSE;

    ACX_STREAM_CALLBACKS_INIT(&streamCallbacks);
    streamCallbacks.EvtAcxStreamPrepareHardware = HfpEvtStreamPrepareHardware;
    streamCallbacks.EvtAcxStreamReleaseHardware = HfpEvtStreamReleaseHardware;
    streamCallbacks.EvtAcxStreamRun = HfpEvtStreamRun;
    streamCallbacks.EvtAcxStreamPause = HfpEvtStreamPause;
    status = AcxStreamInitAssignAcxStreamCallbacks(StreamInit, &streamCallbacks);
    if (!NT_SUCCESS(status))
        return status;

    ACX_RT_STREAM_CALLBACKS_INIT(&rtCallbacks);
    rtCallbacks.EvtAcxStreamGetHwLatency = HfpEvtStreamGetHwLatency;
    rtCallbacks.EvtAcxStreamAllocateRtPackets = HfpEvtStreamAllocateRtPackets;
    rtCallbacks.EvtAcxStreamFreeRtPackets = HfpEvtStreamFreeRtPackets;
    rtCallbacks.EvtAcxStreamGetCurrentPacket = HfpEvtStreamGetCurrentPacket;
    rtCallbacks.EvtAcxStreamGetPresentationPosition = HfpEvtStreamGetPresentationPosition;
    if (render)
        rtCallbacks.EvtAcxStreamSetRenderPacket = HfpEvtStreamSetRenderPacket;
    else
        rtCallbacks.EvtAcxStreamGetCapturePacket = HfpEvtStreamGetCapturePacket;
    status = AcxStreamInitAssignAcxRtStreamCallbacks(StreamInit, &rtCallbacks);
    if (!NT_SUCCESS(status))
        return status;

    AcxStreamInitSetAcxRtStreamSupportsNotifications(StreamInit);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, HFP_STREAM);
    attributes.EvtCleanupCallback = HfpEvtStreamCleanup;
    attributes.EvtDestroyCallback = HfpEvtStreamDestroy;
    status = AcxRtStreamCreate(Device, Circuit, &attributes, &StreamInit, &stream);
    if (!NT_SUCCESS(status))
        return status;

    s = HfpGetStream(stream);
    RtlZeroMemory(s, sizeof(*s));
    s->Stream = stream;
    s->Render = render;

    WdfSpinLockAcquire(adapter->StreamLock);
    if (render ? adapter->RenderStream != NULL : adapter->CaptureStream != NULL) {
        status = STATUS_DEVICE_BUSY;
    } else {
        s->Adapter = adapter;
        if (render)
            adapter->RenderStream = s;
        else
            adapter->CaptureStream = s;
    }
    WdfSpinLockRelease(adapter->StreamLock);
    /* On failure ACX deletes the stream; with no adapter its cleanup is a no-op. */
    return status;
}

/* ----------------------------------------------------------------- jacks -- */

static NTSTATUS HfpEvtJackRetrievePresence(ACXJACK Jack, PBOOLEAN IsConnected)
{
    PHFP_JACK_CONTEXT j = HfpGetJack(Jack);

    *IsConnected = (j->Adapter != NULL && ReadAcquire(&j->Adapter->Plugged) != 0) ? TRUE
                                                                                  : FALSE;
    return STATUS_SUCCESS;
}

VOID HfpAcxNotifyJacks(PHFP_ADAPTER Adapter)
{
    if (Adapter->RenderJack != NULL)
        (VOID)AcxJackChangeStateNotification(Adapter->RenderJack);
    if (Adapter->CaptureJack != NULL)
        (VOID)AcxJackChangeStateNotification(Adapter->CaptureJack);
}

/* -------------------------------------------------------------- circuits -- */

static NTSTATUS HfpCreateCircuit(PHFP_ADAPTER Adapter, BOOLEAN Render,
                                 ACXCIRCUIT *OutCircuit, ACXJACK *OutJack)
{
    WDFDEVICE device = Adapter->Device;
    PACXCIRCUIT_INIT init;
    ACX_PIN_CONFIG pinConfig;
    ACX_JACK_CALLBACKS jackCallbacks;
    ACX_JACK_CONFIG jackConfig;
    ACXDATAFORMATLIST formats = NULL;
    ACXPIN pins[HFP_PIN_COUNT];
    WDF_OBJECT_ATTRIBUTES attributes;
    ACXCIRCUIT circuit = NULL;
    ACXJACK jack = NULL;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(renderName, L"Hands-Free Headset");
    DECLARE_CONST_UNICODE_STRING(captureName, L"Hands-Free Headset Microphone");

    init = AcxCircuitInitAllocate(device);
    if (init == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    AcxCircuitInitSetComponentId(init, Render ? &GUID_APPLE_CENTAURI_HFP_RENDER
                                              : &GUID_APPLE_CENTAURI_HFP_CAPTURE);
    status = AcxCircuitInitAssignName(init, Render ? &renderName : &captureName);
    if (!NT_SUCCESS(status))
        goto fail;
    AcxCircuitInitSetCircuitType(init, Render ? AcxCircuitTypeRender : AcxCircuitTypeCapture);
    status = AcxCircuitInitAssignAcxCreateStreamCallback(init, HfpEvtCircuitCreateStream);
    if (!NT_SUCCESS(status))
        goto fail;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = AcxCircuitCreate(device, &attributes, &init, &circuit);
    if (!NT_SUCCESS(status))
        goto fail;
    init = NULL; /* consumed */

    status = HfpCreateFormatList(device, &formats);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 0: the host pin. */
    ACX_PIN_CONFIG_INIT_ID(&pinConfig, HFP_PIN_HOST);
    pinConfig.Type = Render ? AcxPinTypeSink : AcxPinTypeSource;
    pinConfig.Communication = AcxPinCommunicationSink;
    pinConfig.Category = &KSCATEGORY_AUDIO;
    pinConfig.MaxStreams = 1u;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attributes, &pinConfig, &pins[0]);
    if (!NT_SUCCESS(status))
        return status;
    status = AcxPinAssignModeDataFormatList(pins[0], &AUDIO_SIGNALPROCESSINGMODE_DEFAULT,
                                            formats);
    if (!NT_SUCCESS(status))
        return status;

    /* Pin 1: the bridge to the headset. */
    ACX_PIN_CONFIG_INIT_ID(&pinConfig, HFP_PIN_BRIDGE);
    pinConfig.Type = Render ? AcxPinTypeSource : AcxPinTypeSink;
    pinConfig.Communication = AcxPinCommunicationNone;
    pinConfig.Category = Render ? &KSNODETYPE_HEADSET_SPEAKERS
                                : &KSNODETYPE_HEADSET_MICROPHONE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = circuit;
    status = AcxPinCreate(circuit, &attributes, &pinConfig, &pins[1]);
    if (!NT_SUCCESS(status))
        return status;

    /* A wireless headset: no colour, no place on the chassis. */
    ACX_JACK_CALLBACKS_INIT(&jackCallbacks);
    jackCallbacks.EvtAcxJackRetrievePresenceState = HfpEvtJackRetrievePresence;
    ACX_JACK_CONFIG_INIT(&jackConfig);
    jackConfig.Flags = AcxJackConfigJackDetection;
    jackConfig.Callbacks = &jackCallbacks;
    jackConfig.Description.ChannelMapping = SPEAKER_FRONT_CENTER;
    jackConfig.Description.Color = 0x00000000u;
    jackConfig.Description.ConnectionType = AcxConnTypeOtherDigital;
    jackConfig.Description.GeoLocation = AcxGeoLocNotApplicable;
    jackConfig.Description.GenLocation = AcxGenLocSeparate;
    jackConfig.Description.PortConnection = AcxPortConnJack;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, HFP_JACK_CONTEXT);
    attributes.ParentObject = pins[1];
    status = AcxJackCreate(pins[1], &attributes, &jackConfig, &jack);
    if (!NT_SUCCESS(status))
        return status;
    HfpGetJack(jack)->Adapter = Adapter;
    status = AcxPinAddJacks(pins[1], &jack, 1u);
    if (!NT_SUCCESS(status))
        return status;

    status = AcxCircuitAddPins(circuit, pins, HFP_PIN_COUNT);
    if (!NT_SUCCESS(status))
        return status;
    status = AcxDeviceAddCircuit(device, circuit);
    if (!NT_SUCCESS(status))
        return status;

    *OutCircuit = circuit;
    *OutJack = jack;
    return STATUS_SUCCESS;

fail:
    if (init != NULL)
        AcxCircuitInitFree(init);
    return status;
}

NTSTATUS HfpAcxCreateCircuits(PHFP_ADAPTER Adapter)
{
    NTSTATUS status;

    /* Device-scoped: a second PrepareHardware must not publish them twice. */
    if (Adapter->RenderCircuit == NULL) {
        status = HfpCreateCircuit(Adapter, TRUE, &Adapter->RenderCircuit, &Adapter->RenderJack);
        if (!NT_SUCCESS(status))
            return status;
    }
    if (Adapter->CaptureCircuit == NULL) {
        status = HfpCreateCircuit(Adapter, FALSE, &Adapter->CaptureCircuit,
                                  &Adapter->CaptureJack);
        if (!NT_SUCCESS(status))
            return status;
    }
    return STATUS_SUCCESS;
}
