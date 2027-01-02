/* SPDX-License-Identifier: MIT */
/*
 * AuroraVideoDecMft.cpp - Windows Media Foundation Hardware Video Decoder MFT
 * (H.264 + HEVC) backed by AppleAvd.sys (M3-M6 Apple Silicon AVD hardware).
 *
 * Implements:
 *   - IMFTransform (Async Hardware MFT model, MF_TRANSFORM_ASYNC = TRUE)
 *   - IMFMediaEventGenerator (via MFCreateEventQueue)
 *   - IMFShutdown (releases transient \\.\AppleAvd handle, DMA buffers, D3D manager)
 *   - D3D11 / DXGI Device Manager support (MFT_MESSAGE_SET_D3D_MANAGER,
 *     IMFDXGIDeviceManager, MF_SA_D3D11_AWARE = 1, MFCreateDXGISurfaceBuffer)
 *     with clean fallback to CPU IMFMediaBuffer (NV12 / P010)
 *   - Fail-closed multi-SoC gating via IOCTL_AVD_GET_CAPS (Ready + exact cap bit)
 *   - Transient handle lifecycle (never holds global handle) + DART recovery
 *     honoring APPLE_AVD_QUIRK_NO_RECOVERY_RESET
 *   - Best-effort WDDM Node 1 (Video Decode) Task Manager utilization brackets
 *   - COM ClassFactory + DllRegisterServer / DllUnregisterServer matching AppleAvd.inx
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <cguid.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <new>
#include <vector>

#include "../AppleAvdIoctl.h"
#include "../tools/AvdWddmUtil.h"
#include "AvdBitReader.h"
#include "AvdH264Core.h"
#include "AvdHevcCore.h"
#include "AvdInst.h"

/* CLSID_AuroraAvdH264Dec: {A5D81420-4832-4634-8001-4155524F5241} */
DEFINE_GUID(CLSID_AuroraAvdH264Dec,
    0xa5d81420, 0x4832, 0x4634, 0x80, 0x01, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

/* CLSID_AuroraAvdHevcDec: {A5D81420-4845-5643-8002-4155524F5241} */
DEFINE_GUID(CLSID_AuroraAvdHevcDec,
    0xa5d81420, 0x4845, 0x5643, 0x80, 0x02, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

/* Matches DXGI adapter vendor ID 0x41525541 ("AURA"). */
static const wchar_t kHardwareVendorId[] = L"VEN_41525541";

/* Codec / format GUIDs ensured across SDK versions */
DEFINE_GUID(AURORA_MFVideoFormat_HEVC,
    0x43564548, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_HEVC_ES,
    0x53455648, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_HVC1,
    0x31435648, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_H264_ES,
    0x3f40f4f0, 0x5622, 0x4ff8, 0xb6, 0xd8, 0xa1, 0x7a, 0x58, 0x4b, 0xee, 0x5e);
DEFINE_GUID(AURORA_MFVideoFormat_AVC1,
    0x31435641, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_P010,
    0x30313050, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);

/* Standard MF attribute GUIDs ensured across SDK versions */
DEFINE_GUID(AURORA_MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE,
    0x53476a11, 0x3f13, 0x49fb, 0xac, 0x42, 0xee, 0x27, 0x33, 0xc9, 0x67, 0x41);
DEFINE_GUID(AURORA_MF_SA_D3D11_AWARE,
    0x206b4fc8, 0xfcf9, 0x4c51, 0xaf, 0xe3, 0x97, 0x64, 0x36, 0x9e, 0x33, 0xa0);
DEFINE_GUID(AURORA_MFSampleExtension_CleanPoint,
    0x9cdf01d8, 0xa0f0, 0x43ba, 0xb0, 0x77, 0xea, 0xa0, 0x6c, 0xbd, 0x72, 0x8a);
DEFINE_GUID(AURORA_MF_MT_MINIMUM_DISPLAY_APERTURE,
    0xd7388766, 0x18fe, 0x48c6, 0xa1, 0x77, 0xee, 0x89, 0x48, 0x67, 0xc8, 0xc4);

static HMODULE g_hModule = nullptr;
static std::atomic<long> g_dllRefCount{0};

struct CritLock {
    CRITICAL_SECTION &cs;
    explicit CritLock(CRITICAL_SECTION &c) : cs(c) { EnterCriticalSection(&cs); }
    ~CritLock() { LeaveCriticalSection(&cs); }
    CritLock(const CritLock &) = delete;
    CritLock &operator=(const CritLock &) = delete;
};

/* Transient probe: opens \\.\AppleAvd, checks Ready + codec cap bit, closes immediately. */
static bool ProbeAppleAvdReady(uint32_t codec, AVD_CAPS_OUT *outCaps)
{
    memset(outCaps, 0, sizeof(*outCaps));
    HANDLE h = CreateFileA(APPLE_AVD_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    DWORD br = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_AVD_GET_CAPS, nullptr, 0,
                              outCaps, sizeof(*outCaps), &br, nullptr);
    CloseHandle(h);

    if (!ok || !outCaps->Ready || !outCaps->QfwActive)
        return false;
    uint32_t needCap = (codec == APPLE_AVD_CODEC_HEVC) ? APPLE_AVD_CAP_HEVC : APPLE_AVD_CAP_H264;
    return (outCaps->Capabilities & needCap) != 0u;
}

class AuroraAvdMft final : public IMFTransform, public IMFMediaEventGenerator, public IMFShutdown {
public:
    explicit AuroraAvdMft(uint32_t codec)
        : m_ref(1), m_codec(codec)
    {
        g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
        InitializeCriticalSection(&m_cs);
    }

    ~AuroraAvdMft()
    {
        CloseAvdSessionLocked();
        ReleaseD3DManagerLocked();
        ClearOutputQueueLocked();
        if (m_eventQueue) {
            m_eventQueue->Shutdown();
            m_eventQueue->Release();
            m_eventQueue = nullptr;
        }
        if (m_inType) { m_inType->Release(); m_inType = nullptr; }
        if (m_outType) { m_outType->Release(); m_outType = nullptr; }
        if (m_attrs) { m_attrs->Release(); m_attrs = nullptr; }
        if (m_inAttrs) { m_inAttrs->Release(); m_inAttrs = nullptr; }
        if (m_outAttrs) { m_outAttrs->Release(); m_outAttrs = nullptr; }
        DeleteCriticalSection(&m_cs);
        g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
    }

    HRESULT Init()
    {
        /* Fail-closed multi-SoC gating before exposing transform instance. */
        if (!ProbeAppleAvdReady(m_codec, &m_caps))
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

        AvdH264Init(&m_h264, m_caps.Quirks);
        AvdHevcInit(&m_hevc, m_caps.Quirks);

        HRESULT hr = MFCreateAttributes(&m_attrs, 8);
        if (FAILED(hr))
            return hr;
        hr = m_attrs->SetUINT32(MF_TRANSFORM_ASYNC, TRUE);
        if (FAILED(hr))
            return hr;
        hr = m_attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, FALSE);
        if (FAILED(hr))
            return hr;
        hr = m_attrs->SetUINT32(AURORA_MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE, TRUE);
        if (FAILED(hr))
            return hr;
        hr = m_attrs->SetUINT32(AURORA_MF_SA_D3D11_AWARE, TRUE);
        if (FAILED(hr))
            return hr;

        const wchar_t *url = (m_codec == APPLE_AVD_CODEC_HEVC)
            ? L"AuroraAppleAvdHevc" : L"AuroraAppleAvdH264";
        (void)m_attrs->SetString(MFT_ENUM_HARDWARE_URL_Attribute, url);
        (void)m_attrs->SetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, kHardwareVendorId);

        hr = MFCreateAttributes(&m_inAttrs, 1);
        if (FAILED(hr))
            return hr;
        hr = MFCreateAttributes(&m_outAttrs, 2);
        if (FAILED(hr))
            return hr;
        (void)m_outAttrs->SetUINT32(AURORA_MF_SA_D3D11_AWARE, TRUE);

        return MFCreateEventQueue(&m_eventQueue);
    }

    /* ---------------- IUnknown ---------------- */
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IMFTransform)) {
            *ppv = static_cast<IMFTransform *>(this);
        } else if (IsEqualIID(riid, IID_IMFMediaEventGenerator)) {
            *ppv = static_cast<IMFMediaEventGenerator *>(this);
        } else if (IsEqualIID(riid, IID_IMFShutdown)) {
            *ppv = static_cast<IMFShutdown *>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    STDMETHODIMP_(ULONG) AddRef() override
    {
        return static_cast<ULONG>(m_ref.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override
    {
        long r = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0)
            delete this;
        return static_cast<ULONG>(r);
    }

    /* ---------------- IMFMediaEventGenerator ---------------- */
    STDMETHODIMP GetEvent(DWORD dwFlags, IMFMediaEvent **ppEvent) override
    {
        if (!ppEvent)
            return E_POINTER;
        IMFMediaEventQueue *q = nullptr;
        {
            CritLock lk(m_cs);
            if (m_shutdown || !m_eventQueue)
                return MF_E_SHUTDOWN;
            q = m_eventQueue;
            q->AddRef();
        }
        HRESULT hr = q->GetEvent(dwFlags, ppEvent);
        q->Release();
        return hr;
    }

    STDMETHODIMP BeginGetEvent(IMFAsyncCallback *pCallback, IUnknown *punkState) override
    {
        CritLock lk(m_cs);
        if (m_shutdown || !m_eventQueue)
            return MF_E_SHUTDOWN;
        return m_eventQueue->BeginGetEvent(pCallback, punkState);
    }

    STDMETHODIMP EndGetEvent(IMFAsyncResult *pResult, IMFMediaEvent **ppEvent) override
    {
        CritLock lk(m_cs);
        if (m_shutdown || !m_eventQueue)
            return MF_E_SHUTDOWN;
        return m_eventQueue->EndGetEvent(pResult, ppEvent);
    }

    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID guidExtendedType,
                            HRESULT hrStatus, const PROPVARIANT *pvValue) override
    {
        CritLock lk(m_cs);
        if (m_shutdown || !m_eventQueue)
            return MF_E_SHUTDOWN;
        return m_eventQueue->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);
    }

    /* ---------------- IMFShutdown ---------------- */
    STDMETHODIMP Shutdown() override
    {
        IMFMediaEventQueue *q = nullptr;
        {
            CritLock lk(m_cs);
            if (m_shutdown)
                return S_OK;
            m_shutdown = true;
            CloseAvdSessionLocked();
            ReleaseD3DManagerLocked();
            ClearOutputQueueLocked();
            if (m_inType) { m_inType->Release(); m_inType = nullptr; }
            if (m_outType) { m_outType->Release(); m_outType = nullptr; }
            m_needInputPending = false;
            m_draining = false;
            m_eos = false;
            m_awaitingFormatReconfig = false;
            q = m_eventQueue;
            if (q)
                q->AddRef();
        }
        if (q) {
            q->Shutdown();
            q->Release();
        }
        return S_OK;
    }

    STDMETHODIMP GetShutdownStatus(MFSHUTDOWN_STATUS *pStatus) override
    {
        if (!pStatus)
            return E_POINTER;
        CritLock lk(m_cs);
        if (!m_shutdown)
            return MF_E_INVALIDREQUEST;
        *pStatus = MFSHUTDOWN_COMPLETED;
        return S_OK;
    }

    /* ---------------- IMFTransform ---------------- */
    STDMETHODIMP GetStreamLimits(DWORD *pdwInputMinimum, DWORD *pdwInputMaximum,
                                 DWORD *pdwOutputMinimum, DWORD *pdwOutputMaximum) override
    {
        if (!pdwInputMinimum || !pdwInputMaximum || !pdwOutputMinimum || !pdwOutputMaximum)
            return E_POINTER;
        *pdwInputMinimum = 1;
        *pdwInputMaximum = 1;
        *pdwOutputMinimum = 1;
        *pdwOutputMaximum = 1;
        return S_OK;
    }

    STDMETHODIMP GetStreamCount(DWORD *pcInputStreams, DWORD *pcOutputStreams) override
    {
        if (!pcInputStreams || !pcOutputStreams)
            return E_POINTER;
        *pcInputStreams = 1;
        *pcOutputStreams = 1;
        return S_OK;
    }

    STDMETHODIMP GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *) override
    {
        return E_NOTIMPL;
    }

    STDMETHODIMP GetInputStreamInfo(DWORD dwInputStreamID, MFT_INPUT_STREAM_INFO *pStreamInfo) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!pStreamInfo)
            return E_POINTER;
        pStreamInfo->hnsMaxLatency = 0;
        pStreamInfo->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES |
                               MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
        pStreamInfo->cbSize = 0;
        pStreamInfo->cbMaxLookahead = 0;
        pStreamInfo->cbAlignment = 0;
        return S_OK;
    }

    STDMETHODIMP GetOutputStreamInfo(DWORD dwOutputStreamID, MFT_OUTPUT_STREAM_INFO *pStreamInfo) override
    {
        if (dwOutputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!pStreamInfo)
            return E_POINTER;
        CritLock lk(m_cs);
        pStreamInfo->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES |
                               MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                               MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
        uint32_t w = m_advDispWidth ? m_advDispWidth : (m_advCodedWidth ? m_advCodedWidth : 128u);
        uint32_t h = m_advDispHeight ? m_advDispHeight : (m_advCodedHeight ? m_advCodedHeight : 128u);
        uint32_t bpc = m_advIs10Bit ? 2u : 1u;
        pStreamInfo->cbSize = w * bpc * h * 3u / 2u;
        pStreamInfo->cbAlignment = 0;
        return S_OK;
    }

    STDMETHODIMP GetAttributes(IMFAttributes **pAttributes) override
    {
        if (!pAttributes)
            return E_POINTER;
        CritLock lk(m_cs);
        if (!m_attrs)
            return E_UNEXPECTED;
        *pAttributes = m_attrs;
        m_attrs->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetInputStreamAttributes(DWORD dwInputStreamID, IMFAttributes **ppAttributes) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppAttributes)
            return E_POINTER;
        *ppAttributes = m_inAttrs;
        m_inAttrs->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetOutputStreamAttributes(DWORD dwOutputStreamID, IMFAttributes **ppAttributes) override
    {
        if (dwOutputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppAttributes)
            return E_POINTER;
        *ppAttributes = m_outAttrs;
        m_outAttrs->AddRef();
        return S_OK;
    }

    STDMETHODIMP DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }

    STDMETHODIMP GetInputAvailableType(DWORD dwInputStreamID, DWORD dwTypeIndex,
                                       IMFMediaType **ppType) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType)
            return E_POINTER;
        *ppType = nullptr;
        if (dwTypeIndex > 0)
            return MF_E_NO_MORE_TYPES;

        IMFMediaType *mt = nullptr;
        HRESULT hr = MFCreateMediaType(&mt);
        if (FAILED(hr))
            return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE,
                    (m_codec == APPLE_AVD_CODEC_HEVC) ? AURORA_MFVideoFormat_HEVC : MFVideoFormat_H264);
        *ppType = mt;
        return S_OK;
    }

    STDMETHODIMP GetOutputAvailableType(DWORD dwOutputStreamID, DWORD dwTypeIndex,
                                        IMFMediaType **ppType) override
    {
        if (dwOutputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType)
            return E_POINTER;
        *ppType = nullptr;

        CritLock lk(m_cs);
        if (!m_inType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;

        GUID sub{};
        if (m_codec == APPLE_AVD_CODEC_HEVC) {
            if (m_advHaveSpsGeometry) {
                if (dwTypeIndex > 0)
                    return MF_E_NO_MORE_TYPES;
                sub = m_advIs10Bit ? AURORA_MFVideoFormat_P010 : MFVideoFormat_NV12;
            } else {
                if (dwTypeIndex == 0)
                    sub = MFVideoFormat_NV12;
                else if (dwTypeIndex == 1)
                    sub = AURORA_MFVideoFormat_P010;
                else
                    return MF_E_NO_MORE_TYPES;
            }
        } else {
            if (dwTypeIndex > 0)
                return MF_E_NO_MORE_TYPES;
            sub = MFVideoFormat_NV12;
        }

        bool isP010 = IsEqualGUID(sub, AURORA_MFVideoFormat_P010);
        uint32_t w = m_advDispWidth ? m_advDispWidth : (m_advCodedWidth ? m_advCodedWidth : 128u);
        uint32_t h = m_advDispHeight ? m_advDispHeight : (m_advCodedHeight ? m_advCodedHeight : 128u);
        uint32_t stride = w * (isP010 ? 2u : 1u);

        IMFMediaType *mt = nullptr;
        HRESULT hr = MFCreateMediaType(&mt);
        if (FAILED(hr))
            return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, sub);
        MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(mt, MF_MT_FRAME_RATE, m_fpsNum, m_fpsDen);
        MFSetAttributeRatio(mt, MF_MT_PIXEL_ASPECT_RATIO, m_parNum, m_parDen);
        mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        mt->SetUINT32(MF_MT_DEFAULT_STRIDE, stride);
        mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
        mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        mt->SetUINT32(MF_MT_SAMPLE_SIZE, stride * h * 3u / 2u);

        static const GUID *const kColorAttrs[] = {
            &MF_MT_VIDEO_PRIMARIES,
            &MF_MT_TRANSFER_FUNCTION,
            &MF_MT_YUV_MATRIX,
            &MF_MT_VIDEO_NOMINAL_RANGE,
        };
        for (const GUID *attr : kColorAttrs) {
            UINT32 v = 0;
            if (SUCCEEDED(m_inType->GetUINT32(*attr, &v)))
                (void)mt->SetUINT32(*attr, v);
        }

        *ppType = mt;
        return S_OK;
    }

    STDMETHODIMP SetInputType(DWORD dwInputStreamID, IMFMediaType *pType, DWORD dwFlags) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;

        CritLock lk(m_cs);
        if (m_shutdown)
            return MF_E_SHUTDOWN;
        if (!pType) {
            if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) {
                CloseAvdSessionLocked();
                ClearOutputQueueLocked();
                if (m_inType) { m_inType->Release(); m_inType = nullptr; }
                if (m_outType) { m_outType->Release(); m_outType = nullptr; }
                m_haveSpsGeometry = false;
                m_codedWidth = m_codedHeight = m_dispWidth = m_dispHeight = 0u;
                m_cropX = m_cropY = 0u;
                m_is10Bit = false;
                SyncAdvertisedGeometryLocked();
                m_awaitingFormatReconfig = false;
            }
            return S_OK;
        }

        GUID major{}, sub{};
        if (FAILED(pType->GetGUID(MF_MT_MAJOR_TYPE, &major)) || !IsEqualGUID(major, MFMediaType_Video))
            return MF_E_INVALIDMEDIATYPE;
        if (FAILED(pType->GetGUID(MF_MT_SUBTYPE, &sub)))
            return MF_E_INVALIDMEDIATYPE;

        if (m_codec == APPLE_AVD_CODEC_H264) {
            if (!IsEqualGUID(sub, MFVideoFormat_H264) &&
                !IsEqualGUID(sub, AURORA_MFVideoFormat_H264_ES) &&
                !IsEqualGUID(sub, AURORA_MFVideoFormat_AVC1))
                return MF_E_INVALIDMEDIATYPE;
        } else {
            if (!IsEqualGUID(sub, AURORA_MFVideoFormat_HEVC) &&
                !IsEqualGUID(sub, AURORA_MFVideoFormat_HEVC_ES) &&
                !IsEqualGUID(sub, AURORA_MFVideoFormat_HVC1))
                return MF_E_INVALIDMEDIATYPE;
        }

        UINT32 w = 0, h = 0;
        bool hasSize = SUCCEEDED(MFGetAttributeSize(pType, MF_MT_FRAME_SIZE, &w, &h));
        if (hasSize && (w < AVD_MIN_CODED_DIM || w > AVD_MAX_CODED_DIM ||
                        h < AVD_MIN_CODED_DIM || h > AVD_MAX_CODED_DIM))
            return MF_E_INVALIDMEDIATYPE;

        if (dwFlags & MFT_SET_TYPE_TEST_ONLY)
            return S_OK;

        IMFMediaType *clone = nullptr;
        HRESULT hr = MFCreateMediaType(&clone);
        if (FAILED(hr))
            return hr;
        hr = pType->CopyAllItems(clone);
        if (FAILED(hr)) {
            clone->Release();
            return hr;
        }

        CloseAvdSessionLocked();
        ClearOutputQueueLocked();
        if (m_inType)
            m_inType->Release();
        m_inType = clone;
        m_fatalError = false;
        m_consecHwErrors = 0u;
        m_awaitingFormatReconfig = false;

        AvdH264Init(&m_h264, m_caps.Quirks);
        AvdHevcInit(&m_hevc, m_caps.Quirks);

        m_codedWidth = hasSize ? w : 0u;
        m_codedHeight = hasSize ? h : 0u;
        m_dispWidth = m_codedWidth;
        m_dispHeight = m_codedHeight;
        m_cropX = m_cropY = 0u;
        m_is10Bit = false;
        m_haveSpsGeometry = false;

        UINT32 fn = 30u, fd = 1u;
        if (SUCCEEDED(MFGetAttributeRatio(pType, MF_MT_FRAME_RATE, &fn, &fd)) && fn > 0u && fd > 0u) {
            m_fpsNum = fn;
            m_fpsDen = fd;
        } else {
            m_fpsNum = 30u;
            m_fpsDen = 1u;
        }

        UINT32 pn = 1u, pd = 1u;
        if (SUCCEEDED(MFGetAttributeRatio(pType, MF_MT_PIXEL_ASPECT_RATIO, &pn, &pd)) && pn > 0u && pd > 0u) {
            m_parNum = pn;
            m_parDen = pd;
        } else {
            m_parNum = 1u;
            m_parDen = 1u;
        }

        /* Parse optional out-of-band sequence header (Annex-B or avcC/hvcC). */
        UINT32 blobLen = 0;
        if ((SUCCEEDED(pType->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blobLen)) && blobLen > 0u) ||
            (SUCCEEDED(pType->GetBlobSize(MF_MT_USER_DATA, &blobLen)) && blobLen > 0u)) {
            std::vector<uint8_t> extra(blobLen);
            HRESULT hrBlob = pType->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, extra.data(), blobLen, &blobLen);
            if (FAILED(hrBlob))
                hrBlob = pType->GetBlob(MF_MT_USER_DATA, extra.data(), blobLen, &blobLen);
            if (SUCCEEDED(hrBlob) && blobLen > 0u) {
                if (m_codec == APPLE_AVD_CODEC_H264) {
                    if (AvdH264ParseExtradata(&m_h264, extra.data(), blobLen) && m_h264.ActiveSpsId >= 0) {
                        const AVD_H264_SPS &sps = m_h264.Sps[m_h264.ActiveSpsId];
                        m_codedWidth = sps.CodedWidth;
                        m_codedHeight = sps.CodedHeight;
                        m_dispWidth = sps.DisplayWidth;
                        m_dispHeight = sps.DisplayHeight;
                        m_cropX = sps.CropLeft * 2u;
                        m_cropY = sps.CropTop * 2u;
                        m_is10Bit = (sps.BitDepthLumaMinus8 != 0u);
                        m_haveSpsGeometry = true;
                    }
                } else {
                    if (AvdHevcParseExtradata(&m_hevc, extra.data(), blobLen) && m_hevc.ActiveSpsId >= 0) {
                        const AVD_HEVC_SPS &sps = m_hevc.Sps[m_hevc.ActiveSpsId];
                        m_codedWidth = sps.PicWidthInLumaSamples;
                        m_codedHeight = sps.PicHeightInLumaSamples;
                        m_dispWidth = sps.DisplayWidth;
                        m_dispHeight = sps.DisplayHeight;
                        m_cropX = sps.ConfWinLeft * 2u;
                        m_cropY = sps.ConfWinTop * 2u;
                        m_is10Bit = (sps.BitDepthLumaMinus8 != 0u);
                        m_haveSpsGeometry = true;
                    }
                }
            }
        }
        SyncAdvertisedGeometryLocked();
        return S_OK;
    }

    STDMETHODIMP SetOutputType(DWORD dwOutputStreamID, IMFMediaType *pType, DWORD dwFlags) override
    {
        if (dwOutputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;

        CritLock lk(m_cs);
        if (m_shutdown)
            return MF_E_SHUTDOWN;
        if (!pType) {
            if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) {
                if (m_outType) { m_outType->Release(); m_outType = nullptr; }
            }
            return S_OK;
        }
        if (!m_inType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;

        GUID major{}, sub{};
        if (FAILED(pType->GetGUID(MF_MT_MAJOR_TYPE, &major)) || !IsEqualGUID(major, MFMediaType_Video))
            return MF_E_INVALIDMEDIATYPE;
        if (FAILED(pType->GetGUID(MF_MT_SUBTYPE, &sub)))
            return MF_E_INVALIDMEDIATYPE;

        bool isNv12 = IsEqualGUID(sub, MFVideoFormat_NV12);
        bool isP010 = IsEqualGUID(sub, AURORA_MFVideoFormat_P010);
        if (m_codec == APPLE_AVD_CODEC_H264) {
            if (!isNv12)
                return MF_E_INVALIDMEDIATYPE;
        } else {
            if (!isNv12 && !isP010)
                return MF_E_INVALIDMEDIATYPE;
            if (m_advHaveSpsGeometry && (isP010 != m_advIs10Bit))
                return MF_E_INVALIDMEDIATYPE;
        }

        UINT32 w = 0, h = 0;
        if (SUCCEEDED(MFGetAttributeSize(pType, MF_MT_FRAME_SIZE, &w, &h))) {
            uint32_t wantW = m_advDispWidth ? m_advDispWidth : m_advCodedWidth;
            uint32_t wantH = m_advDispHeight ? m_advDispHeight : m_advCodedHeight;
            if (wantW != 0u && wantH != 0u && (w != wantW || h != wantH))
                return MF_E_INVALIDMEDIATYPE;
        }

        if (dwFlags & MFT_SET_TYPE_TEST_ONLY)
            return S_OK;

        IMFMediaType *clone = nullptr;
        HRESULT hr = MFCreateMediaType(&clone);
        if (FAILED(hr))
            return hr;
        hr = pType->CopyAllItems(clone);
        if (FAILED(hr)) {
            clone->Release();
            return hr;
        }

        if (m_outType)
            m_outType->Release();
        m_outType = clone;
        m_outIsP010 = isP010;
        if (w > 0u && h > 0u) {
            m_outWidth = w;
            m_outHeight = h;
        } else {
            m_outWidth = m_advDispWidth ? m_advDispWidth : (m_advCodedWidth ? m_advCodedWidth : 128u);
            m_outHeight = m_advDispHeight ? m_advDispHeight : (m_advCodedHeight ? m_advCodedHeight : 128u);
        }

        /* If we resumed after MF_E_TRANSFORM_STREAM_CHANGE, notify caller of pending output/input. */
        if (m_awaitingFormatReconfig) {
            m_awaitingFormatReconfig = false;
            if (!m_outQueue.empty()) {
                QueueSimpleEventLocked(METransformHaveOutput);
            } else if (m_draining) {
                QueueSimpleEventLocked(METransformDrainComplete);
            } else if (!m_eos && !m_needInputPending) {
                m_needInputPending = true;
                QueueSimpleEventLocked(METransformNeedInput);
            }
        }
        return S_OK;
    }

    STDMETHODIMP GetInputCurrentType(DWORD dwInputStreamID, IMFMediaType **ppType) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType)
            return E_POINTER;
        CritLock lk(m_cs);
        if (!m_inType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        *ppType = m_inType;
        m_inType->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetOutputCurrentType(DWORD dwOutputStreamID, IMFMediaType **ppType) override
    {
        if (dwOutputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!ppType)
            return E_POINTER;
        CritLock lk(m_cs);
        if (!m_outType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        *ppType = m_outType;
        m_outType->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetInputStatus(DWORD dwInputStreamID, DWORD *pdwFlags) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!pdwFlags)
            return E_POINTER;
        CritLock lk(m_cs);
        *pdwFlags = (m_outQueue.empty() && !m_awaitingFormatReconfig && !m_fatalError)
            ? MFT_INPUT_STATUS_ACCEPT_DATA : 0u;
        return S_OK;
    }

    STDMETHODIMP GetOutputStatus(DWORD *pdwFlags) override
    {
        if (!pdwFlags)
            return E_POINTER;
        CritLock lk(m_cs);
        *pdwFlags = (!m_outQueue.empty() || m_awaitingFormatReconfig)
            ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0u;
        return S_OK;
    }

    STDMETHODIMP SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }

    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE eMessage, ULONG_PTR ulParam) override
    {
        CritLock lk(m_cs);
        if (m_shutdown)
            return MF_E_SHUTDOWN;

        switch (eMessage) {
        case MFT_MESSAGE_SET_D3D_MANAGER:
            return SetD3DManagerLocked(reinterpret_cast<IUnknown *>(ulParam));

        case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
            if (!m_inType || !m_outType)
                return MF_E_TRANSFORM_TYPE_NOT_SET;
            if (m_fatalError)
                return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
            return EnsureAvdDeviceLocked();

        case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
            if (!m_inType || !m_outType)
                return MF_E_TRANSFORM_TYPE_NOT_SET;
            if (m_fatalError)
                return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
            {
                HRESULT hr = EnsureAvdDeviceLocked();
                if (FAILED(hr))
                    return hr;
                m_draining = false;
                m_eos = false;
                if (!m_needInputPending && m_outQueue.empty() && !m_awaitingFormatReconfig) {
                    m_needInputPending = true;
                    QueueSimpleEventLocked(METransformNeedInput);
                }
            }
            return S_OK;

        case MFT_MESSAGE_COMMAND_FLUSH:
            ClearOutputQueueLocked();
            AvdH264ResetDpb(&m_h264);
            AvdHevcResetDpb(&m_hevc);
            m_needInputPending = false;
            m_draining = false;
            m_eos = false;
            m_awaitingFormatReconfig = false;
            SyncAdvertisedGeometryLocked();
            return S_OK;

        case MFT_MESSAGE_COMMAND_DRAIN:
            m_needInputPending = false;
            m_draining = true;
            DrainDpbToOutputQueueLocked();
            if (!m_outQueue.empty()) {
                QueueSimpleEventLocked(METransformHaveOutput);
            } else {
                QueueSimpleEventLocked(METransformDrainComplete);
            }
            return S_OK;

        case MFT_MESSAGE_COMMAND_MARKER:
            if (m_eventQueue) {
                PROPVARIANT var;
                PropVariantInit(&var);
                var.vt = VT_UI8;
                var.uhVal.QuadPart = static_cast<ULONGLONG>(ulParam);
                m_eventQueue->QueueEventParamVar(METransformMarker, GUID_NULL, S_OK, &var);
            }
            return S_OK;

        case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
            m_needInputPending = false;
            m_eos = true;
            return S_OK;

        case MFT_MESSAGE_NOTIFY_END_STREAMING:
            ClearOutputQueueLocked();
            CloseAvdSessionLocked();
            m_needInputPending = false;
            m_draining = false;
            m_eos = false;
            m_awaitingFormatReconfig = false;
            SyncAdvertisedGeometryLocked();
            return S_OK;

        default:
            return S_OK;
        }
    }

    STDMETHODIMP ProcessInput(DWORD dwInputStreamID, IMFSample *pSample, DWORD) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!pSample)
            return E_POINTER;

        CritLock lk(m_cs);
        if (m_shutdown)
            return MF_E_SHUTDOWN;
        if (!IsAsyncUnlockedLocked())
            return MF_E_TRANSFORM_ASYNC_LOCKED;
        if (!m_inType || !m_outType)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (m_fatalError)
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        if (!m_needInputPending || !m_outQueue.empty() || m_awaitingFormatReconfig)
            return MF_E_NOTACCEPTING;

        HRESULT hr = EnsureAvdDeviceLocked();
        if (FAILED(hr))
            return hr;

        IMFMediaBuffer *buf = nullptr;
        DWORD bufCount = 0;
        hr = pSample->GetBufferCount(&bufCount);
        if (FAILED(hr) || bufCount == 0)
            return MF_E_INVALID_FORMAT;
        if (bufCount == 1)
            hr = pSample->GetBufferByIndex(0, &buf);
        else
            hr = pSample->ConvertToContiguousBuffer(&buf);
        if (FAILED(hr))
            return hr;

        BYTE *srcData = nullptr;
        DWORD srcLen = 0;
        hr = buf->Lock(&srcData, nullptr, &srcLen);
        if (FAILED(hr)) {
            buf->Release();
            return hr;
        }

        LONGLONG sampleTime = 0;
        bool hasTime = SUCCEEDED(pSample->GetSampleTime(&sampleTime));
        LONGLONG sampleDur = 0;
        if (FAILED(pSample->GetSampleDuration(&sampleDur)) || sampleDur <= 0)
            sampleDur = static_cast<LONGLONG>((10000000ULL * m_fpsDen) / m_fpsNum);
        int64_t pts = hasTime ? static_cast<int64_t>(sampleTime)
                              : static_cast<int64_t>(m_inputFrames * static_cast<uint64_t>(sampleDur));

        if (m_codec == APPLE_AVD_CODEC_H264)
            hr = DecodeH264SampleLocked(srcData, srcLen, pts, sampleDur);
        else
            hr = DecodeHevcSampleLocked(srcData, srcLen, pts, sampleDur);

        buf->Unlock();
        buf->Release();

        if (FAILED(hr))
            return hr;

        m_inputFrames++;
        m_needInputPending = false;

        if (!m_outQueue.empty()) {
            QueueSimpleEventLocked(METransformHaveOutput);
        } else if (!m_draining && !m_eos) {
            /* Picture buffered for B-frame reordering or parameter-set-only sample: ask for more. */
            m_needInputPending = true;
            QueueSimpleEventLocked(METransformNeedInput);
        }
        return S_OK;
    }

    STDMETHODIMP ProcessOutput(DWORD, DWORD cOutputBufferCount,
                               MFT_OUTPUT_DATA_BUFFER *pOutputSamples,
                               DWORD *pdwStatus) override
    {
        if (pdwStatus)
            *pdwStatus = 0;
        if (cOutputBufferCount < 1 || !pOutputSamples)
            return E_INVALIDARG;
        if (pOutputSamples[0].dwStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;

        CritLock lk(m_cs);
        if (m_shutdown)
            return MF_E_SHUTDOWN;
        if (!IsAsyncUnlockedLocked())
            return MF_E_TRANSFORM_ASYNC_LOCKED;

        if (m_awaitingFormatReconfig) {
            pOutputSamples[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            pOutputSamples[0].pEvents = nullptr;
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }

        if (m_outQueue.empty())
            return MF_E_TRANSFORM_NEED_MORE_INPUT;

        /* Format-change sentinels are ordered strictly AFTER flushed old-format frames
         * and BEFORE new-format frames so old samples are never delivered under the new type. */
        if (m_outQueue.front().formatChange) {
            OutputItem sentinel = m_outQueue.front();
            m_outQueue.pop_front();
            m_advCodedWidth = sentinel.newCodedW;
            m_advCodedHeight = sentinel.newCodedH;
            m_advDispWidth = sentinel.newDispW;
            m_advDispHeight = sentinel.newDispH;
            m_advIs10Bit = sentinel.newIs10Bit;
            m_advHaveSpsGeometry = true;
            m_awaitingFormatReconfig = true;
            pOutputSamples[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            pOutputSamples[0].pEvents = nullptr;
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }

        IMFSample *ready = m_outQueue.front().sample;

        if (pOutputSamples[0].pSample == nullptr) {
            pOutputSamples[0].pSample = ready;
            m_outQueue.pop_front();
        } else {
            /* Copy CPU buffer into caller-provided output sample before popping m_outQueue
             * so a retryable failure (e.g. MF_E_BUFFERTOOSMALL) never drops the frame. */
            IMFMediaBuffer *srcBuf = nullptr;
            IMFMediaBuffer *dstBuf = nullptr;
            HRESULT hr = ready->ConvertToContiguousBuffer(&srcBuf);
            if (SUCCEEDED(hr))
                hr = pOutputSamples[0].pSample->GetBufferByIndex(0, &dstBuf);
            if (SUCCEEDED(hr)) {
                BYTE *sp = nullptr, *dp = nullptr;
                DWORD slen = 0, dmax = 0;
                if (SUCCEEDED(srcBuf->Lock(&sp, nullptr, &slen)) &&
                    SUCCEEDED(dstBuf->Lock(&dp, &dmax, nullptr))) {
                    if (slen <= dmax) {
                        memcpy(dp, sp, slen);
                        dstBuf->SetCurrentLength(slen);
                    } else {
                        hr = MF_E_BUFFERTOOSMALL;
                    }
                    dstBuf->Unlock();
                    srcBuf->Unlock();
                } else {
                    if (sp) srcBuf->Unlock();
                    hr = E_FAIL;
                }
            }
            if (SUCCEEDED(hr)) {
                LONGLONG st = 0, sd = 0;
                if (SUCCEEDED(ready->GetSampleTime(&st)))
                    pOutputSamples[0].pSample->SetSampleTime(st);
                if (SUCCEEDED(ready->GetSampleDuration(&sd)))
                    pOutputSamples[0].pSample->SetSampleDuration(sd);
                pOutputSamples[0].pSample->SetUINT32(AURORA_MFSampleExtension_CleanPoint, TRUE);
            }
            if (srcBuf) srcBuf->Release();
            if (dstBuf) dstBuf->Release();
            if (FAILED(hr))
                return hr;
            ready->Release();
            m_outQueue.pop_front();
        }

        pOutputSamples[0].dwStatus = 0;
        pOutputSamples[0].pEvents = nullptr;

        if (!m_outQueue.empty()) {
            QueueSimpleEventLocked(METransformHaveOutput);
        } else if (m_draining) {
            QueueSimpleEventLocked(METransformDrainComplete);
        } else if (!m_eos && !m_needInputPending) {
            m_needInputPending = true;
            QueueSimpleEventLocked(METransformNeedInput);
        }
        return S_OK;
    }

private:
    bool IsAsyncUnlockedLocked() const
    {
        if (!m_attrs)
            return false;
        UINT32 unlocked = 0;
        return SUCCEEDED(m_attrs->GetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, &unlocked)) && unlocked != 0;
    }

    void QueueSimpleEventLocked(MediaEventType met, HRESULT hrStatus = S_OK)
    {
        if (m_eventQueue)
            m_eventQueue->QueueEventParamVar(met, GUID_NULL, hrStatus, nullptr);
    }

    void ClearOutputQueueLocked()
    {
        while (!m_outQueue.empty()) {
            if (m_outQueue.front().sample)
                m_outQueue.front().sample->Release();
            m_outQueue.pop_front();
        }
    }

    void SyncAdvertisedGeometryLocked()
    {
        m_advCodedWidth = m_codedWidth;
        m_advCodedHeight = m_codedHeight;
        m_advDispWidth = m_dispWidth;
        m_advDispHeight = m_dispHeight;
        m_advIs10Bit = m_is10Bit;
        m_advHaveSpsGeometry = m_haveSpsGeometry;
    }

    /* ---------------- D3D11 / DXGI Device Manager ---------------- */

    void ReleaseD3DManagerLocked()
    {
        if (m_dxgiManager) {
            if (m_dxgiDevHandle) {
                m_dxgiManager->CloseDeviceHandle(m_dxgiDevHandle);
                m_dxgiDevHandle = nullptr;
            }
            m_dxgiManager->Release();
            m_dxgiManager = nullptr;
        }
    }

    HRESULT SetD3DManagerLocked(IUnknown *pUnk)
    {
        ReleaseD3DManagerLocked();
        if (!pUnk)
            return S_OK;

        IMFDXGIDeviceManager *mgr = nullptr;
        HRESULT hr = pUnk->QueryInterface(IID_IMFDXGIDeviceManager, reinterpret_cast<void **>(&mgr));
        if (FAILED(hr) || !mgr)
            return E_INVALIDARG;

        HANDLE hDev = nullptr;
        hr = mgr->OpenDeviceHandle(&hDev);
        if (FAILED(hr) || !hDev) {
            mgr->Release();
            return hr;
        }

        m_dxgiManager = mgr;
        m_dxgiDevHandle = hDev;
        return S_OK;
    }

    HRESULT CreateD3D11SampleLocked(const uint8_t *yCpu, const uint8_t *uvCpu, uint32_t srcStride,
                                    uint32_t outW, uint32_t outH, bool is10Bit,
                                    int64_t pts, int64_t dur, IMFSample **ppSample)
    {
        if (!m_dxgiManager || !m_dxgiDevHandle)
            return E_FAIL;

        ID3D11Device *dev = nullptr;
        HRESULT hr = m_dxgiManager->LockDevice(m_dxgiDevHandle, IID_ID3D11Device,
                                               reinterpret_cast<void **>(&dev), TRUE);
        if (hr == MF_E_DXGI_NEW_VIDEO_DEVICE) {
            m_dxgiManager->CloseDeviceHandle(m_dxgiDevHandle);
            m_dxgiDevHandle = nullptr;
            hr = m_dxgiManager->OpenDeviceHandle(&m_dxgiDevHandle);
            if (SUCCEEDED(hr)) {
                hr = m_dxgiManager->LockDevice(m_dxgiDevHandle, IID_ID3D11Device,
                                               reinterpret_cast<void **>(&dev), TRUE);
            }
        }
        if (FAILED(hr) || !dev)
            return FAILED(hr) ? hr : E_FAIL;

        /* Guarantee UnlockDevice on every exit path (AVD-MFT-F20). */
        struct DevUnlockGuard {
            IMFDXGIDeviceManager *mgr;
            HANDLE h;
            ~DevUnlockGuard() { mgr->UnlockDevice(h, FALSE); }
        } unlockGuard{m_dxgiManager, m_dxgiDevHandle};

        DXGI_FORMAT fmt = is10Bit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        uint32_t rowBytes = outW * (is10Bit ? 2u : 1u);

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = outW;
        desc.Height = outH;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        ID3D11Texture2D *dstTex = nullptr;
        hr = dev->CreateTexture2D(&desc, nullptr, &dstTex);
        if (FAILED(hr)) {
            desc.BindFlags = 0;
            hr = dev->CreateTexture2D(&desc, nullptr, &dstTex);
        }
        if (FAILED(hr) || !dstTex) {
            dev->Release();
            return FAILED(hr) ? hr : E_FAIL;
        }

        D3D11_TEXTURE2D_DESC stgDesc = desc;
        stgDesc.Usage = D3D11_USAGE_STAGING;
        stgDesc.BindFlags = 0;
        stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        ID3D11Texture2D *stgTex = nullptr;
        hr = dev->CreateTexture2D(&stgDesc, nullptr, &stgTex);
        if (FAILED(hr) || !stgTex) {
            dstTex->Release();
            dev->Release();
            return FAILED(hr) ? hr : E_FAIL;
        }

        ID3D11DeviceContext *d3dCtx = nullptr;
        dev->GetImmediateContext(&d3dCtx);
        if (!d3dCtx) {
            stgTex->Release();
            dstTex->Release();
            dev->Release();
            return E_FAIL;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr = d3dCtx->Map(stgTex, 0, D3D11_MAP_WRITE, 0, &mapped);
        if (SUCCEEDED(hr) && mapped.pData && mapped.RowPitch >= rowBytes) {
            uint8_t *dstY = static_cast<uint8_t *>(mapped.pData);
            for (uint32_t y = 0; y < outH; ++y) {
                memcpy(dstY + static_cast<size_t>(y) * mapped.RowPitch,
                       yCpu + static_cast<size_t>(y) * srcStride,
                       rowBytes);
            }
            uint8_t *dstUV = dstY + static_cast<size_t>(outH) * mapped.RowPitch;
            for (uint32_t y = 0; y < outH / 2u; ++y) {
                memcpy(dstUV + static_cast<size_t>(y) * mapped.RowPitch,
                       uvCpu + static_cast<size_t>(y) * srcStride,
                       rowBytes);
            }
            d3dCtx->Unmap(stgTex, 0);
            d3dCtx->CopyResource(dstTex, stgTex);
        } else {
            if (SUCCEEDED(hr))
                d3dCtx->Unmap(stgTex, 0);
            hr = E_FAIL;
        }

        d3dCtx->Release();
        stgTex->Release();
        dev->Release();

        if (FAILED(hr)) {
            dstTex->Release();
            return hr;
        }

        IMFMediaBuffer *dxgiBuf = nullptr;
        hr = MFCreateDXGISurfaceBuffer(IID_ID3D11Texture2D, dstTex, 0, FALSE, &dxgiBuf);
        dstTex->Release();
        if (FAILED(hr))
            return hr;

        IMF2DBuffer *buf2d = nullptr;
        if (SUCCEEDED(dxgiBuf->QueryInterface(IID_IMF2DBuffer, reinterpret_cast<void **>(&buf2d)))) {
            DWORD len2d = 0;
            if (SUCCEEDED(buf2d->GetContiguousLength(&len2d)))
                (void)dxgiBuf->SetCurrentLength(len2d);
            buf2d->Release();
        }

        IMFSample *sample = nullptr;
        hr = MFCreateSample(&sample);
        if (FAILED(hr)) {
            dxgiBuf->Release();
            return hr;
        }
        sample->AddBuffer(dxgiBuf);
        dxgiBuf->Release();
        sample->SetSampleTime(pts);
        sample->SetSampleDuration(dur);
        sample->SetUINT32(AURORA_MFSampleExtension_CleanPoint, TRUE);
        *ppSample = sample;
        return S_OK;
    }

    HRESULT CreateCpuSampleLocked(const uint8_t *yCpu, const uint8_t *uvCpu, uint32_t srcStride,
                                  uint32_t outW, uint32_t outH, bool is10Bit,
                                  int64_t pts, int64_t dur, IMFSample **ppSample)
    {
        uint32_t rowBytes = outW * (is10Bit ? 2u : 1u);
        size_t yBytes = static_cast<size_t>(rowBytes) * outH;
        size_t uvBytes = static_cast<size_t>(rowBytes) * (outH / 2u);
        DWORD totalBytes = static_cast<DWORD>(yBytes + uvBytes);

        IMFSample *sample = nullptr;
        IMFMediaBuffer *memBuf = nullptr;
        HRESULT hr = MFCreateSample(&sample);
        if (FAILED(hr))
            return hr;
        hr = MFCreateMemoryBuffer(totalBytes, &memBuf);
        if (FAILED(hr)) {
            sample->Release();
            return hr;
        }

        BYTE *dst = nullptr;
        hr = memBuf->Lock(&dst, nullptr, nullptr);
        if (FAILED(hr)) {
            memBuf->Release();
            sample->Release();
            return hr;
        }
        for (uint32_t y = 0; y < outH; ++y)
            memcpy(dst + static_cast<size_t>(y) * rowBytes,
                   yCpu + static_cast<size_t>(y) * srcStride, rowBytes);
        BYTE *dstUV = dst + yBytes;
        for (uint32_t y = 0; y < outH / 2u; ++y)
            memcpy(dstUV + static_cast<size_t>(y) * rowBytes,
                   uvCpu + static_cast<size_t>(y) * srcStride, rowBytes);
        memBuf->Unlock();
        memBuf->SetCurrentLength(totalBytes);

        sample->AddBuffer(memBuf);
        memBuf->Release();
        sample->SetSampleTime(pts);
        sample->SetSampleDuration(dur);
        sample->SetUINT32(AURORA_MFSampleExtension_CleanPoint, TRUE);
        *ppSample = sample;
        return S_OK;
    }

    HRESULT CreateOutputSampleLocked(const uint8_t *yCpu, const uint8_t *uvCpu, uint32_t srcStride,
                                     uint32_t outW, uint32_t outH, bool is10Bit,
                                     int64_t pts, int64_t dur, IMFSample **ppSample)
    {
        if (m_dxgiManager && m_dxgiDevHandle) {
            HRESULT hr = CreateD3D11SampleLocked(yCpu, uvCpu, srcStride, outW, outH, is10Bit,
                                                 pts, dur, ppSample);
            if (SUCCEEDED(hr))
                return S_OK;
        }
        return CreateCpuSampleLocked(yCpu, uvCpu, srcStride, outW, outH, is10Bit,
                                     pts, dur, ppSample);
    }

    /* ---------------- Transient AppleAvd Handle & DMA Buffers ---------------- */

    bool AllocAvdBufLocked(uint64_t bytes, AVD_ALLOC_BUF_OUT *out)
    {
        memset(out, 0, sizeof(*out));
        if (m_hDev == INVALID_HANDLE_VALUE)
            return false;
        AVD_ALLOC_BUF_IN in{};
        in.Size = bytes;
        DWORD br = 0;
        if (!DeviceIoControl(m_hDev, IOCTL_AVD_ALLOC_BUF, &in, sizeof(in),
                             out, sizeof(*out), &br, nullptr) ||
            out->Handle == 0 || out->UserVa == 0) {
            memset(out, 0, sizeof(*out));
            return false;
        }
        return true;
    }

    void FreeAvdBufLocked(AVD_ALLOC_BUF_OUT *buf)
    {
        if (buf->Handle != 0 && m_hDev != INVALID_HANDLE_VALUE) {
            AVD_FREE_BUF_IN in{};
            in.Handle = buf->Handle;
            DWORD br = 0;
            (void)DeviceIoControl(m_hDev, IOCTL_AVD_FREE_BUF, &in, sizeof(in),
                                  nullptr, 0, &br, nullptr);
        }
        memset(buf, 0, sizeof(*buf));
    }

    void FreeFrameAndScratchBuffersLocked()
    {
        FreeAvdBufLocked(&m_scratchBuf);
        for (auto &sb : m_slotBufs)
            FreeAvdBufLocked(&sb);
        m_slotBufs.clear();
        for (uint32_t i = 0; i < AVD_H264_MAX_DPB_SLOTS; ++i)
            memset(&m_h264.Dpb[i], 0, sizeof(m_h264.Dpb[i]));
        m_h264.DpbSlotCount = 0u;
        for (uint32_t i = 0; i < AVD_HEVC_MAX_DPB_SLOTS; ++i)
            memset(&m_hevc.Dpb[i], 0, sizeof(m_hevc.Dpb[i]));
        m_hevc.DpbSlotCount = 0u;
        m_bufsAllocated = false;
        m_allocW = m_allocH = m_allocBitDepth = 0u;
    }

    void FreeAvdBuffersLocked()
    {
        FreeAvdBufLocked(&m_sliceBuf);
        FreeFrameAndScratchBuffersLocked();
    }

    void CloseAvdSessionLocked()
    {
        FreeAvdBuffersLocked();
        if (m_hDev != INVALID_HANDLE_VALUE) {
            CloseHandle(m_hDev);
            m_hDev = INVALID_HANDLE_VALUE;
        }
        AvdWddmVideoClose(&m_wddm);
        m_wddmTried = false;
    }

    HRESULT EnsureAvdDeviceLocked()
    {
        if (m_hDev != INVALID_HANDLE_VALUE)
            return S_OK;
        m_hDev = CreateFileA(APPLE_AVD_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (m_hDev == INVALID_HANDLE_VALUE)
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

        AVD_CAPS_OUT liveCaps{};
        DWORD br = 0;
        uint32_t needCap = (m_codec == APPLE_AVD_CODEC_HEVC) ? APPLE_AVD_CAP_HEVC : APPLE_AVD_CAP_H264;
        if (!DeviceIoControl(m_hDev, IOCTL_AVD_GET_CAPS, nullptr, 0,
                             &liveCaps, sizeof(liveCaps), &br, nullptr) ||
            !liveCaps.Ready || !liveCaps.QfwActive || (liveCaps.Capabilities & needCap) == 0u) {
            CloseHandle(m_hDev);
            m_hDev = INVALID_HANDLE_VALUE;
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }
        m_caps = liveCaps;
        m_h264.Quirks = m_caps.Quirks;
        m_hevc.Quirks = m_caps.Quirks;

        if (!m_wddmTried) {
            m_wddmTried = true;
            /* Best-effort WDDM Node 1 (Video Decode) tracking; non-fatal if unavailable. */
            (void)AvdWddmVideoInit(&m_wddm, 1u);
        }
        return S_OK;
    }

    bool EnsureSliceBufLocked(size_t needBytes)
    {
        size_t req = (needBytes < (256u * 1024u)) ? (256u * 1024u) : AvdAlignUpU64(needBytes, 65536ULL);
        if (m_sliceBuf.Handle != 0 && m_sliceBuf.Size >= req)
            return true;
        FreeAvdBufLocked(&m_sliceBuf);
        return AllocAvdBufLocked(req, &m_sliceBuf);
    }

    HRESULT EnsureH264BuffersLocked(const AVD_H264_SPS &sps)
    {
        uint32_t bd = 8u + sps.BitDepthLumaMinus8;
        if (m_bufsAllocated && m_allocW == sps.CodedWidth &&
            m_allocH == sps.CodedHeight && m_allocBitDepth == bd)
            return S_OK;

        if (!AvdH264CalcBufferLayout(&sps, m_caps.Quirks, 0u, &m_h264Layout))
            return MF_E_INVALIDMEDIATYPE;

        /* Preserve m_sliceBuf (current access unit's slice payloads and NalIova
         * pointers are already staged in it); only reallocate scratch and DPB slots. */
        FreeFrameAndScratchBuffersLocked();
        AvdH264ResetDpb(&m_h264);

        if (!AllocAvdBufLocked(m_h264Layout.ScratchBufSize, &m_scratchBuf))
            return E_OUTOFMEMORY;
        memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_scratchBuf.UserVa)),
               0, static_cast<size_t>(m_scratchBuf.Size));
        AvdH264FillScratchIovas(m_scratchBuf.Iova, &m_h264Layout, &m_h264Scratch);

        uint32_t slots = sps.MaxNumRefFrames + 3u;
        if (slots < 4u) slots = 4u;
        if (slots > AVD_H264_MAX_DPB_SLOTS) slots = AVD_H264_MAX_DPB_SLOTS;

        m_slotBufs.resize(slots);
        for (uint32_t i = 0; i < slots; ++i) {
            if (!AllocAvdBufLocked(m_h264Layout.FrameBufSize, &m_slotBufs[i])) {
                FreeFrameAndScratchBuffersLocked();
                return E_OUTOFMEMORY;
            }
            memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_slotBufs[i].UserVa)),
                   0, static_cast<size_t>(m_slotBufs[i].Size));
            AvdH264BindSlot(&m_h264, i, m_slotBufs[i].Iova, &m_h264Layout, &m_slotBufs[i]);
        }

        m_bufsAllocated = true;
        m_allocW = sps.CodedWidth;
        m_allocH = sps.CodedHeight;
        m_allocBitDepth = bd;
        return S_OK;
    }

    HRESULT EnsureHevcBuffersLocked(const AVD_HEVC_SPS &sps, const AVD_HEVC_PPS &pps)
    {
        uint32_t bd = 8u + sps.BitDepthLumaMinus8;
        if (m_bufsAllocated && m_allocW == sps.PicWidthInLumaSamples &&
            m_allocH == sps.PicHeightInLumaSamples && m_allocBitDepth == bd)
            return S_OK;

        if (!AvdHevcCalcBufferLayout(&sps, &pps, 0u, &m_hevcLayout))
            return MF_E_INVALIDMEDIATYPE;

        /* Preserve m_sliceBuf (staged slice NALs/NalIovas); only reallocate scratch and DPB slots. */
        FreeFrameAndScratchBuffersLocked();
        AvdHevcResetDpb(&m_hevc);

        if (!AllocAvdBufLocked(m_hevcLayout.ScratchBufSize, &m_scratchBuf))
            return E_OUTOFMEMORY;
        memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_scratchBuf.UserVa)),
               0, static_cast<size_t>(m_scratchBuf.Size));
        AvdHevcFillScratchIovas(m_scratchBuf.Iova, &m_hevcLayout, &m_hevcScratch);

        uint32_t slots = static_cast<uint32_t>(sps.MaxDecPicBufferingMinus1) + 4u;
        if (slots < 6u) slots = 6u;
        if (slots > AVD_HEVC_MAX_DPB_SLOTS) slots = AVD_HEVC_MAX_DPB_SLOTS;

        m_slotBufs.resize(slots);
        for (uint32_t i = 0; i < slots; ++i) {
            if (!AllocAvdBufLocked(m_hevcLayout.FrameBufSize, &m_slotBufs[i])) {
                FreeFrameAndScratchBuffersLocked();
                return E_OUTOFMEMORY;
            }
            memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_slotBufs[i].UserVa)),
                   0, static_cast<size_t>(m_slotBufs[i].Size));
            AvdHevcBindSlot(&m_hevc, i, m_slotBufs[i].Iova, &m_hevcLayout, &m_slotBufs[i]);
        }

        m_bufsAllocated = true;
        m_allocW = sps.PicWidthInLumaSamples;
        m_allocH = sps.PicHeightInLumaSamples;
        m_allocBitDepth = bd;
        return S_OK;
    }

    HRESULT SubmitAvdProgramLocked(uint32_t codec, const uint32_t *words, uint32_t count,
                                   uint32_t ppKicks)
    {
        if (m_hDev == INVALID_HANDLE_VALUE || count == 0u || count > APPLE_AVD_MAX_PROG_WORDS)
            return E_FAIL;

        size_t inBytes = offsetof(AVD_SUBMIT_IN, Words) + static_cast<size_t>(count) * sizeof(uint32_t);
        m_submitScratch.resize(inBytes);
        AVD_SUBMIT_IN *subIn = reinterpret_cast<AVD_SUBMIT_IN *>(m_submitScratch.data());
        memset(subIn, 0, offsetof(AVD_SUBMIT_IN, Words));
        subIn->Codec = codec;
        subIn->ProgWords = count;
        subIn->PpKicks = (ppKicks == 0u) ? 1u : ppKicks;
        subIn->TimeoutMs = 2000u;
        memcpy(subIn->Words, words, static_cast<size_t>(count) * sizeof(uint32_t));

        AVD_SUBMIT_OUT subOut{};
        DWORD br = 0;

        uint64_t wtag = AvdWddmVideoBegin(&m_wddm, 1500u);
        BOOL ok = DeviceIoControl(m_hDev, IOCTL_AVD_SUBMIT, subIn, static_cast<DWORD>(inBytes),
                                  &subOut, sizeof(subOut), &br, nullptr);
        if (wtag != 0ULL)
            AvdWddmVideoEnd(&m_wddm, wtag);

        if (ok && subOut.Status == 0u && subOut.DartError == 0u) {
            m_consecHwErrors = 0u;
            return S_OK;
        }

        {
            DWORD gle = ok ? 0u : GetLastError();
            char dbg[256];
            snprintf(dbg, sizeof(dbg),
                     "AuroraVideoDecMft: IOCTL_AVD_SUBMIT failed codec=%u words=%u kicks=%u "
                     "ok=%d gle=%lu status=%u vp=%u desc=0x%x notify=0x%x dart=0x%x fault=0x%llx us=%u\n",
                     codec, count, subIn->PpKicks, ok ? 1 : 0, static_cast<unsigned long>(gle),
                     subOut.Status, subOut.VpUsed, subOut.DescStatus, subOut.NotifyWord,
                     subOut.DartError, static_cast<unsigned long long>(subOut.DartFaultAddr),
                     subOut.ElapsedUs);
            OutputDebugStringA(dbg);
        }

        m_consecHwErrors++;
        bool noReset = (m_caps.Quirks & APPLE_AVD_QUIRK_NO_RECOVERY_RESET) != 0u;
        bool recovered = false;

        /* AppleAvd.sys already auto-recovers internally on timeout/fault, and
         * IOCTL_AVD_RESET is restricted to Admin + single open handle. Probe
         * IOCTL_AVD_GET_CAPS first so sandboxed/multi-tab clients keep playing. */
        if (!noReset && m_consecHwErrors < 3u) {
            AVD_CAPS_OUT liveCaps{};
            DWORD cbr = 0;
            if (DeviceIoControl(m_hDev, IOCTL_AVD_GET_CAPS, nullptr, 0,
                                &liveCaps, sizeof(liveCaps), &cbr, nullptr) &&
                liveCaps.Ready != 0u && liveCaps.QfwActive != 0u) {
                m_caps = liveCaps;
                recovered = true;
            } else {
                DWORD rbr = 0;
                if (DeviceIoControl(m_hDev, IOCTL_AVD_RESET, nullptr, 0, nullptr, 0, &rbr, nullptr)) {
                    recovered = true;
                } else {
                    DWORD err = GetLastError();
                    if (err == ERROR_ACCESS_DENIED || err == ERROR_BUSY) {
                        memset(&liveCaps, 0, sizeof(liveCaps));
                        cbr = 0;
                        if (DeviceIoControl(m_hDev, IOCTL_AVD_GET_CAPS, nullptr, 0,
                                            &liveCaps, sizeof(liveCaps), &cbr, nullptr) &&
                            liveCaps.Ready != 0u && liveCaps.QfwActive != 0u) {
                            m_caps = liveCaps;
                            recovered = true;
                        }
                    }
                }
            }
        }

        if (!recovered || m_consecHwErrors >= 3u) {
            m_fatalError = true;
            CloseAvdSessionLocked();
            QueueSimpleEventLocked(MEError, MF_E_UNSUPPORTED_BYTESTREAM_TYPE);
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }
        return E_FAIL;
    }

    void UpdateGeometryAndCheckFormatChangeLocked(uint32_t codedW, uint32_t codedH,
                                                  uint32_t dispW, uint32_t dispH,
                                                  uint32_t cropX, uint32_t cropY,
                                                  bool is10Bit)
    {
        bool needStreamChange = m_outType &&
            (m_outWidth != dispW || m_outHeight != dispH || m_outIsP010 != is10Bit);
        /* Avoid duplicating identical trailing format-change sentinels. */
        if (needStreamChange && !m_outQueue.empty() && m_outQueue.back().formatChange &&
            m_outQueue.back().newDispW == dispW && m_outQueue.back().newDispH == dispH &&
            m_outQueue.back().newIs10Bit == is10Bit) {
            needStreamChange = false;
        }

        m_codedWidth = codedW;
        m_codedHeight = codedH;
        m_dispWidth = dispW;
        m_dispHeight = dispH;
        m_cropX = cropX;
        m_cropY = cropY;
        m_is10Bit = is10Bit;
        m_haveSpsGeometry = true;

        if (needStreamChange) {
            OutputItem sentinel{};
            sentinel.formatChange = true;
            sentinel.newCodedW = codedW;
            sentinel.newCodedH = codedH;
            sentinel.newDispW = dispW;
            sentinel.newDispH = dispH;
            sentinel.newIs10Bit = is10Bit;
            m_outQueue.push_back(sentinel);
        } else if (m_outQueue.empty()) {
            SyncAdvertisedGeometryLocked();
        }
    }

    void PopReadyOutputsLocked(bool drain)
    {
        if (m_codec == APPLE_AVD_CODEC_H264) {
            int32_t slot;
            while ((slot = AvdH264PopOutput(&m_h264, drain)) >= 0) {
                const AVD_H264_DPB_SLOT &ds = m_h264.Dpb[slot];
                const AVD_ALLOC_BUF_OUT *ab = static_cast<const AVD_ALLOC_BUF_OUT *>(ds.UserCookie);
                if (ab && ab->UserVa != 0) {
                    const uint8_t *base = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(ab->UserVa));
                    uint32_t cx = (m_cropX + m_dispWidth <= m_h264Layout.CodedWidth) ? (m_cropX & ~1u) : 0u;
                    uint32_t cy = (m_cropY + m_dispHeight <= m_h264Layout.CodedHeight) ? (m_cropY & ~1u) : 0u;
                    const uint8_t *yPtr = base + static_cast<size_t>(cy) * m_h264Layout.YStride + cx;
                    const uint8_t *uvPtr = base + m_h264Layout.YSize +
                                           static_cast<size_t>(cy / 2u) * m_h264Layout.YStride + cx;
                    IMFSample *samp = nullptr;
                    if (SUCCEEDED(CreateOutputSampleLocked(yPtr, uvPtr, m_h264Layout.YStride,
                                                           m_dispWidth, m_dispHeight, false,
                                                           ds.Pts, ds.Duration, &samp))) {
                        OutputItem item{};
                        item.sample = samp;
                        m_outQueue.push_back(item);
                    }
                }
                AvdH264ReleaseOutputSlot(&m_h264, slot);
            }
        } else {
            int32_t slot;
            while ((slot = AvdHevcPopOutput(&m_hevc, drain)) >= 0) {
                const AVD_HEVC_DPB_SLOT &ds = m_hevc.Dpb[slot];
                const AVD_ALLOC_BUF_OUT *ab = static_cast<const AVD_ALLOC_BUF_OUT *>(ds.UserCookie);
                if (ab && ab->UserVa != 0) {
                    const uint8_t *base = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(ab->UserVa));
                    uint32_t cx = (m_cropX + m_dispWidth <= m_hevcLayout.CodedWidth) ? (m_cropX & ~1u) : 0u;
                    uint32_t cy = (m_cropY + m_dispHeight <= m_hevcLayout.CodedHeight) ? (m_cropY & ~1u) : 0u;
                    size_t xBytes = static_cast<size_t>(cx) * (m_is10Bit ? 2u : 1u);
                    const uint8_t *yPtr = base + static_cast<size_t>(cy) * m_hevcLayout.YStride + xBytes;
                    const uint8_t *uvPtr = base + m_hevcLayout.YSize +
                                           static_cast<size_t>(cy / 2u) * m_hevcLayout.YStride + xBytes;
                    IMFSample *samp = nullptr;
                    if (SUCCEEDED(CreateOutputSampleLocked(yPtr, uvPtr, m_hevcLayout.YStride,
                                                           m_dispWidth, m_dispHeight, m_is10Bit,
                                                           ds.Pts, ds.Duration, &samp))) {
                        OutputItem item{};
                        item.sample = samp;
                        m_outQueue.push_back(item);
                    }
                }
                AvdHevcReleaseOutputSlot(&m_hevc, slot);
            }
        }
    }

    void DrainDpbToOutputQueueLocked()
    {
        PopReadyOutputsLocked(true);
    }

    /* ---------------- H.264 Sample Decode ---------------- */

    HRESULT DecodeH264SampleLocked(const uint8_t *data, size_t len, int64_t pts, int64_t dur)
    {
        if (!data || len == 0u)
            return S_OK;

        AVD_NAL_ITER it;
        bool useRawSingle = false;
        if (AvdIsAnnexB(data, len)) {
            AvdNalIterInitAnnexB(&it, data, len);
        } else if (m_h264.NalLengthSize != 0u) {
            if (!AvdNalIterInitLengthPrefixed(&it, data, len, m_h264.NalLengthSize))
                return MF_E_INVALID_FORMAT;
        } else {
            useRawSingle = true;
        }

        if (!EnsureSliceBufLocked(len + 4096u))
            return E_OUTOFMEMORY;

        uint8_t *sliceCpu = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_sliceBuf.UserVa));
        size_t sliceOff = 0u;

        AVD_H264_SLICE_INPUT slices[AVD_H264_MAX_SLICES];
        uint32_t numSlices = 0u;

        auto handleNal = [&](const uint8_t *nal, size_t nlen) -> bool {
            if (!nal || nlen == 0u)
                return true;
            uint8_t ntype = nal[0] & 0x1fu;
            if (ntype == AVD_H264_NAL_SPS) {
                if (!AvdH264ParseSps(&m_h264, nal, nlen, nullptr))
                    return false;
            } else if (ntype == AVD_H264_NAL_PPS) {
                if (!AvdH264ParsePps(&m_h264, nal, nlen, nullptr))
                    return false;
            } else if (ntype == AVD_H264_NAL_SLICE || ntype == AVD_H264_NAL_SLICE_IDR) {
                if (numSlices >= AVD_H264_MAX_SLICES)
                    return false;
                if (!AvdH264ParseSliceHeader(&m_h264, nal, nlen, &slices[numSlices].Hdr))
                    return false;
                sliceOff = AvdAlignUpU64(sliceOff, 16ULL);
                if (sliceOff + nlen + 64u > m_sliceBuf.Size)
                    return false;
                memcpy(sliceCpu + sliceOff, nal, nlen);
                memset(sliceCpu + sliceOff + nlen, 0, 64u);
                slices[numSlices].NalIova = m_sliceBuf.Iova + sliceOff;
                sliceOff += nlen + 64u;
                numSlices++;
            }
            return true;
        };

        if (useRawSingle) {
            if (!handleNal(data, len))
                return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        } else {
            AVD_NAL_SLICE nal;
            while (AvdNalIterNext(&it, &nal)) {
                if (!handleNal(nal.Data, nal.Size))
                    return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
            }
        }

        if (numSlices == 0u)
            return S_OK; /* Parameter-set / SEI / AUD only sample */

        const AVD_H264_PPS &pps = m_h264.Pps[slices[0].Hdr.PpsId];
        const AVD_H264_SPS &sps = m_h264.Sps[pps.SpsId];

        /* Flush prior pending display outputs BEFORE updating geometry or reallocating
         * buffers so old-resolution frames are queued ahead of any format-change sentinel. */
        uint32_t newCropX = sps.CropLeft * 2u;
        uint32_t newCropY = sps.CropTop * 2u;
        uint32_t newBd = 8u + sps.BitDepthLumaMinus8;
        bool geomChanged = m_bufsAllocated &&
            (m_allocW != sps.CodedWidth || m_allocH != sps.CodedHeight ||
             m_allocBitDepth != newBd || m_dispWidth != sps.DisplayWidth ||
             m_dispHeight != sps.DisplayHeight || m_cropX != newCropX || m_cropY != newCropY);
        if ((slices[0].Hdr.IsIdr || geomChanged) && m_bufsAllocated)
            PopReadyOutputsLocked(true);

        UpdateGeometryAndCheckFormatChangeLocked(sps.CodedWidth, sps.CodedHeight,
                                                 sps.DisplayWidth, sps.DisplayHeight,
                                                 newCropX, newCropY,
                                                 sps.BitDepthLumaMinus8 != 0u);

        HRESULT hr = EnsureH264BuffersLocked(sps);
        if (FAILED(hr))
            return hr;

        AVD_H264_FRAME_PREP prep{};
        if (!AvdH264BeginFrame(&m_h264, slices, numSlices, pts, dur, &prep))
            return S_OK; /* Skip unreferenceable trailing frame after seek without crashing stream */

        m_progWords.resize(APPLE_AVD_MAX_PROG_WORDS);
        AVD_PROG_BUILDER pb{};
        AvdProgInit(&pb, m_progWords.data(), static_cast<uint32_t>(m_progWords.size()));
        uint32_t ppKicks = 1u;
        if (!AvdH264BuildProgram(&m_h264, &m_h264Layout, &m_h264Scratch,
                                 slices, numSlices, &prep, &pb, &ppKicks)) {
            AvdH264ReleaseOutputSlot(&m_h264, prep.CurrSlot);
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }

        hr = SubmitAvdProgramLocked(APPLE_AVD_CODEC_H264, pb.Words, pb.Count, ppKicks);
        if (FAILED(hr)) {
            AvdH264ReleaseOutputSlot(&m_h264, prep.CurrSlot);
            return hr;
        }

        AvdH264EndFrame(&m_h264, &slices[0].Hdr, &prep);
        PopReadyOutputsLocked(false);
        return S_OK;
    }

    /* ---------------- HEVC Sample Decode ---------------- */

    HRESULT DecodeHevcSampleLocked(const uint8_t *data, size_t len, int64_t pts, int64_t dur)
    {
        if (!data || len < 2u)
            return S_OK;

        AVD_NAL_ITER it;
        bool useRawSingle = false;
        if (AvdIsAnnexB(data, len)) {
            AvdNalIterInitAnnexB(&it, data, len);
        } else if (m_hevc.NalLengthSize != 0u) {
            if (!AvdNalIterInitLengthPrefixed(&it, data, len, m_hevc.NalLengthSize))
                return MF_E_INVALID_FORMAT;
        } else {
            useRawSingle = true;
        }

        if (!EnsureSliceBufLocked(len + 4096u))
            return E_OUTOFMEMORY;

        uint8_t *sliceCpu = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_sliceBuf.UserVa));
        size_t sliceOff = 0u;

        AVD_HEVC_SLICE_INPUT slices[AVD_HEVC_MAX_SLICES];
        uint32_t numSlices = 0u;
        const AVD_HEVC_SLICE_HDR *lastIndep = nullptr;

        auto handleNal = [&](const uint8_t *nal, size_t nlen) -> bool {
            if (!nal || nlen < 2u)
                return true;
            uint8_t ntype = (nal[0] >> 1) & 0x3fu;
            if (ntype == AVD_HEVC_NAL_VPS) {
                if (!AvdHevcParseVps(&m_hevc, nal, nlen, nullptr))
                    return false;
            } else if (ntype == AVD_HEVC_NAL_SPS) {
                if (!AvdHevcParseSps(&m_hevc, nal, nlen, nullptr))
                    return false;
            } else if (ntype == AVD_HEVC_NAL_PPS) {
                if (!AvdHevcParsePps(&m_hevc, nal, nlen, nullptr))
                    return false;
            } else if (AvdHevcIsVclSliceNal(ntype)) {
                if (numSlices >= AVD_HEVC_MAX_SLICES)
                    return false;
                if (!AvdHevcParseSliceHeader(&m_hevc, nal, nlen, lastIndep, &slices[numSlices].Hdr))
                    return false;
                if (!slices[numSlices].Hdr.DependentSliceSegmentFlag)
                    lastIndep = &slices[numSlices].Hdr;
                sliceOff = AvdAlignUpU64(sliceOff, 16ULL);
                if (sliceOff + nlen + 64u > m_sliceBuf.Size)
                    return false;
                memcpy(sliceCpu + sliceOff, nal, nlen);
                memset(sliceCpu + sliceOff + nlen, 0, 64u);
                slices[numSlices].NalIova = m_sliceBuf.Iova + sliceOff;
                sliceOff += nlen + 64u;
                numSlices++;
            }
            return true;
        };

        if (useRawSingle) {
            if (!handleNal(data, len))
                return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        } else {
            AVD_NAL_SLICE nal;
            while (AvdNalIterNext(&it, &nal)) {
                if (!handleNal(nal.Data, nal.Size))
                    return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
            }
        }

        if (numSlices == 0u)
            return S_OK;

        const AVD_HEVC_PPS &pps = m_hevc.Pps[slices[0].Hdr.PpsId];
        const AVD_HEVC_SPS &sps = m_hevc.Sps[pps.SpsId];

        uint32_t newCropX = sps.ConfWinLeft * 2u;
        uint32_t newCropY = sps.ConfWinTop * 2u;
        uint32_t newBd = 8u + sps.BitDepthLumaMinus8;
        bool geomChanged = m_bufsAllocated &&
            (m_allocW != sps.PicWidthInLumaSamples || m_allocH != sps.PicHeightInLumaSamples ||
             m_allocBitDepth != newBd || m_dispWidth != sps.DisplayWidth ||
             m_dispHeight != sps.DisplayHeight || m_cropX != newCropX || m_cropY != newCropY);
        if ((AvdHevcIsIdrNal(slices[0].Hdr.NalUnitType) || geomChanged) && m_bufsAllocated)
            PopReadyOutputsLocked(true);

        UpdateGeometryAndCheckFormatChangeLocked(sps.PicWidthInLumaSamples, sps.PicHeightInLumaSamples,
                                                 sps.DisplayWidth, sps.DisplayHeight,
                                                 newCropX, newCropY,
                                                 sps.BitDepthLumaMinus8 != 0u);

        HRESULT hr = EnsureHevcBuffersLocked(sps, pps);
        if (FAILED(hr))
            return hr;

        AVD_HEVC_FRAME_PREP prep{};
        if (!AvdHevcBeginFrame(&m_hevc, slices, numSlices, pts, dur, &prep))
            return S_OK;

        m_progWords.resize(APPLE_AVD_MAX_PROG_WORDS);
        AVD_PROG_BUILDER pb{};
        AvdProgInit(&pb, m_progWords.data(), static_cast<uint32_t>(m_progWords.size()));
        uint32_t ppKicks = 1u;
        if (!AvdHevcBuildProgram(&m_hevc, &m_hevcLayout, &m_hevcScratch,
                                 slices, numSlices, &prep, &pb, &ppKicks)) {
            AvdHevcReleaseOutputSlot(&m_hevc, prep.CurrSlot);
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }

        hr = SubmitAvdProgramLocked(APPLE_AVD_CODEC_HEVC, pb.Words, pb.Count, ppKicks);
        if (FAILED(hr)) {
            AvdHevcReleaseOutputSlot(&m_hevc, prep.CurrSlot);
            return hr;
        }

        AvdHevcEndFrame(&m_hevc, &slices[0].Hdr, &prep);
        PopReadyOutputsLocked(false);
        return S_OK;
    }

    std::atomic<long> m_ref;
    CRITICAL_SECTION m_cs{};
    uint32_t m_codec;

    IMFAttributes *m_attrs = nullptr;
    IMFAttributes *m_inAttrs = nullptr;
    IMFAttributes *m_outAttrs = nullptr;
    IMFMediaEventQueue *m_eventQueue = nullptr;
    IMFMediaType *m_inType = nullptr;
    IMFMediaType *m_outType = nullptr;

    IMFDXGIDeviceManager *m_dxgiManager = nullptr;
    HANDLE m_dxgiDevHandle = nullptr;

    HANDLE m_hDev = INVALID_HANDLE_VALUE;
    AVD_CAPS_OUT m_caps{};
    AVD_WDDM_VIDEO_CTX m_wddm{};
    bool m_wddmTried = false;

    AVD_H264_CTX m_h264{};
    AVD_H264_BUF_LAYOUT m_h264Layout{};
    AVD_H264_SCRATCH_IOVAS m_h264Scratch{};

    AVD_HEVC_CTX m_hevc{};
    AVD_HEVC_BUF_LAYOUT m_hevcLayout{};
    AVD_HEVC_SCRATCH_IOVAS m_hevcScratch{};

    AVD_ALLOC_BUF_OUT m_sliceBuf{};
    AVD_ALLOC_BUF_OUT m_scratchBuf{};
    std::vector<AVD_ALLOC_BUF_OUT> m_slotBufs;
    bool m_bufsAllocated = false;
    uint32_t m_allocW = 0u;
    uint32_t m_allocH = 0u;
    uint32_t m_allocBitDepth = 0u;

    struct OutputItem {
        IMFSample *sample = nullptr;
        bool formatChange = false;
        uint32_t newCodedW = 0u;
        uint32_t newCodedH = 0u;
        uint32_t newDispW = 0u;
        uint32_t newDispH = 0u;
        bool newIs10Bit = false;
    };

    uint32_t m_codedWidth = 0u;
    uint32_t m_codedHeight = 0u;
    uint32_t m_dispWidth = 0u;
    uint32_t m_dispHeight = 0u;
    uint32_t m_cropX = 0u;
    uint32_t m_cropY = 0u;
    uint32_t m_advCodedWidth = 0u;
    uint32_t m_advCodedHeight = 0u;
    uint32_t m_advDispWidth = 0u;
    uint32_t m_advDispHeight = 0u;
    bool m_advIs10Bit = false;
    bool m_advHaveSpsGeometry = false;
    uint32_t m_outWidth = 0u;
    uint32_t m_outHeight = 0u;
    bool m_is10Bit = false;
    bool m_outIsP010 = false;
    bool m_haveSpsGeometry = false;
    uint32_t m_fpsNum = 30u;
    uint32_t m_fpsDen = 1u;
    uint32_t m_parNum = 1u;
    uint32_t m_parDen = 1u;

    bool m_needInputPending = false;
    bool m_draining = false;
    bool m_eos = false;
    bool m_shutdown = false;
    bool m_awaitingFormatReconfig = false;
    bool m_fatalError = false;
    uint32_t m_consecHwErrors = 0u;
    uint64_t m_inputFrames = 0u;

    std::vector<uint32_t> m_progWords;
    std::vector<uint8_t> m_submitScratch;
    std::deque<OutputItem> m_outQueue;
};

