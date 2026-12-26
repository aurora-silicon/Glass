/* SPDX-License-Identifier: MIT */
/*
 * AppleProRes.sys - the ProRes engine of Apple Silicon Macs (T8142 for now).
 *
 * Programs open \\.\AppleProRes and send whole frames (AppleProResIoctl.h).
 * The driver copies them into its own memory and out again, so the engine only
 * ever sees pages that belong to this driver, and a program cannot change a
 * frame after its sizes were checked: the engine follows them blindly.
 *
 * Every job starts the engine from power off, so nothing of an earlier job,
 * good or bad, is left in it. The settings that belong to the chip come from a
 * file made on the user's own Mac; without it the driver does not start.
 */

#include "AppleCodec.h"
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

typedef struct _PRORES_SOC {
    uint32_t ChipId;
    uint32_t EngineId;
    uint32_t Stream;
    const char *Dart;
    const char *Engine;         /* nodes of the device tree */
    uint8_t Window[ProResBlocks];       /* number in the engine's "reg" */
    uint32_t Bytes[ProResBlocks];
    PCWSTR Table;
} PRORES_SOC;

static const PRORES_SOC g_T8142 = {
    .ChipId = 0x8142u,
    .EngineId = PRORES_ID_T8142,
    .Stream = 1u,
    .Dart = "dart-apr",
    .Engine = "apr",
    .Window = { 2u, 0u, 1u, 3u },
    .Bytes = { 0x4000u, PRORES_REG_BYTES, 0x1000000u, 0x4000u },
    .Table = L"\\SystemRoot\\System32\\drivers\\apple-prores-t8142.bin",
};

typedef struct _PRORES_DRIVER {
    PDEVICE_OBJECT Device;
    const PRORES_SOC *Soc;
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
    BOOLEAN Busy;
    BOOLEAN Suspended;
    BOOLEAN Broken;             /* did not stop: its memory is lost, and no more jobs */

    CODEC_SLEEP Sleep;
    volatile LONG64 Handles;    /* ever opened */
    volatile LONG Open;
    PRORES_INFO Info;
    PRORES_TABLE Table;
} PRORES_DRIVER;

