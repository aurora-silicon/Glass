/* SPDX-License-Identifier: MIT */
/*
 * AppleJpeg.sys - KMDF 1.33 ACPI/ROOT PnP driver for Apple Silicon JPEG engines.
 *
 * Binds to ACPI\AURAJPG0 / ROOT\AURAJPG0 and exposes \\.\AppleJpeg
 * (AppleJpegIoctl.h). Hardware discovery is driven by the live Apple Device
 * Tree (/arm-io/jpeg* + /arm-io/dart-jpeg*) across SoCs, failing closed on
 * unsupported hardware revisions or Gen3 DARTs.
 *
 * Programs send whole pictures via METHOD_BUFFERED IOCTLs with embedded user
 * addresses, handled in caller context (EvtIoInCallerContext). The driver
 * copies pictures into and out of its own DART-mapped pages so the engines
 * never touch user pages directly, and power is on only while a job runs.
 */

#include "AppleCodec.h"

#include <wdmsec.h>
#include <wdf.h>

#include "AppleJpegCore.h"
#include "ApplePmgrCore.h"

#define JPEG_MAX_ENGINES        2u

/* Limits of one job. */
#define JPEG_MAX_BYTES          CODEC_MAX_BYTES
#define JPEG_KEEP_BYTES         (32u * 1024u * 1024u)   /* larger buffers go back after their job */
#define JPEG_WAIT_SECONDS       5
#define JPEG_RUN_MICROSECONDS   2000000u
#define JPEG_RESET_MICROSECONDS 10000u

typedef struct _JPEG_REV_SPEC {
    uint32_t Revision;
    const char *Name;
} JPEG_REV_SPEC;

/* Verified engine register layouts (JPEG_REVISION & JPEG_REV_MASK). */
static const JPEG_REV_SPEC g_JpegSupportedRevisions[] = {
    { JPEG_REV_M5, "M5-family (T8142/T6050/T6051)" },
};

typedef struct _JPEG_FILE_CTX {
    uint64_t Owner;
} JPEG_FILE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(JPEG_FILE_CTX, JpegGetFileCtx)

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
    WDFDEVICE WdfDevice;
    uint32_t ChipId;
    uint32_t EngineCount;
    uint32_t StreamMask;
    CODEC_PLACE Place;
    CODEC_BLOCK Block;
    JPEG_ENGINE Engines[JPEG_MAX_ENGINES];

    /* Lock guards the counts, the power domain and the engines' flags. */
    FAST_MUTEX Lock;
    KEVENT Freed;               /* an engine or a decision to wait no longer */
    uint32_t Users;
    BOOLEAN HardwarePrepared;
    BOOLEAN Suspended;
    EX_RUNDOWN_REF HwRundown;
    BOOLEAN RundownActive;

    volatile LONG64 Handles;    /* ever opened */
    volatile LONG Open;
    JPEG_INFO Info;
} JPEG_DRIVER;

static JPEG_DRIVER g_Jpeg;

/* -------------------------------------------------------------- engine */

static const JPEG_REV_SPEC *FindSupportedRevision(uint32_t Revision)
{
    uint32_t i;

    for (i = 0u; i < ARRAYSIZE(g_JpegSupportedRevisions); i++) {
        if ((Revision & JPEG_REV_MASK) == g_JpegSupportedRevisions[i].Revision) {
            return &g_JpegSupportedRevisions[i];
        }
    }
    return NULL;
}

