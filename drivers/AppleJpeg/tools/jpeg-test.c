/* SPDX-License-Identifier: MIT */
/*
 * jpeg-test.exe - end-to-end test of AppleJpeg.sys.
 *
 *   jpeg-test.exe info
 *   jpeg-test.exe CLIPS_DIR [LOG]
 *
 * CLIPS_DIR/manifest.txt has one case per line, with FNV-1a 64 hashes of the
 * expected bytes (the visible picture without padding, or the whole JPEG):
 *   decode FILE SAMPLING WIDTH HEIGHT BYTES HASH
 *   encode SAMPLING WIDTH HEIGHT QUALITY RESTART BYTES HASH    (the picture of the decode above it)
 *
 * What it looks for: wrong pixels, writes outside the program's buffer, bad
 * requests that get through, damaged JPEGs that hang an engine or spoil the
 * next picture, mixed-up pictures with many threads, and programs that freeze
 * or die in a job. The exit code is the number of failed checks.
 */

#include "../AppleJpegClient.h"

#include "../../AppleCodecCommon/tools/codec-test.h"

#define MAX_CASES 512

typedef struct _CASE {
    int Encode;
    char File[64];
    uint32_t Sampling, Width, Height, Quality, Restart, Bytes;
    uint64_t Hash;
    int Picture;                /* encode: the decode case it takes its picture from */
    uint8_t *Jpeg;
    uint32_t JpegBytes;
    uint8_t *Pixels;            /* decode: the right picture, once it is known */
} CASE;

static CASE g_Case[MAX_CASES];
static int g_Cases;

