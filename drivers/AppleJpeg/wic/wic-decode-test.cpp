/* SPDX-License-Identifier: MIT */
/*
 * wic-decode-test.exe FILE.jpg... - AuroraJpegWic.dll against the JPEG decoder of Windows.
 *
 * Loads the plug-in from its own folder, so nothing has to be registered, and
 * also says which decoder Windows picks by itself. The exit code is the number
 * of failed checks.
 */

#include <windows.h>
#include <initguid.h>
#include <wincodec.h>

#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

extern "C" {
#include "../AppleJpegClient.h"
}
#include "AuroraJpegWic.h"

static int g_Failed;
static IWICImagingFactory *g_Factory;
static IClassFactory *g_Plugin;

typedef std::vector<BYTE> Bytes;

static bool Check(bool Good, const char *What)
{
    if (!Good) {
        g_Failed++;
        printf("  FAILED: %s\n", What);
    }
    return Good;
}

static double Now()
{
    LARGE_INTEGER Count, Rate;

    QueryPerformanceCounter(&Count);
    QueryPerformanceFrequency(&Rate);
    return 1000.0 * static_cast<double>(Count.QuadPart) / static_cast<double>(Rate.QuadPart);
}

static unsigned long long Jobs()
{
    JPEG_INFO Info{};
    const HANDLE Device = AppleJpegOpen();

    if (Device == INVALID_HANDLE_VALUE)
        return 0;
    AppleJpegInfo(Device, &Info);
    CloseHandle(Device);
    return Info.Decoded;
}

static IWICBitmapDecoder *New(bool Ours)
{
    IWICBitmapDecoder *Decoder = nullptr;
    IWICComponentInfo *Info = nullptr;
    IWICBitmapDecoderInfo *Jpeg = nullptr;

    if (Ours) {
        g_Plugin->CreateInstance(nullptr, IID_IWICBitmapDecoder, reinterpret_cast<void **>(&Decoder));
        return Decoder;
    }
    if (SUCCEEDED(g_Factory->CreateComponentInfo(CLSID_WICJpegDecoder, &Info)) &&
        SUCCEEDED(Info->QueryInterface(IID_IWICBitmapDecoderInfo, reinterpret_cast<void **>(&Jpeg)))) {
        Jpeg->CreateInstance(&Decoder);
        Jpeg->Release();
    }
    if (Info != nullptr)
        Info->Release();
    return Decoder;
}

/* A file opened with one of the two decoders. */
struct Open {
    IWICStream *Stream = nullptr;
    IWICBitmapDecoder *Decoder = nullptr;
    IWICBitmapFrameDecode *Frame = nullptr;
    UINT Width = 0, Height = 0, Pixel = 3;

    Open(const wchar_t *File, bool Ours)
    {
        WICPixelFormatGUID Format{};

        if (FAILED(g_Factory->CreateStream(&Stream)) || FAILED(Stream->InitializeFromFilename(File, GENERIC_READ)) ||
            (Decoder = New(Ours)) == nullptr || FAILED(Decoder->Initialize(Stream, WICDecodeMetadataCacheOnDemand)) ||
            FAILED(Decoder->GetFrame(0, &Frame)))
            return;
        Frame->GetSize(&Width, &Height);
        Frame->GetPixelFormat(&Format);
        Pixel = IsEqualGUID(Format, GUID_WICPixelFormat8bppGray)    ? 1
                : IsEqualGUID(Format, GUID_WICPixelFormat32bppCMYK) ? 4
                                                                    : 3;
    }
    ~Open()
    {
        if (Frame != nullptr)
            Frame->Release();
        if (Decoder != nullptr)
            Decoder->Release();
        if (Stream != nullptr)
            Stream->Release();
    }
    HRESULT Whole(Bytes *To)
    {
        if (Frame == nullptr)
            return E_FAIL;
        To->resize(static_cast<size_t>(Width) * Pixel * Height);
        return Frame->CopyPixels(nullptr, Width * Pixel, static_cast<UINT>(To->size()), To->data());
    }
};

