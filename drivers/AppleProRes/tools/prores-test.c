/* SPDX-License-Identifier: MIT */
/*
 * prores-test.exe - end-to-end test of AppleProRes.sys.
 *
 *   prores-test.exe info
 *   prores-test.exe FRAMES_DIR [LOG]
 *
 * FRAMES_DIR/manifest.txt has one case per line, with FNV-1a 64 hashes of the
 * expected bytes (the visible picture without padding, or the whole frame):
 *   decode FILE LAYOUT WIDTH HEIGHT BYTES HASH
 *   encode LAYOUT WIDTH HEIGHT PROFILE PRIMARIES TRANSFER MATRIX BYTES HASH    (the picture of the decode above it)
 *
 * What it looks for: wrong pixels, writes outside the program's buffer, bad
 * requests that get through, damaged frames that hang the engine or spoil the
 * next one, mixed-up frames with many threads, and programs that freeze or die
 * in a job. The exit code is the number of failed checks.
 */

#include "../AppleProResClient.h"

#include "../../AppleCodecCommon/tools/codec-test.h"

#define MAX_CASES 512

typedef struct _CASE {
    int Encode;
    char File[64];
    PRORES_FORMAT Format;
    uint32_t Bytes;
    uint64_t Hash;
    int Picture;                /* encode: the decode case it takes its picture from */
    uint8_t *Frame;
    uint32_t FrameBytes;
    uint8_t *Pixels;            /* decode: the right picture, once it is known */
} CASE;

static CASE g_Case[MAX_CASES];
static int g_Cases;
static int g_First;             /* a decode case that is run after every trouble */

/* No gaps between rows and planes. Returns the picture's size, 0 if there is no such picture. */
static uint32_t Tight(const PRORES_FORMAT *Format, PRORES_PLANES *Planes)
{
    PRORES_SURFACE Surface;

    memset(Planes, 0, sizeof(*Planes));
    if (ProResSurface(Format->Width, Format->Height, Format->Layout, &Surface) != ProResOk) {
        return 0u;
    }
    Planes->LumaStride = Surface.LumaBytes;
    Planes->ChromaStride = Surface.ChromaBytes;
    Planes->ChromaOffset = Surface.LumaBytes * Format->Height;
    return Planes->ChromaOffset + Surface.ChromaBytes * Format->Height;
}

static int Manifest(const char *Folder)
{
    char Path[MAX_PATH], Line[256];
    int Decode = -1;
    FILE *File;

    snprintf(Path, sizeof(Path), "%s\\manifest.txt", Folder);
    File = fopen(Path, "r");
    if (File == NULL) {
        return 0;
    }
    while (g_Cases < MAX_CASES && fgets(Line, sizeof(Line), File) != NULL) {
        CASE *c = &g_Case[g_Cases];
        PRORES_FORMAT *f = &c->Format;
        unsigned Primaries, Transfer, Matrix;
        unsigned long long Expected;

        memset(c, 0, sizeof(*c));
        if (sscanf(Line, "decode %63s %u %u %u %u %llx", c->File, &f->Layout, &f->Width, &f->Height, &c->Bytes,
                   &Expected) == 6) {
            snprintf(Path, sizeof(Path), "%s\\%s", Folder, c->File);
            c->Frame = Load(Path, &c->FrameBytes);
            if (c->Frame == NULL) {
                fclose(File);
                return 0;
            }
            Decode = g_Cases;
        } else if (Decode >= 0 && sscanf(Line, "encode %u %u %u %u %u %u %u %u %llx", &f->Layout, &f->Width, &f->Height,
                                         &f->Profile, &Primaries, &Transfer, &Matrix, &c->Bytes, &Expected) == 9) {
            f->Primaries = (uint8_t)Primaries;
            f->Transfer = (uint8_t)Transfer;
            f->Matrix = (uint8_t)Matrix;
            c->Encode = 1;
            c->Picture = Decode;
        } else {
            continue;
        }
        c->Hash = Expected;
        g_Cases++;
    }
    fclose(File);
    return g_Cases;
}

