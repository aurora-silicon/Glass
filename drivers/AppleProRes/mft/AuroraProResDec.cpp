/* SPDX-License-Identifier: MIT */
/*
 * AuroraProResDec.dll - ProRes for Media Foundation programs, decoded by the
 * ProRes engine (AppleProRes.sys). A synchronous transform: one frame in, one
 * P010 or NV12 picture out. What can go wrong: FAILURE-MODES.md.
 */

#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>

#include <atomic>
#include <mutex>
#include <new>
#include <vector>

extern "C" {
#include "../AppleProResClient.h"
}
#include "AuroraProResDec.h"
#include "ProResMedia.h"

static HMODULE g_Module;
static std::atomic<long> g_Objects{0};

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
    T *operator->() const { return p; }
    T *Get() const { return p; }
    explicit operator bool() const { return p != nullptr; }

private:
    T *p = nullptr;
};

/* ------------------------------------------------------------ formats */

static const DWORD kCodes[] = {
    MAKEFOURCC('a', 'p', 'c', 'o'), MAKEFOURCC('a', 'p', 'c', 's'), MAKEFOURCC('a', 'p', 'c', 'n'),
    MAKEFOURCC('a', 'p', 'c', 'h'), MAKEFOURCC('a', 'p', '4', 'h'), MAKEFOURCC('a', 'p', '4', 'x'),
};
static const DWORD kSubtypes = 2 * ARRAYSIZE(kCodes);

/*
 * The file source builds the subtype of a stream it has no decoder for on MFMPEG4Format_Base, with the code as it
 * stands in the file: "apch" is 61706368-767A-... there and 68637061-0000-0010-... on MFVideoFormat_Base (P1).
 */
static GUID InputSubtype(DWORD Index)
{
    const DWORD Code = kCodes[Index % ARRAYSIZE(kCodes)];
    GUID Subtype = Index < ARRAYSIZE(kCodes) ? MFMPEG4Format_Base : MFVideoFormat_Base;

    Subtype.Data1 = Index < ARRAYSIZE(kCodes) ? _byteswap_ulong(Code) : Code;
    return Subtype;
}

static bool IsProRes(const GUID &Subtype, bool *Is444 = nullptr)
{
    for (DWORD i = 0; i < kSubtypes; i++) {
        if (IsEqualGUID(Subtype, InputSubtype(i))) {
            if (Is444 != nullptr)
                *Is444 = (i % ARRAYSIZE(kCodes)) >= 4u;
            return true;
        }
    }
    return false;
}

struct Colours {
    UINT32 Primaries, Transfer, Matrix;
};

/* Codes of ITU-T H.273 in Media Foundation's words; 0 where it has none. */
static Colours FromCodes(uint32_t Primaries, uint32_t Transfer, uint32_t Matrix)
{
    Colours c{};

    switch (Primaries) {
    case 1: c.Primaries = MFVideoPrimaries_BT709; break;
    case 5: c.Primaries = MFVideoPrimaries_EBU3213; break;
    case 6: c.Primaries = MFVideoPrimaries_SMPTE170M; break;
    case 9: c.Primaries = MFVideoPrimaries_BT2020; break;
    case 11: c.Primaries = MFVideoPrimaries_DCI_P3; break;
    }
    switch (Transfer) {
    case 1: case 6: c.Transfer = MFVideoTransFunc_709; break;
    case 8: c.Transfer = MFVideoTransFunc_10; break;
    case 13: c.Transfer = MFVideoTransFunc_sRGB; break;
    case 14: case 15: c.Transfer = MFVideoTransFunc_2020; break;
    case 16: c.Transfer = MFVideoTransFunc_2084; break;
    case 18: c.Transfer = MFVideoTransFunc_HLG; break;
    }
    switch (Matrix) {
    case 1: c.Matrix = MFVideoTransferMatrix_BT709; break;
    case 5: case 6: c.Matrix = MFVideoTransferMatrix_BT601; break;
    case 9: c.Matrix = MFVideoTransferMatrix_BT2020_10; break;
    }
    return c;
}

/* ----------------------------------------------------------- transform */

class Decoder final : public IMFTransform {
public:
    Decoder() { g_Objects++; }

    HRESULT Init()
    {
        PRORES_INFO Info{};

        m_Device = AppleProResOpen();
        const bool Good = m_Device != INVALID_HANDLE_VALUE && AppleProResInfo(m_Device, &Info) &&
                          Info.Abi == APPLE_PRORES_ABI && Info.Ready != 0 && Info.MaxBytes > 64u;
        Rest();
        m_MaxBytes = Info.MaxBytes;
        return Good ? S_OK : MF_E_NOT_AVAILABLE;        /* P3 */
    }