/* No gaps between rows and planes. Returns the picture's size. */
static uint32_t Tight(uint32_t Width, uint32_t Height, uint32_t Sampling, JPEG_PLANES *Planes)
{
    JPEG_PICTURE Picture = { Width, Height, Sampling };
    JPEG_ROWS Rows;

    JpegVisibleRows(&Picture, Sampling, &Rows);
    Planes->LumaStride = Rows.LumaBytes;
    Planes->ChromaStride = Rows.ChromaBytes;
    Planes->ChromaOffset = Rows.LumaBytes * Rows.LumaRows;
    return Planes->ChromaOffset + Rows.ChromaBytes * Rows.ChromaRows;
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
        unsigned long long Expected;

        memset(c, 0, sizeof(*c));
        if (sscanf(Line, "decode %63s %u %u %u %u %llx", c->File, &c->Sampling, &c->Width, &c->Height, &c->Bytes,
                   &Expected) == 6) {
            snprintf(Path, sizeof(Path), "%s\\%s", Folder, c->File);
            c->Jpeg = Load(Path, &c->JpegBytes);
            if (c->Jpeg == NULL) {
                fclose(File);
                return 0;
            }
            Decode = g_Cases;
        } else if (Decode >= 0 && sscanf(Line, "encode %u %u %u %u %u %u %llx", &c->Sampling, &c->Width, &c->Height,
                                         &c->Quality, &c->Restart, &c->Bytes, &Expected) == 7) {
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
    JPEG_PLANES Planes;
    JPEG_REPLY Reply = { 0 };
    uint32_t Bytes = Tight(c->Width, c->Height, c->Sampling, &Planes), Room = c->Encode ? c->Bytes + 65536u : Bytes, i;
    uint8_t *Out = (uint8_t *)malloc((size_t)Room + GUARD);
    int Good;

    if (Out == NULL) {
        return Check(0, "case %d: no memory", Index);
    }
    memset(Out, 0xa5, (size_t)Room + GUARD);
    if (c->Encode) {
        JPEG_PICTURE Format = { c->Width, c->Height, c->Sampling };

        if (g_Case[c->Picture].Pixels == NULL) {
            free(Out);
            return Check(0, "case %d: encode without its picture", Index);
        }
        Good = AppleJpegEncode(Device, &Format, &Planes, g_Case[c->Picture].Pixels, Bytes, c->Quality, c->Restart, Out,
                               Room, &Reply);
        Good = Check(Good, "case %d: encode %ux%u sampling %u", Index, c->Width, c->Height, c->Sampling) &&
               Check(Reply.BytesWritten == c->Bytes && Hash(Out, c->Bytes) == c->Hash,
                     "case %d: encode %ux%u sampling %u quality %u: %u bytes, %u expected, or other content", Index,
                     c->Width, c->Height, c->Sampling, c->Quality, Reply.BytesWritten, c->Bytes);
    } else {
        Good = AppleJpegDecode(Device, c->Jpeg, c->JpegBytes, c->Sampling, &Planes, Out, Bytes, &Reply);
        Good = Check(Good, "case %d: decode %s to %u", Index, c->File, c->Sampling) &&
               Check(Bytes == c->Bytes && Hash(Out, Bytes) == c->Hash, "case %d: decode %s to %u: other pixels", Index,
                     c->File, c->Sampling);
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

static int g_First;             /* a decode case that is run after every trouble */

static void Strides(HANDLE Device)
{
    int i;

    for (i = 0; i < g_Cases; i++) {
        CASE *c = &g_Case[i];
        JPEG_PLANES Planes, Wide;
        JPEG_PICTURE Format = { c->Width, c->Height, c->Sampling };
        JPEG_ROWS Rows;
        uint32_t Bytes, y, x, Wrong = 0, Gap = 0;
        uint8_t *Out;

        if (c->Encode || c->Pixels == NULL || c->Width > 1000u) {
            continue;
        }
        (void)Tight(c->Width, c->Height, c->Sampling, &Planes);
        JpegVisibleRows(&Format, c->Sampling, &Rows);
        Wide.LumaStride = Rows.LumaBytes + 13u;
        Wide.ChromaStride = Rows.ChromaBytes + 7u;
        Wide.ChromaOffset = Wide.LumaStride * Rows.LumaRows + 5u;
        Bytes = Wide.ChromaOffset + Wide.ChromaStride * Rows.ChromaRows;
        Out = (uint8_t *)malloc(Bytes);
        if (Out == NULL) {
            continue;
        }
        memset(Out, 0xa5, Bytes);
        if (Check(AppleJpegDecode(Device, c->Jpeg, c->JpegBytes, c->Sampling, &Wide, Out, Bytes, NULL),
                  "strides: decode %s", c->File)) {
            for (y = 0; y < Rows.LumaRows; y++) {
                Wrong += memcmp(Out + (size_t)y * Wide.LumaStride, c->Pixels + (size_t)y * Planes.LumaStride,
                                Rows.LumaBytes) != 0;
                for (x = Rows.LumaBytes; x < Wide.LumaStride; x++) {
                    Gap += Out[(size_t)y * Wide.LumaStride + x] != 0xa5u;
                }
            }
            for (y = 0; y < Rows.ChromaRows; y++) {
                const uint8_t *Row = Out + Wide.ChromaOffset + (size_t)y * Wide.ChromaStride;

                Wrong += memcmp(Row, c->Pixels + Planes.ChromaOffset + (size_t)y * Planes.ChromaStride,
                                Rows.ChromaBytes) != 0;
                for (x = Rows.ChromaBytes; x < Wide.ChromaStride; x++) {
                    Gap += Row[x] != 0xa5u;
                }
            }
            Check(Wrong == 0 && Gap == 0, "strides: %s: %u rows wrong, %u gap bytes touched", c->File, Wrong, Gap);
        }
        free(Out);
    }
}

/* Every odd size and sampling through the encoder and back; the loss must be small. */
static void RoundTrip(HANDLE Device)
{
    static const uint32_t Size[] = { 1, 2, 7, 8, 9, 15, 16, 17, 31, 33, 100, 255 };
    uint32_t a, b, s;

    for (a = 0; a < 12u; a++) {
        for (b = 0; b < 12u; b++) {
            for (s = 0; s < 4u; s++) {
                JPEG_PICTURE Format = { Size[a], Size[b], s };
                JPEG_PLANES Planes;
                JPEG_REPLY Reply = { 0 };
                uint32_t Bytes = Tight(Size[a], Size[b], s, &Planes), Grey = s == JpegSamplingGrey, i, Most = 0;
                uint8_t *In = (uint8_t *)malloc(Bytes), *Jpeg = (uint8_t *)malloc(Bytes + 65536u), *Back;
                JPEG_PLANES Whole;
                uint32_t BackBytes = Tight(Size[a], Size[b], Grey ? 0u : s, &Whole);

                Back = (uint8_t *)malloc(BackBytes);
                if (In == NULL || Jpeg == NULL || Back == NULL) {
                    free(In);
                    free(Jpeg);
                    free(Back);
                    continue;
                }
                for (i = 0; i < Bytes; i++) {           /* smooth, so that little gets lost */
                    In[i] = i < Planes.ChromaOffset
                                ? (uint8_t)(40u + (i % Planes.LumaStride + i / Planes.LumaStride) / 4u)
                                : (uint8_t)(100u + ((i - Planes.ChromaOffset) & 1u) * 40u);
                }
                if (Check(AppleJpegEncode(Device, &Format, &Planes, In, Bytes, 95u, 0u, Jpeg, Bytes + 65536u, &Reply),
                          "round trip: encode %ux%u sampling %u", Size[a], Size[b], s) &&
                    Check(AppleJpegDecode(Device, Jpeg, Reply.BytesWritten, Grey ? 0u : s, &Whole, Back, BackBytes,
                                          NULL),
                          "round trip: decode %ux%u sampling %u", Size[a], Size[b], s)) {
                    for (i = 0; i < Bytes; i++) {
                        uint32_t d = In[i] > Back[i] ? (uint32_t)(In[i] - Back[i]) : (uint32_t)(Back[i] - In[i]);

                        Most = d > Most ? d : Most;
                    }
                    Check(Most <= 8u, "round trip: %ux%u sampling %u is off by %u", Size[a], Size[b], s, Most);
                }
                free(In);
                free(Jpeg);
                free(Back);
            }
        }
    }
}

static void Refusals(HANDLE Device)
{
    CASE *c = &g_Case[g_First];
    JPEG_PLANES Planes, Bad;
    uint32_t Bytes = Tight(c->Width, c->Height, c->Sampling, &Planes), i;
    uint8_t *Out = (uint8_t *)malloc(Bytes);
    uint8_t *Fixed = (uint8_t *)VirtualAlloc(NULL, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY);
    JPEG_REQUEST Request;
    JPEG_REPLY Reply;
    DWORD Got;

#define REFUSE(Expression, What) Check(!(Expression), "refusals: %s was accepted", What)
    REFUSE(AppleJpegDecode(Device, c->Jpeg, c->JpegBytes, c->Sampling, &Planes, Out, Bytes - 1u, NULL), "a short buffer");
    Bad = Planes;
    Bad.LumaStride--;
    REFUSE(AppleJpegDecode(Device, c->Jpeg, c->JpegBytes, c->Sampling, &Bad, Out, Bytes, NULL), "a short stride");
    Bad = Planes;
    Bad.ChromaOffset = 0u;
    REFUSE(AppleJpegDecode(Device, c->Jpeg, c->JpegBytes, c->Sampling, &Bad, Out, Bytes, NULL), "planes that overlap");
    REFUSE(AppleJpegDecode(Device, c->Jpeg, c->JpegBytes, 3u, &Planes, Out, Bytes, NULL), "grey output");
    REFUSE(AppleJpegDecode(Device, c->Jpeg, c->JpegBytes, c->Sampling, &Planes, Fixed, Bytes, NULL),
           "a buffer that cannot be written");

    /* What the client library would never send. */
    memset(&Request, 0, sizeof(Request));
    Request.Abi = APPLE_JPEG_ABI;
    Request.Sampling = c->Sampling;
    Request.Source = (uint64_t)(ULONG_PTR)c->Jpeg;
    Request.SourceBytes = c->JpegBytes;
    Request.Target = (uint64_t)(ULONG_PTR)Out;
    Request.TargetBytes = Bytes;
    Request.Width = c->Width;
    Request.Height = c->Height;
    Request.Planes = Planes;
#define SEND(r) DeviceIoControl(Device, IOCTL_JPEG_DECODE, &(r), sizeof(r), &Reply, sizeof(Reply), &Got, NULL)
    Check(SEND(Request), "refusals: the plain request failed");
    for (i = 0; i < 10u; i++) {
        static const char *What[10] = { "another version", "a reserved field", "another width", "another height",
                                        "a null source", "a kernel source", "a kernel target", "an address that wraps",
                                        "an empty source", "4 GB of source" };
        JPEG_REQUEST r = Request;

        switch (i) {
        case 0: r.Abi = 2u; break;
        case 1: r.Reserved = 1u; break;
        case 2: r.Width -= 1u; break;
        case 3: r.Height += 1u; break;
        case 4: r.Source = 0u; break;
        case 5: r.Source = 0xffff800000000000ull; break;
        case 6: r.Target = 0xffff800000000000ull; break;
        case 7: r.Target = 0xffffffffffffff00ull; break;
        case 8: r.SourceBytes = 0u; break;
        default: r.SourceBytes = 0xffffffffu; break;
        }
        REFUSE(SEND(r), What[i]);
    }
    Check(!DeviceIoControl(Device, IOCTL_JPEG_DECODE, &Request, sizeof(Request) - 4u, &Reply, sizeof(Reply), &Got, NULL),
          "refusals: a short request was accepted");
    Check(!DeviceIoControl(Device, IOCTL_JPEG_DECODE, &Request, sizeof(Request), &Reply, sizeof(Reply) - 4u, &Got, NULL),
          "refusals: a short reply buffer was accepted");
    free(Out);
    VirtualFree(Fixed, 0, MEM_RELEASE);
    (void)RunCase(Device, g_First, 0, NULL);
}

/* Damaged picture data and tables: any answer is fine, but in time, and the next picture must be right. */
static void Damage(HANDLE Device, uint32_t Rounds)
{
    uint32_t i, Accepted = 0, Refused = 0;
    double Longest = 0;

    srand(1);
    for (i = 0; i < Rounds; i++) {
        CASE *c = &g_Case[rand() % g_Cases];
        JPEG_PLANES Planes;
        uint32_t Bytes, Size, n;
        uint8_t *Jpeg, *Out;
        double Start;

        if (c->Encode || c->Width > 1000u) {
            continue;
        }
        Bytes = Tight(c->Width, c->Height, c->Sampling, &Planes);
        Jpeg = (uint8_t *)malloc(c->JpegBytes);
        Out = (uint8_t *)malloc(Bytes);
        if (Jpeg == NULL || Out == NULL) {
            free(Jpeg);
            free(Out);
            continue;
        }
        memcpy(Jpeg, c->Jpeg, c->JpegBytes);
        Size = c->JpegBytes;
        if (i % 4u == 0u) {
            Size = Size / 2u + (uint32_t)rand() % (Size / 2u);
        }
        for (n = 1u + (uint32_t)rand() % 8u; n != 0u; n--) {
            uint32_t From = i % 3u == 0u ? 160u : 0u;   /* tables and headers, or anywhere */
            uint32_t At = From != 0u ? From + (uint32_t)rand() % (Size - From) : (uint32_t)rand() % (Size < 620u ? Size : 620u);

            if (At < Size) {
                Jpeg[At] = (uint8_t)rand();
            }
        }
        Start = Milliseconds();
        if (AppleJpegDecode(Device, Jpeg, Size, c->Sampling, &Planes, Out, Bytes, NULL)) {
            Accepted++;
        } else {
            Refused++;
        }
        Start = Milliseconds() - Start;
        Longest = Start > Longest ? Start : Longest;
        free(Jpeg);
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
    HANDLE Device = AppleJpegOpen();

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
    Check(WaitForMultipleObjects(Count, Thread, TRUE, 120000) != WAIT_TIMEOUT, "threads: not done after 2 minutes");
    for (i = 0; i < Count; i++) {
        CloseHandle(Thread[i]);
    }
    Say("threads: %u threads, %u jobs, %.0f ms\n", Count, Count * 2u * (uint32_t)g_Cases, Milliseconds() - Start);
}

/* Programs that are frozen and then killed while the engines work for them, one for each engine. */
static void Killed(HANDLE Device, const char *Folder)
{
    char Self[MAX_PATH], Line[3 * MAX_PATH];
    uint32_t i, j;

    GetModuleFileNameA(NULL, Self, sizeof(Self));
    for (i = 0; i < 20u; i++) {
        PROCESS_INFORMATION Process[2];

        for (j = 0; j < 2u; j++) {
            STARTUPINFOA Startup = { .cb = sizeof(Startup) };

            snprintf(Line, sizeof(Line), "\"%s\" loop \"%s\"", Self, Folder);
            if (!Check(CreateProcessA(NULL, Line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &Startup, &Process[j]),
                       "killed: no second program")) {
                return;
            }
        }
        Sleep(300u + 17u * i);
        if (i % 2u == 1u) {
            for (j = 0; j < 2u; j++) {
                Check(SuspendThread(Process[j].hThread) != (DWORD)-1, "killed: freeze");
            }
            for (j = 0; j < 4u; j++) {
                (void)RunCase(Device, g_First, 0, NULL);
            }
        }
        for (j = 0; j < 2u; j++) {
            TerminateProcess(Process[j].hProcess, 1);
            Check(WaitForSingleObject(Process[j].hProcess, 10000) == WAIT_OBJECT_0,
                  "killed: the program does not go away");
            CloseHandle(Process[j].hThread);
            CloseHandle(Process[j].hProcess);
        }
        (void)RunCase(Device, g_First, 0, NULL);
    }
}

static void Speed(HANDLE Device)
{
    int i;

    for (i = 0; i < g_Cases; i++) {
        uint32_t Micro = 0, Sum = 0, n;
        double Start;

        if (g_Case[i].Width < 1000u) {
            continue;
        }
        Start = Milliseconds();
        for (n = 0; n < 30u; n++) {
            (void)RunCase(Device, i, 0, &Micro);
            Sum += Micro;
        }
        Say("speed: %s %ux%u sampling %u: engine %.2f ms, with copies and check %.2f ms\n",
            g_Case[i].Encode ? "encode" : "decode", g_Case[i].Width, g_Case[i].Height, g_Case[i].Sampling,
            Sum / 30000.0, (Milliseconds() - Start) / 30.0);
    }
}

static int Info(HANDLE Device)
{
    JPEG_INFO i;

    if (!Check(AppleJpegInfo(Device, &i), "info")) {
        return 0;
    }
    Say("driver: version %u, %u engines, revision %08x, DART %x, decoded %llu, encoded %llu, failed %llu, timed out %llu\n",
        i.Abi, i.Engines, i.Revision, i.DartVersion, (unsigned long long)i.Decoded, (unsigned long long)i.Encoded,
        (unsigned long long)i.Failed, (unsigned long long)i.TimedOut);
    Say("last trouble: status %08x cause %08x DART %08x reset %u\n", i.LastStatus, i.LastCause, i.LastDartError,
        i.LastReset);
    return (int)i.Engines;
}

int main(int Count, char **Values)
{
    HANDLE Device;
    int i, Loop = Count == 3 && strcmp(Values[1], "loop") == 0;

    if (Count < 2) {
        printf("jpeg-test.exe info | CLIPS_DIR [LOG]\n");
        return 2;
    }
    if (!Loop && Count > 2) {
        g_Log = fopen(Values[2], "w");
    }
    Device = AppleJpegOpen();
    if (!Check(Device != INVALID_HANDLE_VALUE, "open \\\\.\\AppleJpeg")) {
        return 1;
    }
    if (strcmp(Values[1], "info") == 0) {
        return Info(Device) ? 0 : 1;
    }
    if (!Check(Manifest(Values[Loop ? 2 : 1]) > 0, "no clips in %s", Values[Loop ? 2 : 1])) {
        return 1;
    }
    if (Loop) {
        for (i = 0;; i = (i + 1) % g_Cases) {
            (void)RunCase(Device, i, 1, NULL);
        }
    }
    (void)Info(Device);
    for (g_First = 0; g_First < g_Cases - 1 && (g_Case[g_First].Encode || g_Case[g_First].Width < 300u); g_First++) {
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
    Check(Info(Device) == 2, "an engine was lost");
    Say("RESULT: %ld checks passed, %ld failed\n", g_Passed, g_Failed);
    CloseHandle(Device);
    return g_Failed;
}