/* One case into a buffer with a guard behind it. Keeps the picture of a good decode when asked. */
static int RunCase(HANDLE Device, int Index, int Keep, uint32_t *Micro)
{
    CASE *c = &g_Case[Index];
    PRORES_PLANES Planes;
    PRORES_REPLY Reply = { 0 };
    uint32_t Bytes = Tight(&c->Format, &Planes), Room = c->Encode ? c->Bytes : Bytes, i;
    uint8_t *Out = (uint8_t *)malloc((size_t)Room + GUARD);
    int Good;

    if (Out == NULL) {
        return Check(0, "case %d: no memory", Index);
    }
    memset(Out, 0xa5, (size_t)Room + GUARD);
    if (c->Encode) {
        if (g_Case[c->Picture].Pixels == NULL) {
            free(Out);
            return Check(0, "case %d: encode without its picture", Index);
        }
        Good = AppleProResEncode(Device, &c->Format, &Planes, g_Case[c->Picture].Pixels, Bytes, Out, Room, &Reply);
        Good = Check(Good, "case %d: encode %ux%u layout %u", Index, c->Format.Width, c->Format.Height, c->Format.Layout) &&
               Check(Reply.BytesWritten == c->Bytes && Hash(Out, c->Bytes) == c->Hash,
                     "case %d: encode %ux%u layout %u profile %u: %u bytes, %u expected, or other content", Index,
                     c->Format.Width, c->Format.Height, c->Format.Layout, c->Format.Profile, Reply.BytesWritten,
                     c->Bytes);
    } else {
        Good = AppleProResDecode(Device, c->Frame, c->FrameBytes, c->Format.Layout, &Planes, Out, Bytes, &Reply);
        Good = Check(Good, "case %d: decode %s to %u", Index, c->File, c->Format.Layout) &&
               Check(Bytes == c->Bytes && Hash(Out, Bytes) == c->Hash, "case %d: decode %s to %u: other pixels", Index,
                     c->File, c->Format.Layout);
    }
    for (i = 0; i < GUARD && Out[Room + i] == 0xa5u; i++) {
    }
    Good &= Check(i == GUARD, "case %d: written %u bytes behind the buffer", Index, i);
    if (Micro != NULL) {
        *Micro = Reply.EngineMicroseconds;
    }
    if (Keep && Good && !c->Encode && c->Pixels == NULL) {
        c->Pixels = Out;
        return 1;
    }
    free(Out);
    return Good;
}

/* ------------------------------------------------------------- phases */

static void Strides(HANDLE Device)
{
    int i;

    for (i = 0; i < g_Cases; i++) {
        CASE *c = &g_Case[i];
        const uint32_t Rows = c->Format.Height;
        PRORES_PLANES Planes, Wide;
        uint32_t Bytes, y, x, Plane, Wrong = 0, Gap = 0;
        uint8_t *Out;

        if (c->Encode || c->Pixels == NULL || c->Format.Width > 1000u) {
            continue;
        }
        (void)Tight(&c->Format, &Planes);
        Wide.LumaStride = Planes.LumaStride + 13u;
        Wide.ChromaStride = Planes.ChromaStride + 7u;
        Wide.ChromaOffset = Wide.LumaStride * Rows + 5u;
        Bytes = Wide.ChromaOffset + Wide.ChromaStride * Rows;
        Out = (uint8_t *)malloc(Bytes);
        if (Out == NULL) {
            continue;
        }
        memset(Out, 0xa5, Bytes);
        if (Check(AppleProResDecode(Device, c->Frame, c->FrameBytes, c->Format.Layout, &Wide, Out, Bytes, NULL),
                  "strides: decode %s", c->File)) {
            for (Plane = 0; Plane < 2u; Plane++) {
                const uint32_t Row = Plane != 0u ? Planes.ChromaStride : Planes.LumaStride;
                const uint32_t Stride = Plane != 0u ? Wide.ChromaStride : Wide.LumaStride;
                const uint8_t *Got = Out + (Plane != 0u ? Wide.ChromaOffset : 0u);
                const uint8_t *Right = c->Pixels + (Plane != 0u ? Planes.ChromaOffset : 0u);

                for (y = 0; y < Rows; y++) {
                    Wrong += memcmp(Got + (size_t)y * Stride, Right + (size_t)y * Row, Row) != 0;
                    for (x = Row; x < Stride; x++) {
                        Gap += Got[(size_t)y * Stride + x] != 0xa5u;
                    }
                }
            }
            Check(Wrong == 0 && Gap == 0, "strides: %s: %u rows wrong, %u gap bytes touched", c->File, Wrong, Gap);
        }
        free(Out);
    }
}

