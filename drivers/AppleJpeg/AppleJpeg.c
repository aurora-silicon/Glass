/* SPDX-License-Identifier: MIT */
/*
 * AppleJpeg.sys - the JPEG engines of Apple Silicon Macs (T8142 for now).
 *
 * Programs open \\.\AppleJpeg and send whole pictures (AppleJpegIoctl.h).
 * The driver copies them into its own memory and out again, so the engines
 * only ever see pages that belong to this driver, and a program cannot change
 * a JPEG after its headers were checked. Two engines run side by side; they
 * share one DART and one power domain, which is on only while a job runs.
 */

#include "AppleCodec.h"
#include "AppleJpegCore.h"
#include "ApplePmgrCore.h"

#define JPEG_ENGINES            2u
#define JPEG_STREAMS            ((1u << JPEG_ENGINES) - 1u)

/* Limits of one job. */
#define JPEG_MAX_BYTES          CODEC_MAX_BYTES
#define JPEG_KEEP_BYTES         (32u * 1024u * 1024u)   /* larger buffers go back after their job */
#define JPEG_WAIT_SECONDS       5
#define JPEG_RUN_MICROSECONDS   2000000u
#define JPEG_RESET_MICROSECONDS 10000u

typedef struct _JPEG_SOC {
    uint32_t ChipId;
    uint32_t Revision;
    const char *Dart;
    const char *Engine[JPEG_ENGINES];   /* nodes of the device tree */
} JPEG_SOC;

static const JPEG_SOC g_T8142 = {
    .ChipId = 0x8142u,
    .Revision = JPEG_REV_T8142,
    .Dart = "dart-jpeg",
    .Engine = { "jpeg0", "jpeg1" },
};

typedef struct _JPEG_ENGINE {
    uint64_t Address;
    PUCHAR Registers;
    uint32_t Number;            /* also its DART stream */
    BOOLEAN Busy;
    BOOLEAN Dead;               /* did not stop: needs its power taken away */
    CODEC_CLOCK Clock;
    CODEC_STREAM Stream;
    CODEC_MEMORY Input;
    CODEC_MEMORY Output;
    JPEG_LIST List;
} JPEG_ENGINE;

typedef struct _JPEG_DRIVER {
    PDEVICE_OBJECT Device;
    const JPEG_SOC *Soc;
    CODEC_PLACE Place;
    CODEC_BLOCK Block;
    JPEG_ENGINE Engines[JPEG_ENGINES];

    /* Lock guards the counts, the power domain and the engines' flags. */
    FAST_MUTEX Lock;
    KEVENT Freed;               /* an engine or a decision to wait no longer */
    uint32_t Users;
    BOOLEAN Suspended;

    CODEC_SLEEP Sleep;
    volatile LONG64 Handles;    /* ever opened */
    volatile LONG Open;
    JPEG_INFO Info;
} JPEG_DRIVER;

static JPEG_DRIVER g_Jpeg;

/* -------------------------------------------------------------- engine */

static void Play(JPEG_ENGINE *Engine)
{
    uint32_t i;

    for (i = 0; i < Engine->List.Count; i++) {
        if (Engine->List.Writes[i].Offset == JPEG_START) {
            __dsb(_ARM64_BARRIER_SY);           /* the picture is in memory before the engine looks */
        }
        CodecWrite(Engine->Registers, Engine->List.Writes[i].Offset, Engine->List.Writes[i].Value);
    }
}

