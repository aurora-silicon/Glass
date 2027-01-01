/* SPDX-License-Identifier: MIT */
/*
 * mft-decode-test.exe DLL CLIP_DIR LOG - AuroraProResDec.dll on a Mac, the points of FAILURE-MODES.md.
 *
 * The plug-in is registered for this process only; with "-" for DLL the clips are played with the decoder Windows finds. CLIP_DIR has the output of make-clips.py: clips.txt, NAME.mov, and
 * NAME.ref with the picture another decoder gets, as P010. Exit code 0: all passed, 1: failures, 2: no engine here.
 */

#include <windows.h>
#include <io.h>
#include <initguid.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <propvarutil.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "AuroraProResDec.h"

static FILE *g_Log;
static std::mutex g_LogLock;
static int g_Passed, g_Failed;
static const double kGood = 50.0;       /* dB of 10 bits; one chroma row off or cut bits stay far below */

static void Say(const char *Format, ...)
{
    std::lock_guard<std::mutex> Hold(g_LogLock);
    char Line[600];
    va_list Args;

    va_start(Args, Format);
    vsnprintf(Line, sizeof(Line), Format, Args);
    va_end(Args);
    puts(Line);
    fflush(stdout);
    if (g_Log != nullptr) {
        fprintf(g_Log, "%s\n", Line);
        fflush(g_Log);
        FlushFileBuffers(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(g_Log))));
    }
}

static bool Check(bool Good, const char *Name, const char *What, HRESULT hr = S_OK)
{
    {
        std::lock_guard<std::mutex> Hold(g_LogLock);
        (Good ? g_Passed : g_Failed)++;
    }
    Say("%s %s: %s (0x%08lx)", Good ? "PASS" : "FAIL", Name, What, static_cast<unsigned long>(hr));
    return Good;
}

template <class T> struct Ref {
    T *p = nullptr;
    Ref() = default;
    ~Ref() { Reset(); }
    Ref(const Ref &) = delete;
    Ref &operator=(const Ref &) = delete;
    void Reset()
    {
        if (p != nullptr)
            p->Release();
        p = nullptr;
    }
    T **Out()
    {
        Reset();
        return &p;
    }
    T *operator->() const { return p; }
};

/* One line of clips.txt: name, what to expect, its frame, size, frames, colours (H.273), reference frames */
struct Clip {
    std::string Name, Expect;
    unsigned At, Width, Height, Frames, Primaries, Transfer, Matrix, References;
    std::vector<uint8_t> Reference;
    std::vector<size_t> Offsets;
    std::wstring File;

    const uint16_t *Picture(unsigned Frame, unsigned &W, unsigned &H) const
    {
        if (Frame >= Offsets.size())
            return nullptr;
        const uint32_t *Head = reinterpret_cast<const uint32_t *>(&Reference[Offsets[Frame]]);

        W = Head[0];
        H = Head[1];
        return reinterpret_cast<const uint16_t *>(Head + 2);
    }
};

static bool Load(const std::wstring &Dir, std::vector<Clip> &Clips)
{
    char Name[64], Expect[32];
    Clip c;
    FILE *List = _wfopen((Dir + L"\\clips.txt").c_str(), L"r");

    if (List == nullptr)
        return false;
    while (fscanf(List, "%63s %31s %u %u %u %u %u %u %u %u", Name, Expect, &c.At, &c.Width, &c.Height, &c.Frames,
                  &c.Primaries, &c.Transfer, &c.Matrix, &c.References) == 10) {
        const std::wstring Wide(Name, Name + strlen(Name));

        c.Name = Name;
        c.Expect = Expect;
        c.File = Dir + L"\\" + Wide + L".mov";
        c.Reference.clear();
        c.Offsets.clear();
        if (FILE *In = c.References != 0 ? _wfopen((Dir + L"\\" + Wide + L".ref").c_str(), L"rb") : nullptr) {
            fseek(In, 0, SEEK_END);
            c.Reference.resize(static_cast<size_t>(ftell(In)));
            fseek(In, 0, SEEK_SET);
            if (fread(c.Reference.data(), 1, c.Reference.size(), In) != c.Reference.size())
                c.Reference.clear();
            fclose(In);
            for (size_t At = 0; At + 8 <= c.Reference.size();) {
                const uint32_t *Head = reinterpret_cast<const uint32_t *>(&c.Reference[At]);

                c.Offsets.push_back(At);
                At += 8 + static_cast<size_t>(Head[0]) * Head[1] * 3;
            }
        }
        if (c.Offsets.size() != c.References) {
            Say("FAIL %s: its reference is damaged", Name);
            fclose(List);
            return false;
        }
        Clips.push_back(c);
    }
    fclose(List);
    return !Clips.empty();
}

