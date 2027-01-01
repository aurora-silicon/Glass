/* SPDX-License-Identifier: MIT */
/*
 * AppleProRes.sys - KMDF 1.33 ACPI/ROOT PnP driver for Apple Silicon ProRes engines.
 *
 * Binds to ACPI\AURAPRS0 / ROOT\AURAPRS0 and exposes \\.\AppleProRes
 * (AppleProResIoctl.h). Hardware discovery is driven by the live Apple Device
 * Tree (/arm-io/apr* + /arm-io/dart-apr*) and matched by verified ADT
 * compatible string (apr,l0 / apr,n0 / apr,j0 / apr,k0), failing closed on
 * unsupported generations or Gen3 DARTs.
 *
 * Every job starts the engine from power off, so nothing of an earlier job is
 * left in it. The chip-specific tunable table is loaded from
 * \SystemRoot\System32\drivers\apple-prores-t<chip>.bin (packed on the user's
 * Mac via tools/pack-tunables.py). When the optional tunable file is absent at
 * PnP start, the device still starts cleanly so IOCTL_PRORES_INFO reports
 * hardware identity (with Ready=0), and decode/encode jobs fail closed until
 * the tunable file is installed.
 */

#include "AppleCodec.h"

#include <wdmsec.h>
#include <wdf.h>

#include "ApplePmgrCore.h"
#include "AppleProResCore.h"

#define PRORES_POOL_TAG         'rPpA'

/* Limits of one job. */
#define PRORES_MAX_BYTES        CODEC_MAX_BYTES
#define PRORES_WAIT_SECONDS     5
#define PRORES_RUN_MICROSECONDS 1000000u
#define PRORES_JOB_NUMBER       1u              /* reads 0 until a job has finished */

/* The engine's own memory: the ring and what it notes about its frames. */
#define PRORES_WORK_SCRATCH     0x40000u
#define PRORES_WORK_BYTES       (PRORES_WORK_SCRATCH + PRORES_SCRATCH_SIZE)

typedef struct _PRORES_PROFILE_SPEC {
    const char *Compatible;
    uint32_t ExpectedEngineId;          /* 0: require non-zero, non-all-ones */
    uint32_t Stream;
    uint8_t Window[ProResBlocks];       /* index in the engine's "reg" property */
    uint32_t Bytes[ProResBlocks];       /* 0: block absent on this generation */
} PRORES_PROFILE_SPEC;

/* Verified v1 descriptor-ring APR generations keyed by ADT compatible. */
static const PRORES_PROFILE_SPEC g_ProResProfiles[] = {
    {
        .Compatible = "apr,l0",         /* M5 (T8142): 4 blocks */
        .ExpectedEngineId = PRORES_ID_APR_L0,
        .Stream = 1u,
        .Window = { 2u, 0u, 1u, 3u },
        .Bytes = { 0x4000u, PRORES_REG_BYTES, 0x1000000u, 0x4000u },
    },
    {
        .Compatible = "apr,n0",         /* M5 Pro / Max (T6050 / T6051): 4 blocks */
        .ExpectedEngineId = 0u,
        .Stream = 1u,
        .Window = { 2u, 0u, 1u, 3u },
        .Bytes = { 0x4000u, PRORES_REG_BYTES, 0x1000000u, 0x4000u },
    },
    {
        .Compatible = "apr,j0",         /* M4 Pro / Max (T6040 / T6041): 3 blocks (no control) */
        .ExpectedEngineId = 0u,
        .Stream = 1u,
        .Window = { 2u, 0u, 1u, 0u },
        .Bytes = { 0x4000u, PRORES_REG_BYTES, 0x1000000u, 0u },
    },
    {
        .Compatible = "apr,k0",         /* A18 Pro (T8140): 2 blocks (engine + 32 KiB wrapper) */
        .ExpectedEngineId = 0u,
        .Stream = 0u,
        .Window = { 0u, 0u, 1u, 0u },
        .Bytes = { 0u, PRORES_REG_BYTES, 0x8000u, 0u },
    },
};

typedef struct _PRORES_FILE_CTX {
    uint64_t Owner;
} PRORES_FILE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PRORES_FILE_CTX, ProResGetFileCtx)

typedef struct _PRORES_DRIVER {
    WDFDEVICE WdfDevice;
    const PRORES_PROFILE_SPEC *Profile;
    uint32_t ChipId;
    CODEC_PLACE Place;
    CODEC_BLOCK Block;
    CODEC_STREAM Stream;
    CODEC_CLOCK Clock;
    CODEC_MEMORY Work;
    CODEC_MEMORY Input;
    CODEC_MEMORY Output;
    uint64_t Address[ProResBlocks];
    PUCHAR Registers[ProResBlocks];
    uint32_t Mapped[ProResBlocks];

    /* Lock guards the flags and Info. Whoever set Busy owns everything above. */
    FAST_MUTEX Lock;
    KEVENT Freed;               /* the engine, or a decision to wait no longer */
    BOOLEAN HardwarePrepared;
    BOOLEAN TableLoaded;
    BOOLEAN Busy;
    BOOLEAN Suspended;
    BOOLEAN Broken;             /* did not stop: its memory is lost, and no more jobs */
    EX_RUNDOWN_REF HwRundown;
    BOOLEAN RundownActive;

    volatile LONG64 Handles;    /* ever opened */
    volatile LONG Open;
    PRORES_INFO Info;
    PRORES_TABLE Table;
} PRORES_DRIVER;

static PRORES_DRIVER g_ProRes;

/* -------------------------------------------------------------- helpers */

static int AsciiEqual(const char *A, const char *B)
{
    while (*A != '\0' && *B != '\0') {
        if (*A++ != *B++) {
            return 0;
        }
    }
    return *A == '\0' && *B == '\0';
}