static bool Part(Open *o, const WICRect &r, const Bytes &Whole)
{
    const UINT Stride = static_cast<UINT>(r.Width) * o->Pixel + 5;
    Bytes To(static_cast<size_t>(Stride) * static_cast<UINT>(r.Height), 0xa5);

    if (FAILED(o->Frame->CopyPixels(&r, Stride, static_cast<UINT>(To.size()), To.data())))
        return false;
    for (INT y = 0; y < r.Height; y++) {
        const BYTE *Row = To.data() + static_cast<size_t>(Stride) * static_cast<UINT>(y);
        const BYTE *Right = Whole.data() + (static_cast<size_t>(o->Width) * static_cast<UINT>(r.Y + y) + static_cast<UINT>(r.X)) * o->Pixel;

        if (memcmp(Row, Right, static_cast<size_t>(r.Width) * o->Pixel) != 0)
            return false;
        for (UINT i = static_cast<UINT>(r.Width) * o->Pixel; i < Stride; i++)
            if (Row[i] != 0xa5)
                return false;
    }
    return true;
}

static HRESULT Scaled(Open *o, UINT Width, UINT Height, Bytes *To)
{
    IWICBitmapScaler *Scaler = nullptr;
    HRESULT hr = g_Factory->CreateBitmapScaler(&Scaler);

    To->resize(static_cast<size_t>(Width) * Height * o->Pixel);
    if (SUCCEEDED(hr))
        hr = Scaler->Initialize(o->Frame, Width, Height, WICBitmapInterpolationModeFant);
    if (SUCCEEDED(hr))
        hr = Scaler->CopyPixels(nullptr, Width * o->Pixel, static_cast<UINT>(To->size()), To->data());
    if (Scaler != nullptr)
        Scaler->Release();
    return hr;
}

/* Two threads with a file of their own, two that share one. */
static bool Threads(const wchar_t *File, Open *Shared, bool Ours, const Bytes &Right)
{
    std::vector<std::thread> All;
    int Good[4] = {};

    for (int i = 0; i < 4; i++)
        All.emplace_back([&, i] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            {
                Open Own(File, Ours);
                Bytes To;

                for (int n = 0; n < 3; n++) {
                    IWICBitmapFrameDecode *More = nullptr;

                    if (i < 2) {
                        Good[i] += Own.Whole(&To) == S_OK && To == Right;
                    } else if (SUCCEEDED(Shared->Decoder->GetFrame(0, &More))) {
                        To.resize(Right.size());
                        Good[i] += More->CopyPixels(nullptr, Shared->Width * Shared->Pixel, static_cast<UINT>(To.size()), To.data()) == S_OK &&
                                   To == Right;
                        More->Release();
                    }
                }
            }
            CoUninitialize();
        });
    for (std::thread &t : All)
        t.join();
    return Good[0] == 3 && Good[1] == 3 && Good[2] == 3 && Good[3] == 3;
}

/* Every interface leads back to the same object, also those that only Windows' decoder can answer. */
static void Identity(IUnknown *Of)
{
    static const struct { const char *Name; GUID Iid; } All[] = {
        { "bitmap source", { 0x00000120, 0xa8f2, 0x4877, { 0xba, 0x0a, 0xfd, 0x2b, 0x66, 0x45, 0xfb, 0x94 } } },
        { "scaled copies", { 0x3b16811b, 0x6a43, 0x4ec9, { 0xb7, 0x13, 0x3d, 0x5a, 0x0c, 0x13, 0xb9, 0x40 } } },
        { "planes", { 0x3aff9cce, 0xbe95, 0x4303, { 0xb9, 0x27, 0xe7, 0xd1, 0x6f, 0xf4, 0xa6, 0x13 } } },
        { "metadata blocks", { 0xfeaa2a8d, 0xb3f3, 0x43e4, { 0xb2, 0x5c, 0xd1, 0xde, 0x99, 0x0a, 0x1a, 0xe1 } } },
        { "progress", { 0x64c1024e, 0xc3cf, 0x4462, { 0x80, 0x78, 0x88, 0xc2, 0xb1, 0x1c, 0x46, 0xd9 } } },
        { "JPEG tables", { 0x8939f66e, 0xc46a, 0x4c21, { 0xa9, 0xd1, 0x98, 0xb3, 0x27, 0xce, 0x16, 0x79 } } },
    };
    IUnknown *Self = nullptr;

    Of->QueryInterface(IID_IUnknown, reinterpret_cast<void **>(&Self));
    printf("  interfaces:");
    for (const auto &One : All) {
        IUnknown *There = nullptr, *Back = nullptr;

        if (FAILED(Of->QueryInterface(One.Iid, reinterpret_cast<void **>(&There))))
            continue;
        printf(" %s,", One.Name);
        There->QueryInterface(IID_IUnknown, reinterpret_cast<void **>(&Back));
        if (Back != Self) {
            printf("\n");
            Check(false, One.Name);
        }
        if (Back != nullptr)
            Back->Release();
        There->Release();
    }
    printf("\n");
    Self->Release();
}

