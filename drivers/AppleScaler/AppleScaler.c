/* SPDX-License-Identifier: MIT */
/*
 * AppleScaler.sys - KMDF 1.33 ACPI/ROOT PnP driver for Apple Silicon image
 * scaler (MSR) engines: resize, pixel-format convert, rotate or mirror in one pass.
 *
 * Binds to ACPI\AURASCL0 / ROOT\AURASCL0 and exposes \\.\AppleScaler
 * (AppleScalerIoctl.h). Hardware discovery is driven by the live Apple Device
 * Tree (/arm-io/scaler* + /arm-io/dart-scaler*) and matched by verified ADT
 * hardware-version (MSR v23 firmware/descriptor engine), failing closed on
 * earlier direct-MMIO MSR revisions, unverified v24/v26 revisions, or Gen3 DARTs.
 *
 * Both PMGR domains (MSR + MSR_ASE_CORE) are mapped via AppleCodecCommon's
 * multi-bank/split-page PMGR layer so a second power gate on a different 4 KiB
 * page or bank works reliably.
 */

#include "AppleCodec.h"

#include <wdmsec.h>
#include <wdf.h>

#include "ApplePmgrCore.h"
#include "AppleScalerCore.h"

#define SCALER_WAIT_SECONDS     5
#define SCALER_RUN_MICROSECONDS 1000000u
#define SCALER_OFF_MICROSECONDS 500u            /* it may not come up again sooner */

/* The driver's memory, as the engine sees it: all in the first 2 GB of the window. */
#define SCALER_WORK_ADDRESS     CODEC_WINDOW
#define SCALER_LINE_ADDRESS     (CODEC_WINDOW + 0x02000000ull)
#define SCALER_SOURCE_ADDRESS   (CODEC_WINDOW + 0x10000000ull)
#define SCALER_TARGET_ADDRESS   (CODEC_WINDOW + 0x20000000ull)

/* In the work memory: four pages shared with the processor, the third holds the block lists; then the blocks. */
#define SCALER_SHARED_PAGES     4u
#define SCALER_RING             0x8000u
#define SCALER_RING_WORDS       0x400u
#define SCALER_IMAGE            0x10000u
#define SCALER_WORK_BYTES       (SCALER_IMAGE + SCALER_IMAGE_BYTES)

/* ScalerWindowEngine */
#define ENGINE_ID               0x00000u
#define ENGINE_PROCESSOR_STATE  0x00078u
#define ENGINE_PROCESSOR_RUNS   2u

/* ScalerWindowQueue: ring pointers in words, 64 bits wide */
#define QUEUE_RESULT_READ       0x10010u
#define QUEUE_JOB_WRITE         0x10038u
#define QUEUE_TIME              0x100f8u
#define QUEUE_RESULT_WRITE      0x30008u
#define QUEUE_JOB_READ          0x30040u

/* ScalerWindowProcessor: its program, its data, its registers */
#define PROCESSOR_STACK         0x000000u       /* first word of the program */
#define PROCESSOR_ENTRY         0x000004u
#define PROCESSOR_STACK_VALUE   0x1000fffcu
#define PROCESSOR_PROGRAM_BASE  0x100000u       /* where the program thinks it is */
#define PROCESSOR_PROGRAM_BYTES 0x080000u
#define PROCESSOR_DATA          0x080000u
#define PROCESSOR_DATA_BYTES    0x080000u       /* 0x080000..0x0fffff processor data SRAM */
#define PROCESSOR_RESULT_OFFSET 0x080030u       /* result ring offset from PROCESSOR_DATA */
#define PROCESSOR_RESULT_SIZE   0x080034u       /* result ring size in 32-bit words */
#define PROCESSOR_MOOD          0x080038u
#define PROCESSOR_MOOD_LIVE     0x4556494cu
#define PROCESSOR_MOOD_STARTED  0x52415453u
#define PROCESSOR_RESULTS       0x083a00u       /* fallback if header words are zero */
#define PROCESSOR_RESULT_WORDS  0x200u
#define PROCESSOR_START         0x100028u
#define PROCESSOR_READY(n)      (0x100058u + 4u * (n))
#define PROCESSOR_NOTICE        0x100170u
#define PROCESSOR_NOTICE_MASK   0x100178u
#define PROCESSOR_NOTICE_BIT    0x80000000u
#define PROCESSOR_MAIL_EMPTY    0x20000u
#define PROCESSOR_MAIL_TAKEN    0x108110u       /* to the processor: empty once it has taken all */
#define PROCESSOR_MAIL_CONTROL  0x108114u       /* from the processor */
#define PROCESSOR_MAIL_SEND     0x108800u
#define PROCESSOR_MAIL_RECEIVE  0x108830u

#define RESULT_WORDS            20u
#define RESULT_DONE             0x00140007u
#define RESULT_GOOD             0x00000200u

typedef enum _SCALER_WINDOW {
    ScalerWindowEngine,
    ScalerWindowSetup,
    ScalerWindowQueue,
    ScalerWindowProcessor,
    ScalerWindowClock,
    ScalerWindowLimits,
    ScalerWindows
} SCALER_WINDOW;

typedef struct _SCALER_ROW {
    uint8_t Window;
    uint32_t Offset;
    uint32_t Value;
} SCALER_ROW;

typedef struct _SCALER_PROFILE_SPEC {
    uint32_t HardwareVersion;           /* ADT hardware-version property */
    uint32_t EngineId;                  /* ENGINE_ID register value */
    uint8_t Window[ScalerWindows];      /* index in the engine's "reg" property */
    uint32_t Bytes[ScalerWindows];
    const SCALER_ROW *Rows;
    uint32_t RowCount;
} SCALER_PROFILE_SPEC;