    STDMETHODIMP QueryInterface(REFIID Iid, void **Out) override
    {
        if (Out == nullptr)
            return E_POINTER;
        if (IsEqualIID(Iid, IID_IUnknown) || IsEqualIID(Iid, IID_IMFTransform)) {
            *Out = static_cast<IMFTransform *>(this);
            AddRef();
            return S_OK;
        }
        *Out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(++m_Refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const long Left = --m_Refs;

        if (Left == 0)
            delete this;
        return static_cast<ULONG>(Left);
    }

    STDMETHODIMP GetStreamLimits(DWORD *InMin, DWORD *InMax, DWORD *OutMin, DWORD *OutMax) override
    {
        if (InMin == nullptr || InMax == nullptr || OutMin == nullptr || OutMax == nullptr)
            return E_POINTER;
        *InMin = *InMax = *OutMin = *OutMax = 1;
        return S_OK;
    }
    STDMETHODIMP GetStreamCount(DWORD *In, DWORD *Out) override
    {
        if (In == nullptr || Out == nullptr)
            return E_POINTER;
        *In = *Out = 1;
        return S_OK;
    }
    STDMETHODIMP GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputStreamInfo(DWORD Id, MFT_INPUT_STREAM_INFO *Info) override
    {
        if (Info == nullptr)
            return E_POINTER;
        if (Id != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        *Info = {};
        Info->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
        return S_OK;
    }
    STDMETHODIMP GetOutputStreamInfo(DWORD Id, MFT_OUTPUT_STREAM_INFO *Info) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);

        if (Info == nullptr)
            return E_POINTER;
        if (Id != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        *Info = {};
        Info->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES | MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                        MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE;
        Info->cbSize = m_Out ? PictureBytes() : 0;
        return S_OK;
    }
    STDMETHODIMP GetAttributes(IMFAttributes **) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputStreamAttributes(DWORD, IMFAttributes **) override { return E_NOTIMPL; }
    STDMETHODIMP GetOutputStreamAttributes(DWORD, IMFAttributes **) override { return E_NOTIMPL; }
    STDMETHODIMP DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }

    STDMETHODIMP GetInputAvailableType(DWORD Id, DWORD Index, IMFMediaType **Type) override
    {
        Ref<IMFMediaType> New;
        HRESULT hr;

        if (Type == nullptr)
            return E_POINTER;
        if (Id != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (Index >= kSubtypes)
            return MF_E_NO_MORE_TYPES;
        if (FAILED(hr = MFCreateMediaType(New.Out())) ||
            FAILED(hr = New->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
            FAILED(hr = New->SetGUID(MF_MT_SUBTYPE, InputSubtype(Index))))
            return hr;
        New->AddRef();
        *Type = New.Get();
        return S_OK;
    }

    STDMETHODIMP GetOutputAvailableType(DWORD Id, DWORD Index, IMFMediaType **Type) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);

        if (Type == nullptr)
            return E_POINTER;
        if (Id != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!m_In)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        const UINT32 BaseLayout = m_Is444 ? PRORES_LAYOUT_444 : 0u;
        if (!FitsSize(m_Width, m_Height, BaseLayout))
            return MF_E_NO_MORE_TYPES;
        if (FitsSize(m_Width, m_Height, BaseLayout | PRORES_LAYOUT_16_BIT)) {
            if (Index > 1)
                return MF_E_NO_MORE_TYPES;
            return MakeOutput(Index == 0 ? 2u : 1u, Type);
        }
        if (Index > 0)
            return MF_E_NO_MORE_TYPES;
        return MakeOutput(1u, Type);
    }

    STDMETHODIMP SetInputType(DWORD Id, IMFMediaType *Type, DWORD Flags) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        GUID Major{}, Subtype{};
        PRORES_MEDIA Media{};
        UINT32 Width = 0, Height = 0;
        UINT8 *Box = nullptr;
        UINT32 BoxBytes = 0, Fields;
        bool Is444 = false;

