/* SPDX-License-Identifier: MIT */
#include "AppleDpAudio.h"

#include <ntstrsafe.h>
#include <string.h>

/* ---- MMIO callbacks for AppleDpAdmacCore ---- */

static uint32_t DpMmioRead32(void *Ctx, uint32_t Offset)
{
    volatile UINT32 *Base = (volatile UINT32 *)Ctx;
    return READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Base + Offset));
}

static void DpMmioWrite32(void *Ctx, uint32_t Offset, uint32_t Value)
{
    volatile UINT32 *Base = (volatile UINT32 *)Ctx;
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Base + Offset), Value);
}

static const struct dp_admac_mmio_ops g_DpMmioOps = {
    DpMmioRead32,
    DpMmioWrite32
};

/* ---- T8110 isoc-dart SID 30 mapper ---- */

static VOID DpDartFlushSid(volatile UINT32 *DartVa, ULONG Sid)
{
    ULONG i;

    if (DartVa == NULL)
        return;
    DpMmioWrite32((void *)DartVa, DART_T8110_TLB_OP,
                  DART_T8110_TLB_OP_FLUSH_SID | (Sid & 0xFFu));
    for (i = 0; i < 4096u; ++i) {
        if ((DpMmioRead32((void *)DartVa, DART_T8110_TLB_OP) & DART_T8110_TLB_OP_BUSY) == 0u)
            break;
        KeStallExecutionProcessor(1);
    }
}

static PVOID DpAllocAligned16K(ULONG Bytes, PVOID *RawOut, PHYSICAL_ADDRESS *PaOut)
{
    PHYSICAL_ADDRESS LowAddr, HighAddr, Boundary, RawPa;
    PVOID Raw;
    ULONG_PTR Misalign, Offset;

    LowAddr.QuadPart = 0;
    HighAddr.QuadPart = DP_AUDIO_DART_MAX_PA; /* RAM starts above 1 TiB on these SoCs */
    Boundary.QuadPart = 0;

    Raw = MmAllocateContiguousMemorySpecifyCache(
        Bytes + DP_AUDIO_DART_PAGE_SIZE, LowAddr, HighAddr, Boundary, MmNonCached);
    if (Raw == NULL)
        return NULL;

    RawPa = MmGetPhysicalAddress(Raw);
    Misalign = (ULONG_PTR)((UINT64)RawPa.QuadPart & (DP_AUDIO_DART_PAGE_SIZE - 1u));
    Offset = (Misalign == 0u) ? 0u : (DP_AUDIO_DART_PAGE_SIZE - Misalign);

    *RawOut = Raw;
    PaOut->QuadPart = RawPa.QuadPart + (LONGLONG)Offset;
    return (PUCHAR)Raw + Offset;
}

static VOID DpDartProgramSid30(PDP_AUDIO_PORT Port)
{
    UINT64 *L1;
    UINT64 *L2;
    ULONG NumPages;
    ULONG i;
    UINT64 BasePa;
    UINT32 Ttbr;

    if (Port == NULL || Port->DartVa == NULL || !Port->Ring.Mapped ||
        Port->Ring.L1Va == NULL || Port->Ring.L2Va == NULL) {
        return;
    }

    L1 = (UINT64 *)Port->Ring.L1Va;
    L2 = (UINT64 *)Port->Ring.L2Va;
    RtlZeroMemory(L1, DP_AUDIO_DART_PAGE_SIZE);
    RtlZeroMemory(L2, DP_AUDIO_DART_PAGE_SIZE);

    /* T8110 2-level 36-bit walk: IOVA 0x00100000 -> L1[0], L2[64..].
     * Table PTE: ((pa >> 14) << 10) | VALID.
     * Leaf  PTE: ((pa >> 14) << 10) | SP_END(0xfff << 40) | VALID. */
    L1[0] = (((UINT64)Port->Ring.L2Pa.QuadPart >> DART_T8110_PTE_PA_SHIFT) << DART_T8110_PTE_OFFSET_SHIFT) |
            DART_T8110_PTE_VALID;

    NumPages = (Port->Ring.RingBytes + DP_AUDIO_DART_PAGE_SIZE - 1u) / DP_AUDIO_DART_PAGE_SIZE;
    BasePa = (UINT64)Port->Ring.RingPa.QuadPart;
    for (i = 0; i < NumPages && (64u + i) < (DP_AUDIO_DART_PAGE_SIZE / sizeof(UINT64)); ++i) {
        UINT64 PagePa = BasePa + (UINT64)i * DP_AUDIO_DART_PAGE_SIZE;
        L2[64u + i] = ((PagePa >> DART_T8110_PTE_PA_SHIFT) << DART_T8110_PTE_OFFSET_SHIFT) |
                      DART_T8110_PTE_SP_END_FULL | DART_T8110_PTE_VALID;
    }

    KeMemoryBarrier();

    Ttbr = (UINT32)(((UINT64)Port->Ring.L1Pa.QuadPart >> DART_T8110_TTBR_PA_SHIFT) << DART_T8110_TTBR_FIELD_SHIFT) |
           DART_T8110_TTBR_VALID;
    DpMmioWrite32((void *)Port->DartVa, DART_T8110_TTBR(DP_AUDIO_ISOC_DART_SID), Ttbr);
    DpMmioWrite32((void *)Port->DartVa, DART_T8110_TCR(DP_AUDIO_ISOC_DART_SID),
                  DART_T8110_TCR_TXEN);
    DpMmioWrite32((void *)Port->DartVa, DART_T8110_STREAM_ENABLE,
                  DpMmioRead32((void *)Port->DartVa, DART_T8110_STREAM_ENABLE) |
                      (UINT32_C(1) << DP_AUDIO_ISOC_DART_SID));
    KeMemoryBarrier();
    DpDartFlushSid(Port->DartVa, DP_AUDIO_ISOC_DART_SID);
}