/* ---------------- COM ClassFactory ---------------- */

class AuroraAvdClassFactory final : public IClassFactory {
public:
    explicit AuroraAvdClassFactory(uint32_t codec) : m_ref(1), m_codec(codec)
    {
        g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
    }
    ~AuroraAvdClassFactory()
    {
        g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override
    {
        return static_cast<ULONG>(m_ref.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override
    {
        long r = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }

    STDMETHODIMP CreateInstance(IUnknown *pUnkOuter, REFIID riid, void **ppv) override
    {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        if (!ppv) return E_POINTER;
        *ppv = nullptr;

        AuroraAvdMft *obj = new (std::nothrow) AuroraAvdMft(m_codec);
        if (!obj) return E_OUTOFMEMORY;

        HRESULT hr = obj->Init();
        if (SUCCEEDED(hr))
            hr = obj->QueryInterface(riid, ppv);
        obj->Release();
        return hr;
    }

    STDMETHODIMP LockServer(BOOL fLock) override
    {
        if (fLock) g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
        else g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
        return S_OK;
    }

private:
    std::atomic<long> m_ref;
    uint32_t m_codec;
};

/* ---------------- Registry & DLL Entry Points ---------------- */

static HRESULT RegisterComClsid(REFCLSID clsid, const wchar_t *name, const wchar_t *dllPath)
{
    wchar_t clsidStr[64]{};
    if (StringFromGUID2(clsid, clsidStr, 64) == 0)
        return E_FAIL;

    wchar_t keyPath[256]{};
    wsprintfW(keyPath, L"SOFTWARE\\Classes\\CLSID\\%s", clsidStr);

    HKEY hKey = nullptr;
    LONG rc = RegCreateKeyExW(HKEY_LOCAL_MACHINE, keyPath, 0, nullptr,
                              REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hKey, nullptr);
    if (rc != ERROR_SUCCESS)
        return HRESULT_FROM_WIN32(rc);
    RegSetValueExW(hKey, nullptr, 0, REG_SZ,
                   reinterpret_cast<const BYTE *>(name),
                   static_cast<DWORD>((wcslen(name) + 1) * sizeof(wchar_t)));

    HKEY hInproc = nullptr;
    rc = RegCreateKeyExW(hKey, L"InprocServer32", 0, nullptr,
                         REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hInproc, nullptr);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS)
        return HRESULT_FROM_WIN32(rc);

    RegSetValueExW(hInproc, nullptr, 0, REG_SZ,
                   reinterpret_cast<const BYTE *>(dllPath),
                   static_cast<DWORD>((wcslen(dllPath) + 1) * sizeof(wchar_t)));
    const wchar_t *model = L"Both";
    RegSetValueExW(hInproc, L"ThreadingModel", 0, REG_SZ,
                   reinterpret_cast<const BYTE *>(model),
                   static_cast<DWORD>((wcslen(model) + 1) * sizeof(wchar_t)));
    RegCloseKey(hInproc);
    return S_OK;
}

static void UnregisterComClsid(REFCLSID clsid)
{
    wchar_t clsidStr[64]{};
    if (StringFromGUID2(clsid, clsidStr, 64) == 0)
        return;
    wchar_t keyPath[256]{};
    wsprintfW(keyPath, L"SOFTWARE\\Classes\\CLSID\\%s", clsidStr);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, keyPath);
}

static HRESULT RegisterOneDecoder(REFCLSID clsid, const wchar_t *name, const wchar_t *hwUrl,
                                  const GUID &inSubtype, bool supportP010, const wchar_t *dllPath)
{
    HRESULT hr = RegisterComClsid(clsid, name, dllPath);
    if (FAILED(hr))
        return hr;

    MFT_REGISTER_TYPE_INFO inTypes[1] = {
        { MFMediaType_Video, inSubtype },
    };
    MFT_REGISTER_TYPE_INFO outTypes[2] = {
        { MFMediaType_Video, MFVideoFormat_NV12 },
        { MFMediaType_Video, AURORA_MFVideoFormat_P010 },
    };
    UINT32 outCount = supportP010 ? 2u : 1u;

    IMFAttributes *attrs = nullptr;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 4))) {
        attrs->SetString(MFT_ENUM_HARDWARE_URL_Attribute, hwUrl);
        attrs->SetUINT32(MF_TRANSFORM_ASYNC, TRUE);
        attrs->SetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, kHardwareVendorId);
    }

    /*
     * Per MSDN MFTRegister, MFT_ENUM_FLAG_SYNCMFT / MFT_ENUM_FLAG_ASYNCMFT /
     * MFT_ENUM_FLAG_HARDWARE are mutually exclusive at registration time
     * (combining ASYNCMFT | HARDWARE returns E_INVALIDARG); hardware MFTs are
     * inherently asynchronous via MF_TRANSFORM_ASYNC = TRUE in attrs above,
     * and callers enumerate them via MFTEnumEx/MFTEnum2 with HARDWARE (or
     * ASYNCMFT | HARDWARE).
     */
    hr = MFTRegister(clsid, MFT_CATEGORY_VIDEO_DECODER, const_cast<LPWSTR>(name),
                     MFT_ENUM_FLAG_HARDWARE,
                     1, inTypes, outCount, outTypes, attrs);
    if (attrs)
        attrs->Release();
    return hr;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_hModule = hInst;
        DisableThreadLibraryCalls(hInst);
    }
    return TRUE;
}

