/* SPDX-License-Identifier: MIT */
/*
 * scaler-test.exe - end-to-end test of AppleScaler.sys.
 *
 *   scaler-test.exe info
 *   scaler-test.exe all [LOG]
 *   scaler-test.exe watch SECONDS [LOG]     one job every half second, for instance while the Mac sleeps
 *
 * The jobs and their pictures come from scaler-cases.h, the sums of the right
 * results from scaler-sums.h. What it looks for: wrong pixels, writes outside
 * the program's picture, bad requests that get through, mixed-up pictures with
 * many threads, an engine that does not come back after it was off, and
 * programs that freeze or die in a job. The exit code is the number of failed
 * checks.
 */

#include "../AppleScalerClient.h"

#include "../../AppleCodecCommon/tools/codec-test.h"

#include "scaler-cases.h"
#include "scaler-sums.h"

#define FIRST_CASE 0u           /* run after every trouble */

typedef struct _PICTURE {
    SCALER_PICTURE Request;
    SCALER_SURFACE Surface;
    uint8_t *Memory;
    size_t Bytes;
} PICTURE;

/* Gap: extra bytes at the end of every row. */
static int PictureCreate(PICTURE *p, const SCALER_SIDE *Side, uint32_t Gap)
{
    uint64_t Offset[2] = { 0, 0 };
    uint32_t i;

    memset(p, 0, sizeof(*p));
    if (ScalerSurface(Side, &p->Surface) != ScalerOk) {
        return 0;
    }
    p->Request.Width = Side->Width;
    p->Request.Height = Side->Height;
    p->Request.Format = Side->Format;
    for (i = 0; i < p->Surface.Planes; i++) {
        p->Request.Stride[i] = p->Surface.RowBytes[i] + Gap;
        Offset[i] = p->Bytes;
        p->Bytes += (size_t)p->Request.Stride[i] * p->Surface.Rows[i];
    }
    p->Memory = (uint8_t *)malloc(p->Bytes + GUARD);
    if (p->Memory == NULL) {
        return 0;
    }
    memset(p->Memory, 0xa5, p->Bytes + GUARD);
    for (i = 0; i < p->Surface.Planes; i++) {
        p->Request.Plane[i] = (uint64_t)(ULONG_PTR)(p->Memory + Offset[i]);
    }
    return 1;
}

static uint8_t *PlaneOf(const PICTURE *p, uint32_t i)
{
    return (uint8_t *)(ULONG_PTR)p->Request.Plane[i];
}

static void PictureFill(PICTURE *p)
{
    uint32_t i;

    for (i = 0; i < p->Surface.Planes; i++) {
        FillPlane(PlaneOf(p, i), p->Request.Stride[i], p->Request.Format, i, p->Surface.RowBytes[i],
                  p->Surface.Rows[i]);
    }
}

static uint64_t PictureSum(const PICTURE *p)
{
    uint64_t Sum = SUM_START;
    uint32_t i;

    for (i = 0; i < p->Surface.Planes; i++) {
        Sum = SumPlane(Sum, PlaneOf(p, i), p->Request.Stride[i], p->Surface.RowBytes[i], p->Surface.Rows[i]);
    }
    return Sum;
}

/* Bytes between and behind the rows that are not as PictureCreate left them. */
static uint32_t PictureTouched(const PICTURE *p)
{
    uint32_t Count = 0, i, x, y;

    for (i = 0; i < p->Surface.Planes; i++) {
        for (y = 0; y < p->Surface.Rows[i]; y++) {
            for (x = p->Surface.RowBytes[i]; x < p->Request.Stride[i]; x++) {
                Count += PlaneOf(p, i)[(size_t)y * p->Request.Stride[i] + x] != 0xa5u;
            }
        }
    }
    for (x = 0; x < GUARD; x++) {
        Count += p->Memory[p->Bytes + x] != 0xa5u;
    }
    return Count;
}

static int RunJob(HANDLE Device, const SCALER_JOB *j, const PICTURE *Source, const PICTURE *Target, uint32_t *Micro)
{
    SCALER_REPLY Reply;

    if (!AppleScalerRun(Device, &Source->Request, &Target->Request, j->Flags, j->Turns, j->Matrix, &Reply)) {
        return 0;
    }
    if (Micro != NULL) {
        *Micro = Reply.EngineMicroseconds;
    }
    return 1;
}