/* TRUE once the domain reports the state it was asked for. */
static BOOLEAN DpPmgrSetPower(volatile UINT32 *PmgrVa, BOOLEAN On)
{
    ULONG i;
    UINT32 Val;
    UINT32 Target = On ? 0xfu : 0x0u;

    if (PmgrVa == NULL)
        return FALSE;
    Val = DpMmioRead32((void *)PmgrVa, 0u);
    Val = (Val & ~0xfu) | Target;
    DpMmioWrite32((void *)PmgrVa, 0u, Val);
    for (i = 0; i < 1000u; ++i) {
        UINT32 Cur = (DpMmioRead32((void *)PmgrVa, 0u) >> 4) & 0xfu;
        if (Cur == Target)
            return TRUE;
        KeStallExecutionProcessor(5);
    }
    return FALSE;
}

/* Power the port's audio DMA. Nothing may touch the DMA, its control block or its DART
 * while Powered is FALSE: an unpowered access is an SError. */
static NTSTATUS DpAudioPortPowerUp(PDP_AUDIO_PORT Port)
{
    ULONG i;

    if (!DpPmgrSetPower(Port->PmgrVa, TRUE)) {
        Port->Powered = FALSE;
        return STATUS_DEVICE_POWER_FAILURE;
    }
    if (!Port->Powered) {
        /* A fresh controller: no channel interrupt may be open before a stream. */
        for (i = 0; i < DP_ADMAC_IRQ_OUTPUTS; ++i)
            DpMmioWrite32((void *)Port->AdmacVa, DP_ADMAC_REG_CH_INTMASK(i), 0u);
        KeMemoryBarrier();
        Port->Powered = TRUE;
    }
    return STATUS_SUCCESS;
}

static VOID DpAudioPublishTelemetry(PDP_AUDIO_PORT Port)
{
    const struct { PCWSTR Name; ULONG Value; } Values[] = {
        { L"Connected",      (ULONG)Port->SinkConnected },
        { L"Powered",        Port->Powered ? 1u : 0u },
        { L"Starts",         Port->Starts },
        { L"StartStatus",    Port->StartStatus },
        { L"Periods",        (ULONG)Port->PeriodsCompleted },
        { L"PeriodBytes",    Port->PeriodBytes },
        { L"DmaErrors",      Port->DmaErrors },
        { L"LastErrorCause", Port->LastErrorCause },
        { L"UnderrunChunks", Port->Render.UnderrunChunks },
    };
    WDFKEY Key = NULL;
    ULONG i;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL ||
        !NT_SUCCESS(WdfDeviceOpenRegistryKey(Port->Device->WdfDevice, PLUGPLAY_REGKEY_DEVICE,
                                             KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key)))
        return;
    for (i = 0; i < ARRAYSIZE(Values); ++i) {
        DECLARE_UNICODE_STRING_SIZE(Name, 48);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%u%ws", Port->PortIndex,
                                              Values[i].Name)))
            (VOID)WdfRegistryAssignULong(Key, &Name, Values[i].Value);
    }
    WdfRegistryClose(Key);
}

/* ---- Bridge communication with AppleDisplayExtSession ---- */