/* IWICPlanarBitmapSourceTransform, which Direct2D uses; the headers of llvm-mingw do not have it. */
struct PlaneOut { WICPixelFormatGUID Format; BYTE *Buffer; UINT Stride; UINT Bytes; };
struct PlaneSize { WICPixelFormatGUID Format; UINT Width; UINT Height; };
struct PlanarCopy : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE DoesSupportTransform(UINT *Width, UINT *Height, WICBitmapTransformOptions Turn, int Options,
                                                           const WICPixelFormatGUID *Formats, PlaneSize *Sizes, UINT Count, BOOL *Supported) = 0;
    virtual HRESULT STDMETHODCALLTYPE CopyPixels(const WICRect *Rect, UINT Width, UINT Height, WICBitmapTransformOptions Turn, int Options,
                                                 const PlaneOut *Planes, UINT Count) = 0;
};

static bool CopyPlanes(Open *o, int Options, Bytes *Luma, Bytes *Colour, PlaneSize *Sizes)
{
    static const GUID Iid = { 0x3aff9cce, 0xbe95, 0x4303, { 0xb9, 0x27, 0xe7, 0xd1, 0x6f, 0xf4, 0xa6, 0x13 } };
    const WICPixelFormatGUID Formats[2] = { GUID_WICPixelFormat8bppY, GUID_WICPixelFormat16bppCbCr };
    PlanarCopy *Copy = nullptr;
    UINT Width = o->Width, Height = o->Height;
    BOOL Supported = FALSE;
    bool Good = false;

    if (FAILED(o->Frame->QueryInterface(Iid, reinterpret_cast<void **>(&Copy))))
        return false;
    if (SUCCEEDED(Copy->DoesSupportTransform(&Width, &Height, WICBitmapTransformRotate0, Options, Formats, Sizes, 2, &Supported)) &&
        Supported && Width == o->Width && Height == o->Height) {
        Luma->resize(static_cast<size_t>(Sizes[0].Width) * Sizes[0].Height);
        Colour->resize(2 * static_cast<size_t>(Sizes[1].Width) * Sizes[1].Height);
        const PlaneOut Out[2] = { { Formats[0], Luma->data(), Sizes[0].Width, static_cast<UINT>(Luma->size()) },
                                  { Formats[1], Colour->data(), 2 * Sizes[1].Width, static_cast<UINT>(Colour->size()) } };
        Good = SUCCEEDED(Copy->CopyPixels(nullptr, Width, Height, WICBitmapTransformRotate0, Options, Out, 2));
    }
    Copy->Release();
    return Good;
}

static double Apart(const Bytes &x, const Bytes &y)
{
    double Sum = 0;

    for (size_t i = 0; i < x.size(); i++)
        Sum += abs(x[i] - y[i]);
    return x.empty() ? 0 : Sum / static_cast<double>(x.size());
}