        if (Id != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if ((Flags & ~MFT_SET_TYPE_TEST_ONLY) != 0)
            return E_INVALIDARG;
        if (Type == nullptr) {
            if ((Flags & MFT_SET_TYPE_TEST_ONLY) == 0) {
                m_In.Reset();
                m_Out.Reset();
                m_Waiting.Reset();
                m_Eos = false;
                m_Is444 = false;
                Rest();
            }
            return S_OK;
        }
        if (FAILED(Type->GetGUID(MF_MT_MAJOR_TYPE, &Major)) || FAILED(Type->GetGUID(MF_MT_SUBTYPE, &Subtype)) ||
            !IsEqualGUID(Major, MFMediaType_Video) || !IsProRes(Subtype, &Is444))
            return MF_E_INVALIDMEDIATYPE;
        if (SUCCEEDED(Type->GetAllocatedBlob(MF_MT_MPEG4_SAMPLE_DESCRIPTION, &Box, &BoxBytes))) {
            ProResMediaParse(Box, BoxBytes, &Media);    /* P2; all zero when it is something else */
            CoTaskMemFree(Box);
        }
        if (FAILED(MFGetAttributeSize(Type, MF_MT_FRAME_SIZE, &Width, &Height)) || Width == 0 || Height == 0) {
            Width = Media.Width;
            Height = Media.Height;
        }
        Fields = MFGetAttributeUINT32(Type, MF_MT_INTERLACE_MODE, MFVideoInterlace_Unknown);
        if (Fields >= MFVideoInterlace_FieldInterleavedUpperFirst && Fields <= MFVideoInterlace_FieldSingleLower)
            return MF_E_INVALIDMEDIATYPE;               /* P4 */
        const UINT32 BaseLayout = Is444 ? PRORES_LAYOUT_444 : 0u;
        if (Media.Interlaced != 0 || Width < PRORES_MIN_SIDE || Height < PRORES_MIN_SIDE ||
            Width > PRORES_MAX_SIDE || Height > PRORES_MAX_SIDE ||
            static_cast<uint64_t>(Width) * Height > PRORES_MAX_PIXELS ||
            !FitsSize(Width, Height, BaseLayout))
            return MF_E_INVALIDMEDIATYPE;               /* P4, P17 */
        if (m_Waiting)
            return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
        if ((Flags & MFT_SET_TYPE_TEST_ONLY) != 0)
            return S_OK;
        m_In.Reset(Type);
        m_Out.Reset();
        m_Width = Width;
        m_Height = Height;
        m_Is444 = Is444;
        m_Colours = Media.HasColour != 0 ? FromCodes(Media.Primaries, Media.Transfer, Media.Matrix) : Colours{};
        m_Range = Media.FullRange != 0 ? MFNominalRange_0_255 : MFNominalRange_Unknown;
        return S_OK;
    }

    STDMETHODIMP SetOutputType(DWORD Id, IMFMediaType *Type, DWORD Flags) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        GUID Major{}, Subtype{};
        UINT32 Width = 0, Height = 0, Stride = 0, Sample;

        if (Id != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if ((Flags & ~MFT_SET_TYPE_TEST_ONLY) != 0)
            return E_INVALIDARG;
        if (Type == nullptr) {
            if ((Flags & MFT_SET_TYPE_TEST_ONLY) == 0)
                m_Out.Reset();
            return S_OK;
        }
        if (!m_In)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (FAILED(Type->GetGUID(MF_MT_MAJOR_TYPE, &Major)) || FAILED(Type->GetGUID(MF_MT_SUBTYPE, &Subtype)) ||
            !IsEqualGUID(Major, MFMediaType_Video))
            return MF_E_INVALIDMEDIATYPE;
        if (IsEqualGUID(Subtype, MFVideoFormat_P010))
            Sample = 2;
        else if (IsEqualGUID(Subtype, MFVideoFormat_NV12))
            Sample = 1;
        else
            return MF_E_INVALIDMEDIATYPE;
        const UINT32 Layout = (m_Is444 ? PRORES_LAYOUT_444 : 0u) | (Sample == 2u ? PRORES_LAYOUT_16_BIT : 0u);
        if (!FitsSize(m_Width, m_Height, Layout))
            return MF_E_INVALIDMEDIATYPE;
        if (FAILED(MFGetAttributeSize(Type, MF_MT_FRAME_SIZE, &Width, &Height)) || Width != Even(m_Width) ||
            Height != Even(m_Height))
            return MF_E_INVALIDMEDIATYPE;
        /* Row length of a plain buffer; pictures upside down are not for YUV. */
        if (SUCCEEDED(Type->GetUINT32(MF_MT_DEFAULT_STRIDE, &Stride)) &&
            (static_cast<INT32>(Stride) < static_cast<INT32>(Width * Sample) || Stride % Sample != 0 ||
             ProResMediaBytes(Stride, m_Height) > UINT32_MAX))
            return MF_E_INVALIDMEDIATYPE;               /* P7 */
        if ((Flags & MFT_SET_TYPE_TEST_ONLY) != 0)
            return S_OK;
        m_Out.Reset(Type);
        m_Sample = Sample;
        m_Stride = Stride != 0 ? Stride : Width * Sample;
        return S_OK;
    }