static NTSTATUS DpAudioSendAvOp(PDP_AUDIO_PORT Port,
                                AURORA_DCP_AV_AUDIO_MSG_KIND Kind,
                                enum asi_dcp_av_link_op LinkOp,
                                BOOLEAN PowerHold)
{
    AURORA_DCP_AV_AUDIO_CALLBACK_MSG Msg;

    if (Port == NULL || Port->Device == NULL || Port->Device->AvCallbackObj == NULL)
        return STATUS_DEVICE_NOT_READY;

    RtlZeroMemory(&Msg, sizeof(Msg));
    Msg.Magic = AURORA_DCP_AV_AUDIO_MAGIC;
    Msg.Version = AURORA_DCP_EXT_VERSION;
    Msg.Kind = (uint32_t)Kind;
    Msg.PortIndex = Port->PortIndex;
    Msg.LinkOp = (uint32_t)LinkOp;
    Msg.Format = ASI_DCP_AV_FMT_LPCM;
    Msg.Channels = Port->Channels ? Port->Channels : 2u;
    Msg.SampleBits = Port->SampleBits ? Port->SampleBits : 24u;
    Msg.SampleRate = Port->SampleRate ? Port->SampleRate : 48000u;
    Msg.PowerHold = PowerHold ? 1u : 0u;
    Msg.Status = -1;

    ExNotifyCallback(Port->Device->AvCallbackObj, &Msg, NULL);
    return (Msg.Status == 0) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

static VOID DpAudioAvCallback(PVOID CallbackContext, PVOID Argument1, PVOID Argument2)
{
    PDP_AUDIO_DEVICE Dev = (PDP_AUDIO_DEVICE)CallbackContext;
    AURORA_DCP_AV_AUDIO_CALLBACK_MSG *Msg = (AURORA_DCP_AV_AUDIO_CALLBACK_MSG *)Argument1;

    UNREFERENCED_PARAMETER(Argument2);

    if (Dev == NULL || Msg == NULL ||
        Msg->Magic != AURORA_DCP_AV_AUDIO_MAGIC ||
        Msg->Version != AURORA_DCP_EXT_VERSION ||
        Msg->PortIndex >= DP_AUDIO_MAX_PORTS) {
        return;
    }

    if (Msg->Kind == AURORA_DCP_AV_MSG_SINK_PLUG) {
        DpAudioPortUpdateJackState(&Dev->Ports[Msg->PortIndex], TRUE);
    } else if (Msg->Kind == AURORA_DCP_AV_MSG_SINK_UNPLUG) {
        DpAudioPortUpdateJackState(&Dev->Ports[Msg->PortIndex], FALSE);
    }
}

VOID DpAudioPortUpdateJackState(PDP_AUDIO_PORT Port, BOOLEAN Connected)
{
    LONG Prev;

    if (Port == NULL || !Port->Present)
        return;

    if (Connected && InterlockedCompareExchange(&Port->SinkConnected, 0, 0) == 0)
        Port->SinkConnectMs = KeQueryInterruptTime() / 10000u;
    Prev = InterlockedExchange(&Port->SinkConnected, Connected ? 1 : 0);
    if ((Prev != 0) != (Connected != FALSE)) {
        DpAudioAcxNotifyJackChange(Port, Connected);
        DpAudioPublishTelemetry(Port);
    }
}

/* ---- Ring allocation + stream start/stop ---- */

NTSTATUS DpAudioPortConfigureRing(PDP_AUDIO_PORT Port, ULONG PeriodBytes)
{
    ULONG TotalBytes;

    if (Port == NULL || !Port->Present || PeriodBytes == 0u ||
        (PeriodBytes % DP_AUDIO_CLIENT_FRAME_BYTES) != 0u || PeriodBytes > 256u * 1024u)
        return STATUS_INVALID_PARAMETER;

    DpAudioPortReleaseRing(Port);

    TotalBytes = PeriodBytes * DP_AUDIO_DMA_PERIODS;
    TotalBytes = (TotalBytes + DP_AUDIO_DART_PAGE_SIZE - 1u) & ~(DP_AUDIO_DART_PAGE_SIZE - 1u);
    if (TotalBytes > 2u * 1024u * 1024u)
        return STATUS_INSUFFICIENT_RESOURCES;

    Port->Ring.RingVa = DpAllocAligned16K(TotalBytes, &Port->Ring.RingRawVa, &Port->Ring.RingPa);
    Port->Ring.L1Va = DpAllocAligned16K(DP_AUDIO_DART_PAGE_SIZE, &Port->Ring.L1RawVa, &Port->Ring.L1Pa);
    Port->Ring.L2Va = DpAllocAligned16K(DP_AUDIO_DART_PAGE_SIZE, &Port->Ring.L2RawVa, &Port->Ring.L2Pa);

    if (Port->Ring.RingVa == NULL || Port->Ring.L1Va == NULL || Port->Ring.L2Va == NULL) {
        DpAudioPortReleaseRing(Port);
        Port->StartStatus = (ULONG)STATUS_INSUFFICIENT_RESOURCES;
        DpAudioPublishTelemetry(Port);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(Port->Ring.RingVa, TotalBytes);
    Port->Ring.RingBytes = TotalBytes;
    Port->Ring.IovaBase = DP_AUDIO_RING_IOVA_BASE;
    Port->Ring.Mapped = TRUE;
    Port->PeriodBytes = PeriodBytes;

    /* The DART is programmed as the stream starts, once the block is powered. */
    return STATUS_SUCCESS;
}

VOID DpAudioPortReleaseRing(PDP_AUDIO_PORT Port)
{
    if (Port == NULL)
        return;

    DpAudioPortStopStream(Port);

    if (Port->Ring.RingRawVa != NULL) {
        MmFreeContiguousMemory(Port->Ring.RingRawVa);
        Port->Ring.RingRawVa = NULL;
        Port->Ring.RingVa = NULL;
    }
    if (Port->Ring.L1RawVa != NULL) {
        MmFreeContiguousMemory(Port->Ring.L1RawVa);
        Port->Ring.L1RawVa = NULL;
        Port->Ring.L1Va = NULL;
    }
    if (Port->Ring.L2RawVa != NULL) {
        MmFreeContiguousMemory(Port->Ring.L2RawVa);
        Port->Ring.L2RawVa = NULL;
        Port->Ring.L2Va = NULL;
    }
    Port->Ring.Mapped = FALSE;
    Port->Ring.RingBytes = 0u;
    Port->PeriodBytes = 0u;
}

static NTSTATUS DpAudioLinkOp(PDP_AUDIO_PORT Port, enum asi_dcp_av_link_op Op)
{
    return DpAudioSendAvOp(Port, AURORA_DCP_AV_MSG_LINK_OP, Op, TRUE);
}

/* Open the sink's audio service and prepare its link for the stream's format. */
static NTSTATUS DpAudioPortPrepareLink(PDP_AUDIO_PORT Port)
{
    NTSTATUS Status = STATUS_DEVICE_NOT_CONNECTED;
    LARGE_INTEGER Delay;
    ULONGLONG Elapsed;
    ULONG Try;

    if (InterlockedCompareExchange(&Port->SinkConnected, 0, 0) == 0)
        return STATUS_DEVICE_NOT_CONNECTED;

    Elapsed = KeQueryInterruptTime() / 10000u - Port->SinkConnectMs;
    if (Elapsed < DP_AUDIO_SINK_SETTLE_MS) {
        Delay.QuadPart = -(LONGLONG)((DP_AUDIO_SINK_SETTLE_MS - Elapsed) * 10000u);
        KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }

    for (Try = 0; Try < DP_AUDIO_LINK_RETRIES; ++Try) {
        if (InterlockedCompareExchange(&Port->SinkConnected, 0, 0) == 0)
            return STATUS_DEVICE_NOT_CONNECTED;
        Status = DpAudioLinkOp(Port, ASI_DCP_AV_OP_OPEN);
        if (NT_SUCCESS(Status)) {
            Port->LinkOpen = TRUE;
            Status = DpAudioLinkOp(Port, ASI_DCP_AV_OP_PREPARE);
            if (NT_SUCCESS(Status)) {
                Port->LinkPrepared = TRUE;
                return STATUS_SUCCESS;
            }
            (VOID)DpAudioLinkOp(Port, ASI_DCP_AV_OP_CLOSE);
            Port->LinkOpen = FALSE;
        }
        Delay.QuadPart = -(LONGLONG)(DP_AUDIO_LINK_RETRY_MS * 10000u);
        KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
    return Status;
}

/* StreamLock held. The DMA runs before the link starts, as the link takes samples at
 * once; and the link is stopped before the DMA. */
NTSTATUS DpAudioPortStartStream(PDP_AUDIO_PORT Port, ULONG SampleRate,
                                ULONG Channels, ULONG SampleBits)
{
    NTSTATUS Status;
    int rc;

    if (Port == NULL || !Port->Present || Port->AdmacVa == NULL || !Port->Ring.Mapped)
        return STATUS_DEVICE_NOT_READY;

    DpAudioPortStopStream(Port);

    Port->SampleRate = SampleRate;
    Port->Channels = Channels;
    Port->SampleBits = SampleBits;
    Port->Starts++;

    Status = DpAudioPortPowerUp(Port);
    if (!NT_SUCCESS(Status))
        goto done;
    Status = DpAudioPortPrepareLink(Port);
    if (!NT_SUCCESS(Status))
        goto done;

    DpDartProgramSid30(Port);
    RtlZeroMemory(Port->Ring.RingVa, Port->Ring.RingBytes);
    KeMemoryBarrier();

    WdfSpinLockAcquire(Port->HwLock);
    Port->PeriodsCompleted = 0;
    Port->Restarts = 0;
    InterlockedExchange(&Port->PendingCause, 0);
    dp_admac_configure_tx0(&g_DpMmioOps, (void *)Port->AdmacVa, 32u);
    dp_admac_apply_control_tunables(
        Port->CedVa ? &g_DpMmioOps : NULL, (void *)Port->CedVa,
        Port->SswVa ? &g_DpMmioOps : NULL, (void *)Port->SswVa,
        Port->HasTunables ? &Port->Tunables : NULL);
    rc = dp_admac_start_cyclic(&g_DpMmioOps, (void *)Port->AdmacVa, &Port->AdmacState,
                               Port->Ring.IovaBase,
                               Port->PeriodBytes * DP_AUDIO_DMA_PERIODS, Port->PeriodBytes);
    WdfSpinLockRelease(Port->HwLock);
    if (rc != 0) {
        Status = STATUS_UNSUCCESSFUL;
        goto done;
    }

    Status = DpAudioLinkOp(Port, ASI_DCP_AV_OP_START);
    if (NT_SUCCESS(Status)) {
        Port->LinkStarted = TRUE;
        (VOID)DpAudioLinkOp(Port, ASI_DCP_AV_OP_QUERY);
    }

done:
    Port->StartStatus = (ULONG)Status;
    if (!NT_SUCCESS(Status))
        DpAudioPortStopStream(Port);
    DpAudioPublishTelemetry(Port);
    return Status;
}

VOID DpAudioPortStopStream(PDP_AUDIO_PORT Port)
{
    BOOLEAN Ran;

    if (Port == NULL || !Port->Present)
        return;

    Ran = Port->LinkPrepared;
    if (Port->LinkStarted) {
        (VOID)DpAudioLinkOp(Port, ASI_DCP_AV_OP_QUERY);
        (VOID)DpAudioLinkOp(Port, ASI_DCP_AV_OP_STOP);
        Port->LinkStarted = FALSE;
    }

    WdfSpinLockAcquire(Port->HwLock);
    if (Port->AdmacVa != NULL && Port->Powered &&
        (Port->AdmacState.running || Port->AdmacState.error)) {
        dp_admac_stop(&g_DpMmioOps, (void *)Port->AdmacVa, &Port->AdmacState);
        Port->AdmacState.error = false;
    }
    WdfSpinLockRelease(Port->HwLock);

    if (Port->LinkPrepared) {
        (VOID)DpAudioLinkOp(Port, ASI_DCP_AV_OP_UNPREPARE);
        Port->LinkPrepared = FALSE;
    }
    if (Port->LinkOpen) {
        (VOID)DpAudioLinkOp(Port, ASI_DCP_AV_OP_CLOSE);
        Port->LinkOpen = FALSE;
    }
    if (Ran)
        DpAudioPublishTelemetry(Port);
}

/* ---- Interrupt ISR & DPC ---- */

static PDP_AUDIO_PORT DpAudioPortFromInterrupt(WDFINTERRUPT Interrupt)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext(WdfInterruptGetDevice(Interrupt));
    ULONG i;

    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        if (Dev->Ports[i].Interrupt == Interrupt)
            return &Dev->Ports[i];
    }
    return NULL;
}

static BOOLEAN DpAudioEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDP_AUDIO_PORT Port = DpAudioPortFromInterrupt(Interrupt);
    uint32_t Cause = 0u;

    UNREFERENCED_PARAMETER(MessageID);

    if (Port == NULL || Port->AdmacVa == NULL || !Port->Powered)
        return FALSE;

    /* The line is level-high: everything that holds it up is acknowledged here. */
    if (!dp_admac_ack_irq(&g_DpMmioOps, (void *)Port->AdmacVa,
                          Port->AdmacState.irq_index, &Cause))
        return FALSE;
    if (Cause != 0u) {
        InterlockedOr(&Port->PendingCause, (LONG)Cause);
        WdfInterruptQueueDpcForIsr(Interrupt);
    }
    return TRUE;
}