static PRORES_DRIVER g_ProRes;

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
    NTSTATUS Status;

    Write(PRORES_INT_ENABLE, 0u);
    Write(PRORES_MODE, PRORES_MODE_OFF);
    if (Hung) {
        CodecStreamCut(&g_ProRes.Stream);
        (void)CodecPowerReset(&g_ProRes.Block);
    }
    CodecDartStop(&g_ProRes.Block, 1u << g_ProRes.Stream.Number);
    Status = CodecPowerSet(&g_ProRes.Block, APPLE_PMGR_PS_PWRGATE);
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

    for (i = 0; i < g_ProRes.Table.Count[Block]; i++) {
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
    for (i = 0; i < 2u; i++) {
        Write(PRORES_SCRATCH_LOW(i), (uint32_t)Scratch);
        Write(PRORES_SCRATCH_HIGH(i), (uint32_t)(Scratch >> 32));
    }
    Write(PRORES_MODE, PRORES_MODE_RUN);

    for (Set = 0; Set < PRORES_WEIGHT_SETS; Set++) {
        for (i = 0; i < PRORES_WEIGHT_WORDS; i++) {
            Write(PRORES_WEIGHT(0u, Set, i), ProResWeightWord(0u, Set, i));
            Write(PRORES_WEIGHT(1u, Set, i), ProResWeightWord(1u, Set, i));
        }
    }
    for (i = 0; i < PRORES_DC_WORDS; i++) {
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
    for (i = 0; i < 3u; i++) {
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
    LARGE_INTEGER Limit;

    Limit.QuadPart = -10000000ll * PRORES_WAIT_SECONDS;
    for (;;) {
        NTSTATUS Status = STATUS_SUCCESS;
        BOOLEAN Taken = FALSE;

        ExAcquireFastMutex(&g_ProRes.Lock);
        if (g_ProRes.Suspended) {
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
    Status = EngineOn();
    if (NT_SUCCESS(Status)) {
        Status = CodecMemoryGrow(&g_ProRes.Work, PRORES_WORK_BYTES);
        if (NT_SUCCESS(Status)) {
            Status = Encoding ? Encode(Request, &Surface, Owner, &Hung, Reply)
                              : Decode(Request, &Surface, Owner, &Hung, Reply);
        }
        EngineOff(Hung);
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

/* ------------------------------------------------------------ requests */

static NTSTATUS Complete(PIRP Irp, NTSTATUS Status, ULONG_PTR Bytes)
{
    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Bytes;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static NTSTATUS DispatchCreate(PDEVICE_OBJECT Device, PIRP Irp)
{
    PFILE_OBJECT File = IoGetCurrentIrpStackLocation(Irp)->FileObject;

    UNREFERENCED_PARAMETER(Device);
    /* A number per handle tells whose picture the memory holds. */
    File->FsContext2 = (PVOID)(ULONG_PTR)InterlockedIncrement64(&g_ProRes.Handles);
    InterlockedIncrement(&g_ProRes.Open);
    return Complete(Irp, STATUS_SUCCESS, 0u);
}

/* The last program gives the buffers back to Windows. Between jobs the power is off. */
static NTSTATUS DispatchClose(PDEVICE_OBJECT Device, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Device);
    if (InterlockedDecrement(&g_ProRes.Open) == 0) {
        ExAcquireFastMutex(&g_ProRes.Lock);
        if (!g_ProRes.Busy && !g_ProRes.Broken) {
            CodecMemoryFree(&g_ProRes.Work, FALSE);
            CodecMemoryFree(&g_ProRes.Input, FALSE);
            CodecMemoryFree(&g_ProRes.Output, FALSE);
        }
        ExReleaseFastMutex(&g_ProRes.Lock);
    }
    return Complete(Irp, STATUS_SUCCESS, 0u);
}

static NTSTATUS DispatchControl(PDEVICE_OBJECT Device, PIRP Irp)
{
    const PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    const ULONG Code = Stack->Parameters.DeviceIoControl.IoControlCode;
    const ULONG InBytes = Stack->Parameters.DeviceIoControl.InputBufferLength;
    const ULONG OutBytes = Stack->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    PRORES_REQUEST Request;
    PRORES_REPLY Reply;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Device);
    if (Code == IOCTL_PRORES_INFO) {
        PRORES_INFO *Info = (PRORES_INFO *)Buffer;

        if (OutBytes < sizeof(*Info)) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0u);
        }
        ExAcquireFastMutex(&g_ProRes.Lock);
        *Info = g_ProRes.Info;
        Info->Ready = g_ProRes.Broken ? 0u : 1u;
        ExReleaseFastMutex(&g_ProRes.Lock);
        return Complete(Irp, STATUS_SUCCESS, sizeof(*Info));
    }
    if (Code != IOCTL_PRORES_DECODE && Code != IOCTL_PRORES_ENCODE) {
        return Complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0u);
    }
    if (InBytes != sizeof(Request) || OutBytes < sizeof(Reply)) {
        return Complete(Irp, STATUS_INFO_LENGTH_MISMATCH, 0u);
    }
    if (Irp->RequestorMode != UserMode) {
        return Complete(Irp, STATUS_ACCESS_DENIED, 0u); /* the addresses are a program's */
    }
    Request = *(const PRORES_REQUEST *)Buffer;
    RtlZeroMemory(&Reply, sizeof(Reply));
    Status = Job(&Request, Code == IOCTL_PRORES_ENCODE, (uint64_t)(ULONG_PTR)Stack->FileObject->FsContext2, &Reply);
    if (!NT_SUCCESS(Status)) {
        return Complete(Irp, Status, 0u);               /* IOCTL_PRORES_INFO tells more */
    }
    *(PRORES_REPLY *)Buffer = Reply;
    return Complete(Irp, STATUS_SUCCESS, sizeof(Reply));
}

/* --------------------------------------------------- sleep and loading */

/* No new jobs before sleep, and the running one finishes first. */
static void SleepChanged(BOOLEAN Sleeping)
{
    BOOLEAN Busy;
    uint32_t i;

    ExAcquireFastMutex(&g_ProRes.Lock);
    g_ProRes.Suspended = Sleeping;
    Busy = g_ProRes.Busy;
    ExReleaseFastMutex(&g_ProRes.Lock);
    KeSetEvent(&g_ProRes.Freed, IO_NO_INCREMENT, FALSE);
    for (i = 0; Sleeping && Busy && i < 5000u; i++) {
        CodecSleep(1000u);
        ExAcquireFastMutex(&g_ProRes.Lock);
        Busy = g_ProRes.Busy;
        ExReleaseFastMutex(&g_ProRes.Lock);
    }
}

static NTSTATUS LoadTable(void)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Attributes;
    IO_STATUS_BLOCK Io;
    LARGE_INTEGER Start;
    HANDLE File;
    PUCHAR Bytes;
    NTSTATUS Status;

    RtlInitUnicodeString(&Name, g_ProRes.Soc->Table);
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
    if (NT_SUCCESS(Status) && ProResTableParse(Bytes, (uint32_t)Io.Information, g_ProRes.Soc->ChipId,
                                               g_ProRes.Soc->Bytes, &g_ProRes.Table) != ProResOk) {
        Status = STATUS_INVALID_IMAGE_FORMAT;
    }
    ExFreePoolWithTag(Bytes, PRORES_POOL_TAG);
    return Status;
}

/* The engine of this Mac: every part the table may write to has to be there in full. */
static NTSTATUS EngineFind(void)
{
    CODEC_TREE_NODE Node;
    NTSTATUS Status = CodecPlaceFind(g_ProRes.Soc->Engine, g_ProRes.Soc->Dart, &Node, &g_ProRes.Place);
    uint32_t Block;

    for (Block = 0; NT_SUCCESS(Status) && Block < ProResBlocks; Block++) {
        g_ProRes.Address[Block] = CodecTreeWindow(&Node, g_ProRes.Soc->Window[Block], g_ProRes.Soc->Bytes[Block]);
        if (g_ProRes.Address[Block] == 0ull) {
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    return Status;
}

/* Power is on. Maps what the table touches and checks that this is the engine it was made for. */
static NTSTATUS EngineCreate(void)
{
    uint32_t Block, i;

    for (Block = 0; Block < ProResBlocks; Block++) {
        uint32_t Bytes = Block == ProResBlockEngine ? PRORES_REG_BYTES : 0u;

        for (i = 0; i < g_ProRes.Table.Count[Block]; i++) {
            Bytes = max(Bytes, g_ProRes.Table.Row[Block][i].Offset + 4u);
        }
        g_ProRes.Mapped[Block] = (uint32_t)ROUND_TO_PAGES(Bytes);
        g_ProRes.Registers[Block] = CodecMap(g_ProRes.Address[Block], g_ProRes.Mapped[Block]);
        if (g_ProRes.Registers[Block] == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    g_ProRes.Info.EngineId = Read(PRORES_ID);
    if (g_ProRes.Info.EngineId != g_ProRes.Soc->EngineId) {
        return STATUS_NOT_SUPPORTED;
    }

    g_ProRes.Work.Stream = &g_ProRes.Stream;
    g_ProRes.Work.Device = CODEC_DEVICE_ADDRESS(0u);
    g_ProRes.Input.Stream = &g_ProRes.Stream;
    g_ProRes.Input.Device = CODEC_DEVICE_ADDRESS(1u);
    g_ProRes.Output.Stream = &g_ProRes.Stream;
    g_ProRes.Output.Device = CODEC_DEVICE_ADDRESS(2u);
    return CodecStreamCreate(&g_ProRes.Stream, &g_ProRes.Block, g_ProRes.Soc->Stream);
}

/* Power is off, or never came on, and no job can start any more. */
static void Destroy(void)
{
    uint32_t Block;

    if (!g_ProRes.Broken) {                             /* else it may still write: its memory is lost */
        CodecMemoryDestroy(&g_ProRes.Work);
        CodecMemoryDestroy(&g_ProRes.Input);
        CodecMemoryDestroy(&g_ProRes.Output);
        CodecStreamDestroy(&g_ProRes.Stream);
    }
    CodecClockDelete(&g_ProRes.Clock);
    for (Block = 0; Block < ProResBlocks; Block++) {
        if (g_ProRes.Registers[Block] != NULL) {
            MmUnmapIoSpace(g_ProRes.Registers[Block], g_ProRes.Mapped[Block]);
        }
    }
    CodecBlockClose(&g_ProRes.Block);
}

static VOID Unload(PDRIVER_OBJECT Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    CodecSleepUnregister(&g_ProRes.Sleep);
    CodecDeviceDelete(APPLE_PRORES_LINK_NAME, g_ProRes.Device);
    Destroy();
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath)
{
    static const GUID Class = {
        0x5b0b6f0e, 0x2d61, 0x4c0a, { 0xa3, 0x1f, 0x77, 0x0e, 0x94, 0x5c, 0xd2, 0x68 }
    };
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(RegistryPath);
    RtlZeroMemory(&g_ProRes, sizeof(g_ProRes));
    ExInitializeFastMutex(&g_ProRes.Lock);
    KeInitializeEvent(&g_ProRes.Freed, SynchronizationEvent, FALSE);

    if (CodecChipId() != g_T8142.ChipId) {
        return STATUS_NOT_SUPPORTED;
    }
    g_ProRes.Soc = &g_T8142;
    Status = LoadTable();
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "AppleProRes: %ws: %08x\n", g_ProRes.Soc->Table,
                   (unsigned)Status);
        return Status;
    }
    Status = CodecClockCreate(&g_ProRes.Clock);
    if (NT_SUCCESS(Status)) {
        Status = EngineFind();
    }
    if (NT_SUCCESS(Status)) {
        Status = CodecBlockOpen(&g_ProRes.Block, &g_ProRes.Place, g_ProRes.Soc->Stream + 1u);
        if (NT_SUCCESS(Status)) {
            Status = EngineCreate();
            (void)CodecPowerSet(&g_ProRes.Block, APPLE_PMGR_PS_PWRGATE);
        }
    }
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "AppleProRes: not started, %08x (engine %08x, DART %x)\n",
                   (unsigned)Status, g_ProRes.Info.EngineId, g_ProRes.Block.DartVersion);
        Destroy();
        return Status;
    }
    g_ProRes.Info.Abi = APPLE_PRORES_ABI;
    g_ProRes.Info.DartVersion = g_ProRes.Block.DartVersion;
    g_ProRes.Info.MaxBytes = PRORES_MAX_BYTES;

    Driver->MajorFunction[IRP_MJ_CREATE] = DispatchCreate;
    Driver->MajorFunction[IRP_MJ_CLOSE] = DispatchClose;
    Driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchControl;
    Driver->DriverUnload = Unload;

    /* Without the callback a job could be running when the Mac goes to sleep. */
    Status = CodecSleepRegister(&g_ProRes.Sleep, SleepChanged);
    if (NT_SUCCESS(Status)) {
        Status = CodecDeviceCreate(Driver, APPLE_PRORES_DEVICE_NAME, APPLE_PRORES_LINK_NAME,
                                   FILE_DEVICE_APPLE_PRORES, &Class, &g_ProRes.Device);
    }
    if (!NT_SUCCESS(Status)) {
        Unload(Driver);
        return Status;
    }
    g_ProRes.Device->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}