/* A picture out of a buffer, tight, as 10-bit numbers in 16 (P010) or 8 bits (NV12). */
struct Shown {
    std::vector<uint8_t> Bytes;
    unsigned Sample = 0;
    LONGLONG Time = 0;
    double Ms = 0;
};

/* P010's worse one of luma and chroma against the reference. */
static double Quality(const Shown &s, const uint16_t *Reference, unsigned W, unsigned H)
{
    double Worst = 1000.0;
    const size_t Luma = static_cast<size_t>(W) * H, All = Luma + Luma / 2;

    if (s.Bytes.size() != All * s.Sample)
        return 0.0;
    for (int Plane = 0; Plane < 2; Plane++) {
        const size_t From = Plane == 0 ? 0 : Luma, To = Plane == 0 ? Luma : All;
        double Sum = 0;

        for (size_t i = From; i < To; i++) {
            const double Want = Reference[i] / 64.0;
            const double Got = s.Sample == 2 ? reinterpret_cast<const uint16_t *>(s.Bytes.data())[i] / 64.0
                                             : s.Bytes[i] * 4.0;

            Sum += (Want - Got) * (Want - Got);
        }
        if (Sum > 0)
            Worst = fmin(Worst, 10.0 * log10(1023.0 * 1023.0 * static_cast<double>(To - From) / Sum));
    }
    return Worst;
}

static HRESULT Take(IMFSample *Sample, unsigned W, unsigned H, unsigned Bytes, unsigned Stride, Shown &To)
{
    Ref<IMFMediaBuffer> Buffer;
    Ref<IMF2DBuffer> Flat;
    BYTE *First = nullptr;
    LONG Pitch = static_cast<LONG>(Stride);
    DWORD Length = 0;
    HRESULT hr = Sample->GetBufferByIndex(0, Buffer.Out());

    if (FAILED(hr))
        return hr;
    To.Sample = Bytes;
    To.Bytes.resize(static_cast<size_t>(W) * Bytes * (H + H / 2));
    Sample->GetSampleTime(&To.Time);
    if (SUCCEEDED(Buffer->QueryInterface(IID_IMF2DBuffer, reinterpret_cast<void **>(Flat.Out())))) {
        /* The tight copy Windows makes itself: tells whether the plug-in put the chroma where Windows expects it. */
        if (FAILED(hr = Flat->GetContiguousLength(&Length)))
            return hr;
        if (Length != To.Bytes.size())
            return MF_E_INVALIDMEDIATYPE;
        return Flat->ContiguousCopyTo(To.Bytes.data(), Length);
    }
    if (FAILED(hr = Buffer->Lock(&First, nullptr, &Length)))
        return hr;
    if (Length < static_cast<size_t>(Pitch) * (H + H / 2))
        hr = MF_E_BUFFERTOOSMALL;
    for (unsigned y = 0; SUCCEEDED(hr) && y < H + H / 2; y++)
        memcpy(&To.Bytes[static_cast<size_t>(y) * W * Bytes], First + static_cast<size_t>(y) * Pitch, W * Bytes);
    Buffer->Unlock();
    return hr;
}