/* One smooth picture through the encoder and back; little may get lost. */
static void OneRoundTrip(HANDLE Device, const PRORES_FORMAT *Format)
{
    const uint32_t Deep = (Format->Layout & PRORES_LAYOUT_16_BIT) != 0u;
    PRORES_PLANES Planes;
    PRORES_REPLY Reply = { 0 };
    uint32_t Bytes = Tight(Format, &Planes), FrameRoom = Bytes * 2u + 65536u, i, Most = 0;
    uint8_t *In = (uint8_t *)malloc(Bytes), *Back = (uint8_t *)malloc(Bytes), *Frame = (uint8_t *)malloc(FrameRoom);

    if (In == NULL || Back == NULL || Frame == NULL) {
        free(In);
        free(Back);
        free(Frame);
        return;
    }
    for (i = 0; i < Bytes; i++) {
        const uint32_t Chroma = i >= Planes.ChromaOffset, At = Chroma ? i - Planes.ChromaOffset : i;
        const uint32_t Stride = Chroma ? Planes.ChromaStride : Planes.LumaStride, Sample = (At % Stride) >> Deep;

        if (Deep && (At & 1u) == 0u) {
            In[i] = 0u;
        } else if (Chroma) {
            In[i] = (uint8_t)(100u + (Sample & 1u) * 40u + At / Stride % 256u / 16u);
        } else {
            /* Up and down again, with no edge: at the lowest quality an edge comes back with ringing around it. */
            const uint32_t Ramp = (Sample + At / Stride) % 512u;

            In[i] = (uint8_t)(40u + (Ramp < 256u ? Ramp : 511u - Ramp) / 4u);
        }
    }
    if (Check(AppleProResEncode(Device, Format, &Planes, In, Bytes, Frame, FrameRoom, &Reply),
              "round trip: encode %ux%u layout %u profile %u", Format->Width, Format->Height, Format->Layout,
              Format->Profile) &&
        Check(AppleProResDecode(Device, Frame, Reply.BytesWritten, Format->Layout, &Planes, Back, Bytes, NULL),
              "round trip: decode %ux%u layout %u profile %u", Format->Width, Format->Height, Format->Layout,
              Format->Profile)) {
        for (i = Deep; i < Bytes; i += 1u + Deep) {
            const uint32_t d = In[i] > Back[i] ? (uint32_t)(In[i] - Back[i]) : (uint32_t)(Back[i] - In[i]);

            Most = d > Most ? d : Most;
        }
        Check(Most <= 12u, "round trip: %ux%u layout %u profile %u is off by %u", Format->Width, Format->Height,
              Format->Layout, Format->Profile, Most);
    }
    free(In);
    free(Back);
    free(Frame);
}

/* The engine takes nine slices or more, so narrow pictures must be high. */
static void RoundTrip(HANDLE Device)
{
    static const uint32_t Width[] = { 16, 17, 18, 30, 33, 128, 130, 255, 322 };
    static const uint32_t Height[] = { 144, 145, 151, 159, 160, 243 };
    PRORES_FORMAT Format = { .Primaries = 1u, .Transfer = 1u, .Matrix = 1u };
    uint32_t w, h;

    for (w = 0; w < sizeof(Width) / sizeof(Width[0]); w++) {
        for (h = 0; h < sizeof(Height) / sizeof(Height[0]); h++) {
            for (Format.Layout = 0; Format.Layout < ProResLayouts; Format.Layout++) {
                const uint32_t Is444 = (Format.Layout & PRORES_LAYOUT_444) != 0u;

                if (!Is444 && (Width[w] & 1u) != 0u) {
                    continue;
                }
                Format.Width = Width[w];
                Format.Height = Height[h];
                for (Format.Profile = Is444 ? ProRes4444 : ProResProxy;
                     Format.Profile <= (uint32_t)(Is444 ? ProRes4444Xq : ProResHq); Format.Profile++) {
                    OneRoundTrip(Device, &Format);
                }
            }
        }
    }
}

