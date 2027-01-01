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