    STDMETHODIMP GetInputCurrentType(DWORD Id, IMFMediaType **Type) override { return Current(m_In, Id, Type); }
    STDMETHODIMP GetOutputCurrentType(DWORD Id, IMFMediaType **Type) override { return Current(m_Out, Id, Type); }

    STDMETHODIMP GetInputStatus(DWORD Id, DWORD *Flags) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);

        if (Flags == nullptr)
            return E_POINTER;
        if (Id != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        *Flags = m_Waiting ? 0 : MFT_INPUT_STATUS_ACCEPT_DATA;
        return S_OK;
    }
    STDMETHODIMP GetOutputStatus(DWORD *Flags) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);

        if (Flags == nullptr)
            return E_POINTER;
        *Flags = m_Waiting ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
        return S_OK;
    }
    STDMETHODIMP SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }

    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE Message, ULONG_PTR) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);

        switch (Message) {
        case MFT_MESSAGE_COMMAND_FLUSH:                 /* P11 */
            m_Waiting.Reset();
            m_Gap = true;
            m_Eos = false;
            return S_OK;
        case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
        case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
            m_Eos = false;
            return S_OK;
        case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
            m_Eos = true;
            if (!m_Waiting)
                Rest();
            return S_OK;
        case MFT_MESSAGE_NOTIFY_END_STREAMING:          /* P16 */
            m_Eos = false;
            Rest();
            return S_OK;
        case MFT_MESSAGE_SET_D3D_MANAGER:
            return E_NOTIMPL;                           /* the pictures are in plain memory */
        default:
            return S_OK;                                /* nothing is held back, so a drain has no work */
        }
    }

    STDMETHODIMP ProcessInput(DWORD Id, IMFSample *Sample, DWORD Flags) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);

        if (Sample == nullptr)
            return E_POINTER;
        if (Id != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (Flags != 0)
            return E_INVALIDARG;
        if (!m_In || !m_Out)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (m_Waiting)
            return MF_E_NOTACCEPTING;
        m_Eos = false;
        m_Waiting.Reset(Sample);
        return S_OK;
    }

    STDMETHODIMP ProcessOutput(DWORD Flags, DWORD Count, MFT_OUTPUT_DATA_BUFFER *Out, DWORD *Status) override
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        Ref<IMFMediaBuffer> Source, Target;
        BYTE *Bytes = nullptr;
        DWORD Length = 0;
        HRESULT hr;

        if (Out == nullptr || Status == nullptr)
            return E_POINTER;
        if (Flags != 0 || Count != 1 || Out->dwStreamID != 0)
            return E_INVALIDARG;
        *Status = 0;
        Out->dwStatus = 0;
        if (!m_In || !m_Out)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (!m_Waiting)
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        if (Out->pSample == nullptr)
            return E_INVALIDARG;
        if (FAILED(hr = Out->pSample->GetBufferByIndex(0, Target.Out())))
            return hr;
        if (FAILED(hr = m_Waiting->ConvertToContiguousBuffer(Source.Out())) ||          /* P13 */
            FAILED(hr = Source->Lock(&Bytes, nullptr, &Length))) {
            m_Gap = true;                               /* never to be read: make room for the next frame */
            m_Waiting.Reset();
            if (m_Eos) {
                m_Eos = false;
                Rest();
            }
            return hr;
        }
        hr = Show(Bytes, Length, Out->pSample, Target.Get());
        Source->Unlock();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE)         /* P6 */
            Out->dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
        /*
         * Shown, or never to be shown: the frame is done with. Any other answer is about the new type, the program's
         * buffer or the driver; the frame stays, and the program can ask for it again.
         */
        if (SUCCEEDED(hr) || hr == MF_E_TRANSFORM_NEED_MORE_INPUT || hr == MF_E_INVALID_FORMAT) {
            m_Gap = FAILED(hr);
            m_Waiting.Reset();
            if (m_Eos) {
                m_Eos = false;
                Rest();
            }
        }
        return hr;
    }