/* What the MSR v23 engine needs before its processor starts, after a reset. */
static const SCALER_ROW g_MsrV23Rows[] = {
    { ScalerWindowEngine, 0x00050, 0x0 },
    { ScalerWindowEngine, 0x00048, 0x0 },
    { ScalerWindowEngine, 0x00050, 0x3 },
    { ScalerWindowSetup, 0x00000, 0x8000001b },
    { ScalerWindowSetup, 0x00004, 0x800c000d },
    { ScalerWindowSetup, 0x00008, 0x800c000d },
    { ScalerWindowSetup, 0x0000c, 0x800c000d },
    { ScalerWindowSetup, 0x00010, 0x80000003 },
    { ScalerWindowSetup, 0x00014, 0x80000003 },
    { ScalerWindowSetup, 0x00018, 0x80000011 },
    { ScalerWindowSetup, 0x0001c, 0x80000014 },
    { ScalerWindowSetup, 0x00020, 0x8014000c },
    { ScalerWindowSetup, 0x00024, 0x80000004 },
    { ScalerWindowSetup, 0x00028, 0x80000004 },
    { ScalerWindowSetup, 0x0002c, 0x80000015 },
    { ScalerWindowSetup, 0x00030, 0x9000000f },
    { ScalerWindowSetup, 0x00034, 0x9000000f },
    { ScalerWindowSetup, 0x00100, 0x000000ff },
    { ScalerWindowSetup, 0x00104, 0x00010003 },
    { ScalerWindowSetup, 0x00108, 0x000413b1 },
    { ScalerWindowSetup, 0x00300, 0x1c000211 },
    { ScalerWindowSetup, 0x00304, 0x04040000 },
    { ScalerWindowSetup, 0x00314, 0x80000002 },
    { ScalerWindowSetup, 0x0031c, 0x80000009 },
    { ScalerWindowSetup, 0x00404, 0x00100071 },
    { ScalerWindowSetup, 0x00748, 0x00200000 },
    { ScalerWindowSetup, 0x00848, 0x02000120 },
    { ScalerWindowSetup, 0x00a00, 0x7fffffff },
    { ScalerWindowSetup, 0x00a04, 0x00000101 },
    { ScalerWindowSetup, 0x04008, 0x0 },
    { ScalerWindowSetup, 0x0400c, 0x0 },
    { ScalerWindowSetup, 0x04014, 0x0 },
    { ScalerWindowSetup, 0x04018, 0x0 },
    { ScalerWindowSetup, 0x0401c, 0x1 },
    { ScalerWindowLimits, 0x00000, 0x0 },
    { ScalerWindowLimits, 0x00010, 0x0001fbf2 },
    { ScalerWindowLimits, 0x00014, 0x0001fbf2 },
    { ScalerWindowLimits, 0x00018, 0x0001fbf3 },
    { ScalerWindowLimits, 0x0001c, 0x0001fbf0 },
    { ScalerWindowLimits, 0x00020, 0x0001fbf0 },
    { ScalerWindowClock, 0x00000, 0x00100011 },
    { ScalerWindowEngine, 0x00028, 0x0101005f },
    { ScalerWindowEngine, 0x0002c, 0x0000005e },
    { ScalerWindowEngine, 0x00030, 0x0000015c },
    { ScalerWindowEngine, 0x0004c, 0x01ffffff },
    { ScalerWindowEngine, 0x00050, 0x00000003 },
    { ScalerWindowEngine, 0x00054, 0x00000003 },
    { ScalerWindowEngine, 0x10288, 0x0000000c },
    { ScalerWindowEngine, 0x1028c, 0x00000006 },
    { ScalerWindowEngine, 0x10290, 0x00000004 },
    { ScalerWindowEngine, 0x10294, 0x00000002 },
    { ScalerWindowEngine, 0x10298, 0x00000001 },
    { ScalerWindowEngine, 0x10688, 0x00010012 },
    { ScalerWindowEngine, 0x1068c, 0x0002001c },
    { ScalerWindowEngine, 0x10690, 0x00040030 },
    { ScalerWindowEngine, 0x10694, 0x00080042 },
    { ScalerWindowEngine, 0x106a4, 0x4ec20040 },
    { ScalerWindowEngine, 0x106b8, 0x4ec20040 },
    { ScalerWindowEngine, 0x106cc, 0x4ec20040 },
    { ScalerWindowEngine, 0x106e0, 0x4ec20040 },
    { ScalerWindowEngine, 0x106e4, 0x00200028 },
    { ScalerWindowEngine, 0x106f4, 0x4ec2004c },
    { ScalerWindowEngine, 0x106f8, 0x0040003c },
    { ScalerWindowEngine, 0x10708, 0x4ec20040 },
    { ScalerWindowEngine, 0x1070c, 0x0020000c },
    { ScalerWindowEngine, 0x1071c, 0x4ec20010 },
    { ScalerWindowEngine, 0x10720, 0x0020000c },
    { ScalerWindowEngine, 0x10730, 0x4ec20040 },
    { ScalerWindowEngine, 0x10744, 0x4ec20040 },
    { ScalerWindowEngine, 0x10758, 0x4ec2006c },
    { ScalerWindowEngine, 0x1075c, 0x00400054 },
    { ScalerWindowEngine, 0x1076c, 0x4ec200d8 },
    { ScalerWindowEngine, 0x10770, 0x008000a4 },
    { ScalerWindowEngine, 0x10780, 0x4ec200b0 },
    { ScalerWindowEngine, 0x10784, 0x00400088 },
    { ScalerWindowEngine, 0x10794, 0x4ec20040 },
    { ScalerWindowEngine, 0x107a8, 0x4ec20040 },
    { ScalerWindowEngine, 0x107bc, 0x4ec200ac },
    { ScalerWindowEngine, 0x107c0, 0x00400084 },
    { ScalerWindowEngine, 0x107d0, 0x4ec20040 },
    { ScalerWindowEngine, 0x107d4, 0x00400024 },
    { ScalerWindowEngine, 0x107e4, 0x4ec20040 },
    { ScalerWindowEngine, 0x107f8, 0x4ec20040 },
    { ScalerWindowEngine, 0x107fc, 0x00400014 },
    { ScalerWindowEngine, 0x1080c, 0x4ec20034 },
    { ScalerWindowEngine, 0x10810, 0x00400028 },
    { ScalerWindowEngine, 0x10820, 0x4ec2001c },
    { ScalerWindowEngine, 0x10824, 0x00400014 },
    { ScalerWindowEngine, 0x10834, 0x4ec20040 },
    { ScalerWindowEngine, 0x10848, 0x4ec20040 },
};

/* Verified hardware profiles keyed by ADT hardware-version. */
static const SCALER_PROFILE_SPEC g_ScalerProfiles[] = {
    {
        .HardwareVersion = 23u,
        .EngineId = 0x10f0183u,
        .Window = { 0u, 3u, 4u, 5u, 6u, 1u },
        .Bytes = { 0x14000u, 0x8000u, 0x40000u, 0x14c000u, 0x4000u, 0x4000u },
        .Rows = g_MsrV23Rows,
        .RowCount = ARRAYSIZE(g_MsrV23Rows),
    },
};

/* The part of the DART's addresses the processor can name: from CODEC_WINDOW on, in pages of 4 KB. */
#define DART_WINDOW(n)          (0x300u + 8u * (n))
static const uint32_t g_Window[3] = { 1u, (uint32_t)(CODEC_WINDOW >> 12), 0x3fffffffu };

typedef struct _SCALER_FILE_CTX {
    uint64_t Owner;
} SCALER_FILE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SCALER_FILE_CTX, ScalerGetFileCtx)

typedef struct _SCALER_DRIVER {
    WDFDEVICE WdfDevice;
    const SCALER_PROFILE_SPEC *Profile;
    uint32_t ChipId;
    CODEC_PLACE Place;
    CODEC_BLOCK Block;
    CODEC_STREAM Stream;
    CODEC_CLOCK Clock;
    CODEC_MEMORY Work;
    CODEC_MEMORY Lines;
    CODEC_MEMORY Source;
    CODEC_MEMORY Target;
    uint64_t Address[ScalerWindows];
    PUCHAR Registers[ScalerWindows];
    BOOLEAN On;
    LONGLONG OffSince;
    uint32_t JobWrite;          /* ring pointers */
    uint32_t ResultRead;
    uint32_t ResultsOffset;     /* processor SRAM offset of result ring */
    uint32_t ResultWords;       /* result ring size in 32-bit words */
    uint32_t Number;

    /* Lock guards the flags and Info. Whoever set Busy owns everything above. */
    FAST_MUTEX Lock;
    KEVENT Freed;               /* the engine, or a decision to wait no longer */
    BOOLEAN HardwarePrepared;
    BOOLEAN Busy;
    BOOLEAN Suspended;
    BOOLEAN DisplayOff;
    BOOLEAN Broken;             /* did not go off: its memory is lost, and no more jobs */
    EX_RUNDOWN_REF HwRundown;
    BOOLEAN RundownActive;

    PVOID DisplayPower;
    volatile LONG64 Handles;    /* ever opened */
    volatile LONG Open;
    SCALER_INFO Info;
} SCALER_DRIVER;

static SCALER_DRIVER g_Scaler;

/* ----------------------------------------------------------- processor */