static VOID DpAudioEvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    PDP_AUDIO_PORT Port = DpAudioPortFromInterrupt(Interrupt);
    ULONG Done[DP_ADMAC_REPORT_SLOTS];
    ULONG DoneCount = 0u;
    ACXSTREAM Stream = NULL;
    LARGE_INTEGER Qpc;
    UINT32 Cause, Completed, i;

    UNREFERENCED_PARAMETER(AssociatedObject);

    if (Port == NULL || Port->AdmacVa == NULL || !Port->Powered)
        return;

    Qpc = KeQueryPerformanceCounter(NULL);
    WdfSpinLockAcquire(Port->HwLock);
    Cause = (UINT32)InterlockedExchange(&Port->PendingCause, 0);
    Completed = dp_admac_handle_cause(&g_DpMmioOps, (void *)Port->AdmacVa,
                                      &Port->AdmacState, Cause);
    for (i = 0; i < Completed; ++i) {
        ULONG Packet;
        Port->PeriodsCompleted++;
        if (DpAudioRenderPeriodLocked(Port, (ULONGLONG)Qpc.QuadPart, &Packet) &&
            DoneCount < ARRAYSIZE(Done))
            Done[DoneCount++] = Packet;
    }
    if (Port->AdmacState.error && !Port->AdmacState.running &&
        Port->Restarts < DP_AUDIO_MAX_RESTARTS) {
        /* The client's clock must not stand still: begin the ring again. */
        Port->DmaErrors++;
        Port->LastErrorCause = Port->AdmacState.error_cause;
        Port->Restarts++;
        Port->PeriodsCompleted = 0;
        RtlZeroMemory(Port->Ring.RingVa, Port->Ring.RingBytes);
        KeMemoryBarrier();
        (VOID)dp_admac_start_cyclic(&g_DpMmioOps, (void *)Port->AdmacVa,
                                    &Port->AdmacState, Port->Ring.IovaBase,
                                    Port->PeriodBytes * DP_AUDIO_DMA_PERIODS,
                                    Port->PeriodBytes);
    }
    if (DoneCount != 0u && Port->ActiveStream != NULL) {
        Stream = Port->ActiveStream;
        WdfObjectReference(Stream);
    }
    WdfSpinLockRelease(Port->HwLock);

    if (Stream != NULL) {
        for (i = 0; i < DoneCount; ++i)
            (VOID)AcxRtStreamNotifyPacketComplete(Stream, Done[i], (ULONGLONG)Qpc.QuadPart);
        WdfObjectDereference(Stream);
    }
}

