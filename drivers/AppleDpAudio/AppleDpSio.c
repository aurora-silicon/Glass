/* SPDX-License-Identifier: MIT */
/*
 * SIO-DMA backend for AppleDpAudio (M1-M3 / T6030 external DP/HDMI audio).
 *
 * Ownership note: drivers/AppleSio (NTAS0013) is currently a KMDF shell that
 * returns STATUS_NOT_IMPLEMENTED. Until AppleSio implements full hardware
 * bring-up and a shared channel-broker interface, this backend is the sole
 * owner of the SIO ASC RTKit session and dart-sio SID 0 (leaving shared
 * dart-sio SID 2 / MCA0 untouched).
 */
#include "AppleDpAudio.h"

#include <ntstrsafe.h>
#include <string.h>

#if defined(_M_ARM64)
#include <intrin.h>
#endif

#define DP_SIO_ASC_MBOX_OFFSET   0x8000u
#define DP_SIO_MAX_INFLIGHT      DP_AUDIO_LEAD_PERIODS /* 3: write slot BEFORE issuing it */
#define DP_SIO_CALL_TIMEOUT_MS   500ULL
#define DP_SIO_TERM_TIMEOUT_MS   300ULL

#define DP_PMGR_DEV_DISABLE      (UINT32_C(1) << 10)
#define DP_PMGR_RESET            (UINT32_C(1) << 31)

typedef struct _DP_SIO_PT_CACHE_ENTRY {
    UINT64           Key;
    PVOID            Va;
    PHYSICAL_ADDRESS Pa;
} DP_SIO_PT_CACHE_ENTRY;

/* Keep PT cache inside a module-static table guarded by single SIO instance per device
 * or attached lazily — allocate per-device via helper lookup over Sio->PtPool[]. */
static BOOLEAN DpSioPmgrSetOn(UINT64 PsPa, BOOLEAN PulseReset)
{
    PHYSICAL_ADDRESS PagePa;
    UINT32 Off;
    PUCHAR Map;
    volatile ULONG *Reg;
    ULONG Val, Spin;
    BOOLEAN WasOff;

    if (PsPa == 0ULL)
        return FALSE;

    PagePa.QuadPart = (LONGLONG)(PsPa & ~UINT64_C(0xFFF));
    Off = (UINT32)(PsPa & UINT64_C(0xFFF));
    Map = (PUCHAR)MmMapIoSpaceEx(PagePa, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    if (Map == NULL)
        return FALSE;

    Reg = (volatile ULONG *)(Map + Off);
    Val = READ_REGISTER_ULONG(Reg);
    WasOff = (((Val >> 4) & 0xFu) != 0xFu);
    if (WasOff) {
        WRITE_REGISTER_ULONG(Reg, (Val & ~0xFu) | 0xFu);
        for (Spin = 0; Spin < 5000u; ++Spin) {
            if (((READ_REGISTER_ULONG(Reg) >> 4) & 0xFu) == 0xFu)
                break;
            KeStallExecutionProcessor(2);
        }
    }
    if (PulseReset && ((READ_REGISTER_ULONG(Reg) >> 4) & 0xFu) == 0xFu) {
        Val = READ_REGISTER_ULONG(Reg);
        WRITE_REGISTER_ULONG(Reg, Val | DP_PMGR_DEV_DISABLE);
        Val = READ_REGISTER_ULONG(Reg);
        WRITE_REGISTER_ULONG(Reg, Val | DP_PMGR_RESET);
        KeStallExecutionProcessor(10);
        Val = READ_REGISTER_ULONG(Reg);
        WRITE_REGISTER_ULONG(Reg, Val & ~DP_PMGR_RESET);
        Val = READ_REGISTER_ULONG(Reg);
        WRITE_REGISTER_ULONG(Reg, Val & ~DP_PMGR_DEV_DISABLE);
    }

    Val = READ_REGISTER_ULONG(Reg);
    MmUnmapIoSpace(Map, 0x1000u);
    return (((Val >> 4) & 0xFu) == 0xFu) ? TRUE : FALSE;
}

static UINT64 DpSioMaxPa(const DP_AUDIO_SIO *Sio)
{
    if (Sio != NULL && Sio->Dart.initialized &&
        Sio->Dart.hw.pa_width >= 32u && Sio->Dart.hw.pa_width < 64u) {
        return (UINT64_C(1) << Sio->Dart.hw.pa_width) - UINT64_C(1);
    }
    if (Sio != NULL && Sio->DartAdt.gen == APPLE_DART_GEN_T8020)
        return (UINT64_C(1) << 36) - UINT64_C(1);
    return (UINT64)DP_AUDIO_DART_MAX_PA;
}

static ULONG DpSioPageSize(const DP_AUDIO_SIO *Sio)
{
    if (Sio != NULL && Sio->Dart.initialized && Sio->Dart.hw.page_size != 0u)
        return Sio->Dart.hw.page_size;
    return DP_AUDIO_DART_PAGE_SIZE;
}

static BOOLEAN DpSioAllocContigForSio(const DP_AUDIO_SIO *Sio, ULONG Bytes,
                                      DP_AUDIO_CONTIG_ALLOC *Out)
{
    ULONG PageSize = DpSioPageSize(Sio);
    ULONG Aligned;

    if (Out == NULL || Bytes == 0u)
        return FALSE;
    RtlZeroMemory(Out, sizeof(*Out));
    Aligned = (Bytes + PageSize - 1u) & ~(PageSize - 1u);
    Out->Va = DpAllocAligned(Aligned, PageSize, DpSioMaxPa(Sio), &Out->RawVa, &Out->Pa);
    if (Out->Va == NULL)
        return FALSE;
    RtlZeroMemory(Out->Va, Aligned);
    Out->Bytes = Aligned;
    return TRUE;
}

static VOID DpSioFreeContig(DP_AUDIO_CONTIG_ALLOC *Alloc)
{
    if (Alloc != NULL && Alloc->RawVa != NULL) {
        MmFreeContiguousMemory(Alloc->RawVa);
        RtlZeroMemory(Alloc, sizeof(*Alloc));
    }
}

/* ---- Multi-generation DART adapter (T8020 / T6000 dual-bank / T8110) ---- */

static int DpSioDartIoRead32(void *Ctx, uint32_t Offset, uint32_t *Val)
{
    const DP_SIO_DART_BANK_CTX *Bank = (const DP_SIO_DART_BANK_CTX *)Ctx;
    if (Bank == NULL || Bank->Base == NULL || Val == NULL ||
        (Offset & 3u) != 0u || Bank->Length < sizeof(ULONG) ||
        (SIZE_T)Offset > Bank->Length - sizeof(ULONG)) {
        return -1;
    }
    *Val = READ_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Bank->Base + Offset));
    return 0;
}

static int DpSioDartIoWrite32(void *Ctx, uint32_t Offset, uint32_t Val)
{
    const DP_SIO_DART_BANK_CTX *Bank = (const DP_SIO_DART_BANK_CTX *)Ctx;
    if (Bank == NULL || Bank->Base == NULL ||
        (Offset & 3u) != 0u || Bank->Length < sizeof(ULONG) ||
        (SIZE_T)Offset > Bank->Length - sizeof(ULONG)) {
        return -1;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)((volatile UCHAR *)Bank->Base + Offset), Val);
    return 0;
}

static int DpSioDartIoBarrier(void *Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeMemoryBarrier();
    return 0;
}