static const SCALER_PROFILE_SPEC *FindProfileByHardwareVersion(uint32_t HardwareVersion)
{
    uint32_t i;

    for (i = 0u; i < ARRAYSIZE(g_ScalerProfiles); i++) {
        if (g_ScalerProfiles[i].HardwareVersion == HardwareVersion) {
            return &g_ScalerProfiles[i];
        }
    }
    return NULL;
}

static __forceinline uint32_t Read(SCALER_WINDOW Window, uint32_t Offset)
{
    return CodecRead(g_Scaler.Registers[Window], Offset);
}

static __forceinline void Write(SCALER_WINDOW Window, uint32_t Offset, uint32_t Value)
{
    CodecWrite(g_Scaler.Registers[Window], Offset, Value);
}

static uint32_t QueueRead(uint32_t Offset)
{
    return (uint32_t)READ_REGISTER_ULONG64((volatile ULONG64 *)(g_Scaler.Registers[ScalerWindowQueue] + Offset));
}

static void QueueWrite(uint32_t Offset, uint32_t Value)
{
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(g_Scaler.Registers[ScalerWindowQueue] + Offset), Value);
}

static void MailSend(uint32_t Message, uint32_t Address, uint32_t Endpoint)
{
    Write(ScalerWindowProcessor, PROCESSOR_MAIL_SEND, Message);
    Write(ScalerWindowProcessor, PROCESSOR_MAIL_SEND + 4u, Address);
    Write(ScalerWindowProcessor, PROCESSOR_MAIL_SEND + 8u, Endpoint);
    Write(ScalerWindowProcessor, PROCESSOR_MAIL_SEND + 12u, 0u);        /* sends it */
}

/* Nothing in its answers matters, but they must not fill the box. */
static BOOLEAN MailDrain(void)
{
    BOOLEAN Any = FALSE;
    uint32_t i, j;

    for (i = 0u; i < 16u && (Read(ScalerWindowProcessor, PROCESSOR_MAIL_CONTROL) & PROCESSOR_MAIL_EMPTY) == 0u; i++) {
        for (j = 0u; j < 4u; j++) {
            (void)Read(ScalerWindowProcessor, PROCESSOR_MAIL_RECEIVE + 4u * j);
        }
        Any = TRUE;
    }
    return Any;
}

static BOOLEAN HasProgram(void)
{
    const uint32_t Entry = Read(ScalerWindowProcessor, PROCESSOR_ENTRY);

    return Read(ScalerWindowProcessor, PROCESSOR_STACK) == PROCESSOR_STACK_VALUE &&
           Entry - PROCESSOR_PROGRAM_BASE < PROCESSOR_PROGRAM_BYTES;
}

static BOOLEAN WaitForState(void)
{
    CodecClockStart(&g_Scaler.Clock);
    while (Read(ScalerWindowEngine, ENGINE_PROCESSOR_STATE) != ENGINE_PROCESSOR_RUNS) {
        if (CodecClockRead(&g_Scaler.Clock) > 200000u) {
            return FALSE;
        }
        CodecClockPause(&g_Scaler.Clock);
    }
    return TRUE;
}

static BOOLEAN WaitForMail(void)
{
    CodecClockStart(&g_Scaler.Clock);
    while (!MailDrain()) {
        if (CodecClockRead(&g_Scaler.Clock) > 100000u) {
            return FALSE;
        }
        CodecClockPause(&g_Scaler.Clock);
    }
    return TRUE;
}

/* It may stay at LIVE for good, so that is enough once it has answered and taken every message. */
static BOOLEAN WaitForStarted(void)
{
    BOOLEAN Answered = FALSE;
    uint32_t Mood;

    CodecClockStart(&g_Scaler.Clock);
    for (;;) {
        if (MailDrain()) {
            Answered = TRUE;
        }
        Mood = Read(ScalerWindowProcessor, PROCESSOR_MOOD);
        if (Mood == PROCESSOR_MOOD_STARTED || (Mood == PROCESSOR_MOOD_LIVE && Answered &&
            (Read(ScalerWindowProcessor, PROCESSOR_MAIL_TAKEN) & PROCESSOR_MAIL_EMPTY) != 0u)) {
            return TRUE;
        }
        if (CodecClockRead(&g_Scaler.Clock) > 500000u) {
            return Mood == PROCESSOR_MOOD_LIVE;
        }
        CodecClockPause(&g_Scaler.Clock);
    }
}