/* Brings an engine to a known state. FALSE: it does not answer. */
static BOOLEAN EngineReset(JPEG_ENGINE *Engine)
{
    uint32_t i;

    JpegListReset(&Engine->List);
    Play(Engine);
    for (i = 0; CodecRead(Engine->Registers, JPEG_START) != 0u; i++) {
        if (i == JPEG_RESET_MICROSECONDS) {
            return FALSE;
        }
        KeStallExecutionProcessor(1);
    }
    CodecWrite(Engine->Registers, JPEG_RESTART, 1u);
    if (CodecRead(Engine->Registers, JPEG_RESTART) != 1u) {
        return FALSE;
    }
    CodecWrite(Engine->Registers, JPEG_RESTART, 0u);
    CodecWrite(Engine->Registers, JPEG_PHASE, JPEG_PHASE_IDLE);
    JpegListStreams(&Engine->List, Engine->Number);
    Play(Engine);
    return TRUE;
}

static void EngineQuiet(JPEG_ENGINE *Engine)
{
    CodecWrite(Engine->Registers, JPEG_INT_CAUSE, 0u);
    CodecWrite(Engine->Registers, JPEG_RUN, 0u);
    CodecWrite(Engine->Registers, JPEG_PREFETCH_IN, 0u);
    CodecWrite(Engine->Registers, JPEG_PREFETCH_OUT, 0u);
    CodecWrite(Engine->Registers, JPEG_INT_ENABLE, 0u);
}

/*
 * An engine that cannot be stopped keeps its buffers, loses its way to memory
 * and gets no more jobs until its power was really off.
 */
static void EngineLost(JPEG_ENGINE *Engine)
{
    CodecStreamCut(&Engine->Stream);
    ExAcquireFastMutex(&g_Jpeg.Lock);
    Engine->Dead = TRUE;
    g_Jpeg.Info.LastReset = 1u;
    ExReleaseFastMutex(&g_Jpeg.Lock);
}

/* Plays the job in Engine->List and waits for its end. */
static NTSTATUS EngineRun(JPEG_ENGINE *Engine, JPEG_REPLY *Reply)
{
    uint32_t Status, Cause, Written, Fault, Elapsed;
    BOOLEAN Done, Failed;

    CodecClockStart(&Engine->Clock);
    Play(Engine);
    for (;;) {
        Status = CodecRead(Engine->Registers, JPEG_STATUS);
        Cause = CodecRead(Engine->Registers, JPEG_INT_CAUSE);
        Failed = (Status & JPEG_STATUS_ERRORS) != 0u;
        Done = !Failed && (Status & JPEG_STATUS_DONE) != 0u && (Cause & JPEG_INT_CAUSE_DONE) != 0u;
        Elapsed = CodecClockRead(&Engine->Clock);
        if (Done || Failed || Elapsed > JPEG_RUN_MICROSECONDS) {
            break;
        }
        CodecClockPause(&Engine->Clock);
    }
    EngineQuiet(Engine);
    Written = CodecRead(Engine->Registers, JPEG_BYTES_WRITTEN);

    Reply->EngineStatus = Status;
    Reply->EngineCause = Cause;
    Reply->EngineMicroseconds = Elapsed;
    Reply->Engine = Engine->Number;
    if (Done) {
        Reply->BytesWritten = Written;
        return STATUS_SUCCESS;
    }

    Fault = CodecStreamFault(&Engine->Stream);
    ExAcquireFastMutex(&g_Jpeg.Lock);
    if (!Failed) {
        g_Jpeg.Info.TimedOut++;
    }
    g_Jpeg.Info.LastStatus = Status;
    g_Jpeg.Info.LastCause = Cause;
    g_Jpeg.Info.LastDartError = Fault;
    ExReleaseFastMutex(&g_Jpeg.Lock);

    /* Nothing it still had in hand may land in the next job. */
    if (!EngineReset(Engine)) {
        EngineLost(Engine);
        return STATUS_IO_TIMEOUT;
    }
    return Failed ? STATUS_DEVICE_DATA_ERROR : STATUS_IO_TIMEOUT;
}

/* ---------------------------------------------------- power and queues */

