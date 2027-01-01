/* SPDX-License-Identifier: MIT */
/*
 * AuroraJpegWic.dll - JPEG pictures for Windows programs, decoded by the JPEG
 * engine (AppleJpeg.sys). It wraps the JPEG decoder of Windows and takes over
 * the pixels of large pictures only. What can go wrong: FAILURE-MODES.md.
 */

#include <windows.h>
#include <initguid.h>
#include <wincodec.h>
#include <wincodecsdk.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

extern "C" {
#include "../AppleJpegClient.h"
#include "JpegPixels.h"
}
#include "AuroraJpegWic.h"

/* Public interfaces of Windows 7 and 8.1 that the headers of llvm-mingw do not have. */
static const GUID IID_SourceTransform = { 0x3b16811b, 0x6a43, 0x4ec9, { 0xb7, 0x13, 0x3d, 0x5a, 0x0c, 0x13, 0xb9, 0x40 } };
static const GUID IID_PlanarTransform = { 0x3aff9cce, 0xbe95, 0x4303, { 0xb9, 0x27, 0xe7, 0xd1, 0x6f, 0xf4, 0xa6, 0x13 } };
static const GUID IID_Progress = { 0x64c1024e, 0xc3cf, 0x4462, { 0x80, 0x78, 0x88, 0xc2, 0xb1, 0x1c, 0x46, 0xd9 } };
static const GUID IID_JpegTables = { 0x8939f66e, 0xc46a, 0x4c21, { 0xa9, 0xd1, 0x98, 0xb3, 0x27, 0xce, 0x16, 0x79 } };

struct Plane {
    WICPixelFormatGUID Format;
    BYTE *Buffer;
    UINT Stride;
    UINT Bytes;
};
struct PlaneDescription {
    WICPixelFormatGUID Format;
    UINT Width;
    UINT Height;
};
enum PlanarOptions { PlanarDefault = 0, PlanarPreserveSubsampling = 1 };

struct SourceTransform : public IUnknown {              /* IWICBitmapSourceTransform */
    virtual HRESULT STDMETHODCALLTYPE CopyPixels(const WICRect *Rect, UINT Width, UINT Height, WICPixelFormatGUID *Format,
                                                 WICBitmapTransformOptions Turn, UINT Stride, UINT Bytes, BYTE *To) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetClosestSize(UINT *Width, UINT *Height) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetClosestPixelFormat(WICPixelFormatGUID *Format) = 0;
    virtual HRESULT STDMETHODCALLTYPE DoesSupportTransform(WICBitmapTransformOptions Turn, BOOL *Supported) = 0;
};
struct PlanarTransform : public IUnknown {              /* IWICPlanarBitmapSourceTransform */
    virtual HRESULT STDMETHODCALLTYPE DoesSupportTransform(UINT *Width, UINT *Height, WICBitmapTransformOptions Turn,
                                                           PlanarOptions Options, const WICPixelFormatGUID *Formats,
                                                           PlaneDescription *Planes, UINT Count, BOOL *Supported) = 0;
    virtual HRESULT STDMETHODCALLTYPE CopyPixels(const WICRect *Rect, UINT Width, UINT Height,
                                                 WICBitmapTransformOptions Turn, PlanarOptions Options,
                                                 const Plane *Planes, UINT Count) = 0;
};

struct Progress : public IUnknown {                     /* IWICBitmapCodecProgressNotification */
    virtual HRESULT STDMETHODCALLTYPE RegisterProgressNotification(void *Call, void *Context, DWORD Flags) = 0;
};
struct JpegTables : public IUnknown {                   /* IWICJpegFrameDecode; only handed on, so no types */
    virtual HRESULT STDMETHODCALLTYPE DoesSupportIndexing(BOOL *Supported) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIndexing(int Options, UINT Interval) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearIndexing() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAcHuffmanTable(UINT Scan, UINT Index, void *Table) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDcHuffmanTable(UINT Scan, UINT Index, void *Table) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetQuantizationTable(UINT Scan, UINT Index, void *Table) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetFrameHeader(void *Header) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetScanHeader(UINT Scan, void *Header) = 0;
    virtual HRESULT STDMETHODCALLTYPE CopyScan(UINT Scan, UINT At, UINT Bytes, BYTE *To, UINT *Done) = 0;
    virtual HRESULT STDMETHODCALLTYPE CopyMinimalStream(UINT At, UINT Bytes, BYTE *To, UINT *Done) = 0;
};

static HMODULE g_Module;
static std::atomic<long> g_Objects{0};
static std::atomic<long> g_TimeOuts{0};                 /* of the engine, one after another (J5) */

static const long kMaxTimeOuts = 3;
static const uint32_t kMaxBytes = 256u * 1024u * 1024u - 64u;       /* what the driver takes */

template <class T> class Ref {
public:
    Ref() = default;
    ~Ref() { Reset(); }
    Ref(const Ref &) = delete;
    Ref &operator=(const Ref &) = delete;
    void Reset(T *To = nullptr)
    {
        if (To != nullptr)
            To->AddRef();
        if (p != nullptr)
            p->Release();
        p = To;
    }
    T **Out()
    {
        Reset();
        return &p;
    }
    void **OutVoid() { return reinterpret_cast<void **>(Out()); }
    T *operator->() const { return p; }
    T *Get() const { return p; }
    explicit operator bool() const { return p != nullptr; }

private:
    T *p = nullptr;
};

/* Reference count, and the count that keeps the DLL loaded. */
template <class... Interfaces> class Object : public Interfaces... {
public:
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(++m_Refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const long Left = --m_Refs;

        if (Left == 0)
            delete this;
        return static_cast<ULONG>(Left);
    }

protected:
    Object() { g_Objects++; }
    virtual ~Object() { g_Objects--; }

private:
    std::atomic<long> m_Refs{1};
};

/* ------------------------------------------------------------- stream */