static void Play(JPEG_ENGINE *Engine)
{
    uint32_t i;

    for (i = 0u; i < Engine->List.Count; i++) {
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
    for (i = 0u; CodecRead(Engine->Registers, JPEG_START) != 0u; i++) {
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

    CodecDartStop(&g_Jpeg.Block, g_Jpeg.StreamMask);
    if (NT_SUCCESS(CodecPowerSet(&g_Jpeg.Block, APPLE_PMGR_PS_PWRGATE))) {
        for (i = 0u; i < g_Jpeg.EngineCount; i++) {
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
    Status = CodecDartStart(&g_Jpeg.Block, g_Jpeg.StreamMask);
    if (!NT_SUCCESS(Status)) {
        (void)CodecPowerSet(&g_Jpeg.Block, APPLE_PMGR_PS_PWRGATE);
        return Status;
    }
    for (i = 0u; i < g_Jpeg.EngineCount; i++) {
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

    for (i = 0u; i < g_Jpeg.EngineCount; i++) {
        Alive += g_Jpeg.Engines[i].Dead ? 0u : 1u;
    }
    return Alive;
}

/* The free engine that last worked for this handle, or any free one. */
static JPEG_ENGINE *EngineFind(uint64_t Owner)
{
    JPEG_ENGINE *Free = NULL;
    uint32_t i;

    for (i = 0u; i < g_Jpeg.EngineCount; i++) {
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
    const ULONGLONG Deadline = KeQueryInterruptTime() + 10000000ull * JPEG_WAIT_SECONDS;

    for (;;) {
        JPEG_ENGINE *Engine = NULL;
        NTSTATUS Status = STATUS_SUCCESS;
        BOOLEAN Pass;
        LARGE_INTEGER Limit;
        ULONGLONG Now;

        ExAcquireFastMutex(&g_Jpeg.Lock);
        if (!g_Jpeg.HardwarePrepared || g_Jpeg.Suspended) {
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
        Now = KeQueryInterruptTime();
        if (Now >= Deadline) {
            return STATUS_DEVICE_BUSY;
        }
        Limit.QuadPart = -(LONGLONG)(Deadline - Now);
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
    RtlZeroMemory(Input + Surface.Bytes, 64u);
    CodecMemorySync(&Engine->Input, 0u, Surface.Bytes + 64u);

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

/* ----------------------------------------------------- KMDF file / IOCTL */

static VOID
JpegEvtDeviceFileCreate(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request, _In_ WDFFILEOBJECT FileObject)
{
    UNREFERENCED_PARAMETER(Device);
    if (FileObject != NULL) {
        JpegGetFileCtx(FileObject)->Owner = (uint64_t)InterlockedIncrement64(&g_Jpeg.Handles);
    }
    InterlockedIncrement(&g_Jpeg.Open);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/* The last program gives the buffers back to Windows. Without users the power is off. */
static VOID
JpegEvtFileClose(_In_ WDFFILEOBJECT FileObject)
{
    uint32_t i;

    UNREFERENCED_PARAMETER(FileObject);
    if (InterlockedDecrement(&g_Jpeg.Open) == 0) {
        if (ExAcquireRundownProtection(&g_Jpeg.HwRundown)) {
            ExAcquireFastMutex(&g_Jpeg.Lock);
            for (i = 0u; g_Jpeg.HardwarePrepared && g_Jpeg.Users == 0u && i < g_Jpeg.EngineCount; i++) {
                if (!g_Jpeg.Engines[i].Dead) {
                    CodecMemoryFree(&g_Jpeg.Engines[i].Input, FALSE);
                    CodecMemoryFree(&g_Jpeg.Engines[i].Output, FALSE);
                }
            }
            ExReleaseFastMutex(&g_Jpeg.Lock);
            ExReleaseRundownProtection(&g_Jpeg.HwRundown);
        }
    }
}

/*
 * DECODE and ENCODE carry embedded user-mode buffer addresses, so they run in
 * the calling thread's process context. All other requests go to the parallel
 * default queue.
 */
static VOID
JpegEvtIoInCallerContext(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS Params;
    ULONG Code;
    PVOID InBuf = NULL, OutBuf = NULL;
    size_t InLen = 0u, OutLen = 0u;
    WDFFILEOBJECT FileObject;
    uint64_t Owner;
    JPEG_REQUEST JpegReq;
    JPEG_REPLY Reply;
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
    if (Code != IOCTL_JPEG_DECODE && Code != IOCTL_JPEG_ENCODE) {
        Status = WdfDeviceEnqueueRequest(Device, Request);
        if (!NT_SUCCESS(Status)) {
            WdfRequestComplete(Request, Status);
        }
        return;
    }

    if (Params.Parameters.DeviceIoControl.InputBufferLength != sizeof(JpegReq) ||
        Params.Parameters.DeviceIoControl.OutputBufferLength < sizeof(Reply)) {
        WdfRequestCompleteWithInformation(Request, STATUS_INFO_LENGTH_MISMATCH, 0u);
        return;
    }
    if (WdfRequestGetRequestorMode(Request) != UserMode) {
        WdfRequestCompleteWithInformation(Request, STATUS_ACCESS_DENIED, 0u);
        return;
    }
    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(JpegReq), &InBuf, &InLen)) ||
        !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(Reply), &OutBuf, &OutLen))) {
        WdfRequestCompleteWithInformation(Request, STATUS_INFO_LENGTH_MISMATCH, 0u);
        return;
    }

    if (!ExAcquireRundownProtection(&g_Jpeg.HwRundown)) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0u);
        return;
    }

    FileObject = WdfRequestGetFileObject(Request);
    Owner = FileObject != NULL ? JpegGetFileCtx(FileObject)->Owner : 0ull;
    JpegReq = *(const JPEG_REQUEST *)InBuf;
    RtlZeroMemory(&Reply, sizeof(Reply));

    Status = Job(&JpegReq, Code == IOCTL_JPEG_ENCODE, Owner, &Reply);
    ExReleaseRundownProtection(&g_Jpeg.HwRundown);

    if (!NT_SUCCESS(Status)) {
        WdfRequestCompleteWithInformation(Request, Status, 0u);
        return;
    }
    *(JPEG_REPLY *)OutBuf = Reply;
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(Reply));
}

static VOID
JpegEvtIoDeviceControl(_In_ WDFQUEUE Queue,
                       _In_ WDFREQUEST Request,
                       _In_ size_t OutputBufferLength,
                       _In_ size_t InputBufferLength,
                       _In_ ULONG IoControlCode)
{
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR Bytes = 0u;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (!ExAcquireRundownProtection(&g_Jpeg.HwRundown)) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0u);
        return;
    }

    if (IoControlCode == IOCTL_JPEG_INFO) {
        PVOID OutBuf = NULL;

        if (OutputBufferLength < sizeof(JPEG_INFO) ||
            !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(JPEG_INFO), &OutBuf, NULL))) {
            Status = STATUS_BUFFER_TOO_SMALL;
        } else {
            JPEG_INFO *Info = (JPEG_INFO *)OutBuf;

            ExAcquireFastMutex(&g_Jpeg.Lock);
            *Info = g_Jpeg.Info;
            Info->Engines = g_Jpeg.HardwarePrepared ? EnginesAlive() : 0u;
            ExReleaseFastMutex(&g_Jpeg.Lock);
            Status = STATUS_SUCCESS;
            Bytes = sizeof(*Info);
        }
    }

    ExReleaseRundownProtection(&g_Jpeg.HwRundown);
    WdfRequestCompleteWithInformation(Request, Status, Bytes);
}