/* Lock is held, nobody uses an engine. */
static void EnginesOff(void)
{
    uint32_t i;

    CodecDartStop(&g_Jpeg.Block, JPEG_STREAMS);
    if (NT_SUCCESS(CodecPowerSet(&g_Jpeg.Block, APPLE_PMGR_PS_PWRGATE))) {
        for (i = 0; i < JPEG_ENGINES; i++) {
            g_Jpeg.Engines[i].Dead = FALSE;
        }
    }
}

/* Lock is held, nobody uses an engine. */
static NTSTATUS EnginesOn(void)
{
    uint32_t Streams = 0u, i;
    NTSTATUS Status = CodecPowerSet(&g_Jpeg.Block, APPLE_PMGR_PS_ACTIVE);

    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = CodecDartStart(&g_Jpeg.Block, JPEG_STREAMS);
    if (!NT_SUCCESS(Status)) {
        (void)CodecPowerSet(&g_Jpeg.Block, APPLE_PMGR_PS_PWRGATE);
        return Status;
    }
    for (i = 0; i < JPEG_ENGINES; i++) {
        if (!g_Jpeg.Engines[i].Dead) {
            CodecStreamLoad(&g_Jpeg.Engines[i].Stream);
            Streams |= 1u << i;
        }
    }
    CodecDartEnable(&g_Jpeg.Block, Streams);
    return STATUS_SUCCESS;
}

static uint32_t EnginesAlive(void)
{
    uint32_t i, Alive = 0u;

    for (i = 0; i < JPEG_ENGINES; i++) {
        Alive += g_Jpeg.Engines[i].Dead ? 0u : 1u;
    }
    return Alive;
}

/* The free engine that last worked for this handle, or any free one. */
static JPEG_ENGINE *EngineFind(uint64_t Owner)
{
    JPEG_ENGINE *Free = NULL;
    uint32_t i;

    for (i = 0; i < JPEG_ENGINES; i++) {
        JPEG_ENGINE *Engine = &g_Jpeg.Engines[i];

        if (!Engine->Busy && !Engine->Dead && (Free == NULL || Engine->Output.Owner == Owner)) {
            Free = Engine;
        }
    }
    return Free;
}

/*
 * Waits for an engine and turns the power on for the first one. Whoever stops
 * waiting wakes the next in line when there is something left for it.
 * With an engine in hand the thread cannot be suspended, or a frozen program
 * would keep the engine and its power.
 */
static NTSTATUS EngineTake(uint64_t Owner, JPEG_ENGINE **Taken)
{
    LARGE_INTEGER Limit;

    Limit.QuadPart = -10000000ll * JPEG_WAIT_SECONDS;
    for (;;) {
        JPEG_ENGINE *Engine = NULL;
        NTSTATUS Status = STATUS_SUCCESS;
        BOOLEAN Pass;

        ExAcquireFastMutex(&g_Jpeg.Lock);
        if (g_Jpeg.Suspended) {
            Status = STATUS_DEVICE_NOT_READY;
        } else if (EnginesAlive() == 0u) {
            Status = STATUS_DEVICE_HARDWARE_ERROR;
        } else if ((Engine = EngineFind(Owner)) != NULL) {
            if (g_Jpeg.Users == 0u) {
                Status = EnginesOn();
            }
            if (NT_SUCCESS(Status)) {
                g_Jpeg.Users++;
                Engine->Busy = TRUE;
                KeEnterCriticalRegion();                /* until EngineGive: Windows freezes idle apps */
            }
        }
        Pass = !NT_SUCCESS(Status) || (Engine != NULL && EngineFind(Owner) != NULL);
        ExReleaseFastMutex(&g_Jpeg.Lock);

        if (Pass) {
            KeSetEvent(&g_Jpeg.Freed, IO_NO_INCREMENT, FALSE);
        }
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        if (Engine != NULL) {
            *Taken = Engine;
            return STATUS_SUCCESS;
        }
        Status = KeWaitForSingleObject(&g_Jpeg.Freed, UserRequest, UserMode, FALSE, &Limit);
        if (Status == STATUS_TIMEOUT) {
            return STATUS_DEVICE_BUSY;
        }
        if (Status != STATUS_SUCCESS) {
            return STATUS_CANCELLED;                    /* the program is going away */
        }
    }
}

