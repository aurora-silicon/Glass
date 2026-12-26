/* SPDX-License-Identifier: MIT */

#include "AppleCodec.h"

#include <wdmsec.h>
#include <intrin.h>

#include "AppleAdtCore.h"
#include "AppleDartCore.h"
#include "ApplePmgrCore.h"

#define CODEC_GROW_BYTES        (1024u * 1024u)
#define CODEC_SPIN_MICROSECONDS 100u
#define CODEC_DART_MAX_BYTES    0x100000u

#ifndef PO_CB_SYSTEM_STATE_LOCK
#define PO_CB_SYSTEM_STATE_LOCK 3
#endif

/* CTR_EL0: bits 19:16 are the length of the shortest data cache line, in words of 4 bytes, as a power of two. */
#define CACHE_TYPE_REGISTER     ARM64_SYSREG(3, 3, 0, 0, 1)

/* DART registers. */
#define DART_PARAMS1            0x000u
#define DART_PARAMS3            0x008u
#define DART_PARAMS4            0x00cu
#define DART_COMMAND            0x080u
#define DART_COMMAND_BUSY       0x80000000u
#define DART_COMMAND_V2         0x8000u                 /* from version 2.2 on */
#define DART_COMMAND_FLUSH      0x100u                  /* one stream */
#define DART_COMMAND_UNLOCK     0x400u
#define DART_PROTECT            0x200u
#define DART_PROTECT_TABLES     0x1u
#define DART_FAULT_LOCK         0x210u
#define DART_FAULT_LOCK_ON      0x2u
#define DART_STREAM_ENABLE      0xc00u
#define DART_STREAM_DISABLE     0xc20u
#define DART_CONTROL(s)         (0x1000u + 4u * (s))
#define DART_CONTROL_TRANSLATE  0x1u
#define DART_CONTROL_FOUR_LEVEL 0x8u
#define DART_ROOT(s)            (0x1400u + 4u * (s))
#define DART_ROOT_VALID         0x1u
#define DART_FAULTS             0x4000u                 /* one bit per stream */
#define DART_FAULT_INFO(s)      (0x8000u + 0x40u * (s))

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
    PHYSICAL_ADDRESS Physical;
    const uint8_t *Tree;
    uint32_t ChipId;

    Physical.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
    Tree = (const uint8_t *)MmMapIoSpaceEx(Physical, APPLE_ADT_PROBE_BYTES, PAGE_READONLY);
    if (Tree == NULL) {
        return 0u;
    }
    ChipId = AppleAdtDetectChipId(Tree, APPLE_ADT_PROBE_BYTES);
    MmUnmapIoSpace((PVOID)(ULONG_PTR)Tree, APPLE_ADT_PROBE_BYTES);
    return ChipId;
}

PUCHAR CodecMap(uint64_t Address, SIZE_T Bytes)
{
    PHYSICAL_ADDRESS Physical;

    if (Address == 0ull) {
        return NULL;
    }
    Physical.QuadPart = (LONGLONG)Address;
    return (PUCHAR)MmMapIoSpaceEx(Physical, Bytes, PAGE_READWRITE | PAGE_NOCACHE);
}