static const PRORES_PROFILE_SPEC *FindProfileByCompatible(const char *Compatible)
{
    uint32_t i;

    for (i = 0u; i < ARRAYSIZE(g_ProResProfiles); i++) {
        if (AsciiEqual(Compatible, g_ProResProfiles[i].Compatible)) {
            return &g_ProResProfiles[i];
        }
    }
    return NULL;
}

static void FormatTablePath(uint32_t ChipId, WCHAR Buffer[80])
{
    static const WCHAR Prefix[] = L"\\SystemRoot\\System32\\drivers\\apple-prores-t";
    static const WCHAR Suffix[] = L".bin";
    static const WCHAR Hex[] = L"0123456789abcdef";
    size_t Pos = 0u, i;

    for (i = 0u; Prefix[i] != L'\0'; i++) {
        Buffer[Pos++] = Prefix[i];
    }
    Buffer[Pos++] = Hex[(ChipId >> 12) & 0xfu];
    Buffer[Pos++] = Hex[(ChipId >> 8) & 0xfu];
    Buffer[Pos++] = Hex[(ChipId >> 4) & 0xfu];
    Buffer[Pos++] = Hex[ChipId & 0xfu];
    for (i = 0u; Suffix[i] != L'\0'; i++) {
        Buffer[Pos++] = Suffix[i];
    }
    Buffer[Pos] = L'\0';
}

/* -------------------------------------------------------------- engine */

static __forceinline uint32_t Read(uint32_t Offset)
{
    return CodecRead(g_ProRes.Registers[ProResBlockEngine], Offset);
}

static __forceinline void Write(uint32_t Offset, uint32_t Value)
{
    CodecWrite(g_ProRes.Registers[ProResBlockEngine], Offset, Value);
}

static NTSTATUS EngineOn(void)
{
    const uint32_t Mask = 1u << g_ProRes.Stream.Number;
    NTSTATUS Status = CodecPowerSet(&g_ProRes.Block, APPLE_PMGR_PS_ACTIVE);

    if (NT_SUCCESS(Status)) {
        Status = CodecDartStart(&g_ProRes.Block, Mask);
    }
    if (!NT_SUCCESS(Status)) {
        (void)CodecPowerSet(&g_ProRes.Block, APPLE_PMGR_PS_PWRGATE);
        return Status;
    }
    CodecStreamLoad(&g_ProRes.Stream);
    CodecDartEnable(&g_ProRes.Block, Mask);
    return STATUS_SUCCESS;
}

/* Only an engine that was really off cannot write to its buffers any more. */
static void EngineOff(BOOLEAN Hung)
{
    NTSTATUS Status = STATUS_SUCCESS;

    Write(PRORES_INT_ENABLE, 0u);
    Write(PRORES_MODE, PRORES_MODE_OFF);
    if (Hung) {
        CodecStreamCut(&g_ProRes.Stream);
        Status = CodecPowerReset(&g_ProRes.Block);
    }
    if (NT_SUCCESS(Status)) {
        CodecDartStop(&g_ProRes.Block, 1u << g_ProRes.Stream.Number);
        Status = CodecPowerSet(&g_ProRes.Block, APPLE_PMGR_PS_PWRGATE);
    }
    if (!NT_SUCCESS(Status)) {
        ExAcquireFastMutex(&g_ProRes.Lock);
        g_ProRes.Broken = TRUE;
        ExReleaseFastMutex(&g_ProRes.Lock);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "AppleProRes: the engine does not go off\n");
    }
}

static void ApplyTable(PRORES_BLOCK Block)
{
    const PUCHAR Base = g_ProRes.Registers[Block];
    uint32_t i;

    if (Base == NULL || g_ProRes.Table.Count[Block] == 0u) {
        return;
    }
    for (i = 0u; i < g_ProRes.Table.Count[Block]; i++) {
        const PRORES_ROW *Row = &g_ProRes.Table.Row[Block][i];

        CodecWrite(Base, Row->Offset, (CodecRead(Base, Row->Offset) & ~Row->Mask) | Row->Value);
    }
}

/* From power on to an engine that waits for a job. */
static void EngineStart(void)
{
    const uint64_t Ring = g_ProRes.Work.Device, Scratch = Ring + PRORES_WORK_SCRATCH;
    uint32_t Set, i;

    Write(PRORES_MODE, PRORES_MODE_OFF);
    Write(PRORES_INT_ENABLE, 0u);
    ApplyTable(ProResBlockSystem);
    ApplyTable(ProResBlockControl);
    ApplyTable(ProResBlockEngine);
    ApplyTable(ProResBlockWrapper);

    /* It reads the ring's address when it starts to run. */
    Write(PRORES_RING_HEAD, 0u);
    Write(PRORES_RING_TAIL, 0u);
    Write(PRORES_RING_BYTES, PRORES_RING_SIZE);
    Write(PRORES_RING_LOW, (uint32_t)Ring);
    Write(PRORES_RING_HIGH, (uint32_t)(Ring >> 32));
    for (i = 0u; i < 2u; i++) {
        Write(PRORES_SCRATCH_LOW(i), (uint32_t)Scratch);
        Write(PRORES_SCRATCH_HIGH(i), (uint32_t)(Scratch >> 32));
    }
    Write(PRORES_MODE, PRORES_MODE_RUN);

    for (Set = 0u; Set < PRORES_WEIGHT_SETS; Set++) {
        for (i = 0u; i < PRORES_WEIGHT_WORDS; i++) {
            Write(PRORES_WEIGHT(0u, Set, i), ProResWeightWord(0u, Set, i));
            Write(PRORES_WEIGHT(1u, Set, i), ProResWeightWord(1u, Set, i));
        }
    }
    for (i = 0u; i < PRORES_DC_WORDS; i++) {
        Write(PRORES_DC(i), ProResDcWord(i));
    }
    Write(PRORES_INT_STATUS, Read(PRORES_INT_STATUS));
    /* Nobody listens to the interrupt; the engine notes its status either way. */
    Write(PRORES_INT_ENABLE, PRORES_INT_DONE | PRORES_INT_ERROR);
}