static void Refusals(HANDLE Device)
{
    CASE *c = &g_Case[g_First];
    PRORES_PLANES Planes, Bad;
    uint32_t Bytes = Tight(&c->Format, &Planes), Layout = c->Format.Layout, i;
    uint8_t *Out = (uint8_t *)malloc(Bytes);
    uint8_t *Fixed = (uint8_t *)VirtualAlloc(NULL, Bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY);
    PRORES_FORMAT Format = c->Format;
    PRORES_REQUEST Request;
    PRORES_REPLY Reply;
    DWORD Got;

#define REFUSE(Expression, What) Check(!(Expression), "refusals: %s was accepted", What)
#define DECODE(Layout, Planes, Out, Bytes) \
    AppleProResDecode(Device, c->Frame, c->FrameBytes, Layout, Planes, Out, Bytes, NULL)
    REFUSE(DECODE(Layout, &Planes, Out, Bytes - 1u), "a short buffer");
    Bad = Planes;
    Bad.LumaStride--;
    REFUSE(DECODE(Layout, &Bad, Out, Bytes), "a short stride");
    Bad = Planes;
    Bad.ChromaOffset = 0u;
    REFUSE(DECODE(Layout, &Bad, Out, Bytes), "planes that overlap");
    REFUSE(DECODE(Layout ^ PRORES_LAYOUT_444, &Planes, Out, Bytes), "the other colour format");
    REFUSE(DECODE(4u, &Planes, Out, Bytes), "an unknown layout");
    REFUSE(DECODE(Layout, &Planes, Fixed, Bytes), "a buffer that cannot be written");
    Format.Profile = (Layout & PRORES_LAYOUT_444) != 0u ? ProResHq : ProRes4444;
    REFUSE(AppleProResEncode(Device, &Format, &Planes, c->Pixels, Bytes, Out, Bytes, NULL), "a profile of the other format");
    Format.Profile = ProResProfiles;
    REFUSE(AppleProResEncode(Device, &Format, &Planes, c->Pixels, Bytes, Out, Bytes, NULL), "an unknown profile");
    Format.Profile = (Layout & PRORES_LAYOUT_444) != 0u ? ProRes4444 : ProResHq;
    REFUSE(AppleProResEncode(Device, &Format, &Planes, c->Pixels, Bytes, Out, 1000u, NULL), "a frame buffer of 1000 bytes");
    Check(GetLastError() == ERROR_INSUFFICIENT_BUFFER, "refusals: a small frame buffer gives another error");
    Format.Height = 8u;
    REFUSE(AppleProResEncode(Device, &Format, &Planes, c->Pixels, Bytes, Out, Bytes, NULL), "a picture of 8 rows");

    /* What the client library would never send. */
    memset(&Request, 0, sizeof(Request));
    Request.Abi = APPLE_PRORES_ABI;
    Request.Layout = Layout;
    Request.Source = (uint64_t)(ULONG_PTR)c->Frame;
    Request.SourceBytes = c->FrameBytes;
    Request.Target = (uint64_t)(ULONG_PTR)Out;
    Request.TargetBytes = Bytes;
    Request.Width = c->Format.Width;
    Request.Height = c->Format.Height;
    Request.Planes = Planes;
#define SEND(r) DeviceIoControl(Device, IOCTL_PRORES_DECODE, &(r), sizeof(r), &Reply, sizeof(Reply), &Got, NULL)
    Check(SEND(Request), "refusals: the plain request failed");
    for (i = 0; i < 12u; i++) {
        static const char *What[12] = { "another version", "a reserved field", "another width", "another height",
                                        "a null source", "a kernel source", "a kernel target", "an address that wraps",
                                        "an empty source", "4 GB of source", "a profile for the decoder",
                                        "one byte less of the frame" };
        PRORES_REQUEST r = Request;

        switch (i) {
        case 0: r.Abi = 2u; break;
        case 1: r.Reserved2 = 1u; break;
        case 2: r.Width -= 2u; break;
        case 3: r.Height -= 1u; break;
        case 4: r.Source = 0u; break;
        case 5: r.Source = 0xffff800000000000ull; break;
        case 6: r.Target = 0xffff800000000000ull; break;
        case 7: r.Target = 0xffffffffffffff00ull; break;
        case 8: r.SourceBytes = 0u; break;
        case 9: r.SourceBytes = 0xffffffffu; break;
        case 10: r.Profile = 1u; break;
        default: r.SourceBytes--; break;
        }
        REFUSE(SEND(r), What[i]);
    }
    Check(!DeviceIoControl(Device, IOCTL_PRORES_DECODE, &Request, sizeof(Request) - 4u, &Reply, sizeof(Reply), &Got, NULL),
          "refusals: a short request was accepted");
    Check(!DeviceIoControl(Device, IOCTL_PRORES_DECODE, &Request, sizeof(Request), &Reply, sizeof(Reply) - 4u, &Got, NULL),
          "refusals: a short reply buffer was accepted");
    free(Out);
    VirtualFree(Fixed, 0, MEM_RELEASE);
    (void)RunCase(Device, g_First, 0, NULL);
}