/* -------------------------------------------- as a player: source reader */

static HRESULT Open(const Clip &c, const GUID &Format, bool Talk, IMFSourceReader **Out)
{
    Ref<IMFMediaType> Native, Want;
    GUID Subtype{};
    HRESULT hr = MFCreateSourceReaderFromURL(c.File.c_str(), nullptr, Out);

    if (FAILED(hr))
        return hr;
    if (SUCCEEDED((*Out)->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, Native.Out())) &&
        SUCCEEDED(Native->GetGUID(MF_MT_SUBTYPE, &Subtype)) && Talk) {
        UINT32 W = 0, H = 0, Box = 0;
        wchar_t Text[40];

        StringFromGUID2(Subtype, Text, 40);
        MFGetAttributeSize(Native.p, MF_MT_FRAME_SIZE, &W, &H);
        Native->GetBlobSize(MF_MT_MPEG4_SAMPLE_DESCRIPTION, &Box);
        Say("     %s: Windows calls it %ls, size %ux%u, sample description %u bytes", c.Name.c_str(), Text, W, H, Box);
    }
    if (FAILED(hr = MFCreateMediaType(Want.Out())) ||
        FAILED(hr = Want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(hr = Want->SetGUID(MF_MT_SUBTYPE, Format)))
        return hr;
    return (*Out)->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, Want.p);
}

struct Now {
    UINT32 Width = 0, Height = 0, Stride = 0, Primaries = 0, Transfer = 0, Matrix = 0;
    MFVideoArea Area{};
};

static HRESULT Current(IMFSourceReader *Reader, unsigned Bytes, Now &n)
{
    Ref<IMFMediaType> Type;
    HRESULT hr = Reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), Type.Out());

    if (FAILED(hr))
        return hr;
    MFGetAttributeSize(Type.p, MF_MT_FRAME_SIZE, &n.Width, &n.Height);
    n.Stride = MFGetAttributeUINT32(Type.p, MF_MT_DEFAULT_STRIDE, n.Width * Bytes);
    n.Primaries = MFGetAttributeUINT32(Type.p, MF_MT_VIDEO_PRIMARIES, 0);
    n.Transfer = MFGetAttributeUINT32(Type.p, MF_MT_TRANSFER_FUNCTION, 0);
    n.Matrix = MFGetAttributeUINT32(Type.p, MF_MT_YUV_MATRIX, 0);
    Type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8 *>(&n.Area), sizeof(n.Area), nullptr);
    return S_OK;
}