/* Runs the job in the ring. The caller turns the engine off, whatever this returns. */
static NTSTATUS EngineRun(uint32_t JobBytes, BOOLEAN Encoding, BOOLEAN *Hung, PRORES_REPLY *Reply)
{
    uint32_t Status, State[3], Elapsed, Fault, i;
    BOOLEAN Done, Failed;

    EngineStart();
    CodecMemorySync(&g_ProRes.Work, 0u, JobBytes);
    CodecClockStart(&g_ProRes.Clock);
    Write(PRORES_RING_HEAD, JobBytes);
    for (;;) {
        Status = Read(PRORES_INT_STATUS);
        Failed = (Status & PRORES_INT_ERROR) != 0u;
        Done = !Failed && (Status & PRORES_INT_DONE) != 0u;
        if (Done && Encoding) {
            Done = (Read(PRORES_RING_TAIL) & PRORES_RING_POINTER) == JobBytes;
        } else if (Done) {
            Done = Read(PRORES_LAST_JOB) >> 16 == PRORES_JOB_NUMBER;
        }
        Elapsed = CodecClockRead(&g_ProRes.Clock);
        if (Done || Failed || Elapsed > PRORES_RUN_MICROSECONDS) {
            break;
        }
        CodecClockPause(&g_ProRes.Clock);
    }
    Reply->EngineStatus = Status;
    Reply->EngineMicroseconds = Elapsed;
    if (Done) {
        return STATUS_SUCCESS;
    }

    *Hung = TRUE;                                       /* also after an error: it may still have work */
    for (i = 0u; i < 3u; i++) {
        State[i] = Read(PRORES_STATE(i));
    }
    Fault = CodecStreamFault(&g_ProRes.Stream);
    ExAcquireFastMutex(&g_ProRes.Lock);
    if (!Failed) {
        g_ProRes.Info.TimedOut++;
    }
    g_ProRes.Info.LastStatus = Status;
    RtlCopyMemory(g_ProRes.Info.LastState, State, sizeof(State));
    g_ProRes.Info.LastDartError = Fault;
    ExReleaseFastMutex(&g_ProRes.Lock);
    return Failed ? STATUS_DEVICE_DATA_ERROR : STATUS_IO_TIMEOUT;
}

/*
 * Waits for the engine. With it in hand the thread cannot be suspended, or a
 * frozen program would keep it and its power.
 */
static NTSTATUS EngineTake(void)
{
    const ULONGLONG Deadline = KeQueryInterruptTime() + 10000000ull * PRORES_WAIT_SECONDS;

    for (;;) {
        NTSTATUS Status = STATUS_SUCCESS;
        BOOLEAN Taken = FALSE;
        LARGE_INTEGER Limit;
        ULONGLONG Now;

        ExAcquireFastMutex(&g_ProRes.Lock);
        if (!g_ProRes.HardwarePrepared || g_ProRes.Suspended) {
            Status = STATUS_DEVICE_NOT_READY;
        } else if (g_ProRes.Broken) {
            Status = STATUS_DEVICE_HARDWARE_ERROR;
        } else if (!g_ProRes.Busy) {
            g_ProRes.Busy = TRUE;
            Taken = TRUE;
            KeEnterCriticalRegion();                    /* until EngineGive */
        }
        ExReleaseFastMutex(&g_ProRes.Lock);

        if (!NT_SUCCESS(Status)) {
            KeSetEvent(&g_ProRes.Freed, IO_NO_INCREMENT, FALSE);        /* the same answer for the next one */
            return Status;
        }
        if (Taken) {
            return STATUS_SUCCESS;
        }
        Now = KeQueryInterruptTime();
        if (Now >= Deadline) {
            return STATUS_DEVICE_BUSY;
        }
        Limit.QuadPart = -(LONGLONG)(Deadline - Now);
        Status = KeWaitForSingleObject(&g_ProRes.Freed, UserRequest, UserMode, FALSE, &Limit);
        if (Status == STATUS_TIMEOUT) {
            return STATUS_DEVICE_BUSY;
        }
        if (Status != STATUS_SUCCESS) {
            return STATUS_CANCELLED;                    /* the program is going away */
        }
    }
}

static void EngineGive(void)
{
    ExAcquireFastMutex(&g_ProRes.Lock);
    g_ProRes.Busy = FALSE;
    ExReleaseFastMutex(&g_ProRes.Lock);
    KeSetEvent(&g_ProRes.Freed, IO_NO_INCREMENT, FALSE);
    KeLeaveCriticalRegion();
}

/* ----------------------------------------------------- tunable loading */