static void EngineGive(JPEG_ENGINE *Engine)
{
    if (!Engine->Dead) {
        if (Engine->Input.Bytes > JPEG_KEEP_BYTES) {
            CodecMemoryFree(&Engine->Input, TRUE);
        }
        if (Engine->Output.Bytes > JPEG_KEEP_BYTES) {
            CodecMemoryFree(&Engine->Output, TRUE);
        }
    }
    ExAcquireFastMutex(&g_Jpeg.Lock);
    Engine->Busy = FALSE;
    if (--g_Jpeg.Users == 0u) {
        EnginesOff();
    }
    ExReleaseFastMutex(&g_Jpeg.Lock);
    KeSetEvent(&g_Jpeg.Freed, IO_NO_INCREMENT, FALSE);
    KeLeaveCriticalRegion();
}

/* ---------------------------------------------------------------- jobs */

static NTSTATUS FromCore(JPEG_RESULT Result)
{
    switch (Result) {
    case JpegOk: return STATUS_SUCCESS;
    case JpegNotSupported: return STATUS_NOT_SUPPORTED;
    case JpegBadStream: return STATUS_DATA_ERROR;
    case JpegBufferTooSmall: return STATUS_BUFFER_TOO_SMALL;
    default: return STATUS_INVALID_PARAMETER;
    }
}