static void DpSioDartIoDelayUs(void *Ctx, uint32_t Us)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeStallExecutionProcessor(Us);
}

static bool DpSioDartAllocPage(void *Ctx, uint32_t PageSize, uint32_t PaWidth,
                               struct dp_sio_dart_page *Out)
{
    PVOID Raw = NULL;
    PVOID Va;
    PHYSICAL_ADDRESS Pa;
    UINT64 MaxPa;

    UNREFERENCED_PARAMETER(Ctx);
    if (Out == NULL || PageSize == 0u || PaWidth < 32u || PaWidth >= 64u)
        return false;

    MaxPa = (UINT64_C(1) << PaWidth) - UINT64_C(1);
    Va = DpAllocAligned(PageSize, PageSize, MaxPa, &Raw, &Pa);
    if (Va == NULL)
        return false;

    RtlZeroMemory(Va, PageSize);
    Out->va = Va;
    Out->pa = (uint64_t)Pa.QuadPart;
    Out->handle = Raw;
    return true;
}

static void DpSioDartFreePage(void *Ctx, struct dp_sio_dart_page *Page)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Page != NULL && Page->handle != NULL) {
        MmFreeContiguousMemory(Page->handle);
        RtlZeroMemory(Page, sizeof(*Page));
    }
}

static NTSTATUS DpSioDartStatusToNt(int Rc)
{
    switch (Rc) {
    case APPLE_DART_OK:              return STATUS_SUCCESS;
    case APPLE_DART_ERR_UNSUPPORTED: return STATUS_NOT_SUPPORTED;
    case APPLE_DART_ERR_PROTECTED:   return STATUS_ACCESS_DENIED;
    case APPLE_DART_ERR_IO:          return STATUS_INSUFFICIENT_RESOURCES;
    case APPLE_DART_ERR_TIMEOUT:     return STATUS_IO_TIMEOUT;
    case APPLE_DART_ERR_ALIGN:
    case APPLE_DART_ERR_RANGE:
    case APPLE_DART_ERR_ARGUMENT:    return STATUS_INVALID_PARAMETER;
    default:                         return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
}

static NTSTATUS DpSioDartEnsureInitialized(PDP_AUDIO_SIO Sio)
{
    struct dp_sio_dart_ops Ops;
    ULONG b;
    UINT32 Sid;
    int Rc;

    if (Sio == NULL || Sio->DartBankCount == 0u ||
        Sio->DartBankCount > DP_SIO_DART_MAX_BANKS) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Sio->Dart.initialized)
        return STATUS_SUCCESS;

    RtlZeroMemory(&Ops, sizeof(Ops));
    Ops.ctx = Sio;
    Ops.bank_count = Sio->DartBankCount;
    Ops.alloc_page = DpSioDartAllocPage;
    Ops.free_page = DpSioDartFreePage;
    for (b = 0u; b < Sio->DartBankCount; ++b) {
        if (Sio->DartVa[b] == NULL || Sio->DartLen[b] < APPLE_DART_MIN_APERTURE_SIZE)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        Sio->DartBankCtx[b].Base = Sio->DartVa[b];
        Sio->DartBankCtx[b].Length = Sio->DartLen[b];
        Ops.bank_io[b].ctx = &Sio->DartBankCtx[b];
        Ops.bank_io[b].read32 = DpSioDartIoRead32;
        Ops.bank_io[b].write32 = DpSioDartIoWrite32;
        Ops.bank_io[b].barrier = DpSioDartIoBarrier;
        Ops.bank_io[b].delay_us = DpSioDartIoDelayUs;
        Ops.bank_aperture[b] = (uint32_t)Sio->DartLen[b];
    }

    Sid = Sio->DartAdt.has_mapper_sid ? Sio->DartAdt.sid : Sio->Adt.SioDartSid;
    Rc = dp_sio_dart_init(&Sio->Dart, &Ops, Sio->DartAdt.gen, Sid);
    return DpSioDartStatusToNt(Rc);
}

static VOID DpSioDartFlushSid0(PDP_AUDIO_SIO Sio)
{
    if (Sio != NULL && Sio->Dart.initialized)
        (VOID)dp_sio_dart_flush(&Sio->Dart);
}

static NTSTATUS DpSioDartMapRange(PDP_AUDIO_SIO Sio, UINT64 Iova, UINT64 Pa, UINT64 Size)
{
    int Rc;

    if (Sio == NULL || !Sio->Dart.initialized || Size == 0ULL)
        return STATUS_INVALID_PARAMETER;

    Rc = dp_sio_dart_map_range(&Sio->Dart, Iova, Pa, Size);
    if (Rc != APPLE_DART_OK)
        return DpSioDartStatusToNt(Rc);

    if (Sio->Booted)
        DpSioDartFlushSid0(Sio);
    return STATUS_SUCCESS;
}

static NTSTATUS DpSioDartInstallSid0(PDP_AUDIO_SIO Sio)
{
    int Rc;

    if (Sio == NULL || !Sio->Dart.initialized)
        return STATUS_DEVICE_NOT_READY;

    Rc = dp_sio_dart_install(&Sio->Dart);
    if (Rc != APPLE_DART_OK)
        return DpSioDartStatusToNt(Rc);

    Sio->DartInstalled = TRUE;
    return STATUS_SUCCESS;
}

static VOID DpSioDartUninstallSid0(PDP_AUDIO_SIO Sio)
{
    if (Sio == NULL)
        return;
    if (Sio->Dart.initialized && Sio->Dart.installed)
        (VOID)dp_sio_dart_uninstall(&Sio->Dart);
    Sio->DartInstalled = FALSE;
}

/* ---- ASC & RTKit callbacks for SIO ---- */

static uint32_t DpSioAscCpuRead32(void *Opaque, uint32_t Offset)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    return READ_REGISTER_ULONG((volatile ULONG *)(Sio->AscVa + Offset));
}

static void DpSioAscCpuWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    WRITE_REGISTER_ULONG((volatile ULONG *)(Sio->AscVa + Offset), Value);
}

static uint32_t DpSioAscMboxRead32(void *Opaque, uint32_t Offset)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    return READ_REGISTER_ULONG((volatile ULONG *)(Sio->AscVa + DP_SIO_ASC_MBOX_OFFSET + Offset));
}

static uint64_t DpSioAscMboxRead64(void *Opaque, uint32_t Offset)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Sio->AscVa + DP_SIO_ASC_MBOX_OFFSET + Offset));
}

static void DpSioAscMboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Sio->AscVa + DP_SIO_ASC_MBOX_OFFSET + Offset), Value);
}

static void DpSioAscMboxWritePair(void *Opaque, uint32_t Offset, uint64_t Lo, uint64_t Hi)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    volatile ULONG64 *Base = (volatile ULONG64 *)(Sio->AscVa + DP_SIO_ASC_MBOX_OFFSET + Offset);
    WRITE_REGISTER_ULONG64(Base, Lo);
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG64(Base + 1, Hi);
}

static void DpSioAscService(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(5);
}