/* The program's stream, and the lock for everybody who reads it. */
class Source final : public Object<IUnknown> {
public:
    explicit Source(IStream *Stream) { Real.Reset(Stream); }
    STDMETHODIMP QueryInterface(REFIID, void **Out) override
    {
        if (Out == nullptr)
            return E_POINTER;
        *Out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT ReadAt(ULONGLONG At, void *To, ULONG Bytes, ULONG *Done)
    {
        std::lock_guard<std::mutex> Hold(Lock);
        LARGE_INTEGER Move;
        HRESULT hr;

        *Done = 0;
        Move.QuadPart = static_cast<LONGLONG>(At);
        hr = Real->Seek(Move, STREAM_SEEK_SET, nullptr);
        return SUCCEEDED(hr) ? Real->Read(To, Bytes, Done) : hr;
    }

    Ref<IStream> Real;
    std::mutex Lock;
};

/* The same stream with a position of its own (J7). */
class View final : public Object<IStream> {
public:
    View(Source *From, ULONGLONG At) : m_At(At) { m_From.Reset(From); }

    STDMETHODIMP QueryInterface(REFIID Iid, void **Out) override
    {
        if (Out == nullptr)
            return E_POINTER;
        *Out = nullptr;
        if (!IsEqualIID(Iid, IID_IUnknown) && !IsEqualIID(Iid, IID_ISequentialStream) && !IsEqualIID(Iid, IID_IStream))
            return E_NOINTERFACE;
        *Out = static_cast<IStream *>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP Read(void *To, ULONG Bytes, ULONG *Done) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        ULONG Got = 0;
        const HRESULT hr = m_From->ReadAt(m_At, To, Bytes, &Got);

        m_At += Got;
        if (Done != nullptr)
            *Done = Got;
        return hr;
    }
    STDMETHODIMP Write(const void *Data, ULONG Bytes, ULONG *Done) override
    {
        return There([&] { return m_From->Real->Write(Data, Bytes, Done); });
    }
    STDMETHODIMP Seek(LARGE_INTEGER Move, DWORD Origin, ULARGE_INTEGER *Now) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        ULONGLONG From = 0;

        if (Origin == STREAM_SEEK_CUR) {
            From = m_At;
        } else if (Origin == STREAM_SEEK_END) {
            std::lock_guard<std::mutex> HoldReal(m_From->Lock);
            ULARGE_INTEGER End;
            const LARGE_INTEGER None{};
            const HRESULT hr = m_From->Real->Seek(None, STREAM_SEEK_END, &End);

            if (FAILED(hr))
                return hr;
            From = End.QuadPart;
        } else if (Origin != STREAM_SEEK_SET) {
            return STG_E_INVALIDFUNCTION;
        }
        if (Move.QuadPart < 0 && static_cast<ULONGLONG>(-(Move.QuadPart + 1)) >= From)
            return STG_E_INVALIDFUNCTION;
        if (Move.QuadPart > 0 && From > static_cast<ULONGLONG>(INT64_MAX - Move.QuadPart))
            return STG_E_INVALIDFUNCTION;
        m_At = From + static_cast<ULONGLONG>(Move.QuadPart);
        if (Now != nullptr)
            Now->QuadPart = m_At;
        return S_OK;
    }
    STDMETHODIMP SetSize(ULARGE_INTEGER Bytes) override
    {
        return There([&] { return m_From->Real->SetSize(Bytes); });
    }
    STDMETHODIMP CopyTo(IStream *To, ULARGE_INTEGER Bytes, ULARGE_INTEGER *Read, ULARGE_INTEGER *Written) override
    {
        return There([&] { return m_From->Real->CopyTo(To, Bytes, Read, Written); });
    }
    STDMETHODIMP Commit(DWORD Flags) override { return m_From->Real->Commit(Flags); }
    STDMETHODIMP Revert() override { return m_From->Real->Revert(); }
    STDMETHODIMP LockRegion(ULARGE_INTEGER At, ULARGE_INTEGER Bytes, DWORD Type) override
    {
        return m_From->Real->LockRegion(At, Bytes, Type);
    }
    STDMETHODIMP UnlockRegion(ULARGE_INTEGER At, ULARGE_INTEGER Bytes, DWORD Type) override
    {
        return m_From->Real->UnlockRegion(At, Bytes, Type);
    }
    STDMETHODIMP Stat(STATSTG *Stat, DWORD Flags) override
    {
        std::lock_guard<std::mutex> Hold(m_From->Lock);

        return m_From->Real->Stat(Stat, Flags);
    }
    STDMETHODIMP Clone(IStream **Out) override
    {
        if (Out == nullptr)
            return E_POINTER;
        std::lock_guard<std::mutex> Hold(m_Lock);
        *Out = new (std::nothrow) View(m_From.Get(), m_At);
        return *Out != nullptr ? S_OK : E_OUTOFMEMORY;
    }

private:
    /* Runs a call of the real stream at this view's position and keeps the one it ends at. */
    template <class Call> HRESULT There(Call Do)
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        std::lock_guard<std::mutex> HoldReal(m_From->Lock);
        LARGE_INTEGER Move;
        ULARGE_INTEGER Now;
        HRESULT hr;

        Move.QuadPart = static_cast<LONGLONG>(m_At);
        if (FAILED(hr = m_From->Real->Seek(Move, STREAM_SEEK_SET, nullptr)))
            return hr;
        hr = Do();
        Move.QuadPart = 0;
        if (SUCCEEDED(m_From->Real->Seek(Move, STREAM_SEEK_CUR, &Now)))
            m_At = Now.QuadPart;
        return hr;
    }

    Ref<Source> m_From;
    std::mutex m_Lock;                                  /* always taken before the source's */
    ULONGLONG m_At;
};

/* ------------------------------------------------------------ picture */