/* Power and the DART are on, and the work memory is there. */
static NTSTATUS ProcessorStart(void)
{
    static const uint32_t Mailboxes[4] = { PROCESSOR_MAIL_TAKEN, PROCESSOR_MAIL_CONTROL, 0x124110u, 0x124114u };
    static const uint8_t Pages[SCALER_SHARED_PAGES] = { 0x10u, 0x01u, 0x02u, 0x23u };
    uint32_t i;

    if (!HasProgram()) {
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Write(ScalerWindowEngine, 0x4u, 1u);
    Write(ScalerWindowEngine, 0x4u, 0u);
    CodecSleep(1000u);
    for (i = 0u; i < g_Scaler.Profile->RowCount; i++) {
        const SCALER_ROW *Row = &g_Scaler.Profile->Rows[i];

        Write((SCALER_WINDOW)Row->Window, Row->Offset, Row->Value);
    }

    for (i = 0u; i < ARRAYSIZE(Mailboxes); i++) {
        Write(ScalerWindowProcessor, Mailboxes[i], Read(ScalerWindowProcessor, Mailboxes[i]) & ~1u);
    }
    Write(ScalerWindowProcessor, PROCESSOR_START, 0xeu);
    (void)Read(ScalerWindowProcessor, PROCESSOR_READY(0u));
    (void)Read(ScalerWindowProcessor, PROCESSOR_READY(1u));
    Write(ScalerWindowEngine, ENGINE_PROCESSOR_STATE, 0u);
    Write(ScalerWindowProcessor, PROCESSOR_START, 0u);
    if (!WaitForState()) {
        return STATUS_IO_TIMEOUT;
    }
    (void)WaitForMail();                                /* its hello */

    RtlZeroMemory(g_Scaler.Work.Address, SCALER_SHARED_PAGES * CODEC_PAGE_BYTES);
    CodecMemorySync(&g_Scaler.Work, 0u, SCALER_SHARED_PAGES * CODEC_PAGE_BYTES);
    MailSend(0x00080200u, (uint32_t)g_Scaler.Address[ScalerWindowProcessor] + PROCESSOR_DATA, 3u);
    for (i = 0u; i < SCALER_SHARED_PAGES; i++) {
        MailSend(0x40000500u | (uint32_t)Pages[i] << 16, i * CODEC_PAGE_BYTES, 0x100u);
    }
    if (!WaitForStarted()) {
        return STATUS_IO_TIMEOUT;
    }
    {
        const uint32_t ResultOffset = Read(ScalerWindowProcessor, PROCESSOR_RESULT_OFFSET);
        const uint32_t ResultWords = Read(ScalerWindowProcessor, PROCESSOR_RESULT_SIZE);

        if (ResultOffset == 0u && ResultWords == 0u) {
            g_Scaler.ResultsOffset = PROCESSOR_RESULTS;
            g_Scaler.ResultWords = PROCESSOR_RESULT_WORDS;
        } else if (ResultWords < RESULT_WORDS || ResultWords > PROCESSOR_DATA_BYTES / 4u ||
                   (ResultOffset & 3u) != 0u || ResultOffset < 0x40u ||
                   ResultOffset > PROCESSOR_DATA_BYTES - ResultWords * 4u ||
                   PROCESSOR_DATA + PROCESSOR_DATA_BYTES > g_Scaler.Profile->Bytes[ScalerWindowProcessor]) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            g_Scaler.ResultsOffset = PROCESSOR_DATA + ResultOffset;
            g_Scaler.ResultWords = ResultWords;
        }
    }
    g_Scaler.JobWrite = QueueRead(QUEUE_JOB_WRITE);
    g_Scaler.ResultRead = QueueRead(QUEUE_RESULT_READ);
    g_Scaler.Number = 0u;
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------- engine */

/* After sleep, or a restart of the power domain, these may have lost what the start-up code wrote. */
static NTSTATUS WindowSet(void)
{
    const PUCHAR Dart = g_Scaler.Block.Dart;
    uint32_t Found[3], i;

    for (i = 0u; i < 3u; i++) {
        Found[i] = CodecRead(Dart, DART_WINDOW(i));
        if (Found[i] != g_Window[i]) {
            CodecWrite(Dart, DART_WINDOW(i), g_Window[i]);
        }
    }
    ExAcquireFastMutex(&g_Scaler.Lock);
    RtlCopyMemory(g_Scaler.Info.Window, Found, sizeof(Found));
    ExReleaseFastMutex(&g_Scaler.Lock);
    for (i = 0u; i < 3u; i++) {
        if (CodecRead(Dart, DART_WINDOW(i)) != g_Window[i]) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    return STATUS_SUCCESS;
}

/* Without the processor nothing in the block works on its own any more. */
static NTSTATUS DomainsOff(void)
{
    const NTSTATUS Processor = CodecPowerSetSecond(&g_Scaler.Block, APPLE_PMGR_PS_PWRGATE);
    NTSTATUS Status;

    if (g_Scaler.On) {
        CodecDartStop(&g_Scaler.Block, CodecStreamMask(&g_Scaler.Stream));
    }
    Status = CodecPowerSet(&g_Scaler.Block, APPLE_PMGR_PS_PWRGATE);
    g_Scaler.OffSince = KeQueryPerformanceCounter(NULL).QuadPart;
    return NT_SUCCESS(Processor) ? Status : Processor;
}

static NTSTATUS DomainsOn(void)
{
    const LONGLONG Delta = KeQueryPerformanceCounter(NULL).QuadPart - g_Scaler.OffSince;
    const LONGLONG MinTicks = (SCALER_OFF_MICROSECONDS * g_Scaler.Clock.Frequency + 999999ll) / 1000000ll;
    NTSTATUS Status;

    if (Delta < MinTicks) {
        CodecSleep(SCALER_OFF_MICROSECONDS);
    }
    Status = CodecPowerSet(&g_Scaler.Block, APPLE_PMGR_PS_ACTIVE);
    if (NT_SUCCESS(Status)) {
        Status = CodecPowerSetSecond(&g_Scaler.Block, APPLE_PMGR_PS_ACTIVE);
    }
    return Status;
}

static void EngineOff(BOOLEAN Hung)
{
    NTSTATUS Status;

    if (Hung) {
        CodecStreamCut(&g_Scaler.Stream);
    }
    Status = DomainsOff();
    g_Scaler.On = FALSE;
    if (!NT_SUCCESS(Status)) {
        ExAcquireFastMutex(&g_Scaler.Lock);
        g_Scaler.Broken = TRUE;
        ExReleaseFastMutex(&g_Scaler.Lock);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "AppleScaler: the engine does not go off\n");
    }
}

static NTSTATUS EngineOn(void)
{
    const uint32_t Mask = CodecStreamMask(&g_Scaler.Stream);
    LARGE_INTEGER Begin;
    NTSTATUS Status;

    if (g_Scaler.On) {
        return STATUS_SUCCESS;
    }
    Begin = KeQueryPerformanceCounter(NULL);
    Status = DomainsOn();
    if (!NT_SUCCESS(Status)) {
        EngineOff(FALSE);                               /* no register may be touched */
        return Status;
    }
    g_Scaler.On = TRUE;
    Status = CodecDartStart(&g_Scaler.Block, Mask);
    if (NT_SUCCESS(Status)) {
        Status = WindowSet();
    }
    if (NT_SUCCESS(Status)) {
        CodecStreamLoad(&g_Scaler.Stream);
        CodecDartEnable(&g_Scaler.Block, Mask);
        Status = CodecMemoryGrow(&g_Scaler.Work, SCALER_WORK_BYTES);
    }
    if (NT_SUCCESS(Status)) {
        Status = ProcessorStart();
    }
    if (!NT_SUCCESS(Status)) {
        EngineOff(TRUE);
        return Status;
    }
    ExAcquireFastMutex(&g_Scaler.Lock);
    g_Scaler.Info.Started++;
    g_Scaler.Info.StartMicroseconds = (uint32_t)((KeQueryPerformanceCounter(NULL).QuadPart - Begin.QuadPart) *
                                                 1000000ll / g_Scaler.Clock.Frequency);
    ExReleaseFastMutex(&g_Scaler.Lock);
    return STATUS_SUCCESS;
}

/* Runs the job whose blocks are in the work memory. After a failure the engine must go off. */
static NTSTATUS EngineRun(SCALER_REPLY *Reply)
{
    uint32_t Record[SCALER_RECORD_WORDS], Result[RESULT_WORDS], State[3], Written, Elapsed, Fault, i;
    volatile uint32_t *Ring = (volatile uint32_t *)(g_Scaler.Work.Address + SCALER_RING);
    BOOLEAN Done;

    (void)MailDrain();
    ScalerRecord(Record, SCALER_IMAGE, g_Scaler.Number);
    for (i = 0u; i < SCALER_RECORD_WORDS; i++) {
        Ring[((g_Scaler.JobWrite & 0x7fffffffu) + i) % SCALER_RING_WORDS] = Record[i];
    }
    CodecMemorySync(&g_Scaler.Work, SCALER_RING, SCALER_RING_WORDS * 4u);
    g_Scaler.JobWrite = ScalerAdvance(g_Scaler.JobWrite, SCALER_RECORD_WORDS, SCALER_RING_WORDS);

    CodecClockStart(&g_Scaler.Clock);
    QueueWrite(QUEUE_TIME, (uint32_t)KeQueryPerformanceCounter(NULL).QuadPart);
    QueueWrite(QUEUE_JOB_WRITE, g_Scaler.JobWrite);
    Write(ScalerWindowProcessor, PROCESSOR_NOTICE, PROCESSOR_NOTICE_BIT);
    Write(ScalerWindowProcessor, PROCESSOR_NOTICE_MASK, 1u);
    Write(ScalerWindowProcessor, PROCESSOR_NOTICE_MASK, PROCESSOR_NOTICE_BIT);
    for (;;) {
        Written = QueueRead(QUEUE_RESULT_WRITE);
        Done = Written != g_Scaler.ResultRead;
        Elapsed = CodecClockRead(&g_Scaler.Clock);
        if (Done || Elapsed > SCALER_RUN_MICROSECONDS) {
            break;
        }
        CodecClockPause(&g_Scaler.Clock);
    }
    Reply->EngineMicroseconds = Elapsed;

    RtlZeroMemory(Result, sizeof(Result));
    if (Done) {
        for (i = 0u; i < RESULT_WORDS; i++) {
            Result[i] = Read(ScalerWindowProcessor, g_Scaler.ResultsOffset +
                             4u * (((g_Scaler.ResultRead & 0x7fffffffu) + i) % g_Scaler.ResultWords));
        }
        g_Scaler.ResultRead = ScalerAdvance(g_Scaler.ResultRead, RESULT_WORDS, g_Scaler.ResultWords);
        QueueWrite(QUEUE_RESULT_READ, g_Scaler.ResultRead);
    }
    Fault = CodecStreamFault(&g_Scaler.Stream);
    if (Done && Fault == 0u && Result[0] == RESULT_DONE && Result[1] >> 8 == g_Scaler.Number &&
        Result[2] == RESULT_GOOD) {
        return STATUS_SUCCESS;
    }

    State[0] = QueueRead(QUEUE_JOB_READ);
    State[1] = Written;
    State[2] = Read(ScalerWindowProcessor, PROCESSOR_MOOD);
    ExAcquireFastMutex(&g_Scaler.Lock);
    if (!Done) {
        g_Scaler.Info.TimedOut++;
    }
    RtlCopyMemory(g_Scaler.Info.LastStatus, Result, sizeof(g_Scaler.Info.LastStatus));
    RtlCopyMemory(g_Scaler.Info.LastState, State, sizeof(State));
    g_Scaler.Info.LastDartError = Fault;
    ExReleaseFastMutex(&g_Scaler.Lock);
    return Done ? STATUS_DEVICE_DATA_ERROR : STATUS_IO_TIMEOUT;
}

/* With the engine in hand the thread cannot be suspended, or a frozen program would keep it. */
static BOOLEAN EngineTryTake(void)
{
    BOOLEAN Taken;

    ExAcquireFastMutex(&g_Scaler.Lock);
    Taken = g_Scaler.HardwarePrepared && !g_Scaler.Busy;
    if (Taken) {
        g_Scaler.Busy = TRUE;
        KeEnterCriticalRegion();                        /* until EngineGive */
    }
    ExReleaseFastMutex(&g_Scaler.Lock);
    return Taken;
}

static void EngineGive(void)
{
    for (;;) {
        BOOLEAN TurnOff;

        ExAcquireFastMutex(&g_Scaler.Lock);
        TurnOff = g_Scaler.HardwarePrepared && (g_Scaler.DisplayOff || g_Scaler.Suspended) && g_Scaler.On;
        if (!TurnOff) {
            g_Scaler.Busy = FALSE;
        }
        ExReleaseFastMutex(&g_Scaler.Lock);
        if (!TurnOff) {
            KeSetEvent(&g_Scaler.Freed, IO_NO_INCREMENT, FALSE);
            KeLeaveCriticalRegion();
            return;
        }
        EngineOff(FALSE);
    }
}

static NTSTATUS EngineTake(void)
{
    const ULONGLONG Deadline = KeQueryInterruptTime() + 10000000ull * SCALER_WAIT_SECONDS;

    for (;;) {
        NTSTATUS Status = STATUS_SUCCESS;
        LARGE_INTEGER Limit;
        ULONGLONG Now;

        ExAcquireFastMutex(&g_Scaler.Lock);
        if (!g_Scaler.HardwarePrepared || g_Scaler.Suspended) {
            Status = STATUS_DEVICE_NOT_READY;
        } else if (g_Scaler.Broken) {
            Status = STATUS_DEVICE_HARDWARE_ERROR;
        } else if (!g_Scaler.Busy) {
            g_Scaler.Busy = TRUE;
            KeEnterCriticalRegion();                    /* until EngineGive */
            ExReleaseFastMutex(&g_Scaler.Lock);
            return STATUS_SUCCESS;
        }
        ExReleaseFastMutex(&g_Scaler.Lock);

        if (!NT_SUCCESS(Status)) {
            KeSetEvent(&g_Scaler.Freed, IO_NO_INCREMENT, FALSE);        /* the same answer for the next one */
            return Status;
        }
        Now = KeQueryInterruptTime();
        if (Now >= Deadline) {
            return STATUS_DEVICE_BUSY;
        }
        Limit.QuadPart = -(LONGLONG)(Deadline - Now);
        Status = KeWaitForSingleObject(&g_Scaler.Freed, UserRequest, UserMode, FALSE, &Limit);
        if (Status == STATUS_TIMEOUT) {
            return STATUS_DEVICE_BUSY;
        }
        if (Status != STATUS_SUCCESS) {
            return STATUS_CANCELLED;                    /* the program is going away */
        }
    }
}

/* ---------------------------------------------------------------- jobs */

static NTSTATUS FromCore(SCALER_RESULT Result)
{
    switch (Result) {
    case ScalerOk: return STATUS_SUCCESS;
    case ScalerNotSupported: return STATUS_NOT_SUPPORTED;
    default: return STATUS_INVALID_PARAMETER;
    }
}

static BOOLEAN PlanesFit(const SCALER_PICTURE *Picture, const SCALER_SURFACE *Surface)
{
    uint32_t i;

    for (i = 0u; i < 2u; i++) {
        if (i < Surface->Planes ? Picture->Stride[i] < Surface->RowBytes[i]
                                : (Picture->Stride[i] != 0u || Picture->Plane[i] != 0ull)) {
            return FALSE;
        }
    }
    return Picture->Reserved == 0u;
}

static NTSTATUS Run(const SCALER_REQUEST *Request, const SCALER_JOB *Job, const SCALER_SURFACE *Source,
                    const SCALER_SURFACE *Target, uint64_t Owner, SCALER_REPLY *Reply)
{
    uint32_t *Image = (uint32_t *)(g_Scaler.Work.Address + SCALER_IMAGE);
    SCALER_PLACES Places;
    uint32_t LineBytes, i;
    NTSTATUS Status = FromCore(ScalerBuild(Job, Image, &LineBytes));

    if (NT_SUCCESS(Status)) {
        Status = CodecMemoryGrow(&g_Scaler.Lines, LineBytes);
    }
    if (NT_SUCCESS(Status)) {
        Status = CodecMemoryGrow(&g_Scaler.Source, Source->Bytes);
    }
    if (NT_SUCCESS(Status)) {
        Status = CodecMemoryPrepare(&g_Scaler.Target, Target->Bytes, Owner);
    }
    for (i = 0u; NT_SUCCESS(Status) && i < Source->Planes; i++) {
        Status = CodecFromProgram(g_Scaler.Source.Address + Source->Offset[i], Source->Stride[i],
                                  Request->Source.Plane[i], Request->Source.Stride[i], Source->RowBytes[i],
                                  Source->Rows[i]);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    CodecMemorySync(&g_Scaler.Source, 0u, Source->Bytes);

    g_Scaler.Number = (g_Scaler.Number + 1u) & SCALER_NUMBER_MASK;
    if (g_Scaler.Number == 0u) {
        g_Scaler.Number = 1u;
    }
    RtlZeroMemory(&Places, sizeof(Places));
    Places.Lines = g_Scaler.Lines.Device;
    Places.Number = g_Scaler.Number;
    for (i = 0u; i < 2u; i++) {
        Places.Source[i] = i < Source->Planes ? g_Scaler.Source.Device + Source->Offset[i] : 0ull;
        Places.Target[i] = i < Target->Planes ? g_Scaler.Target.Device + Target->Offset[i] : 0ull;
    }
    ScalerPlace(Image, &Places);
    CodecMemorySync(&g_Scaler.Work, SCALER_IMAGE, SCALER_IMAGE_BYTES);
    Status = EngineRun(Reply);
    if (!NT_SUCCESS(Status)) {
        EngineOff(TRUE);
        return Status;
    }

    CodecMemorySync(&g_Scaler.Target, 0u, Target->Bytes);
    for (i = 0u; NT_SUCCESS(Status) && i < Target->Planes; i++) {
        Status = CodecToProgram(Request->Target.Plane[i], Request->Target.Stride[i],
                                g_Scaler.Target.Address + Target->Offset[i], Target->Stride[i], Target->RowBytes[i],
                                Target->Rows[i]);
    }
    return Status;
}

static NTSTATUS Job(const SCALER_REQUEST *Request, uint64_t Owner, SCALER_REPLY *Reply)
{
    SCALER_SURFACE Source, Target;
    SCALER_JOB Job;
    NTSTATUS Status;

    if (Request->Abi != APPLE_SCALER_ABI) {
        return STATUS_REVISION_MISMATCH;
    }
    RtlZeroMemory(&Job, sizeof(Job));
    Job.Source.Format = Request->Source.Format;
    Job.Source.Width = Request->Source.Width;
    Job.Source.Height = Request->Source.Height;
    Job.Target.Format = Request->Target.Format;
    Job.Target.Width = Request->Target.Width;
    Job.Target.Height = Request->Target.Height;
    Job.Flags = Request->Flags;
    Job.Turns = Request->Turns;
    Job.Matrix = Request->Matrix;
    Status = FromCore(ScalerCheck(&Job));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    (void)ScalerSurface(&Job.Source, &Source);
    (void)ScalerSurface(&Job.Target, &Target);
    if (!PlanesFit(&Request->Source, &Source) || !PlanesFit(&Request->Target, &Target)) {
        return STATUS_INVALID_PARAMETER;
    }

    Status = EngineTake();
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = EngineOn();
    if (NT_SUCCESS(Status)) {
        Status = Run(Request, &Job, &Source, &Target, Owner, Reply);
    }
    EngineGive();

    ExAcquireFastMutex(&g_Scaler.Lock);
    if (NT_SUCCESS(Status)) {
        g_Scaler.Info.Done++;
    } else {
        g_Scaler.Info.Failed++;
    }
    ExReleaseFastMutex(&g_Scaler.Lock);
    return Status;
}

/* ----------------------------------------------------- KMDF file / IOCTL */

static VOID
ScalerEvtDeviceFileCreate(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request, _In_ WDFFILEOBJECT FileObject)
{
    UNREFERENCED_PARAMETER(Device);
    if (FileObject != NULL) {
        ScalerGetFileCtx(FileObject)->Owner = (uint64_t)InterlockedIncrement64(&g_Scaler.Handles);
    }
    InterlockedIncrement(&g_Scaler.Open);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/* The last program turns the engine off and gives the buffers back to Windows. */
static VOID
ScalerEvtFileClose(_In_ WDFFILEOBJECT FileObject)
{
    UNREFERENCED_PARAMETER(FileObject);
    if (InterlockedDecrement(&g_Scaler.Open) == 0) {
        if (ExAcquireRundownProtection(&g_Scaler.HwRundown)) {
            if (EngineTryTake()) {
                if (g_Scaler.On) {
                    EngineOff(FALSE);
                }
                if (!g_Scaler.Broken) {
                    CodecMemoryFree(&g_Scaler.Work, FALSE);
                    CodecMemoryFree(&g_Scaler.Lines, FALSE);
                    CodecMemoryFree(&g_Scaler.Source, FALSE);
                    CodecMemoryFree(&g_Scaler.Target, FALSE);
                }
                EngineGive();
            }
            ExReleaseRundownProtection(&g_Scaler.HwRundown);
        }
    }
}

static VOID
ScalerEvtIoInCallerContext(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS Params;
    ULONG Code;
    PVOID InBuf = NULL, OutBuf = NULL;
    size_t InLen = 0u, OutLen = 0u;
    WDFFILEOBJECT FileObject;
    uint64_t Owner;
    SCALER_REQUEST ScalerReq;
    SCALER_REPLY Reply;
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
    if (Code != IOCTL_SCALER_RUN) {
        Status = WdfDeviceEnqueueRequest(Device, Request);
        if (!NT_SUCCESS(Status)) {
            WdfRequestComplete(Request, Status);
        }
        return;
    }

    if (Params.Parameters.DeviceIoControl.InputBufferLength != sizeof(ScalerReq) ||
        Params.Parameters.DeviceIoControl.OutputBufferLength < sizeof(Reply)) {
        WdfRequestCompleteWithInformation(Request, STATUS_INFO_LENGTH_MISMATCH, 0u);
        return;
    }
    if (WdfRequestGetRequestorMode(Request) != UserMode) {
        WdfRequestCompleteWithInformation(Request, STATUS_ACCESS_DENIED, 0u);
        return;
    }
    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(ScalerReq), &InBuf, &InLen)) ||
        !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(Reply), &OutBuf, &OutLen))) {
        WdfRequestCompleteWithInformation(Request, STATUS_INFO_LENGTH_MISMATCH, 0u);
        return;
    }

    if (!ExAcquireRundownProtection(&g_Scaler.HwRundown)) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0u);
        return;
    }

    FileObject = WdfRequestGetFileObject(Request);
    Owner = FileObject != NULL ? ScalerGetFileCtx(FileObject)->Owner : 0ull;
    ScalerReq = *(const SCALER_REQUEST *)InBuf;
    RtlZeroMemory(&Reply, sizeof(Reply));

    Status = Job(&ScalerReq, Owner, &Reply);
    ExReleaseRundownProtection(&g_Scaler.HwRundown);

    if (!NT_SUCCESS(Status)) {
        WdfRequestCompleteWithInformation(Request, Status, 0u);
        return;
    }
    *(SCALER_REPLY *)OutBuf = Reply;
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(Reply));
}