NTSTATUS CodecPlaceFind(const char *Engine, const char *Dart, CODEC_TREE_NODE *Node, CODEC_PLACE *Place)
{
    const uint32_t Bytes = AppleAdtMapBytesForChip(CodecChipId());
    PHYSICAL_ADDRESS Physical;
    CODEC_TREE_NODE DartNode;
    const uint8_t *Tree;
    uint64_t Power, Second = 0ull;
    NTSTATUS Status = STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(Place, sizeof(*Place));
    Physical.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;
    Tree = (const uint8_t *)MmMapIoSpaceEx(Physical, Bytes, PAGE_READONLY);
    if (Tree == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (CodecTreeNode(Tree, Bytes, Engine, Node) && CodecTreeNode(Tree, Bytes, Dart, &DartNode) && Node->Gates != 0u) {
        Power = CodecTreePower(Tree, Bytes, Node->Gate[0]);
        if (Node->Gates > 1u) {
            Second = CodecTreePower(Tree, Bytes, Node->Gate[1]);
        }
        Place->Power = Power & ~(uint64_t)(PAGE_SIZE - 1u);
        Place->PowerOffset = (uint32_t)(Power - Place->Power);
        if (Second != 0ull && (Second & ~(uint64_t)(PAGE_SIZE - 1u)) == Place->Power) {
            Place->SecondOffset = (uint32_t)(Second - Place->Power);
        }
        Place->Dart = DartNode.Address[0];
        Place->DartBytes = (uint32_t)DartNode.Bytes[0];
        /* What this file touches of a DART ends below 0x4000. */
        if (Power != 0ull && Place->Dart != 0ull && DartNode.Bytes[0] >= CODEC_PAGE_BYTES &&
            DartNode.Bytes[0] <= CODEC_DART_MAX_BYTES) {
            Status = STATUS_SUCCESS;
        }
    }
    MmUnmapIoSpace((PVOID)(ULONG_PTR)Tree, Bytes);
    return Status;
}

/* -------------------------------------------------------- power domain */

NTSTATUS CodecPowerSetAt(CODEC_BLOCK *Block, uint32_t Offset, uint32_t State)
{
    uint32_t i;

    CodecWrite(Block->Power, Offset, apple_pmgr_set_mode_value(CodecRead(Block->Power, Offset), (uint8_t)State));
    for (i = 0; i < APPLE_PMGR_POLL_TIMEOUT; i++) {
        if (apple_pmgr_mode_reached(CodecRead(Block->Power, Offset), (uint8_t)State)) {
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_DEVICE_POWER_FAILURE;
}

NTSTATUS CodecPowerSet(CODEC_BLOCK *Block, uint32_t State)
{
    return CodecPowerSetAt(Block, Block->PowerOffset, State);
}

NTSTATUS CodecPowerReset(CODEC_BLOCK *Block)
{
    const uint32_t Before = CodecRead(Block->Power, Block->PowerOffset) &
                            ~(APPLE_PMGR_WAS_CLKGATED | APPLE_PMGR_WAS_PWRGATED);

    CodecWrite(Block->Power, Block->PowerOffset, Before | APPLE_PMGR_DEV_DISABLE);  /* no new traffic */
    KeStallExecutionProcessor(10);
    CodecWrite(Block->Power, Block->PowerOffset, Before | APPLE_PMGR_DEV_DISABLE | APPLE_PMGR_RESET);
    KeStallExecutionProcessor(10);
    CodecWrite(Block->Power, Block->PowerOffset, Before | APPLE_PMGR_DEV_DISABLE);
    CodecWrite(Block->Power, Block->PowerOffset, Before);
    return CodecPowerSet(Block, APPLE_PMGR_PS_ACTIVE);
}

/* ---------------------------------------------------------------- DART */

static void DartWait(CODEC_BLOCK *Block)
{
    uint32_t i;

    for (i = 0; i < 2000u && (CodecRead(Block->Dart, DART_COMMAND) & DART_COMMAND_BUSY) != 0u; i++) {
        KeStallExecutionProcessor(1);
    }
}

/* With power on. Forgets what the DART remembers of one stream's tables. */
static void DartCommand(CODEC_BLOCK *Block, uint32_t Command, uint32_t Stream)
{
    ExAcquireFastMutex(&Block->CommandLock);
    __dsb(_ARM64_BARRIER_SY);
    DartWait(Block);
    CodecWrite(Block->Dart, DART_COMMAND,
               Command | (Block->DartVersion >= 0x202u ? DART_COMMAND_V2 : 0u) | Stream);
    DartWait(Block);
    ExReleaseFastMutex(&Block->CommandLock);
}

uint32_t CodecStreamMask(const CODEC_STREAM *Stream)
{
    return 1u << Stream->Number | Stream->Also;
}

static void StreamFlush(const CODEC_STREAM *Stream)
{
    const uint32_t Mask = CodecStreamMask(Stream);
    uint32_t i;

    for (i = 0; Mask >> i != 0u; i++) {
        if ((Mask >> i & 1u) != 0u) {
            DartCommand(Stream->Block, DART_COMMAND_FLUSH, i);
        }
    }
}

/* A stream that faulted can stay locked until it is told otherwise. */
static void DartUnlock(CODEC_BLOCK *Block)
{
    if ((CodecRead(Block->Dart, DART_FAULT_LOCK) & DART_FAULT_LOCK_ON) != 0u) {
        DartCommand(Block, DART_COMMAND_UNLOCK, 0u);
        CodecWrite(Block->Dart, DART_FAULT_LOCK, 0u);
    }
}

NTSTATUS CodecDartStart(CODEC_BLOCK *Block, uint32_t Mask)
{
    if ((CodecRead(Block->Dart, DART_PROTECT) & DART_PROTECT_TABLES) != 0u) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;       /* somebody else's tables, for good */
    }
    DartUnlock(Block);
    CodecWrite(Block->Dart, DART_STREAM_DISABLE, Mask);
    return STATUS_SUCCESS;
}

void CodecStreamLoad(const CODEC_STREAM *Stream)
{
    CODEC_BLOCK *Block = Stream->Block;
    const uint32_t Mask = CodecStreamMask(Stream);
    uint32_t i;

    for (i = 0; Mask >> i != 0u; i++) {
        if ((Mask >> i & 1u) != 0u) {
            CodecWrite(Block->Dart, DART_ROOT(i),
                       (uint32_t)((Stream->Root.Physical >> CODEC_PAGE_SHIFT) << 2) | DART_ROOT_VALID);
            CodecWrite(Block->Dart, DART_CONTROL(i), DART_CONTROL_TRANSLATE | DART_CONTROL_FOUR_LEVEL);
        }
    }
    StreamFlush(Stream);
}

void CodecDartEnable(CODEC_BLOCK *Block, uint32_t Mask)
{
    CodecWrite(Block->Dart, DART_STREAM_ENABLE, Mask);
}

void CodecDartStop(CODEC_BLOCK *Block, uint32_t Mask)
{
    uint32_t i;

    CodecWrite(Block->Dart, DART_STREAM_DISABLE, Mask);
    for (i = 0; Mask >> i != 0u; i++) {
        if ((Mask >> i & 1u) != 0u) {
            CodecWrite(Block->Dart, DART_CONTROL(i), 0u);
            CodecWrite(Block->Dart, DART_ROOT(i), 0u);
        }
    }
}

void CodecStreamCut(const CODEC_STREAM *Stream)
{
    CodecWrite(Stream->Block->Dart, DART_STREAM_DISABLE, CodecStreamMask(Stream));
    StreamFlush(Stream);
}

uint32_t CodecStreamFault(const CODEC_STREAM *Stream)
{
    CODEC_BLOCK *Block = Stream->Block;
    const uint32_t Faults = CodecRead(Block->Dart, DART_FAULTS) & CodecStreamMask(Stream);
    uint32_t Fault, i = 0u;

    if (Faults == 0u) {
        return 0u;
    }
    while ((Faults >> i & 1u) == 0u) {
        i++;
    }
    Fault = CodecRead(Block->Dart, DART_FAULT_INFO(i));
    CodecWrite(Block->Dart, DART_FAULTS, Faults);
    DartUnlock(Block);
    return Fault;
}

/* The tables are read by the DART only, and written here without a cache in between. */
static NTSTATUS TableAllocate(const CODEC_BLOCK *Block, CODEC_TABLE *Table)
{
    PHYSICAL_ADDRESS Low, High, Boundary;
    PVOID Memory;

    Low.QuadPart = 0;
    High.QuadPart = (LONGLONG)(Block->PhysicalLimit - 1ull);
    Boundary.QuadPart = CODEC_PAGE_BYTES;       /* one page that crosses none is aligned */
    Memory = MmAllocateContiguousMemorySpecifyCache(CODEC_PAGE_BYTES, Low, High, Boundary, MmNonCached);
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
    }
}

static uint64_t TableEntry(const CODEC_TABLE *Table)
{
    return ((Table->Physical >> 4) & 0x3ffffffc00ull) | 1ull;
}

NTSTATUS CodecStreamCreate(CODEC_STREAM *Stream, CODEC_BLOCK *Block, uint32_t Number)
{
    NTSTATUS Status;

    Stream->Block = Block;
    Stream->Number = Number;
    Status = TableAllocate(Block, &Stream->Root);
    if (NT_SUCCESS(Status)) {
        Status = TableAllocate(Block, &Stream->Level1);
    }
    if (NT_SUCCESS(Status)) {
        Stream->Root.Entries[(CODEC_WINDOW >> 36) & 0x7ffu] = TableEntry(&Stream->Level1);
    }
    return Status;
}

void CodecStreamDestroy(CODEC_STREAM *Stream)
{
    TableFree(&Stream->Level1);
    TableFree(&Stream->Root);
}

/* ------------------------------------------------------------- a block */

NTSTATUS CodecBlockOpen(CODEC_BLOCK *Block, const CODEC_PLACE *Place, uint32_t Streams)
{
    uint32_t Page, Widths;
    NTSTATUS Status;

    ExInitializeFastMutex(&Block->CommandLock);
    Block->PowerOffset = Place->PowerOffset;
    Block->DartBytes = Place->DartBytes;
    Block->Power = CodecMap(Place->Power, PAGE_SIZE);
    Block->Dart = CodecMap(Place->Dart, Place->DartBytes);
    if (Block->Power == NULL || Block->Dart == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Status = CodecPowerSet(Block, APPLE_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Page = (CodecRead(Block->Dart, DART_PARAMS1) >> 24) & 0xfu;
    Widths = CodecRead(Block->Dart, DART_PARAMS3);
    Block->DartVersion = Widths & 0xffffu;
    Block->PhysicalLimit = 1ull << ((Widths >> 24) & 0x3fu);
    if (Page != CODEC_PAGE_SHIFT || ((Widths >> 16) & 0x3fu) < 41u || ((Widths >> 24) & 0x3fu) < 36u ||
        ((Widths >> 24) & 0x3fu) > 42u || (CodecRead(Block->Dart, DART_PARAMS4) & 0x1ffu) < Streams) {
        (void)CodecPowerSet(Block, APPLE_PMGR_PS_PWRGATE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS;
}

void CodecBlockClose(CODEC_BLOCK *Block)
{
    if (Block->Dart != NULL) {
        MmUnmapIoSpace(Block->Dart, Block->DartBytes);
        Block->Dart = NULL;
    }
    if (Block->Power != NULL) {
        MmUnmapIoSpace(Block->Power, PAGE_SIZE);
        Block->Power = NULL;
    }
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
    for (i = 0; i < Memory->Bytes >> CODEC_PAGE_SHIFT; i++) {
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
    for (i = 0; i < CODEC_LEAVES; i++) {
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
    PHYSICAL_ADDRESS Low, High, Chunk;
    NTSTATUS Status = STATUS_SUCCESS;
    uint32_t Pages, i;

    if (Bytes <= Memory->Bytes) {
        return STATUS_SUCCESS;
    }
    if (Bytes > CODEC_MAX_BYTES) {
        return STATUS_NOT_SUPPORTED;
    }
    CodecMemoryFree(Memory, TRUE);
    Bytes = (Bytes + CODEC_GROW_BYTES - 1u) & ~(CODEC_GROW_BYTES - 1u);
    Pages = Bytes >> CODEC_PAGE_SHIFT;

    for (i = 0; i < (Pages + 0x7ffu) >> 11; i++) {
        if (Memory->Leaf[i].Entries == NULL) {
            Status = TableAllocate(Stream->Block, &Memory->Leaf[i]);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            Stream->Level1.Entries[((Memory->Device >> 25) & 0x7ffu) + i] = TableEntry(&Memory->Leaf[i]);
        }
    }

    Low.QuadPart = 0;
    High.QuadPart = (LONGLONG)(Stream->Block->PhysicalLimit - 1ull);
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
    for (i = 0; NT_SUCCESS(Status) && i < Pages; i++) {
        const uint64_t Physical = MemoryPage(Memory, i);
        uint64_t Entry = 0ull;

        if (Physical == 0ull ||
            ntasi_dart_pte_encode(&ntasi_dart_params_t8110, Physical, 0ull, &Entry) != NTASI_DART_OK) {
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

NTSTATUS CodecDeviceCreate(PDRIVER_OBJECT Driver, PCWSTR Name, PCWSTR Link, ULONG Type, const GUID *Class,
                           PDEVICE_OBJECT *Device)
{
    UNICODE_STRING NameString, LinkString, Access;
    NTSTATUS Status;

    RtlInitUnicodeString(&NameString, Name);
    RtlInitUnicodeString(&LinkString, Link);
    /* System, administrators, users, and apps that run in a sandbox. */
    RtlInitUnicodeString(&Access, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)(A;;GRGW;;;AC)");
    Status = IoCreateDeviceSecure(Driver, 0u, &NameString, Type, FILE_DEVICE_SECURE_OPEN, FALSE, &Access, Class,
                                  Device);
    if (!NT_SUCCESS(Status)) {
        *Device = NULL;
        return Status;
    }
    Status = IoCreateSymbolicLink(&LinkString, &NameString);
    if (!NT_SUCCESS(Status)) {
        IoDeleteDevice(*Device);
        *Device = NULL;
    }
    return Status;
}

void CodecDeviceDelete(PCWSTR Link, PDEVICE_OBJECT Device)
{
    UNICODE_STRING LinkString;

    if (Device != NULL) {
        RtlInitUnicodeString(&LinkString, Link);
        (void)IoDeleteSymbolicLink(&LinkString);
        IoDeleteDevice(Device);
    }
}

/* --------------------------------------------------------------- sleep */

/* Sleep, hibernation and shutdown all lock the system state first. */
static VOID StateChanged(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    if ((ULONG_PTR)Argument1 == PO_CB_SYSTEM_STATE_LOCK) {
        ((CODEC_SLEEP_CHANGED *)Context)(Argument2 == NULL);
    }
}

NTSTATUS CodecSleepRegister(CODEC_SLEEP *Sleep, CODEC_SLEEP_CHANGED *Changed)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Attributes;
    NTSTATUS Status;

    RtlInitUnicodeString(&Name, L"\\Callback\\PowerState");
    InitializeObjectAttributes(&Attributes, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = ExCreateCallback(&Sleep->Callback, &Attributes, FALSE, TRUE);
    if (!NT_SUCCESS(Status)) {
        Sleep->Callback = NULL;
        return Status;
    }
    Sleep->Registration = ExRegisterCallback(Sleep->Callback, StateChanged, (PVOID)(ULONG_PTR)Changed);
    return Sleep->Registration != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

void CodecSleepUnregister(CODEC_SLEEP *Sleep)
{
    if (Sleep->Registration != NULL) {
        ExUnregisterCallback(Sleep->Registration);
        Sleep->Registration = NULL;
    }
    if (Sleep->Callback != NULL) {
        ObDereferenceObject(Sleep->Callback);
        Sleep->Callback = NULL;
    }
}