/* ------------------------------------------- ADT discovery & lifecycle */

static NTSTATUS EnginesFind(void)
{
    static const char *const kEng0Names[] = { "jpeg0", "jpeg0-h17a", "jpeg0-h17p" };
    static const char *const kDart0Names[] = { "dart-jpeg", "dart-jpeg0", "dart-jpeg-h17a", "dart-jpeg0-h17p" };
    static const char *const kEng1Names[] = { "jpeg1", "jpeg1-h17a", "jpeg1-h17p" };
    static const char *const kDart1Names[] = { "dart-jpeg", "dart-jpeg1", "dart-jpeg0", "dart-jpeg-h17a", "dart-jpeg1-h17p" };
    CODEC_TREE_NODE Node0, Node1;
    CODEC_PLACE Place1;
    NTSTATUS Status;

    Status = CodecPlaceFindFirst(kEng0Names, ARRAYSIZE(kEng0Names),
                                 kDart0Names, ARRAYSIZE(kDart0Names),
                                 &Node0, &g_Jpeg.Place, &g_Jpeg.ChipId);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    g_Jpeg.Engines[0].Number = 0u;
    g_Jpeg.Engines[0].Address = CodecTreeWindow(&Node0, 0u, JPEG_REG_BYTES);
    if (g_Jpeg.Engines[0].Address == 0ull) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    g_Jpeg.EngineCount = 1u;
    g_Jpeg.StreamMask = 1u;

    /* Attach jpeg1 when it shares the same DART and power domain (M5 / M5 Pro / M5 Max). */
    if (NT_SUCCESS(CodecPlaceFindFirst(kEng1Names, ARRAYSIZE(kEng1Names),
                                       kDart1Names, ARRAYSIZE(kDart1Names),
                                       &Node1, &Place1, NULL))) {
        const uint64_t Addr1 = CodecTreeWindow(&Node1, 0u, JPEG_REG_BYTES);

        if (Addr1 != 0ull && Place1.Dart == g_Jpeg.Place.Dart && Place1.Power == g_Jpeg.Place.Power) {
            g_Jpeg.Engines[1].Number = 1u;
            g_Jpeg.Engines[1].Address = Addr1;
            g_Jpeg.EngineCount = 2u;
            g_Jpeg.StreamMask = 3u;
        }
    }
    return STATUS_SUCCESS;
}