static int DpSioRtkitAllocShared(void *Opaque, uint8_t Endpoint, size_t Size,
                                 struct ntasi_rtkit_shared_buffer *Buffer)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    ULONG Aligned;
    UINT64 Iova;

    UNREFERENCED_PARAMETER(Endpoint);

    if (Sio == NULL || Buffer == NULL || Size == 0u ||
        Sio->RtkBufCount >= DP_AUDIO_SIO_MAX_RTK_BUFS) {
        return -1;
    }

    {
        ULONG PageSize = DpSioPageSize(Sio);
        Aligned = (ULONG)((Size + PageSize - 1u) & ~(PageSize - 1u));
    }
    if (!DpSioAllocContigForSio(Sio, Aligned, &Sio->RtkBufs[Sio->RtkBufCount]))
        return -1;

    Iova = Sio->NextRtkIova;
    if (!NT_SUCCESS(DpSioDartMapRange(Sio, Iova,
                                      (UINT64)Sio->RtkBufs[Sio->RtkBufCount].Pa.QuadPart,
                                      Aligned))) {
        DpSioFreeContig(&Sio->RtkBufs[Sio->RtkBufCount]);
        return -1;
    }
    DpSioDartFlushSid0(Sio);

    Buffer->cpu_address = Sio->RtkBufs[Sio->RtkBufCount].Va;
    Buffer->device_address = Iova;
    Buffer->size = Aligned;
    Sio->RtkBufCount++;
    Sio->NextRtkIova += Aligned;
    return 0;
}

static void DpSioRtkitReleaseShared(void *Opaque, uint8_t Endpoint,
                                    struct ntasi_rtkit_shared_buffer *Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    if (Buffer != NULL)
        RtlZeroMemory(Buffer, sizeof(*Buffer));
}

static void DpSioRtkitCrashed(void *Opaque, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PDP_AUDIO_SIO Sio = (PDP_AUDIO_SIO)Opaque;
    UNREFERENCED_PARAMETER(Crashlog);
    if (Sio != NULL)
        Sio->Crashed = TRUE;
}

static void DpSioRtkitPollIdle(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(10);
}

/* ---- SIO tag & mailbox pump (MboxLock held) ---- */

static LONG DpSioAllocTagLocked(PDP_AUDIO_SIO Sio, BOOLEAN IsAsyncIssue, ULONG PortIndex)
{
    ULONG i, Tag;

    /* Usable tags are 1..15 (tag 0 is reserved). */
    Tag = (Sio->LastTag % (NTASI_SIO_NTAGS - 1u)) + 1u;
    for (i = 0; i < NTASI_SIO_NTAGS - 1u; ++i) {
        if (!Sio->Tags[Tag].InUse) {
            RtlZeroMemory(&Sio->Tags[Tag], sizeof(Sio->Tags[Tag]));
            Sio->Tags[Tag].InUse = TRUE;
            Sio->Tags[Tag].IsAsyncIssue = IsAsyncIssue;
            Sio->Tags[Tag].PortIndex = PortIndex;
            Sio->LastTag = Tag;
            return (LONG)Tag;
        }
        Tag = (Tag % (NTASI_SIO_NTAGS - 1u)) + 1u;
    }
    return -1;
}

static VOID DpSioFreeTagLocked(PDP_AUDIO_SIO Sio, ULONG Tag)
{
    if (Tag > 0u && Tag < NTASI_SIO_NTAGS)
        RtlZeroMemory(&Sio->Tags[Tag], sizeof(Sio->Tags[Tag]));
}

static BOOLEAN DpSioIssueNextLocked(PDP_AUDIO_DEVICE Dev, PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    LONG Tag;
    UINT32 DescIdx;
    UINT64 Msg;
    int rc;

    if (!Port->SioRunning || Port->SioTerminating || Port->SioIssuePending ||
        Port->SioInflight >= DP_SIO_MAX_INFLIGHT) {
        return FALSE;
    }

    Tag = DpSioAllocTagLocked(Sio, TRUE, Port->PortIndex);
    if (Tag < 0)
        return FALSE;

    DescIdx = Port->SioDescBase + (Port->SioNextPeriod % DP_AUDIO_DMA_PERIODS);
    Msg = ntasi_sio_build_issue_msg((UINT8)Port->SioChan, DescIdx, (UINT8)Tag);
    rc = ntasi_rtkit_runtime_send_application(&Sio->Rtkit, NTASI_SIO_RTKIT_EP, Msg);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        DpSioFreeTagLocked(Sio, (ULONG)Tag);
        return FALSE;
    }
    Port->SioIssuePending = TRUE;
    return TRUE;
}

typedef struct _DP_SIO_COMPLETED_PKT {
    ACXSTREAM Stream;
    ULONG     Packet;
} DP_SIO_COMPLETED_PKT;