static void RunCase(HANDLE Device, uint32_t Index, uint32_t Gap, uint32_t *Micro)
{
    const SCALER_JOB *j = &g_Cases[Index];
    PICTURE Source, Target;
    uint64_t Sum;
    int Good;

    Good = PictureCreate(&Source, &j->Source, Gap);
    Good = PictureCreate(&Target, &j->Target, Gap) && Good;
    if (Check(Good, "case %u: no memory", Index)) {
        PictureFill(&Source);
        if (Check(RunJob(Device, j, &Source, &Target, Micro),
                  "case %u: %s %ux%u to %s %ux%u, flags %u, turns %u, matrix %u", Index,
                  g_FormatNames[j->Source.Format], j->Source.Width, j->Source.Height,
                  g_FormatNames[j->Target.Format], j->Target.Width, j->Target.Height, j->Flags, j->Turns, j->Matrix)) {
            Sum = PictureSum(&Target);
            Check(Sum == g_Sums[Index], "case %u: %s %ux%u to %s %ux%u, flags %u, turns %u, matrix %u: sum %016llx",
                  Index, g_FormatNames[j->Source.Format], j->Source.Width, j->Source.Height,
                  g_FormatNames[j->Target.Format], j->Target.Width, j->Target.Height, j->Flags, j->Turns, j->Matrix,
                  (unsigned long long)Sum);
            Check(PictureTouched(&Target) == 0u, "case %u: %u bytes outside the picture written", Index,
                  PictureTouched(&Target));
        }
    }
    free(Source.Memory);
    free(Target.Memory);
}

static void AllCases(HANDLE Device, uint32_t Gap)
{
    uint32_t i;

    for (i = 0; i < g_CaseCount; i++) {
        RunCase(Device, i, Gap, NULL);
    }
}

/* Same size, turned and mirrored: every pixel must be the one a program would put there. */
static void Turned(HANDLE Device)
{
    uint32_t Turns, Flags, x, y;

    for (Turns = 0; Turns < 4u; Turns++) {
        for (Flags = 0; Flags < 4u; Flags++) {
            const uint32_t Width = 322u, Height = 198u;
            SCALER_JOB j = { { ScalerBgra, Width, Height }, { ScalerBgra, Width, Height }, Flags, Turns, ScalerBt709 };
            PICTURE Source, Target;
            uint32_t Wrong = 0;
            int Good;

            if ((Turns & 1u) != 0u) {
                j.Target.Width = Height;
                j.Target.Height = Width;
            }
            Good = PictureCreate(&Source, &j.Source, 0u);
            Good = PictureCreate(&Target, &j.Target, 0u) && Good;
            if (Good) {
                PictureFill(&Source);
            }
            if (Check(Good && RunJob(Device, &j, &Source, &Target, NULL), "turns %u, flags %u", Turns, Flags)) {
                for (y = 0; y < j.Target.Height; y++) {
                    for (x = 0; x < j.Target.Width; x++) {
                        const uint32_t u = (Flags & SCALER_FLAG_MIRROR_X) != 0u ? j.Target.Width - 1u - x : x;
                        const uint32_t v = (Flags & SCALER_FLAG_MIRROR_Y) != 0u ? j.Target.Height - 1u - y : y;
                        const uint32_t FromX[4] = { u, v, Width - 1u - u, Width - 1u - v };
                        const uint32_t FromY[4] = { v, Height - 1u - u, Height - 1u - v, u };

                        Wrong += memcmp(Target.Memory + ((size_t)y * j.Target.Width + x) * 4u,
                                        Source.Memory + ((size_t)FromY[Turns] * Width + FromX[Turns]) * 4u, 4u) != 0;
                    }
                }
                Check(Wrong == 0u, "turns %u, flags %u: %u pixels wrong", Turns, Flags, Wrong);
            }
            free(Source.Memory);
            free(Target.Memory);
        }
    }
}