static NTSTATUS LoadTableAndMapBlocks(void)
{
    WCHAR PathBuf[80];
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Attributes;
    IO_STATUS_BLOCK Io;
    LARGE_INTEGER Start;
    HANDLE File;
    PUCHAR Bytes;
    PRORES_TABLE Parsed;
    NTSTATUS Status;
    uint32_t Block, i;

    FormatTablePath(g_ProRes.ChipId, PathBuf);
    RtlInitUnicodeString(&Name, PathBuf);
    InitializeObjectAttributes(&Attributes, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = ZwCreateFile(&File, FILE_READ_DATA | SYNCHRONIZE, &Attributes, &Io, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0u);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Bytes = (PUCHAR)ExAllocatePool2(POOL_FLAG_PAGED, PRORES_TABLE_MAX_BYTES, PRORES_POOL_TAG);
    if (Bytes == NULL) {
        ZwClose(File);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Start.QuadPart = 0;
    Status = ZwReadFile(File, NULL, NULL, NULL, &Io, Bytes, PRORES_TABLE_MAX_BYTES, &Start, NULL);
    ZwClose(File);
    if (NT_SUCCESS(Status) && ProResTableParse(Bytes, (uint32_t)Io.Information, g_ProRes.ChipId,
                                               g_ProRes.Profile->Bytes, &Parsed) != ProResOk) {
        Status = STATUS_INVALID_IMAGE_FORMAT;
    }
    ExFreePoolWithTag(Bytes, PRORES_POOL_TAG);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    for (Block = 0u; Block < ProResBlocks; Block++) {
        uint32_t Needed = Block == ProResBlockEngine ? PRORES_REG_BYTES : 0u;

        if (g_ProRes.Profile->Bytes[Block] == 0u) {
            continue;
        }
        for (i = 0u; i < Parsed.Count[Block]; i++) {
            Needed = max(Needed, Parsed.Row[Block][i].Offset + 4u);
        }
        Needed = (uint32_t)ROUND_TO_PAGES(Needed);
        if (Needed == 0u || (g_ProRes.Registers[Block] != NULL && g_ProRes.Mapped[Block] >= Needed)) {
            continue;
        }
        {
            PUCHAR Mapping = CodecMap(g_ProRes.Address[Block], Needed);

            if (Mapping == NULL) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            if (g_ProRes.Registers[Block] != NULL) {
                MmUnmapIoSpace(g_ProRes.Registers[Block], g_ProRes.Mapped[Block]);
            }
            g_ProRes.Registers[Block] = Mapping;
            g_ProRes.Mapped[Block] = Needed;
        }
    }

    g_ProRes.Table = Parsed;
    ExAcquireFastMutex(&g_ProRes.Lock);
    g_ProRes.TableLoaded = TRUE;
    ExReleaseFastMutex(&g_ProRes.Lock);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- jobs */

static NTSTATUS FromCore(PRORES_RESULT Result)
{
    switch (Result) {
    case ProResOk: return STATUS_SUCCESS;
    case ProResNotSupported: return STATUS_NOT_SUPPORTED;
    case ProResBadStream: return STATUS_DATA_ERROR;
    case ProResBufferTooSmall: return STATUS_BUFFER_TOO_SMALL;
    default: return STATUS_INVALID_PARAMETER;
    }
}

static NTSTATUS Decode(const PRORES_REQUEST *Request, const PRORES_SURFACE *Surface, uint64_t Owner, BOOLEAN *Hung,
                       PRORES_REPLY *Reply)
{
    PRORES_PICTURE Picture;
    PRORES_DECODE Job;
    NTSTATUS Status = CodecMemoryGrow(&g_ProRes.Input, Request->SourceBytes + 64u);

    if (NT_SUCCESS(Status)) {
        Status = CodecFromProgram(g_ProRes.Input.Address, 0u, Request->Source, 0u, Request->SourceBytes, 1u);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    RtlZeroMemory(g_ProRes.Input.Address + Request->SourceBytes, 64u);
    CodecMemorySync(&g_ProRes.Input, 0u, Request->SourceBytes + 64u);

    Status = FromCore(ProResParse(g_ProRes.Input.Address, Request->SourceBytes, &Picture));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (Picture.Width != Request->Width || Picture.Height != Request->Height ||
        Picture.Is444 != ((Request->Layout & PRORES_LAYOUT_444) != 0u ? 1u : 0u)) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = CodecMemoryPrepare(&g_ProRes.Output, Surface->Bytes, Owner);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    RtlZeroMemory(&Job, sizeof(Job));
    Job.Width = Request->Width;
    Job.Height = Request->Height;
    Job.Layout = Request->Layout;
    Job.Planes = Surface->Planes;
    Job.Input = g_ProRes.Input.Device;
    Job.Output = g_ProRes.Output.Device;
    Job.Number = PRORES_JOB_NUMBER;
    Status = FromCore(ProResDecodeJob(&Job, g_ProRes.Work.Address));
    if (NT_SUCCESS(Status)) {
        Status = EngineRun(PRORES_DECODE_BYTES, FALSE, Hung, Reply);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    CodecMemorySync(&g_ProRes.Output, 0u, Surface->Bytes);
    Status = CodecToProgram(Request->Target, Request->Planes.LumaStride, g_ProRes.Output.Address,
                            Surface->Planes.LumaStride, Surface->LumaBytes, Request->Height);
    if (NT_SUCCESS(Status)) {
        Status = CodecToProgram(Request->Target + Request->Planes.ChromaOffset, Request->Planes.ChromaStride,
                                g_ProRes.Output.Address + Surface->Planes.ChromaOffset,
                                Surface->Planes.ChromaStride, Surface->ChromaBytes, Request->Height);
    }
    return Status;
}

static NTSTATUS Encode(const PRORES_REQUEST *Request, const PRORES_SURFACE *Surface, uint64_t Owner, BOOLEAN *Hung,
                       PRORES_REPLY *Reply)
{
    const uint32_t Rows = Surface->Planes.ChromaOffset / Surface->Planes.LumaStride;
    const uint32_t Sample = (Request->Layout & PRORES_LAYOUT_16_BIT) != 0u ? 2u : 1u;
    PRORES_ENCODE Job;
    PUCHAR Chroma;
    uint32_t Bytes;
    NTSTATUS Status;

    /* As much as a frame can need, so that a small buffer of the program is an answer and no fault. */
    RtlZeroMemory(&Job, sizeof(Job));
    Job.OutputBytes = (ProResEncodedBytes(Request->Width, Request->Height, Request->Layout) + CODEC_PAGE_BYTES - 1u) &
                      ~(CODEC_PAGE_BYTES - 1u);
    Status = CodecMemoryGrow(&g_ProRes.Input, Surface->Bytes);
    if (NT_SUCCESS(Status)) {
        Status = CodecMemoryPrepare(&g_ProRes.Output, Job.OutputBytes, Owner);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Chroma = g_ProRes.Input.Address + Surface->Planes.ChromaOffset;
    Status = CodecFromProgram(g_ProRes.Input.Address, Surface->Planes.LumaStride, Request->Source,
                              Request->Planes.LumaStride, Surface->LumaBytes, Request->Height);
    if (NT_SUCCESS(Status)) {
        Status = CodecFromProgram(Chroma, Surface->Planes.ChromaStride, Request->Source + Request->Planes.ChromaOffset,
                                  Request->Planes.ChromaStride, Surface->ChromaBytes, Request->Height);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    CodecPadPlane(g_ProRes.Input.Address, Surface->Planes.LumaStride, Surface->LumaBytes, Request->Height, Rows, Sample);
    CodecPadPlane(Chroma, Surface->Planes.ChromaStride, Surface->ChromaBytes, Request->Height, Rows, 2u * Sample);
    CodecMemorySync(&g_ProRes.Input, 0u, Surface->Bytes);

    /* A frame that never came must not look like the last one. */
    RtlZeroMemory(g_ProRes.Output.Address, 64u);
    CodecMemorySync(&g_ProRes.Output, 0u, 64u);

    Job.Width = Request->Width;
    Job.Height = Request->Height;
    Job.Layout = Request->Layout;
    Job.Profile = Request->Profile;
    Job.Planes = Surface->Planes;
    Job.Input = g_ProRes.Input.Device;
    Job.Output = g_ProRes.Output.Device;
    Job.Primaries = Request->Primaries;
    Job.Transfer = Request->Transfer;
    Job.Matrix = Request->Matrix;
    Status = FromCore(ProResEncodeJob(&Job, g_ProRes.Work.Address));
    if (NT_SUCCESS(Status)) {
        Status = EngineRun(PRORES_ENCODE_BYTES, TRUE, Hung, Reply);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    CodecMemorySync(&g_ProRes.Output, 0u, 64u);
    Bytes = ProResFrameBytes(g_ProRes.Output.Address, Job.OutputBytes);
    if (Bytes == 0u) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    if (Bytes > Request->TargetBytes) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    CodecMemorySync(&g_ProRes.Output, 0u, Bytes);
    Reply->BytesWritten = Bytes;
    return CodecToProgram(Request->Target, 0u, g_ProRes.Output.Address, 0u, Bytes, 1u);
}

static NTSTATUS Job(const PRORES_REQUEST *Request, BOOLEAN Encoding, uint64_t Owner, PRORES_REPLY *Reply)
{
    PRORES_SURFACE Surface;
    BOOLEAN Hung = FALSE;
    NTSTATUS Status;

    if (Request->Abi != APPLE_PRORES_ABI || Request->Reserved != 0u || Request->Reserved2 != 0u) {
        return STATUS_REVISION_MISMATCH;
    }
    if (Encoding ? Request->Profile >= ProResProfiles
                 : (Request->Profile | Request->Primaries | Request->Transfer | Request->Matrix) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Encoding && Request->SourceBytes > PRORES_MAX_BYTES - 64u) {
        return STATUS_NOT_SUPPORTED;
    }
    Status = FromCore(ProResSurface(Request->Width, Request->Height, Request->Layout, &Surface));
    if (NT_SUCCESS(Status)) {
        Status = FromCore(ProResPlanesFit(&Surface, Request->Height, &Request->Planes,
                                          Encoding ? Request->SourceBytes : Request->TargetBytes));
    }
    if (NT_SUCCESS(Status)) {
        Status = Surface.Bytes <= PRORES_MAX_BYTES ? EngineTake() : STATUS_NOT_SUPPORTED;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    /* Fail closed until the chip's cleanroom tunable table is present on disk. */
    if (!g_ProRes.TableLoaded) {
        Status = LoadTableAndMapBlocks();
    }
    if (NT_SUCCESS(Status)) {
        Status = EngineOn();
        if (NT_SUCCESS(Status)) {
            Status = CodecMemoryGrow(&g_ProRes.Work, PRORES_WORK_BYTES);
            if (NT_SUCCESS(Status)) {
                Status = Encoding ? Encode(Request, &Surface, Owner, &Hung, Reply)
                                  : Decode(Request, &Surface, Owner, &Hung, Reply);
            }
            EngineOff(Hung);
        }
    }
    EngineGive();

    ExAcquireFastMutex(&g_ProRes.Lock);
    if (!NT_SUCCESS(Status)) {
        g_ProRes.Info.Failed++;
    } else if (Encoding) {
        g_ProRes.Info.Encoded++;
    } else {
        g_ProRes.Info.Decoded++;
    }
    ExReleaseFastMutex(&g_ProRes.Lock);
    return Status;
}

/* ----------------------------------------------------- KMDF file / IOCTL */

static VOID
ProResEvtDeviceFileCreate(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request, _In_ WDFFILEOBJECT FileObject)
{
    UNREFERENCED_PARAMETER(Device);
    if (FileObject != NULL) {
        ProResGetFileCtx(FileObject)->Owner = (uint64_t)InterlockedIncrement64(&g_ProRes.Handles);
    }
    InterlockedIncrement(&g_ProRes.Open);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/* The last program gives the buffers back to Windows. Between jobs the power is off. */
static VOID
ProResEvtFileClose(_In_ WDFFILEOBJECT FileObject)
{
    UNREFERENCED_PARAMETER(FileObject);
    if (InterlockedDecrement(&g_ProRes.Open) == 0) {
        if (ExAcquireRundownProtection(&g_ProRes.HwRundown)) {
            ExAcquireFastMutex(&g_ProRes.Lock);
            if (g_ProRes.HardwarePrepared && !g_ProRes.Busy && !g_ProRes.Broken) {
                CodecMemoryFree(&g_ProRes.Work, FALSE);
                CodecMemoryFree(&g_ProRes.Input, FALSE);
                CodecMemoryFree(&g_ProRes.Output, FALSE);
            }
            ExReleaseFastMutex(&g_ProRes.Lock);
            ExReleaseRundownProtection(&g_ProRes.HwRundown);
        }
    }
}

static VOID
ProResEvtIoInCallerContext(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS Params;
    ULONG Code;
    PVOID InBuf = NULL, OutBuf = NULL;
    size_t InLen = 0u, OutLen = 0u;
    WDFFILEOBJECT FileObject;
    uint64_t Owner;
    PRORES_REQUEST ProResReq;
    PRORES_REPLY Reply;
    NTSTATUS Status;

    WDF_REQUEST_PARAMETERS_INIT(&Params);
    WdfRequestGetParameters(Request, &Params);
    if (Params.Type != WdfRequestTypeDeviceControl) {
        Status = WdfDeviceEnqueueRequest(Device, Request);
        if (!NT_SUCCESS(Status)) {
            WdfRequestComplete(Request, Status);
        }
        return;
    }

    Code = Params.Parameters.DeviceIoControl.IoControlCode;
    if (Code != IOCTL_PRORES_DECODE && Code != IOCTL_PRORES_ENCODE) {
        Status = WdfDeviceEnqueueRequest(Device, Request);
        if (!NT_SUCCESS(Status)) {
            WdfRequestComplete(Request, Status);
        }
        return;
    }

    if (Params.Parameters.DeviceIoControl.InputBufferLength != sizeof(ProResReq) ||
        Params.Parameters.DeviceIoControl.OutputBufferLength < sizeof(Reply)) {
        WdfRequestCompleteWithInformation(Request, STATUS_INFO_LENGTH_MISMATCH, 0u);
        return;
    }
    if (WdfRequestGetRequestorMode(Request) != UserMode) {
        WdfRequestCompleteWithInformation(Request, STATUS_ACCESS_DENIED, 0u);
        return;
    }
    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(ProResReq), &InBuf, &InLen)) ||
        !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(Reply), &OutBuf, &OutLen))) {
        WdfRequestCompleteWithInformation(Request, STATUS_INFO_LENGTH_MISMATCH, 0u);
        return;
    }

    if (!ExAcquireRundownProtection(&g_ProRes.HwRundown)) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0u);
        return;
    }

    FileObject = WdfRequestGetFileObject(Request);
    Owner = FileObject != NULL ? ProResGetFileCtx(FileObject)->Owner : 0ull;
    ProResReq = *(const PRORES_REQUEST *)InBuf;
    RtlZeroMemory(&Reply, sizeof(Reply));

    Status = Job(&ProResReq, Code == IOCTL_PRORES_ENCODE, Owner, &Reply);
    ExReleaseRundownProtection(&g_ProRes.HwRundown);

    if (!NT_SUCCESS(Status)) {
        WdfRequestCompleteWithInformation(Request, Status, 0u);
        return;
    }
    *(PRORES_REPLY *)OutBuf = Reply;
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(Reply));
}

static VOID
ProResEvtIoDeviceControl(_In_ WDFQUEUE Queue,
                         _In_ WDFREQUEST Request,
                         _In_ size_t OutputBufferLength,
                         _In_ size_t InputBufferLength,
                         _In_ ULONG IoControlCode)
{
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR Bytes = 0u;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (!ExAcquireRundownProtection(&g_ProRes.HwRundown)) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0u);
        return;
    }

    if (IoControlCode == IOCTL_PRORES_INFO) {
        PVOID OutBuf = NULL;

        if (OutputBufferLength < sizeof(PRORES_INFO) ||
            !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(PRORES_INFO), &OutBuf, NULL))) {
            Status = STATUS_BUFFER_TOO_SMALL;
        } else {
            PRORES_INFO *Info = (PRORES_INFO *)OutBuf;

            ExAcquireFastMutex(&g_ProRes.Lock);
            *Info = g_ProRes.Info;
            Info->Ready = (g_ProRes.HardwarePrepared && g_ProRes.TableLoaded && !g_ProRes.Broken) ? 1u : 0u;
            ExReleaseFastMutex(&g_ProRes.Lock);
            Status = STATUS_SUCCESS;
            Bytes = sizeof(*Info);
        }
    }

    ExReleaseRundownProtection(&g_ProRes.HwRundown);
    WdfRequestCompleteWithInformation(Request, Status, Bytes);
}