/* Power is on. Checks that this is an engine revision we support. */
static NTSTATUS EngineCreate(uint32_t Number)
{
    JPEG_ENGINE *Engine = &g_Jpeg.Engines[Number];
    uint32_t Rev;

    Engine->Input.Stream = &Engine->Stream;
    Engine->Input.Device = CodecDeviceAddress(&g_Jpeg.Block, 0u);
    Engine->Output.Stream = &Engine->Stream;
    Engine->Output.Device = CodecDeviceAddress(&g_Jpeg.Block, 1u);
    Engine->Registers = CodecMap(Engine->Address, JPEG_REG_BYTES);
    if (Engine->Registers == NULL || !NT_SUCCESS(CodecClockCreate(&Engine->Clock))) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    CodecWrite(Engine->Registers, JPEG_PHASE, JPEG_PHASE_IDENTIFY);
    Rev = CodecRead(Engine->Registers, JPEG_REVISION);
    g_Jpeg.Info.Revision = Rev;
    if (FindSupportedRevision(Rev) == NULL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleJpeg: chip=0x%04x unsupported engine%u revision 0x%08x (DART %s v%x); failing closed\n",
                   g_Jpeg.ChipId, Number, Rev,
                   apple_dart_gen_name((enum apple_dart_gen)g_Jpeg.Place.DartGen),
                   g_Jpeg.Block.DartVersion);
        return STATUS_NOT_SUPPORTED;
    }
    return CodecStreamCreate(&Engine->Stream, &g_Jpeg.Block, Number);
}

/* Power is off, or never came on, and no job can start any more. */
static void DestroyHardware(void)
{
    uint32_t i;

    for (i = 0u; i < JPEG_MAX_ENGINES; i++) {
        JPEG_ENGINE *Engine = &g_Jpeg.Engines[i];

        if (!Engine->Dead) {                            /* else it may still write: its memory is lost */
            CodecMemoryDestroy(&Engine->Input);
            CodecMemoryDestroy(&Engine->Output);
            CodecStreamDestroy(&Engine->Stream);
        }
        CodecClockDelete(&Engine->Clock);
        if (Engine->Registers != NULL) {
            MmUnmapIoSpace(Engine->Registers, JPEG_REG_BYTES);
            Engine->Registers = NULL;
        }
        Engine->Address = 0ull;
        Engine->Busy = FALSE;
        Engine->Dead = FALSE;
    }
    CodecBlockClose(&g_Jpeg.Block);
    g_Jpeg.EngineCount = 0u;
    g_Jpeg.StreamMask = 0u;
}