static VOID DpSioDrainMailbox(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    DP_SIO_COMPLETED_PKT Done[16];
    ULONG DoneCount = 0u;
    LARGE_INTEGER Qpc;
    ULONG Guard;

    if (!Sio->Booted || Sio->Crashed)
        return;

    Qpc = KeQueryPerformanceCounter(NULL);

    WdfSpinLockAcquire(Sio->MboxLock);
    for (Guard = 0; Guard < 64u; ++Guard) {
        struct ntasi_asc_message AppMsg;
        int rc;

        RtlZeroMemory(&AppMsg, sizeof(AppMsg));
        rc = ntasi_rtkit_runtime_service(&Sio->Rtkit, &AppMsg);
        if (rc == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
            break;
        if (rc < 0) {
            if (rc == NTASI_RTKIT_RUNTIME_ERR_CRASHED)
                Sio->Crashed = TRUE;
            break;
        }
        if (rc != NTASI_RTKIT_RUNTIME_APP_MESSAGE || AppMsg.endpoint != NTASI_SIO_RTKIT_EP)
            continue;

        {
            struct ntasi_sio_msg_fields f;
            ntasi_sio_msg_decode(AppMsg.payload, &f);

            if (f.type == NTASI_SIO_MSG_STARTED ||
                f.type == NTASI_SIO_MSG_ACK ||
                f.type == NTASI_SIO_MSG_NACK) {
                BOOLEAN Ok = (f.type != NTASI_SIO_MSG_NACK);
                if (Ok) Sio->Acks++; else Sio->Nacks++;

                if (f.tag > 0u && f.tag < NTASI_SIO_NTAGS && Sio->Tags[f.tag].InUse) {
                    DP_AUDIO_SIO_TAG *T = &Sio->Tags[f.tag];
                    if (T->IsAsyncIssue) {
                        ULONG pIdx = T->PortIndex;
                        DpSioFreeTagLocked(Sio, f.tag);
                        if (pIdx < DP_AUDIO_MAX_PORTS) {
                            PDP_AUDIO_PORT Port = &Dev->Ports[pIdx];
                            Port->SioIssuePending = FALSE;
                            if (Ok && Port->SioRunning && !Port->SioTerminating) {
                                Port->SioNextPeriod = (Port->SioNextPeriod + 1u) % DP_AUDIO_DMA_PERIODS;
                                Port->SioInflight++;
                                (VOID)DpSioIssueNextLocked(Dev, Port);
                            } else if (!Ok) {
                                Port->DmaErrors++;
                                Port->LastErrorCause = 0x66u;
                            }
                        }
                    } else {
                        T->Acked = Ok;
                        T->ReplyData = f.data;
                        T->Done = TRUE;
                    }
                }
            } else if (f.type == NTASI_SIO_MSG_REPORT) {
                ULONG pIdx;
                Sio->Reports++;
                for (pIdx = 0; pIdx < DP_AUDIO_MAX_PORTS; ++pIdx) {
                    PDP_AUDIO_PORT Port = &Dev->Ports[pIdx];
                    if (Port->Present && Port->SioChan == (ULONG)f.ep && Port->SioRunning) {
                        ULONG Packet = 0u;
                        BOOLEAN PktDone = FALSE;

                        if (Port->SioInflight > 0u)
                            Port->SioInflight--;

                        WdfSpinLockAcquire(Port->HwLock);
                        Port->PeriodsCompleted++;
                        PktDone = DpAudioRenderPeriodLocked(Port, (ULONGLONG)Qpc.QuadPart, &Packet);
                        if (PktDone && Port->ActiveStream != NULL && DoneCount < ARRAYSIZE(Done)) {
                            Done[DoneCount].Stream = Port->ActiveStream;
                            Done[DoneCount].Packet = Packet;
                            WdfObjectReference(Port->ActiveStream);
                            DoneCount++;
                        }
                        WdfSpinLockRelease(Port->HwLock);

                        /* Fill happened BEFORE issuing the next descriptor (race-free). */
                        (VOID)DpSioIssueNextLocked(Dev, Port);
                        break;
                    }
                }
            }
        }
    }
    WdfSpinLockRelease(Sio->MboxLock);

    for (Guard = 0; Guard < DoneCount; ++Guard) {
        (VOID)AcxRtStreamNotifyPacketComplete(Done[Guard].Stream, Done[Guard].Packet,
                                              (ULONGLONG)Qpc.QuadPart);
        WdfObjectDereference(Done[Guard].Stream);
    }
}

/* PASSIVE_LEVEL synchronous SIO call. Caller holds Dev->Sio.CallLock. */
static NTSTATUS DpSioSyncCallLocked(PDP_AUDIO_DEVICE Dev, UINT64 MsgTemplate, UINT32 *OutData)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    LONG Tag;
    UINT64 Msg;
    ULONGLONG DeadlineMs;
    BOOLEAN Done = FALSE;
    BOOLEAN Acked = FALSE;
    UINT32 ReplyData = 0u;
    int rc;

    if (OutData != NULL)
        *OutData = 0u;

    WdfSpinLockAcquire(Sio->MboxLock);
    Tag = DpSioAllocTagLocked(Sio, FALSE, 0u);
    if (Tag < 0) {
        WdfSpinLockRelease(Sio->MboxLock);
        return STATUS_DEVICE_BUSY;
    }
    Msg = (MsgTemplate & ~(UINT64_C(0x3f) << 8)) | ((UINT64)(Tag & 0x3f) << 8);
    rc = ntasi_rtkit_runtime_send_application(&Sio->Rtkit, NTASI_SIO_RTKIT_EP, Msg);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        DpSioFreeTagLocked(Sio, (ULONG)Tag);
        WdfSpinLockRelease(Sio->MboxLock);
        return STATUS_IO_DEVICE_ERROR;
    }
    WdfSpinLockRelease(Sio->MboxLock);

    DeadlineMs = (KeQueryInterruptTime() / 10000ULL) + DP_SIO_CALL_TIMEOUT_MS;
    for (;;) {
        DpSioDrainMailbox(Dev);

        WdfSpinLockAcquire(Sio->MboxLock);
        if (Sio->Tags[Tag].Done) {
            Done = TRUE;
            Acked = Sio->Tags[Tag].Acked;
            ReplyData = Sio->Tags[Tag].ReplyData;
            DpSioFreeTagLocked(Sio, (ULONG)Tag);
        }
        WdfSpinLockRelease(Sio->MboxLock);

        if (Done)
            break;
        if (Sio->Crashed || (KeQueryInterruptTime() / 10000ULL) >= DeadlineMs) {
            WdfSpinLockAcquire(Sio->MboxLock);
            DpSioFreeTagLocked(Sio, (ULONG)Tag);
            WdfSpinLockRelease(Sio->MboxLock);
            return STATUS_IO_TIMEOUT;
        }
        KeStallExecutionProcessor(50);
    }

    if (OutData != NULL)
        *OutData = ReplyData;
    return Acked ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

/* ---- High-resolution 1 ms timer (active streams only) + optional ACPI IRQ ---- */

static VOID DpSioTimerCallback(_In_ PEX_TIMER Timer, _In_opt_ PVOID Context)
{
    PDP_AUDIO_DEVICE Dev = (PDP_AUDIO_DEVICE)Context;
    UNREFERENCED_PARAMETER(Timer);
    if (Dev != NULL && InterlockedCompareExchange(&Dev->Sio.ActiveStreams, 0, 0) > 0)
        DpSioDrainMailbox(Dev);
}

static BOOLEAN DpSioEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(MessageID);

    if (Dev == NULL || !Dev->Sio.Booted || Dev->Sio.AscVa == NULL)
        return FALSE;

    if ((DpSioAscMboxRead32(&Dev->Sio, NTASI_ASC_MBOX_I2A_CONTROL) &
         NTASI_ASC_MBOX_CONTROL_EMPTY) != 0u) {
        return FALSE;
    }

    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID DpSioEvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    PDP_AUDIO_DEVICE Dev = DpAudioGetContext(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(AssociatedObject);
    if (Dev != NULL)
        DpSioDrainMailbox(Dev);
}

static VOID DpSioUpdateTimerState(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    LONG Active;

    if (Sio->PollTimer == NULL)
        return;

    Active = InterlockedCompareExchange(&Sio->ActiveStreams, 0, 0);
    if (Active > 0 && !Sio->TimerRunning) {
        EXT_SET_PARAMETERS Params;
        ExInitializeSetTimerParameters(&Params);
        /* 1 ms due time, 1 ms period; zero wakeups when Active == 0. */
        ExSetTimer(Sio->PollTimer, -10000LL, 10000LL, &Params);
        Sio->TimerRunning = TRUE;
    } else if (Active <= 0 && Sio->TimerRunning) {
        ExCancelTimer(Sio->PollTimer, NULL);
        Sio->TimerRunning = FALSE;
    }
}

/* ---- Live Aura EL2 ADT read ---- */

static BOOLEAN DpSioReadLiveAdt(PDP_AUDIO_SIO Sio)
{
    APPLE_ADT_WIN_MAP Full;
    int Ok = 0;
    bool DartOk = false;

    if (Sio == NULL || !AppleAdtWinMapLive(&Full))
        return FALSE;

    Sio->DartPmgrPsCount = 0u;
    RtlZeroMemory(Sio->DartPmgrPsPas, sizeof(Sio->DartPmgrPsPas));

    Ok = AppleAdtQuerySioDpAudio(Full.Bytes, Full.Size, &Sio->Adt);
    if (Ok != 0) {
        DartOk = dp_sio_dart_discover_from_adt(Full.Bytes, Full.Size, &Sio->DartAdt);
        if (DartOk && Sio->DartAdt.power_gate_id != 0u) {
            Sio->DartPmgrPsCount = AppleAdtResolvePmgrPsChain(
                Full.Bytes, Full.Size, Sio->DartAdt.power_gate_id,
                Sio->DartPmgrPsPas, APPLE_ADT_PMGR_MAX_CHAIN);
        }
    }
    AppleAdtWinUnmap(&Full);
    return (Ok != 0 && DartOk) ? TRUE : FALSE;
}

/* ---- SIO coprocessor boot sequence ---- */