private:
    ~Decoder()
    {
        Rest();
        g_Objects--;
    }

    /* A driver with an open handle cannot be replaced, and keeps its buffers: open one for a stream, not for longer. */
    void Rest()
    {
        if (m_Device != INVALID_HANDLE_VALUE)
            CloseHandle(m_Device);
        m_Device = INVALID_HANDLE_VALUE;
        std::vector<uint8_t>().swap(m_Picture);
    }

    static UINT32 Even(UINT32 Side) { return (Side + 1u) & ~1u; }

    /* Of an accepted output type: SetOutputType refuses more than 32 bits. */
    UINT32 PictureBytes() const { return static_cast<UINT32>(ProResMediaBytes(m_Stride, m_Height)); }

    /* The driver's limit, before any memory is asked for: a frame's header can claim any size. */
    bool FitsSize(UINT32 Width, UINT32 Height, UINT32 Layout, PRORES_SURFACE *Surface = nullptr) const
    {
        PRORES_SURFACE Local{};
        PRORES_SURFACE *Target = Surface != nullptr ? Surface : &Local;

        return ProResSurface(Width, Height, Layout, Target) == ProResOk && Target->Bytes <= m_MaxBytes;
    }

    bool Fits(const PRORES_PICTURE &Picture, UINT32 Layout, PRORES_SURFACE *Surface) const
    {
        return FitsSize(Picture.Width, Picture.Height, Layout, Surface);
    }

    HRESULT Current(Ref<IMFMediaType> &From, DWORD Id, IMFMediaType **Type)
    {
        std::lock_guard<std::mutex> Hold(m_Lock);
        Ref<IMFMediaType> Copy;
        HRESULT hr;

        if (Type == nullptr)
            return E_POINTER;
        if (Id != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!From)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (FAILED(hr = MFCreateMediaType(Copy.Out())) || FAILED(hr = From->CopyAllItems(Copy.Get())))
            return hr;
        Copy->AddRef();
        *Type = Copy.Get();
        return S_OK;
    }

    /* The program's word on a colour first, then the file's, then what its size suggests (P10). */
    HRESULT SetColour(IMFMediaType *To, REFGUID Key, UINT32 FromFile, UINT32 Guess) const
    {
        UINT32 Value = 0;

        if (FAILED(m_In->GetUINT32(Key, &Value)) || Value == 0)
            Value = FromFile != 0 ? FromFile : Guess;
        return To->SetUINT32(Key, Value);
    }

    HRESULT MakeOutput(UINT32 Sample, IMFMediaType **Type) const
    {
        const UINT32 Width = Even(m_Width), Height = Even(m_Height);
        const bool Hd = m_Height >= 720u || m_Width >= 1280u;
        const GUID &Subtype = Sample == 2u ? MFVideoFormat_P010 : MFVideoFormat_NV12;
        Ref<IMFMediaType> New;
        PROPVARIANT Value;
        HRESULT hr;

        if (FAILED(hr = MFCreateMediaType(New.Out())) ||
            FAILED(hr = New->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
            FAILED(hr = New->SetGUID(MF_MT_SUBTYPE, Subtype)) ||
            FAILED(hr = MFSetAttributeSize(New.Get(), MF_MT_FRAME_SIZE, Width, Height)) ||
            FAILED(hr = New->SetUINT32(MF_MT_DEFAULT_STRIDE, Width * Sample)) ||
            FAILED(hr = New->SetUINT32(MF_MT_SAMPLE_SIZE, Width * Sample * (Height + Height / 2u))) ||
            FAILED(hr = New->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE)) ||
            FAILED(hr = New->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE)) ||
            FAILED(hr = New->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)) ||
            FAILED(hr = SetColour(New.Get(), MF_MT_VIDEO_NOMINAL_RANGE, m_Range, MFNominalRange_16_235)) ||
            FAILED(hr = New->SetUINT32(MF_MT_VIDEO_CHROMA_SITING, MFVideoChromaSubsampling_MPEG2)) ||
            FAILED(hr = SetColour(New.Get(), MF_MT_VIDEO_PRIMARIES, m_Colours.Primaries,
                                  Hd ? MFVideoPrimaries_BT709 : MFVideoPrimaries_SMPTE170M)) ||
            FAILED(hr = SetColour(New.Get(), MF_MT_TRANSFER_FUNCTION, m_Colours.Transfer, MFVideoTransFunc_709)) ||
            FAILED(hr = SetColour(New.Get(), MF_MT_YUV_MATRIX, m_Colours.Matrix,
                                  Hd ? MFVideoTransferMatrix_BT709 : MFVideoTransferMatrix_BT601)))
            return hr;
        for (const GUID *Key : { &MF_MT_FRAME_RATE, &MF_MT_PIXEL_ASPECT_RATIO, &MF_MT_VIDEO_ROTATION }) {
            PropVariantInit(&Value);
            if (SUCCEEDED(m_In->GetItem(*Key, &Value)))
                New->SetItem(*Key, Value);
            PropVariantClear(&Value);
        }
        if (Width != m_Width || Height != m_Height) {   /* P8 */
            MFVideoArea Area{};

            Area.Area.cx = static_cast<LONG>(m_Width);
            Area.Area.cy = static_cast<LONG>(m_Height);
            if (FAILED(hr = New->SetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<const UINT8 *>(&Area),
                                         sizeof(Area))))
                return hr;
        }
        New->AddRef();
        *Type = New.Get();
        return S_OK;
    }

    /* A frame that cannot be shown is dropped (P5); a program waits for the next one then. */
    HRESULT Show(const BYTE *Frame, DWORD Length, IMFSample *To, IMFMediaBuffer *Buffer)
    {
        PRORES_PICTURE Picture{};
        PRORES_SURFACE Surface{};
        PRORES_PLANES Planes{};
        UINT32 Bytes, Layout;

        if (Length < 8u)
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        Bytes = static_cast<UINT32>(Frame[0]) << 24 | static_cast<UINT32>(Frame[1]) << 16 |
                static_cast<UINT32>(Frame[2]) << 8 | Frame[3];
        if (Bytes > Length)
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        switch (ProResParse(Frame, Bytes, &Picture)) {
        case ProResOk:
            break;
        case ProResNotSupported:
            return MF_E_INVALID_FORMAT;                 /* P4 */
        default:
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        }
        Layout = Picture.Is444 != 0 ? PRORES_LAYOUT_444 : 0u;
        if (Bytes > m_MaxBytes - 64u || !Fits(Picture, Layout, &Surface))
            return MF_E_INVALID_FORMAT;                 /* P17 */
        if (Picture.Width != m_Width || Picture.Height != m_Height) {
            m_Width = Picture.Width;
            m_Height = Picture.Height;
            m_Is444 = Picture.Is444 != 0;
            m_Out.Reset();
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }
        Layout |= m_Sample == 2u ? PRORES_LAYOUT_16_BIT : 0u;
        if (!Fits(Picture, Layout, &Surface))
            return MF_E_INVALID_FORMAT;
        try {
            m_Picture.resize(static_cast<size_t>(Surface.LumaBytes + Surface.ChromaBytes) * m_Height);
        } catch (const std::bad_alloc &) {
            return E_OUTOFMEMORY;
        }
        Planes.LumaStride = Surface.LumaBytes;
        Planes.ChromaStride = Surface.ChromaBytes;
        Planes.ChromaOffset = Surface.LumaBytes * m_Height;
        if (m_Device == INVALID_HANDLE_VALUE && (m_Device = AppleProResOpen()) == INVALID_HANDLE_VALUE)
            return HRESULT_FROM_WIN32(GetLastError());
        if (!AppleProResDecode(m_Device, Frame, Bytes, Layout, &Planes, m_Picture.data(),
                               static_cast<UINT32>(m_Picture.size()), nullptr)) {
            const DWORD Error = GetLastError();

            if (Error == ERROR_INVALID_DATA || Error == ERROR_CRC)
                return MF_E_TRANSFORM_NEED_MORE_INPUT;
            Rest();                                     /* the next call opens the driver anew */
            return HRESULT_FROM_WIN32(Error);
        }
        return Fill(Planes, Picture.Is444, To, Buffer);
    }

    HRESULT Fill(const PRORES_PLANES &Planes, UINT32 Is444, IMFSample *To, IMFMediaBuffer *Buffer)
    {
        const UINT32 Row = Even(m_Width) * m_Sample, Rows = Even(m_Height);
        Ref<IMF2DBuffer2> Flat;
        PRORES_HALVE Job{};
        LONGLONG Time = 0;
        HRESULT hr;

        Job.Luma = m_Picture.data();
        Job.Chroma = m_Picture.data() + Planes.ChromaOffset;
        Job.LumaStride = Planes.LumaStride;
        Job.ChromaStride = Planes.ChromaStride;
        Job.Width = m_Width;
        Job.Height = m_Height;
        Job.Sample = m_Sample;
        Job.Is444 = Is444;
        if (SUCCEEDED(Buffer->QueryInterface(IID_IMF2DBuffer2, reinterpret_cast<void **>(Flat.Out())))) {
            BYTE *First = nullptr, *Start = nullptr;
            LONG Pitch = 0;
            DWORD Length = 0, Tight = 0;

            if (FAILED(Flat->GetContiguousLength(&Tight)))
                Tight = 0;
            if (FAILED(hr = Flat->Lock2DSize(MF2DBuffer_LockFlags_Write, &First, &Pitch, &Start, &Length)))
                return hr;
            const UINT32 All = Pitch > 0 ? ProResMediaRows(static_cast<UINT32>(Pitch), Length, Tight, Row, Rows) : 0u;
            const size_t Expected = static_cast<size_t>(ProResMediaBytes(Row, All));

            if (All == 0 || First != Start || !Whole(First) || static_cast<UINT32>(Pitch) % m_Sample != 0) {
                hr = MF_E_BUFFERTOOSMALL;               /* P7 */
            } else {
                Job.TargetStride = static_cast<UINT32>(Pitch);
                Job.TargetLuma = First;
                Job.TargetChroma = First + static_cast<size_t>(Pitch) * All;
                ProResMediaHalve(&Job);
            }
            Flat->Unlock2D();
            if (SUCCEEDED(hr)) {
                const DWORD OutLen = (Tight != 0 && Tight <= Length)
                                         ? Tight
                                         : (Expected <= UINT32_MAX ? static_cast<DWORD>(Expected) : Length);
                Buffer->SetCurrentLength(OutLen);
            }
        } else {
            BYTE *First = nullptr;
            DWORD Room = 0;

            if (FAILED(hr = Buffer->Lock(&First, &Room, nullptr)))
                return hr;
            if (Room < PictureBytes() || !Whole(First)) {
                hr = MF_E_BUFFERTOOSMALL;
            } else {
                Job.TargetStride = m_Stride;
                Job.TargetLuma = First;
                Job.TargetChroma = First + static_cast<size_t>(m_Stride) * Rows;
                ProResMediaHalve(&Job);
            }
            Buffer->Unlock();
            if (SUCCEEDED(hr))
                Buffer->SetCurrentLength(PictureBytes());
        }
        if (FAILED(hr))
            return hr;
        if (SUCCEEDED(m_Waiting->GetSampleTime(&Time)))
            To->SetSampleTime(Time);
        if (SUCCEEDED(m_Waiting->GetSampleDuration(&Time)))
            To->SetSampleDuration(Time);
        To->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
        if (m_Gap)                                      /* frames are missing before this one */
            To->SetUINT32(MFSampleExtension_Discontinuity, TRUE);
        else
            To->DeleteItem(MFSampleExtension_Discontinuity);
        return S_OK;
    }

    /* 16-bit samples start at even addresses. */
    bool Whole(const BYTE *First) const { return reinterpret_cast<uintptr_t>(First) % m_Sample == 0; }

    std::atomic<long> m_Refs{1};
    std::mutex m_Lock;
    HANDLE m_Device = INVALID_HANDLE_VALUE;
    Ref<IMFMediaType> m_In, m_Out;
    Ref<IMFSample> m_Waiting;
    std::vector<uint8_t> m_Picture;     /* as the engine writes it */
    Colours m_Colours{};
    UINT32 m_Range = 0;
    UINT32 m_MaxBytes = 0;              /* the driver's limit for a frame and for a picture */
    bool m_Gap = false;
    bool m_Eos = false;
    bool m_Is444 = false;
    UINT32 m_Width = 0, m_Height = 0;   /* of the picture, before rounding */
    UINT32 m_Sample = 0;                /* bytes: 1 NV12, 2 P010 */
    UINT32 m_Stride = 0;
};