/* The next picture; S_FALSE at the end of the file. */
static HRESULT Next(IMFSourceReader *Reader, unsigned Bytes, Now &n, Shown &To)
{
    LARGE_INTEGER Start, End, Rate;

    QueryPerformanceFrequency(&Rate);
    QueryPerformanceCounter(&Start);
    for (int Tries = 0; Tries < 200; Tries++) {
        Ref<IMFSample> Sample;
        DWORD Flags = 0;
        LONGLONG Time = 0;
        HRESULT hr = Reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &Flags,
                                        &Time, Sample.Out());

        if (FAILED(hr) || (Flags & MF_SOURCE_READERF_ERROR) != 0)
            return FAILED(hr) ? hr : E_FAIL;
        if ((Flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0 && FAILED(hr = Current(Reader, Bytes, n)))
            return hr;
        if (Sample.p != nullptr) {
            QueryPerformanceCounter(&End);
            hr = Take(Sample.p, n.Width, n.Height, Bytes, n.Stride, To);
            To.Ms = static_cast<double>(End.QuadPart - Start.QuadPart) * 1000.0 / static_cast<double>(Rate.QuadPart);
            return hr;
        }
        if ((Flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0)
            return S_FALSE;
    }
    return E_ABORT;
}

static bool Play(const Clip &c, const GUID &Format, unsigned Bytes, bool Talk, std::string &Why)
{
    Ref<IMFSourceReader> Reader;
    unsigned Shows = 0, Wrong = 0;
    double Worst = 1000.0, Ms = 0;
    Shown s;
    Now n;
    char Text[300];
    HRESULT hr = Open(c, Format, Talk, Reader.Out());

    if (SUCCEEDED(hr))
        hr = Current(Reader.p, Bytes, n);
    if (c.Expect == "refuse") {
        if (SUCCEEDED(hr))
            hr = Next(Reader.p, Bytes, n, s);
        snprintf(Text, sizeof(Text), "refused with 0x%08lx", static_cast<unsigned long>(hr));
        Why = Text;
        return FAILED(hr);
    }
    if (FAILED(hr)) {
        snprintf(Text, sizeof(Text), "not opened, 0x%08lx", static_cast<unsigned long>(hr));
        Why = Text;
        return false;
    }
    const Now First = n;

    /* References name the frames that must come, in their order; a dropped one is not in them. */
    while ((hr = Next(Reader.p, Bytes, n, s)) == S_OK) {
        unsigned W = 0, H = 0;
        const uint16_t *Want = c.Picture(Shows, W, H);

        if (Want != nullptr) {
            const double q = W == n.Width && H == n.Height ? Quality(s, Want, W, H) : 0.0;

            Worst = fmin(Worst, q);
            if (q < kGood - (Bytes == 1 ? 3.0 : 0.0)) {
                Wrong++;
                if (Talk)
                    Say("     %s: picture %u at %.3f s is %ux%u, %.1f dB", c.Name.c_str(), Shows,
                        static_cast<double>(s.Time) / 1e7, n.Width, n.Height, q);
            }
        }
        Ms += s.Ms;
        Shows++;
    }
    snprintf(Text, sizeof(Text),
             "%u of %u pictures, %u wrong, worst %.1f dB, %.2f ms each, last call 0x%08lx, first type %ux%u row %u colours %u/%u/%u "
             "aperture %ldx%ld",
             Shows, c.Frames, Wrong, Worst, Shows != 0 ? Ms / Shows : 0.0, static_cast<unsigned long>(hr), First.Width,
             First.Height, First.Stride, First.Primaries, First.Transfer, First.Matrix, First.Area.Area.cx,
             First.Area.Area.cy);
    Why = Text;
    return hr == S_FALSE && Shows == c.Frames && Wrong == 0 && First.Width == ((c.Width + 1) & ~1u) &&
           First.Height == ((c.Height + 1) & ~1u) && First.Primaries == c.Primaries && First.Transfer == c.Transfer &&
           First.Matrix == c.Matrix;
}

static bool Seek(const Clip &c, std::string &Why)
{
    Ref<IMFSourceReader> Reader;
    Shown s;
    Now n;
    HRESULT hr = Open(c, MFVideoFormat_P010, false, Reader.Out());
    char Text[200];

    if (FAILED(hr) || FAILED(hr = Current(Reader.p, 2, n)) || FAILED(hr = Next(Reader.p, 2, n, s)))
        goto Bad;
    for (const unsigned To : { 9u, 2u, 7u, 0u }) {
        /* the middle of the frame, 24 a second */
        PROPVARIANT At;
        unsigned W, H;

        InitPropVariantFromInt64((static_cast<LONGLONG>(To) * 2 + 1) * 10000000 / 48, &At);
        if (FAILED(hr = Reader->SetCurrentPosition(GUID_NULL, At)))
            goto Bad;
        /* Windows may begin earlier; every picture has to fit its own time. */
        for (;;) {
            if ((hr = Next(Reader.p, 2, n, s)) != S_OK)
                goto Bad;
            const unsigned Frame = static_cast<unsigned>((s.Time * 24 + 5000000) / 10000000);
            const uint16_t *Want = c.Picture(Frame, W, H);
            const double q = Want != nullptr ? Quality(s, Want, W, H) : 0.0;

            if (q < kGood || Frame > To) {
                snprintf(Text, sizeof(Text), "to frame %u: got the time of frame %u, %.1f dB", To, Frame, q);
                Why = Text;
                return false;
            }
            if (Frame == To)
                break;
        }
    }
    Why = "4 jumps, each picture fits its time";
    return true;
Bad:
    snprintf(Text, sizeof(Text), "stopped with 0x%08lx", static_cast<unsigned long>(hr));
    Why = Text;
    return false;
}

/* --------------------------------------------- the plug-in by hand */

static HRESULT Compressed(const Clip &c, IMFMediaType **Type, IMFSample **Sample)
{
    Ref<IMFSourceReader> Reader;
    DWORD Flags = 0;
    HRESULT hr = MFCreateSourceReaderFromURL(c.File.c_str(), nullptr, Reader.Out());

    if (FAILED(hr) ||
        FAILED(hr = Reader->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, Type)) ||
        FAILED(hr = Reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, *Type)))
        return hr;
    for (int i = 0; i < 20 && *Sample == nullptr && SUCCEEDED(hr); i++)
        hr = Reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &Flags, nullptr, Sample);
    return FAILED(hr) ? hr : *Sample != nullptr ? S_OK : E_FAIL;
}