/* A part of one picture into a part of another: the same pixels as with whole pictures, and nothing around them. */
static void Parts(HANDLE Device)
{
    static const SCALER_SIDE Big = { ScalerNv12, 1280, 800 }, Screen = { ScalerBgra, 1440, 932 };
    const SCALER_JOB j = { { ScalerNv12, 640, 480 }, { ScalerBgra, 800, 600 }, 0, 0, ScalerBt709 };
    PICTURE Source, Target, Whole, Desk, Part, Place;
    uint32_t i, x, y, Wrong = 0, Around = 0;
    int Good;

    Good = PictureCreate(&Source, &j.Source, 0u);
    Good = PictureCreate(&Target, &j.Target, 0u) && Good;
    Good = PictureCreate(&Whole, &Big, 64u) && Good;
    Good = PictureCreate(&Desk, &Screen, 0u) && Good;
    if (Good) {
        PictureFill(&Whole);
        Part = Source;
        Place = Target;
        for (i = 0; i < 2u; i++) {      /* from 202, 100 */
            Part.Request.Plane[i] = Whole.Request.Plane[i] + (uint64_t)(100u >> i) * Whole.Request.Stride[i] + 202u;
            Part.Request.Stride[i] = Whole.Request.Stride[i];
            for (y = 0; y < Source.Surface.Rows[i]; y++) {
                memcpy(PlaneOf(&Source, i) + (size_t)y * Source.Request.Stride[i],
                       PlaneOf(&Part, i) + (size_t)y * Part.Request.Stride[i], Source.Surface.RowBytes[i]);
            }
        }
        Place.Request.Plane[0] += (uint64_t)(ULONG_PTR)Desk.Memory - (uint64_t)(ULONG_PTR)Target.Memory +
                                  77ull * Desk.Request.Stride[0] + 33u * 4u;
        Place.Request.Stride[0] = Desk.Request.Stride[0];
        if (Check(RunJob(Device, &j, &Source, &Target, NULL), "parts: whole pictures") &&
            Check(RunJob(Device, &j, &Part, &Place, NULL), "parts: parts of pictures")) {
            for (y = 0; y < Screen.Height; y++) {
                for (x = 0; x < Screen.Width; x++) {
                    const uint8_t *Got = Desk.Memory + (size_t)y * Desk.Request.Stride[0] + x * 4u;

                    if (x >= 33u && x < 833u && y >= 77u && y < 677u) {
                        Wrong += memcmp(Got, Target.Memory + ((size_t)(y - 77u) * 800u + x - 33u) * 4u, 4u) != 0;
                    } else {
                        Around += memcmp(Got, "\xa5\xa5\xa5\xa5", 4u) != 0;
                    }
                }
            }
            Check(Wrong == 0u && Around == 0u, "parts: %u pixels wrong, %u around them written", Wrong, Around);
        }
    }
    Check(Good, "parts: no memory");
    free(Source.Memory);
    free(Target.Memory);
    free(Whole.Memory);
    free(Desk.Memory);
}