static void Planes(Open *w, Open *a, int Options)
{
    Bytes Luma[2], Colour[2];
    PlaneSize Sizes[2][2] = {};
    const bool Theirs = CopyPlanes(w, Options, &Luma[0], &Colour[0], Sizes[0]);
    const unsigned long long Was = Jobs();
    const bool Ours = CopyPlanes(a, Options, &Luma[1], &Colour[1], Sizes[1]);

    if (!Check(Theirs == Ours, "planes: both answer the same") || !Theirs) {
        printf("  planes (option %d): not offered\n", Options);
        return;
    }
    printf("  planes (option %d): colour %u x %u, %s\n", Options, Sizes[1][1].Width, Sizes[1][1].Height,
           Jobs() != Was ? "decoded by the engine" : "no decode of the engine");
    Check(Luma[0].size() == Luma[1].size() && Colour[0].size() == Colour[1].size() && Apart(Luma[0], Luma[1]) < 1.0 &&
              Apart(Colour[0], Colour[1]) < 1.0,
          "planes: as from Windows");
}

static void TestFile(const wchar_t *File)
{
    Bytes Theirs, Ours, Again;
    double Best[2] = { 1e9, 1e9 };
    unsigned long long Sum = 0;
    int Most = 0;

    printf("%ls\n", File);
    {
        IWICBitmapDecoder *Picked = nullptr;
        IWICBitmapDecoderInfo *Info = nullptr;
        wchar_t Name[80] = L"none";
        UINT Length = 0;

        if (SUCCEEDED(g_Factory->CreateDecoderFromFilename(File, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &Picked))) {
            if (SUCCEEDED(Picked->GetDecoderInfo(&Info))) {
                Info->GetFriendlyName(ARRAYSIZE(Name), Name, &Length);
                Info->Release();
            }
            Picked->Release();
        }
        printf("  Windows picks: %ls\n", Name);
    }

    Open w(File, false), a(File, true);
    if (w.Frame == nullptr && a.Frame == nullptr) {
        printf("  neither decoder opens it\n");
        return;
    }
    if (!Check(w.Frame != nullptr && a.Frame != nullptr, "the file opens with both decoders") ||
        !Check(w.Width == a.Width && w.Height == a.Height && w.Pixel == a.Pixel, "same size and format"))
        return;

    const unsigned long long Before = Jobs();
    const HRESULT First = w.Whole(&Theirs), Second = a.Whole(&Ours);
    const bool Engine = Jobs() != Before;

    printf("  %u x %u, %u bytes per pixel, decoded by %s\n", a.Width, a.Height, a.Pixel, Engine ? "the engine" : "Windows");
    if (!Check(First == Second, "both answer the same") || FAILED(First))
        return;
    for (size_t i = 0; i < Ours.size(); i++) {
        const int Off = abs(Ours[i] - Theirs[i]);

        Sum += static_cast<unsigned>(Off);
        Most = Off > Most ? Off : Most;
    }
    printf("  difference to Windows: %.3f on average, %d at most\n", static_cast<double>(Sum) / static_cast<double>(Ours.size()), Most);
    Check(static_cast<double>(Sum) / static_cast<double>(Ours.size()) < 1.0, "average difference below 1");
    Check(a.Whole(&Again) == S_OK && Again == Ours, "asked again, the same picture");

    {
        Open o(File, true);
        const INT W = static_cast<INT>(o.Width), H = static_cast<INT>(o.Height);
        bool Good = true;

        for (INT y = 0; y < H; y += 7)
            Good &= Part(&o, { 0, y, W, H - y < 7 ? H - y : 7 }, Ours);
        Check(Good, "in strips");
        for (INT y = 0; y < H; y += 211)
            for (INT x = 0; x < W; x += 313)
                Good &= Part(&o, { x, y, W - x < 313 ? W - x : 313, H - y < 211 ? H - y : 211 }, Ours);
        Check(Good, "in tiles");
        {
            Open Halves(File, true);
            const unsigned long long Was = Jobs();

            Check(Part(&Halves, { 0, 0, W / 2, H }, Ours) && Part(&Halves, { W / 2, 0, W - W / 2, H }, Ours), "in two halves");
            Check(Jobs() - Was <= 1, "two halves, decoded once");
        }
        Check(Part(&o, { W - 1, H - 1, 1, 1 }, Ours) && Part(&o, { 1, 1, 1, 1 }, Ours), "single pixels");
    }
    {
        const WICRect Bad[] = { { -1, 0, 4, 4 }, { 0, 0, static_cast<INT>(a.Width) + 1, 1 }, { 0, static_cast<INT>(a.Height), 1, 1 },
                                { 1, 1, 0x7fffffff, 1 } };
        Bytes To(64);

        for (const WICRect &r : Bad)
            Check(w.Frame->CopyPixels(&r, 64, 64, To.data()) == a.Frame->CopyPixels(&r, 64, 64, To.data()), "same error for a bad area");
        Check(w.Frame->CopyPixels(nullptr, a.Width, 64, To.data()) == a.Frame->CopyPixels(nullptr, a.Width, 64, To.data()),
              "same error for a small buffer");
    }
    {
        Bytes x, y;

        for (const UINT By : { 2u, 3u, 8u }) {
            const HRESULT One = Scaled(&w, a.Width / By, a.Height / By, &x), Two = Scaled(&a, a.Width / By, a.Height / By, &y);
            double Apart = 0;

            for (size_t i = 0; i < x.size(); i++)
                Apart += abs(x[i] - y[i]);
            Check(One == Two && Apart / static_cast<double>(x.size()) < 1.0, "a smaller copy");
        }
    }
    {
        IWICMetadataQueryReader *x = nullptr, *y = nullptr;

        Check(w.Frame->GetMetadataQueryReader(&x) == a.Frame->GetMetadataQueryReader(&y) && !x == !y, "metadata");
        if (x != nullptr)
            x->Release();
        if (y != nullptr)
            y->Release();
    }
    Identity(a.Frame);
    Identity(a.Decoder);
    for (const int Options : { 0, 1 })
        Planes(&w, &a, Options);
    /* Windows' own decoder goes first: what it cannot do with threads, the plug-in need not do with its pixels. */
    const bool Without = Threads(File, &w, false, Theirs);
    const bool With = Threads(File, &a, true, Ours);

    if (!Without)
        printf("  Windows' decoder alone fails with four threads\n");
    Check(With || (!Without && !Engine), "four threads at once");
    for (int n = 0; n < 10; n++) {
        for (int i = 0; i < 2; i++) {
            const double From = Now();
            {
                Open o(File, i == 1);
                o.Whole(&Again);
            }
            const double Took = Now() - From;
            Best[i] = Took < Best[i] ? Took : Best[i];
        }
    }
    printf("  open and decode: Windows %.1f ms, plug-in %.1f ms\n", Best[0], Best[1]);
}