static NTSTATUS
JpegEvtDevicePrepareHardware(_In_ WDFDEVICE Device,
                             _In_ WDFCMRESLIST ResourcesRaw,
                             _In_ WDFCMRESLIST ResourcesTranslated)
{
    NTSTATUS Status;
    uint32_t i;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetDeviceObject(Device));
    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetPhysicalDevice(Device));

    RtlZeroMemory(&g_Jpeg.Place, sizeof(g_Jpeg.Place));
    RtlZeroMemory(&g_Jpeg.Block, sizeof(g_Jpeg.Block));
    RtlZeroMemory(g_Jpeg.Engines, sizeof(g_Jpeg.Engines));
    RtlZeroMemory(&g_Jpeg.Info, sizeof(g_Jpeg.Info));
    g_Jpeg.ChipId = 0u;
    g_Jpeg.EngineCount = 0u;
    g_Jpeg.StreamMask = 0u;
    g_Jpeg.Users = 0u;

    Status = EnginesFind();
    if (NT_SUCCESS(Status)) {
        Status = CodecBlockOpen(&g_Jpeg.Block, &g_Jpeg.Place, g_Jpeg.EngineCount);
    }
    if (NT_SUCCESS(Status)) {
        for (i = 0u; NT_SUCCESS(Status) && i < g_Jpeg.EngineCount; i++) {
            Status = EngineCreate(i);
        }
        (void)CodecPowerSet(&g_Jpeg.Block, APPLE_PMGR_PS_PWRGATE);
    }
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleJpeg: PrepareHardware failed %08x (chip=0x%04x rev=%08x DART %s v%x)\n",
                   (unsigned)Status, g_Jpeg.ChipId, g_Jpeg.Info.Revision,
                   apple_dart_gen_name((enum apple_dart_gen)g_Jpeg.Place.DartGen),
                   g_Jpeg.Block.DartVersion);
        DestroyHardware();
        return Status;
    }

    g_Jpeg.Info.Abi = APPLE_JPEG_ABI;
    g_Jpeg.Info.DartVersion = g_Jpeg.Block.DartVersion;
    g_Jpeg.Info.MaxBytes = JPEG_MAX_BYTES;

    ExAcquireFastMutex(&g_Jpeg.Lock);
    g_Jpeg.HardwarePrepared = TRUE;
    g_Jpeg.Suspended = FALSE;
    ExReleaseFastMutex(&g_Jpeg.Lock);

    ExReInitializeRundownProtection(&g_Jpeg.HwRundown);
    g_Jpeg.RundownActive = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