/* Damaged slices and headers: any answer is fine, but in time, and the next picture must be right. */
static void Damage(HANDLE Device, uint32_t Rounds)
{
    uint32_t i, Accepted = 0, Refused = 0;
    double Longest = 0;

    srand(1);
    for (i = 0; i < Rounds; i++) {
        CASE *c = &g_Case[rand() % g_Cases];
        PRORES_PLANES Planes;
        uint32_t Bytes, n;
        uint8_t *Frame, *Out;
        double Start;

        if (c->Encode || c->Format.Width > 1000u) {
            continue;
        }
        Bytes = Tight(&c->Format, &Planes);
        Frame = (uint8_t *)malloc(c->FrameBytes);
        Out = (uint8_t *)malloc(Bytes);
        if (Frame == NULL || Out == NULL) {
            free(Frame);
            free(Out);
            continue;
        }
        memcpy(Frame, c->Frame, c->FrameBytes);
        for (n = 1u + (uint32_t)rand() % 8u; n != 0u; n--) {
            /* the coefficients, which nobody can check, or anything in the headers */
            const uint32_t From = i % 3u != 0u ? c->FrameBytes / 4u : 0u;
            const uint32_t Span = From != 0u ? c->FrameBytes - From : (c->FrameBytes < 400u ? c->FrameBytes : 400u);

            Frame[From + ((uint32_t)rand() << 15 | (uint32_t)rand()) % Span] = (uint8_t)rand();
        }
        Start = Milliseconds();
        if (AppleProResDecode(Device, Frame, c->FrameBytes, c->Format.Layout, &Planes, Out, Bytes, NULL)) {
            Accepted++;
        } else {
            Refused++;
        }
        Start = Milliseconds() - Start;
        Longest = Start > Longest ? Start : Longest;
        free(Frame);
        free(Out);
        if (i % 10u == 9u && !RunCase(Device, g_First, 0, NULL)) {
            Say("damage: the picture after round %u is wrong, stopping\n", i);
            break;
        }
    }
    Say("damage: %u rounds, %u decoded to something, %u refused, longest %.1f ms\n", i, Accepted, Refused, Longest);
    Check(Longest < 5000.0, "damage: a job took %.0f ms", Longest);
}

static DWORD WINAPI Worker(void *Context)
{
    uint32_t Number = (uint32_t)(ULONG_PTR)Context, i;
    HANDLE Device = AppleProResOpen();

    if (Check(Device != INVALID_HANDLE_VALUE, "threads: open")) {
        for (i = 0; i < 2u * (uint32_t)g_Cases; i++) {
            (void)RunCase(Device, (int)((i * 7u + Number * 13u) % (uint32_t)g_Cases), 0, NULL);
        }
        CloseHandle(Device);
    }
    return 0;
}

static void Threads(uint32_t Count)
{
    HANDLE Thread[16];
    uint32_t i;
    double Start = Milliseconds();

    for (i = 0; i < Count; i++) {
        Thread[i] = CreateThread(NULL, 0, Worker, (void *)(ULONG_PTR)i, 0, NULL);
    }
    Check(WaitForMultipleObjects(Count, Thread, TRUE, 180000) != WAIT_TIMEOUT, "threads: not done after 3 minutes");
    for (i = 0; i < Count; i++) {
        CloseHandle(Thread[i]);
    }
    Say("threads: %u threads, %u jobs, %.0f ms\n", Count, Count * 2u * (uint32_t)g_Cases, Milliseconds() - Start);
}

/* A program that is frozen and then killed while the engine works for it. */
static void Killed(HANDLE Device, const char *Folder)
{
    char Self[MAX_PATH], Line[3 * MAX_PATH];
    uint32_t i, j;

    GetModuleFileNameA(NULL, Self, sizeof(Self));
    for (i = 0; i < 20u; i++) {
        STARTUPINFOA Startup = { .cb = sizeof(Startup) };
        PROCESS_INFORMATION Process;

        snprintf(Line, sizeof(Line), "\"%s\" loop \"%s\"", Self, Folder);
        if (!Check(CreateProcessA(NULL, Line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &Startup, &Process),
                   "killed: no second program")) {
            return;
        }
        Sleep(300u + 17u * i);
        if (i % 2u == 1u) {
            Check(SuspendThread(Process.hThread) != (DWORD)-1, "killed: freeze");
            for (j = 0; j < 4u; j++) {
                (void)RunCase(Device, g_First, 0, NULL);
            }
        }
        TerminateProcess(Process.hProcess, 1);
        Check(WaitForSingleObject(Process.hProcess, 10000) == WAIT_OBJECT_0, "killed: the program does not go away");
        CloseHandle(Process.hThread);
        CloseHandle(Process.hProcess);
        (void)RunCase(Device, g_First, 0, NULL);
    }
}