static NTSTATUS DpSioStageAndMapTables(PDP_AUDIO_SIO Sio, enum ntasi_sio_fw_layout Layout,
                                       UINT64 IovaBase)
{
    struct ntasi_sio_adt_blobs Blobs;
    struct ntasi_sio_staged_fwdata Probe;
    int rc;
    ULONG i;

    RtlZeroMemory(&Blobs, sizeof(Blobs));
    Blobs.tunables        = Sio->Adt.Tunables;
    Blobs.tunables_len    = Sio->Adt.TunablesLen;
    Blobs.map_range       = Sio->Adt.MapRange;
    Blobs.map_range_len   = Sio->Adt.MapRangeLen;
    Blobs.dmashim         = Sio->Adt.Dmashim;
    Blobs.dmashim_len     = Sio->Adt.DmashimLen;
    Blobs.device_type     = Sio->Adt.DeviceType;
    Blobs.device_type_len = Sio->Adt.DeviceTypeLen;

    rc = ntasi_sio_build_fwdata(Layout, IovaBase, &Blobs, NULL, 0u, &Probe);
    if (rc != NTASI_SIO_OK || Probe.total_buf_bytes == 0u ||
        Probe.total_buf_bytes > 512u * 1024u) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (Sio->FwStage.Va == NULL || Sio->FwStage.Bytes < (ULONG)Probe.total_buf_bytes) {
        DpSioFreeContig(&Sio->FwStage);
        if (!DpSioAllocContigForSio(Sio, (ULONG)Probe.total_buf_bytes, &Sio->FwStage))
            return STATUS_INSUFFICIENT_RESOURCES;
    }

    rc = ntasi_sio_build_fwdata(Layout, IovaBase, &Blobs,
                                (uint8_t *)Sio->FwStage.Va, Sio->FwStage.Bytes,
                                &Sio->StagedFw);
    if (rc != NTASI_SIO_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    for (i = 0; i < Sio->StagedFw.num_regions; ++i) {
        const struct ntasi_sio_staged_region *Reg = &Sio->StagedFw.regions[i];
        NTSTATUS St = DpSioDartMapRange(
            Sio, Reg->iova,
            (UINT64)Sio->FwStage.Pa.QuadPart + (UINT64)Reg->buf_offset,
            Reg->size);
        if (!NT_SUCCESS(St))
            return St;
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS DpSioBootCoproc(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    struct ntasi_asc_ops AscOps;
    struct ntasi_rtkit_runtime_ops RtkOps;
    NTSTATUS Status;
    UINT32 Proto = 0u;
    enum ntasi_sio_fw_layout InitialLayout;
    UINT64 IovaBase = NTASI_SIO_IOVA_BASE_DEFAULT;
    ULONG i;
    int rc;

    if (Sio->Booted)
        return STATUS_SUCCESS;

    /* 1. Power SIO + SIO_CPU + SPI_P + UART_P + AUDIO_P + dart-sio BEFORE probing DART / starting SIO. */
    Sio->BootStage = 1u;
    for (i = 0; i < Sio->Adt.SioPmgrPsCount; ++i) {
        if (!DpSioPmgrSetOn(Sio->Adt.SioPmgrPsPas[i], FALSE)) {
            Sio->BootStatus = (ULONG)STATUS_DEVICE_POWER_FAILURE;
            return STATUS_DEVICE_POWER_FAILURE;
        }
    }
    for (i = 0; i < Sio->DartPmgrPsCount; ++i) {
        if (!DpSioPmgrSetOn(Sio->DartPmgrPsPas[i], FALSE)) {
            Sio->BootStatus = (ULONG)STATUS_DEVICE_POWER_FAILURE;
            return STATUS_DEVICE_POWER_FAILURE;
        }
    }

    /* 2. Probe dart-sio hardware PARAMS1-4 & map firmware segments + shmem + fw tables. */
    Sio->BootStage = 2u;
    Status = DpSioDartEnsureInitialized(Sio);
    if (!NT_SUCCESS(Status)) {
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }
    if (Sio->Shmem.Va == NULL &&
        !DpSioAllocContigForSio(Sio, DpSioPageSize(Sio), &Sio->Shmem)) {
        Sio->BootStatus = (ULONG)STATUS_INSUFFICIENT_RESOURCES;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Sio->NextRtkIova = DP_AUDIO_SIO_RTKIT_IOVA_BASE;

    for (i = 0; i < Sio->Adt.SegmentCount; ++i) {
        Status = DpSioDartMapRange(Sio, Sio->Adt.Segments[i].Remap,
                                   Sio->Adt.Segments[i].Phys,
                                   Sio->Adt.Segments[i].Size);
        if (!NT_SUCCESS(Status)) {
            Sio->BootStatus = (ULONG)Status;
            return Status;
        }
    }
    Status = DpSioDartMapRange(Sio, DP_AUDIO_SIO_SHMEM_IOVA,
                               (UINT64)Sio->Shmem.Pa.QuadPart,
                               Sio->Shmem.Bytes);
    if (!NT_SUCCESS(Status)) {
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }

    InitialLayout = (Sio->Adt.ChipId == 0x6030u || Sio->Adt.ChipId == 0x6031u ||
                     Sio->Adt.ChipId == 0x6032u)
                        ? NTASI_SIO_LAYOUT_T6030_V10
                        : NTASI_SIO_LAYOUT_V9;
    Status = DpSioStageAndMapTables(Sio, InitialLayout, IovaBase);
    if (!NT_SUCCESS(Status)) {
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }

    /* 3. Install dart-sio SID (leaving shared SID 2 / MCA0 completely untouched). */
    Sio->BootStage = 3u;
    Status = DpSioDartInstallSid0(Sio);
    if (!NT_SUCCESS(Status)) {
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }

    /* 4. Boot SIO via RTKit. */
    Sio->BootStage = 4u;
    RtlZeroMemory(&AscOps, sizeof(AscOps));
    AscOps.cpu_read32         = DpSioAscCpuRead32;
    AscOps.cpu_write32        = DpSioAscCpuWrite32;
    AscOps.mailbox_read32     = DpSioAscMboxRead32;
    AscOps.mailbox_read64     = DpSioAscMboxRead64;
    AscOps.mailbox_write64    = DpSioAscMboxWrite64;
    AscOps.mailbox_write_pair = DpSioAscMboxWritePair;
    AscOps.service            = DpSioAscService;

    rc = ntasi_asc_init_variant(&Sio->Asc, &AscOps, &ntasi_asc_hw_v4, Sio, 200000u);
    if (rc != 0) {
        Sio->BootStatus = (ULONG)rc;
        return STATUS_UNSUCCESSFUL;
    }

    RtlZeroMemory(&RtkOps, sizeof(RtkOps));
    RtkOps.allocate_shared = DpSioRtkitAllocShared;
    RtkOps.release_shared  = DpSioRtkitReleaseShared;
    RtkOps.crashed         = DpSioRtkitCrashed;
    RtkOps.poll_idle       = DpSioRtkitPollIdle;

    rc = ntasi_rtkit_runtime_init(&Sio->Rtkit, &Sio->Asc, &RtkOps, Sio, 200000u);
    if (rc != 0) {
        Sio->BootStatus = (ULONG)rc;
        return STATUS_UNSUCCESSFUL;
    }
    Sio->Rtkit.boot_mode =
        ((DpSioAscCpuRead32(Sio, NTASI_ASC_CPU_CONTROL) & NTASI_ASC_CPU_CONTROL_START) != 0u)
            ? NTASI_RTKIT_BOOT_MODE_WAKE
            : NTASI_RTKIT_BOOT_MODE_COLD;
    Sio->Rtkit.cpu_start_exclusive = true;
    Sio->Rtkit.compat_flags = NTASI_RTKIT_COMPAT_LINUX_DCP_T8142 | NTASI_RTKIT_COMPAT_COREANALYTICS;

    rc = ntasi_rtkit_runtime_boot(&Sio->Rtkit);
    Sio->CpuStatus = DpSioAscCpuRead32(Sio, NTASI_ASC_CPU_STATUS);
    Sio->DartError = dp_sio_dart_read_error(&Sio->Dart);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        Sio->BootStatus = ((ULONG)Sio->Rtkit.boot_step << 16) | ((ULONG)(-rc) & 0xFFFFu);
        return STATUS_IO_DEVICE_ERROR;
    }

    /* 5. Start RTKit endpoint 0x20 (EP_SIO). */
    Sio->BootStage = 5u;
    rc = ntasi_rtkit_runtime_start_endpoint(&Sio->Rtkit, NTASI_SIO_RTKIT_EP);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        Sio->BootStatus = (ULONG)(-rc);
        return STATUS_IO_DEVICE_ERROR;
    }

    /* Mark booted so DpSioDrainMailbox can process EP 0x20 replies during SETUP. */
    Sio->Booted = TRUE;

    /* 6. Send MSG_START -> expect MSG_STARTED carrying protocol version (10 on T6030). */
    Sio->BootStage = 6u;
    WdfWaitLockAcquire(Sio->CallLock, NULL);
    Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_start_msg(0u), &Proto);
    if (!NT_SUCCESS(Status)) {
        WdfWaitLockRelease(Sio->CallLock);
        Sio->Booted = FALSE;
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }
    Sio->ProtoVersion = Proto;

    /* Re-stage tables if firmware reported a different protocol than initial guess. */
    if (Proto >= 10u && InitialLayout == NTASI_SIO_LAYOUT_V9) {
        Status = DpSioStageAndMapTables(Sio, NTASI_SIO_LAYOUT_T6030_V10, IovaBase);
    } else if (Proto < 10u && InitialLayout != NTASI_SIO_LAYOUT_V9) {
        Status = DpSioStageAndMapTables(Sio, NTASI_SIO_LAYOUT_V9, IovaBase);
    }
    if (!NT_SUCCESS(Status)) {
        WdfWaitLockRelease(Sio->CallLock);
        Sio->Booted = FALSE;
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }

    /* 7. Send all staged firmware boot parameters (MSG_SETUP). */
    Sio->BootStage = 7u;
    Sio->ParamsSent = 0u;
    for (i = 0; i < Sio->StagedFw.num_params; ++i) {
        const struct ntasi_sio_fwparam *P = &Sio->StagedFw.params[i];
        Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_setup_param_msg(P->key, P->value, 0u), NULL);
        if (!NT_SUCCESS(Status)) {
            WdfWaitLockRelease(Sio->CallLock);
            Sio->Booted = FALSE;
            Sio->BootStatus = (P->key << 16) | ((ULONG)Status & 0xFFFFu);
            return Status;
        }
        Sio->ParamsSent++;
    }

    /* 8. Register 4 KiB shared memory (param=1 addr>>12, param=2 size). */
    Sio->BootStage = 8u;
    Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_shmem_addr_msg(DP_AUDIO_SIO_SHMEM_IOVA, 0u), NULL);
    if (NT_SUCCESS(Status)) {
        Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_shmem_size_msg(NTASI_SIO_SHMEM_SIZE, 0u), NULL);
    }
    WdfWaitLockRelease(Sio->CallLock);

    Sio->DartError = dp_sio_dart_read_error(&Sio->Dart);
    if (!NT_SUCCESS(Status)) {
        Sio->Booted = FALSE;
        Sio->BootStatus = (ULONG)Status;
        return Status;
    }

    Sio->BootStage = 10u;
    Sio->BootStatus = 0u;
    return STATUS_SUCCESS;
}

