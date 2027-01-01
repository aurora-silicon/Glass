/* SPDX-License-Identifier: MIT */

#include "AppleCodec.h"

#include <intrin.h>

#include "AppleAdtWin.h"
#include "ApplePmgrCore.h"

#define CODEC_GROW_BYTES        (1024u * 1024u)
#define CODEC_SPIN_MICROSECONDS 100u
#define CODEC_PMGR_BUSY         APPLE_PMGR_PARENT_OFF
#define CODEC_DART_POLL_LIMIT   2000u
#define CODEC_ACL_TAG           'cdoC'

/* CTR_EL0: bits 19:16 are the length of the shortest data cache line, in words of 4 bytes, as a power of two. */
#define CACHE_TYPE_REGISTER     ARM64_SYSREG(3, 3, 0, 0, 1)

/* -------------------------------------------------------------- basics */

void CodecSleep(uint32_t Microseconds)
{
    LARGE_INTEGER Time;

    Time.QuadPart = -10ll * Microseconds;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &Time);
}

NTSTATUS CodecClockCreate(CODEC_CLOCK *Clock)
{
    LARGE_INTEGER Frequency;

    (void)KeQueryPerformanceCounter(&Frequency);
    Clock->Frequency = Frequency.QuadPart;
    Clock->Timer = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION);
    return Clock->Timer != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

void CodecClockDelete(CODEC_CLOCK *Clock)
{
    if (Clock->Timer != NULL) {
        (void)ExDeleteTimer(Clock->Timer, TRUE, FALSE, NULL);
        Clock->Timer = NULL;
    }
}

void CodecClockStart(CODEC_CLOCK *Clock)
{
    Clock->Start = KeQueryPerformanceCounter(NULL).QuadPart;
}

uint32_t CodecClockRead(const CODEC_CLOCK *Clock)
{
    return (uint32_t)((KeQueryPerformanceCounter(NULL).QuadPart - Clock->Start) * 1000000ll / Clock->Frequency);
}

/* A small picture is done before a sleeping thread would wake up. */
void CodecClockPause(const CODEC_CLOCK *Clock)
{
    LARGE_INTEGER Limit;

    if (CodecClockRead(Clock) < CODEC_SPIN_MICROSECONDS) {
        KeStallExecutionProcessor(5);
        return;
    }
    (void)ExSetTimer(Clock->Timer, -5000ll, 0ll, NULL);
    Limit.QuadPart = -200000ll;
    (void)KeWaitForSingleObject(Clock->Timer, Executive, KernelMode, FALSE, &Limit);
}

uint32_t CodecChipId(void)
{
    return AppleAdtWinDetectChipId();
}

PUCHAR CodecMap(uint64_t Address, SIZE_T Bytes)
{
    PHYSICAL_ADDRESS Physical;

    if (Address == 0ull || Bytes == 0u) {
        return NULL;
    }
    Physical.QuadPart = (LONGLONG)Address;
    return (PUCHAR)MmMapIoSpaceEx(Physical, Bytes, PAGE_READWRITE | PAGE_NOCACHE);
}