static VOID
ScalerEvtIoDeviceControl(_In_ WDFQUEUE Queue,
                         _In_ WDFREQUEST Request,
                         _In_ size_t OutputBufferLength,
                         _In_ size_t InputBufferLength,
                         _In_ ULONG IoControlCode)
{
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR Bytes = 0u;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (!ExAcquireRundownProtection(&g_Scaler.HwRundown)) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0u);
        return;
    }

    if (IoControlCode == IOCTL_SCALER_INFO) {
        PVOID OutBuf = NULL;

        if (OutputBufferLength < sizeof(SCALER_INFO) ||
            !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(SCALER_INFO), &OutBuf, NULL))) {
            Status = STATUS_BUFFER_TOO_SMALL;
        } else {
            SCALER_INFO *Info = (SCALER_INFO *)OutBuf;

            ExAcquireFastMutex(&g_Scaler.Lock);
            *Info = g_Scaler.Info;
            Info->Ready = (g_Scaler.HardwarePrepared && !g_Scaler.Broken) ? 1u : 0u;
            ExReleaseFastMutex(&g_Scaler.Lock);
            Status = STATUS_SUCCESS;
            Bytes = sizeof(*Info);
        }
    }

    ExReleaseRundownProtection(&g_Scaler.HwRundown);
    WdfRequestCompleteWithInformation(Request, Status, Bytes);
}