/* ---- Diagnostics ---- */

static VOID DpAudioRecordDiag(WDFDEVICE Device, ULONG Stage, NTSTATUS Status)
{
    WDFKEY Key = NULL;
    DECLARE_CONST_UNICODE_STRING(StageName, L"DpAudioStage");
    DECLARE_CONST_UNICODE_STRING(StatusName, L"DpAudioStatus");

    if (Device == NULL)
        return;
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        (VOID)WdfRegistryAssignULong(Key, &StageName, Stage);
        (VOID)WdfRegistryAssignULong(Key, &StatusName, (ULONG)Status);
        WdfRegistryClose(Key);
    }
}

/* ---- KMDF PnP & Power callbacks (S0ix + S4 safe) ---- */

static NTSTATUS DpAudioEvtPrepareHardware(WDFDEVICE Device,
                                         WDFCMRESLIST ResourcesRaw,
                                         WDFCMRESLIST ResourcesTranslated)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext(Device);
    ULONG Count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG MemIdx = 0u;
    ULONG IrqIdx = 0u;
    ULONG PortMask = 0x3u;
    ULONG PortOrder[DP_AUDIO_MAX_PORTS] = { 0u, 1u };
    ULONG PortGroups = 0u;
    ULONG HandoffDesc = MAXULONG;
    ULONG i;

    /* Pass 1: locate the 64 KiB 'DPAU' tunables handoff page so we know PortMask. */
    for (i = 0; i < Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (Desc == NULL || Desc->Type != CmResourceTypeMemory ||
            Desc->u.Memory.Length != AURORA_DPAU_HANDOFF_SIZE)
            continue;
        {
            PVOID Map = MmMapIoSpaceEx(Desc->u.Memory.Start, Desc->u.Memory.Length,
                                       PAGE_READONLY);
            if (Map != NULL) {
                const AURORA_DPAU_HANDOFF_HEADER *Hdr = (const AURORA_DPAU_HANDOFF_HEADER *)Map;
                if (Hdr->Magic == AURORA_DPAU_HANDOFF_MAGIC &&
                    Hdr->Version == AURORA_DPAU_HANDOFF_VERSION &&
                    Hdr->SectionCount <= AURORA_DPAU_MAX_SECTIONS &&
                    Hdr->TotalBytes <= AURORA_DPAU_HANDOFF_SIZE) {
                    const AURORA_DPAU_SECTION *Secs =
                        (const AURORA_DPAU_SECTION *)((const UCHAR *)Map + sizeof(*Hdr));
                    ULONG s;
                    if (Hdr->PortMask != 0u)
                        PortMask = Hdr->PortMask;
                    for (s = 0u; s < Hdr->SectionCount; ++s) {
                        ULONG p = Secs[s].Port;
                        ULONG off = Secs[s].Offset;
                        ULONG len = Secs[s].Length;
                        ULONG n;
                        if (p >= DP_AUDIO_MAX_PORTS || off > AURORA_DPAU_HANDOFF_SIZE ||
                            len > AURORA_DPAU_HANDOFF_SIZE - off)
                            continue;
                        n = len / sizeof(AURORA_DPAU_TUNABLE_ENTRY);
                        if (n > AURORA_DPAU_MAX_TUNABLES)
                            n = AURORA_DPAU_MAX_TUNABLES;
                        if (Secs[s].Type == AURORA_DPAU_SEC_CED_TUNABLES) {
                            RtlCopyMemory(Dev->Ports[p].Tunables.Ced,
                                          (const UCHAR *)Map + off,
                                          n * sizeof(AURORA_DPAU_TUNABLE_ENTRY));
                            Dev->Ports[p].Tunables.CedCount = n;
                            Dev->Ports[p].HasTunables = TRUE;
                        } else if (Secs[s].Type == AURORA_DPAU_SEC_SSW_TUNABLES) {
                            RtlCopyMemory(Dev->Ports[p].Tunables.Ssw,
                                          (const UCHAR *)Map + off,
                                          n * sizeof(AURORA_DPAU_TUNABLE_ENTRY));
                            Dev->Ports[p].Tunables.SswCount = n;
                            Dev->Ports[p].HasTunables = TRUE;
                        }
                    }
                    HandoffDesc = i;
                    MmUnmapIoSpace(Map, Desc->u.Memory.Length);
                    break;
                }
                MmUnmapIoSpace(Map, Desc->u.Memory.Length);
            }
        }
    }

    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        if ((PortMask & (1u << i)) != 0u)
            PortOrder[PortGroups++] = i;
    }

    /* Pass 2: map 5 MMIO windows and bind 1 interrupt per active port in mask order:
     *   [0] admac-dispextN, [1] dart-dispextN-isoc, [2] cedN, [3] sswN, [4] pmgrN */
    for (i = 0; i < Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (Desc == NULL)
            continue;
        if (Desc->Type == CmResourceTypeInterrupt) {
            if (IrqIdx < PortGroups) {
                PDP_AUDIO_PORT Port = &Dev->Ports[PortOrder[IrqIdx]];
                WDF_INTERRUPT_CONFIG IntCfg;
                WDF_OBJECT_ATTRIBUTES Attrs;
                NTSTATUS IrqStatus;

                WDF_INTERRUPT_CONFIG_INIT(&IntCfg, DpAudioEvtInterruptIsr, DpAudioEvtInterruptDpc);
                IntCfg.InterruptRaw = WdfCmResourceListGetDescriptor(ResourcesRaw, i);
                IntCfg.InterruptTranslated = Desc;
                WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
                IrqStatus = WdfInterruptCreate(Device, &IntCfg, &Attrs, &Port->Interrupt);
                if (!NT_SUCCESS(IrqStatus)) {
                    DpAudioRecordDiag(Device, 0x21u, IrqStatus);
                    return IrqStatus;
                }
            }
            IrqIdx++;
            continue;
        }
        if (Desc->Type != CmResourceTypeMemory || i == HandoffDesc)
            continue;

        {
            ULONG Group = MemIdx / 5u;
            ULONG Slot = MemIdx % 5u;
            MemIdx++;
            if (Group < PortGroups) {
                PDP_AUDIO_PORT Port = &Dev->Ports[PortOrder[Group]];
                PVOID Va = MmMapIoSpaceEx(Desc->u.Memory.Start, Desc->u.Memory.Length,
                                          PAGE_READWRITE | PAGE_NOCACHE);
                if (Va == NULL) {
                    DpAudioRecordDiag(Device, 0x22u, STATUS_INSUFFICIENT_RESOURCES);
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
                switch (Slot) {
                case 0: Port->AdmacVa = (volatile UINT32 *)Va; Port->AdmacLen = Desc->u.Memory.Length; break;
                case 1: Port->DartVa  = (volatile UINT32 *)Va; Port->DartLen  = Desc->u.Memory.Length; break;
                case 2: Port->CedVa   = (volatile UINT32 *)Va; Port->CedLen   = Desc->u.Memory.Length; break;
                case 3: Port->SswVa   = (volatile UINT32 *)Va; Port->SswLen   = Desc->u.Memory.Length; break;
                case 4: Port->PmgrVa  = (volatile UINT32 *)Va; Port->PmgrLen  = Desc->u.Memory.Length;
                        Port->Present = TRUE;
                        break;
                }
            }
        }
    }

    if (!Dev->CircuitsCreated) {
        NTSTATUS AcxStatus = DpAudioAcxCreateCircuits(Dev);
        if (!NT_SUCCESS(AcxStatus)) {
            DpAudioRecordDiag(Device, 0x20u, AcxStatus);
            return AcxStatus;
        }
        Dev->CircuitsCreated = TRUE;
    }

    Dev->HardwareReady = TRUE;
    DpAudioRecordDiag(Device, 0x30u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext(Device);
    ULONG i;

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    Dev->HardwareReady = FALSE;
    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        PDP_AUDIO_PORT Port = &Dev->Ports[i];
        DpAudioPortReleaseRing(Port);
        if (Port->AdmacVa) { MmUnmapIoSpace((PVOID)Port->AdmacVa, Port->AdmacLen); Port->AdmacVa = NULL; }
        if (Port->DartVa)  { MmUnmapIoSpace((PVOID)Port->DartVa,  Port->DartLen);  Port->DartVa  = NULL; }
        if (Port->CedVa)   { MmUnmapIoSpace((PVOID)Port->CedVa,   Port->CedLen);   Port->CedVa   = NULL; }
        if (Port->SswVa)   { MmUnmapIoSpace((PVOID)Port->SswVa,   Port->SswLen);   Port->SswVa   = NULL; }
        if (Port->PmgrVa)  { MmUnmapIoSpace((PVOID)Port->PmgrVa,  Port->PmgrLen);  Port->PmgrVa  = NULL; }
        Port->Present = FALSE;
        /* Created in PrepareHardware: the framework deletes it after release. */
        Port->Interrupt = NULL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext(Device);
    ULONG i;

    UNREFERENCED_PARAMETER(PreviousState);

    /* Power the audio blocks and re-apply the control tunables after boot or resume.
     * The isoc DART is programmed as a stream starts. */
    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        PDP_AUDIO_PORT Port = &Dev->Ports[i];
        if (!Port->Present)
            continue;
        Port->Powered = FALSE;
        if (NT_SUCCESS(DpAudioPortPowerUp(Port))) {
            dp_admac_apply_control_tunables(
                Port->CedVa ? &g_DpMmioOps : NULL, (void *)Port->CedVa,
                Port->SswVa ? &g_DpMmioOps : NULL, (void *)Port->SswVa,
                Port->HasTunables ? &Port->Tunables : NULL);
        }
        DpAudioPublishTelemetry(Port);
    }

    /* Ask AppleDisplayExtSession for current sink plug states. */
    if (Dev->AvCallbackObj != NULL) {
        AURORA_DCP_AV_AUDIO_CALLBACK_MSG Query;
        RtlZeroMemory(&Query, sizeof(Query));
        Query.Magic = AURORA_DCP_AV_AUDIO_MAGIC;
        Query.Version = AURORA_DCP_EXT_VERSION;
        Query.Kind = AURORA_DCP_AV_MSG_QUERY_SINKS;
        ExNotifyCallback(Dev->AvCallbackObj, &Query, NULL);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DpAudioEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext(Device);
    ULONG i;

    UNREFERENCED_PARAMETER(TargetState);

    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        PDP_AUDIO_PORT Port = &Dev->Ports[i];
        if (!Port->Present)
            continue;
        WdfWaitLockAcquire(Port->StreamLock, NULL);
        DpAudioPortStopStream(Port);
        WdfWaitLockRelease(Port->StreamLock);
    }
    return STATUS_SUCCESS;
}