/* True only when \\.\AppleJpeg exists and has at least one live engine (J2, J12, J17). */
static bool EngineAvailable()
{
    JPEG_INFO Info{};
    HANDLE Device;
    bool Ready;

    if (g_TimeOuts >= kMaxTimeOuts)
        return false;
    Device = AppleJpegOpen();
    if (Device == INVALID_HANDLE_VALUE)
        return false;
    Ready = AppleJpegInfo(Device, &Info) && Info.Engines != 0u;
    CloseHandle(Device);
    return Ready;
}

/* Can the engine decode this? Reads the headers only, more of the file each time until they are complete. */
static bool HeaderFits(Source *From, ULONGLONG At)
{
    std::vector<uint8_t> Data;

    for (ULONG Bytes = 0x10000; Bytes <= 0x400000; Bytes *= 4) {
        JPEG_PICTURE Picture;
        ULONG Done = 0;

        Data.resize(Bytes);
        if (FAILED(From->ReadAt(At, Data.data(), Bytes, &Done)))
            return false;
        switch (JpegFileHeader(Data.data(), Done, &Picture)) {
        case JpegOk:
            return static_cast<uint64_t>(Picture.Width) * Picture.Height >= AURORA_JPEG_WIC_MIN_PIXELS;
        case JpegBadStream:
            if (Done < Bytes)
                return false;
            break;
        default:
            return false;
        }
    }
    return false;
}

/* One decoded picture, in the two planes of the engine. */
class Picture {
public:
    bool Valid() const { return m_Data != nullptr; }
    void Drop() { m_Data.reset(); }
    const JPEG_PIXELS &Pixels() const { return m_Pixels; }

    /* False if the engine cannot do it, for whatever reason. */
    bool Decode(Source *From, ULONGLONG At, UINT Width, UINT Height, bool Grey)
    {
        std::unique_ptr<uint8_t[]> File;
        JPEG_PICTURE Format;
        JPEG_PLANES Planes;
        JPEG_ROWS Rows;
        uint32_t Sampling;
        uint64_t Bytes;
        size_t FileBytes = 0, Used = 0;
        HANDLE Device;
        DWORD Error;
        BOOL Done;

        /* Without an engine the file need not be read. Closed again: reading can take long (J12). */
        if (!EngineAvailable())
            return false;
        if (!ReadAll(From, At, &File, &FileBytes) ||
            !JpegFileIsWhole(File.get(), FileBytes, &Format, &Used) || Format.Width != Width ||
            Format.Height != Height || (Format.Sampling == JpegSamplingGrey) != Grey)
            return false;
        Sampling = Format.Sampling == JpegSamplingGrey ? static_cast<uint32_t>(JpegSampling420) : Format.Sampling;
        JpegVisibleRows(&Format, Sampling, &Rows);
        Planes.LumaStride = (Rows.LumaBytes + 63u) & ~63u;
        Planes.ChromaStride = (Rows.ChromaBytes + 63u) & ~63u;
        Bytes = static_cast<uint64_t>(Planes.LumaStride) * Rows.LumaRows;
        Planes.ChromaOffset = static_cast<uint32_t>(Bytes);
        Bytes += static_cast<uint64_t>(Planes.ChromaStride) * Rows.ChromaRows;
        if (Bytes > kMaxBytes)
            return false;
        Device = AppleJpegOpen();
        if (Device == INVALID_HANDLE_VALUE)
            return false;
        m_Data.reset(new (std::nothrow) uint8_t[static_cast<size_t>(Bytes)]);
        if (!Valid()) {
            CloseHandle(Device);
            return false;
        }
        Done = AppleJpegDecode(Device, File.get(), static_cast<uint32_t>(Used), Sampling, &Planes, m_Data.get(),
                               static_cast<uint32_t>(Bytes), nullptr);
        Error = GetLastError();
        CloseHandle(Device);
        if (!Done) {
            if (Error == ERROR_SEM_TIMEOUT)             /* what STATUS_IO_TIMEOUT becomes */
                g_TimeOuts++;
            Drop();
            return false;
        }
        g_TimeOuts = 0;
        m_Pixels.Picture = Format;
        m_Pixels.Luma = m_Data.get();
        m_Pixels.LumaStride = Planes.LumaStride;
        m_Pixels.Chroma = m_Data.get() + Planes.ChromaOffset;
        m_Pixels.ChromaStride = Planes.ChromaStride;
        return true;
    }

private:
    static bool ReadAll(Source *From, ULONGLONG At, std::unique_ptr<uint8_t[]> *File, size_t *Bytes)
    {
        STATSTG Stat;
        size_t Size;

        {
            std::lock_guard<std::mutex> Hold(From->Lock);
            if (FAILED(From->Real->Stat(&Stat, STATFLAG_NONAME)))
                return false;
        }
        if (Stat.cbSize.QuadPart <= At || Stat.cbSize.QuadPart - At > kMaxBytes)
            return false;
        Size = static_cast<size_t>(Stat.cbSize.QuadPart - At);
        File->reset(new (std::nothrow) uint8_t[Size]);
        if (!*File)
            return false;
        while (*Bytes < Size) {
            ULONG Done = 0;

            if (FAILED(From->ReadAt(At + *Bytes, File->get() + *Bytes, static_cast<ULONG>(Size - *Bytes), &Done)))
                return false;
            if (Done == 0)
                break;
            *Bytes += Done;
        }
        return *Bytes != 0;
    }

    std::unique_ptr<uint8_t[]> m_Data;
    JPEG_PIXELS m_Pixels{};
};

/* -------------------------------------------------------------- frame */