/* ------------------------------------------- S0ix display & lifecycle */

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kConsoleDisplayStateGuid = {
    0x6fe69556u, 0x704au, 0x47a0u,
    { 0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u }
};

/* Modern Standby (S0ix): power off MSR + MSR_ASE_CORE on display off even while handles stay open. */
static NTSTATUS DisplayStateChanged(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    BOOLEAN Off, Taken = FALSE;

    UNREFERENCED_PARAMETER(Context);
    if (SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG) ||
        !RtlEqualMemory(SettingGuid, &kConsoleDisplayStateGuid, sizeof(GUID))) {
        return STATUS_SUCCESS;
    }
    if (!ExAcquireRundownProtection(&g_Scaler.HwRundown)) {
        return STATUS_SUCCESS;
    }
    Off = *(const ULONG *)Value == 0u;
    ExAcquireFastMutex(&g_Scaler.Lock);
    g_Scaler.DisplayOff = Off;
    if (Off && g_Scaler.HardwarePrepared && !g_Scaler.Busy) {
        g_Scaler.Busy = TRUE;
        KeEnterCriticalRegion();
        Taken = TRUE;
    }
    ExReleaseFastMutex(&g_Scaler.Lock);
    if (Taken) {
        if (g_Scaler.On) {
            EngineOff(FALSE);
        }
        EngineGive();
    }
    ExReleaseRundownProtection(&g_Scaler.HwRundown);
    return STATUS_SUCCESS;
}