JpegEvtDeviceD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    ExAcquireFastMutex(&g_Jpeg.Lock);
    g_Jpeg.Suspended = FALSE;
    ExReleaseFastMutex(&g_Jpeg.Lock);
    KeSetEvent(&g_Jpeg.Freed, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS
JpegEvtDeviceD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    LARGE_INTEGER Freq, Start;
    LONGLONG Limit;
    uint32_t Users;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(TargetState);

    ExAcquireFastMutex(&g_Jpeg.Lock);
    g_Jpeg.Suspended = TRUE;
    Users = g_Jpeg.Users;
    ExReleaseFastMutex(&g_Jpeg.Lock);
    KeSetEvent(&g_Jpeg.Freed, IO_NO_INCREMENT, FALSE);

    if (Users == 0u) {
        return STATUS_SUCCESS;
    }
    Start = KeQueryPerformanceCounter(&Freq);
    Limit = Freq.QuadPart * JPEG_WAIT_SECONDS;
    while (Users != 0u && (KeQueryPerformanceCounter(NULL).QuadPart - Start.QuadPart) < Limit) {
        CodecSleep(1000u);
        ExAcquireFastMutex(&g_Jpeg.Lock);
        Users = g_Jpeg.Users;
        ExReleaseFastMutex(&g_Jpeg.Lock);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
JpegEvtDeviceReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    ExAcquireFastMutex(&g_Jpeg.Lock);
    g_Jpeg.HardwarePrepared = FALSE;
    g_Jpeg.Suspended = TRUE;
    ExReleaseFastMutex(&g_Jpeg.Lock);
    KeSetEvent(&g_Jpeg.Freed, IO_NO_INCREMENT, FALSE);

    if (g_Jpeg.RundownActive) {
        ExWaitForRundownProtectionRelease(&g_Jpeg.HwRundown);
        g_Jpeg.RundownActive = FALSE;
    }

    DestroyHardware();
    return STATUS_SUCCESS;
}

static VOID
JpegEvtDeviceCleanup(_In_ WDFOBJECT Object)
{
    if (g_Jpeg.WdfDevice == (WDFDEVICE)Object) {
        g_Jpeg.WdfDevice = NULL;
    }
}

static NTSTATUS
JpegEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    static const GUID ClassGuid = {
        0x0e5d4c1b, 0x7a36, 0x4f7e, { 0x9b, 0x52, 0x31, 0xc8, 0x60, 0xaf, 0x1d, 0x94 }
    };
    DECLARE_CONST_UNICODE_STRING(DevName, APPLE_JPEG_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(SymLink, APPLE_JPEG_LINK_NAME);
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

    if (g_Jpeg.WdfDevice != NULL) {
        return STATUS_DEVICE_ALREADY_ATTACHED;
    }

    Status = WdfDeviceInitAssignName(DeviceInit, &DevName);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_APPLE_JPEG);
    WdfDeviceInitSetDeviceClass(DeviceInit, &ClassGuid);
    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, FALSE);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    Status = WdfDeviceInitAssignSDDLString(DeviceInit, &Sddl);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
    PnpCallbacks.EvtDevicePrepareHardware = JpegEvtDevicePrepareHardware;
    PnpCallbacks.EvtDeviceReleaseHardware = JpegEvtDeviceReleaseHardware;
    PnpCallbacks.EvtDeviceD0Entry = JpegEvtDeviceD0Entry;
    PnpCallbacks.EvtDeviceD0Exit = JpegEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

    WDF_FILEOBJECT_CONFIG_INIT(&FileCfg, JpegEvtDeviceFileCreate, JpegEvtFileClose, WDF_NO_EVENT_CALLBACK);
    FileCfg.FileObjectClass = WdfFileObjectWdfCanUseFsContext2;
    FileCfg.AutoForwardCleanupClose = WdfFalse;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&FileAttrs, JPEG_FILE_CTX);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &FileCfg, &FileAttrs);

    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, JpegEvtIoInCallerContext);

    WDF_OBJECT_ATTRIBUTES_INIT(&DevAttrs);
    DevAttrs.EvtCleanupCallback = JpegEvtDeviceCleanup;

    Status = WdfDeviceCreate(&DeviceInit, &DevAttrs, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    g_Jpeg.WdfDevice = Device;
    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetDeviceObject(Device));
    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetPhysicalDevice(Device));

    Status = WdfDeviceCreateSymbolicLink(Device, &SymLink);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueCfg, WdfIoQueueDispatchParallel);
    QueueCfg.PowerManaged = WdfTrue;
    QueueCfg.EvtIoDeviceControl = JpegEvtIoDeviceControl;

    WDF_OBJECT_ATTRIBUTES_INIT(&QueueAttrs);
    QueueAttrs.ExecutionLevel = WdfExecutionLevelPassive;

    return WdfIoQueueCreate(Device, &QueueCfg, &QueueAttrs, WDF_NO_HANDLE);
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    RtlZeroMemory(&g_Jpeg, sizeof(g_Jpeg));
    ExInitializeFastMutex(&g_Jpeg.Lock);
    KeInitializeEvent(&g_Jpeg.Freed, SynchronizationEvent, FALSE);
    ExInitializeRundownProtection(&g_Jpeg.HwRundown);
    ExWaitForRundownProtectionRelease(&g_Jpeg.HwRundown);

    WDF_DRIVER_CONFIG_INIT(&Config, JpegEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE);
}