int wmain(int Count, wchar_t **Args)
{
    typedef HRESULT(STDAPICALLTYPE * GetClass)(REFCLSID, REFIID, LPVOID *);
    wchar_t Path[MAX_PATH];
    wchar_t *Name;
    HMODULE Library;

    setvbuf(stdout, nullptr, _IONBF, 0);
    if (Count < 2) {
        printf("usage: wic-decode-test FILE.jpg...\n");
        return 99;
    }
    GetModuleFileNameW(nullptr, Path, ARRAYSIZE(Path));
    Name = wcsrchr(Path, L'\\') + 1;
    wcscpy_s(Name, static_cast<size_t>(Path + ARRAYSIZE(Path) - Name), L"AuroraJpegWic.dll");
    Library = LoadLibraryW(Path);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const GetClass Get = Library != nullptr ? reinterpret_cast<GetClass>(reinterpret_cast<void *>(GetProcAddress(Library, "DllGetClassObject"))) : nullptr;
    if (!Check(Get != nullptr && SUCCEEDED(Get(CLSID_AuroraJpegWicDecoder, IID_IClassFactory, reinterpret_cast<void **>(&g_Plugin))),
               "the plug-in loads") ||
        !Check(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                                          reinterpret_cast<void **>(&g_Factory))),
               "Windows Imaging Component"))
        return g_Failed;
    for (int i = 1; i < Count; i++)
        TestFile(Args[i]);
    g_Plugin->Release();
    {
        typedef HRESULT(STDAPICALLTYPE * CanUnload)();
        const CanUnload Free = reinterpret_cast<CanUnload>(reinterpret_cast<void *>(GetProcAddress(Library, "DllCanUnloadNow")));

        Check(Free != nullptr && Free() == S_OK, "nothing is left behind");
    }
    g_Factory->Release();
    CoUninitialize();
    printf("%d failed\n", g_Failed);
    return g_Failed;
}