/* ------------------------------------------- ADT discovery & lifecycle */

static NTSTATUS EngineFind(void)
{
    static const char *const kEngNames[] = { "apr", "apr0" };
    static const char *const kDartNames[] = { "dart-apr", "dart-apr0" };
    CODEC_TREE_NODE Node;
    NTSTATUS Status;
    uint32_t Block;

    Status = CodecPlaceFindFirst(kEngNames, ARRAYSIZE(kEngNames),
                                 kDartNames, ARRAYSIZE(kDartNames),
                                 &Node, &g_ProRes.Place, &g_ProRes.ChipId);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    g_ProRes.Profile = FindProfileByCompatible(Node.Compatible);
    if (g_ProRes.Profile == NULL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleProRes: chip=0x%04x unsupported compatible '%s' (DART %s); failing closed\n",
                   g_ProRes.ChipId, Node.Compatible,
                   apple_dart_gen_name((enum apple_dart_gen)g_ProRes.Place.DartGen));
        return STATUS_NOT_SUPPORTED;
    }

    for (Block = 0u; Block < ProResBlocks; Block++) {
        if (g_ProRes.Profile->Bytes[Block] == 0u) {
            g_ProRes.Address[Block] = 0ull;
            continue;
        }
        g_ProRes.Address[Block] = CodecTreeWindow(&Node, g_ProRes.Profile->Window[Block],
                                                  g_ProRes.Profile->Bytes[Block]);
        if (g_ProRes.Address[Block] == 0ull) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    return STATUS_SUCCESS;
}