/* ---- Public SIO-DMA backend lifecycle & streaming hooks ---- */

VOID DpSioPublishTelemetry(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    const struct { PCWSTR Name; ULONG Value; } Values[] = {
        { L"SioBackend",     (Dev->Backend == DP_AUDIO_BACKEND_SIO) ? 1u : 0u },
        { L"SioBooted",      Sio->Booted ? 1u : 0u },
        { L"SioCrashed",     Sio->Crashed ? 1u : 0u },
        { L"SioBootStage",   Sio->BootStage },
        { L"SioBootStatus",  Sio->BootStatus },
        { L"SioProtoVersion",Sio->ProtoVersion },
        { L"SioParamsSent",  Sio->ParamsSent },
        { L"SioAcks",        Sio->Acks },
        { L"SioNacks",       Sio->Nacks },
        { L"SioReports",     Sio->Reports },
        { L"SioDartError",   Sio->DartError },
        { L"SioCpuStatus",   Sio->CpuStatus },
    };
    WDFKEY Key = NULL;
    ULONG i;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL ||
        !NT_SUCCESS(WdfDeviceOpenRegistryKey(Dev->WdfDevice, PLUGPLAY_REGKEY_DEVICE,
                                             KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        return;
    }
    for (i = 0; i < ARRAYSIZE(Values); ++i) {
        UNICODE_STRING Name;
        RtlInitUnicodeString(&Name, Values[i].Name);
        (VOID)WdfRegistryAssignULong(Key, &Name, Values[i].Value);
    }
    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        DECLARE_UNICODE_STRING_SIZE(Name, 32);
        if (!Dev->Ports[i].Present && i >= 2u)
            continue;
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%uSioChan", i)))
            (VOID)WdfRegistryAssignULong(Key, &Name, Dev->Ports[i].SioChan);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%uSioCfg", i)))
            (VOID)WdfRegistryAssignULong(Key, &Name, Dev->Ports[i].SioConfigured ? 1u : 0u);
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&Name, L"Port%uSioCfgSt", i)))
            (VOID)WdfRegistryAssignULong(Key, &Name, Dev->Ports[i].SioCfgStatus);
    }
    WdfRegistryClose(Key);
}