extern "C" HRESULT WINAPI DllCanUnloadNow()
{
    return (g_dllRefCount.load(std::memory_order_acquire) == 0) ? S_OK : S_FALSE;
}

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID *ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    uint32_t codec = 0;
    if (IsEqualCLSID(rclsid, CLSID_AuroraAvdH264Dec))
        codec = APPLE_AVD_CODEC_H264;
    else if (IsEqualCLSID(rclsid, CLSID_AuroraAvdHevcDec))
        codec = APPLE_AVD_CODEC_HEVC;
    else
        return CLASS_E_CLASSNOTAVAILABLE;

    AuroraAvdClassFactory *f = new (std::nothrow) AuroraAvdClassFactory(codec);
    if (!f) return E_OUTOFMEMORY;
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}

extern "C" HRESULT WINAPI DllRegisterServer()
{
    wchar_t dllPath[MAX_PATH]{};
    if (GetModuleFileNameW(g_hModule, dllPath, MAX_PATH) == 0)
        return HRESULT_FROM_WIN32(GetLastError());

    /* Ensure global MF Hardware Decoder policy is enabled */
    HKEY hPolicy = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                        L"SOFTWARE\\Microsoft\\Windows Media Foundation\\HardwareMFT",
                        0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hPolicy, nullptr) == ERROR_SUCCESS) {
        DWORD one = 1;
        RegSetValueExW(hPolicy, L"EnableDecoders", 0, REG_DWORD,
                       reinterpret_cast<const BYTE *>(&one), sizeof(one));
        RegCloseKey(hPolicy);
    }

    HRESULT hr = RegisterOneDecoder(CLSID_AuroraAvdH264Dec,
                                    L"Apple Silicon Hardware H.264 Decoder",
                                    L"AuroraAppleAvdH264",
                                    MFVideoFormat_H264, false, dllPath);
    if (FAILED(hr))
        return hr;

    hr = RegisterOneDecoder(CLSID_AuroraAvdHevcDec,
                            L"Apple Silicon Hardware HEVC Decoder",
                            L"AuroraAppleAvdHevc",
                            AURORA_MFVideoFormat_HEVC, true, dllPath);
    return hr;
}

extern "C" HRESULT WINAPI DllUnregisterServer()
{
    MFTUnregister(CLSID_AuroraAvdH264Dec);
    MFTUnregister(CLSID_AuroraAvdHevcDec);
    UnregisterComClsid(CLSID_AuroraAvdH264Dec);
    UnregisterComClsid(CLSID_AuroraAvdHevcDec);
    return S_OK;
}