static NTSTATUS Decode(JPEG_ENGINE *Engine, const JPEG_REQUEST *Request, const JPEG_ROWS *Rows, uint64_t Owner,
                       JPEG_REPLY *Reply)
{
    JPEG_DECODE Job;
    JPEG_SURFACE Surface;
    uint32_t HasHuffman = 0u;
    NTSTATUS Status = CodecMemoryGrow(&Engine->Input, Request->SourceBytes + 64u);

    if (NT_SUCCESS(Status)) {
        Status = CodecFromProgram(Engine->Input.Address, 0u, Request->Source, 0u, Request->SourceBytes, 1u);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    RtlZeroMemory(Engine->Input.Address + Request->SourceBytes, 64u);
    CodecMemorySync(&Engine->Input, 0u, Request->SourceBytes + 64u);

    RtlZeroMemory(&Job, sizeof(Job));
    Status = FromCore(JpegParse(Engine->Input.Address, Request->SourceBytes, &Job.Picture, &HasHuffman));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Reply->CodedSampling = Job.Picture.Sampling;
    if (Job.Picture.Width != Request->Width || Job.Picture.Height != Request->Height) {
        return STATUS_INVALID_PARAMETER;
    }
    if (HasHuffman == 0u) {
        return STATUS_NOT_SUPPORTED;                    /* the client adds the standard tables */
    }
    Status = FromCore(JpegDecodeSurface(&Job.Picture, Request->Sampling, &Surface));
    if (NT_SUCCESS(Status)) {
        Status = CodecMemoryPrepare(&Engine->Output, Surface.Bytes, Owner);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Job.OutputSampling = Request->Sampling;
    Job.Input = Engine->Input.Device;
    Job.InputBytes = Request->SourceBytes;
    Job.Output = Engine->Output.Device;
    Job.OutputBytes = Surface.Bytes;
    if (!EngineReset(Engine)) {
        EngineLost(Engine);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Status = FromCore(JpegListDecode(&Engine->List, &Job));
    if (NT_SUCCESS(Status)) {
        Status = EngineRun(Engine, Reply);
        Reply->BytesWritten = 0u;
    }
    if (NT_SUCCESS(Status)) {
        CodecMemorySync(&Engine->Output, 0u, Surface.Bytes);
        Status = CodecToProgram(Request->Target, Request->Planes.LumaStride, Engine->Output.Address,
                               Surface.LumaStride, Rows->LumaBytes, Rows->LumaRows);
    }
    if (NT_SUCCESS(Status)) {
        Status = CodecToProgram(Request->Target + Request->Planes.ChromaOffset, Request->Planes.ChromaStride,
                               Engine->Output.Address + Surface.ChromaOffset, Surface.ChromaStride,
                               Rows->ChromaBytes, Rows->ChromaRows);
    }
    return Status;
}

static NTSTATUS Encode(JPEG_ENGINE *Engine, const JPEG_REQUEST *Request, const JPEG_ROWS *Rows, uint64_t Owner,
                       JPEG_REPLY *Reply)
{
    JPEG_ENCODE Job;
    JPEG_SURFACE Surface;
    PUCHAR Input;
    uint64_t Most;
    NTSTATUS Status;

    RtlZeroMemory(&Job, sizeof(Job));
    Job.Picture.Width = Request->Width;
    Job.Picture.Height = Request->Height;
    Job.Picture.Sampling = Request->Sampling;
    Status = FromCore(JpegEncodeSurface(&Job.Picture, &Surface));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (Surface.Bytes > JPEG_MAX_BYTES - 64u) {
        return STATUS_NOT_SUPPORTED;
    }

    /* No JPEG of a picture needs more than twice the picture and its headers. */
    Most = min(2ull * Surface.Bytes + 0x10000ull, (uint64_t)JPEG_MAX_BYTES);
    Job.OutputBytes = (uint32_t)min((uint64_t)Request->TargetBytes, Most);
    Status = CodecMemoryGrow(&Engine->Input, Surface.Bytes + 64u);
    if (NT_SUCCESS(Status)) {
        Status = CodecMemoryPrepare(&Engine->Output, Job.OutputBytes, Owner);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Input = Engine->Input.Address;
    Status = CodecFromProgram(Input, Surface.LumaStride, Request->Source, Request->Planes.LumaStride,
                             Rows->LumaBytes, Rows->LumaRows);
    if (NT_SUCCESS(Status) && Rows->ChromaRows != 0u) {
        Status = CodecFromProgram(Input + Surface.ChromaOffset, Surface.ChromaStride,
                                 Request->Source + Request->Planes.ChromaOffset, Request->Planes.ChromaStride,
                                 Rows->ChromaBytes, Rows->ChromaRows);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    CodecPadPlane(Input, Surface.LumaStride, Rows->LumaBytes, Rows->LumaRows,
                  Surface.ChromaOffset / Surface.LumaStride, 1u);
    if (Rows->ChromaRows != 0u) {
        CodecPadPlane(Input + Surface.ChromaOffset, Surface.ChromaStride, Rows->ChromaBytes, Rows->ChromaRows,
                      (Surface.Bytes - Surface.ChromaOffset) / Surface.ChromaStride, 2u);
    }
    CodecMemorySync(&Engine->Input, 0u, Surface.Bytes);

    Job.Quality = Request->Quality;
    Job.RestartInterval = Request->RestartInterval;
    Job.Input = Engine->Input.Device;
    Job.InputBytes = Surface.Bytes;
    Job.Output = Engine->Output.Device;
    if (!EngineReset(Engine)) {
        EngineLost(Engine);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Status = FromCore(JpegListEncode(&Engine->List, &Job));
    if (NT_SUCCESS(Status)) {
        Status = EngineRun(Engine, Reply);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (Reply->BytesWritten < 4u || Reply->BytesWritten > Job.OutputBytes) {
        Reply->BytesWritten = 0u;
        return STATUS_DEVICE_DATA_ERROR;
    }
    CodecMemorySync(&Engine->Output, 0u, Reply->BytesWritten);
    return CodecToProgram(Request->Target, 0u, Engine->Output.Address, 0u, Reply->BytesWritten, 1u);
}

static NTSTATUS Job(const JPEG_REQUEST *Request, BOOLEAN Encoding, uint64_t Owner, JPEG_REPLY *Reply)
{
    const uint32_t PictureBytes = Encoding ? Request->SourceBytes : Request->TargetBytes;
    const uint32_t StreamBytes = Encoding ? Request->TargetBytes : Request->SourceBytes;
    JPEG_PICTURE Picture;
    JPEG_ENGINE *Engine;
    JPEG_ROWS Rows;
    NTSTATUS Status;

    if (Request->Abi != APPLE_JPEG_ABI || Request->Reserved != 0u) {
        return STATUS_REVISION_MISMATCH;
    }
    if (Request->Width == 0u || Request->Width > 0xffffu || Request->Height == 0u || Request->Height > 0xffffu ||
        Request->Sampling > (Encoding ? (uint32_t)JpegSamplingGrey : (uint32_t)JpegSampling444) ||
        StreamBytes < 4u || (Encoding && (Request->Quality < 1u || Request->Quality > 100u ||
                                          Request->RestartInterval > 0xffffu))) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Encoding && StreamBytes > JPEG_MAX_BYTES - 64u) {
        return STATUS_NOT_SUPPORTED;
    }
    Picture.Width = Request->Width;
    Picture.Height = Request->Height;
    Picture.Sampling = Request->Sampling;
    JpegVisibleRows(&Picture, Request->Sampling, &Rows);
    Status = FromCore(JpegPlanesFit(&Rows, &Request->Planes, PictureBytes));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Status = EngineTake(Owner, &Engine);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = Encoding ? Encode(Engine, Request, &Rows, Owner, Reply) : Decode(Engine, Request, &Rows, Owner, Reply);
    EngineGive(Engine);

    ExAcquireFastMutex(&g_Jpeg.Lock);
    if (!NT_SUCCESS(Status)) {
        g_Jpeg.Info.Failed++;
    } else if (Encoding) {
        g_Jpeg.Info.Encoded++;
    } else {
        g_Jpeg.Info.Decoded++;
    }
    ExReleaseFastMutex(&g_Jpeg.Lock);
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
    /* A number per handle tells the engines whose picture their memory holds. */
    File->FsContext2 = (PVOID)(ULONG_PTR)InterlockedIncrement64(&g_Jpeg.Handles);
    InterlockedIncrement(&g_Jpeg.Open);
    return Complete(Irp, STATUS_SUCCESS, 0u);
}

/* The last program gives the buffers back to Windows. Without users the power is off. */
static NTSTATUS DispatchClose(PDEVICE_OBJECT Device, PIRP Irp)
{
    uint32_t i;

    UNREFERENCED_PARAMETER(Device);
    if (InterlockedDecrement(&g_Jpeg.Open) == 0) {
        ExAcquireFastMutex(&g_Jpeg.Lock);
        for (i = 0; g_Jpeg.Users == 0u && i < JPEG_ENGINES; i++) {
            if (!g_Jpeg.Engines[i].Dead) {
                CodecMemoryFree(&g_Jpeg.Engines[i].Input, FALSE);
                CodecMemoryFree(&g_Jpeg.Engines[i].Output, FALSE);
            }
        }
        ExReleaseFastMutex(&g_Jpeg.Lock);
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
    JPEG_REQUEST Request;
    JPEG_REPLY Reply;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Device);
    if (Code == IOCTL_JPEG_INFO) {
        JPEG_INFO *Info = (JPEG_INFO *)Buffer;

        if (OutBytes < sizeof(*Info)) {
            return Complete(Irp, STATUS_BUFFER_TOO_SMALL, 0u);
        }
        ExAcquireFastMutex(&g_Jpeg.Lock);
        *Info = g_Jpeg.Info;
        Info->Engines = EnginesAlive();
        ExReleaseFastMutex(&g_Jpeg.Lock);
        return Complete(Irp, STATUS_SUCCESS, sizeof(*Info));
    }
    if (Code != IOCTL_JPEG_DECODE && Code != IOCTL_JPEG_ENCODE) {
        return Complete(Irp, STATUS_INVALID_DEVICE_REQUEST, 0u);
    }
    if (InBytes != sizeof(Request) || OutBytes < sizeof(Reply)) {
        return Complete(Irp, STATUS_INFO_LENGTH_MISMATCH, 0u);
    }
    if (Irp->RequestorMode != UserMode) {
        return Complete(Irp, STATUS_ACCESS_DENIED, 0u); /* the addresses are a program's */
    }
    Request = *(const JPEG_REQUEST *)Buffer;
    RtlZeroMemory(&Reply, sizeof(Reply));
    Status = Job(&Request, Code == IOCTL_JPEG_ENCODE, (uint64_t)(ULONG_PTR)Stack->FileObject->FsContext2, &Reply);
    if (!NT_SUCCESS(Status)) {
        return Complete(Irp, Status, 0u);               /* IOCTL_JPEG_INFO tells more */
    }
    *(JPEG_REPLY *)Buffer = Reply;
    return Complete(Irp, STATUS_SUCCESS, sizeof(Reply));
}

/* --------------------------------------------------- sleep and loading */

/* No new jobs before sleep, and the running ones finish first. */
static void SleepChanged(BOOLEAN Sleeping)
{
    uint32_t Users, i;

    ExAcquireFastMutex(&g_Jpeg.Lock);
    g_Jpeg.Suspended = Sleeping;
    Users = g_Jpeg.Users;
    ExReleaseFastMutex(&g_Jpeg.Lock);
    KeSetEvent(&g_Jpeg.Freed, IO_NO_INCREMENT, FALSE);
    for (i = 0; Sleeping && Users != 0u && i < 5000u; i++) {
        CodecSleep(1000u);
        ExAcquireFastMutex(&g_Jpeg.Lock);
        Users = g_Jpeg.Users;
        ExReleaseFastMutex(&g_Jpeg.Lock);
    }
}

/* The engines of this Mac. They share one DART and one power switch, or this is not the block this driver knows. */
static NTSTATUS EnginesFind(void)
{
    CODEC_TREE_NODE Node;
    CODEC_PLACE Place;
    NTSTATUS Status;
    uint32_t i;

    for (i = 0; i < JPEG_ENGINES; i++) {
        Status = CodecPlaceFind(g_Jpeg.Soc->Engine[i], g_Jpeg.Soc->Dart, &Node, &Place);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        if (i == 0u) {
            g_Jpeg.Place = Place;
        }
        g_Jpeg.Engines[i].Number = i;
        g_Jpeg.Engines[i].Address = CodecTreeWindow(&Node, 0u, JPEG_REG_BYTES);
        if (g_Jpeg.Engines[i].Address == 0ull || Place.Power != g_Jpeg.Place.Power ||
            Place.PowerOffset != g_Jpeg.Place.PowerOffset) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    return STATUS_SUCCESS;
}

/* Power is on. Checks that this is an engine we know. */
static NTSTATUS EngineCreate(uint32_t Number)
{
    JPEG_ENGINE *Engine = &g_Jpeg.Engines[Number];

    Engine->Input.Stream = &Engine->Stream;
    Engine->Input.Device = CODEC_DEVICE_ADDRESS(0u);
    Engine->Output.Stream = &Engine->Stream;
    Engine->Output.Device = CODEC_DEVICE_ADDRESS(1u);
    Engine->Registers = CodecMap(Engine->Address, JPEG_REG_BYTES);
    if (Engine->Registers == NULL || !NT_SUCCESS(CodecClockCreate(&Engine->Clock))) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    CodecWrite(Engine->Registers, JPEG_PHASE, JPEG_PHASE_IDENTIFY);
    g_Jpeg.Info.Revision = CodecRead(Engine->Registers, JPEG_REVISION);
    if ((g_Jpeg.Info.Revision & JPEG_REV_MASK) != g_Jpeg.Soc->Revision) {
        return STATUS_NOT_SUPPORTED;
    }
    return CodecStreamCreate(&Engine->Stream, &g_Jpeg.Block, Number);
}

/* Power is off, or never came on, and no job can start any more. */
static void Destroy(void)
{
    uint32_t i;

    for (i = 0; i < JPEG_ENGINES; i++) {
        JPEG_ENGINE *Engine = &g_Jpeg.Engines[i];

        if (Engine->Dead) {
            continue;                                   /* it may still write: its memory is lost */
        }
        CodecMemoryDestroy(&Engine->Input);
        CodecMemoryDestroy(&Engine->Output);
        CodecStreamDestroy(&Engine->Stream);
        CodecClockDelete(&Engine->Clock);
        if (Engine->Registers != NULL) {
            MmUnmapIoSpace(Engine->Registers, JPEG_REG_BYTES);
        }
    }
    CodecBlockClose(&g_Jpeg.Block);
}

static VOID Unload(PDRIVER_OBJECT Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    CodecSleepUnregister(&g_Jpeg.Sleep);
    CodecDeviceDelete(APPLE_JPEG_LINK_NAME, g_Jpeg.Device);
    Destroy();
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath)
{
    static const GUID Class = {
        0x0e5d4c1b, 0x7a36, 0x4f7e, { 0x9b, 0x52, 0x31, 0xc8, 0x60, 0xaf, 0x1d, 0x94 }
    };
    NTSTATUS Status;
    uint32_t i;

    UNREFERENCED_PARAMETER(RegistryPath);
    RtlZeroMemory(&g_Jpeg, sizeof(g_Jpeg));
    ExInitializeFastMutex(&g_Jpeg.Lock);
    KeInitializeEvent(&g_Jpeg.Freed, SynchronizationEvent, FALSE);

    if (CodecChipId() != g_T8142.ChipId) {
        return STATUS_NOT_SUPPORTED;
    }
    g_Jpeg.Soc = &g_T8142;
    Status = EnginesFind();
    if (NT_SUCCESS(Status)) {
        Status = CodecBlockOpen(&g_Jpeg.Block, &g_Jpeg.Place, JPEG_ENGINES);
    }
    if (NT_SUCCESS(Status)) {
        for (i = 0; NT_SUCCESS(Status) && i < JPEG_ENGINES; i++) {
            Status = EngineCreate(i);
        }
        (void)CodecPowerSet(&g_Jpeg.Block, APPLE_PMGR_PS_PWRGATE);
    }
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "AppleJpeg: not started, %08x (revision %08x, DART %x)\n",
                   (unsigned)Status, g_Jpeg.Info.Revision, g_Jpeg.Block.DartVersion);
        Destroy();
        return Status;
    }
    g_Jpeg.Info.Abi = APPLE_JPEG_ABI;
    g_Jpeg.Info.DartVersion = g_Jpeg.Block.DartVersion;
    g_Jpeg.Info.MaxBytes = JPEG_MAX_BYTES;

    Driver->MajorFunction[IRP_MJ_CREATE] = DispatchCreate;
    Driver->MajorFunction[IRP_MJ_CLOSE] = DispatchClose;
    Driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchControl;
    Driver->DriverUnload = Unload;

    /* Without the callback a job could be running when the Mac goes to sleep. */
    Status = CodecSleepRegister(&g_Jpeg.Sleep, SleepChanged);
    if (NT_SUCCESS(Status)) {
        Status = CodecDeviceCreate(Driver, APPLE_JPEG_DEVICE_NAME, APPLE_JPEG_LINK_NAME, FILE_DEVICE_APPLE_JPEG,
                                   &Class, &g_Jpeg.Device);
    }
    if (!NT_SUCCESS(Status)) {
        Unload(Driver);
        return Status;
    }
    g_Jpeg.Device->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}