NTSTATUS DpSioPrepareHardware(PDP_AUDIO_DEVICE Dev, WDFCMRESLIST ResourcesRaw,
                              WDFCMRESLIST ResourcesTranslated)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    PHYSICAL_ADDRESS Pa;
    WDF_OBJECT_ATTRIBUTES Attrs;
    ULONG Count = (ResourcesTranslated != NULL) ? WdfCmResourceListGetCount(ResourcesTranslated) : 0u;
    ULONG IrqSeen = 0u;
    ULONG i;
    NTSTATUS Status;

    if (!DpSioReadLiveAdt(Sio))
        return STATUS_NOT_SUPPORTED;

    /* Fail closed immediately on unsupported/conflicting dart-sio generations (e.g. dart,gen3). */
    if (Sio->DartAdt.gen != APPLE_DART_GEN_T8020 &&
        Sio->DartAdt.gen != APPLE_DART_GEN_T6000 &&
        Sio->DartAdt.gen != APPLE_DART_GEN_T8110) {
        return STATUS_NOT_SUPPORTED;
    }
    if (Sio->DartAdt.bank_count == 0u || Sio->DartAdt.bank_count > DP_SIO_DART_MAX_BANKS)
        return STATUS_NOT_SUPPORTED;

    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Dev->WdfDevice;
    Status = WdfWaitLockCreate(&Attrs, &Sio->CallLock);
    if (!NT_SUCCESS(Status))
        return Status;

    WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
    Attrs.ParentObject = Dev->WdfDevice;
    Status = WdfSpinLockCreate(&Attrs, &Sio->MboxLock);
    if (!NT_SUCCESS(Status))
        return Status;

    Pa.QuadPart = (LONGLONG)Sio->Adt.SioAscPa;
    Sio->AscLen = (SIZE_T)Sio->Adt.SioAscSize;
    Sio->AscVa = (PUCHAR)MmMapIoSpaceEx(Pa, Sio->AscLen, PAGE_READWRITE | PAGE_NOCACHE);
    if (Sio->AscVa == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Sio->DartBankCount = 0u;
    for (i = 0u; i < Sio->DartAdt.bank_count; ++i) {
        Pa.QuadPart = (LONGLONG)Sio->DartAdt.bank_pa[i];
        Sio->DartLen[i] = (SIZE_T)Sio->DartAdt.bank_size[i];
        Sio->DartVa[i] = (volatile UINT32 *)MmMapIoSpaceEx(
            Pa, Sio->DartLen[i], PAGE_READWRITE | PAGE_NOCACHE);
        if (Sio->DartVa[i] == NULL) {
            ULONG j;
            for (j = 0u; j < i; ++j) {
                if (Sio->DartVa[j] != NULL) {
                    MmUnmapIoSpace((PVOID)Sio->DartVa[j], Sio->DartLen[j]);
                    Sio->DartVa[j] = NULL;
                    Sio->DartLen[j] = 0u;
                }
            }
            Sio->DartBankCount = 0u;
            MmUnmapIoSpace(Sio->AscVa, Sio->AscLen);
            Sio->AscVa = NULL;
            Sio->AscLen = 0u;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Sio->DartBankCount = i + 1u;
    }

    /* Bind optional ACPI recv-not-empty IRQ (4th IRQ in /arm-io/sio interrupts, index 3). */
    for (i = 0; i < Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (Desc != NULL && Desc->Type == CmResourceTypeInterrupt) {
            if (IrqSeen == 3u) {
                WDF_INTERRUPT_CONFIG IntCfg;
                WDF_INTERRUPT_CONFIG_INIT(&IntCfg, DpSioEvtInterruptIsr, DpSioEvtInterruptDpc);
                IntCfg.InterruptRaw = WdfCmResourceListGetDescriptor(ResourcesRaw, i);
                IntCfg.InterruptTranslated = Desc;
                WDF_OBJECT_ATTRIBUTES_INIT(&Attrs);
                (VOID)WdfInterruptCreate(Dev->WdfDevice, &IntCfg, &Attrs, &Sio->Interrupt);
            }
            IrqSeen++;
        }
    }

    Sio->PollTimer = ExAllocateTimer(DpSioTimerCallback, Dev, EX_TIMER_HIGH_RESOLUTION);

    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        if (Sio->Adt.Ports[i].Valid) {
            PDP_AUDIO_PORT Port = &Dev->Ports[i];
            Port->Present     = TRUE;
            Port->SioChan     = Sio->Adt.Ports[i].DmaChan;
            Port->SioDescBase = i * DP_AUDIO_SIO_DESC_STRIDE;
        }
    }

    Sio->Initialized = TRUE;
    Dev->Backend = DP_AUDIO_BACKEND_SIO;
    DpSioPublishTelemetry(Dev);
    return STATUS_SUCCESS;
}

VOID DpSioReleaseHardware(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    ULONG i;

    /* 1. Terminate any active SIO audio channels while timer/ASC/DART are still live. */
    for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
        if (Dev->Ports[i].SioRunning)
            DpSioStopPortDma(&Dev->Ports[i]);
    }

    /* 2. Synchronously delete the poll timer so no DPC touches ASC/DART during teardown. */
    if (Sio->PollTimer != NULL) {
        ExDeleteTimer(Sio->PollTimer, TRUE, TRUE, NULL);
        Sio->PollTimer = NULL;
        Sio->TimerRunning = FALSE;
    }

    /* 3. Quiesce and halt the SIO ASC coprocessor BEFORE disabling DART or freeing
     *    page tables / DMA buffers so a still-running SIO cannot DMA through freed tables. */
    if (Sio->AscVa != NULL) {
        if (Sio->Booted && !Sio->Crashed) {
            (VOID)ntasi_rtkit_runtime_sleep_drain_application(&Sio->Rtkit);
        }
        {
            ULONG Ctrl = DpSioAscCpuRead32(Sio, NTASI_ASC_CPU_CONTROL);
            if ((Ctrl & NTASI_ASC_CPU_CONTROL_START) != 0u) {
                DpSioAscCpuWrite32(Sio, NTASI_ASC_CPU_CONTROL,
                                   Ctrl & ~NTASI_ASC_CPU_CONTROL_START);
                KeMemoryBarrier();
            }
        }
    }

    /* 4. Disable SIO-DART translation on ONLY the SIO SID across all banks,
     *    flush TLBs, and free all root/child page tables BEFORE unmapping MMIO. */
    DpSioDartUninstallSid0(Sio);
    dp_sio_dart_destroy(&Sio->Dart);

    Sio->Booted = FALSE;
    Sio->Initialized = FALSE;

    if (Sio->AscVa != NULL) {
        MmUnmapIoSpace(Sio->AscVa, Sio->AscLen);
        Sio->AscVa = NULL;
        Sio->AscLen = 0u;
    }
    for (i = 0u; i < DP_SIO_DART_MAX_BANKS; ++i) {
        if (Sio->DartVa[i] != NULL) {
            MmUnmapIoSpace((PVOID)Sio->DartVa[i], Sio->DartLen[i]);
            Sio->DartVa[i] = NULL;
            Sio->DartLen[i] = 0u;
        }
    }
    Sio->DartBankCount = 0u;

    DpSioFreeContig(&Sio->FwStage);
    DpSioFreeContig(&Sio->Shmem);
    for (i = 0; i < Sio->RtkBufCount && i < DP_AUDIO_SIO_MAX_RTK_BUFS; ++i)
        DpSioFreeContig(&Sio->RtkBufs[i]);
    Sio->RtkBufCount = 0u;
    Sio->Interrupt = NULL;
}

NTSTATUS DpSioD0Entry(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    ULONG i;

    /* Detect cold power loss (S4 hibernate): re-boot SIO & re-configure channels. */
    if (Sio->Booted && Sio->AscVa != NULL &&
        (DpSioAscCpuRead32(Sio, NTASI_ASC_CPU_CONTROL) & NTASI_ASC_CPU_CONTROL_START) == 0u) {
        Sio->Booted = FALSE;
        Sio->Crashed = FALSE;
        Sio->DartInstalled = FALSE;
        dp_sio_dart_mark_hw_reset(&Sio->Dart);
        for (i = 0; i < Sio->RtkBufCount && i < DP_AUDIO_SIO_MAX_RTK_BUFS; ++i)
            DpSioFreeContig(&Sio->RtkBufs[i]);
        Sio->RtkBufCount = 0u;
        for (i = 0; i < DP_AUDIO_MAX_PORTS; ++i) {
            Dev->Ports[i].SioConfigured = FALSE;
            Dev->Ports[i].SioDpaPowered = FALSE;
            Dev->Ports[i].Powered = FALSE;
        }
    }

    (VOID)DpSioBootCoproc(Dev);
    DpSioPublishTelemetry(Dev);
    return STATUS_SUCCESS;
}