static HRESULT OneBuffer(IMFSample *Of, IMFMediaBuffer *Buffer)
{
    const HRESULT hr = Of->RemoveAllBuffers();

    return FAILED(hr) ? hr : Of->AddBuffer(Buffer);
}

/* The compressed frame cut into three buffers with padding behind it. */
static HRESULT Cut(IMFSample *From, IMFSample *To)
{
    Ref<IMFMediaBuffer> All;
    BYTE *Bytes = nullptr;
    DWORD Length = 0;
    HRESULT hr = From->ConvertToContiguousBuffer(All.Out());

    if (FAILED(hr) || FAILED(hr = All->Lock(&Bytes, nullptr, &Length)))
        return hr;
    std::vector<uint8_t> Copy(Bytes, Bytes + Length);

    All->Unlock();
    Copy.resize(Length + 5000u, 0xa5);
    const size_t Cuts[] = { 0, 3, Length / 2u, Copy.size() };

    for (int i = 0; i < 3 && SUCCEEDED(hr); i++) {
        Ref<IMFMediaBuffer> Part;
        const DWORD Size = static_cast<DWORD>(Cuts[i + 1] - Cuts[i]);

        if (SUCCEEDED(hr = MFCreateMemoryBuffer(Size, Part.Out())) && SUCCEEDED(hr = Part->Lock(&Bytes, nullptr, nullptr))) {
            memcpy(Bytes, &Copy[Cuts[i]], Size);
            Part->Unlock();
            Part->SetCurrentLength(Size);
            hr = To->AddBuffer(Part.p);
        }
    }
    return hr;
}