/* ------------------------------------------------------------ the DLL */

class Factory final : public IClassFactory {
public:
    Factory() { g_Objects++; }
    STDMETHODIMP QueryInterface(REFIID Iid, void **Out) override
    {
        if (Out == nullptr)
            return E_POINTER;
        if (IsEqualIID(Iid, IID_IUnknown) || IsEqualIID(Iid, IID_IClassFactory)) {
            *Out = static_cast<IClassFactory *>(this);
            AddRef();
            return S_OK;
        }
        *Out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(++m_Refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const long Left = --m_Refs;

        if (Left == 0)
            delete this;
        return static_cast<ULONG>(Left);
    }
    STDMETHODIMP CreateInstance(IUnknown *Outer, REFIID Iid, void **Out) override
    {
        Decoder *New;
        HRESULT hr;

        if (Out == nullptr)
            return E_POINTER;
        *Out = nullptr;
        if (Outer != nullptr)
            return CLASS_E_NOAGGREGATION;
        New = new (std::nothrow) Decoder();
        if (New == nullptr)
            return E_OUTOFMEMORY;
        hr = New->Init();
        if (SUCCEEDED(hr))
            hr = New->QueryInterface(Iid, Out);
        New->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL Lock) override
    {
        g_Objects += Lock ? 1 : -1;
        return S_OK;
    }

private:
    ~Factory() { g_Objects--; }
    std::atomic<long> m_Refs{1};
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
    Factory *New;
    HRESULT hr;

    if (Out == nullptr)
        return E_POINTER;
    *Out = nullptr;
    if (!IsEqualCLSID(Clsid, CLSID_AuroraProResDecoder))
        return CLASS_E_CLASSNOTAVAILABLE;
    New = new (std::nothrow) Factory();
    if (New == nullptr)
        return E_OUTOFMEMORY;
    hr = New->QueryInterface(Iid, Out);
    New->Release();
    return hr;
}

static wchar_t g_Name[] = L"Aurora ProRes Decoder";

static LSTATUS SetText(HKEY Key, const wchar_t *Name, const wchar_t *Text)
{
    return RegSetValueExW(Key, Name, 0, REG_SZ, reinterpret_cast<const BYTE *>(Text),
                          static_cast<DWORD>((wcslen(Text) + 1) * sizeof(wchar_t)));
}

static bool ClassKey(wchar_t (&Path)[80])
{
    wchar_t Id[40];

    return StringFromGUID2(CLSID_AuroraProResDecoder, Id, ARRAYSIZE(Id)) != 0 &&
           wsprintfW(Path, L"SOFTWARE\\Classes\\CLSID\\%s", Id) > 0;
}

STDAPI DllUnregisterServer()
{
    wchar_t Path[80];
    const HRESULT UnregHr = MFTUnregister(CLSID_AuroraProResDecoder);

    if (!ClassKey(Path))
        return FAILED(UnregHr) ? UnregHr : E_FAIL;
    const LSTATUS Status = RegDeleteTreeW(HKEY_LOCAL_MACHINE, Path);
    const HRESULT KeyHr = Status == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(Status);

    return FAILED(UnregHr) ? UnregHr : KeyHr;
}

STDAPI DllRegisterServer()
{
    MFT_REGISTER_TYPE_INFO In[kSubtypes], Out[2] = { { MFMediaType_Video, MFVideoFormat_P010 },
                                                     { MFMediaType_Video, MFVideoFormat_NV12 } };
    wchar_t Path[80], File[MAX_PATH];
    HKEY Class = nullptr, Server = nullptr;
    LSTATUS Status;
    HRESULT hr;
    const DWORD Length = GetModuleFileNameW(g_Module, File, ARRAYSIZE(File));

    if (Length == 0 || Length == ARRAYSIZE(File) || !ClassKey(Path))
        return E_FAIL;
    Status = RegCreateKeyExW(HKEY_LOCAL_MACHINE, Path, 0, nullptr, 0, KEY_WRITE, nullptr, &Class, nullptr);
    if (Status == ERROR_SUCCESS)
        Status = SetText(Class, nullptr, g_Name);
    if (Status == ERROR_SUCCESS)
        Status = RegCreateKeyExW(Class, L"InprocServer32", 0, nullptr, 0, KEY_WRITE, nullptr, &Server, nullptr);
    if (Status == ERROR_SUCCESS)
        Status = SetText(Server, nullptr, File);
    if (Status == ERROR_SUCCESS)
        Status = SetText(Server, L"ThreadingModel", L"Both");
    if (Server != nullptr)
        RegCloseKey(Server);
    if (Class != nullptr)
        RegCloseKey(Class);
    hr = HRESULT_FROM_WIN32(Status);
    if (SUCCEEDED(hr)) {
        for (DWORD i = 0; i < kSubtypes; i++)
            In[i] = { MFMediaType_Video, InputSubtype(i) };
        hr = MFTRegister(CLSID_AuroraProResDecoder, MFT_CATEGORY_VIDEO_DECODER, g_Name, MFT_ENUM_FLAG_SYNCMFT,
                         kSubtypes, In, ARRAYSIZE(Out), Out, nullptr);
    }
    if (FAILED(hr))
        DllUnregisterServer();
    return hr;
}