/* Everything a program can ask for leads back here (J15), so nothing is handed out that is not wrapped. */
class Frame final : public Object<IWICBitmapFrameDecode, SourceTransform, PlanarTransform, IWICMetadataBlockReader,
                                  Progress, JpegTables> {
public:
    Frame(IWICBitmapFrameDecode *Windows, Source *From, ULONGLONG At) : m_At(At)
    {
        WICPixelFormatGUID Format;

        m_Windows.Reset(Windows);
        m_From.Reset(From);
        Windows->QueryInterface(IID_SourceTransform, m_Transform.OutVoid());
        Windows->QueryInterface(IID_PlanarTransform, m_Planar.OutVoid());
        Windows->QueryInterface(IID_IWICMetadataBlockReader, m_Blocks.OutVoid());
        Windows->QueryInterface(IID_Progress, m_Progress.OutVoid());
        Windows->QueryInterface(IID_JpegTables, m_Tables.OutVoid());
        if (FAILED(Windows->GetSize(&m_Width, &m_Height)) || FAILED(Windows->GetPixelFormat(&Format)))
            return;
        m_Grey = IsEqualGUID(Format, GUID_WICPixelFormat8bppGray) != FALSE;
        m_Ours = (m_Grey || IsEqualGUID(Format, GUID_WICPixelFormat24bppBGR)) &&
                 static_cast<uint64_t>(m_Width) * m_Height >= AURORA_JPEG_WIC_MIN_PIXELS;
    }

    STDMETHODIMP QueryInterface(REFIID Iid, void **Out) override
    {
        if (Out == nullptr)
            return E_POINTER;
        *Out = nullptr;
        if (IsEqualIID(Iid, IID_IUnknown) || IsEqualIID(Iid, IID_IWICBitmapSource) ||
            IsEqualIID(Iid, IID_IWICBitmapFrameDecode)) {
            *Out = static_cast<IWICBitmapFrameDecode *>(this);
        } else if (IsEqualIID(Iid, IID_SourceTransform) && m_Transform) {
            *Out = static_cast<SourceTransform *>(this);
        } else if (IsEqualIID(Iid, IID_PlanarTransform) && m_Planar) {
            *Out = static_cast<PlanarTransform *>(this);
        } else if (IsEqualIID(Iid, IID_IWICMetadataBlockReader) && m_Blocks) {
            *Out = static_cast<IWICMetadataBlockReader *>(this);
        } else if (IsEqualIID(Iid, IID_Progress) && m_Progress) {
            *Out = static_cast<Progress *>(this);
        } else if (IsEqualIID(Iid, IID_JpegTables) && m_Tables) {
            *Out = static_cast<JpegTables *>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return Object::AddRef(); }
    STDMETHODIMP_(ULONG) Release() override { return Object::Release(); }

    STDMETHODIMP GetSize(UINT *Width, UINT *Height) override { return m_Windows->GetSize(Width, Height); }
    STDMETHODIMP GetPixelFormat(WICPixelFormatGUID *Format) override { return m_Windows->GetPixelFormat(Format); }
    STDMETHODIMP GetResolution(double *X, double *Y) override { return m_Windows->GetResolution(X, Y); }
    STDMETHODIMP CopyPalette(IWICPalette *Palette) override { return m_Windows->CopyPalette(Palette); }
    STDMETHODIMP GetMetadataQueryReader(IWICMetadataQueryReader **Out) override
    {
        return m_Windows->GetMetadataQueryReader(Out);
    }
    STDMETHODIMP GetColorContexts(UINT Count, IWICColorContext **Contexts, UINT *Actual) override
    {
        return m_Windows->GetColorContexts(Count, Contexts, Actual);
    }
    STDMETHODIMP GetThumbnail(IWICBitmapSource **Out) override { return m_Windows->GetThumbnail(Out); }

    /* IWICMetadataBlockReader: a program that saves the picture copies its metadata with this. */
    STDMETHODIMP GetContainerFormat(GUID *Format) override { return m_Blocks->GetContainerFormat(Format); }
    STDMETHODIMP GetCount(UINT *Count) override { return m_Blocks->GetCount(Count); }
    STDMETHODIMP GetReaderByIndex(UINT Index, IWICMetadataReader **Out) override { return m_Blocks->GetReaderByIndex(Index, Out); }
    STDMETHODIMP GetEnumerator(IEnumUnknown **Out) override { return m_Blocks->GetEnumerator(Out); }

    /* IWICBitmapCodecProgressNotification: no calls come while the engine decodes, which takes a few milliseconds. */
    STDMETHODIMP RegisterProgressNotification(void *Call, void *Context, DWORD Flags) override
    {
        return m_Progress->RegisterProgressNotification(Call, Context, Flags);
    }

    /* IWICJpegFrameDecode */
    STDMETHODIMP DoesSupportIndexing(BOOL *Supported) override { return m_Tables->DoesSupportIndexing(Supported); }
    STDMETHODIMP SetIndexing(int Options, UINT Interval) override { return m_Tables->SetIndexing(Options, Interval); }
    STDMETHODIMP ClearIndexing() override { return m_Tables->ClearIndexing(); }
    STDMETHODIMP GetAcHuffmanTable(UINT Scan, UINT Index, void *Table) override { return m_Tables->GetAcHuffmanTable(Scan, Index, Table); }
    STDMETHODIMP GetDcHuffmanTable(UINT Scan, UINT Index, void *Table) override { return m_Tables->GetDcHuffmanTable(Scan, Index, Table); }
    STDMETHODIMP GetQuantizationTable(UINT Scan, UINT Index, void *Table) override
    {
        return m_Tables->GetQuantizationTable(Scan, Index, Table);
    }
    STDMETHODIMP GetFrameHeader(void *Header) override { return m_Tables->GetFrameHeader(Header); }
    STDMETHODIMP GetScanHeader(UINT Scan, void *Header) override { return m_Tables->GetScanHeader(Scan, Header); }
    STDMETHODIMP CopyScan(UINT Scan, UINT At, UINT Bytes, BYTE *To, UINT *Done) override
    {
        return m_Tables->CopyScan(Scan, At, Bytes, To, Done);
    }
    STDMETHODIMP CopyMinimalStream(UINT At, UINT Bytes, BYTE *To, UINT *Done) override
    {
        return m_Tables->CopyMinimalStream(At, Bytes, To, Done);
    }

    STDMETHODIMP CopyPixels(const WICRect *Rect, UINT Stride, UINT Bytes, BYTE *To) override
    {
        return Deliver(Rect, Stride, Bytes, To) ? S_OK : m_Windows->CopyPixels(Rect, Stride, Bytes, To);
    }

    /* IWICBitmapSourceTransform */
    STDMETHODIMP CopyPixels(const WICRect *Rect, UINT Width, UINT Height, WICPixelFormatGUID *Format,
                            WICBitmapTransformOptions Turn, UINT Stride, UINT Bytes, BYTE *To) override
    {
        const bool Plain = Width == m_Width && Height == m_Height && Turn == WICBitmapTransformRotate0 &&
                           (Format == nullptr || IsEqualGUID(*Format, m_Grey ? GUID_WICPixelFormat8bppGray
                                                                             : GUID_WICPixelFormat24bppBGR));

        return Plain && Deliver(Rect, Stride, Bytes, To)
                   ? S_OK
                   : m_Transform->CopyPixels(Rect, Width, Height, Format, Turn, Stride, Bytes, To);
    }
    STDMETHODIMP GetClosestSize(UINT *Width, UINT *Height) override { return m_Transform->GetClosestSize(Width, Height); }
    STDMETHODIMP GetClosestPixelFormat(WICPixelFormatGUID *Format) override
    {
        return m_Transform->GetClosestPixelFormat(Format);
    }
    STDMETHODIMP DoesSupportTransform(WICBitmapTransformOptions Turn, BOOL *Supported) override
    {
        return m_Transform->DoesSupportTransform(Turn, Supported);
    }

    /* IWICPlanarBitmapSourceTransform */
    STDMETHODIMP DoesSupportTransform(UINT *Width, UINT *Height, WICBitmapTransformOptions Turn, PlanarOptions Options,
                                      const WICPixelFormatGUID *Formats, PlaneDescription *Planes, UINT Count,
                                      BOOL *Supported) override
    {
        return m_Planar->DoesSupportTransform(Width, Height, Turn, Options, Formats, Planes, Count, Supported);
    }
    STDMETHODIMP CopyPixels(const WICRect *Rect, UINT Width, UINT Height, WICBitmapTransformOptions Turn,
                            PlanarOptions Options, const Plane *Planes, UINT Count) override
    {
        PlaneDescription Colour{};
        const bool Plain = Width == m_Width && Height == m_Height && Turn == WICBitmapTransformRotate0 &&
                           Planes != nullptr && Count == 2 && !m_Grey &&
                           IsEqualGUID(Planes[0].Format, GUID_WICPixelFormat8bppY) &&
                           IsEqualGUID(Planes[1].Format, GUID_WICPixelFormat16bppCbCr) && ColourPlane(Options, &Colour);

        return Plain && DeliverPlanes(Rect, Planes, Colour)
                   ? S_OK
                   : m_Planar->CopyPixels(Rect, Width, Height, Turn, Options, Planes, Count);
    }

private:
    /* The size of the colour plane that Windows promises at full size. Options may change it. */
    bool ColourPlane(PlanarOptions Options, PlaneDescription *Colour)
    {
        const WICPixelFormatGUID Formats[2] = { GUID_WICPixelFormat8bppY, GUID_WICPixelFormat16bppCbCr };
        PlaneDescription Two[2] = {};
        UINT Width = m_Width, Height = m_Height;
        BOOL Supported = FALSE;

        if (FAILED(m_Planar->DoesSupportTransform(&Width, &Height, WICBitmapTransformRotate0, Options, Formats, Two, 2, &Supported)) ||
            !Supported || Width != m_Width || Height != m_Height)
            return false;
        *Colour = Two[1];
        return true;
    }

    bool Inside(const WICRect *Rect, WICRect *Area) const
    {
        *Area = Rect != nullptr ? *Rect : WICRect{ 0, 0, static_cast<INT>(m_Width), static_cast<INT>(m_Height) };
        return Area->X >= 0 && Area->Y >= 0 && Area->Width > 0 && Area->Height > 0 &&
               static_cast<UINT>(Area->X) < m_Width && static_cast<UINT>(Area->Width) <= m_Width - Area->X &&
               static_cast<UINT>(Area->Y) < m_Height && static_cast<UINT>(Area->Height) <= m_Height - Area->Y;
    }

    static bool Room(uint64_t RowBytes, uint64_t Rows, UINT Stride, UINT Bytes, const BYTE *To)
    {
        return To != nullptr && Stride >= RowBytes && (Rows - 1) * Stride + RowBytes <= Bytes;
    }

    /* With the lock held: the picture, decoded now or before. */
    bool Have()
    {
        if (m_Picture.Valid())
            return true;
        if (!m_Ours || !m_From)
            return false;
        try {
            m_Ours = m_Picture.Decode(m_From.Get(), m_At, m_Width, m_Height, m_Grey);
        } catch (const std::bad_alloc &) {
            m_Picture.Drop();
            m_Ours = false;
        }
        m_Decodes++;
        return m_Ours;
    }

    /* The last corner: strips and tiles end there, in rows as in columns. */
    void Delivered(const WICRect &Area)
    {
        if (static_cast<UINT>(Area.X + Area.Width) == m_Width && static_cast<UINT>(Area.Y + Area.Height) == m_Height &&
            m_Decodes < 2)
            m_Picture.Drop();
    }

    /* False: not ours, or not possible. Windows' decoder answers then, also with the error for a bad request. */
    bool Deliver(const WICRect *Rect, UINT Stride, UINT Bytes, BYTE *To)
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        WICRect Area;

        if (!m_Ours || !Inside(Rect, &Area) ||
            !Room((m_Grey ? 1ull : 3ull) * static_cast<UINT>(Area.Width), static_cast<UINT>(Area.Height), Stride, Bytes, To) ||
            !Have())
            return false;
        for (INT i = 0; i < Area.Height; i++) {
            const JPEG_PIXELS &p = m_Picture.Pixels();
            BYTE *Row = To + static_cast<size_t>(Stride) * static_cast<UINT>(i);
            const uint32_t y = static_cast<uint32_t>(Area.Y + i);

            if (m_Grey)
                memcpy(Row, p.Luma + static_cast<size_t>(p.LumaStride) * y + Area.X, static_cast<size_t>(Area.Width));
            else
                JpegRowToBgr(&p, y, static_cast<uint32_t>(Area.X), static_cast<uint32_t>(Area.Width), Row);
        }
        Delivered(Area);
        return true;
    }

    bool DeliverPlanes(const WICRect *Rect, const Plane *Planes, const PlaneDescription &Colour)
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        WICRect Area;

        if (!m_Ours || !Inside(Rect, &Area) || !Have())
            return false;
        const JPEG_PIXELS &p = m_Picture.Pixels();
        const UINT Across = p.Picture.Sampling == JpegSampling444 ? 1 : 2, Down = p.Picture.Sampling == JpegSampling420 ? 2 : 1;
        const UINT X = static_cast<UINT>(Area.X), Y = static_cast<UINT>(Area.Y);
        const UINT Width = static_cast<UINT>(Area.Width), Height = static_cast<UINT>(Area.Height);
        const UINT Pairs = (Width + Across - 1) / Across, Rows = (Height + Down - 1) / Down;

        if (Colour.Width != (m_Width + Across - 1) / Across || Colour.Height != (m_Height + Down - 1) / Down || X % Across != 0 || Y % Down != 0 ||
            !Room(Width, Height, Planes[0].Stride, Planes[0].Bytes, Planes[0].Buffer) ||
            !Room(2ull * Pairs, Rows, Planes[1].Stride, Planes[1].Bytes, Planes[1].Buffer))
            return false;
        for (UINT i = 0; i < Height; i++)
            memcpy(Planes[0].Buffer + static_cast<size_t>(Planes[0].Stride) * i,
                   p.Luma + static_cast<size_t>(p.LumaStride) * (Y + i) + X, Width);
        for (UINT i = 0; i < Rows; i++)
            memcpy(Planes[1].Buffer + static_cast<size_t>(Planes[1].Stride) * i,
                   p.Chroma + static_cast<size_t>(p.ChromaStride) * (Y / Down + i) + 2 * static_cast<size_t>(X / Across),
                   2 * static_cast<size_t>(Pairs));
        Delivered(Area);
        return true;
    }

    Ref<IWICBitmapFrameDecode> m_Windows;
    Ref<SourceTransform> m_Transform;
    Ref<PlanarTransform> m_Planar;
    Ref<IWICMetadataBlockReader> m_Blocks;
    Ref<Progress> m_Progress;
    Ref<JpegTables> m_Tables;
    Ref<Source> m_From;
    const ULONGLONG m_At;
    UINT m_Width = 0, m_Height = 0;
    bool m_Grey = false;

    std::mutex m_Lock;
    bool m_Ours = false;                                /* the engine may be asked */
    Picture m_Picture;
    unsigned m_Decodes = 0;
};