static void ByHand(IClassFactory *Factory, const Clip &c)
{
    Ref<IMFTransform> Mft;
    Ref<IMFMediaType> In, Out;
    Ref<IMFSample> Frame, Parts, Picture;
    MFT_OUTPUT_DATA_BUFFER Data{};
    MFT_OUTPUT_STREAM_INFO Info{};
    DWORD Status = 0;
    unsigned W = 0, H = 0;
    const uint16_t *Want = c.Picture(0, W, H);
    HRESULT hr = Compressed(c, In.Out(), Frame.Out());

    if (SUCCEEDED(hr))
        hr = Factory->CreateInstance(nullptr, IID_IMFTransform, reinterpret_cast<void **>(Mft.Out()));
    if (SUCCEEDED(hr))
        hr = Mft->SetInputType(0, In.p, 0);
    if (SUCCEEDED(hr))
        hr = Mft->GetOutputAvailableType(0, 0, Out.Out());
    if (!Check(SUCCEEDED(hr) && Want != nullptr, "by hand", "the plug-in takes the file's type", hr))
        return;
    MFCreateSample(Picture.Out());
    MFCreateSample(Parts.Out());
    Check(Mft->ProcessInput(0, Frame.p, 0) == MF_E_TRANSFORM_TYPE_NOT_SET, "by hand", "no frame before an output type");

    /* P7: buffers with their own row length, then plain ones; the wide row is the program's wish. */
    for (const unsigned Kind : { 0u, 1u, 2u, 3u }) {
        static const char *const Names[] = { "2D buffer", "plain buffer", "plain buffer with long rows", "short buffer" };
        Ref<IMFMediaBuffer> Buffer;
        Shown s;
        const unsigned Row = Kind == 2 ? W * 2 + 512 : W * 2;
        char Text[160];

        hr = Out->SetUINT32(MF_MT_DEFAULT_STRIDE, Row);
        if (SUCCEEDED(hr))
            hr = Mft->SetOutputType(0, Out.p, 0);
        if (SUCCEEDED(hr))
            hr = Mft->GetOutputStreamInfo(0, &Info);
        if (SUCCEEDED(hr))
            hr = Kind == 0 ? MFCreate2DMediaBuffer(W, H, MFVideoFormat_P010.Data1, FALSE, Buffer.Out())
                           : MFCreateMemoryBuffer(Info.cbSize - (Kind == 3 ? 2 : 0), Buffer.Out());
        if (SUCCEEDED(hr))
            hr = OneBuffer(Picture.p, Buffer.p);
        if (SUCCEEDED(hr))
            hr = Mft->ProcessInput(0, Frame.p, 0);
        Data = {};
        Data.pSample = Picture.p;
        if (SUCCEEDED(hr))
            hr = Mft->ProcessOutput(0, 1, &Data, &Status);
        if (Kind == 3) {
            Check(hr == MF_E_BUFFERTOOSMALL, Names[Kind], "refused, nothing written past it", hr);
            hr = MFCreateMemoryBuffer(Info.cbSize, Buffer.Out());
            if (SUCCEEDED(hr))
                hr = OneBuffer(Picture.p, Buffer.p);
            Data = {};
            Data.pSample = Picture.p;
            if (SUCCEEDED(hr))
                hr = Mft->ProcessOutput(0, 1, &Data, &Status);
            if (SUCCEEDED(hr))
                hr = Take(Picture.p, W, H, 2, Row, s);
            Check(SUCCEEDED(hr) && Quality(s, Want, W, H) >= kGood, Names[Kind], "the same frame in a larger one", hr);
            continue;
        }
        if (SUCCEEDED(hr))
            hr = Take(Picture.p, W, H, 2, Row, s);
        const double q = SUCCEEDED(hr) ? Quality(s, Want, W, H) : 0.0;

        snprintf(Text, sizeof(Text), "%.1f dB, %lu bytes asked for", q, static_cast<unsigned long>(Info.cbSize));
        Check(q >= kGood, Names[Kind], Text, hr);
    }

    /* P4, P7: types that must not be taken */
    {
        Ref<IMFMediaType> Odd;
        const UINT32 Fields = MFGetAttributeUINT32(In.p, MF_MT_INTERLACE_MODE, MFVideoInterlace_Unknown);

        In->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_FieldInterleavedUpperFirst);
        Check(Mft->SetInputType(0, In.p, MFT_SET_TYPE_TEST_ONLY) == MF_E_INVALIDMEDIATYPE, "by hand",
              "interlaced by its attribute: refused");
        In->SetUINT32(MF_MT_INTERLACE_MODE, Fields);
        hr = Mft->GetOutputAvailableType(0, 0, Odd.Out());
        if (SUCCEEDED(hr))
            hr = Odd->SetUINT32(MF_MT_DEFAULT_STRIDE, 0x7ffffffe);
        Check(SUCCEEDED(hr) && Mft->SetOutputType(0, Odd.p, MFT_SET_TYPE_TEST_ONLY) == MF_E_INVALIDMEDIATYPE, "by hand",
              "a row length beyond 32 bits: refused", hr);
    }

    /* P13, P11 */
    {
        Ref<IMFMediaBuffer> Buffer;
        Shown s;

        Out->SetUINT32(MF_MT_DEFAULT_STRIDE, W * 2);
        hr = Mft->SetOutputType(0, Out.p, 0);
        if (SUCCEEDED(hr))
            hr = Cut(Frame.p, Parts.p);
        if (SUCCEEDED(hr))
            hr = Mft->ProcessInput(0, Parts.p, 0);
        Check(SUCCEEDED(hr) && Mft->ProcessInput(0, Parts.p, 0) == MF_E_NOTACCEPTING, "by hand", "one frame at a time", hr);
        if (SUCCEEDED(hr))
            hr = MFCreateMemoryBuffer(W * 2 * (H + H / 2), Buffer.Out());
        if (SUCCEEDED(hr))
            hr = OneBuffer(Picture.p, Buffer.p);
        Data = {};
        Data.pSample = Picture.p;
        if (SUCCEEDED(hr))
            hr = Mft->ProcessOutput(0, 1, &Data, &Status);
        if (SUCCEEDED(hr))
            hr = Take(Picture.p, W, H, 2, W * 2, s);
        Check(SUCCEEDED(hr) && Quality(s, Want, W, H) >= kGood, "by hand", "a frame in three buffers with padding behind it", hr);
        hr = Mft->ProcessInput(0, Frame.p, 0);
        Mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        Check(SUCCEEDED(hr) && Mft->ProcessOutput(0, 1, &Data, &Status) == MF_E_TRANSFORM_NEED_MORE_INPUT, "by hand",
              "a flush drops the frame that waits", hr);
    }

    /* P18 */
    {
        Ref<IMFSample> Empty;

        hr = MFCreateSample(Empty.Out());
        if (SUCCEEDED(hr))
            hr = Mft->ProcessInput(0, Empty.p, 0);
        Check(SUCCEEDED(hr) && FAILED(Mft->ProcessOutput(0, 1, &Data, &Status)), "by hand", "a frame without a buffer", hr);
        hr = Mft->ProcessInput(0, Frame.p, 0);
        if (SUCCEEDED(hr))
            hr = Mft->ProcessOutput(0, 1, &Data, &Status);
        Check(SUCCEEDED(hr), "by hand", "the next one is shown", hr);
    }
}

