/* SPDX-License-Identifier: MIT */
/*
 * wic-bench.exe - repeatable ARM64 Windows E2E benchmark and verification
 * harness for AuroraJpegWic.dll (CLSID_AuroraJpegWicDecoder) vs Windows inbox
 * software WIC JPEG decoder (CLSID_WICJpegDecoder).
 *
 * Generates deterministic synthetic JPEGs in-memory (640x480, 1080p, 4K across
 * 4:2:0, 4:4:4, grayscale, plus progressive/RGB/truncated/corrupt fallbacks),
 * measures cold decode, warm burst throughput, pixel accuracy (PSNR/MAE/max
 * diff), multi-threaded concurrent decode, and post-burst idle handle release
 * so \\.\AppleJpeg can free DMA buffers and power down cleanly.
 */

#include <windows.h>
#include <initguid.h>
#include <ocidl.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include "../AppleJpegClient.h"
#include "JpegPixels.h"
}
#include "AuroraJpegWic.h"

typedef std::vector<BYTE> Bytes;

/* ----------------------------------------------------- NT handle inspection */

typedef LONG NTSTATUS;
#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#endif
#ifndef STATUS_INFO_LENGTH_MISMATCH
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004L)
#endif

struct NtUnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct NtObjectNameInfo {
    NtUnicodeString Name;
};

struct NtHandleEntry {
    HANDLE HandleValue;
    SIZE_T HandleCount;
    SIZE_T PointerCount;
    ACCESS_MASK GrantedAccess;
    ULONG ObjectTypeIndex;
    ULONG HandleAttributes;
    ULONG Reserved;
};

struct NtHandleSnapshot {
    ULONG_PTR NumberOfHandles;
    ULONG_PTR Reserved;
    NtHandleEntry Handles[1];
};

typedef NTSTATUS(NTAPI *FnNtQueryInformationProcess)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI *FnNtQueryObject)(HANDLE, ULONG, PVOID, ULONG, PULONG);

static constexpr ULONG kProcessHandleInformation = 51u;
static constexpr ULONG kObjectNameInformation = 1u;

struct HandleDetector {
    FnNtQueryInformationProcess QueryProcess = nullptr;
    FnNtQueryObject QueryObject = nullptr;
    bool Calibrated = false;
    ULONG TargetTypeIndex = 0;
    DWORD TargetFileType = FILE_TYPE_UNKNOWN;
    std::wstring TargetName;

    bool QueryName(HANDLE Handle, std::wstring *Out) const
    {
        if (QueryObject == nullptr)
            return false;
        std::vector<BYTE> Buf(2048);
        ULONG Ret = 0;
        NTSTATUS Status = QueryObject(Handle, kObjectNameInformation, Buf.data(), static_cast<ULONG>(Buf.size()), &Ret);
        if (Status == STATUS_INFO_LENGTH_MISMATCH && Ret > Buf.size() && Ret <= 65536u) {
            Buf.resize(Ret);
            Status = QueryObject(Handle, kObjectNameInformation, Buf.data(), static_cast<ULONG>(Buf.size()), &Ret);
        }
        if (Status != STATUS_SUCCESS)
            return false;
        const auto *Info = reinterpret_cast<const NtObjectNameInfo *>(Buf.data());
        if (Info->Name.Buffer == nullptr || Info->Name.Length == 0)
            return false;
        Out->assign(Info->Name.Buffer, Info->Name.Length / sizeof(wchar_t));
        return true;
    }

    bool Snapshot(std::vector<BYTE> *Buf) const
    {
        if (QueryProcess == nullptr)
            return false;
        ULONG Size = 65536u;
        for (int Try = 0; Try < 10; Try++) {
            Buf->resize(Size);
            ULONG Ret = 0;
            const NTSTATUS Status = QueryProcess(GetCurrentProcess(), kProcessHandleInformation, Buf->data(), Size, &Ret);
            if (Status == STATUS_SUCCESS)
                return true;
            if (Status != STATUS_INFO_LENGTH_MISMATCH)
                return false;
            Size = Ret > Size ? Ret + 16384u : Size * 2u;
            if (Size > 16u * 1024u * 1024u)
                return false;
        }
        return false;
    }

    bool Calibrate()
    {
        HMODULE Ntdll = GetModuleHandleW(L"ntdll.dll");
        if (Ntdll == nullptr)
            return false;
        QueryProcess = reinterpret_cast<FnNtQueryInformationProcess>(
            reinterpret_cast<void *>(GetProcAddress(Ntdll, "NtQueryInformationProcess")));
        QueryObject = reinterpret_cast<FnNtQueryObject>(
            reinterpret_cast<void *>(GetProcAddress(Ntdll, "NtQueryObject")));
        if (QueryProcess == nullptr || QueryObject == nullptr)
            return false;

        HANDLE Probe = AppleJpegOpen();
        if (Probe == INVALID_HANDLE_VALUE)
            return false;

        TargetFileType = GetFileType(Probe);
        const bool GotName = QueryName(Probe, &TargetName);
        bool FoundInSnap = false;
        std::vector<BYTE> SnapBuf;
        if (GotName && Snapshot(&SnapBuf)) {
            const auto *Snap = reinterpret_cast<const NtHandleSnapshot *>(SnapBuf.data());
            for (ULONG_PTR i = 0; i < Snap->NumberOfHandles; i++) {
                if (Snap->Handles[i].HandleValue == Probe) {
                    TargetTypeIndex = Snap->Handles[i].ObjectTypeIndex;
                    FoundInSnap = true;
                    break;
                }
            }
        }
        if (!GotName || !FoundInSnap || TargetFileType == FILE_TYPE_PIPE) {
            CloseHandle(Probe);
            return false;
        }

        const int OpenCount = CountOpen();
        CloseHandle(Probe);
        const int ClosedCount = CountOpen();
        Calibrated = (OpenCount == 1 && ClosedCount == 0);
        return Calibrated;
    }

    int CountOpen() const
    {
        std::vector<BYTE> SnapBuf;
        if (TargetName.empty() || !Snapshot(&SnapBuf))
            return -1;
        const HANDLE StdIn = GetStdHandle(STD_INPUT_HANDLE);
        const HANDLE StdOut = GetStdHandle(STD_OUTPUT_HANDLE);
        const HANDLE StdErr = GetStdHandle(STD_ERROR_HANDLE);
        const auto *Snap = reinterpret_cast<const NtHandleSnapshot *>(SnapBuf.data());
        int Count = 0;
        for (ULONG_PTR i = 0; i < Snap->NumberOfHandles; i++) {
            const NtHandleEntry &Entry = Snap->Handles[i];
            if (Entry.ObjectTypeIndex != TargetTypeIndex)
                continue;
            const HANDLE h = Entry.HandleValue;
            if (h == nullptr || h == INVALID_HANDLE_VALUE || h == StdIn || h == StdOut || h == StdErr)
                continue;
            const DWORD Ft = GetFileType(h);
            if (Ft == FILE_TYPE_PIPE || Ft != TargetFileType)
                continue;
            std::wstring Name;
            if (QueryName(h, &Name) && _wcsicmp(Name.c_str(), TargetName.c_str()) == 0)
                Count++;
        }
        return Count;
    }
};

/* ------------------------------------------------------------------ helpers */

static double g_QpcScaleMs = 0.0;

static void InitClock()
{
    LARGE_INTEGER Freq{};
    QueryPerformanceFrequency(&Freq);
    g_QpcScaleMs = 1000.0 / static_cast<double>(Freq.QuadPart);
}

static double NowMs()
{
    LARGE_INTEGER Count{};
    QueryPerformanceCounter(&Count);
    return static_cast<double>(Count.QuadPart) * g_QpcScaleMs;
}