NTSTATUS CodecPlaceFindFirst(const char *const *Engines, uint32_t EngineCount,
                             const char *const *Darts, uint32_t DartCount,
                             CODEC_TREE_NODE *Node, CODEC_PLACE *Place,
                             uint32_t *OutChipId)
{
    APPLE_ADT_WIN_MAP Map;
    NTSTATUS Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    uint32_t EngineIdx = 0u, DartIdx = 0u;
    CODEC_TREE_NODE DartProbe;

    if (OutChipId != NULL) {
        *OutChipId = 0u;
    }
    RtlZeroMemory(Node, sizeof(*Node));
    RtlZeroMemory(Place, sizeof(*Place));
    if (Engines == NULL || EngineCount == 0u || Darts == NULL || DartCount == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!AppleAdtWinMapLive(&Map)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (OutChipId != NULL) {
        *OutChipId = Map.ChipId;
    }
    if (CodecTreeFirstNode(Map.Bytes, Map.Size, Engines, EngineCount, Node, &EngineIdx) &&
        CodecTreeFirstNode(Map.Bytes, Map.Size, Darts, DartCount, &DartProbe, &DartIdx)) {
        if (CodecTreeResolvePlace(Map.Bytes, Map.Size, Engines[EngineIdx], Darts[DartIdx], Node, Place)) {
            Status = STATUS_SUCCESS;
        }
    }
    AppleAdtWinUnmap(&Map);
    return Status;
}

NTSTATUS CodecPlaceFind(const char *Engine, const char *Dart, CODEC_TREE_NODE *Node, CODEC_PLACE *Place)
{
    return CodecPlaceFindFirst(&Engine, 1u, &Dart, 1u, Node, Place, NULL);
}

/* -------------------------------------------------------- power domain */

static NTSTATUS PowerMapReg(CODEC_BLOCK *Block, uint64_t PhysAddr, CODEC_POWER_REG *Out)
{
    const uint64_t PageBase = PhysAddr & ~(uint64_t)(PAGE_SIZE - 1u);
    const uint32_t Offset = (uint32_t)(PhysAddr - PageBase);
    uint32_t i;

    Out->Base = NULL;
    Out->Offset = 0u;
    if (PhysAddr == 0ull || (PhysAddr & 3ull) != 0ull || Offset + 4u > PAGE_SIZE) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (i = 0u; i < Block->PowerPageCount; i++) {
        if (Block->PowerPages[i].Base == PageBase) {
            Out->Base = Block->PowerPages[i].Mapping;
            Out->Offset = Offset;
            return STATUS_SUCCESS;
        }
    }
    if (Block->PowerPageCount >= CODEC_POWER_MAX_PAGES) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Out->Base = CodecMap(PageBase, PAGE_SIZE);
    if (Out->Base == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Block->PowerPages[Block->PowerPageCount].Base = PageBase;
    Block->PowerPages[Block->PowerPageCount].Mapping = Out->Base;
    Block->PowerPageCount++;
    Out->Offset = Offset;
    return STATUS_SUCCESS;
}

static NTSTATUS PowerSetReg(const CODEC_POWER_REG *Reg, uint32_t State)
{
    uint32_t i;

    if (Reg->Base == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    CodecWrite(Reg->Base, Reg->Offset,
               apple_pmgr_set_mode_value(CodecRead(Reg->Base, Reg->Offset), (uint8_t)State));
    for (i = 0u; i < APPLE_PMGR_POLL_TIMEOUT; i++) {
        if (apple_pmgr_mode_reached(CodecRead(Reg->Base, Reg->Offset), (uint8_t)State)) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_DEVICE_POWER_FAILURE;
}

static NTSTATUS PowerEnsureParentsOn(CODEC_BLOCK *Block)
{
    uint32_t i;

    for (i = 0u; i < Block->ParentCount; i++) {
        const CODEC_POWER_REG *Parent = &Block->Parents[i];
        uint32_t Current;

        if (Parent->Base == NULL) {
            continue;
        }
        Current = CodecRead(Parent->Base, Parent->Offset);
        if (apple_pmgr_mode_reached(Current, APPLE_PMGR_PS_ACTIVE) ||
            (Current & APPLE_PMGR_AUTO_ENABLE) != 0u) {
            continue;
        }
        {
            NTSTATUS Status = PowerSetReg(Parent, APPLE_PMGR_PS_ACTIVE);

            if (!NT_SUCCESS(Status)) {
                return Status;
            }
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS CodecPowerSet(CODEC_BLOCK *Block, uint32_t State)
{
    if (State == APPLE_PMGR_PS_ACTIVE) {
        NTSTATUS ParentStatus = PowerEnsureParentsOn(Block);

        if (!NT_SUCCESS(ParentStatus)) {
            return ParentStatus;
        }
    }
    return PowerSetReg(&Block->PowerReg, State);
}

NTSTATUS CodecPowerSetSecond(CODEC_BLOCK *Block, uint32_t State)
{
    if (Block->SecondPowerReg.Base == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (State == APPLE_PMGR_PS_ACTIVE) {
        NTSTATUS ParentStatus = PowerEnsureParentsOn(Block);

        if (!NT_SUCCESS(ParentStatus)) {
            return ParentStatus;
        }
    }
    return PowerSetReg(&Block->SecondPowerReg, State);
}

NTSTATUS CodecPowerReset(CODEC_BLOCK *Block)
{
    const CODEC_POWER_REG *Reg = &Block->PowerReg;
    uint32_t Before;
    BOOLEAN Quiesced = FALSE;
    uint32_t i;

    if (Reg->Base == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Before = CodecRead(Reg->Base, Reg->Offset) &
             ~(APPLE_PMGR_WAS_CLKGATED | APPLE_PMGR_WAS_PWRGATED |
               CODEC_PMGR_BUSY | APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET);

    /* Quiesce via DEV_DISABLE alone and wait for !BUSY before asserting RESET. */
    CodecWrite(Reg->Base, Reg->Offset, Before | APPLE_PMGR_DEV_DISABLE);
    for (i = 0u; i < APPLE_PMGR_POLL_TIMEOUT; i++) {
        if ((CodecRead(Reg->Base, Reg->Offset) & CODEC_PMGR_BUSY) == 0u) {
            Quiesced = TRUE;
            break;
        }
        KeStallExecutionProcessor(1);
    }
    if (!Quiesced) {
        return STATUS_IO_TIMEOUT;
    }
    CodecWrite(Reg->Base, Reg->Offset, Before | APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET);
    KeStallExecutionProcessor(50);
    CodecWrite(Reg->Base, Reg->Offset, Before | APPLE_PMGR_DEV_DISABLE);
    KeStallExecutionProcessor(20);
    CodecWrite(Reg->Base, Reg->Offset, Before);
    KeStallExecutionProcessor(20);
    return CodecPowerSet(Block, APPLE_PMGR_PS_ACTIVE);
}

/* ---------------------------------------------------------------- DART */

static int DartIoRead32(void *Ctx, uint32_t Offset, uint32_t *Val)
{
    const CODEC_BLOCK *Block = (const CODEC_BLOCK *)Ctx;

    if (Block == NULL || Block->Dart == NULL || Val == NULL ||
        (Offset & 3u) != 0u || Offset > Block->DartBytes || Block->DartBytes - Offset < 4u) {
        return -1;
    }
    *Val = CodecRead(Block->Dart, Offset);
    return 0;
}

static int DartIoWrite32(void *Ctx, uint32_t Offset, uint32_t Val)
{
    const CODEC_BLOCK *Block = (const CODEC_BLOCK *)Ctx;

    if (Block == NULL || Block->Dart == NULL ||
        (Offset & 3u) != 0u || Offset > Block->DartBytes || Block->DartBytes - Offset < 4u) {
        return -1;
    }
    CodecWrite(Block->Dart, Offset, Val);
    return 0;
}

static int DartIoBarrier(void *Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
    __dsb(_ARM64_BARRIER_SY);
    return 0;
}

static void DartIoDelayUs(void *Ctx, uint32_t Us)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeStallExecutionProcessor(Us);
}

uint32_t CodecStreamMask(const CODEC_STREAM *Stream)
{
    return (Stream->Number < 32u ? (1u << Stream->Number) : 0u) | Stream->Also;
}

static void StreamFlush(const CODEC_STREAM *Stream)
{
    CODEC_BLOCK *Block = Stream->Block;
    const uint32_t Mask = CodecStreamMask(Stream);
    uint32_t i;

    ExAcquireFastMutex(&Block->CommandLock);
    for (i = 0u; i < 32u && (Mask >> i) != 0u; i++) {
        if (((Mask >> i) & 1u) != 0u) {
            (void)apple_dart_tlb_flush_sid(&Block->DartInfo, &Block->DartIo, i,
                                           CODEC_DART_POLL_LIMIT, NULL);
        }
    }
    ExReleaseFastMutex(&Block->CommandLock);
}

/* On T8110 v2.2+, a stream that faulted can stay locked until FLUSH_UNLOCK. */
static void DartUnlockLocked(CODEC_BLOCK *Block)
{
    uint32_t Diag = 0u;
    uint32_t i;

    if (Block->DartInfo.gen != APPLE_DART_GEN_T8110 || !Block->DartInfo.has_v2_tlbi) {
        return;
    }
    if (DartIoRead32(Block, APPLE_DART_T8110_REG_DIAG_LOCK, &Diag) != 0 ||
        (Diag & APPLE_DART_T8110_DIAG_LOCK_ON_ERR) == 0u) {
        return;
    }
    __dsb(_ARM64_BARRIER_SY);
    for (i = 0u; i < CODEC_DART_POLL_LIMIT; i++) {
        if ((CodecRead(Block->Dart, APPLE_DART_T8110_REG_TLB_CMD) & APPLE_DART_T8110_TLB_BUSY) == 0u) {
            break;
        }
        KeStallExecutionProcessor(1);
    }
    /* FLUSH_UNLOCK (opcode 4, 0x400) intentionally omits V2 bit 15. */
    CodecWrite(Block->Dart, APPLE_DART_T8110_REG_TLB_CMD, APPLE_DART_T8110_TLB_CMD_FLUSH_UNLOCK);
    for (i = 0u; i < CODEC_DART_POLL_LIMIT; i++) {
        if ((CodecRead(Block->Dart, APPLE_DART_T8110_REG_TLB_CMD) & APPLE_DART_T8110_TLB_BUSY) == 0u) {
            break;
        }
        KeStallExecutionProcessor(1);
    }
    CodecWrite(Block->Dart, APPLE_DART_T8110_REG_DIAG_LOCK, 0u);
}

NTSTATUS CodecDartStart(CODEC_BLOCK *Block, uint32_t Mask)
{
    bool Locked = false;
    uint32_t i;

    if (apple_dart_is_locked(&Block->DartInfo, &Block->DartIo, &Locked) != APPLE_DART_OK || Locked) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;       /* somebody else's tables, for good */
    }
    ExAcquireFastMutex(&Block->CommandLock);
    DartUnlockLocked(Block);
    for (i = 0u; i < 32u && (Mask >> i) != 0u; i++) {
        if (((Mask >> i) & 1u) != 0u) {
            (void)apple_dart_stream_disable(&Block->DartInfo, &Block->DartIo, i);
        }
    }
    ExReleaseFastMutex(&Block->CommandLock);
    return STATUS_SUCCESS;
}

void CodecStreamLoad(const CODEC_STREAM *Stream)
{
    CODEC_BLOCK *Block = Stream->Block;
    const uint32_t Mask = CodecStreamMask(Stream);
    const uint64_t RootPa = Block->DartInfo.four_level ? Stream->Root.Physical : Stream->Level1.Physical;
    const uint32_t Tcr = apple_dart_tcr_translate_bits(&Block->DartInfo);
    uint32_t Ttbr = 0u;
    uint32_t i, t;

    if (apple_dart_encode_ttbr(&Block->DartInfo, RootPa, &Ttbr) != APPLE_DART_OK) {
        return;
    }
    for (i = 0u; i < 32u && (Mask >> i) != 0u; i++) {
        if (((Mask >> i) & 1u) != 0u) {
            for (t = 1u; t < Block->DartInfo.ttbr_count; t++) {
                (void)DartIoWrite32(Block, apple_dart_ttbr_offset(Block->DartInfo.gen, i, t), 0u);
            }
            (void)DartIoWrite32(Block, apple_dart_ttbr_offset(Block->DartInfo.gen, i, 0u), Ttbr);
            (void)DartIoWrite32(Block, apple_dart_tcr_offset(Block->DartInfo.gen, i), Tcr);
        }
    }
    StreamFlush(Stream);
}

void CodecDartEnable(CODEC_BLOCK *Block, uint32_t Mask)
{
    uint32_t i;

    ExAcquireFastMutex(&Block->CommandLock);
    for (i = 0u; i < 32u && (Mask >> i) != 0u; i++) {
        if (((Mask >> i) & 1u) != 0u) {
            (void)apple_dart_stream_enable(&Block->DartInfo, &Block->DartIo, i);
        }
    }
    ExReleaseFastMutex(&Block->CommandLock);
}

void CodecDartStop(CODEC_BLOCK *Block, uint32_t Mask)
{
    uint32_t i, t;

    ExAcquireFastMutex(&Block->CommandLock);
    for (i = 0u; i < 32u && (Mask >> i) != 0u; i++) {
        if (((Mask >> i) & 1u) != 0u) {
            (void)apple_dart_stream_disable(&Block->DartInfo, &Block->DartIo, i);
            (void)DartIoWrite32(Block, apple_dart_tcr_offset(Block->DartInfo.gen, i), 0u);
            for (t = 0u; t < Block->DartInfo.ttbr_count; t++) {
                (void)DartIoWrite32(Block, apple_dart_ttbr_offset(Block->DartInfo.gen, i, t), 0u);
            }
        }
    }
    ExReleaseFastMutex(&Block->CommandLock);
}

void CodecStreamCut(const CODEC_STREAM *Stream)
{
    CODEC_BLOCK *Block = Stream->Block;
    const uint32_t Mask = CodecStreamMask(Stream);
    uint32_t i;

    ExAcquireFastMutex(&Block->CommandLock);
    for (i = 0u; i < 32u && (Mask >> i) != 0u; i++) {
        if (((Mask >> i) & 1u) != 0u) {
            (void)apple_dart_stream_disable(&Block->DartInfo, &Block->DartIo, i);
            (void)apple_dart_tlb_flush_sid(&Block->DartInfo, &Block->DartIo, i,
                                           CODEC_DART_POLL_LIMIT, NULL);
        }
    }
    ExReleaseFastMutex(&Block->CommandLock);
}

uint32_t CodecStreamFault(const CODEC_STREAM *Stream)
{
    CODEC_BLOCK *Block = Stream->Block;
    const uint32_t Mask = CodecStreamMask(Stream);

    if (Block->DartInfo.gen == APPLE_DART_GEN_T8020 ||
        Block->DartInfo.gen == APPLE_DART_GEN_T6000) {
        uint32_t Err = 0u;

        if (DartIoRead32(Block, APPLE_DART_T8020_REG_ERROR, &Err) != 0 ||
            (Err & APPLE_DART_T8020_ERROR_FLAG) == 0u) {
            return 0u;
        }
        {
            const uint32_t Sid = (Err & APPLE_DART_T8020_ERROR_STREAM_MASK) >>
                                 APPLE_DART_T8020_ERROR_STREAM_SHIFT;

            if (Sid < 32u && ((Mask >> Sid) & 1u) != 0u) {
                (void)DartIoWrite32(Block, APPLE_DART_T8020_REG_ERROR, Err);
                return Err;
            }
        }
        return 0u;
    }

    if (Block->DartInfo.gen == APPLE_DART_GEN_T8110 && !Block->DartInfo.has_v2_tlbi) {
        uint32_t Err = 0u, ErrStreams = 0u;

        if (DartIoRead32(Block, APPLE_DART_T8110_REG_ERROR, &Err) != 0 ||
            (Err & APPLE_DART_T8110_ERROR_FLAG) == 0u) {
            return 0u;
        }
        if (DartIoRead32(Block, APPLE_DART_T8110_REG_ERROR_STREAMS, &ErrStreams) != 0 ||
            (ErrStreams & Mask) == 0u) {
            return 0u;
        }
        (void)DartIoWrite32(Block, APPLE_DART_T8110_REG_ERROR_STREAMS, ErrStreams & Mask);
        if ((ErrStreams & ~Mask) == 0u) {
            (void)DartIoWrite32(Block, APPLE_DART_T8110_REG_ERROR, Err);
        }
        return Err;
    }

    if (Block->DartInfo.gen == APPLE_DART_GEN_T8110 && Block->DartInfo.has_v2_tlbi) {
        uint32_t Faults = 0u, Fault = 0u, i;

        if (APPLE_DART_T8110_REG_EXCEPTION_BASE + 4u > Block->DartBytes) {
            return 0u;
        }
        Faults = CodecRead(Block->Dart, APPLE_DART_T8110_REG_EXCEPTION_BASE) & Mask;
        if (Faults == 0u) {
            return 0u;
        }
        for (i = 0u; i < 32u && (Faults >> i) != 0u; i++) {
            const uint32_t SidOff = APPLE_DART_T8110_REG_ERR_SID_BASE +
                                    APPLE_DART_T8110_ERR_SID_STRIDE * i;

            if (((Faults >> i) & 1u) != 0u && SidOff + 4u <= Block->DartBytes) {
                const uint32_t Info = CodecRead(Block->Dart, SidOff);

                CodecWrite(Block->Dart, SidOff, Info);
                if (Fault == 0u) {
                    Fault = Info;
                }
            }
        }
        CodecWrite(Block->Dart, APPLE_DART_T8110_REG_EXCEPTION_BASE, Faults);
        ExAcquireFastMutex(&Block->CommandLock);
        DartUnlockLocked(Block);
        ExReleaseFastMutex(&Block->CommandLock);
        return Fault != 0u ? Fault : Faults;
    }

    return 0u;
}

/* The tables are read by the DART only, and written here without a cache in between. */
static NTSTATUS TableAllocate(const CODEC_BLOCK *Block, CODEC_TABLE *Table)
{
    PHYSICAL_ADDRESS Low, High, Boundary;
    PVOID Memory;

    Low.QuadPart = 0;
    High.QuadPart = (LONGLONG)(Block->PhysicalLimit - 1ull);
    Boundary.QuadPart = CODEC_PAGE_BYTES;       /* one page that crosses none is aligned */
    Memory = MmAllocateContiguousMemorySpecifyCacheNode(
        CODEC_PAGE_BYTES, Low, High, Boundary, MmNonCached, MM_ANY_NODE_OK);
    if (Memory == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Memory, CODEC_PAGE_BYTES);
    Table->Entries = (volatile uint64_t *)Memory;
    Table->Physical = (uint64_t)MmGetPhysicalAddress(Memory).QuadPart;
    return STATUS_SUCCESS;
}

static void TableFree(CODEC_TABLE *Table)
{
    if (Table->Entries != NULL) {
        MmFreeContiguousMemorySpecifyCache((PVOID)(ULONG_PTR)Table->Entries, CODEC_PAGE_BYTES, MmNonCached);
        Table->Entries = NULL;
        Table->Physical = 0ull;
    }
}

NTSTATUS CodecStreamCreate(CODEC_STREAM *Stream, CODEC_BLOCK *Block, uint32_t Number)
{
    NTSTATUS Status;

    Stream->Block = Block;
    Stream->Number = Number;
    if (Block->DartInfo.four_level) {
        struct apple_dart_iova_walk Walk;
        uint64_t Pte = 0ull;

        Status = TableAllocate(Block, &Stream->Root);
        if (NT_SUCCESS(Status)) {
            Status = TableAllocate(Block, &Stream->Level1);
        }
        if (NT_SUCCESS(Status)) {
            if (apple_dart_iova_indices(&Block->DartInfo, Block->WindowBase, &Walk) != APPLE_DART_OK ||
                apple_dart_encode_table_pte(&Block->DartInfo, Stream->Level1.Physical, false, &Pte) != APPLE_DART_OK) {
                Status = STATUS_DEVICE_CONFIGURATION_ERROR;
            } else {
                Stream->Root.Entries[Walk.l0_idx] = Pte;
            }
        }
        return Status;
    }

    /* 2-level (T8020/T6000) and 3-level (T8110 va_width <= 36): TTBR points directly to Level1. */
    return TableAllocate(Block, &Stream->Level1);
}

void CodecStreamDestroy(CODEC_STREAM *Stream)
{
    TableFree(&Stream->Level1);
    TableFree(&Stream->Root);
}

/* ------------------------------------------------------------- a block */

NTSTATUS CodecBlockOpen(CODEC_BLOCK *Block, const CODEC_PLACE *Place, uint32_t Streams)
{
    NTSTATUS Status;
    uint32_t i;
    int Rc;

    RtlZeroMemory(Block, sizeof(*Block));
    ExInitializeFastMutex(&Block->CommandLock);

    /* Fail closed on Gen3 or unknown/conflicting DART before mapping or touching MMIO. */
    if (Place->DartGen == APPLE_DART_GEN_GEN3 ||
        Place->DartGen == APPLE_DART_GEN_UNKNOWN ||
        Place->DartGen == APPLE_DART_GEN_CONFLICT) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleCodec: unsupported DART generation %s (gen=%u); failing closed\n",
                   apple_dart_gen_name((enum apple_dart_gen)Place->DartGen), Place->DartGen);
        return STATUS_NOT_SUPPORTED;
    }
    if (Streams == 0u || Streams > 32u || Place->Power == 0ull || Place->Dart == 0ull ||
        Place->DartBytes < CODEC_TREE_DART_MIN_BYTES || Place->DartBytes > CODEC_TREE_DART_MAX_BYTES) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (i = 0u; i < Place->ParentCount && i < CODEC_TREE_POWER_CHAIN_MAX; i++) {
        Status = PowerMapReg(Block, Place->Parents[i], &Block->Parents[i]);
        if (!NT_SUCCESS(Status)) {
            CodecBlockClose(Block);
            return Status;
        }
        Block->ParentCount++;
    }
    Status = PowerMapReg(Block, Place->Power, &Block->PowerReg);
    if (!NT_SUCCESS(Status)) {
        CodecBlockClose(Block);
        return Status;
    }
    if (Place->SecondPower != 0ull) {
        Status = PowerMapReg(Block, Place->SecondPower, &Block->SecondPowerReg);
        if (!NT_SUCCESS(Status)) {
            CodecBlockClose(Block);
            return Status;
        }
    }

    Block->DartBytes = Place->DartBytes;
    Block->Dart = CodecMap(Place->Dart, Place->DartBytes);
    if (Block->Dart == NULL) {
        CodecBlockClose(Block);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Block->DartIo.ctx = Block;
    Block->DartIo.read32 = DartIoRead32;
    Block->DartIo.write32 = DartIoWrite32;
    Block->DartIo.barrier = DartIoBarrier;
    Block->DartIo.delay_us = DartIoDelayUs;
    Block->DartIo.gen3_tlbi = NULL;

    Status = CodecPowerSet(Block, APPLE_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(Status)) {
        CodecBlockClose(Block);
        return Status;
    }

    Rc = apple_dart_probe_hw(&Block->DartIo, (enum apple_dart_gen)Place->DartGen,
                             Block->DartBytes, &Block->DartInfo);
    if (Rc != APPLE_DART_OK ||
        Block->DartInfo.page_shift != CODEC_PAGE_SHIFT ||
        Block->DartInfo.pa_width < 36u || Block->DartInfo.pa_width > 42u ||
        Block->DartInfo.sid_count < Streams) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleCodec: DART probe failed (gen=%s rc=%d pshift=%u pa=%u va=%u sids=%u need=%u)\n",
                   apple_dart_gen_name((enum apple_dart_gen)Place->DartGen), Rc,
                   Block->DartInfo.page_shift, Block->DartInfo.pa_width,
                   Block->DartInfo.va_width, Block->DartInfo.sid_count, Streams);
        (void)CodecPowerSet(Block, APPLE_PMGR_PS_PWRGATE);
        CodecBlockClose(Block);
        return (Rc == APPLE_DART_ERR_UNSUPPORTED) ? STATUS_NOT_SUPPORTED
                                                  : STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Block->DartVersion = Block->DartInfo.version;
    Block->PhysicalLimit = 1ull << Block->DartInfo.pa_width;
    if (Block->DartInfo.four_level && Block->DartInfo.va_width >= 41u) {
        Block->WindowBase = CODEC_WINDOW;
        Block->SlotStride = 0x40ull * CODEC_LEAF_BYTES;
    } else {
        Block->WindowBase = CODEC_WINDOW_LOW;
        Block->SlotStride = 0x10000000ull;
    }
    return STATUS_SUCCESS;
}

void CodecBlockClose(CODEC_BLOCK *Block)
{
    uint32_t i;

    if (Block->Dart != NULL) {
        MmUnmapIoSpace(Block->Dart, Block->DartBytes);
        Block->Dart = NULL;
    }
    for (i = 0u; i < Block->PowerPageCount; i++) {
        if (Block->PowerPages[i].Mapping != NULL) {
            MmUnmapIoSpace(Block->PowerPages[i].Mapping, PAGE_SIZE);
            Block->PowerPages[i].Mapping = NULL;
        }
    }
    Block->PowerPageCount = 0u;
    Block->PowerReg.Base = NULL;
    Block->SecondPowerReg.Base = NULL;
    Block->ParentCount = 0u;
}

/* ------------------------------------------------------------- buffers */

void CodecMemorySync(const CODEC_MEMORY *Memory, uint32_t Offset, uint32_t Bytes)
{
    const uint32_t Line = 4u << ((_ReadStatusReg(CACHE_TYPE_REGISTER) >> 16) & 0xfu);
    ULONG_PTR At = (ULONG_PTR)Memory->Address + Offset;
    const ULONG_PTR End = At + Bytes;

    for (At &= ~(ULONG_PTR)(Line - 1u); At < End; At += Line) {
        __asm__ __volatile__("dc civac, %0" :: "r"(At) : "memory");
    }
    __dsb(_ARM64_BARRIER_SY);
}

/*
 * Takes the pages out of the tables before they go back to Windows. Powered
 * says whether the DART can remember the old entries.
 */
void CodecMemoryFree(CODEC_MEMORY *Memory, BOOLEAN Powered)
{
    uint32_t i;

    if (Memory->Mdl == NULL) {
        return;
    }
    for (i = 0u; i < Memory->Bytes >> CODEC_PAGE_SHIFT; i++) {
        Memory->Leaf[i >> 11].Entries[i & 0x7ffu] = 0ull;
    }
    if (Powered) {
        StreamFlush(Memory->Stream);
    }
    if (Memory->Address != NULL) {
        MmUnmapLockedPages(Memory->Address, Memory->Mdl);
    }
    MmFreePagesFromMdl(Memory->Mdl);
    ExFreePool(Memory->Mdl);
    Memory->Mdl = NULL;
    Memory->Address = NULL;
    Memory->Bytes = 0u;
    Memory->Owner = 0ull;
}

void CodecMemoryDestroy(CODEC_MEMORY *Memory)
{
    uint32_t i;

    CodecMemoryFree(Memory, FALSE);
    for (i = 0u; i < CODEC_LEAVES; i++) {
        TableFree(&Memory->Leaf[i]);
    }
}

/* The physical address of one 16 KB page, or 0 if Windows gave us something else. */
static uint64_t MemoryPage(const CODEC_MEMORY *Memory, uint32_t Page)
{
    const PFN_NUMBER *Frames = MmGetMdlPfnArray(Memory->Mdl);
    const uint32_t Per = CODEC_PAGE_BYTES / PAGE_SIZE;
    const uint64_t First = Frames[(size_t)Page * Per];
    uint32_t i;

    if ((First & (Per - 1u)) != 0u ||
        ((First << PAGE_SHIFT) + CODEC_PAGE_BYTES) > Memory->Stream->Block->PhysicalLimit) {
        return 0ull;
    }
    for (i = 1u; i < Per; i++) {
        if (Frames[(size_t)Page * Per + i] != First + i) {
            return 0ull;
        }
    }
    return First << PAGE_SHIFT;
}

NTSTATUS CodecMemoryGrow(CODEC_MEMORY *Memory, uint32_t Bytes)
{
    CODEC_STREAM *Stream = Memory->Stream;
    CODEC_BLOCK *Block = Stream->Block;
    struct apple_dart_iova_walk Walk;
    PHYSICAL_ADDRESS Low, High, Chunk;
    NTSTATUS Status = STATUS_SUCCESS;
    uint32_t Pages, LeafCount, i;

    if (Bytes <= Memory->Bytes) {
        return STATUS_SUCCESS;
    }
    if (Bytes > CODEC_MAX_BYTES) {
        return STATUS_NOT_SUPPORTED;
    }
    CodecMemoryFree(Memory, TRUE);
    Bytes = (Bytes + CODEC_GROW_BYTES - 1u) & ~(CODEC_GROW_BYTES - 1u);
    Pages = Bytes >> CODEC_PAGE_SHIFT;
    LeafCount = (Pages + 0x7ffu) >> 11;

    if (apple_dart_iova_indices(&Block->DartInfo, Memory->Device, &Walk) != APPLE_DART_OK ||
        Walk.l2_idx != 0u || Walk.ttbr_idx != 0u ||
        Walk.l1_idx + LeafCount > Block->DartInfo.entries_per_table) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (i = 0u; i < LeafCount; i++) {
        if (Memory->Leaf[i].Entries == NULL) {
            uint64_t TablePte = 0ull;

            Status = TableAllocate(Block, &Memory->Leaf[i]);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            if (apple_dart_encode_table_pte(&Block->DartInfo, Memory->Leaf[i].Physical,
                                            false, &TablePte) != APPLE_DART_OK) {
                TableFree(&Memory->Leaf[i]);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            Stream->Level1.Entries[Walk.l1_idx + i] = TablePte;
        }
    }

    Low.QuadPart = 0;
    High.QuadPart = (LONGLONG)(Block->PhysicalLimit - 1ull);
    Chunk.QuadPart = CODEC_PAGE_BYTES;
    Memory->Mdl = MmAllocatePagesForMdlEx(Low, High, Chunk, Bytes, MmCached,
                                          MM_ALLOCATE_FULLY_REQUIRED | MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS);
    if (Memory->Mdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (MmGetMdlByteCount(Memory->Mdl) == Bytes) {
        Memory->Bytes = Bytes;
        Memory->Address = MmMapLockedPagesSpecifyCache(Memory->Mdl, KernelMode, MmCached, NULL, FALSE,
                                                       NormalPagePriority | MdlMappingNoExecute);
    }
    if (Memory->Address == NULL) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
    }
    for (i = 0u; NT_SUCCESS(Status) && i < Pages; i++) {
        const uint64_t Physical = MemoryPage(Memory, i);
        uint64_t Entry = 0ull;

        if (Physical == 0ull ||
            apple_dart_encode_leaf_pte(&Block->DartInfo, Physical, 0ull, &Entry) != APPLE_DART_OK) {
            Status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            Memory->Leaf[i >> 11].Entries[i & 0x7ffu] = Entry;
        }
    }
    if (!NT_SUCCESS(Status)) {
        CodecMemoryFree(Memory, TRUE);
        return Status;
    }
    StreamFlush(Stream);
    CodecMemorySync(Memory, 0u, Bytes);                 /* Windows cleared the pages in the cache */
    return STATUS_SUCCESS;
}

NTSTATUS CodecMemoryPrepare(CODEC_MEMORY *Memory, uint32_t Bytes, uint64_t Owner)
{
    NTSTATUS Status = CodecMemoryGrow(Memory, Bytes);

    if (NT_SUCCESS(Status) && Memory->Owner != Owner) {
        if (Memory->Owner != 0ull) {                    /* new pages are already clear */
            RtlZeroMemory(Memory->Address, Memory->Bytes);
            CodecMemorySync(Memory, 0u, Memory->Bytes);
        }
        Memory->Owner = Owner;
    }
    return Status;
}

/* ------------------------------------------------------------ programs */

NTSTATUS CodecFromProgram(PUCHAR Target, uint32_t TargetStride, uint64_t Source, uint32_t SourceStride,
                          uint32_t Bytes, uint32_t Rows)
{
    if (Rows == 0u || Bytes == 0u) {
        return STATUS_SUCCESS;
    }
    __try {
        ProbeForRead((PVOID)(ULONG_PTR)Source, (SIZE_T)SourceStride * (Rows - 1u) + Bytes, 1u);
        CodecCopyPlane(Target, TargetStride, (const UCHAR *)(ULONG_PTR)Source, SourceStride, Bytes, Rows);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_ACCESS_VIOLATION;
    }
    return STATUS_SUCCESS;
}

NTSTATUS CodecToProgram(uint64_t Target, uint32_t TargetStride, const UCHAR *Source, uint32_t SourceStride,
                        uint32_t Bytes, uint32_t Rows)
{
    if (Rows == 0u || Bytes == 0u) {
        return STATUS_SUCCESS;
    }
    __try {
        ProbeForWrite((PVOID)(ULONG_PTR)Target, (SIZE_T)TargetStride * (Rows - 1u) + Bytes, 1u);
        CodecCopyPlane((UCHAR *)(ULONG_PTR)Target, TargetStride, Source, SourceStride, Bytes, Rows);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_ACCESS_VIOLATION;
    }
    return STATUS_SUCCESS;
}

void CodecApplyLpacDeviceDacl(PDEVICE_OBJECT DevObj)
{
    /* Apply a protected DACL granting SY/BA full access and AU/AC/LPAC
     * (S-1-15-2-2, ALL RESTRICTED APPLICATION PACKAGES) RW access so sandboxed
     * callers can open the codec device without relying on the limited WDM
     * SDDL alias table in WdfDeviceInitAssignSDDLString. */
    SID_IDENTIFIER_AUTHORITY NtAuth = SECURITY_NT_AUTHORITY;
    SID_IDENTIFIER_AUTHORITY AppPkgAuth = { { 0, 0, 0, 0, 0, 15 } };
    UCHAR SidSy[SECURITY_MAX_SID_SIZE];
    UCHAR SidBa[SECURITY_MAX_SID_SIZE];
    UCHAR SidAu[SECURITY_MAX_SID_SIZE];
    UCHAR SidAc[SECURITY_MAX_SID_SIZE];
    UCHAR SidLpac[SECURITY_MAX_SID_SIZE];
    PSID Sids[5] = {
        (PSID)SidSy, (PSID)SidBa, (PSID)SidAu, (PSID)SidAc, (PSID)SidLpac
    };
    ACCESS_MASK Masks[5] = {
        FILE_ALL_ACCESS,
        FILE_ALL_ACCESS,
        FILE_GENERIC_READ | FILE_GENERIC_WRITE,
        FILE_GENERIC_READ | FILE_GENERIC_WRITE,
        FILE_GENERIC_READ | FILE_GENERIC_WRITE
    };
    ULONG AclLen, i;
    PACL Dacl;
    SECURITY_DESCRIPTOR Sd;
    NTSTATUS Status;

    if (DevObj == NULL) {
        return;
    }

    RtlZeroMemory(SidSy, sizeof(SidSy));
    RtlZeroMemory(SidBa, sizeof(SidBa));
    RtlZeroMemory(SidAu, sizeof(SidAu));
    RtlZeroMemory(SidAc, sizeof(SidAc));
    RtlZeroMemory(SidLpac, sizeof(SidLpac));

    if (!NT_SUCCESS(RtlInitializeSid((PSID)SidSy, &NtAuth, 1))) {
        return;
    }
    *RtlSubAuthoritySid((PSID)SidSy, 0) = SECURITY_LOCAL_SYSTEM_RID;

    if (!NT_SUCCESS(RtlInitializeSid((PSID)SidBa, &NtAuth, 2))) {
        return;
    }
    *RtlSubAuthoritySid((PSID)SidBa, 0) = SECURITY_BUILTIN_DOMAIN_RID;
    *RtlSubAuthoritySid((PSID)SidBa, 1) = DOMAIN_ALIAS_RID_ADMINS;

    if (!NT_SUCCESS(RtlInitializeSid((PSID)SidAu, &NtAuth, 1))) {
        return;
    }
    *RtlSubAuthoritySid((PSID)SidAu, 0) = SECURITY_AUTHENTICATED_USER_RID;

    if (!NT_SUCCESS(RtlInitializeSid((PSID)SidAc, &AppPkgAuth, 2))) {
        return;
    }
    *RtlSubAuthoritySid((PSID)SidAc, 0) = 2u; /* SECURITY_APP_PACKAGE_BASE_RID */
    *RtlSubAuthoritySid((PSID)SidAc, 1) = 1u; /* S-1-15-2-1 (AC) */

    if (!NT_SUCCESS(RtlInitializeSid((PSID)SidLpac, &AppPkgAuth, 2))) {
        return;
    }
    *RtlSubAuthoritySid((PSID)SidLpac, 0) = 2u; /* SECURITY_APP_PACKAGE_BASE_RID */
    *RtlSubAuthoritySid((PSID)SidLpac, 1) = 2u; /* S-1-15-2-2 (LPAC) */

    AclLen = (ULONG)sizeof(ACL);
    for (i = 0u; i < 5u; i++) {
        AclLen += (ULONG)sizeof(ACCESS_ALLOWED_ACE) - (ULONG)sizeof(ULONG) + RtlLengthSid(Sids[i]);
    }
    AclLen = (AclLen + 3u) & ~3u;

    Dacl = (PACL)ExAllocatePool2(POOL_FLAG_PAGED, AclLen, CODEC_ACL_TAG);
    if (Dacl == NULL) {
        return;
    }

    Status = RtlCreateAcl(Dacl, AclLen, ACL_REVISION);
    for (i = 0u; NT_SUCCESS(Status) && i < 5u; i++) {
        Status = RtlAddAccessAllowedAce(Dacl, ACL_REVISION, Masks[i], Sids[i]);
    }
    if (NT_SUCCESS(Status)) {
        Status = RtlCreateSecurityDescriptor(&Sd, SECURITY_DESCRIPTOR_REVISION);
    }
    if (NT_SUCCESS(Status)) {
        Status = RtlSetDaclSecurityDescriptor(&Sd, TRUE, Dacl, FALSE);
    }
    if (NT_SUCCESS(Status)) {
        HANDLE Handle = NULL;

        Sd.Control |= SE_DACL_PROTECTED;
        Status = ObOpenObjectByPointer(DevObj, OBJ_KERNEL_HANDLE, NULL, WRITE_DAC, NULL, KernelMode, &Handle);
        if (NT_SUCCESS(Status)) {
            (void)ZwSetSecurityObject(Handle, DACL_SECURITY_INFORMATION, &Sd);
            ZwClose(Handle);
        }
    }
    ExFreePoolWithTag(Dacl, CODEC_ACL_TAG);
}