static VOID DpAudioEvtDeviceCleanup(WDFOBJECT Object)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext((WDFDEVICE)Object);

    if (Dev->AvCallbackReg != NULL) {
        ExUnregisterCallback(Dev->AvCallbackReg);
        Dev->AvCallbackReg = NULL;
    }
    if (Dev->AvCallbackObj != NULL) {
        ObDereferenceObject(Dev->AvCallbackObj);
        Dev->AvCallbackObj = NULL;
    }
}

static NTSTATUS DpAudioEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS PnpCallbacks;
    WDF_OBJECT_ATTRIBUTES Attrs;
    ACX_DEVICEINIT_CONFIG AcxInitCfg;
    WDFDEVICE Device;
    PDP_AUDIO_DEVICE Dev;
    OBJECT_ATTRIBUTES ObjAttrs;
    UNICODE_STRING CbName;
    NTSTATUS Status;
    ULONG i;

    UNREFERENCED_PARAMETER(Driver);

    ACX_DEVICEINIT_CONFIG_INIT(&AcxInitCfg);
    Status = AcxDeviceInitInitialize(DeviceInit, &AcxInitCfg);
    if (!NT_SUCCESS(Status))
        return Status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
    PnpCallbacks.EvtDevicePrepareHardware = DpAudioEvtPrepareHardware;
    PnpCallbacks.EvtDeviceReleaseHardware = DpAudioEvtReleaseHardware;
    PnpCallbacks.EvtDeviceD0Entry = DpAudioEvtD0Entry;
    PnpCallbacks.EvtDeviceD0Exit = DpAudioEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attrs, DP_AUDIO_DEVICE);
    Attrs.EvtCleanupCallback = DpAudioEvtDeviceCleanup;
    Status = WdfDeviceCreate(&DeviceInit, &Attrs, &Device);
    if (!NT_SUCCESS(Status))
        return Status;

    Dev = DpAudioGetContext(Device);
    RtlZeroMemory(Dev, sizeof(*Dev));
    Dev->WdfDevice = Device;

    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        PDP_AUDIO_PORT Port = &Dev->Ports[i];

        Port->Device = Dev;
        Port->PortIndex = i;
        dp_admac_init(&Port->AdmacState, 0u);

        WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
        Attrs.ParentObject = Device;
        Status = WdfSpinLockCreate(&Attrs, &Port->HwLock);
        if (!NT_SUCCESS(Status))
            return Status;

        WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
        Attrs.ParentObject = Device;
        Status = WdfWaitLockCreate(&Attrs, &Port->StreamLock);
        if (!NT_SUCCESS(Status))
            return Status;
    }

    Status = DpAudioAcxInitializeDevice(Device);
    if (!NT_SUCCESS(Status)) {
        DpAudioRecordDiag(Device, 0x10u, Status);
        return Status;
    }

    RtlInitUnicodeString(&CbName, AURORA_DCP_AV_AUDIO_CALLBACK_NAME);
    InitializeObjectAttributes(&ObjAttrs, &CbName, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT,
                               NULL, NULL);
    Status = ExCreateCallback(&Dev->AvCallbackObj, &ObjAttrs, TRUE, TRUE);
    if (NT_SUCCESS(Status)) {
        Dev->AvCallbackReg = ExRegisterCallback(Dev->AvCallbackObj, DpAudioAvCallback, Dev);
    }

    DpAudioRecordDiag(Device, 0x11u, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    ACX_DRIVER_CONFIG AcxDriverCfg;
    WDFDRIVER Driver;
    NTSTATUS Status;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    WDF_DRIVER_CONFIG_INIT(&Config, DpAudioEvtDeviceAdd);
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                             &Config, &Driver);
    if (!NT_SUCCESS(Status))
        return Status;

    ACX_DRIVER_CONFIG_INIT(&AcxDriverCfg);
    return AcxDriverInitialize(Driver, &AcxDriverCfg);
}