static NTSTATUS EngineFind(void)
{
    static const char *const kEngNames[] = { "scaler0", "scaler" };
    static const char *const kDartNames[] = { "dart-scaler0", "dart-scaler" };
    CODEC_TREE_NODE Node;
    NTSTATUS Status;
    uint32_t i;

    Status = CodecPlaceFindFirst(kEngNames, ARRAYSIZE(kEngNames),
                                 kDartNames, ARRAYSIZE(kDartNames),
                                 &Node, &g_Scaler.Place, &g_Scaler.ChipId);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    g_Scaler.Profile = FindProfileByHardwareVersion(Node.HardwareVersion);
    if (g_Scaler.Profile == NULL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleScaler: chip=0x%04x unsupported hardware-version %u (compatible '%s', DART %s); failing closed\n",
                   g_Scaler.ChipId, Node.HardwareVersion, Node.Compatible,
                   apple_dart_gen_name((enum apple_dart_gen)g_Scaler.Place.DartGen));
        return STATUS_NOT_SUPPORTED;
    }

    if (g_Scaler.Place.SecondPower == 0ull) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (i = 0u; i < ScalerWindows; i++) {
        g_Scaler.Address[i] = CodecTreeWindow(&Node, g_Scaler.Profile->Window[i], g_Scaler.Profile->Bytes[i]);
        if (g_Scaler.Address[i] == 0ull) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    return STATUS_SUCCESS;
}

/* Is this the engine we know, and does its processor have a program? */
static NTSTATUS EngineCreate(void)
{
    NTSTATUS Status;
    uint32_t i;

    if (!g_Scaler.Block.DartInfo.four_level || g_Scaler.Block.DartInfo.va_width < 41u) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleScaler: chip=0x%04x DART (four_level=%u va=%u) does not support 4-level 1 TiB window; failing closed\n",
                   g_Scaler.ChipId, g_Scaler.Block.DartInfo.four_level ? 1u : 0u,
                   g_Scaler.Block.DartInfo.va_width);
        return STATUS_NOT_SUPPORTED;
    }

    for (i = 0u; i < ScalerWindows; i++) {
        g_Scaler.Registers[i] = CodecMap(g_Scaler.Address[i], g_Scaler.Profile->Bytes[i]);
        if (g_Scaler.Registers[i] == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    Status = CodecPowerSetSecond(&g_Scaler.Block, APPLE_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    g_Scaler.Info.EngineId = Read(ScalerWindowEngine, ENGINE_ID);
    if (g_Scaler.Info.EngineId != g_Scaler.Profile->EngineId) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                   "AppleScaler: chip=0x%04x EngineId=0x%08x expected 0x%08x\n",
                   g_Scaler.ChipId, g_Scaler.Info.EngineId, g_Scaler.Profile->EngineId);
        return STATUS_NOT_SUPPORTED;
    }
    if (!HasProgram()) {
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    g_Scaler.Work.Stream = &g_Scaler.Stream;
    g_Scaler.Work.Device = SCALER_WORK_ADDRESS;
    g_Scaler.Lines.Stream = &g_Scaler.Stream;
    g_Scaler.Lines.Device = SCALER_LINE_ADDRESS;
    g_Scaler.Source.Stream = &g_Scaler.Stream;
    g_Scaler.Source.Device = SCALER_SOURCE_ADDRESS;
    g_Scaler.Target.Stream = &g_Scaler.Stream;
    g_Scaler.Target.Device = SCALER_TARGET_ADDRESS;
    g_Scaler.Stream.Also = 1u << 1;                     /* stream 0 reads pictures, stream 1 does the rest */
    return CodecStreamCreate(&g_Scaler.Stream, &g_Scaler.Block, 0u);
}

/* Power is off, or never came on, and no job can start any more. */
static void DestroyHardware(void)
{
    uint32_t i;

    if (!g_Scaler.Broken) {                             /* else it may still write: its memory is lost */
        CodecMemoryDestroy(&g_Scaler.Work);
        CodecMemoryDestroy(&g_Scaler.Lines);
        CodecMemoryDestroy(&g_Scaler.Source);
        CodecMemoryDestroy(&g_Scaler.Target);
        CodecStreamDestroy(&g_Scaler.Stream);
    }
    CodecClockDelete(&g_Scaler.Clock);
    for (i = 0u; i < ScalerWindows; i++) {
        if (g_Scaler.Registers[i] != NULL && g_Scaler.Profile != NULL) {
            MmUnmapIoSpace(g_Scaler.Registers[i], g_Scaler.Profile->Bytes[i]);
            g_Scaler.Registers[i] = NULL;
        }
        g_Scaler.Address[i] = 0ull;
    }
    CodecBlockClose(&g_Scaler.Block);
    g_Scaler.Profile = NULL;
    g_Scaler.On = FALSE;
}

static NTSTATUS
ScalerEvtDevicePrepareHardware(_In_ WDFDEVICE Device,
                               _In_ WDFCMRESLIST ResourcesRaw,
                               _In_ WDFCMRESLIST ResourcesTranslated)
{
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetDeviceObject(Device));
    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetPhysicalDevice(Device));

    g_Scaler.Profile = NULL;
    g_Scaler.ChipId = 0u;
    RtlZeroMemory(&g_Scaler.Place, sizeof(g_Scaler.Place));
    RtlZeroMemory(&g_Scaler.Block, sizeof(g_Scaler.Block));
    RtlZeroMemory(&g_Scaler.Stream, sizeof(g_Scaler.Stream));
    RtlZeroMemory(&g_Scaler.Clock, sizeof(g_Scaler.Clock));
    RtlZeroMemory(&g_Scaler.Work, sizeof(g_Scaler.Work));
    RtlZeroMemory(&g_Scaler.Lines, sizeof(g_Scaler.Lines));
    RtlZeroMemory(&g_Scaler.Source, sizeof(g_Scaler.Source));
    RtlZeroMemory(&g_Scaler.Target, sizeof(g_Scaler.Target));
    RtlZeroMemory(g_Scaler.Address, sizeof(g_Scaler.Address));
    RtlZeroMemory(g_Scaler.Registers, sizeof(g_Scaler.Registers));
    RtlZeroMemory(&g_Scaler.Info, sizeof(g_Scaler.Info));
    g_Scaler.On = FALSE;
    g_Scaler.OffSince = 0ll;
    g_Scaler.Busy = FALSE;
    g_Scaler.DisplayOff = FALSE;
    g_Scaler.Broken = FALSE;

    Status = CodecClockCreate(&g_Scaler.Clock);
    if (NT_SUCCESS(Status)) {
        Status = EngineFind();
    }
    if (NT_SUCCESS(Status)) {
        Status = CodecBlockOpen(&g_Scaler.Block, &g_Scaler.Place, 2u);
        if (NT_SUCCESS(Status)) {
            Status = EngineCreate();
            if (!NT_SUCCESS(DomainsOff()) && NT_SUCCESS(Status)) {
                Status = STATUS_DEVICE_POWER_FAILURE;
            }
        }
    }
    if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleScaler: PrepareHardware failed %08x (chip=0x%04x engine=%08x DART %s v%x)\n",
                   (unsigned)Status, g_Scaler.ChipId, g_Scaler.Info.EngineId,
                   apple_dart_gen_name((enum apple_dart_gen)g_Scaler.Place.DartGen),
                   g_Scaler.Block.DartVersion);
        DestroyHardware();
        return Status;
    }

    g_Scaler.Info.Abi = APPLE_SCALER_ABI;
    g_Scaler.Info.DartVersion = g_Scaler.Block.DartVersion;

    ExAcquireFastMutex(&g_Scaler.Lock);
    g_Scaler.HardwarePrepared = TRUE;
    g_Scaler.Suspended = FALSE;
    ExReleaseFastMutex(&g_Scaler.Lock);

    ExReInitializeRundownProtection(&g_Scaler.HwRundown);
    g_Scaler.RundownActive = TRUE;

    {
        NTSTATUS DisplayStatus = PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(Device), &kConsoleDisplayStateGuid,
            DisplayStateChanged, NULL, &g_Scaler.DisplayPower);
        if (!NT_SUCCESS(DisplayStatus)) {
            g_Scaler.DisplayPower = NULL;
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                       "AppleScaler: display state callback failed: %08x\n", (unsigned)DisplayStatus);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
ScalerEvtDeviceD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    ExAcquireFastMutex(&g_Scaler.Lock);
    g_Scaler.Suspended = FALSE;
    ExReleaseFastMutex(&g_Scaler.Lock);
    KeSetEvent(&g_Scaler.Freed, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS
ScalerEvtDeviceD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    LARGE_INTEGER Freq, Start;
    LONGLONG Limit;

    BOOLEAN Prepared;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(TargetState);

    ExAcquireFastMutex(&g_Scaler.Lock);
    g_Scaler.Suspended = TRUE;
    Prepared = g_Scaler.HardwarePrepared;
    ExReleaseFastMutex(&g_Scaler.Lock);
    KeSetEvent(&g_Scaler.Freed, IO_NO_INCREMENT, FALSE);

    if (!Prepared) {
        return STATUS_SUCCESS;
    }

    Start = KeQueryPerformanceCounter(&Freq);
    Limit = Freq.QuadPart * SCALER_WAIT_SECONDS;
    for (;;) {
        if (EngineTryTake()) {
            if (g_Scaler.On) {
                EngineOff(FALSE);
            }
            EngineGive();
            return STATUS_SUCCESS;
        }
        if ((KeQueryPerformanceCounter(NULL).QuadPart - Start.QuadPart) >= Limit) {
            return STATUS_SUCCESS;
        }
        CodecSleep(1000u);
    }
}