static std::string WideToUtf8(const std::wstring &W)
{
    if (W.empty())
        return {};
    const int Needed = WideCharToMultiByte(CP_UTF8, 0, W.data(), static_cast<int>(W.size()), nullptr, 0, nullptr, nullptr);
    if (Needed <= 0)
        return {};
    std::string Out(static_cast<size_t>(Needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, W.data(), static_cast<int>(W.size()), Out.data(), Needed, nullptr, nullptr);
    return Out;
}

static std::string JsonEscape(const std::string &S)
{
    std::string Out;
    Out.reserve(S.size() + 8);
    for (unsigned char c : S) {
        switch (c) {
        case '"': Out += "\\\""; break;
        case '\\': Out += "\\\\"; break;
        case '\b': Out += "\\b"; break;
        case '\f': Out += "\\f"; break;
        case '\n': Out += "\\n"; break;
        case '\r': Out += "\\r"; break;
        case '\t': Out += "\\t"; break;
        default:
            if (c < 0x20u) {
                char Buf[8];
                snprintf(Buf, sizeof(Buf), "\\u%04x", static_cast<unsigned>(c));
                Out += Buf;
            } else {
                Out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return Out;
}

static bool ReadDriverInfo(JPEG_INFO *Info)
{
    memset(Info, 0, sizeof(*Info));
    const HANDLE Dev = AppleJpegOpen();
    if (Dev == INVALID_HANDLE_VALUE)
        return false;
    const BOOL Ok = AppleJpegInfo(Dev, Info);
    CloseHandle(Dev);
    return Ok != FALSE;
}

/* ------------------------------------------- deterministic JPEG generators */

static void FillSyntheticBgr(uint32_t Width, uint32_t Height, Bytes *Buf)
{
    Buf->resize(static_cast<size_t>(Width) * Height * 3u);
    const uint32_t WDenom = Width > 1u ? Width - 1u : 1u;
    const uint32_t HDenom = Height > 1u ? Height - 1u : 1u;
    for (uint32_t y = 0; y < Height; y++) {
        BYTE *Row = Buf->data() + static_cast<size_t>(y) * Width * 3u;
        const uint32_t YGrad = (y * 255u) / HDenom;
        const uint32_t YTile = (y >> 5) & 7u;
        for (uint32_t x = 0; x < Width; x++) {
            const uint32_t XGrad = (x * 255u) / WDenom;
            const uint32_t XTile = (x >> 5) & 7u;
            const uint32_t Hash = (x * 374761393u + y * 668265263u) ^ ((x >> 2) * 1274126177u);
            const int32_t Noise = static_cast<int32_t>((Hash >> 24) & 31u) - 16;
            const int32_t Checker = (((x >> 4) ^ (y >> 4)) & 1u) ? 28 : -28;
            const int32_t Stripe = (((x + y) >> 3) & 3u) == 0u ? 20 : 0;
            const int32_t b = static_cast<int32_t>((XGrad * 2u + (255u - YGrad)) / 3u) + Checker + Noise;
            const int32_t g = static_cast<int32_t>((YGrad * 2u + ((XTile ^ YTile) * 24u)) / 3u) + Stripe + Noise / 2;
            const int32_t r = static_cast<int32_t>(((255u - XGrad) + YGrad + ((XTile + YTile) * 12u)) / 3u) - Checker / 2 + Noise;
            Row[3u * x + 0u] = static_cast<BYTE>(b < 0 ? 0 : b > 255 ? 255 : b);
            Row[3u * x + 1u] = static_cast<BYTE>(g < 0 ? 0 : g > 255 ? 255 : g);
            Row[3u * x + 2u] = static_cast<BYTE>(r < 0 ? 0 : r > 255 ? 255 : r);
        }
    }
}

static void FillSyntheticGray(uint32_t Width, uint32_t Height, Bytes *Buf)
{
    Buf->resize(static_cast<size_t>(Width) * Height);
    const uint32_t WDenom = Width > 1u ? Width - 1u : 1u;
    const uint32_t HDenom = Height > 1u ? Height - 1u : 1u;
    for (uint32_t y = 0; y < Height; y++) {
        BYTE *Row = Buf->data() + static_cast<size_t>(y) * Width;
        const uint32_t YGrad = (y * 255u) / HDenom;
        for (uint32_t x = 0; x < Width; x++) {
            const uint32_t XGrad = (x * 255u) / WDenom;
            const uint32_t Hash = (x * 2654435761u ^ y * 2246822519u) + (x >> 3);
            const int32_t Noise = static_cast<int32_t>((Hash >> 24) & 31u) - 16;
            const int32_t Checker = (((x >> 4) ^ (y >> 4)) & 1u) ? 24 : -24;
            const int32_t v = static_cast<int32_t>((XGrad + YGrad) / 2u) + Checker + Noise;
            Row[x] = static_cast<BYTE>(v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
}

static bool EncodeBaselineJpeg(IWICImagingFactory *Factory, uint32_t Width, uint32_t Height, uint32_t Sampling,
                               Bytes *OutJpeg)
{
    IStream *MemStream = nullptr;
    IWICBitmapEncoder *Encoder = nullptr;
    IWICBitmapFrameEncode *Frame = nullptr;
    IPropertyBag2 *Props = nullptr;
    bool Ok = false;

    const bool Grey = Sampling == JpegSamplingGrey;
    Bytes Pixels;
    if (Grey)
        FillSyntheticGray(Width, Height, &Pixels);
    else
        FillSyntheticBgr(Width, Height, &Pixels);

    HRESULT hr = CreateStreamOnHGlobal(nullptr, TRUE, &MemStream);
    if (SUCCEEDED(hr))
        hr = Factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &Encoder);
    if (SUCCEEDED(hr))
        hr = Encoder->Initialize(MemStream, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr))
        hr = Encoder->CreateNewFrame(&Frame, &Props);
    if (SUCCEEDED(hr) && Props != nullptr) {
        PROPBAG2 Opts[2] = {};
        VARIANT Vals[2] = {};
        ULONG Count = 1;
        Opts[0].pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        Vals[0].vt = VT_R4;
        Vals[0].fltVal = 0.90f;
        if (!Grey) {
            Opts[1].pstrName = const_cast<LPOLESTR>(L"JpegYCrCbSubsampling");
            Vals[1].vt = VT_UI1;
            Vals[1].bVal = static_cast<BYTE>(Sampling == JpegSampling444 ? WICJpegYCrCbSubsampling444
                                                                         : WICJpegYCrCbSubsampling420);
            Count = 2;
        }
        hr = Props->Write(Count, Opts, Vals);
    }
    if (SUCCEEDED(hr))
        hr = Frame->Initialize(Props);
    if (SUCCEEDED(hr))
        hr = Frame->SetSize(Width, Height);
    WICPixelFormatGUID Format = Grey ? GUID_WICPixelFormat8bppGray : GUID_WICPixelFormat24bppBGR;
    const WICPixelFormatGUID WantFormat = Format;
    if (SUCCEEDED(hr))
        hr = Frame->SetPixelFormat(&Format);
    if (SUCCEEDED(hr) && !IsEqualGUID(Format, WantFormat))
        hr = E_FAIL;
    const UINT Stride = Width * (Grey ? 1u : 3u);
    if (SUCCEEDED(hr))
        hr = Frame->WritePixels(Height, Stride, static_cast<UINT>(Pixels.size()), Pixels.data());
    if (SUCCEEDED(hr))
        hr = Frame->Commit();
    if (SUCCEEDED(hr))
        hr = Encoder->Commit();

    if (SUCCEEDED(hr)) {
        STATSTG Stat{};
        HGLOBAL HMem = nullptr;
        if (SUCCEEDED(MemStream->Stat(&Stat, STATFLAG_NONAME)) && Stat.cbSize.QuadPart > 0 &&
            SUCCEEDED(GetHGlobalFromStream(MemStream, &HMem)) && HMem != nullptr) {
            const void *Ptr = GlobalLock(HMem);
            if (Ptr != nullptr) {
                const size_t Len = static_cast<size_t>(Stat.cbSize.QuadPart);
                OutJpeg->assign(static_cast<const BYTE *>(Ptr), static_cast<const BYTE *>(Ptr) + Len);
                GlobalUnlock(HMem);
                JPEG_PICTURE Pic{};
                size_t Used = 0;
                const int Whole = JpegFileIsWhole(OutJpeg->data(), OutJpeg->size(), &Pic, &Used);
                Ok = Whole != 0 && Pic.Width == Width && Pic.Height == Height && Pic.Sampling == Sampling;
                if (!Ok) {
                    fprintf(stderr, "EncodeBaselineJpeg verify failed: whole=%d pic=%ux%u samp=%u (want %ux%u samp=%u)\n",
                            Whole, Pic.Width, Pic.Height, Pic.Sampling, Width, Height, Sampling);
                }
            }
        }
    } else {
        fprintf(stderr, "EncodeBaselineJpeg WIC encode failed (%ux%u samp=%u): hr=0x%08lx\n",
                Width, Height, Sampling, static_cast<unsigned long>(hr));
    }

    if (Props != nullptr)
        Props->Release();
    if (Frame != nullptr)
        Frame->Release();
    if (Encoder != nullptr)
        Encoder->Release();
    if (MemStream != nullptr)
        MemStream->Release();
    return Ok;
}

/* Pure ITU-T T.81 progressive (SOF2) 4:2:0 JPEG generator (no external files). */
struct BitWriter {
    Bytes *Out;
    uint32_t Buf = 0;
    int Bits = 0;

    void PutBits(uint32_t Val, int N)
    {
        Buf = (Buf << N) | (Val & ((1u << N) - 1u));
        Bits += N;
        while (Bits >= 8) {
            Bits -= 8;
            const BYTE b = static_cast<BYTE>((Buf >> Bits) & 0xffu);
            Out->push_back(b);
            if (b == 0xffu)
                Out->push_back(0x00u);
        }
    }
    void Flush()
    {
        if (Bits > 0)
            PutBits((1u << (8 - Bits)) - 1u, 8 - Bits);
    }
};

static int BitCategory(int v)
{
    int a = v < 0 ? -v : v;
    int c = 0;
    while (a > 0) {
        a >>= 1;
        c++;
    }
    return c;
}

static uint32_t BitMagnitude(int v, int Cat)
{
    return v >= 0 ? static_cast<uint32_t>(v) : static_cast<uint32_t>(v + ((1 << Cat) - 1));
}

static void PutDcDiff(BitWriter &Bw, int Diff)
{
    static const uint16_t kCode[12] = { 0x00, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0e, 0x1e, 0x3e, 0x7e, 0xfe, 0x1fe };
    static const uint8_t kLen[12] = { 2, 3, 3, 3, 3, 3, 4, 5, 6, 7, 8, 9 };
    const int Cat = BitCategory(Diff);
    Bw.PutBits(kCode[Cat], kLen[Cat]);
    if (Cat > 0)
        Bw.PutBits(BitMagnitude(Diff, Cat), Cat);
}

static Bytes MakeProgressiveJpeg(uint32_t Width, uint32_t Height)
{
    Bytes Out;
    Out.reserve(131072);
    auto U8 = [&](uint8_t v) { Out.push_back(v); };
    auto U16 = [&](uint16_t v) {
        Out.push_back(static_cast<uint8_t>(v >> 8));
        Out.push_back(static_cast<uint8_t>(v & 0xffu));
    };

    U8(0xff); U8(0xd8);
    static const uint8_t kJfif[] = {
        0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00
    };
    Out.insert(Out.end(), kJfif, kJfif + sizeof(kJfif));

    for (int t = 0; t < 2; t++) {
        U8(0xff); U8(0xdb); U16(67);
        U8(static_cast<uint8_t>(t));
        for (int i = 0; i < 64; i++)
            U8(t == 0 ? 16 : 24);
    }

    U8(0xff); U8(0xc2); U16(17);
    U8(8);
    U16(static_cast<uint16_t>(Height));
    U16(static_cast<uint16_t>(Width));
    U8(3);
    U8(1); U8(0x22); U8(0);
    U8(2); U8(0x11); U8(1);
    U8(3); U8(0x11); U8(1);

    {
        static const uint8_t kDcBits[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
        U8(0xff); U8(0xc4); U16(2 + 1 + 16 + 12);
        U8(0x00);
        Out.insert(Out.end(), kDcBits, kDcBits + 16);
        for (uint8_t i = 0; i < 12; i++)
            U8(i);
    }
    {
        static const uint8_t kAcBits[16] = { 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        static const uint8_t kAcVals[4] = { 0x00, 0x01, 0x02, 0x11 };
        U8(0xff); U8(0xc4); U16(2 + 1 + 16 + 4);
        U8(0x10);
        Out.insert(Out.end(), kAcBits, kAcBits + 16);
        Out.insert(Out.end(), kAcVals, kAcVals + 4);
    }

    /* Scan 1: Interleaved DC first scan (Ss=0, Se=0). */
    {
        U8(0xff); U8(0xda); U16(12);
        U8(3);
        U8(1); U8(0x00);
        U8(2); U8(0x00);
        U8(3); U8(0x00);
        U8(0); U8(0); U8(0);

        BitWriter Bw{ &Out };
        const uint32_t McuW = (Width + 15u) / 16u;
        const uint32_t McuH = (Height + 15u) / 16u;
        int PrevY = 0, PrevCb = 0, PrevCr = 0;
        for (uint32_t my = 0; my < McuH; my++) {
            for (uint32_t mx = 0; mx < McuW; mx++) {
                for (uint32_t by = 0; by < 2u; by++) {
                    for (uint32_t bx = 0; bx < 2u; bx++) {
                        const int Xb = static_cast<int>(mx * 2u + bx);
                        const int Yb = static_cast<int>(my * 2u + by);
                        const int Checker = ((Xb ^ Yb) & 1) ? 8 : -8;
                        const int Dc = -32 + ((Xb * 64) / static_cast<int>(McuW * 2u)) + Checker;
                        PutDcDiff(Bw, Dc - PrevY);
                        PrevY = Dc;
                    }
                }
                const int Cb = -20 + static_cast<int>((mx * 40u) / McuW);
                PutDcDiff(Bw, Cb - PrevCb);
                PrevCb = Cb;
                const int Cr = 20 - static_cast<int>((my * 40u) / McuH);
                PutDcDiff(Bw, Cr - PrevCr);
                PrevCr = Cr;
            }
        }
        Bw.Flush();
    }

    /* Scan 2: Y non-interleaved AC scan (Ss=1, Se=63). */
    {
        U8(0xff); U8(0xda); U16(8);
        U8(1); U8(1); U8(0x00);
        U8(1); U8(63); U8(0);

        BitWriter Bw{ &Out };
        const uint32_t BwCount = (Width + 7u) / 8u;
        const uint32_t BhCount = (Height + 7u) / 8u;
        for (uint32_t by = 0; by < BhCount; by++) {
            for (uint32_t bx = 0; bx < BwCount; bx++) {
                const int Ac = ((bx + by) & 1u) ? 2 : -2;
                Bw.PutBits(0x6u, 3);
                Bw.PutBits(BitMagnitude(Ac, 2), 2);
                Bw.PutBits(0x0u, 1);
            }
        }
        Bw.Flush();
    }

    /* Scans 3 & 4: Cb and Cr non-interleaved AC scans (Ss=1, Se=63). */
    for (uint8_t Comp = 2; Comp <= 3; Comp++) {
        U8(0xff); U8(0xda); U16(8);
        U8(1); U8(Comp); U8(0x00);
        U8(1); U8(63); U8(0);

        BitWriter Bw{ &Out };
        const uint32_t Cw = (Width + 1u) / 2u;
        const uint32_t Ch = (Height + 1u) / 2u;
        const uint32_t Blocks = ((Cw + 7u) / 8u) * ((Ch + 7u) / 8u);
        for (uint32_t i = 0; i < Blocks; i++)
            Bw.PutBits(0x0u, 1);
        Bw.Flush();
    }

    U8(0xff); U8(0xd9);
    return Out;
}

/* Converts a 4:4:4 baseline JPEG into an RGB-ID JPEG (no JFIF) that HW skips. */
static Bytes MakeUnsupportedRgbJpeg(const Bytes &Base444)
{
    Bytes Out;
    if (Base444.size() < 4 || Base444[0] != 0xffu || Base444[1] != 0xd8u)
        return Out;
    Out.reserve(Base444.size());
    Out.push_back(0xffu);
    Out.push_back(0xd8u);

    size_t Pos = 2;
    while (Pos < Base444.size()) {
        if (Base444[Pos] != 0xffu)
            return {};
        while (Pos < Base444.size() && Base444[Pos] == 0xffu)
            Pos++;
        if (Pos + 3 > Base444.size())
            return {};
        const BYTE Marker = Base444[Pos++];
        const size_t Len = (static_cast<size_t>(Base444[Pos]) << 8) | Base444[Pos + 1];
        if (Len < 2 || Pos + Len > Base444.size())
            return {};
        Bytes Seg(Base444.begin() + static_cast<ptrdiff_t>(Pos),
                  Base444.begin() + static_cast<ptrdiff_t>(Pos + Len));
        Pos += Len;

        if (Marker == 0xe0u || Marker == 0xeeu)
            continue;
        if (Marker == 0xc0u && Seg.size() >= 17) {
            Seg[2 + 6 + 0] = 'R';
            Seg[2 + 6 + 3] = 'G';
            Seg[2 + 6 + 6] = 'B';
        }
        if (Marker == 0xdau && Seg.size() >= 12) {
            Seg[2 + 1 + 0] = 'R';
            Seg[2 + 1 + 2] = 'G';
            Seg[2 + 1 + 4] = 'B';
            Out.push_back(0xffu);
            Out.push_back(Marker);
            Out.insert(Out.end(), Seg.begin(), Seg.end());
            Out.insert(Out.end(), Base444.begin() + static_cast<ptrdiff_t>(Pos), Base444.end());
            return Out;
        }
        Out.push_back(0xffu);
        Out.push_back(Marker);
        Out.insert(Out.end(), Seg.begin(), Seg.end());
    }
    return {};
}

static Bytes MakeCorruptMidScanJpeg(const Bytes &Base)
{
    Bytes Out = Base;
    size_t Pos = 2;
    while (Pos + 4 < Out.size()) {
        if (Out[Pos] != 0xffu)
            break;
        while (Pos < Out.size() && Out[Pos] == 0xffu)
            Pos++;
        if (Pos + 3 > Out.size())
            break;
        const BYTE Marker = Out[Pos++];
        const size_t Len = (static_cast<size_t>(Out[Pos]) << 8) | Out[Pos + 1];
        Pos += Len;
        if (Marker == 0xdau) {
            if (Pos + 64 < Out.size()) {
                const size_t At = Pos + ((Out.size() - Pos) * 3u) / 5u;
                Out[At] = 0xffu;
                Out[At + 1] = 0xdau; /* unexpected SOS marker mid-entropy */
            }
            break;
        }
    }
    return Out;
}

static Bytes MakeCorruptHeaderGarbage()
{
    return { 0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01, 0x01, 0x00,
             0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xff, 0xc0, 0x00, 0x04, 0xde, 0xad, 0xbe, 0xef };
}

/* ----------------------------------------------------------- decode helpers */

static IWICBitmapDecoder *CreateDecoder(IWICImagingFactory *Factory, IClassFactory *PluginFactory, bool UseAurora,
                                        bool UseRegisteredCom)
{
    IWICBitmapDecoder *Decoder = nullptr;
    if (UseAurora) {
        if (UseRegisteredCom) {
            CoCreateInstance(CLSID_AuroraJpegWicDecoder, nullptr, CLSCTX_INPROC_SERVER, IID_IWICBitmapDecoder,
                             reinterpret_cast<void **>(&Decoder));
        } else if (PluginFactory != nullptr) {
            PluginFactory->CreateInstance(nullptr, IID_IWICBitmapDecoder, reinterpret_cast<void **>(&Decoder));
        }
        return Decoder;
    }
    IWICComponentInfo *Info = nullptr;
    IWICBitmapDecoderInfo *JpegInfo = nullptr;
    if (SUCCEEDED(Factory->CreateComponentInfo(CLSID_WICJpegDecoder, &Info)) &&
        SUCCEEDED(Info->QueryInterface(IID_IWICBitmapDecoderInfo, reinterpret_cast<void **>(&JpegInfo)))) {
        JpegInfo->CreateInstance(&Decoder);
        JpegInfo->Release();
    }
    if (Info != nullptr)
        Info->Release();
    return Decoder;
}

struct DecodeOut {
    HRESULT Hr = E_FAIL;
    UINT Width = 0;
    UINT Height = 0;
    UINT Bpp = 0;
    double ElapsedMs = 0.0;
    Bytes Pixels;
};

static DecodeOut DecodeFromMemory(IWICImagingFactory *Factory, IClassFactory *PluginFactory, bool UseAurora,
                                  bool UseRegisteredCom, const Bytes &Jpeg, bool KeepPixels)
{
    DecodeOut Out;
    IWICStream *Stream = nullptr;
    IWICBitmapDecoder *Decoder = nullptr;
    IWICBitmapFrameDecode *Frame = nullptr;
    Bytes Scratch;
    Bytes &Dst = KeepPixels ? Out.Pixels : Scratch;

    const double Start = NowMs();
    HRESULT hr = Factory->CreateStream(&Stream);
    if (SUCCEEDED(hr))
        hr = Stream->InitializeFromMemory(const_cast<BYTE *>(Jpeg.data()), static_cast<DWORD>(Jpeg.size()));
    if (SUCCEEDED(hr)) {
        Decoder = CreateDecoder(Factory, PluginFactory, UseAurora, UseRegisteredCom);
        hr = Decoder != nullptr ? S_OK : E_FAIL;
    }
    if (SUCCEEDED(hr))
        hr = Decoder->Initialize(Stream, WICDecodeMetadataCacheOnDemand);
    if (SUCCEEDED(hr))
        hr = Decoder->GetFrame(0, &Frame);
    if (SUCCEEDED(hr))
        hr = Frame->GetSize(&Out.Width, &Out.Height);
    WICPixelFormatGUID Fmt{};
    if (SUCCEEDED(hr))
        hr = Frame->GetPixelFormat(&Fmt);
    if (SUCCEEDED(hr)) {
        Out.Bpp = IsEqualGUID(Fmt, GUID_WICPixelFormat8bppGray)    ? 1u
                  : IsEqualGUID(Fmt, GUID_WICPixelFormat32bppCMYK) ? 4u
                                                                   : 3u;
        const UINT Stride = Out.Width * Out.Bpp;
        Dst.resize(static_cast<size_t>(Stride) * Out.Height);
        hr = Frame->CopyPixels(nullptr, Stride, static_cast<UINT>(Dst.size()), Dst.data());
    }
    if (Frame != nullptr)
        Frame->Release();
    if (Decoder != nullptr)
        Decoder->Release();
    if (Stream != nullptr)
        Stream->Release();
    Out.ElapsedMs = NowMs() - Start;
    Out.Hr = hr;
    return Out;
}

struct AccuracyStats {
    bool SizeMatch = false;
    bool ExactMatch = false;
    double Mae = 0.0;
    double Mse = 0.0;
    bool HasPsnr = false;
    double PsnrDb = 0.0;
    int MaxAbsDiff = 0;
};

static AccuracyStats ComparePixels(const Bytes &A, const Bytes &B)
{
    AccuracyStats S;
    if (A.size() != B.size() || A.empty())
        return S;
    S.SizeMatch = true;
    uint64_t SumAbs = 0;
    uint64_t SumSq = 0;
    int MaxD = 0;
    for (size_t i = 0; i < A.size(); i++) {
        const int d = std::abs(static_cast<int>(A[i]) - static_cast<int>(B[i]));
        SumAbs += static_cast<uint64_t>(d);
        SumSq += static_cast<uint64_t>(d) * static_cast<uint64_t>(d);
        if (d > MaxD)
            MaxD = d;
    }
    const double N = static_cast<double>(A.size());
    S.Mae = static_cast<double>(SumAbs) / N;
    S.Mse = static_cast<double>(SumSq) / N;
    S.MaxAbsDiff = MaxD;
    S.ExactMatch = (MaxD == 0);
    if (S.Mse > 0.0) {
        S.HasPsnr = true;
        S.PsnrDb = 10.0 * std::log10((255.0 * 255.0) / S.Mse);
    }
    return S;
}

struct BurstStats {
    int Frames = 0;
    int Errors = 0;
    double MinMs = 0.0;
    double MedianMs = 0.0;
    double P95Ms = 0.0;
    double MeanMs = 0.0;
    double TotalMs = 0.0;
    double Fps = 0.0;
    double MpixPerSec = 0.0;
};

static BurstStats SummarizeBurst(std::vector<double> Samples, double TotalMs, uint64_t PixelsPerFrame, int Errors)
{
    BurstStats B;
    B.Frames = static_cast<int>(Samples.size());
    B.Errors = Errors;
    B.TotalMs = TotalMs;
    if (Samples.empty())
        return B;
    std::sort(Samples.begin(), Samples.end());
    double Sum = 0.0;
    for (double v : Samples)
        Sum += v;
    B.MinMs = Samples.front();
    B.MedianMs = Samples[Samples.size() / 2u];
    const size_t P95Idx = std::min(Samples.size() - 1u, (Samples.size() * 95u) / 100u);
    B.P95Ms = Samples[P95Idx];
    B.MeanMs = Sum / static_cast<double>(Samples.size());
    if (TotalMs > 0.0) {
        B.Fps = (1000.0 * static_cast<double>(Samples.size())) / TotalMs;
        B.MpixPerSec = (B.Fps * static_cast<double>(PixelsPerFrame)) / 1.0e6;
    }
    return B;
}

/* ----------------------------------------------------------- result structs */

struct BenchResult {
    std::string Name;
    uint32_t Width = 0;
    uint32_t Height = 0;
    std::string Subsampling;
    size_t JpegBytes = 0;
    bool ExpectHw = false;
    HRESULT SwColdHr = E_FAIL;
    HRESULT AuroraColdHr = E_FAIL;
    double SwColdMs = 0.0;
    double AuroraColdMs = 0.0;
    uint64_t ColdHwDecodedDelta = 0;
    AccuracyStats Accuracy;
    BurstStats SwBurst;
    BurstStats AuroraBurst;
    double BurstSpeedup = 0.0;
    uint64_t BurstHwDecodedDelta = 0;
    uint64_t BurstHwFailedDelta = 0;
    uint64_t BurstHwTimeoutDelta = 0;
    bool BurstLastFrameMatch = false;
    bool Passed = false;
    std::string FailReason;
};

struct FallbackResult {
    std::string Name;
    std::string Kind;
    size_t JpegBytes = 0;
    HRESULT SwHr = E_FAIL;
    HRESULT AuroraHr = E_FAIL;
    double SwMs = 0.0;
    double AuroraMs = 0.0;
    uint64_t HwDecodedDelta = 0;
    uint64_t HwFailedDelta = 0;
    uint64_t HwTimeoutDelta = 0;
    bool PixelsCompared = false;
    bool ExactMatch = false;
    int MaxAbsDiff = 0;
    bool Passed = false;
    std::string FailReason;
};

struct ConcurrencyResult {
    std::string Name;
    uint32_t Width = 0;
    uint32_t Height = 0;
    int Threads = 0;
    int ItersPerThread = 0;
    double SwWallMs = 0.0;
    double AuroraWallMs = 0.0;
    double SwFps = 0.0;
    double AuroraFps = 0.0;
    double Speedup = 0.0;
    int SwErrors = 0;
    int AuroraErrors = 0;
    int SwMismatches = 0;
    int AuroraMismatches = 0;
    uint64_t HwDecodedDelta = 0;
    uint64_t HwFailedDelta = 0;
    uint64_t HwTimeoutDelta = 0;
    bool Passed = false;
    std::string FailReason;
};

struct RegistrationProbe {
    bool RegKeyPresent = false;
    std::string InprocServer;
    bool WicComponentInfoOk = false;
    std::string WicFriendlyName;
    bool WicEnumeratedInCategory = false;
    std::string WicDefaultDecoder1080p;
};

struct IdleReleaseResult {
    bool DetectorCalibrated = false;
    std::string DeviceObjectName;
    int OpenHandlesWhileFrameAlive = -1;
    int OpenHandlesPostBurst = -1;
    int OpenHandlesAfterReprobe = -1;
    bool DllCanUnloadChecked = false;
    bool DllCanUnloadOk = false;
    bool DriverReprobeOk = false;
    uint32_t FinalEngines = 0;
    uint64_t TotalDecodedDelta = 0;
    uint64_t TotalFailedDelta = 0;
    uint64_t TotalTimeoutDelta = 0;
    uint32_t FinalLastReset = 0;
    bool Passed = false;
    std::string FailReason;
};

/* ----------------------------------------------------------- registration */

static RegistrationProbe ProbeRegistration(IWICImagingFactory *Factory, const Bytes &Sample1080p)
{
    RegistrationProbe R;
    HKEY Key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Classes\\CLSID\\{8C1F6A52-3D0B-4E57-9F16-2A7C4B90D3E8}\\InprocServer32", 0,
                      KEY_READ, &Key) == ERROR_SUCCESS) {
        wchar_t Buf[512] = {};
        DWORD Type = 0;
        DWORD Size = sizeof(Buf);
        if (RegQueryValueExW(Key, nullptr, nullptr, &Type, reinterpret_cast<BYTE *>(Buf), &Size) == ERROR_SUCCESS &&
            (Type == REG_SZ || Type == REG_EXPAND_SZ)) {
            R.RegKeyPresent = true;
            R.InprocServer = WideToUtf8(Buf);
        }
        RegCloseKey(Key);
    }

    IWICComponentInfo *Info = nullptr;
    if (SUCCEEDED(Factory->CreateComponentInfo(CLSID_AuroraJpegWicDecoder, &Info))) {
        R.WicComponentInfoOk = true;
        wchar_t Name[128] = {};
        UINT Len = 0;
        if (SUCCEEDED(Info->GetFriendlyName(ARRAYSIZE(Name), Name, &Len)))
            R.WicFriendlyName = WideToUtf8(Name);
        Info->Release();
    }

    IEnumUnknown *Enum = nullptr;
    if (SUCCEEDED(Factory->CreateComponentEnumerator(WICDecoder, WICComponentEnumerateDefault, &Enum))) {
        IUnknown *Item = nullptr;
        ULONG Fetched = 0;
        while (Enum->Next(1, &Item, &Fetched) == S_OK && Fetched == 1) {
            IWICComponentInfo *CInfo = nullptr;
            if (SUCCEEDED(Item->QueryInterface(IID_IWICComponentInfo, reinterpret_cast<void **>(&CInfo)))) {
                CLSID Clsid{};
                if (SUCCEEDED(CInfo->GetCLSID(&Clsid)) && IsEqualCLSID(Clsid, CLSID_AuroraJpegWicDecoder))
                    R.WicEnumeratedInCategory = true;
                CInfo->Release();
            }
            Item->Release();
        }
        Enum->Release();
    }

    IWICStream *Stream = nullptr;
    IWICBitmapDecoder *Picked = nullptr;
    if (!Sample1080p.empty() && SUCCEEDED(Factory->CreateStream(&Stream)) &&
        SUCCEEDED(Stream->InitializeFromMemory(const_cast<BYTE *>(Sample1080p.data()),
                                               static_cast<DWORD>(Sample1080p.size()))) &&
        SUCCEEDED(Factory->CreateDecoderFromStream(Stream, nullptr, WICDecodeMetadataCacheOnDemand, &Picked))) {
        IWICBitmapDecoderInfo *DInfo = nullptr;
        if (SUCCEEDED(Picked->GetDecoderInfo(&DInfo))) {
            wchar_t Name[128] = {};
            UINT Len = 0;
            if (SUCCEEDED(DInfo->GetFriendlyName(ARRAYSIZE(Name), Name, &Len)))
                R.WicDefaultDecoder1080p = WideToUtf8(Name);
            DInfo->Release();
        }
        Picked->Release();
    }
    if (Stream != nullptr)
        Stream->Release();
    return R;
}

/* ----------------------------------------------------- concurrent benchmark */

static ConcurrencyResult RunConcurrent(const std::string &Name, uint32_t Width, uint32_t Height, const Bytes &Jpeg,
                                       const Bytes &SwRef, const Bytes &AuroraRef, IClassFactory *PluginFactory,
                                       bool UseRegisteredCom, bool HwAvailable, int Threads, int ItersPerThread)
{
    ConcurrencyResult Res;
    Res.Name = Name;
    Res.Width = Width;
    Res.Height = Height;
    Res.Threads = Threads;
    Res.ItersPerThread = ItersPerThread;

    auto RunOne = [&](bool UseAurora, const Bytes &Ref, double *WallMs, int *OutErrors, int *OutMismatches) {
        std::mutex BarrierMtx;
        std::condition_variable BarrierCv;
        int Ready = 0;
        bool Go = false;
        std::atomic<int> Errors{ 0 };
        std::atomic<int> Mismatches{ 0 };
        std::vector<std::thread> Pool;
        Pool.reserve(static_cast<size_t>(Threads));

        for (int t = 0; t < Threads; t++) {
            Pool.emplace_back([&]() {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                IWICImagingFactory *LocalFactory = nullptr;
                const HRESULT fHr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                                     IID_IWICImagingFactory, reinterpret_cast<void **>(&LocalFactory));
                {
                    std::unique_lock<std::mutex> Lk(BarrierMtx);
                    Ready++;
                    BarrierCv.notify_all();
                    BarrierCv.wait(Lk, [&] { return Go; });
                }
                if (FAILED(fHr) || LocalFactory == nullptr) {
                    Errors += ItersPerThread;
                } else {
                    for (int n = 0; n < ItersPerThread; n++) {
                        DecodeOut d = DecodeFromMemory(LocalFactory, PluginFactory, UseAurora, UseRegisteredCom, Jpeg, true);
                        if (FAILED(d.Hr)) {
                            Errors++;
                        } else if (Ref.empty() || d.Pixels.size() != Ref.size() ||
                                   memcmp(d.Pixels.data(), Ref.data(), Ref.size()) != 0) {
                            Mismatches++;
                        }
                    }
                    LocalFactory->Release();
                }
                CoUninitialize();
            });
        }

        {
            std::unique_lock<std::mutex> Lk(BarrierMtx);
            BarrierCv.wait(Lk, [&] { return Ready == Threads; });
        }
        const double Start = NowMs();
        {
            std::lock_guard<std::mutex> Lk(BarrierMtx);
            Go = true;
        }
        BarrierCv.notify_all();
        for (std::thread &th : Pool)
            th.join();
        *WallMs = NowMs() - Start;
        *OutErrors = Errors.load();
        *OutMismatches = Mismatches.load();
    };

    RunOne(false, SwRef, &Res.SwWallMs, &Res.SwErrors, &Res.SwMismatches);

    JPEG_INFO Before{}, After{};
    ReadDriverInfo(&Before);
    RunOne(true, AuroraRef, &Res.AuroraWallMs, &Res.AuroraErrors, &Res.AuroraMismatches);
    ReadDriverInfo(&After);

    Res.HwDecodedDelta = After.Decoded - Before.Decoded;
    Res.HwFailedDelta = After.Failed - Before.Failed;
    Res.HwTimeoutDelta = After.TimedOut - Before.TimedOut;

    const double TotalFrames = static_cast<double>(Threads * ItersPerThread);
    if (Res.SwWallMs > 0.0)
        Res.SwFps = (1000.0 * TotalFrames) / Res.SwWallMs;
    if (Res.AuroraWallMs > 0.0)
        Res.AuroraFps = (1000.0 * TotalFrames) / Res.AuroraWallMs;
    if (Res.AuroraWallMs > 0.0 && Res.SwWallMs > 0.0)
        Res.Speedup = Res.SwWallMs / Res.AuroraWallMs;

    const uint64_t ExpectedHw = HwAvailable ? static_cast<uint64_t>(Threads * ItersPerThread) : 0ull;
    if (Res.SwErrors != 0 || Res.SwMismatches != 0) {
        Res.FailReason = "SW concurrent decode errors/mismatches";
    } else if (Res.AuroraErrors != 0 || Res.AuroraMismatches != 0) {
        Res.FailReason = "Aurora concurrent decode errors/mismatches";
    } else if (Res.HwDecodedDelta != ExpectedHw) {
        Res.FailReason = "unexpected concurrent HW decode count";
    } else if (Res.HwFailedDelta != 0 || Res.HwTimeoutDelta != 0) {
        Res.FailReason = "driver reported failures or timeouts during concurrent burst";
    } else {
        Res.Passed = true;
    }
    return Res;
}

/* ------------------------------------------------------------- JSON builder */

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void JsonAppendf(std::string &Out, const char *Fmt, ...)
{
    char Buf[1024];
    va_list Ap;
    va_start(Ap, Fmt);
    const int Len = vsnprintf(Buf, sizeof(Buf), Fmt, Ap);
    va_end(Ap);
    if (Len > 0)
        Out.append(Buf, static_cast<size_t>(std::min(Len, static_cast<int>(sizeof(Buf) - 1))));
}

static std::string BuildJson(const std::string &PluginMode, const std::string &PluginPath, bool HwAvailable,
                             const JPEG_INFO &InitInfo, const RegistrationProbe &Reg, int BurstFrames, int Threads,
                             int ThreadIters, const std::vector<BenchResult> &Benches,
                             const std::vector<FallbackResult> &Fallbacks,
                             const std::vector<ConcurrencyResult> &Concs, const IdleReleaseResult &Idle,
                             int FailedChecks)
{
    std::string J;
    J.reserve(32768);

    J += "{\n";
    J += "  \"harness\": \"wic-bench\",\n";
    J += "  \"plugin_mode\": \"" + JsonEscape(PluginMode) + "\",\n";
    J += "  \"plugin_path\": \"" + JsonEscape(PluginPath) + "\",\n";
    JsonAppendf(J, "  \"burst_frames\": %d,\n", BurstFrames);
    JsonAppendf(J, "  \"concurrency_threads\": %d,\n", Threads);
    JsonAppendf(J, "  \"concurrency_iters_per_thread\": %d,\n", ThreadIters);
    JsonAppendf(J, "  \"min_hw_pixels\": %u,\n", static_cast<unsigned>(AURORA_JPEG_WIC_MIN_PIXELS));

    J += "  \"driver\": {\n";
    JsonAppendf(J, "    \"hw_available\": %s,\n", HwAvailable ? "true" : "false");
    JsonAppendf(J, "    \"abi\": %u,\n", InitInfo.Abi);
    JsonAppendf(J, "    \"engines\": %u,\n", InitInfo.Engines);
    JsonAppendf(J, "    \"revision\": \"0x%08x\",\n", InitInfo.Revision);
    JsonAppendf(J, "    \"dart_version\": \"0x%x\",\n", InitInfo.DartVersion);
    JsonAppendf(J, "    \"max_bytes\": %u\n", InitInfo.MaxBytes);
    J += "  },\n";

    J += "  \"registration\": {\n";
    JsonAppendf(J, "    \"reg_key_present\": %s,\n", Reg.RegKeyPresent ? "true" : "false");
    J += "    \"inproc_server\": \"" + JsonEscape(Reg.InprocServer) + "\",\n";
    JsonAppendf(J, "    \"wic_component_info_ok\": %s,\n", Reg.WicComponentInfoOk ? "true" : "false");
    J += "    \"wic_friendly_name\": \"" + JsonEscape(Reg.WicFriendlyName) + "\",\n";
    JsonAppendf(J, "    \"wic_enumerated_in_category\": %s,\n", Reg.WicEnumeratedInCategory ? "true" : "false");
    J += "    \"wic_default_decoder_1080p\": \"" + JsonEscape(Reg.WicDefaultDecoder1080p) + "\"\n";
    J += "  },\n";

    J += "  \"benchmarks\": [\n";
    for (size_t i = 0; i < Benches.size(); i++) {
        const BenchResult &b = Benches[i];
        J += "    {\n";
        J += "      \"name\": \"" + JsonEscape(b.Name) + "\",\n";
        JsonAppendf(J, "      \"width\": %u,\n", b.Width);
        JsonAppendf(J, "      \"height\": %u,\n", b.Height);
        J += "      \"subsampling\": \"" + JsonEscape(b.Subsampling) + "\",\n";
        JsonAppendf(J, "      \"jpeg_bytes\": %llu,\n", static_cast<unsigned long long>(b.JpegBytes));
        JsonAppendf(J, "      \"expect_hw\": %s,\n", b.ExpectHw ? "true" : "false");
        JsonAppendf(J, "      \"sw_cold_ms\": %.3f,\n", b.SwColdMs);
        JsonAppendf(J, "      \"aurora_cold_ms\": %.3f,\n", b.AuroraColdMs);
        JsonAppendf(J, "      \"cold_hw_decoded_delta\": %llu,\n", static_cast<unsigned long long>(b.ColdHwDecodedDelta));
        J += "      \"accuracy\": {\n";
        JsonAppendf(J, "        \"size_match\": %s,\n", b.Accuracy.SizeMatch ? "true" : "false");
        JsonAppendf(J, "        \"exact_match\": %s,\n", b.Accuracy.ExactMatch ? "true" : "false");
        JsonAppendf(J, "        \"mae\": %.6f,\n", b.Accuracy.Mae);
        JsonAppendf(J, "        \"mse\": %.6f,\n", b.Accuracy.Mse);
        if (b.Accuracy.HasPsnr)
            JsonAppendf(J, "        \"psnr_db\": %.3f,\n", b.Accuracy.PsnrDb);
        else
            J += "        \"psnr_db\": null,\n";
        JsonAppendf(J, "        \"max_abs_diff\": %d\n", b.Accuracy.MaxAbsDiff);
        J += "      },\n";
        J += "      \"sw_burst\": {\n";
        JsonAppendf(J, "        \"frames\": %d, \"errors\": %d, \"min_ms\": %.3f, \"median_ms\": %.3f, \"p95_ms\": %.3f, \"mean_ms\": %.3f, \"total_ms\": %.3f, \"fps\": %.2f, \"mpix_per_sec\": %.2f\n",
                b.SwBurst.Frames, b.SwBurst.Errors, b.SwBurst.MinMs, b.SwBurst.MedianMs, b.SwBurst.P95Ms,
                b.SwBurst.MeanMs, b.SwBurst.TotalMs, b.SwBurst.Fps, b.SwBurst.MpixPerSec);
        J += "      },\n";
        J += "      \"aurora_burst\": {\n";
        JsonAppendf(J, "        \"frames\": %d, \"errors\": %d, \"min_ms\": %.3f, \"median_ms\": %.3f, \"p95_ms\": %.3f, \"mean_ms\": %.3f, \"total_ms\": %.3f, \"fps\": %.2f, \"mpix_per_sec\": %.2f\n",
                b.AuroraBurst.Frames, b.AuroraBurst.Errors, b.AuroraBurst.MinMs, b.AuroraBurst.MedianMs,
                b.AuroraBurst.P95Ms, b.AuroraBurst.MeanMs, b.AuroraBurst.TotalMs, b.AuroraBurst.Fps,
                b.AuroraBurst.MpixPerSec);
        J += "      },\n";
        JsonAppendf(J, "      \"burst_speedup\": %.3f,\n", b.BurstSpeedup);
        JsonAppendf(J, "      \"burst_hw_decoded_delta\": %llu,\n", static_cast<unsigned long long>(b.BurstHwDecodedDelta));
        JsonAppendf(J, "      \"burst_hw_failed_delta\": %llu,\n", static_cast<unsigned long long>(b.BurstHwFailedDelta));
        JsonAppendf(J, "      \"burst_hw_timeout_delta\": %llu,\n", static_cast<unsigned long long>(b.BurstHwTimeoutDelta));
        JsonAppendf(J, "      \"burst_last_frame_match\": %s,\n", b.BurstLastFrameMatch ? "true" : "false");
        JsonAppendf(J, "      \"passed\": %s,\n", b.Passed ? "true" : "false");
        J += "      \"fail_reason\": \"" + JsonEscape(b.FailReason) + "\"\n";
        J += (i + 1 < Benches.size()) ? "    },\n" : "    }\n";
    }
    J += "  ],\n";

    J += "  \"fallbacks\": [\n";
    for (size_t i = 0; i < Fallbacks.size(); i++) {
        const FallbackResult &f = Fallbacks[i];
        J += "    {\n";
        J += "      \"name\": \"" + JsonEscape(f.Name) + "\",\n";
        J += "      \"kind\": \"" + JsonEscape(f.Kind) + "\",\n";
        JsonAppendf(J, "      \"jpeg_bytes\": %llu,\n", static_cast<unsigned long long>(f.JpegBytes));
        JsonAppendf(J, "      \"sw_hr\": \"0x%08lx\",\n", static_cast<unsigned long>(f.SwHr));
        JsonAppendf(J, "      \"aurora_hr\": \"0x%08lx\",\n", static_cast<unsigned long>(f.AuroraHr));
        JsonAppendf(J, "      \"sw_ms\": %.3f,\n", f.SwMs);
        JsonAppendf(J, "      \"aurora_ms\": %.3f,\n", f.AuroraMs);
        JsonAppendf(J, "      \"hw_decoded_delta\": %llu,\n", static_cast<unsigned long long>(f.HwDecodedDelta));
        JsonAppendf(J, "      \"hw_failed_delta\": %llu,\n", static_cast<unsigned long long>(f.HwFailedDelta));
        JsonAppendf(J, "      \"hw_timeout_delta\": %llu,\n", static_cast<unsigned long long>(f.HwTimeoutDelta));
        JsonAppendf(J, "      \"pixels_compared\": %s,\n", f.PixelsCompared ? "true" : "false");
        JsonAppendf(J, "      \"exact_match\": %s,\n", f.ExactMatch ? "true" : "false");
        JsonAppendf(J, "      \"max_abs_diff\": %d,\n", f.MaxAbsDiff);
        JsonAppendf(J, "      \"passed\": %s,\n", f.Passed ? "true" : "false");
        J += "      \"fail_reason\": \"" + JsonEscape(f.FailReason) + "\"\n";
        J += (i + 1 < Fallbacks.size()) ? "    },\n" : "    }\n";
    }
    J += "  ],\n";

    J += "  \"concurrency\": [\n";
    for (size_t i = 0; i < Concs.size(); i++) {
        const ConcurrencyResult &c = Concs[i];
        J += "    {\n";
        J += "      \"name\": \"" + JsonEscape(c.Name) + "\",\n";
        JsonAppendf(J, "      \"width\": %u, \"height\": %u, \"threads\": %d, \"iters_per_thread\": %d,\n", c.Width, c.Height,
                c.Threads, c.ItersPerThread);
        JsonAppendf(J, "      \"sw_wall_ms\": %.3f, \"aurora_wall_ms\": %.3f,\n", c.SwWallMs, c.AuroraWallMs);
        JsonAppendf(J, "      \"sw_fps\": %.2f, \"aurora_fps\": %.2f, \"speedup\": %.3f,\n", c.SwFps, c.AuroraFps, c.Speedup);
        JsonAppendf(J, "      \"sw_errors\": %d, \"aurora_errors\": %d, \"sw_mismatches\": %d, \"aurora_mismatches\": %d,\n",
                c.SwErrors, c.AuroraErrors, c.SwMismatches, c.AuroraMismatches);
        JsonAppendf(J, "      \"hw_decoded_delta\": %llu, \"hw_failed_delta\": %llu, \"hw_timeout_delta\": %llu,\n",
                static_cast<unsigned long long>(c.HwDecodedDelta), static_cast<unsigned long long>(c.HwFailedDelta),
                static_cast<unsigned long long>(c.HwTimeoutDelta));
        JsonAppendf(J, "      \"passed\": %s,\n", c.Passed ? "true" : "false");
        J += "      \"fail_reason\": \"" + JsonEscape(c.FailReason) + "\"\n";
        J += (i + 1 < Concs.size()) ? "    },\n" : "    }\n";
    }
    J += "  ],\n";

    J += "  \"idle_release\": {\n";
    JsonAppendf(J, "    \"detector_calibrated\": %s,\n", Idle.DetectorCalibrated ? "true" : "false");
    J += "    \"device_object_name\": \"" + JsonEscape(Idle.DeviceObjectName) + "\",\n";
    JsonAppendf(J, "    \"open_handles_while_frame_alive\": %d,\n", Idle.OpenHandlesWhileFrameAlive);
    JsonAppendf(J, "    \"open_handles_post_burst\": %d,\n", Idle.OpenHandlesPostBurst);
    JsonAppendf(J, "    \"open_handles_after_reprobe\": %d,\n", Idle.OpenHandlesAfterReprobe);
    JsonAppendf(J, "    \"dll_can_unload_checked\": %s,\n", Idle.DllCanUnloadChecked ? "true" : "false");
    JsonAppendf(J, "    \"dll_can_unload_ok\": %s,\n", Idle.DllCanUnloadOk ? "true" : "false");
    JsonAppendf(J, "    \"driver_reprobe_ok\": %s,\n", Idle.DriverReprobeOk ? "true" : "false");
    JsonAppendf(J, "    \"final_engines\": %u,\n", Idle.FinalEngines);
    JsonAppendf(J, "    \"total_decoded_delta\": %llu,\n", static_cast<unsigned long long>(Idle.TotalDecodedDelta));
    JsonAppendf(J, "    \"total_failed_delta\": %llu,\n", static_cast<unsigned long long>(Idle.TotalFailedDelta));
    JsonAppendf(J, "    \"total_timeout_delta\": %llu,\n", static_cast<unsigned long long>(Idle.TotalTimeoutDelta));
    JsonAppendf(J, "    \"final_last_reset\": %u,\n", Idle.FinalLastReset);
    JsonAppendf(J, "    \"passed\": %s,\n", Idle.Passed ? "true" : "false");
    J += "    \"fail_reason\": \"" + JsonEscape(Idle.FailReason) + "\"\n";
    J += "  },\n";

    JsonAppendf(J, "  \"failed_checks\": %d,\n", FailedChecks);
    JsonAppendf(J, "  \"overall_passed\": %s\n", FailedChecks == 0 ? "true" : "false");
    J += "}\n";
    return J;
}

/* --------------------------------------------------------------------- main */

static void PrintUsage()
{
    printf("usage: wic-bench.exe [options]\n"
           "  --burst N          warm throughput burst frame count (default: 20)\n"
           "  --threads N        concurrent decode thread count (default: 4)\n"
           "  --thread-iters N   frames per thread in concurrent test (default: 5)\n"
           "  --dll PATH         load AuroraJpegWic.dll from explicit path\n"
           "  --use-registered   instantiate CLSID_AuroraJpegWicDecoder via COM registration\n"
           "  --json-out PATH    write pure JSON report to PATH\n"
           "  --allow-no-hw      do not fail if \\\\.\\AppleJpeg hardware is unavailable\n");
}

int wmain(int Argc, wchar_t **Argv)
{
    typedef HRESULT(STDAPICALLTYPE * FnGetClassObject)(REFCLSID, REFIID, LPVOID *);
    typedef HRESULT(STDAPICALLTYPE * FnCanUnloadNow)();

    int BurstFrames = 20;
    int Threads = 4;
    int ThreadIters = 5;
    bool UseRegisteredCom = false;
    bool AllowNoHw = false;
    std::wstring ExplicitDll;
    std::wstring JsonOutPath;

    setvbuf(stdout, nullptr, _IONBF, 0);
    InitClock();

    for (int i = 1; i < Argc; i++) {
        if (wcscmp(Argv[i], L"--help") == 0 || wcscmp(Argv[i], L"-h") == 0) {
            PrintUsage();
            return 0;
        } else if (wcscmp(Argv[i], L"--burst") == 0 && i + 1 < Argc) {
            BurstFrames = std::max(1, _wtoi(Argv[++i]));
        } else if (wcscmp(Argv[i], L"--threads") == 0 && i + 1 < Argc) {
            Threads = std::max(1, _wtoi(Argv[++i]));
        } else if (wcscmp(Argv[i], L"--thread-iters") == 0 && i + 1 < Argc) {
            ThreadIters = std::max(1, _wtoi(Argv[++i]));
        } else if (wcscmp(Argv[i], L"--dll") == 0 && i + 1 < Argc) {
            ExplicitDll = Argv[++i];
        } else if (wcscmp(Argv[i], L"--use-registered") == 0) {
            UseRegisteredCom = true;
        } else if (wcscmp(Argv[i], L"--json-out") == 0 && i + 1 < Argc) {
            JsonOutPath = Argv[++i];
        } else if (wcscmp(Argv[i], L"--allow-no-hw") == 0) {
            AllowNoHw = true;
        } else {
            fprintf(stderr, "unknown argument: %ls\n", Argv[i]);
            PrintUsage();
            return 99;
        }
    }

    int FailedChecks = 0;
    JPEG_INFO InitInfo{};
    const bool DriverResponded = ReadDriverInfo(&InitInfo);
    const bool HwAvailable = DriverResponded && InitInfo.Engines > 0u;
    if (!HwAvailable && !AllowNoHw) {
        fprintf(stderr, "ERROR: \\\\.\\AppleJpeg unavailable or 0 engines (pass --allow-no-hw for SW-only mode)\n");
        FailedChecks++;
    }

    HandleDetector Detector;
    if (HwAvailable)
        Detector.Calibrate();

    const HRESULT CoHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(CoHr)) {
        fprintf(stderr, "ERROR: CoInitializeEx failed: 0x%08lx\n", static_cast<unsigned long>(CoHr));
        return 100;
    }

    IWICImagingFactory *Factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                                reinterpret_cast<void **>(&Factory)))) {
        fprintf(stderr, "ERROR: CoCreateInstance(CLSID_WICImagingFactory) failed\n");
        CoUninitialize();
        return 101;
    }

    /* Load AuroraJpegWic.dll either via local path or registered COM CLSID. */
    HMODULE PluginModule = nullptr;
    IClassFactory *PluginFactory = nullptr;
    std::string PluginMode = "local_dll";
    std::string PluginPath;

    if (!UseRegisteredCom) {
        std::wstring DllPath = ExplicitDll;
        if (DllPath.empty()) {
            wchar_t ExePath[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, ExePath, ARRAYSIZE(ExePath));
            wchar_t *Slash = wcsrchr(ExePath, L'\\');
            if (Slash != nullptr) {
                Slash[1] = L'\0';
                DllPath = std::wstring(ExePath) + L"AuroraJpegWic.dll";
            }
        }
        PluginModule = LoadLibraryW(DllPath.c_str());
        if (PluginModule != nullptr) {
            PluginPath = WideToUtf8(DllPath);
            const auto GetClass = reinterpret_cast<FnGetClassObject>(
                reinterpret_cast<void *>(GetProcAddress(PluginModule, "DllGetClassObject")));
            if (GetClass == nullptr ||
                FAILED(GetClass(CLSID_AuroraJpegWicDecoder, IID_IClassFactory,
                                reinterpret_cast<void **>(&PluginFactory)))) {
                fprintf(stderr, "ERROR: DllGetClassObject failed for %s\n", PluginPath.c_str());
                Factory->Release();
                CoUninitialize();
                return 102;
            }
        } else if (ExplicitDll.empty()) {
            UseRegisteredCom = true;
        } else {
            fprintf(stderr, "ERROR: LoadLibraryW failed for %ls (err=%lu)\n", DllPath.c_str(), GetLastError());
            Factory->Release();
            CoUninitialize();
            return 102;
        }
    }
    if (UseRegisteredCom) {
        PluginMode = "registered_com";
        IWICBitmapDecoder *TestDec = CreateDecoder(Factory, nullptr, true, true);
        if (TestDec == nullptr) {
            fprintf(stderr, "ERROR: CoCreateInstance(CLSID_AuroraJpegWicDecoder) failed\n");
            Factory->Release();
            CoUninitialize();
            return 103;
        }
        TestDec->Release();
    }

    /* Generate deterministic synthetic test images in memory. */
    struct BenchSpec {
        const char *Name;
        uint32_t Width;
        uint32_t Height;
        uint32_t Sampling;
        const char *SubsamplingName;
    };
    static const BenchSpec kSpecs[] = {
        { "640x480_420",   640,  480,  JpegSampling420,  "4:2:0" },
        { "1920x1080_420", 1920, 1080, JpegSampling420,  "4:2:0" },
        { "1920x1080_444", 1920, 1080, JpegSampling444,  "4:4:4" },
        { "1920x1080_gray",1920, 1080, JpegSamplingGrey, "gray"  },
        { "3840x2160_420", 3840, 2160, JpegSampling420,  "4:2:0" },
        { "3840x2160_444", 3840, 2160, JpegSampling444,  "4:4:4" },
        { "3840x2160_gray",3840, 2160, JpegSamplingGrey, "gray"  },
    };

    std::vector<Bytes> BenchJpegs(ARRAYSIZE(kSpecs));
    for (size_t i = 0; i < ARRAYSIZE(kSpecs); i++) {
        if (!EncodeBaselineJpeg(Factory, kSpecs[i].Width, kSpecs[i].Height, kSpecs[i].Sampling, &BenchJpegs[i])) {
            fprintf(stderr, "ERROR: failed to synthesize baseline JPEG for %s\n", kSpecs[i].Name);
            if (PluginFactory != nullptr)
                PluginFactory->Release();
            Factory->Release();
            CoUninitialize();
            return 104;
        }
    }

    /* Suite 1: Cold decode, pixel accuracy, and warm throughput burst. */
    std::vector<BenchResult> Benches;
    Bytes Ref1080Sw, Ref1080Aurora, Ref4kSw, Ref4kAurora;

    for (size_t i = 0; i < ARRAYSIZE(kSpecs); i++) {
        const BenchSpec &Spec = kSpecs[i];
        const Bytes &Jpeg = BenchJpegs[i];
        const uint64_t Pixels = static_cast<uint64_t>(Spec.Width) * Spec.Height;
        BenchResult R;
        R.Name = Spec.Name;
        R.Width = Spec.Width;
        R.Height = Spec.Height;
        R.Subsampling = Spec.SubsamplingName;
        R.JpegBytes = Jpeg.size();
        R.ExpectHw = (Pixels >= AURORA_JPEG_WIC_MIN_PIXELS);

        DecodeOut SwCold = DecodeFromMemory(Factory, PluginFactory, false, UseRegisteredCom, Jpeg, true);
        JPEG_INFO BeforeCold{}, AfterCold{};
        ReadDriverInfo(&BeforeCold);
        DecodeOut AuCold = DecodeFromMemory(Factory, PluginFactory, true, UseRegisteredCom, Jpeg, true);
        ReadDriverInfo(&AfterCold);

        R.SwColdHr = SwCold.Hr;
        R.AuroraColdHr = AuCold.Hr;
        R.SwColdMs = SwCold.ElapsedMs;
        R.AuroraColdMs = AuCold.ElapsedMs;
        R.ColdHwDecodedDelta = AfterCold.Decoded - BeforeCold.Decoded;
        R.Accuracy = ComparePixels(SwCold.Pixels, AuCold.Pixels);

        if (i == 1) {
            Ref1080Sw = SwCold.Pixels;
            Ref1080Aurora = AuCold.Pixels;
        } else if (i == 4) {
            Ref4kSw = SwCold.Pixels;
            Ref4kAurora = AuCold.Pixels;
        }

        /* Warm burst: SW then Aurora. */
        {
            std::vector<double> Samples;
            Samples.reserve(static_cast<size_t>(BurstFrames));
            int Errs = 0;
            const double T0 = NowMs();
            for (int n = 0; n < BurstFrames; n++) {
                DecodeOut d = DecodeFromMemory(Factory, PluginFactory, false, UseRegisteredCom, Jpeg, false);
                if (FAILED(d.Hr))
                    Errs++;
                Samples.push_back(d.ElapsedMs);
            }
            R.SwBurst = SummarizeBurst(std::move(Samples), NowMs() - T0, Pixels, Errs);
        }
        {
            std::vector<double> Samples;
            Samples.reserve(static_cast<size_t>(BurstFrames));
            int Errs = 0;
            JPEG_INFO B0{}, B1{};
            ReadDriverInfo(&B0);
            const double T0 = NowMs();
            Bytes LastPixels;
            for (int n = 0; n < BurstFrames; n++) {
                const bool Keep = (n + 1 == BurstFrames);
                DecodeOut d = DecodeFromMemory(Factory, PluginFactory, true, UseRegisteredCom, Jpeg, Keep);
                if (FAILED(d.Hr))
                    Errs++;
                Samples.push_back(d.ElapsedMs);
                if (Keep)
                    LastPixels = std::move(d.Pixels);
            }
            const double Total = NowMs() - T0;
            ReadDriverInfo(&B1);
            R.AuroraBurst = SummarizeBurst(std::move(Samples), Total, Pixels, Errs);
            R.BurstHwDecodedDelta = B1.Decoded - B0.Decoded;
            R.BurstHwFailedDelta = B1.Failed - B0.Failed;
            R.BurstHwTimeoutDelta = B1.TimedOut - B0.TimedOut;
            R.BurstLastFrameMatch = (LastPixels.size() == AuCold.Pixels.size() &&
                                     !LastPixels.empty() &&
                                     memcmp(LastPixels.data(), AuCold.Pixels.data(), LastPixels.size()) == 0);
        }
        if (R.AuroraBurst.MeanMs > 0.0 && R.SwBurst.MeanMs > 0.0)
            R.BurstSpeedup = R.SwBurst.MeanMs / R.AuroraBurst.MeanMs;

        const bool ExpectHwActive = R.ExpectHw && HwAvailable;
        const uint64_t WantColdHw = ExpectHwActive ? 1ull : 0ull;
        const uint64_t WantBurstHw = ExpectHwActive ? static_cast<uint64_t>(BurstFrames) : 0ull;

        if (FAILED(R.SwColdHr) || FAILED(R.AuroraColdHr)) {
            R.FailReason = "cold decode failed";
        } else if (SwCold.Width != AuCold.Width || SwCold.Height != AuCold.Height || SwCold.Bpp != AuCold.Bpp ||
                   !R.Accuracy.SizeMatch) {
            R.FailReason = "decoded dimensions/format mismatch";
        } else if (R.ColdHwDecodedDelta != WantColdHw) {
            R.FailReason = "cold HW decode count mismatch";
        } else if (R.BurstHwDecodedDelta != WantBurstHw) {
            R.FailReason = "burst HW decode count mismatch";
        } else if (R.BurstHwFailedDelta != 0 || R.BurstHwTimeoutDelta != 0) {
            R.FailReason = "driver failed or timed out during burst";
        } else if (R.SwBurst.Errors != 0 || R.AuroraBurst.Errors != 0) {
            R.FailReason = "burst frame decode error";
        } else if (!R.BurstLastFrameMatch) {
            R.FailReason = "burst determinism mismatch";
        } else if (ExpectHwActive) {
            if (R.Accuracy.Mae >= 1.0 || R.Accuracy.MaxAbsDiff > 16 ||
                (!R.Accuracy.ExactMatch && R.Accuracy.PsnrDb < 40.0)) {
                R.FailReason = "HW pixel accuracy outside JPEG IDCT tolerance";
            } else {
                R.Passed = true;
            }
        } else {
            if (!R.Accuracy.ExactMatch)
                R.FailReason = "SW-delegated decode was not bit-exact";
            else
                R.Passed = true;
        }
        if (!R.Passed)
            FailedChecks++;
        Benches.push_back(std::move(R));
    }

    /* Suite 2: Progressive, unsupported RGB, truncated, and corrupt fallback cases. */
    struct FallbackSpec {
        const char *Name;
        const char *Kind;
        bool ExpectSuccess;
        Bytes Data;
    };
    std::vector<FallbackSpec> FbSpecs;
    FbSpecs.push_back({ "progressive_1920x1080", "progressive_sof2", true, MakeProgressiveJpeg(1920, 1080) });
    FbSpecs.push_back({ "unsupported_rgb_1920x1080", "rgb_no_jfif", true, MakeUnsupportedRgbJpeg(BenchJpegs[2]) });
    {
        Bytes Trunc(BenchJpegs[1].begin(), BenchJpegs[1].begin() + static_cast<ptrdiff_t>(BenchJpegs[1].size() / 2u));
        FbSpecs.push_back({ "truncated_1920x1080", "truncated_no_eoi", false, std::move(Trunc) });
    }
    FbSpecs.push_back({ "corrupt_marker_1920x1080", "corrupt_midscan_marker", false, MakeCorruptMidScanJpeg(BenchJpegs[1]) });
    FbSpecs.push_back({ "corrupt_header_garbage", "corrupt_header", false, MakeCorruptHeaderGarbage() });

    /* Verify each synthetic fallback exercises its intended pre-HW rejection path. */
    {
        JPEG_PICTURE Pic{};
        size_t Used = 0;
        if (JpegFileHeader(FbSpecs[0].Data.data(), FbSpecs[0].Data.size(), &Pic) != JpegNotSupported ||
            FbSpecs[1].Data.empty() ||
            JpegFileHeader(FbSpecs[1].Data.data(), FbSpecs[1].Data.size(), &Pic) != JpegNotSupported ||
            JpegFileIsWhole(FbSpecs[2].Data.data(), FbSpecs[2].Data.size(), &Pic, &Used) != 0 ||
            JpegFileIsWhole(FbSpecs[3].Data.data(), FbSpecs[3].Data.size(), &Pic, &Used) != 0 ||
            JpegFileHeader(FbSpecs[4].Data.data(), FbSpecs[4].Data.size(), &Pic) != JpegBadStream) {
            fprintf(stderr, "ERROR: synthetic fallback generator self-check failed\n");
            FailedChecks++;
        }
    }

    std::vector<FallbackResult> Fallbacks;
    for (const FallbackSpec &Spec : FbSpecs) {
        FallbackResult F;
        F.Name = Spec.Name;
        F.Kind = Spec.Kind;
        F.JpegBytes = Spec.Data.size();

        DecodeOut Sw = DecodeFromMemory(Factory, PluginFactory, false, UseRegisteredCom, Spec.Data, true);
        JPEG_INFO B0{}, B1{};
        ReadDriverInfo(&B0);
        DecodeOut Au = DecodeFromMemory(Factory, PluginFactory, true, UseRegisteredCom, Spec.Data, true);
        ReadDriverInfo(&B1);

        F.SwHr = Sw.Hr;
        F.AuroraHr = Au.Hr;
        F.SwMs = Sw.ElapsedMs;
        F.AuroraMs = Au.ElapsedMs;
        F.HwDecodedDelta = B1.Decoded - B0.Decoded;
        F.HwFailedDelta = B1.Failed - B0.Failed;
        F.HwTimeoutDelta = B1.TimedOut - B0.TimedOut;

        if (SUCCEEDED(Sw.Hr) && SUCCEEDED(Au.Hr)) {
            const AccuracyStats Acc = ComparePixels(Sw.Pixels, Au.Pixels);
            F.PixelsCompared = true;
            F.ExactMatch = Acc.ExactMatch;
            F.MaxAbsDiff = Acc.MaxAbsDiff;
        }

        if (F.HwDecodedDelta != 0 || F.HwFailedDelta != 0 || F.HwTimeoutDelta != 0) {
            F.FailReason = "fallback case touched HW engine unexpectedly";
        } else if (F.SwHr != F.AuroraHr) {
            F.FailReason = "Aurora HRESULT differed from Windows SW decoder";
        } else if (Spec.ExpectSuccess && (FAILED(F.AuroraHr) || !F.ExactMatch)) {
            F.FailReason = "expected exact SW fallback decode";
        } else if (F.PixelsCompared && !F.ExactMatch) {
            F.FailReason = "fallback pixels differed from Windows SW decoder";
        } else {
            F.Passed = true;
        }
        if (!F.Passed)
            FailedChecks++;
        Fallbacks.push_back(std::move(F));
    }

    /* Suite 3: Multi-threaded concurrent decode (4 threads on 1080p and 4K). */
    std::vector<ConcurrencyResult> Concs;
    Concs.push_back(RunConcurrent("1920x1080_420_mt", 1920, 1080, BenchJpegs[1], Ref1080Sw, Ref1080Aurora, PluginFactory,
                                  UseRegisteredCom, HwAvailable, Threads, ThreadIters));
    Concs.push_back(RunConcurrent("3840x2160_420_mt", 3840, 2160, BenchJpegs[4], Ref4kSw, Ref4kAurora, PluginFactory,
                                  UseRegisteredCom, HwAvailable, Threads, ThreadIters));
    for (const ConcurrencyResult &c : Concs) {
        if (!c.Passed)
            FailedChecks++;
    }

    /* Probe COM/WIC registration after benchmarks so cold timings stay cold. */
    const RegistrationProbe Reg = ProbeRegistration(Factory, BenchJpegs[1]);
    if (UseRegisteredCom && PluginPath.empty())
        PluginPath = Reg.InprocServer;

    /* Suite 4: Post-burst idle handle release & power-down readiness (J12 / J24). */
    IdleReleaseResult Idle;
    Idle.DetectorCalibrated = Detector.Calibrated;
    Idle.DeviceObjectName = WideToUtf8(Detector.TargetName);

    {
        /* Keep an Aurora frame + cached decoded picture alive (partial rect) to verify J12 handle close. */
        IWICStream *Stream = nullptr;
        IWICBitmapDecoder *Decoder = nullptr;
        IWICBitmapFrameDecode *Frame = nullptr;
        if (SUCCEEDED(Factory->CreateStream(&Stream)) &&
            SUCCEEDED(Stream->InitializeFromMemory(const_cast<BYTE *>(BenchJpegs[1].data()),
                                                   static_cast<DWORD>(BenchJpegs[1].size()))) &&
            (Decoder = CreateDecoder(Factory, PluginFactory, true, UseRegisteredCom)) != nullptr &&
            SUCCEEDED(Decoder->Initialize(Stream, WICDecodeMetadataCacheOnDemand)) &&
            SUCCEEDED(Decoder->GetFrame(0, &Frame))) {
            const WICRect TopHalf = { 0, 0, 1920, 540 };
            Bytes Tmp(1920u * 540u * 3u);
            Frame->CopyPixels(&TopHalf, 1920u * 3u, static_cast<UINT>(Tmp.size()), Tmp.data());
            if (Detector.Calibrated)
                Idle.OpenHandlesWhileFrameAlive = Detector.CountOpen();
        }
        if (Frame != nullptr)
            Frame->Release();
        if (Decoder != nullptr)
            Decoder->Release();
        if (Stream != nullptr)
            Stream->Release();
    }

    if (PluginFactory != nullptr) {
        PluginFactory->Release();
        PluginFactory = nullptr;
    }
    if (PluginModule != nullptr) {
        const auto CanUnload = reinterpret_cast<FnCanUnloadNow>(
            reinterpret_cast<void *>(GetProcAddress(PluginModule, "DllCanUnloadNow")));
        Idle.DllCanUnloadChecked = true;
        Idle.DllCanUnloadOk = (CanUnload != nullptr && CanUnload() == S_OK);
        if (Idle.DllCanUnloadOk) {
            FreeLibrary(PluginModule);
            PluginModule = nullptr;
        }
    }

    Sleep(100);
    if (Detector.Calibrated)
        Idle.OpenHandlesPostBurst = Detector.CountOpen();

    JPEG_INFO FinalInfo{};
    Idle.DriverReprobeOk = ReadDriverInfo(&FinalInfo);
    if (Detector.Calibrated)
        Idle.OpenHandlesAfterReprobe = Detector.CountOpen();

    Idle.FinalEngines = FinalInfo.Engines;
    Idle.TotalDecodedDelta = FinalInfo.Decoded - InitInfo.Decoded;
    Idle.TotalFailedDelta = FinalInfo.Failed - InitInfo.Failed;
    Idle.TotalTimeoutDelta = FinalInfo.TimedOut - InitInfo.TimedOut;
    Idle.FinalLastReset = FinalInfo.LastReset;

    if (Idle.DllCanUnloadChecked && !Idle.DllCanUnloadOk) {
        Idle.FailReason = "DllCanUnloadNow returned S_FALSE (leaked COM object)";
    } else if (HwAvailable && !Idle.DetectorCalibrated) {
        Idle.FailReason = "NT handle detector calibration failed";
    } else if (HwAvailable &&
               (Idle.OpenHandlesWhileFrameAlive != 0 || Idle.OpenHandlesPostBurst != 0 ||
                Idle.OpenHandlesAfterReprobe != 0)) {
        Idle.FailReason = "leaked \\Device\\AppleJpeg handle prevents idle power-down";
    } else if (HwAvailable &&
               (!Idle.DriverReprobeOk || Idle.FinalEngines == 0u || Idle.TotalFailedDelta != 0 ||
                Idle.TotalTimeoutDelta != 0 || Idle.FinalLastReset != 0)) {
        Idle.FailReason = "driver health regressed after benchmark burst";
    } else {
        Idle.Passed = true;
    }
    if (!Idle.Passed)
        FailedChecks++;

    Factory->Release();
    CoUninitialize();

    /* Print concise human-readable report. */
    printf("=== AuroraJpegWic Benchmark & Verification Harness ===\n");
    printf("Plugin: %s (%s)\n", PluginMode.c_str(), PluginPath.empty() ? "COM" : PluginPath.c_str());
    printf("Driver: hw=%s engines=%u rev=0x%08x dart=0x%x max_bytes=%u\n", HwAvailable ? "yes" : "no",
           InitInfo.Engines, InitInfo.Revision, InitInfo.DartVersion, InitInfo.MaxBytes);
    printf("Registration: reg_key=%s wic_info=%s category_enum=%s default_1080p=\"%s\"\n",
           Reg.RegKeyPresent ? "yes" : "no", Reg.WicComponentInfoOk ? "yes" : "no",
           Reg.WicEnumeratedInCategory ? "yes" : "no", Reg.WicDefaultDecoder1080p.c_str());
    if (!Reg.InprocServer.empty())
        printf("  InprocServer32: %s\n", Reg.InprocServer.c_str());

    printf("\n[1] Cold Decode, Warm Throughput (burst=%d), and Pixel Accuracy\n", BurstFrames);
    printf("%-16s %6s %7s %7s %8s %8s %7s %7s %7s %7s %6s %4s %4s %s\n", "Case", "KB", "SWCold", "HWCold",
           "SWMean", "HWMean", "SWFPS", "HWFPS", "Speed", "PSNR", "MAE", "MaxD", "HW#", "Status");
    for (const BenchResult &b : Benches) {
        char PsnrStr[16];
        if (b.Accuracy.HasPsnr)
            snprintf(PsnrStr, sizeof(PsnrStr), "%.2f", b.Accuracy.PsnrDb);
        else
            snprintf(PsnrStr, sizeof(PsnrStr), "exact");
        printf("%-16s %6.1f %7.2f %7.2f %8.2f %8.2f %7.1f %7.1f %6.2fx %7s %6.3f %4d %4llu %s%s%s\n",
               b.Name.c_str(), static_cast<double>(b.JpegBytes) / 1024.0, b.SwColdMs, b.AuroraColdMs,
               b.SwBurst.MeanMs, b.AuroraBurst.MeanMs, b.SwBurst.Fps, b.AuroraBurst.Fps, b.BurstSpeedup, PsnrStr,
               b.Accuracy.Mae, b.Accuracy.MaxAbsDiff, static_cast<unsigned long long>(b.BurstHwDecodedDelta),
               b.Passed ? "PASS" : "FAIL", b.FailReason.empty() ? "" : " - ", b.FailReason.c_str());
    }

    printf("\n[2] Progressive, Unsupported, Truncated & Corrupt Fallback\n");
    printf("%-26s %7s %-10s %-10s %5s %5s %6s %s\n", "Case", "KB", "SW_HR", "AU_HR", "HW#", "Fail#", "Exact",
           "Status");
    for (const FallbackResult &f : Fallbacks) {
        printf("%-26s %7.1f 0x%08lx 0x%08lx %5llu %5llu %6s %s%s%s\n", f.Name.c_str(),
               static_cast<double>(f.JpegBytes) / 1024.0, static_cast<unsigned long>(f.SwHr),
               static_cast<unsigned long>(f.AuroraHr), static_cast<unsigned long long>(f.HwDecodedDelta),
               static_cast<unsigned long long>(f.HwFailedDelta),
               f.PixelsCompared ? (f.ExactMatch ? "yes" : "no") : "n/a", f.Passed ? "PASS" : "FAIL",
               f.FailReason.empty() ? "" : " - ", f.FailReason.c_str());
    }

    printf("\n[3] Multi-Threaded Concurrent Decode (%d threads x %d iters = %d frames)\n", Threads, ThreadIters,
           Threads * ThreadIters);
    printf("%-18s %9s %9s %8s %8s %7s %5s %5s %s\n", "Case", "SWWallMs", "HWWallMs", "SWFPS", "HWFPS", "Speed",
           "Diff", "HW#", "Status");
    for (const ConcurrencyResult &c : Concs) {
        printf("%-18s %9.2f %9.2f %8.1f %8.1f %6.2fx %5d %5llu %s%s%s\n", c.Name.c_str(), c.SwWallMs,
               c.AuroraWallMs, c.SwFps, c.AuroraFps, c.Speedup, c.AuroraMismatches,
               static_cast<unsigned long long>(c.HwDecodedDelta), c.Passed ? "PASS" : "FAIL",
               c.FailReason.empty() ? "" : " - ", c.FailReason.c_str());
    }

    printf("\n[4] Post-Burst Idle Handle Release & Power-Down Readiness\n");
    printf("  Handle detector calibrated: %s (%s)\n", Idle.DetectorCalibrated ? "yes" : "no",
           Idle.DeviceObjectName.empty() ? "n/a" : Idle.DeviceObjectName.c_str());
    printf("  Open handles: frame_alive=%d post_burst=%d post_reprobe=%d\n", Idle.OpenHandlesWhileFrameAlive,
           Idle.OpenHandlesPostBurst, Idle.OpenHandlesAfterReprobe);
    printf("  DllCanUnloadNow: %s | Driver reprobe: %s (engines=%u decoded_delta=%llu failed=%llu timed_out=%llu reset=%u)\n",
           Idle.DllCanUnloadChecked ? (Idle.DllCanUnloadOk ? "S_OK" : "S_FALSE") : "skipped(COM)",
           Idle.DriverReprobeOk ? "ok" : "fail", Idle.FinalEngines,
           static_cast<unsigned long long>(Idle.TotalDecodedDelta),
           static_cast<unsigned long long>(Idle.TotalFailedDelta),
           static_cast<unsigned long long>(Idle.TotalTimeoutDelta), Idle.FinalLastReset);
    printf("  Status: %s%s%s\n", Idle.Passed ? "PASS" : "FAIL", Idle.FailReason.empty() ? "" : " - ",
           Idle.FailReason.c_str());

    printf("\nSUMMARY: %s (%d failed checks)\n", FailedChecks == 0 ? "PASS" : "FAIL", FailedChecks);

    const std::string Json = BuildJson(PluginMode, PluginPath, HwAvailable, InitInfo, Reg, BurstFrames, Threads,
                                       ThreadIters, Benches, Fallbacks, Concs, Idle, FailedChecks);
    printf("\n--- JSON BEGIN ---\n%s--- JSON END ---\n", Json.c_str());

    if (!JsonOutPath.empty()) {
        FILE *OutFile = _wfopen(JsonOutPath.c_str(), L"wb");
        if (OutFile != nullptr) {
            fwrite(Json.data(), 1, Json.size(), OutFile);
            fclose(OutFile);
        } else {
            fprintf(stderr, "ERROR: failed to write JSON output to %ls\n", JsonOutPath.c_str());
            FailedChecks++;
        }
    }

    return FailedChecks == 0 ? 0 : std::min(FailedChecks, 125);
}