static void Speed(HANDLE Device)
{
    int i;

    for (i = 0; i < g_Cases; i++) {
        const PRORES_FORMAT *f = &g_Case[i].Format;
        uint32_t Micro = 0, Sum = 0, n;
        double Start;

        if (f->Width < 1000u) {
            continue;
        }
        Start = Milliseconds();
        for (n = 0; n < 30u; n++) {
            (void)RunCase(Device, i, 0, &Micro);
            Sum += Micro;
        }
        Say("speed: %s %ux%u layout %u: engine %.2f ms, with copies and check %.2f ms\n",
            g_Case[i].Encode ? "encode" : "decode", f->Width, f->Height, f->Layout, Sum / 30000.0,
            (Milliseconds() - Start) / 30.0);
    }
}

static int Info(HANDLE Device)
{
    PRORES_INFO i;

    if (!Check(AppleProResInfo(Device, &i), "info")) {
        return 0;
    }
    Say("driver: version %u, ready %u, engine %08x, DART %x, decoded %llu, encoded %llu, failed %llu, timed out %llu\n",
        i.Abi, i.Ready, i.EngineId, i.DartVersion, (unsigned long long)i.Decoded, (unsigned long long)i.Encoded,
        (unsigned long long)i.Failed, (unsigned long long)i.TimedOut);
    Say("last trouble: status %08x state %08x %08x %08x DART %08x\n", i.LastStatus, i.LastState[0], i.LastState[1],
        i.LastState[2], i.LastDartError);
    return (int)i.Ready;
}

int main(int Count, char **Values)
{
    HANDLE Device;
    int i, Loop = Count == 3 && strcmp(Values[1], "loop") == 0;

    if (Count < 2) {
        printf("prores-test.exe info | FRAMES_DIR [LOG]\n");
        return 2;
    }
    if (!Loop && Count > 2) {
        g_Log = fopen(Values[2], "w");
    }
    Device = AppleProResOpen();
    if (!Check(Device != INVALID_HANDLE_VALUE, "open \\\\.\\AppleProRes")) {
        return 1;
    }
    if (strcmp(Values[1], "info") == 0) {
        return Info(Device) ? 0 : 1;
    }
    if (!Check(Manifest(Values[Loop ? 2 : 1]) > 0, "no frames in %s", Values[Loop ? 2 : 1])) {
        return 1;
    }
    if (Loop) {
        for (i = 0;; i = (i + 1) % g_Cases) {
            (void)RunCase(Device, i, 1, NULL);
        }
    }
    (void)Info(Device);
    for (g_First = 0; g_First < g_Cases - 1 && (g_Case[g_First].Encode || g_Case[g_First].Format.Width < 300u);
         g_First++) {
    }

    PHASE("first picture", (void)RunCase(Device, g_First, 1, NULL));
    if (g_Failed != 0) {
        (void)Info(Device);
        Say("RESULT: the first picture failed, nothing else was tried\n");
        return g_Failed;
    }
    PHASE("pictures", for (i = 0; i < g_Cases; i++) (void)RunCase(Device, i, 1, NULL));
    PHASE("strides", Strides(Device));
    PHASE("round trip", RoundTrip(Device));
    PHASE("speed", Speed(Device));
    PHASE("threads", Threads(8u));
    PHASE("refusals", Refusals(Device));
    PHASE("frozen and killed programs", Killed(Device, Values[1]));
    PHASE("damage", Damage(Device, 1500u));
    PHASE("pictures again", for (i = 0; i < g_Cases; i++) (void)RunCase(Device, i, 0, NULL));
    Check(Info(Device) == 1, "the engine was lost");
    Say("RESULT: %ld checks passed, %ld failed\n", g_Passed, g_Failed);
    CloseHandle(Device);
    return g_Failed;
}