static bool Registered(IMFTransform *Mft, IClassFactory *Factory)
{
    std::vector<MFT_REGISTER_TYPE_INFO> In;
    MFT_REGISTER_TYPE_INFO Out[] = { { MFMediaType_Video, MFVideoFormat_P010 }, { MFMediaType_Video, MFVideoFormat_NV12 } };

    for (DWORD i = 0;; i++) {
        Ref<IMFMediaType> Type;
        MFT_REGISTER_TYPE_INFO Info{};

        if (FAILED(Mft->GetInputAvailableType(0, i, Type.Out())))
            break;
        Type->GetGUID(MF_MT_MAJOR_TYPE, &Info.guidMajorType);
        Type->GetGUID(MF_MT_SUBTYPE, &Info.guidSubtype);
        In.push_back(Info);
    }
    const HRESULT hr = MFTRegisterLocal(Factory, MFT_CATEGORY_VIDEO_DECODER, L"Aurora ProRes Decoder", MFT_ENUM_FLAG_SYNCMFT,
                                        static_cast<UINT32>(In.size()), In.data(), 2, Out);

    return Check(SUCCEEDED(hr) && !In.empty(), "plug-in", "registered for this process", hr);
}

int wmain(int Count, wchar_t **Args)
{
    typedef HRESULT(STDAPICALLTYPE * GET_CLASS)(REFCLSID, REFIID, LPVOID *);
    std::vector<Clip> Clips;
    Ref<IClassFactory> Factory;
    const Clip *Main = nullptr;
    std::string Why;
    HMODULE Module;
    HRESULT hr;

    if (Count != 4) {
        fputs("usage: mft-decode-test DLL CLIP_DIR LOG\n", stderr);
        return 1;
    }
    g_Log = _wfopen(Args[3], L"w");
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION)) || !Load(Args[2], Clips)) {
        Say("FAIL start: no Media Foundation or no clips");
        return 1;
    }
    if (wcscmp(Args[1], L"-") == 0) {
        for (const Clip &c : Clips) {
            if (c.Expect == "play") {
                const bool Good = Play(c, MFVideoFormat_P010, 2, true, Why);

                Check(Good, c.Name.c_str(), Why.c_str());
            }
        }
        Say("RESULT %d passed, %d failed, decoder of the system", g_Passed, g_Failed);
        return g_Failed == 0 ? 0 : 1;
    }
    Module = LoadLibraryW(Args[1]);
    const GET_CLASS GetClass = Module != nullptr
                                   ? reinterpret_cast<GET_CLASS>(reinterpret_cast<void *>(GetProcAddress(Module, "DllGetClassObject")))
                                   : nullptr;

    hr = GetClass != nullptr ? GetClass(CLSID_AuroraProResDecoder, IID_IClassFactory, reinterpret_cast<void **>(Factory.Out()))
                             : HRESULT_FROM_WIN32(GetLastError());
    if (!Check(SUCCEEDED(hr), "plug-in", "loaded", hr))
        return 1;
    {
        Ref<IMFTransform> Mft;

        hr = Factory->CreateInstance(nullptr, IID_IMFTransform, reinterpret_cast<void **>(Mft.Out()));
        if (FAILED(hr)) {                               /* P3 */
            Say("RESULT no engine or driver, the plug-in is not created (0x%08lx)", static_cast<unsigned long>(hr));
            return 2;
        }
        if (!Registered(Mft.p, Factory.p))
            return 1;
    }
    for (const Clip &c : Clips) {
        Say("start %s", c.Name.c_str());
        const bool Good = Play(c, MFVideoFormat_P010, 2, true, Why);

        Check(Good, c.Name.c_str(), Why.c_str());
        if (c.Name == "hq")
            Main = &c;
    }
    if (Main != nullptr) {
        std::vector<std::thread> Readers;

        Say("start NV12");
        const bool Eight = Play(*Main, MFVideoFormat_NV12, 1, true, Why);

        Check(Eight, "NV12", Why.c_str());
        Say("start seeks");
        const bool Jumps = Seek(*Main, Why);

        Check(Jumps, "seeks", Why.c_str());
        Say("start by hand");
        ByHand(Factory.p, *Main);
        Say("start four readers");
        for (int i = 0; i < 4; i++) {
            Readers.emplace_back([Main, i] {
                std::string Mine;
                char Name[20];
                bool Good = true;

                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                for (int Round = 0; Round < 5 && Good; Round++)
                    Good = Play(*Main, i % 2 == 0 ? MFVideoFormat_P010 : MFVideoFormat_NV12, i % 2 == 0 ? 2 : 1, false, Mine);
                snprintf(Name, sizeof(Name), "reader %d", i);
                Check(Good, Name, Mine.c_str());
                CoUninitialize();
            });
        }
        for (std::thread &t : Readers)
            t.join();
    } else {
        Check(false, "clips", "clip hq is missing");
    }
    MFTUnregisterLocal(Factory.p);
    Say("RESULT %d passed, %d failed", g_Passed, g_Failed);
    return g_Failed == 0 ? 0 : 1;
}