/* Power is on. Maps the engine register block, validates EngineId, and creates the DART stream. */
static NTSTATUS EngineCreate(void)
{
    g_ProRes.Mapped[ProResBlockEngine] = (uint32_t)ROUND_TO_PAGES(PRORES_REG_BYTES);
    g_ProRes.Registers[ProResBlockEngine] = CodecMap(g_ProRes.Address[ProResBlockEngine],
                                                     g_ProRes.Mapped[ProResBlockEngine]);
    if (g_ProRes.Registers[ProResBlockEngine] == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    g_ProRes.Info.EngineId = Read(PRORES_ID);
    if (g_ProRes.Profile->ExpectedEngineId != 0u) {
        if (g_ProRes.Info.EngineId != g_ProRes.Profile->ExpectedEngineId) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleProRes: chip=0x%04x (%s) EngineId=0x%08x expected 0x%08x\n",
                       g_ProRes.ChipId, g_ProRes.Profile->Compatible,
                       g_ProRes.Info.EngineId, g_ProRes.Profile->ExpectedEngineId);
            return STATUS_NOT_SUPPORTED;
        }
    } else if (g_ProRes.Info.EngineId == 0u || g_ProRes.Info.EngineId == 0xffffffffu) {
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    g_ProRes.Work.Stream = &g_ProRes.Stream;
    g_ProRes.Work.Device = CodecDeviceAddress(&g_ProRes.Block, 0u);
    g_ProRes.Input.Stream = &g_ProRes.Stream;
    g_ProRes.Input.Device = CodecDeviceAddress(&g_ProRes.Block, 1u);
    g_ProRes.Output.Stream = &g_ProRes.Stream;
    g_ProRes.Output.Device = CodecDeviceAddress(&g_ProRes.Block, 2u);
    return CodecStreamCreate(&g_ProRes.Stream, &g_ProRes.Block, g_ProRes.Profile->Stream);
}