VOID DpSioD0Exit(PDP_AUDIO_DEVICE Dev)
{
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    if (Sio->PollTimer != NULL && Sio->TimerRunning) {
        ExCancelTimer(Sio->PollTimer, NULL);
        Sio->TimerRunning = FALSE;
    }
}

NTSTATUS DpSioMapPortRing(PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_SIO Sio = &Port->Device->Sio;
    UINT64 RingIova = DP_AUDIO_SIO_PORT_RING_IOVA(Port->PortIndex);
    NTSTATUS Status;

    if (!Sio->Initialized || !Sio->Dart.initialized || !Port->Ring.Mapped)
        return STATUS_DEVICE_NOT_READY;

    Status = DpSioDartMapRange(Sio, RingIova,
                               (UINT64)Port->Ring.RingPa.QuadPart,
                               Port->Ring.RingBytes);
    if (!NT_SUCCESS(Status))
        return Status;
    DpSioDartFlushSid0(Sio);
    Port->Ring.IovaBase = RingIova;
    return STATUS_SUCCESS;
}

static NTSTATUS DpSioEnsureDpaPowered(PDP_AUDIO_PORT Port)
{
    const APPLE_ADT_SIO_DP_PORT *AdtPort = &Port->Device->Sio.Adt.Ports[Port->PortIndex];
    ULONG i;

    for (i = 0; i < AdtPort->PmgrPsCount; ++i) {
        BOOLEAN IsLeaf = (i + 1u == AdtPort->PmgrPsCount);
        if (!DpSioPmgrSetOn(AdtPort->PmgrPsPas[i], IsLeaf && !Port->SioDpaPowered))
            return STATUS_DEVICE_POWER_FAILURE;
    }
    Port->SioDpaPowered = TRUE;
    Port->Powered = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS DpSioPowerUpPort(PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_DEVICE Dev = Port->Device;
    NTSTATUS Status;

    if (!Dev->Sio.Booted) {
        Status = DpSioBootCoproc(Dev);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    return DpSioEnsureDpaPowered(Port);
}

NTSTATUS DpSioStartPortDma(PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_DEVICE Dev = Port->Device;
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    NTSTATUS Status;
    ULONG i;

    if (!Sio->Booted) {
        Status = DpSioBootCoproc(Dev);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    if (Sio->Crashed || Sio->Shmem.Va == NULL)
        return STATUS_DEVICE_HARDWARE_ERROR;

    Status = DpSioEnsureDpaPowered(Port);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = DpSioMapPortRing(Port);
    if (!NT_SUCCESS(Status))
        return Status;

    /* Configure SIO channel once (Linux apple-sio.c: datashape=2 (32-bit), fifo/thr/limit=0x800). */
    if (!Port->SioConfigured) {
        struct ntasi_sio_shmem_chan_config *CfgShmem =
            (struct ntasi_sio_shmem_chan_config *)Sio->Shmem.Va;

        WdfWaitLockAcquire(Sio->CallLock, NULL);
        ntasi_sio_fill_chan_config(CfgShmem, NTASI_SIO_DATASHAPE_4B,
                                   0x800u, 0x800u, 0x800u);
        KeMemoryBarrier();
        Status = DpSioSyncCallLocked(Dev, ntasi_sio_build_configure_msg((UINT8)Port->SioChan, 0u), NULL);
        WdfWaitLockRelease(Sio->CallLock);
        Port->SioCfgStatus = (ULONG)Status;
        if (!NT_SUCCESS(Status)) {
            DpSioPublishTelemetry(Dev);
            return Status;
        }
        Port->SioConfigured = TRUE;
    }

    /* Populate cyclic descriptors in shmem+56 at this port's disjoint slot slice. */
    {
        struct ntasi_sio_coproc_desc *Descs =
            (struct ntasi_sio_coproc_desc *)((PUCHAR)Sio->Shmem.Va + NTASI_SIO_SHMEM_DESC_OFFSET);
        for (i = 0; i < DP_AUDIO_DMA_PERIODS; ++i) {
            ntasi_sio_fill_coproc_desc(
                &Descs[Port->SioDescBase + i],
                Port->Ring.IovaBase + (UINT64)i * Port->PeriodBytes,
                Port->PeriodBytes);
        }
        KeMemoryBarrier();
    }

    WdfSpinLockAcquire(Sio->MboxLock);
    Port->SioRunning      = TRUE;
    Port->SioTerminating  = FALSE;
    Port->SioIssuePending = FALSE;
    Port->SioNextPeriod   = 0u;
    Port->SioInflight     = 0u;
    (VOID)DpSioIssueNextLocked(Dev, Port);
    WdfSpinLockRelease(Sio->MboxLock);

    InterlockedIncrement(&Sio->ActiveStreams);
    DpSioUpdateTimerState(Dev);

    /* Pump briefly so the initial 3 descriptors are ACKed & queued before link START. */
    for (i = 0; i < 40u; ++i) {
        DpSioDrainMailbox(Dev);
        if (Port->SioInflight >= DP_SIO_MAX_INFLIGHT)
            break;
        KeStallExecutionProcessor(50);
    }

    DpSioPublishTelemetry(Dev);
    return STATUS_SUCCESS;
}

VOID DpSioStopPortDma(PDP_AUDIO_PORT Port)
{
    PDP_AUDIO_DEVICE Dev = Port->Device;
    PDP_AUDIO_SIO Sio = &Dev->Sio;
    ULONGLONG DeadlineMs;

    if (!Port->SioRunning)
        return;

    WdfSpinLockAcquire(Sio->MboxLock);
    Port->SioTerminating = TRUE;
    WdfSpinLockRelease(Sio->MboxLock);

    if (Sio->Booted && !Sio->Crashed) {
        WdfWaitLockAcquire(Sio->CallLock, NULL);
        (VOID)DpSioSyncCallLocked(Dev, ntasi_sio_build_terminate_msg((UINT8)Port->SioChan, 0u), NULL);
        WdfWaitLockRelease(Sio->CallLock);

        DeadlineMs = (KeQueryInterruptTime() / 10000ULL) + DP_SIO_TERM_TIMEOUT_MS;
        while ((Port->SioInflight > 0u || Port->SioIssuePending) &&
               !Sio->Crashed && (KeQueryInterruptTime() / 10000ULL) < DeadlineMs) {
            DpSioDrainMailbox(Dev);
            KeStallExecutionProcessor(100);
        }
    }

    WdfSpinLockAcquire(Sio->MboxLock);
    Port->SioRunning      = FALSE;
    Port->SioTerminating  = FALSE;
    Port->SioIssuePending = FALSE;
    Port->SioInflight     = 0u;
    WdfSpinLockRelease(Sio->MboxLock);

    if (InterlockedDecrement(&Sio->ActiveStreams) < 0)
        InterlockedExchange(&Sio->ActiveStreams, 0);
    DpSioUpdateTimerState(Dev);
    DpSioPublishTelemetry(Dev);
}