static NTSTATUS
ScalerEvtDeviceReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    ExAcquireFastMutex(&g_Scaler.Lock);
    g_Scaler.HardwarePrepared = FALSE;
    g_Scaler.Suspended = TRUE;
    ExReleaseFastMutex(&g_Scaler.Lock);
    KeSetEvent(&g_Scaler.Freed, IO_NO_INCREMENT, FALSE);

    if (g_Scaler.DisplayPower != NULL) {
        (void)PoUnregisterPowerSettingCallback(g_Scaler.DisplayPower);
        g_Scaler.DisplayPower = NULL;
    }

    if (g_Scaler.RundownActive) {
        ExWaitForRundownProtectionRelease(&g_Scaler.HwRundown);
        g_Scaler.RundownActive = FALSE;
    }

    if (g_Scaler.On) {
        EngineOff(FALSE);
    }
    DestroyHardware();
    return STATUS_SUCCESS;
}

static VOID
ScalerEvtDeviceCleanup(_In_ WDFOBJECT Object)
{
    if (g_Scaler.WdfDevice == (WDFDEVICE)Object) {
        g_Scaler.WdfDevice = NULL;
    }
}

static NTSTATUS
ScalerEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    static const GUID ClassGuid = {
        0x0e2f4c51, 0x9a3d, 0x4f7e, { 0xb1, 0x46, 0x2c, 0x7a, 0x58, 0xd3, 0x91, 0x0b }
    };
    DECLARE_CONST_UNICODE_STRING(DevName, APPLE_SCALER_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(SymLink, APPLE_SCALER_LINK_NAME);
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

    if (g_Scaler.WdfDevice != NULL) {
        return STATUS_DEVICE_ALREADY_ATTACHED;
    }

    Status = WdfDeviceInitAssignName(DeviceInit, &DevName);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_APPLE_SCALER);
    WdfDeviceInitSetDeviceClass(DeviceInit, &ClassGuid);
    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, FALSE);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    Status = WdfDeviceInitAssignSDDLString(DeviceInit, &Sddl);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
    PnpCallbacks.EvtDevicePrepareHardware = ScalerEvtDevicePrepareHardware;
    PnpCallbacks.EvtDeviceReleaseHardware = ScalerEvtDeviceReleaseHardware;
    PnpCallbacks.EvtDeviceD0Entry = ScalerEvtDeviceD0Entry;
    PnpCallbacks.EvtDeviceD0Exit = ScalerEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

    WDF_FILEOBJECT_CONFIG_INIT(&FileCfg, ScalerEvtDeviceFileCreate, ScalerEvtFileClose, WDF_NO_EVENT_CALLBACK);
    FileCfg.FileObjectClass = WdfFileObjectWdfCanUseFsContext2;
    FileCfg.AutoForwardCleanupClose = WdfFalse;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&FileAttrs, SCALER_FILE_CTX);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &FileCfg, &FileAttrs);

    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, ScalerEvtIoInCallerContext);

    WDF_OBJECT_ATTRIBUTES_INIT(&DevAttrs);
    DevAttrs.EvtCleanupCallback = ScalerEvtDeviceCleanup;

    Status = WdfDeviceCreate(&DeviceInit, &DevAttrs, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    g_Scaler.WdfDevice = Device;
    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetDeviceObject(Device));
    CodecApplyLpacDeviceDacl(WdfDeviceWdmGetPhysicalDevice(Device));

    Status = WdfDeviceCreateSymbolicLink(Device, &SymLink);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueCfg, WdfIoQueueDispatchParallel);
    QueueCfg.PowerManaged = WdfTrue;
    QueueCfg.EvtIoDeviceControl = ScalerEvtIoDeviceControl;

    WDF_OBJECT_ATTRIBUTES_INIT(&QueueAttrs);
    QueueAttrs.ExecutionLevel = WdfExecutionLevelPassive;

    return WdfIoQueueCreate(Device, &QueueCfg, &QueueAttrs, WDF_NO_HANDLE);
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    RtlZeroMemory(&g_Scaler, sizeof(g_Scaler));
    ExInitializeFastMutex(&g_Scaler.Lock);
    KeInitializeEvent(&g_Scaler.Freed, SynchronizationEvent, FALSE);
    ExInitializeRundownProtection(&g_Scaler.HwRundown);
    ExWaitForRundownProtectionRelease(&g_Scaler.HwRundown);

    WDF_DRIVER_CONFIG_INIT(&Config, ScalerEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE);
}