static void Refusals(HANDLE Device)
{
    static const char *const What[] = {
        "another version", "an unknown flag", "a fifth turn", "an unknown matrix", "a reserved field",
        "an unknown format", "an odd width", "62 rows", "8192 columns", "5 times larger", "grey to colours",
        "a short stride", "a stride of a plane that is not there", "a plane that is not there", "a null source",
        "a kernel source", "a kernel target", "an address that wraps", "a target that cannot be written",
        "a source that ends too early", "NV16 with a quarter turn",
    };
    static const SCALER_SIDE From = { ScalerNv12, 640, 480 }, To = { ScalerBgra, 640, 480 };
    uint8_t *Fixed = (uint8_t *)VirtualAlloc(NULL, 640u * 480u * 4u, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY);
    uint8_t *Short = (uint8_t *)VirtualAlloc(NULL, 0x20000u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    PICTURE Source, Target;
    SCALER_REQUEST Plain;
    SCALER_REPLY Reply;
    SCALER_INFO Before, After;
    DWORD Bytes;
    uint32_t i;
    int Good;

    Good = PictureCreate(&Source, &From, 0u);
    Good = PictureCreate(&Target, &To, 0u) && Good && Fixed != NULL && Short != NULL;
    if (!Check(Good, "refusals: no memory")) {
        return;
    }
    memset(&Plain, 0, sizeof(Plain));
    Plain.Abi = APPLE_SCALER_ABI;
    Plain.Matrix = ScalerBt709;
    Plain.Source = Source.Request;
    Plain.Target = Target.Request;
#define SEND(r) DeviceIoControl(Device, IOCTL_SCALER_RUN, &(r), sizeof(r), &Reply, sizeof(Reply), &Bytes, NULL)
    Check(SEND(Plain), "refusals: the plain request failed");
    (void)AppleScalerInfo(Device, &Before);
    for (i = 0; i < ARRAYSIZE(What); i++) {
        SCALER_REQUEST r = Plain;

        switch (i) {
        case 0: r.Abi++; break;
        case 1: r.Flags = 8u; break;
        case 2: r.Turns = 4u; break;
        case 3: r.Matrix = ScalerMatrices; break;
        case 4: r.Target.Reserved = 1u; break;
        case 5: r.Source.Format = ScalerFormats; break;
        case 6: r.Target.Width--; break;
        case 7: r.Source.Height = 62u; break;
        case 8: r.Source.Width = 8192u; r.Source.Stride[0] = r.Source.Stride[1] = 8192u; break;
        case 9: r.Target.Width = 100u; break;
        case 10: r.Source.Format = ScalerGrey; r.Source.Plane[1] = 0u; r.Source.Stride[1] = 0u; break;
        case 11: r.Target.Stride[0] -= 4u; break;
        case 12: r.Target.Stride[1] = 640u; break;
        case 13: r.Target.Plane[1] = r.Target.Plane[0]; break;
        case 14: r.Source.Plane[0] = 0u; break;
        case 15: r.Source.Plane[1] = 0xffff800000000000ull; break;
        case 16: r.Target.Plane[0] = 0xffff800000000000ull; break;
        case 17: r.Target.Plane[0] = 0xffffffffffffff00ull; break;
        case 18: r.Target.Plane[0] = (uint64_t)(ULONG_PTR)Fixed; break;
        case 19: r.Source.Plane[0] = (uint64_t)(ULONG_PTR)Short; break;
        default: r.Source.Format = ScalerNv16; r.Turns = 1u; break;
        }
        Check(!SEND(r), "refusals: %s was accepted", What[i]);
    }
    Check(!DeviceIoControl(Device, IOCTL_SCALER_RUN, &Plain, sizeof(Plain) - 4u, &Reply, sizeof(Reply), &Bytes, NULL),
          "refusals: a short request was accepted");
    Check(!DeviceIoControl(Device, IOCTL_SCALER_RUN, &Plain, sizeof(Plain), &Reply, sizeof(Reply) - 4u, &Bytes, NULL),
          "refusals: a short reply buffer was accepted");
    Check(AppleScalerInfo(Device, &After) && After.TimedOut == Before.TimedOut && After.Started == Before.Started,
          "refusals: one of them stopped the engine");
    free(Source.Memory);
    free(Target.Memory);
    VirtualFree(Fixed, 0, MEM_RELEASE);
    VirtualFree(Short, 0, MEM_RELEASE);
    RunCase(Device, FIRST_CASE, 0u, NULL);
}

/* The last program that closes the device turns the engine off. Its processor must start again every time. */
static void OnAndOff(void)
{
    SCALER_INFO Info;
    uint32_t i, Most = 0, Least = ~0u, Before = 0;

    for (i = 0; i < 200u; i++) {
        HANDLE Device = AppleScalerOpen();

        if (!Check(Device != INVALID_HANDLE_VALUE, "on and off: open")) {
            return;
        }
        RunCase(Device, i % 40u, 0u, NULL);
        if (Check(AppleScalerInfo(Device, &Info), "on and off: info")) {
            Check(i == 0u || (uint32_t)Info.Started == Before + 1u, "on and off: the engine was not started again");
            Before = (uint32_t)Info.Started;
            Most = Info.StartMicroseconds > Most ? Info.StartMicroseconds : Most;
            Least = Info.StartMicroseconds < Least ? Info.StartMicroseconds : Least;
        }
        CloseHandle(Device);
        if (i % 3u != 0u) {
            Sleep(i % 7u);
        }
    }
    Say("on and off: %u starts, %.1f to %.1f ms each\n", i, Least / 1000.0, Most / 1000.0);
}

static DWORD WINAPI Worker(void *Context)
{
    const uint32_t Number = (uint32_t)(ULONG_PTR)Context;
    HANDLE Device = AppleScalerOpen();
    uint32_t i;

    if (Check(Device != INVALID_HANDLE_VALUE, "threads: open")) {
        for (i = 0; i < 2u * g_CaseCount; i++) {
            RunCase(Device, (i * 7u + Number * 29u) % g_CaseCount, 0u, NULL);
        }
        CloseHandle(Device);
    }
    return 0;
}

static void Threads(void)
{
    HANDLE Thread[6];
    uint32_t i;

    for (i = 0; i < ARRAYSIZE(Thread); i++) {
        Thread[i] = CreateThread(NULL, 0, Worker, (void *)(ULONG_PTR)i, 0, NULL);
    }
    Check(WaitForMultipleObjects(ARRAYSIZE(Thread), Thread, TRUE, 180000) != WAIT_TIMEOUT,
          "threads: not done after 3 minutes");
    for (i = 0; i < ARRAYSIZE(Thread); i++) {
        CloseHandle(Thread[i]);
    }
}

/* A program that is frozen and then killed while the engine works for it. */
static void Killed(HANDLE Device)
{
    char Self[MAX_PATH], Line[2 * MAX_PATH];
    uint32_t i, j;

    GetModuleFileNameA(NULL, Self, sizeof(Self));
    for (i = 0; i < 20u; i++) {
        STARTUPINFOA Startup = { .cb = sizeof(Startup) };
        PROCESS_INFORMATION Process;

        snprintf(Line, sizeof(Line), "\"%s\" loop", Self);
        if (!Check(CreateProcessA(NULL, Line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &Startup, &Process),
                   "killed: no second program")) {
            return;
        }
        Sleep(200u + 17u * i);
        if (i % 2u == 1u) {
            Check(SuspendThread(Process.hThread) != (DWORD)-1, "killed: freeze");
            for (j = 0; j < 4u; j++) {
                RunCase(Device, FIRST_CASE, 0u, NULL);
            }
        }
        TerminateProcess(Process.hProcess, 1);
        Check(WaitForSingleObject(Process.hProcess, 10000) == WAIT_OBJECT_0, "killed: the program does not go away");
        CloseHandle(Process.hThread);
        CloseHandle(Process.hProcess);
        RunCase(Device, FIRST_CASE, 0u, NULL);
    }
}

static void Speed(HANDLE Device)
{
    static const SCALER_JOB Jobs[] = {
        { { ScalerNv12, 1920, 1080 }, { ScalerBgra, 2880, 1620 }, 0, 0, ScalerBt709 },
        { { ScalerBgra, 1920, 1080 }, { ScalerNv12, 1920, 1080 }, 0, 0, ScalerBt709 },
        { { ScalerNv12, 3840, 2160 }, { ScalerNv12, 1920, 1080 }, 0, 0, ScalerBt709 },
        { { ScalerP010, 3840, 2160 }, { ScalerBgra, 2880, 1620 }, 0, 0, ScalerBt2020 },
        { { ScalerBgra, 1280, 720 }, { ScalerBgra, 720, 1280 }, 0, 1, ScalerBt709 },
    };
    uint32_t i, n;

    for (i = 0; i < ARRAYSIZE(Jobs); i++) {
        const SCALER_JOB *j = &Jobs[i];
        PICTURE Source, Target;
        uint32_t Micro = 0, Sum = 0;
        double Start;
        int Good;

        Good = PictureCreate(&Source, &j->Source, 0u);
        Good = PictureCreate(&Target, &j->Target, 0u) && Good;
        if (Check(Good, "speed: no memory")) {
            PictureFill(&Source);
            Start = Milliseconds();
            for (n = 0; n < 60u && Check(RunJob(Device, j, &Source, &Target, &Micro), "speed: job %u", i); n++) {
                Sum += Micro;
            }
            Say("speed: %s %ux%u to %s %ux%u, turns %u: engine %.2f ms, with copies %.2f ms\n",
                g_FormatNames[j->Source.Format], j->Source.Width, j->Source.Height, g_FormatNames[j->Target.Format],
                j->Target.Width, j->Target.Height, j->Turns, Sum / 60000.0, (Milliseconds() - Start) / 60.0);
        }
        free(Source.Memory);
        free(Target.Memory);
    }
}

static int Info(HANDLE Device)
{
    SCALER_INFO i;

    if (!Check(AppleScalerInfo(Device, &i), "info")) {
        return 0;
    }
    Say("driver: version %u, ready %u, engine %08x, DART %x, window %x %x %x, started %llu times (last %.1f ms), "
        "done %llu, failed %llu, timed out %llu\n",
        i.Abi, i.Ready, i.EngineId, i.DartVersion, i.Window[0], i.Window[1], i.Window[2],
        (unsigned long long)i.Started, i.StartMicroseconds / 1000.0, (unsigned long long)i.Done,
        (unsigned long long)i.Failed, (unsigned long long)i.TimedOut);
    Say("last trouble: status %08x %08x %08x %08x state %08x %08x %08x DART %08x\n", i.LastStatus[0], i.LastStatus[1],
        i.LastStatus[2], i.LastStatus[3], i.LastState[0], i.LastState[1], i.LastState[2], i.LastDartError);
    return (int)i.Ready;
}

/* The device stays open, so the engine is on when sleep comes. Around it "not ready" is a fine answer. */
static void Watch(HANDLE Device, uint32_t Seconds)
{
    const SCALER_JOB *j = &g_Cases[FIRST_CASE];
    const ULONGLONG End = GetTickCount64() + 1000ull * Seconds;
    ULONGLONG Last = GetTickCount64();
    uint32_t Good = 0, Refused = 0, Gaps = 0;
    PICTURE Source, Target;
    int Memory;

    Memory = PictureCreate(&Source, &j->Source, 0u);
    Memory = PictureCreate(&Target, &j->Target, 0u) && Memory;
    if (!Check(Memory, "watch: no memory")) {
        return;
    }
    PictureFill(&Source);
    while (GetTickCount64() < End) {
        const ULONGLONG Now = GetTickCount64();
        SYSTEMTIME Time;

        if (Now - Last > 5000u) {
            GetLocalTime(&Time);
            Say("watch: %02u:%02u:%02u, away for %llu s, %u jobs before\n", Time.wHour, Time.wMinute, Time.wSecond,
                (unsigned long long)(Now - Last) / 1000u, Good);
            Gaps++;
        }
        Last = Now;
        memset(Target.Memory, 0xa5, Target.Bytes);
        if (RunJob(Device, j, &Source, &Target, NULL)) {
            Good += Check(PictureSum(&Target) == g_Sums[FIRST_CASE], "watch: a wrong picture") ? 1u : 0u;
        } else if (GetLastError() == ERROR_NOT_READY) {
            Refused++;
        } else {
            Check(0, "watch: job");
        }
        Sleep(500);
    }
    Say("watch: %u jobs right, %u refused around sleep, %u times away\n", Good, Refused, Gaps);
    Check(Good != 0u, "watch: no job at all");
    free(Source.Memory);
    free(Target.Memory);
}

static void Everything(HANDLE Device)
{
    PHASE("first picture", RunCase(Device, FIRST_CASE, 0u, NULL));
    if (g_Failed != 0) {
        (void)Info(Device);
        Say("RESULT: the first picture failed, nothing else was tried\n");
        return;
    }
    PHASE("pictures", AllCases(Device, 0u));
    PHASE("turned", Turned(Device));
    PHASE("wide rows", AllCases(Device, 20u));
    PHASE("parts of pictures", Parts(Device));
    PHASE("speed", Speed(Device));
    PHASE("refusals", Refusals(Device));
    PHASE("threads", Threads());
    PHASE("frozen and killed programs", Killed(Device));
    PHASE("pictures again", AllCases(Device, 0u));
}

int main(int Count, char **Values)
{
    const char *Mode = Count > 1 ? Values[1] : "";
    const int IsWatch = strcmp(Mode, "watch") == 0 && Count > 2, IsAll = strcmp(Mode, "all") == 0;
    HANDLE Device;
    uint32_t i;

    MakeCases();
    if (g_CaseCount != ARRAYSIZE(g_Sums)) {
        printf("%u jobs, but %u sums\n", g_CaseCount, (unsigned)ARRAYSIZE(g_Sums));
        return 2;
    }
    if (IsAll || IsWatch) {
        const int Log = IsAll ? 2 : 3;

        g_Log = Count > Log ? fopen(Values[Log], "w") : NULL;
    } else if (strcmp(Mode, "info") != 0 && strcmp(Mode, "loop") != 0) {
        printf("scaler-test.exe info | all [LOG] | watch SECONDS [LOG]\n");
        return 2;
    }
    Device = AppleScalerOpen();
    if (!Check(Device != INVALID_HANDLE_VALUE, "open \\\\.\\AppleScaler")) {
        return 1;
    }
    for (i = 0; strcmp(Mode, "loop") == 0; i = (i + 1u) % g_CaseCount) {
        RunCase(Device, i, 0u, NULL);
    }
    (void)Info(Device);
    if (IsWatch) {
        Watch(Device, (uint32_t)atoi(Values[2]));
    } else if (IsAll) {
        Everything(Device);
        if (g_Failed == 0) {
            CloseHandle(Device);                        /* else the engine would never go off */
            PHASE("on and off", OnAndOff());
            Device = AppleScalerOpen();
        }
    }
    Check(Info(Device) == 1, "the engine was lost");
    Say("RESULT: %ld checks passed, %ld failed\n", g_Passed, g_Failed);
    CloseHandle(Device);
    return g_Failed;
}