/* ------------------------------------------------------------ decoder */

class Decoder final : public Object<IWICBitmapDecoder, Progress> {
public:
    HRESULT Init()
    {
        Ref<IWICComponentInfo> Info;
        Ref<IWICBitmapDecoderInfo> Jpeg;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                                      m_Factory.OutVoid());

        if (SUCCEEDED(hr))
            hr = m_Factory->CreateComponentInfo(CLSID_WICJpegDecoder, Info.Out());
        if (SUCCEEDED(hr))
            hr = Info->QueryInterface(IID_IWICBitmapDecoderInfo, Jpeg.OutVoid());
        if (SUCCEEDED(hr))
            hr = Jpeg->CreateInstance(m_Windows.Out());
        if (SUCCEEDED(hr))
            m_Windows->QueryInterface(IID_Progress, m_Progress.OutVoid());
        return hr;
    }

    STDMETHODIMP QueryInterface(REFIID Iid, void **Out) override
    {
        if (Out == nullptr)
            return E_POINTER;
        *Out = nullptr;
        if (IsEqualIID(Iid, IID_IUnknown) || IsEqualIID(Iid, IID_IWICBitmapDecoder))
            *Out = static_cast<IWICBitmapDecoder *>(this);
        else if (IsEqualIID(Iid, IID_Progress) && m_Progress)
            *Out = static_cast<Progress *>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return Object::AddRef(); }
    STDMETHODIMP_(ULONG) Release() override { return Object::Release(); }

    STDMETHODIMP RegisterProgressNotification(void *Call, void *Context, DWORD Flags) override
    {
        return m_Progress->RegisterProgressNotification(Call, Context, Flags);
    }

    /* As able as Windows' decoder for what the engine takes, unable for the rest. */
    STDMETHODIMP QueryCapability(IStream *Stream, DWORD *Capability) override
    {
        const LARGE_INTEGER None{};
        LARGE_INTEGER Back;
        ULARGE_INTEGER At;
        bool Fits = false;
        HRESULT hr;

        if (Stream == nullptr || Capability == nullptr)
            return E_INVALIDARG;
        *Capability = 0;
        if (!EngineAvailable())
            return S_OK;
        if (FAILED(hr = Stream->Seek(None, STREAM_SEEK_CUR, &At)))
            return hr;
        Back.QuadPart = static_cast<LONGLONG>(At.QuadPart);
        try {
            Ref<Source> From;

            *From.Out() = new Source(Stream);
            Fits = HeaderFits(From.Get(), At.QuadPart);
        } catch (const std::bad_alloc &) {
        }
        hr = Stream->Seek(Back, STREAM_SEEK_SET, nullptr);
        return SUCCEEDED(hr) && Fits ? m_Windows->QueryCapability(Stream, Capability) : hr;
    }

    STDMETHODIMP Initialize(IStream *Stream, WICDecodeOptions Options) override
    {
        const LARGE_INTEGER None{};
        ULARGE_INTEGER At;
        Ref<Source> From;
        Ref<IStream> Own;
        HRESULT hr;

        if (Stream == nullptr)
            return E_INVALIDARG;
        if (FAILED(hr = Stream->Seek(None, STREAM_SEEK_CUR, &At)))
            return hr;
        *From.Out() = new (std::nothrow) Source(Stream);
        if (!From)
            return E_OUTOFMEMORY;
        *Own.Out() = new (std::nothrow) View(From.Get(), At.QuadPart);
        if (!Own)
            return E_OUTOFMEMORY;

        std::lock_guard<std::mutex> Hold(m_Lock);
        hr = m_Windows->Initialize(Own.Get(), Options);
        if (SUCCEEDED(hr)) {
            m_From.Reset(From.Get());
            m_At = At.QuadPart;
        }
        return hr;
    }

    STDMETHODIMP GetContainerFormat(GUID *Format) override { return m_Windows->GetContainerFormat(Format); }
    STDMETHODIMP GetDecoderInfo(IWICBitmapDecoderInfo **Out) override
    {
        Ref<IWICComponentInfo> Info;

        if (Out == nullptr)
            return E_INVALIDARG;
        *Out = nullptr;
        /* Not registered, only loaded by a program: Windows does not know this class. */
        if (SUCCEEDED(m_Factory->CreateComponentInfo(CLSID_AuroraJpegWicDecoder, Info.Out())) &&
            SUCCEEDED(Info->QueryInterface(IID_IWICBitmapDecoderInfo, reinterpret_cast<void **>(Out))))
            return S_OK;
        return m_Windows->GetDecoderInfo(Out);
    }
    STDMETHODIMP CopyPalette(IWICPalette *Palette) override { return m_Windows->CopyPalette(Palette); }
    STDMETHODIMP GetMetadataQueryReader(IWICMetadataQueryReader **Out) override
    {
        return m_Windows->GetMetadataQueryReader(Out);
    }
    STDMETHODIMP GetPreview(IWICBitmapSource **Out) override { return m_Windows->GetPreview(Out); }
    STDMETHODIMP GetColorContexts(UINT Count, IWICColorContext **Contexts, UINT *Actual) override
    {
        return m_Windows->GetColorContexts(Count, Contexts, Actual);
    }
    STDMETHODIMP GetThumbnail(IWICBitmapSource **Out) override { return m_Windows->GetThumbnail(Out); }
    STDMETHODIMP GetFrameCount(UINT *Count) override { return m_Windows->GetFrameCount(Count); }
    STDMETHODIMP GetFrame(UINT Index, IWICBitmapFrameDecode **Out) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        Ref<IWICBitmapFrameDecode> Windows;
        HRESULT hr;

        if (Out == nullptr)
            return E_INVALIDARG;
        *Out = nullptr;
        if (FAILED(hr = m_Windows->GetFrame(Index, Windows.Out())))
            return hr;
        *Out = new (std::nothrow) Frame(Windows.Get(), m_From.Get(), m_At);
        return *Out != nullptr ? S_OK : E_OUTOFMEMORY;
    }