/* Power is off, or never came on, and no job can start any more. */
static void DestroyHardware(void)
{
    uint32_t Block;

    if (!g_ProRes.Broken) {                             /* else it may still write: its memory is lost */
        CodecMemoryDestroy(&g_ProRes.Work);
        CodecMemoryDestroy(&g_ProRes.Input);
        CodecMemoryDestroy(&g_ProRes.Output);
        CodecStreamDestroy(&g_ProRes.Stream);
    }
    CodecClockDelete(&g_ProRes.Clock);
    for (Block = 0u; Block < ProResBlocks; Block++) {
        if (g_ProRes.Registers[Block] != NULL) {
            MmUnmapIoSpace(g_ProRes.Registers[Block], g_ProRes.Mapped[Block]);
            g_ProRes.Registers[Block] = NULL;
            g_ProRes.Mapped[Block] = 0u;
        }
        g_ProRes.Address[Block] = 0ull;
    }
    CodecBlockClose(&g_ProRes.Block);
    g_ProRes.Profile = NULL;
    g_ProRes.TableLoaded = FALSE;
}

static NTSTATUS
ProResEvtDevicePrepareHardware(_In_ WDFDEVICE Device,
                               _In_ WDFCMRESLIST ResourcesRaw,
                               _In_ WDFCMRESLIST ResourcesTranslated)
{
    NTSTATUS Status;
    NTSTATUS TableStatus;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetDeviceObject(Device));
    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetPhysicalDevice(Device));

    g_ProRes.Profile = NULL;
    g_ProRes.ChipId = 0u;
    RtlZeroMemory(&g_ProRes.Place, sizeof(g_ProRes.Place));
    RtlZeroMemory(&g_ProRes.Block, sizeof(g_ProRes.Block));
    RtlZeroMemory(&g_ProRes.Stream, sizeof(g_ProRes.Stream));
    RtlZeroMemory(&g_ProRes.Clock, sizeof(g_ProRes.Clock));
    RtlZeroMemory(&g_ProRes.Work, sizeof(g_ProRes.Work));
    RtlZeroMemory(&g_ProRes.Input, sizeof(g_ProRes.Input));
    RtlZeroMemory(&g_ProRes.Output, sizeof(g_ProRes.Output));
    RtlZeroMemory(g_ProRes.Address, sizeof(g_ProRes.Address));
    RtlZeroMemory(g_ProRes.Registers, sizeof(g_ProRes.Registers));
    RtlZeroMemory(g_ProRes.Mapped, sizeof(g_ProRes.Mapped));
    RtlZeroMemory(&g_ProRes.Info, sizeof(g_ProRes.Info));
    RtlZeroMemory(&g_ProRes.Table, sizeof(g_ProRes.Table));
    g_ProRes.TableLoaded = FALSE;
    g_ProRes.Busy = FALSE;
    g_ProRes.Broken = FALSE;

    Status = CodecClockCreate(&g_ProRes.Clock);
    if (NT_SUCCESS(Status)) {
        Status = EngineFind();
    }
    if (NT_SUCCESS(Status)) {
        Status = CodecBlockOpen(&g_ProRes.Block, &g_ProRes.Place, g_ProRes.Profile->Stream + 1u);
        if (NT_SUCCESS(Status)) {
            Status = EngineCreate();
            (void)CodecPowerSet(&g_ProRes.Block, APPLE_PMGR_PS_PWRGATE);
        }
    }
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleProRes: PrepareHardware failed %08x (chip=0x%04x engine=%08x DART %s v%x)\n",
                   (unsigned)Status, g_ProRes.ChipId, g_ProRes.Info.EngineId,
                   apple_dart_gen_name((enum apple_dart_gen)g_ProRes.Place.DartGen),
                   g_ProRes.Block.DartVersion);
        DestroyHardware();
        return Status;
    }

    TableStatus = LoadTableAndMapBlocks();
    if (!NT_SUCCESS(TableStatus)) {
        WCHAR PathBuf[80];

        FormatTablePath(g_ProRes.ChipId, PathBuf);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleProRes: %ws unavailable (%08x); device online (Ready=0) until tunables are installed\n",
                   PathBuf, (unsigned)TableStatus);
    }

    g_ProRes.Info.Abi = APPLE_PRORES_ABI;
    g_ProRes.Info.DartVersion = g_ProRes.Block.DartVersion;
    g_ProRes.Info.MaxBytes = PRORES_MAX_BYTES;

    ExAcquireFastMutex(&g_ProRes.Lock);
    g_ProRes.HardwarePrepared = TRUE;
    g_ProRes.Suspended = FALSE;
    ExReleaseFastMutex(&g_ProRes.Lock);

    ExReInitializeRundownProtection(&g_ProRes.HwRundown);
    g_ProRes.RundownActive = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
ProResEvtDeviceD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    ExAcquireFastMutex(&g_ProRes.Lock);
    g_ProRes.Suspended = FALSE;
    ExReleaseFastMutex(&g_ProRes.Lock);
    KeSetEvent(&g_ProRes.Freed, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS
ProResEvtDeviceD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    LARGE_INTEGER Freq, Start;
    LONGLONG Limit;
    BOOLEAN Busy;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(TargetState);

    ExAcquireFastMutex(&g_ProRes.Lock);
    g_ProRes.Suspended = TRUE;
    Busy = g_ProRes.Busy;
    ExReleaseFastMutex(&g_ProRes.Lock);
    KeSetEvent(&g_ProRes.Freed, IO_NO_INCREMENT, FALSE);

    if (!Busy) {
        return STATUS_SUCCESS;
    }
    Start = KeQueryPerformanceCounter(&Freq);
    Limit = Freq.QuadPart * PRORES_WAIT_SECONDS;
    while (Busy && (KeQueryPerformanceCounter(NULL).QuadPart - Start.QuadPart) < Limit) {
        CodecSleep(1000u);
        ExAcquireFastMutex(&g_ProRes.Lock);
        Busy = g_ProRes.Busy;
        ExReleaseFastMutex(&g_ProRes.Lock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
ProResEvtDeviceReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    ExAcquireFastMutex(&g_ProRes.Lock);
    g_ProRes.HardwarePrepared = FALSE;
    g_ProRes.Suspended = TRUE;
    ExReleaseFastMutex(&g_ProRes.Lock);
    KeSetEvent(&g_ProRes.Freed, IO_NO_INCREMENT, FALSE);

    if (g_ProRes.RundownActive) {
        ExWaitForRundownProtectionRelease(&g_ProRes.HwRundown);
        g_ProRes.RundownActive = FALSE;
    }

    DestroyHardware();
    return STATUS_SUCCESS;
}

static VOID
ProResEvtDeviceCleanup(_In_ WDFOBJECT Object)
{
    if (g_ProRes.WdfDevice == (WDFDEVICE)Object) {
        g_ProRes.WdfDevice = NULL;
    }
}

static NTSTATUS
ProResEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    static const GUID ClassGuid = {
        0x5b0b6f0e, 0x2d61, 0x4c0a, { 0xa3, 0x1f, 0x77, 0x0e, 0x94, 0x5c, 0xd2, 0x68 }
    };
    DECLARE_CONST_UNICODE_STRING(DevName, APPLE_PRORES_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(SymLink, APPLE_PRORES_LINK_NAME);
    DECLARE_CONST_UNICODE_STRING(Sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)(A;;GRGW;;;AC)");
    WDF_PNPPOWER_EVENT_CALLBACKS PnpCallbacks;
    WDF_FILEOBJECT_CONFIG FileCfg;
    WDF_OBJECT_ATTRIBUTES FileAttrs;
    WDF_OBJECT_ATTRIBUTES DevAttrs;
    WDF_IO_QUEUE_CONFIG QueueCfg;
    WDF_OBJECT_ATTRIBUTES QueueAttrs;
    WDFDEVICE Device = NULL;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);

    if (g_ProRes.WdfDevice != NULL) {
        return STATUS_DEVICE_ALREADY_ATTACHED;
    }

    Status = WdfDeviceInitAssignName(DeviceInit, &DevName);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_APPLE_PRORES);
    WdfDeviceInitSetDeviceClass(DeviceInit, &ClassGuid);
    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, FALSE);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    Status = WdfDeviceInitAssignSDDLString(DeviceInit, &Sddl);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
    PnpCallbacks.EvtDevicePrepareHardware = ProResEvtDevicePrepareHardware;
    PnpCallbacks.EvtDeviceReleaseHardware = ProResEvtDeviceReleaseHardware;
    PnpCallbacks.EvtDeviceD0Entry = ProResEvtDeviceD0Entry;
    PnpCallbacks.EvtDeviceD0Exit = ProResEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

    WDF_FILEOBJECT_CONFIG_INIT(&FileCfg, ProResEvtDeviceFileCreate, ProResEvtFileClose, WDF_NO_EVENT_CALLBACK);
    FileCfg.FileObjectClass = WdfFileObjectWdfCanUseFsContext2;
    FileCfg.AutoForwardCleanupClose = WdfFalse;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&FileAttrs, PRORES_FILE_CTX);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &FileCfg, &FileAttrs);

    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, ProResEvtIoInCallerContext);

    WDF_OBJECT_ATTRIBUTES_INIT(&DevAttrs);
    DevAttrs.EvtCleanupCallback = ProResEvtDeviceCleanup;

    Status = WdfDeviceCreate(&DeviceInit, &DevAttrs, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    g_ProRes.WdfDevice = Device;
    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetDeviceObject(Device));
    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetPhysicalDevice(Device));

    Status = WdfDeviceCreateSymbolicLink(Device, &SymLink);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueCfg, WdfIoQueueDispatchParallel);
    QueueCfg.PowerManaged = WdfTrue;
    QueueCfg.EvtIoDeviceControl = ProResEvtIoDeviceControl;

    WDF_OBJECT_ATTRIBUTES_INIT(&QueueAttrs);
    QueueAttrs.ExecutionLevel = WdfExecutionLevelPassive;

    return WdfIoQueueCreate(Device, &QueueCfg, &QueueAttrs, WDF_NO_HANDLE);
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    RtlZeroMemory(&g_ProRes, sizeof(g_ProRes));
    ExInitializeFastMutex(&g_ProRes.Lock);
    KeInitializeEvent(&g_ProRes.Freed, SynchronizationEvent, FALSE);
    ExInitializeRundownProtection(&g_ProRes.HwRundown);
    ExWaitForRundownProtectionRelease(&g_ProRes.HwRundown);

    WDF_DRIVER_CONFIG_INIT(&Config, ProResEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE);
}