private:
    Ref<IWICImagingFactory> m_Factory;
    Ref<IWICBitmapDecoder> m_Windows;                   /* the decoder that Windows has */
    Ref<Progress> m_Progress;
    std::mutex m_Lock;
    Ref<Source> m_From;
    ULONGLONG m_At = 0;
};

/* ------------------------------------------------------------ the DLL */

class Factory final : public Object<IClassFactory> {
public:
    STDMETHODIMP QueryInterface(REFIID Iid, void **Out) override
    {
        if (Out == nullptr)
            return E_POINTER;
        *Out = nullptr;
        if (!IsEqualIID(Iid, IID_IUnknown) && !IsEqualIID(Iid, IID_IClassFactory))
            return E_NOINTERFACE;
        *Out = static_cast<IClassFactory *>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP CreateInstance(IUnknown *Outer, REFIID Iid, void **Out) override
    {
        Ref<Decoder> New;
        HRESULT hr;

        if (Out == nullptr)
            return E_POINTER;
        *Out = nullptr;
        if (Outer != nullptr)
            return CLASS_E_NOAGGREGATION;
        *New.Out() = new (std::nothrow) Decoder();
        if (!New)
            return E_OUTOFMEMORY;
        hr = New->Init();
        return SUCCEEDED(hr) ? New->QueryInterface(Iid, Out) : hr;
    }
    STDMETHODIMP LockServer(BOOL Lock) override
    {
        g_Objects += Lock ? 1 : -1;
        return S_OK;
    }
};

extern "C" BOOL WINAPI DllMain(HINSTANCE Module, DWORD Reason, LPVOID)
{
    if (Reason == DLL_PROCESS_ATTACH) {
        g_Module = Module;
        DisableThreadLibraryCalls(Module);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow() { return g_Objects == 0 ? S_OK : S_FALSE; }

STDAPI DllGetClassObject(REFCLSID Clsid, REFIID Iid, LPVOID *Out)
{
    Ref<Factory> New;

    if (Out == nullptr)
        return E_POINTER;
    *Out = nullptr;
    if (!IsEqualCLSID(Clsid, CLSID_AuroraJpegWicDecoder))
        return CLASS_E_CLASSNOTAVAILABLE;
    *New.Out() = new (std::nothrow) Factory();
    return New ? New->QueryInterface(Iid, Out) : E_OUTOFMEMORY;
}

/* ------------------------------------------------------- registration */

static const wchar_t kClasses[] = L"SOFTWARE\\Classes\\CLSID\\";
static const wchar_t kName[] = L"Aurora JPEG Decoder";

/* {D1B6A0C4-7E25-4B8E-8A53-6F0C9E1B7D42} */
static const GUID kVendor = { 0xd1b6a0c4, 0x7e25, 0x4b8e, { 0x8a, 0x53, 0x6f, 0x0c, 0x9e, 0x1b, 0x7d, 0x42 } };

struct Path {
    wchar_t Text[200];
    Path(const GUID &Class, const wchar_t *Below = L"", const GUID *Last = nullptr)
    {
        wchar_t Id[40], LastId[40] = L"";

        StringFromGUID2(Class, Id, ARRAYSIZE(Id));
        if (Last != nullptr)
            StringFromGUID2(*Last, LastId, ARRAYSIZE(LastId));
        wsprintfW(Text, L"%s%s%s%s", kClasses, Id, Below, LastId);
    }
};

/* Opens or makes a key and sets values in it; the first error stays. */
class Key {
public:
    Key(const Path &Where, LSTATUS *Status) : m_Status(Status)
    {
        if (*m_Status == ERROR_SUCCESS)
            *m_Status = RegCreateKeyExW(HKEY_LOCAL_MACHINE, Where.Text, 0, nullptr, 0, KEY_WRITE, nullptr, &m_Key, nullptr);
    }
    ~Key()
    {
        if (m_Key != nullptr)
            RegCloseKey(m_Key);
    }
    Key(const Key &) = delete;
    Key &operator=(const Key &) = delete;
    void Text(const wchar_t *Name, const wchar_t *Value)
    {
        Set(Name, REG_SZ, Value, static_cast<DWORD>((wcslen(Value) + 1) * sizeof(wchar_t)));
    }
    void Id(const wchar_t *Name, const GUID &Value)
    {
        wchar_t Id[40];

        StringFromGUID2(Value, Id, ARRAYSIZE(Id));
        Text(Name, Id);
    }
    void Number(const wchar_t *Name, DWORD Value) { Set(Name, REG_DWORD, &Value, sizeof(Value)); }
    void Set(const wchar_t *Name, DWORD Type, const void *Value, DWORD Bytes)
    {
        if (*m_Status == ERROR_SUCCESS)
            *m_Status = RegSetValueExW(m_Key, Name, 0, Type, static_cast<const BYTE *>(Value), Bytes);
    }

private:
    LSTATUS *m_Status;
    HKEY m_Key = nullptr;
};

STDAPI DllUnregisterServer()
{
    const Path Listed(CATID_WICBitmapDecoders, L"\\Instance\\", &CLSID_AuroraJpegWicDecoder);
    const Path Class(CLSID_AuroraJpegWicDecoder);
    const LSTATUS First = RegDeleteTreeW(HKEY_LOCAL_MACHINE, Listed.Text);
    const LSTATUS Second = RegDeleteTreeW(HKEY_LOCAL_MACHINE, Class.Text);
    const LSTATUS Status = First != ERROR_SUCCESS && First != ERROR_FILE_NOT_FOUND ? First : Second;

    return Status == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(Status);
}

STDAPI DllRegisterServer()
{
    static const BYTE Start[] = { 0xff, 0xd8, 0xff }, All[] = { 0xff, 0xff, 0xff };
    wchar_t File[MAX_PATH];
    LSTATUS Status = ERROR_SUCCESS;
    const DWORD Length = GetModuleFileNameW(g_Module, File, ARRAYSIZE(File));

    if (Length == 0 || Length == ARRAYSIZE(File))
        return E_FAIL;
    {
        Key Class(Path(CLSID_AuroraJpegWicDecoder), &Status);

        Class.Text(nullptr, kName);
        Class.Text(L"FriendlyName", kName);
        Class.Text(L"Author", L"Aurora Silicon");
        Class.Text(L"Description", L"JPEG decoder that uses the JPEG engine of the Mac");
        Class.Text(L"Version", L"1.0.0.0");
        Class.Text(L"SpecVersion", L"1.0.0.0");
        Class.Id(L"Vendor", kVendor);
        Class.Id(L"ContainerFormat", GUID_ContainerFormatJpeg);
        Class.Text(L"MimeTypes", L"image/jpeg,image/jpe,image/jpg");
        Class.Text(L"FileExtensions", L".jpeg,.jpe,.jpg,.jfif");
        Class.Number(L"SupportAnimation", 0);
        Class.Number(L"SupportChromakey", 0);
        Class.Number(L"SupportLossless", 0);
        Class.Number(L"SupportMultiframe", 0);
    }
    {
        Key Server(Path(CLSID_AuroraJpegWicDecoder, L"\\InprocServer32"), &Status);

        Server.Text(nullptr, File);
        Server.Text(L"ThreadingModel", L"Both");
    }
    {
        Key Colour(Path(CLSID_AuroraJpegWicDecoder, L"\\Formats\\", &GUID_WICPixelFormat24bppBGR), &Status);
        Key Grey(Path(CLSID_AuroraJpegWicDecoder, L"\\Formats\\", &GUID_WICPixelFormat8bppGray), &Status);
    }
    {
        Key Pattern(Path(CLSID_AuroraJpegWicDecoder, L"\\Patterns\\0"), &Status);

        Pattern.Number(L"Position", 0);
        Pattern.Number(L"Length", sizeof(Start));
        Pattern.Set(L"Pattern", REG_BINARY, Start, sizeof(Start));
        Pattern.Set(L"Mask", REG_BINARY, All, sizeof(All));
    }
    {
        Key Listed(Path(CATID_WICBitmapDecoders, L"\\Instance\\", &CLSID_AuroraJpegWicDecoder), &Status);

        Listed.Id(L"CLSID", CLSID_AuroraJpegWicDecoder);
        Listed.Text(L"FriendlyName", kName);
    }
    if (Status != ERROR_SUCCESS)
        DllUnregisterServer();
    return HRESULT_FROM_WIN32(Status);
}
