/* SPDX-License-Identifier: MIT */
/*
 * AuroraVideoDecMft.cpp - Windows Media Foundation Hardware Video Decoder MFT
 * (H.264, HEVC, VP9, and AV1) backed by AppleAvd.sys (M3-M6 Apple Silicon AVD).
 *
 * Implements:
 *   - IMFTransform (Async Hardware MFT model, MF_TRANSFORM_ASYNC = TRUE)
 *   - IMFMediaEventGenerator (lock-free calls into MFCreateEventQueue)
 *   - IMFShutdown (releases transient \\.\AppleAvd handle, DMA buffers, pool, D3D manager)
 *   - Ref-counted tracked ID3D11Texture2D pool (IMFTrackedSample + MF_SA_D3D11_*)
 *     with single-copy UpdateSubresource fast path, persistent staging texture
 *     for cropped / P010->NV12 fallback, and clean CPU IMFMediaBuffer fallback
 *   - Decoupled shared linear Y/UV DMA output buffer + Comp/MV-only DPB ref slots
 *   - Fail-closed multi-SoC gating via IOCTL_AVD_GET_CAPS (Ready + QfwActive/DIRECT_HOST
 *     + exact codec cap bit) and REV3/REV4 HwVersion instruction selection
 *   - Transient handle lifecycle + DART recovery probing GET_CAPS before fatal abort
 *     while honoring APPLE_AVD_QUIRK_NO_RECOVERY_RESET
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
#include <evr.h>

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
#include "AvdAv1Core.h"
#include "AvdAv1Grain.h"
#include "AvdAv1Parse.h"
#include "AvdBitReader.h"
#include "AvdH264Core.h"
#include "AvdHevcCore.h"
#include "AvdInst.h"
#include "AvdVp9Core.h"

extern "C" HRESULT WINAPI MFCreateTrackedSample(IMFTrackedSample **ppMFSample);

/* CLSID_AuroraAvdH264Dec: {A5D81420-4832-4634-8001-4155524F5241} */
DEFINE_GUID(CLSID_AuroraAvdH264Dec,
    0xa5d81420, 0x4832, 0x4634, 0x80, 0x01, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

/* CLSID_AuroraAvdHevcDec: {A5D81420-4845-5643-8002-4155524F5241} */
DEFINE_GUID(CLSID_AuroraAvdHevcDec,
    0xa5d81420, 0x4845, 0x5643, 0x80, 0x02, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

/* CLSID_AuroraAvdVp9Dec:  {A5D81420-5650-3930-8003-4155524F5241} */
DEFINE_GUID(CLSID_AuroraAvdVp9Dec,
    0xa5d81420, 0x5650, 0x3930, 0x80, 0x03, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

/* CLSID_AuroraAvdAv1Dec:  {A5D81420-4156-3031-8004-4155524F5241} */
DEFINE_GUID(CLSID_AuroraAvdAv1Dec,
    0xa5d81420, 0x4156, 0x3031, 0x80, 0x04, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41);

/* Matches DXGI adapter vendor ID 0x41525541 ("AURA"). */
static const wchar_t kHardwareVendorId[] = L"VEN_41525541";

/* Codec / format GUIDs ensured across SDK versions (exact Windows 11 SDK values) */
DEFINE_GUID(AURORA_MFVideoFormat_HEVC,
    0x43564548, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_HEVC_ES,
    0x53564548, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_HVC1,
    0x31435648, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_H264_ES,
    0x3f40f4f0, 0x5622, 0x4ff8, 0xb6, 0xd8, 0xa1, 0x7a, 0x58, 0x4b, 0xee, 0x5e);
DEFINE_GUID(AURORA_MFVideoFormat_AVC1,
    0x31435641, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_VP90,
    0x30395056, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_AV1,
    0x31305641, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(AURORA_MFVideoFormat_P010,
    0x30313050, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);

/* Standard MF attribute GUIDs ensured across SDK versions */
DEFINE_GUID(AURORA_MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE,
    0x53476a11, 0x3f13, 0x49fb, 0xac, 0x42, 0xee, 0x27, 0x33, 0xc9, 0x67, 0x41);
DEFINE_GUID(AURORA_MF_SA_D3D11_AWARE,
    0x206b4fc8, 0xfcf9, 0x4c51, 0xaf, 0xe3, 0x97, 0x64, 0x36, 0x9e, 0x33, 0xa0);
DEFINE_GUID(AURORA_MF_SA_D3D11_BINDFLAGS,
    0xeacf97ad, 0x065c, 0x4408, 0xbe, 0xe3, 0xfd, 0xcb, 0xfd, 0x12, 0x8b, 0xe2);
DEFINE_GUID(AURORA_MF_SA_D3D11_USAGE,
    0xe85fe442, 0x2ca3, 0x486e, 0xa9, 0xc7, 0x10, 0x9d, 0xda, 0x60, 0x98, 0x80);
DEFINE_GUID(AURORA_MF_SA_D3D11_SHARED,
    0x7b8f32c3, 0x6d96, 0x4b89, 0x92, 0x03, 0xdd, 0x38, 0xb6, 0x14, 0x14, 0xf3);
DEFINE_GUID(AURORA_MF_SA_D3D11_SHARED_WITHOUT_MUTEX,
    0x39dbd44d, 0x2e44, 0x4931, 0xa4, 0xc8, 0x35, 0x2d, 0x3d, 0xc4, 0x21, 0x15);
DEFINE_GUID(AURORA_MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT,
    0x851745d5, 0xc3d6, 0x476d, 0x95, 0x27, 0x49, 0x8e, 0xf2, 0xd1, 0x0d, 0x18);
DEFINE_GUID(AURORA_MF_LOW_LATENCY,
    0x9c27891a, 0xed7a, 0x40e1, 0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee);
DEFINE_GUID(AURORA_MFSampleExtension_CleanPoint,
    0x9cdf01d8, 0xa0f0, 0x43ba, 0xb0, 0x77, 0xea, 0xa0, 0x6c, 0xbd, 0x72, 0x8a);
DEFINE_GUID(AURORA_MFSampleExtension_Discontinuity,
    0x9cdf01d9, 0xa0f0, 0x43ba, 0xb0, 0x77, 0xea, 0xa0, 0x6c, 0xbd, 0x72, 0x8a);
DEFINE_GUID(AURORA_MF_MT_MINIMUM_DISPLAY_APERTURE,
    0xd7388766, 0x18fe, 0x48c6, 0xa1, 0x77, 0xee, 0x89, 0x48, 0x67, 0xc8, 0xc4);
DEFINE_GUID(AURORA_MF_MT_GEOMETRIC_APERTURE,
    0x66758743, 0x7e5f, 0x400d, 0x98, 0x0a, 0xaa, 0x85, 0x96, 0xc8, 0x56, 0x96);
DEFINE_GUID(AURORA_MF_MT_PAN_SCAN_APERTURE,
    0x79614dde, 0x9187, 0x48fb, 0xb8, 0xc7, 0x4d, 0x52, 0x68, 0x9d, 0xe6, 0x49);
DEFINE_GUID(AURORA_MF_MT_MPEG2_FLAGS,
    0x31e3991d, 0xf701, 0x4b2f, 0xb4, 0x26, 0x8a, 0xe3, 0xbd, 0xa9, 0xe0, 0x4b);
DEFINE_GUID(AURORA_MF_MT_MAX_LUMINANCE_LEVEL,
    0x50253128, 0xc110, 0x4de4, 0x98, 0xae, 0x46, 0xa3, 0x24, 0xfa, 0xe6, 0xda);
DEFINE_GUID(AURORA_MF_MT_MAX_FRAME_AVERAGE_LUMINANCE_LEVEL,
    0x58d4bf57, 0x6f52, 0x4733, 0xa1, 0x95, 0xa9, 0xe2, 0x9e, 0xcf, 0x9e, 0x27);
DEFINE_GUID(AURORA_MF_MT_MAX_MASTERING_LUMINANCE,
    0xd6c6b997, 0x272f, 0x4ca1, 0x8d, 0x00, 0x80, 0x42, 0x11, 0x1a, 0x0f, 0xf6);
DEFINE_GUID(AURORA_MF_MT_MIN_MASTERING_LUMINANCE,
    0x839a4460, 0x4e7e, 0x4b4f, 0xae, 0x79, 0xcc, 0x08, 0x90, 0x5c, 0x7b, 0x27);
DEFINE_GUID(AURORA_MF_MT_CUSTOM_VIDEO_PRIMARIES,
    0x47537213, 0x8cfb, 0x4722, 0xaa, 0x34, 0xfb, 0xc9, 0xe2, 0x4d, 0x77, 0xb8);

static HMODULE g_hModule = nullptr;
static std::atomic<long> g_dllRefCount{0};

struct CritLock {
    CRITICAL_SECTION &cs;
    explicit CritLock(CRITICAL_SECTION &c) : cs(c) { EnterCriticalSection(&cs); }
    ~CritLock() { LeaveCriticalSection(&cs); }
    CritLock(const CritLock &) = delete;
    CritLock &operator=(const CritLock &) = delete;
};

static uint32_t CodecRequiredCap(uint32_t codec)
{
    switch (codec) {
    case APPLE_AVD_CODEC_H264: return APPLE_AVD_CAP_H264;
    case APPLE_AVD_CODEC_HEVC: return APPLE_AVD_CAP_HEVC;
    case APPLE_AVD_CODEC_VP9:  return APPLE_AVD_CAP_VP9;
    case APPLE_AVD_CODEC_AV1:  return APPLE_AVD_CAP_AV1;
    default:                   return 0u;
    }
}

/* Transient probe: opens \\.\AppleAvd, checks Ready + QfwActive/DIRECT_HOST + cap bit, closes. */
static bool ProbeAppleAvdReady(uint32_t codec, AVD_CAPS_OUT *outCaps)
{
    memset(outCaps, 0, sizeof(*outCaps));
    uint32_t needCap = CodecRequiredCap(codec);
    if (needCap == 0u)
        return false;

    HANDLE h = CreateFileA(APPLE_AVD_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    DWORD br = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_AVD_GET_CAPS, nullptr, 0,
                              outCaps, sizeof(*outCaps), &br, nullptr);
    CloseHandle(h);

    if (!ok || !AvdCapsReady(outCaps))
        return false;
    return (outCaps->Capabilities & needCap) != 0u;
}

/* ---------------- Ref-Counted Tracked D3D11 Texture Pool (FM-9) ---------------- */

struct TexturePoolState {
    static constexpr size_t kMaxPooled = 12u;

    std::atomic<long> refCount{1};
    CRITICAL_SECTION cs{};
    bool abandoned = false;
    uint32_t texW = 0u;
    uint32_t texH = 0u;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    UINT reqUsage = D3D11_USAGE_DEFAULT;
    UINT reqBindFlags = 0u;
    UINT reqMiscFlags = 0u;
    D3D11_USAGE effUsage = D3D11_USAGE_DEFAULT;
    UINT effBindFlags = 0u;
    UINT effMiscFlags = 0u;
    bool effResolved = false;
    std::vector<ID3D11Texture2D *> freeList;

    TexturePoolState(uint32_t w, uint32_t h, DXGI_FORMAT f, UINT u, UINT bf, UINT mf)
        : texW(w), texH(h), fmt(f), reqUsage(u), reqBindFlags(bf), reqMiscFlags(mf)
    {
        InitializeCriticalSection(&cs);
        freeList.reserve(kMaxPooled);
    }

    ~TexturePoolState()
    {
        for (ID3D11Texture2D *t : freeList) {
            if (t)
                t->Release();
        }
        freeList.clear();
        DeleteCriticalSection(&cs);
    }

    void AddRef() { refCount.fetch_add(1, std::memory_order_relaxed); }

    void Release()
    {
        if (refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete this;
    }

    bool Matches(uint32_t w, uint32_t h, DXGI_FORMAT f, UINT u, UINT bf, UINT mf) const
    {
        return texW == w && texH == h && fmt == f &&
               reqUsage == u && reqBindFlags == bf && reqMiscFlags == mf;
    }

    void Abandon()
    {
        CritLock lk(cs);
        abandoned = true;
        for (ID3D11Texture2D *t : freeList) {
            if (t)
                t->Release();
        }
        freeList.clear();
    }

    ID3D11Texture2D *Acquire()
    {
        CritLock lk(cs);
        if (abandoned || freeList.empty())
            return nullptr;
        ID3D11Texture2D *t = freeList.back();
        freeList.pop_back();
        return t;
    }

    void Recycle(ID3D11Texture2D *tex)
    {
        if (!tex)
            return;
        CritLock lk(cs);
        if (!abandoned && freeList.size() < kMaxPooled) {
            freeList.push_back(tex);
            return;
        }
        tex->Release();
    }
};

class TrackedSampleReturnCallback final : public IMFAsyncCallback {
public:
    explicit TrackedSampleReturnCallback(TexturePoolState *pool)
        : m_ref(1), m_pool(pool)
    {
        g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
        if (m_pool)
            m_pool->AddRef();
    }

    ~TrackedSampleReturnCallback()
    {
        if (m_pool) {
            m_pool->Release();
            m_pool = nullptr;
        }
        g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback *>(this);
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
        if (r == 0)
            delete this;
        return static_cast<ULONG>(r);
    }

    STDMETHODIMP GetParameters(DWORD *, DWORD *) override { return E_NOTIMPL; }

    STDMETHODIMP Invoke(IMFAsyncResult *pAsyncResult) override
    {
        if (!pAsyncResult || !m_pool)
            return S_OK;

        IUnknown *obj = nullptr;
        if (FAILED(pAsyncResult->GetObject(&obj)) || !obj)
            return S_OK;

        IMFSample *sample = nullptr;
        if (SUCCEEDED(obj->QueryInterface(IID_IMFSample, reinterpret_cast<void **>(&sample))) && sample) {
            IMFMediaBuffer *buf = nullptr;
            ID3D11Texture2D *tex = nullptr;
            if (SUCCEEDED(sample->GetBufferByIndex(0, &buf)) && buf) {
                IMFDXGIBuffer *dxgiBuf = nullptr;
                if (SUCCEEDED(buf->QueryInterface(IID_IMFDXGIBuffer, reinterpret_cast<void **>(&dxgiBuf))) && dxgiBuf) {
                    (void)dxgiBuf->GetResource(IID_ID3D11Texture2D, reinterpret_cast<void **>(&tex));
                    dxgiBuf->Release();
                }
                buf->Release();
            }
            /* Drop the sample's DXGI buffer before checking external refcount. */
            (void)sample->RemoveAllBuffers();
            if (tex) {
                tex->AddRef();
                ULONG rc = tex->Release();
                if (rc == 1u)
                    m_pool->Recycle(tex);
                else
                    tex->Release();
            }
            sample->Release();
        }
        obj->Release();
        return S_OK;
    }

private:
    std::atomic<long> m_ref;
    TexturePoolState *m_pool;
};

/* ---------------- Pixel Conversion & VUI Helpers ---------------- */

static void CopyPlane8Or16(uint8_t *dst, size_t dstPitch,
                           const uint8_t *src, size_t srcPitch,
                           uint32_t widthPixels, uint32_t rows,
                           uint32_t texW, uint32_t texRows,
                           bool src10Bit, bool dst10Bit)
{
    uint32_t dstBpc = dst10Bit ? 2u : 1u;
    size_t copyBytes = static_cast<size_t>(widthPixels) * dstBpc;
    size_t padBytes = (texW > widthPixels) ? static_cast<size_t>(texW - widthPixels) * dstBpc : 0u;

    for (uint32_t y = 0; y < rows; ++y) {
        uint8_t *d = dst + static_cast<size_t>(y) * dstPitch;
        const uint8_t *s = src + static_cast<size_t>(y) * srcPitch;
        if (src10Bit && !dst10Bit) {
            const uint16_t *s16 = reinterpret_cast<const uint16_t *>(s);
            for (uint32_t x = 0; x < widthPixels; ++x)
                d[x] = static_cast<uint8_t>(s16[x] >> 8);
        } else {
            memcpy(d, s, copyBytes);
        }
        if (padBytes > 0u)
            memset(d + copyBytes, 0, padBytes);
    }
    for (uint32_t y = rows; y < texRows; ++y) {
        uint8_t *d = dst + static_cast<size_t>(y) * dstPitch;
        memset(d, 0, static_cast<size_t>(texW) * dstBpc);
    }
}

static UINT32 MapIsoPrimariesToMf(uint8_t p)
{
    switch (p) {
    case 1u:  return MFVideoPrimaries_BT709;
    case 4u:  return MFVideoPrimaries_BT470_2_SysM;
    case 5u:  return MFVideoPrimaries_BT470_2_SysBG;
    case 6u:  return MFVideoPrimaries_SMPTE170M;
    case 7u:  return MFVideoPrimaries_SMPTE240M;
    case 8u:  return MFVideoPrimaries_EBU3213;
    case 9u:  return MFVideoPrimaries_BT2020;
    case 11u:
    case 12u: return MFVideoPrimaries_DCI_P3;
    default:  return MFVideoPrimaries_Unknown;
    }
}

static UINT32 MapIsoTransferToMf(uint8_t t)
{
    switch (t) {
    case 1u:
    case 6u:
    case 14u:
    case 15u: return MFVideoTransFunc_709;
    case 4u:  return MFVideoTransFunc_22;
    case 5u:  return MFVideoTransFunc_28;
    case 7u:  return MFVideoTransFunc_240M;
    case 8u:  return MFVideoTransFunc_10;
    case 13u: return MFVideoTransFunc_sRGB;
    case 16u: return MFVideoTransFunc_2084;
    case 18u: return MFVideoTransFunc_HLG;
    default:  return MFVideoTransFunc_Unknown;
    }
}

static UINT32 MapIsoMatrixToMf(uint8_t m)
{
    switch (m) {
    case 1u:  return MFVideoTransferMatrix_BT709;
    case 5u:
    case 6u:  return MFVideoTransferMatrix_BT601;
    case 7u:  return MFVideoTransferMatrix_SMPTE240M;
    case 9u:
    case 10u: return MFVideoTransferMatrix_BT2020_10;
    default:  return MFVideoTransferMatrix_Unknown;
    }
}

struct PendingEvent {
    MediaEventType met = MEUnknown;
    HRESULT hrStatus = S_OK;
    bool hasUint64 = false;
    ULONGLONG u64Val = 0u;
};

struct PendingEventBatch {
    IMFMediaEventQueue *queue = nullptr;
    std::vector<PendingEvent> events;

    void AddSimple(MediaEventType met, HRESULT hr = S_OK)
    {
        PendingEvent e{};
        e.met = met;
        e.hrStatus = hr;
        events.push_back(e);
    }

    void AddUint64(MediaEventType met, ULONGLONG val)
    {
        PendingEvent e{};
        e.met = met;
        e.hrStatus = S_OK;
        e.hasUint64 = true;
        e.u64Val = val;
        events.push_back(e);
    }

    void AttachQueue(IMFMediaEventQueue *q)
    {
        if (q && !events.empty()) {
            queue = q;
            queue->AddRef();
        }
    }

    /* Must be invoked AFTER releasing m_cs! */
    void Dispatch()
    {
        if (!queue)
            return;
        for (const PendingEvent &e : events) {
            if (e.hasUint64) {
                PROPVARIANT var;
                PropVariantInit(&var);
                var.vt = VT_UI8;
                var.uhVal.QuadPart = e.u64Val;
                (void)queue->QueueEventParamVar(e.met, GUID_NULL, e.hrStatus, &var);
            } else {
                (void)queue->QueueEventParamVar(e.met, GUID_NULL, e.hrStatus, nullptr);
            }
        }
        queue->Release();
        queue = nullptr;
        events.clear();
    }
};

/* ---------------- AuroraAvdMft ---------------- */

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
        ReleaseSlotSamplesLocked();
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
        m_h264.HwVersion = m_caps.HwVersion;
        AvdHevcInit(&m_hevc, m_caps.Quirks);
        m_hevc.HwVersion = m_caps.HwVersion;
        AvdVp9Init(&m_vp9, m_caps.Quirks);
        m_vp9.HwVersion = m_caps.HwVersion;
        AvdAv1Init(&m_av1, m_caps.Quirks);
        m_av1.HwVersion = m_caps.HwVersion;

        HRESULT hr = MFCreateAttributes(&m_attrs, 10);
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
        (void)m_attrs->SetUINT32(AURORA_MF_LOW_LATENCY, FALSE);

        const wchar_t *url = L"AuroraAppleAvdH264";
        if (m_codec == APPLE_AVD_CODEC_HEVC)
            url = L"AuroraAppleAvdHevc";
        else if (m_codec == APPLE_AVD_CODEC_VP9)
            url = L"AuroraAppleAvdVp9";
        else if (m_codec == APPLE_AVD_CODEC_AV1)
            url = L"AuroraAppleAvdAv1";
        (void)m_attrs->SetString(MFT_ENUM_HARDWARE_URL_Attribute, url);
        (void)m_attrs->SetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, kHardwareVendorId);

        hr = MFCreateAttributes(&m_inAttrs, 2);
        if (FAILED(hr))
            return hr;
        hr = MFCreateAttributes(&m_outAttrs, 8);
        if (FAILED(hr))
            return hr;
        (void)m_outAttrs->SetUINT32(AURORA_MF_SA_D3D11_AWARE, TRUE);
        (void)m_outAttrs->SetUINT32(AURORA_MF_SA_D3D11_BINDFLAGS,
                                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DECODER);
        (void)m_outAttrs->SetUINT32(AURORA_MF_SA_D3D11_USAGE, D3D11_USAGE_DEFAULT);
        (void)m_outAttrs->SetUINT32(AURORA_MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT, 6u);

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

    /* ---------------- IMFMediaEventGenerator (NEVER holds m_cs across m_eventQueue) ---------------- */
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
        IMFMediaEventQueue *q = nullptr;
        {
            CritLock lk(m_cs);
            if (m_shutdown || !m_eventQueue)
                return MF_E_SHUTDOWN;
            q = m_eventQueue;
            q->AddRef();
        }
        HRESULT hr = q->BeginGetEvent(pCallback, punkState);
        q->Release();
        return hr;
    }

    STDMETHODIMP EndGetEvent(IMFAsyncResult *pResult, IMFMediaEvent **ppEvent) override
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
        HRESULT hr = q->EndGetEvent(pResult, ppEvent);
        q->Release();
        return hr;
    }

    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID guidExtendedType,
                            HRESULT hrStatus, const PROPVARIANT *pvValue) override
    {
        IMFMediaEventQueue *q = nullptr;
        {
            CritLock lk(m_cs);
            if (m_shutdown || !m_eventQueue)
                return MF_E_SHUTDOWN;
            q = m_eventQueue;
            q->AddRef();
        }
        HRESULT hr = q->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);
        q->Release();
        return hr;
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
            ReleaseSlotSamplesLocked();
            ClearVp9CachesLocked();
            ClearAv1CachesLocked();
            if (m_inType) { m_inType->Release(); m_inType = nullptr; }
            if (m_outType) { m_outType->Release(); m_outType = nullptr; }
            m_needInputPending = false;
            m_haveOutputPending = false;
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
        uint32_t bpc = (m_outType ? m_outIsP010 : m_advIs10Bit) ? 2u : 1u;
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

        GUID sub{};
        if (m_codec == APPLE_AVD_CODEC_H264) {
            if (dwTypeIndex == 0)      sub = MFVideoFormat_H264;
            else if (dwTypeIndex == 1) sub = AURORA_MFVideoFormat_H264_ES;
            else if (dwTypeIndex == 2) sub = AURORA_MFVideoFormat_AVC1;
            else return MF_E_NO_MORE_TYPES;
        } else if (m_codec == APPLE_AVD_CODEC_HEVC) {
            if (dwTypeIndex == 0)      sub = AURORA_MFVideoFormat_HEVC;
            else if (dwTypeIndex == 1) sub = AURORA_MFVideoFormat_HEVC_ES;
            else if (dwTypeIndex == 2) sub = AURORA_MFVideoFormat_HVC1;
            else return MF_E_NO_MORE_TYPES;
        } else if (m_codec == APPLE_AVD_CODEC_VP9) {
            if (dwTypeIndex == 0)      sub = AURORA_MFVideoFormat_VP90;
            else return MF_E_NO_MORE_TYPES;
        } else if (m_codec == APPLE_AVD_CODEC_AV1) {
            if (dwTypeIndex == 0)      sub = AURORA_MFVideoFormat_AV1;
            else return MF_E_NO_MORE_TYPES;
        } else {
            return MF_E_NO_MORE_TYPES;
        }

        IMFMediaType *mt = nullptr;
        HRESULT hr = MFCreateMediaType(&mt);
        if (FAILED(hr))
            return hr;
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, sub);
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
        if (m_codec == APPLE_AVD_CODEC_HEVC || m_codec == APPLE_AVD_CODEC_VP9 ||
            m_codec == APPLE_AVD_CODEC_AV1) {
            if (m_advHaveSpsGeometry) {
                if (m_advIs10Bit) {
                    /* Native 10-bit P010 first, plus NV12 10->8 fallback for SDR sinks */
                    if (dwTypeIndex == 0)      sub = AURORA_MFVideoFormat_P010;
                    else if (dwTypeIndex == 1) sub = MFVideoFormat_NV12;
                    else return MF_E_NO_MORE_TYPES;
                } else {
                    if (dwTypeIndex == 0)      sub = MFVideoFormat_NV12;
                    else return MF_E_NO_MORE_TYPES;
                }
            } else {
                if (dwTypeIndex == 0)      sub = MFVideoFormat_NV12;
                else if (dwTypeIndex == 1) sub = AURORA_MFVideoFormat_P010;
                else return MF_E_NO_MORE_TYPES;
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
        MFSetAttributeRatio(mt, MF_MT_FRAME_RATE, m_advFpsNum, m_advFpsDen);
        MFSetAttributeRatio(mt, MF_MT_PIXEL_ASPECT_RATIO, m_advParNum, m_advParDen);
        mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        mt->SetUINT32(MF_MT_DEFAULT_STRIDE, stride);
        mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
        mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        mt->SetUINT32(MF_MT_SAMPLE_SIZE, stride * h * 3u / 2u);

        MFVideoArea area{};
        area.OffsetX.value = 0;
        area.OffsetX.fract = 0;
        area.OffsetY.value = 0;
        area.OffsetY.fract = 0;
        area.Area.cx = static_cast<LONG>(w);
        area.Area.cy = static_cast<LONG>(h);
        (void)mt->SetBlob(AURORA_MF_MT_MINIMUM_DISPLAY_APERTURE,
                          reinterpret_cast<const UINT8 *>(&area), sizeof(area));
        (void)mt->SetBlob(AURORA_MF_MT_GEOMETRIC_APERTURE,
                          reinterpret_cast<const UINT8 *>(&area), sizeof(area));
        (void)mt->SetBlob(AURORA_MF_MT_PAN_SCAN_APERTURE,
                          reinterpret_cast<const UINT8 *>(&area), sizeof(area));

        /* Apply VUI colorimetry first, then overlay explicit container color/HDR10 attributes. */
        if (m_advVui.HasColor) {
            UINT32 prim = MapIsoPrimariesToMf(m_advVui.ColourPrimaries);
            UINT32 xfer = MapIsoTransferToMf(m_advVui.TransferCharacteristics);
            UINT32 mat  = MapIsoMatrixToMf(m_advVui.MatrixCoeffs);
            if (prim != MFVideoPrimaries_Unknown)
                (void)mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, prim);
            if (xfer != MFVideoTransFunc_Unknown)
                (void)mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, xfer);
            if (mat != MFVideoTransferMatrix_Unknown)
                (void)mt->SetUINT32(MF_MT_YUV_MATRIX, mat);
            (void)mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE,
                                m_advVui.VideoFullRange ? MFNominalRange_0_255 : MFNominalRange_16_235);
        }

        /* Apply in-band HDR10 metadata (AV1 OBU_METADATA CLL/MDCV) before container overlay. */
        if (m_advHdrMeta.HasCll) {
            if (m_advHdrMeta.MaxCll != 0u)
                (void)mt->SetUINT32(AURORA_MF_MT_MAX_LUMINANCE_LEVEL, m_advHdrMeta.MaxCll);
            if (m_advHdrMeta.MaxFall != 0u)
                (void)mt->SetUINT32(AURORA_MF_MT_MAX_FRAME_AVERAGE_LUMINANCE_LEVEL, m_advHdrMeta.MaxFall);
        }
        if (m_advHdrMeta.HasMdcv) {
            UINT32 maxNits = (m_advHdrMeta.LuminanceMax + 128u) >> 8;
            UINT32 minNits10k = static_cast<UINT32>(
                (static_cast<uint64_t>(m_advHdrMeta.LuminanceMin) * 10000ULL + 8192ULL) >> 14);
            if (maxNits != 0u)
                (void)mt->SetUINT32(AURORA_MF_MT_MAX_MASTERING_LUMINANCE, maxNits);
            if (minNits10k != 0u)
                (void)mt->SetUINT32(AURORA_MF_MT_MIN_MASTERING_LUMINANCE, minNits10k);
            if (m_advHdrMeta.WhiteX != 0u && m_advHdrMeta.WhiteY != 0u) {
                uint32_t rIdx = 0u, gIdx = 0u;
                for (uint32_t i = 1u; i < 3u; ++i) {
                    if (m_advHdrMeta.PrimaryX[i] > m_advHdrMeta.PrimaryX[rIdx])
                        rIdx = i;
                    if (m_advHdrMeta.PrimaryY[i] > m_advHdrMeta.PrimaryY[gIdx])
                        gIdx = i;
                }
                if (rIdx != gIdx) {
                    uint32_t bIdx = 3u - rIdx - gIdx;
                    float prim[8] = {
                        static_cast<float>(m_advHdrMeta.PrimaryX[rIdx]) / 65536.0f,
                        static_cast<float>(m_advHdrMeta.PrimaryY[rIdx]) / 65536.0f,
                        static_cast<float>(m_advHdrMeta.PrimaryX[gIdx]) / 65536.0f,
                        static_cast<float>(m_advHdrMeta.PrimaryY[gIdx]) / 65536.0f,
                        static_cast<float>(m_advHdrMeta.PrimaryX[bIdx]) / 65536.0f,
                        static_cast<float>(m_advHdrMeta.PrimaryY[bIdx]) / 65536.0f,
                        static_cast<float>(m_advHdrMeta.WhiteX) / 65536.0f,
                        static_cast<float>(m_advHdrMeta.WhiteY) / 65536.0f,
                    };
                    (void)mt->SetBlob(AURORA_MF_MT_CUSTOM_VIDEO_PRIMARIES,
                                      reinterpret_cast<const UINT8 *>(prim), sizeof(prim));
                }
            }
        }

        static const GUID *const kUint32PassthroughAttrs[] = {
            &MF_MT_VIDEO_PRIMARIES,
            &MF_MT_TRANSFER_FUNCTION,
            &MF_MT_YUV_MATRIX,
            &MF_MT_VIDEO_NOMINAL_RANGE,
            &AURORA_MF_MT_MAX_LUMINANCE_LEVEL,
            &AURORA_MF_MT_MAX_FRAME_AVERAGE_LUMINANCE_LEVEL,
            &AURORA_MF_MT_MAX_MASTERING_LUMINANCE,
            &AURORA_MF_MT_MIN_MASTERING_LUMINANCE,
        };
        for (const GUID *attr : kUint32PassthroughAttrs) {
            UINT32 v = 0;
            if (SUCCEEDED(m_inType->GetUINT32(*attr, &v)) && v != 0u)
                (void)mt->SetUINT32(*attr, v);
        }

        UINT32 custLen = 0;
        if (SUCCEEDED(m_inType->GetBlobSize(AURORA_MF_MT_CUSTOM_VIDEO_PRIMARIES, &custLen)) &&
            custLen > 0u && custLen <= 256u) {
            uint8_t blob[256];
            if (SUCCEEDED(m_inType->GetBlob(AURORA_MF_MT_CUSTOM_VIDEO_PRIMARIES, blob, custLen, &custLen)))
                (void)mt->SetBlob(AURORA_MF_MT_CUSTOM_VIDEO_PRIMARIES, blob, custLen);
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
                AbandonTexturePoolLocked();
                ClearOutputQueueLocked();
                ReleaseSlotSamplesLocked();
                if (m_inType) { m_inType->Release(); m_inType = nullptr; }
                if (m_outType) { m_outType->Release(); m_outType = nullptr; }
                m_outWidth = m_outHeight = 0u;
                m_outIsP010 = false;
                m_accepted10To8Fallback = false;
                m_haveSpsGeometry = false;
                m_codedWidth = m_codedHeight = m_dispWidth = m_dispHeight = 0u;
                m_cropX = m_cropY = 0u;
                m_is10Bit = false;
                memset(&m_vui, 0, sizeof(m_vui));
                memset(&m_hdrMeta, 0, sizeof(m_hdrMeta));
                SyncAdvertisedGeometryLocked();
                m_awaitingFormatReconfig = false;
                m_haveOutputPending = false;
            }
            return S_OK;
        }

        GUID major{}, sub{};
        if (FAILED(pType->GetGUID(MF_MT_MAJOR_TYPE, &major)) || !IsEqualGUID(major, MFMediaType_Video))
            return MF_E_INVALIDMEDIATYPE;
        if (FAILED(pType->GetGUID(MF_MT_SUBTYPE, &sub)))
            return MF_E_INVALIDMEDIATYPE;

        bool subIsLenPrefixed = false;
        if (m_codec == APPLE_AVD_CODEC_H264) {
            if (IsEqualGUID(sub, AURORA_MFVideoFormat_AVC1))
                subIsLenPrefixed = true;
            else if (!IsEqualGUID(sub, MFVideoFormat_H264) &&
                     !IsEqualGUID(sub, AURORA_MFVideoFormat_H264_ES))
                return MF_E_INVALIDMEDIATYPE;
        } else if (m_codec == APPLE_AVD_CODEC_HEVC) {
            if (IsEqualGUID(sub, AURORA_MFVideoFormat_HVC1))
                subIsLenPrefixed = true;
            else if (!IsEqualGUID(sub, AURORA_MFVideoFormat_HEVC) &&
                     !IsEqualGUID(sub, AURORA_MFVideoFormat_HEVC_ES))
                return MF_E_INVALIDMEDIATYPE;
        } else if (m_codec == APPLE_AVD_CODEC_VP9) {
            if (!IsEqualGUID(sub, AURORA_MFVideoFormat_VP90))
                return MF_E_INVALIDMEDIATYPE;
        } else if (m_codec == APPLE_AVD_CODEC_AV1) {
            if (!IsEqualGUID(sub, AURORA_MFVideoFormat_AV1))
                return MF_E_INVALIDMEDIATYPE;
        } else {
            return MF_E_INVALIDMEDIATYPE;
        }

        UINT32 w = 0, h = 0;
        uint32_t maxH = (m_codec == APPLE_AVD_CODEC_AV1) ? AVD_AV1_MAX_FRAME_DIM : AVD_MAX_CODED_HEIGHT;
        bool hasSize = SUCCEEDED(MFGetAttributeSize(pType, MF_MT_FRAME_SIZE, &w, &h));
        if (hasSize && w == 0u && h == 0u) {
            hasSize = false; /* (0,0) unknown size: resolved from in-band SPS / VP9 / AV1 header */
        } else if (hasSize && (w < AVD_MIN_CODED_DIM || w > AVD_MAX_CODED_WIDTH ||
                               h < AVD_MIN_CODED_DIM || h > maxH)) {
            return MF_E_INVALIDMEDIATYPE;
        }

        /* Extract optional out-of-band extradata (avcC / hvcC / len2 / vpcC / av1C). */
        std::vector<uint8_t> extra;
        UINT32 blobLen = 0u;
        if (SUCCEEDED(pType->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blobLen)) && blobLen > 0u) {
            extra.resize(blobLen);
            if (FAILED(pType->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, extra.data(), blobLen, &blobLen)))
                extra.clear();
        }
        if (extra.empty() && SUCCEEDED(pType->GetBlobSize(MF_MT_USER_DATA, &blobLen)) && blobLen > 0u) {
            extra.resize(blobLen);
            if (FAILED(pType->GetBlob(MF_MT_USER_DATA, extra.data(), blobLen, &blobLen)))
                extra.clear();
        }
        if (m_codec == APPLE_AVD_CODEC_AV1) {
            uint32_t probeBitDepth = 8u;
            if (!extra.empty()) {
                /* Fail closed even on MFT_SET_TYPE_TEST_ONLY if av1C declares an unsupported
                 * profile (non-Main), 12-bit, monochrome, or non-4:2:0 subsampling. */
                AVD_AV1_AV1C_INFO probeAv1c{};
                AVD_AV1_CTX *probeCtx = new (std::nothrow) AVD_AV1_CTX{};
                if (!probeCtx)
                    return E_OUTOFMEMORY;
                AvdAv1Init(probeCtx, m_caps.Quirks);
                AVD_AV1_PARSE_RESULT pr = AvdAv1ParseExtradata(probeCtx, extra.data(), extra.size(), &probeAv1c);
                delete probeCtx;
                if (pr == AVD_AV1_PARSE_UNSUPPORTED)
                    return MF_E_INVALIDMEDIATYPE;
                if (pr == AVD_AV1_PARSE_FRAME && (probeAv1c.BitDepth == 8u || probeAv1c.BitDepth == 10u))
                    probeBitDepth = probeAv1c.BitDepth;
            }
            if (hasSize) {
                AVD_AV1_FRAME_LAYOUT probeFlay{};
                if (!AvdAv1CalcFrameLayout(w, h, probeBitDepth, &probeFlay))
                    return MF_E_INVALIDMEDIATYPE;
            }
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

        CloseAvdSessionLocked();
        AbandonTexturePoolLocked();
        ClearOutputQueueLocked();
        ReleaseSlotSamplesLocked();
        if (m_inType)
            m_inType->Release();
        m_inType = clone;
        /* Clear stale output type on new input type so downstream cleanly renegotiates. */
        if (m_outType) {
            m_outType->Release();
            m_outType = nullptr;
        }
        m_outWidth = m_outHeight = 0u;
        m_outIsP010 = false;
        m_accepted10To8Fallback = false;
        m_fatalError = false;
        m_consecHwErrors = 0u;
        m_awaitingFormatReconfig = false;
        m_haveOutputPending = false;
        m_needInputPending = false;
        m_draining = false;
        m_eos = false;
        m_inputFrames = 0u;
        m_outputFrames = 0u;
        m_decodedFrames = 0u;
        m_inSubtypeIsLenPrefixed = subIsLenPrefixed;
        m_mpeg2NalLenSize = 0u;

        UINT32 mpeg2Flags = 0u;
        if (SUCCEEDED(pType->GetUINT32(AURORA_MF_MT_MPEG2_FLAGS, &mpeg2Flags)) &&
            (mpeg2Flags == 1u || mpeg2Flags == 2u || mpeg2Flags == 4u)) {
            m_mpeg2NalLenSize = static_cast<uint8_t>(mpeg2Flags);
        }

        AvdH264Init(&m_h264, m_caps.Quirks);
        m_h264.HwVersion = m_caps.HwVersion;
        AvdHevcInit(&m_hevc, m_caps.Quirks);
        m_hevc.HwVersion = m_caps.HwVersion;
        AvdVp9Init(&m_vp9, m_caps.Quirks);
        m_vp9.HwVersion = m_caps.HwVersion;
        AvdAv1Init(&m_av1, m_caps.Quirks);
        m_av1.HwVersion = m_caps.HwVersion;
        ClearVp9CachesLocked();
        ClearAv1CachesLocked();

        m_codedWidth = hasSize ? w : 0u;
        m_codedHeight = hasSize ? h : 0u;
        m_dispWidth = m_codedWidth;
        m_dispHeight = m_codedHeight;
        m_cropX = m_cropY = 0u;
        m_is10Bit = false;
        m_haveSpsGeometry = false;
        memset(&m_vui, 0, sizeof(m_vui));
        memset(&m_hdrMeta, 0, sizeof(m_hdrMeta));

        UINT32 fn = 30u, fd = 1u;
        if (SUCCEEDED(MFGetAttributeRatio(pType, MF_MT_FRAME_RATE, &fn, &fd)) && fn > 0u && fd > 0u) {
            m_fpsNum = fn;
            m_fpsDen = fd;
            m_inHasFps = true;
        } else {
            m_fpsNum = 30u;
            m_fpsDen = 1u;
            m_inHasFps = false;
        }

        UINT32 pn = 1u, pd = 1u;
        if (SUCCEEDED(MFGetAttributeRatio(pType, MF_MT_PIXEL_ASPECT_RATIO, &pn, &pd)) && pn > 0u && pd > 0u) {
            m_parNum = pn;
            m_parDen = pd;
            m_inHasPar = true;
        } else {
            m_parNum = 1u;
            m_parDen = 1u;
            m_inHasPar = false;
        }

        /* Apply optional out-of-band sequence header parsed above (Annex-B / avcC / hvcC / len2 / vpcC / av1C). */
        if (!extra.empty()) {
            if (m_codec == APPLE_AVD_CODEC_H264) {
                if (AvdH264ParseExtradata(&m_h264, extra.data(), extra.size()) && m_h264.ActiveSpsId >= 0) {
                    const AVD_H264_SPS &sps = m_h264.Sps[m_h264.ActiveSpsId];
                    m_codedWidth = sps.CodedWidth;
                    m_codedHeight = sps.CodedHeight;
                    m_dispWidth = sps.DisplayWidth;
                    m_dispHeight = sps.DisplayHeight;
                    m_cropX = sps.CropLeft * 2u;
                    m_cropY = sps.CropTop * 2u;
                    m_is10Bit = (sps.BitDepthLumaMinus8 != 0u);
                    m_haveSpsGeometry = true;
                    ApplyVuiLocked(sps.Vui);
                }
            } else if (m_codec == APPLE_AVD_CODEC_HEVC) {
                if (AvdHevcParseExtradata(&m_hevc, extra.data(), extra.size()) && m_hevc.ActiveSpsId >= 0) {
                    const AVD_HEVC_SPS &sps = m_hevc.Sps[m_hevc.ActiveSpsId];
                    m_codedWidth = sps.PicWidthInLumaSamples;
                    m_codedHeight = sps.PicHeightInLumaSamples;
                    m_dispWidth = sps.DisplayWidth;
                    m_dispHeight = sps.DisplayHeight;
                    m_cropX = sps.ConfWinLeft * 2u;
                    m_cropY = sps.ConfWinTop * 2u;
                    m_is10Bit = (sps.BitDepthLumaMinus8 != 0u);
                    m_haveSpsGeometry = true;
                    ApplyVuiLocked(sps.Vui);
                }
            } else if (m_codec == APPLE_AVD_CODEC_VP9) {
                AVD_VP9_VPCC_INFO vpcc{};
                if (AvdVp9ParseVpcc(extra.data(), extra.size(), &vpcc)) {
                    m_is10Bit = (vpcc.BitDepth > 8u);
                    if (hasSize)
                        m_haveSpsGeometry = true;
                    ApplyVuiLocked(vpcc.Vui);
                }
            } else if (m_codec == APPLE_AVD_CODEC_AV1) {
                AVD_AV1_AV1C_INFO av1c{};
                if (AvdAv1ParseExtradata(&m_av1, extra.data(), extra.size(), &av1c) == AVD_AV1_PARSE_FRAME) {
                    m_is10Bit = (av1c.BitDepth > 8u);
                    if (av1c.HasSeqHdr) {
                        ApplyVuiLocked(av1c.SeqHdr.Vui);
                        if (!hasSize &&
                            av1c.SeqHdr.MaxFrameWidth >= AVD_AV1_MIN_FRAME_DIM &&
                            av1c.SeqHdr.MaxFrameWidth <= AVD_AV1_MAX_FRAME_DIM &&
                            av1c.SeqHdr.MaxFrameHeight >= AVD_AV1_MIN_FRAME_DIM &&
                            av1c.SeqHdr.MaxFrameHeight <= AVD_AV1_MAX_FRAME_DIM) {
                            m_codedWidth = m_dispWidth = av1c.SeqHdr.MaxFrameWidth;
                            m_codedHeight = m_dispHeight = av1c.SeqHdr.MaxFrameHeight;
                            hasSize = true;
                        }
                    }
                    if (m_av1.HdrMeta.HasCll || m_av1.HdrMeta.HasMdcv)
                        m_hdrMeta = m_av1.HdrMeta;
                    if (hasSize)
                        m_haveSpsGeometry = true;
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

        PendingEventBatch batch;
        {
            CritLock lk(m_cs);
            if (m_shutdown)
                return MF_E_SHUTDOWN;
            if (!pType) {
                if (!(dwFlags & MFT_SET_TYPE_TEST_ONLY)) {
                    if (m_outType) { m_outType->Release(); m_outType = nullptr; }
                    m_outWidth = m_outHeight = 0u;
                    m_outIsP010 = false;
                    m_accepted10To8Fallback = false;
                    AbandonTexturePoolLocked();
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
                if (m_advHaveSpsGeometry && !m_advIs10Bit && isP010)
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

            uint32_t newOutW = (w > 0u && h > 0u)
                ? w : (m_advDispWidth ? m_advDispWidth : (m_advCodedWidth ? m_advCodedWidth : 128u));
            uint32_t newOutH = (w > 0u && h > 0u)
                ? h : (m_advDispHeight ? m_advDispHeight : (m_advCodedHeight ? m_advCodedHeight : 128u));

            if (m_outWidth != newOutW || m_outHeight != newOutH || m_outIsP010 != isP010)
                AbandonTexturePoolLocked();

            if (m_outType)
                m_outType->Release();
            m_outType = clone;
            m_outIsP010 = isP010;
            m_outWidth = newOutW;
            m_outHeight = newOutH;
            m_accepted10To8Fallback = (m_advHaveSpsGeometry && m_advIs10Bit && !isP010);

            /* If we resumed after MF_E_TRANSFORM_STREAM_CHANGE, notify caller of pending output/input. */
            if (m_awaitingFormatReconfig) {
                m_awaitingFormatReconfig = false;
                DispatchLeadingMarkersLocked(batch);
                if (!m_outQueue.empty()) {
                    QueueHaveOutputIfNeededLocked(batch);
                } else if (m_draining) {
                    m_draining = false;
                    batch.AddSimple(METransformDrainComplete);
                } else if (!m_eos && !m_needInputPending) {
                    m_needInputPending = true;
                    batch.AddSimple(METransformNeedInput);
                }
                batch.AttachQueue(m_eventQueue);
            }
        }
        batch.Dispatch();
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
        PendingEventBatch batch;
        IMFMediaEventQueue *drainQueue = nullptr;
        HRESULT hr = S_OK;

        {
            CritLock lk(m_cs);
            if (m_shutdown)
                return MF_E_SHUTDOWN;

            switch (eMessage) {
            case MFT_MESSAGE_SET_D3D_MANAGER:
                hr = SetD3DManagerLocked(reinterpret_cast<IUnknown *>(ulParam));
                break;

            case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
                if (!m_inType || !m_outType)
                    hr = MF_E_TRANSFORM_TYPE_NOT_SET;
                else if (m_fatalError)
                    hr = MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
                else
                    hr = EnsureAvdDeviceLocked();
                break;

            case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
                if (!m_inType || !m_outType) {
                    hr = MF_E_TRANSFORM_TYPE_NOT_SET;
                } else if (m_fatalError) {
                    hr = MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
                } else {
                    hr = EnsureAvdDeviceLocked();
                    if (SUCCEEDED(hr)) {
                        m_draining = false;
                        m_eos = false;
                        if (!m_needInputPending && m_outQueue.empty() && !m_awaitingFormatReconfig) {
                            m_needInputPending = true;
                            batch.AddSimple(METransformNeedInput);
                        }
                    }
                }
                break;

            case MFT_MESSAGE_COMMAND_FLUSH:
                ClearOutputQueueLocked();
                ReleaseSlotSamplesLocked();
                AvdH264ResetDpb(&m_h264);
                AvdHevcResetDpb(&m_hevc);
                AvdVp9ResetState(&m_vp9);
                AvdAv1ResetState(&m_av1);
                ClearVp9CachesLocked();
                ClearAv1CachesLocked();
                m_deferredMarkers.clear();
                m_needInputPending = false;
                m_haveOutputPending = false;
                m_draining = false;
                m_eos = false;
                m_awaitingFormatReconfig = false;
                m_discontinuityPending = true;
                m_outputFrames = 0u;
                SyncAdvertisedGeometryLocked();
                if (m_eventQueue) {
                    drainQueue = m_eventQueue;
                    drainQueue->AddRef();
                }
                break;

            case MFT_MESSAGE_COMMAND_DRAIN:
                m_needInputPending = false;
                m_draining = true;
                DrainDpbToOutputQueueLocked();
                FlushAllDeferredMarkersToOutQueueLocked();
                DispatchLeadingMarkersLocked(batch);
                if (!m_outQueue.empty()) {
                    QueueHaveOutputIfNeededLocked(batch);
                } else if (!m_awaitingFormatReconfig) {
                    m_draining = false;
                    batch.AddSimple(METransformDrainComplete);
                }
                break;

            case MFT_MESSAGE_COMMAND_MARKER:
                if (HasPendingDpbOutputsLocked()) {
                    m_deferredMarkers.push_back({ m_decodedFrames, ulParam });
                } else if (!m_outQueue.empty() || m_awaitingFormatReconfig) {
                    OutputItem marker{};
                    marker.isMarker = true;
                    marker.markerParam = ulParam;
                    m_outQueue.push_back(std::move(marker));
                } else {
                    batch.AddUint64(METransformMarker, static_cast<ULONGLONG>(ulParam));
                }
                break;

            case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
                m_needInputPending = false;
                m_eos = true;
                break;

            case MFT_MESSAGE_NOTIFY_END_STREAMING:
                ClearOutputQueueLocked();
                ReleaseSlotSamplesLocked();
                ClearVp9CachesLocked();
                ClearAv1CachesLocked();
                m_deferredMarkers.clear();
                CloseAvdSessionLocked();
                AbandonTexturePoolLocked();
                m_needInputPending = false;
                m_haveOutputPending = false;
                m_draining = false;
                m_eos = false;
                m_awaitingFormatReconfig = false;
                SyncAdvertisedGeometryLocked();
                break;

            default:
                hr = S_OK;
                break;
            }

            batch.AttachQueue(m_eventQueue);
        }

        if (drainQueue) {
            IMFMediaEvent *stale = nullptr;
            while (drainQueue->GetEvent(MF_EVENT_FLAG_NO_WAIT, &stale) == S_OK) {
                if (stale) {
                    stale->Release();
                    stale = nullptr;
                }
            }
            drainQueue->Release();
        }
        batch.Dispatch();
        return hr;
    }

    STDMETHODIMP ProcessInput(DWORD dwInputStreamID, IMFSample *pSample, DWORD) override
    {
        if (dwInputStreamID != 0)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!pSample)
            return E_POINTER;

        PendingEventBatch batch;
        HRESULT hr = S_OK;

        {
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

            /* Caller consumed the METransformNeedInput token by invoking ProcessInput. */
            m_needInputPending = false;

            /* Sync MF_LOW_LATENCY from MFT attributes on every input. */
            UINT32 lowLat = 0u;
            bool isLowLat = (m_attrs && SUCCEEDED(m_attrs->GetUINT32(AURORA_MF_LOW_LATENCY, &lowLat)) && lowLat != 0u);
            m_h264.LowLatency = isLowLat;
            m_hevc.LowLatency = isLowLat;

            hr = EnsureAvdDeviceLocked();
            if (SUCCEEDED(hr)) {
                IMFMediaBuffer *buf = nullptr;
                DWORD bufCount = 0;
                hr = pSample->GetBufferCount(&bufCount);
                if (FAILED(hr) || bufCount == 0) {
                    hr = MF_E_INVALID_FORMAT;
                } else {
                    if (bufCount == 1)
                        hr = pSample->GetBufferByIndex(0, &buf);
                    else
                        hr = pSample->ConvertToContiguousBuffer(&buf);
                }

                if (SUCCEEDED(hr) && buf) {
                    BYTE *srcData = nullptr;
                    DWORD srcLen = 0;
                    hr = buf->Lock(&srcData, nullptr, &srcLen);
                    if (SUCCEEDED(hr)) {
                        UINT32 inDisc = 0u;
                        if (SUCCEEDED(pSample->GetUINT32(AURORA_MFSampleExtension_Discontinuity, &inDisc)) &&
                            inDisc != 0u) {
                            m_discontinuityPending = true;
                        }

                        LONGLONG sampleTime = 0;
                        bool hasTime = SUCCEEDED(pSample->GetSampleTime(&sampleTime));
                        LONGLONG sampleDur = 0;
                        if (FAILED(pSample->GetSampleDuration(&sampleDur)) || sampleDur <= 0)
                            sampleDur = static_cast<LONGLONG>((10000000ULL * m_fpsDen) / m_fpsNum);
                        int64_t pts = hasTime ? static_cast<int64_t>(sampleTime) : 0LL;

                        if (m_codec == APPLE_AVD_CODEC_H264)
                            hr = DecodeH264SampleLocked(srcData, srcLen, hasTime, pts, sampleDur, batch);
                        else if (m_codec == APPLE_AVD_CODEC_HEVC)
                            hr = DecodeHevcSampleLocked(srcData, srcLen, hasTime, pts, sampleDur, batch);
                        else if (m_codec == APPLE_AVD_CODEC_VP9)
                            hr = DecodeVp9SampleLocked(srcData, srcLen, hasTime, pts, sampleDur, batch);
                        else if (m_codec == APPLE_AVD_CODEC_AV1)
                            hr = DecodeAv1SampleLocked(srcData, srcLen, hasTime, pts, sampleDur, batch);
                        else
                            hr = MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

                        buf->Unlock();
                    }
                    buf->Release();
                }
            }

            if (SUCCEEDED(hr)) {
                m_inputFrames++;
                DispatchLeadingMarkersLocked(batch);
                if (!m_outQueue.empty()) {
                    QueueHaveOutputIfNeededLocked(batch);
                } else if (!m_draining && !m_eos && !m_awaitingFormatReconfig) {
                    m_needInputPending = true;
                    batch.AddSimple(METransformNeedInput);
                }
            } else if (!m_fatalError && !m_shutdown && !m_draining && !m_eos && !m_awaitingFormatReconfig) {
                /* Recoverable ProcessInput failure: issue replacement METransformNeedInput
                 * (or HaveOutput if prior frames were flushed) so the async pipeline never stalls. */
                DispatchLeadingMarkersLocked(batch);
                if (!m_outQueue.empty()) {
                    QueueHaveOutputIfNeededLocked(batch);
                } else {
                    m_needInputPending = true;
                    batch.AddSimple(METransformNeedInput);
                }
            }

            batch.AttachQueue(m_eventQueue);
        }

        batch.Dispatch();
        return hr;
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

        PendingEventBatch batch;
        HRESULT hr = S_OK;

        {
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

            DispatchLeadingMarkersLocked(batch);

            if (m_outQueue.empty()) {
                m_haveOutputPending = false;
                batch.AttachQueue(m_eventQueue);
                hr = MF_E_TRANSFORM_NEED_MORE_INPUT;
            } else if (m_outQueue.front().formatChange) {
                OutputItem sentinel = std::move(m_outQueue.front());
                m_outQueue.pop_front();
                m_haveOutputPending = false;
                m_advCodedWidth = sentinel.newCodedW;
                m_advCodedHeight = sentinel.newCodedH;
                m_advDispWidth = sentinel.newDispW;
                m_advDispHeight = sentinel.newDispH;
                m_advIs10Bit = sentinel.newIs10Bit;
                m_advFpsNum = sentinel.newFpsNum;
                m_advFpsDen = sentinel.newFpsDen;
                m_advParNum = sentinel.newParNum;
                m_advParDen = sentinel.newParDen;
                m_advVui = sentinel.newVui;
                m_advHdrMeta = sentinel.newHdrMeta;
                m_advHaveSpsGeometry = true;
                m_awaitingFormatReconfig = true;
                pOutputSamples[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
                pOutputSamples[0].pEvents = nullptr;
                batch.AttachQueue(m_eventQueue);
                hr = MF_E_TRANSFORM_STREAM_CHANGE;
            } else {
                OutputItem &front = m_outQueue.front();

                /* Materialize format-change boundary frame AFTER SetOutputType negotiated final format. */
                if (!front.sample && !front.deferredRaw.empty()) {
                    const uint8_t *yPtr = front.deferredRaw.data();
                    const uint8_t *uvPtr = yPtr + front.deferredUvOff;
                    IMFSample *matSamp = nullptr;
                    hr = CreateOutputSampleLocked(yPtr, uvPtr, front.deferredStride,
                                                  front.deferredW, front.deferredH,
                                                  front.deferredAlignedH, 0u, 0u,
                                                  front.deferredSrc10Bit, m_outIsP010,
                                                  front.deferredPts, front.deferredDur,
                                                  front.deferredDiscontinuity, &matSamp);
                    if (FAILED(hr) || !matSamp) {
                        batch.AttachQueue(m_eventQueue);
                        goto out_unlock;
                    }
                    front.sample = matSamp;
                    front.deferredRaw.clear();
                    front.deferredRaw.shrink_to_fit();
                }

                IMFSample *ready = front.sample;
                if (!ready) {
                    m_outQueue.pop_front();
                    m_haveOutputPending = false;
                    hr = E_FAIL;
                    batch.AttachQueue(m_eventQueue);
                    goto out_unlock;
                }

                if (pOutputSamples[0].pSample == nullptr) {
                    pOutputSamples[0].pSample = ready;
                    front.sample = nullptr;
                    m_outQueue.pop_front();
                } else {
                    hr = CopySampleToCallerLocked(ready, pOutputSamples[0].pSample,
                                                  m_outWidth ? m_outWidth : m_dispWidth,
                                                  m_outHeight ? m_outHeight : m_dispHeight,
                                                  m_outIsP010);
                    if (FAILED(hr)) {
                        batch.AttachQueue(m_eventQueue);
                        goto out_unlock;
                    }
                    ready->Release();
                    front.sample = nullptr;
                    m_outQueue.pop_front();
                }

                m_haveOutputPending = false;
                pOutputSamples[0].dwStatus = 0;
                pOutputSamples[0].pEvents = nullptr;

                DispatchLeadingMarkersLocked(batch);
                if (!m_outQueue.empty()) {
                    QueueHaveOutputIfNeededLocked(batch);
                } else if (m_draining) {
                    m_draining = false;
                    batch.AddSimple(METransformDrainComplete);
                } else if (!m_eos && !m_needInputPending) {
                    m_needInputPending = true;
                    batch.AddSimple(METransformNeedInput);
                }
                batch.AttachQueue(m_eventQueue);
            }
        out_unlock:;
        }

        batch.Dispatch();
        return hr;
    }

private:
    static constexpr size_t kMaxDpbSlotSamples = 18u;

    struct DeferredMarker {
        uint64_t afterDecodedFrame = 0u;
        ULONG_PTR param = 0;
    };

    struct Vp9AltrefCache {
        bool valid = false;
        uint32_t w = 0u;
        uint32_t h = 0u;
        uint32_t stride = 0u;
        bool is10Bit = false;
        size_t uvOff = 0u;
        std::vector<uint8_t> pixels;
    };

    struct OutputItem {
        IMFSample *sample = nullptr;
        bool formatChange = false;
        bool isMarker = false;
        ULONG_PTR markerParam = 0;
        uint32_t newCodedW = 0u;
        uint32_t newCodedH = 0u;
        uint32_t newDispW = 0u;
        uint32_t newDispH = 0u;
        bool newIs10Bit = false;
        uint32_t newFpsNum = 30u;
        uint32_t newFpsDen = 1u;
        uint32_t newParNum = 1u;
        uint32_t newParDen = 1u;
        AVD_VUI_INFO newVui{};
        AVD_AV1_HDR_META newHdrMeta{};

        /* Deferred raw cropped pixels used ONLY across an in-band format change boundary */
        std::vector<uint8_t> deferredRaw;
        size_t deferredUvOff = 0u;
        uint32_t deferredStride = 0u;
        uint32_t deferredW = 0u;
        uint32_t deferredH = 0u;
        uint32_t deferredAlignedH = 0u;
        bool deferredSrc10Bit = false;
        int64_t deferredPts = 0;
        int64_t deferredDur = 0;
        bool deferredDiscontinuity = false;
    };

    bool IsAsyncUnlockedLocked() const
    {
        if (!m_attrs)
            return false;
        UINT32 unlocked = 0;
        return SUCCEEDED(m_attrs->GetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, &unlocked)) && unlocked != 0;
    }

    void QueueHaveOutputIfNeededLocked(PendingEventBatch &batch)
    {
        if (!m_haveOutputPending && !m_outQueue.empty()) {
            m_haveOutputPending = true;
            batch.AddSimple(METransformHaveOutput);
        }
    }

    void DispatchLeadingMarkersLocked(PendingEventBatch &batch)
    {
        while (!m_outQueue.empty() && m_outQueue.front().isMarker) {
            ULONG_PTR mp = m_outQueue.front().markerParam;
            m_outQueue.pop_front();
            batch.AddUint64(METransformMarker, static_cast<ULONGLONG>(mp));
        }
    }

    bool HasPendingDpbOutputsLocked() const
    {
        if (m_codec == APPLE_AVD_CODEC_H264) {
            uint32_t lim = m_h264.DpbSlotCount ? m_h264.DpbSlotCount : AVD_H264_MAX_DPB_SLOTS;
            for (uint32_t i = 0; i < lim; ++i)
                if (m_h264.Dpb[i].OutputNeeded)
                    return true;
        } else if (m_codec == APPLE_AVD_CODEC_HEVC) {
            uint32_t lim = m_hevc.DpbSlotCount ? m_hevc.DpbSlotCount : AVD_HEVC_MAX_DPB_SLOTS;
            for (uint32_t i = 0; i < lim; ++i)
                if (m_hevc.Dpb[i].OutputNeeded)
                    return true;
        }
        return false;
    }

    void PromoteReadyDeferredMarkersLocked()
    {
        if (m_deferredMarkers.empty())
            return;
        if (!HasPendingDpbOutputsLocked())
            FlushAllDeferredMarkersToOutQueueLocked();
    }

    void FlushAllDeferredMarkersToOutQueueLocked()
    {
        while (!m_deferredMarkers.empty()) {
            OutputItem marker{};
            marker.isMarker = true;
            marker.markerParam = m_deferredMarkers.front().param;
            m_deferredMarkers.pop_front();
            m_outQueue.push_back(std::move(marker));
        }
    }

    bool HasPendingFormatChangeSentinelLocked() const
    {
        if (m_awaitingFormatReconfig)
            return true;
        for (const OutputItem &it : m_outQueue) {
            if (it.formatChange)
                return true;
        }
        return false;
    }

    void ClearOutputQueueLocked()
    {
        while (!m_outQueue.empty()) {
            if (m_outQueue.front().sample) {
                m_outQueue.front().sample->Release();
                m_outQueue.front().sample = nullptr;
            }
            m_outQueue.pop_front();
        }
    }

    void ReleaseSlotSamplesLocked()
    {
        for (size_t i = 0; i < kMaxDpbSlotSamples; ++i) {
            if (m_slotSamples[i]) {
                m_slotSamples[i]->Release();
                m_slotSamples[i] = nullptr;
            }
            m_slotDeferred[i].clear();
            m_slotDeferred[i].shrink_to_fit();
            m_slotHasPts[i] = false;
            m_slotDefW[i] = m_slotDefH[i] = m_slotDefAlignedH[i] = m_slotDefStride[i] = 0u;
            m_slotDefUvOff[i] = 0u;
            m_slotDefSrc10Bit[i] = false;
        }
    }

    void ClearVp9CachesLocked()
    {
        for (uint32_t i = 0; i < AVD_VP9_MAX_DPB_SLOTS; ++i) {
            m_vp9SlotCache[i].valid = false;
            m_vp9SlotCache[i].pixels.clear();
            m_vp9SlotCache[i].pixels.shrink_to_fit();
        }
    }

    void ClearAv1CachesLocked()
    {
        for (uint32_t i = 0; i < AVD_AV1_MAX_DPB_SLOTS; ++i) {
            m_av1SlotCache[i].valid = false;
            m_av1SlotCache[i].pixels.clear();
            m_av1SlotCache[i].pixels.shrink_to_fit();
        }
        m_av1GrainBuf.clear();
        m_av1GrainBuf.shrink_to_fit();
    }

    void ApplyVuiLocked(const AVD_VUI_INFO &vui)
    {
        if (vui.HasColor)
            m_vui = vui;
        if (vui.HasSar && !m_inHasPar && vui.SarNum > 0u && vui.SarDen > 0u) {
            m_parNum = vui.SarNum;
            m_parDen = vui.SarDen;
        }
        if (vui.HasTiming && !m_inHasFps && vui.FpsNum > 0u && vui.FpsDen > 0u) {
            m_fpsNum = vui.FpsNum;
            m_fpsDen = vui.FpsDen;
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
        m_advFpsNum = m_fpsNum;
        m_advFpsDen = m_fpsDen;
        m_advParNum = m_parNum;
        m_advParDen = m_parDen;
        m_advVui = m_vui;
        m_advHdrMeta = m_hdrMeta;
    }

    /* ---------------- D3D11 / DXGI Device Manager & Tracked Pool ---------------- */

    void AbandonTexturePoolLocked()
    {
        if (m_texPool) {
            m_texPool->Abandon();
            m_texPool->Release();
            m_texPool = nullptr;
        }
        if (m_stgTex) {
            m_stgTex->Release();
            m_stgTex = nullptr;
        }
        m_stgW = m_stgH = 0u;
        m_stgFmt = DXGI_FORMAT_UNKNOWN;
    }

    void ReleaseD3DManagerLocked()
    {
        AbandonTexturePoolLocked();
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
            return E_NOINTERFACE; /* Per MSDN: return E_NOINTERFACE for non-DXGI managers (e.g. D3D9) */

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

    HRESULT LockD3DDeviceLocked(ID3D11Device **ppDev)
    {
        *ppDev = nullptr;
        if (!m_dxgiManager || !m_dxgiDevHandle)
            return E_FAIL;

        ID3D11Device *dev = nullptr;
        HRESULT hr = m_dxgiManager->LockDevice(m_dxgiDevHandle, IID_ID3D11Device,
                                               reinterpret_cast<void **>(&dev), TRUE);
        if (hr == MF_E_DXGI_NEW_VIDEO_DEVICE) {
            AbandonTexturePoolLocked();
            m_dxgiManager->CloseDeviceHandle(m_dxgiDevHandle);
            m_dxgiDevHandle = nullptr;
            hr = m_dxgiManager->OpenDeviceHandle(&m_dxgiDevHandle);
            if (SUCCEEDED(hr) && m_dxgiDevHandle) {
                hr = m_dxgiManager->LockDevice(m_dxgiDevHandle, IID_ID3D11Device,
                                               reinterpret_cast<void **>(&dev), TRUE);
            }
        }
        if (FAILED(hr) || !dev)
            return FAILED(hr) ? hr : E_FAIL;
        *ppDev = dev;
        return S_OK;
    }

    HRESULT CreatePooledTextureLocked(ID3D11Device *dev, TexturePoolState *pool,
                                      ID3D11Texture2D **ppTex)
    {
        *ppTex = nullptr;
        ID3D11Texture2D *tex = pool->Acquire();
        if (tex) {
            *ppTex = tex;
            return S_OK;
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = pool->texW;
        desc.Height = pool->texH;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = pool->fmt;
        desc.SampleDesc.Count = 1;

        if (pool->effResolved) {
            desc.Usage = pool->effUsage;
            desc.BindFlags = pool->effBindFlags;
            desc.MiscFlags = pool->effMiscFlags;
            desc.CPUAccessFlags = (desc.Usage == D3D11_USAGE_DYNAMIC) ? D3D11_CPU_ACCESS_WRITE : 0u;
            HRESULT hr = dev->CreateTexture2D(&desc, nullptr, &tex);
            if (SUCCEEDED(hr) && tex) {
                *ppTex = tex;
                return S_OK;
            }
            return FAILED(hr) ? hr : E_FAIL;
        }

        D3D11_USAGE wantUsage = static_cast<D3D11_USAGE>(pool->reqUsage);
        if (wantUsage == D3D11_USAGE_IMMUTABLE || wantUsage > D3D11_USAGE_STAGING)
            wantUsage = D3D11_USAGE_DEFAULT;

        struct Candidate {
            D3D11_USAGE usage;
            UINT bind;
            UINT misc;
        };
        Candidate cands[5] = {
            { wantUsage, pool->reqBindFlags, pool->reqMiscFlags },
            /* WARP / shared texture fallback: drop D3D11_BIND_DECODER, keep SRV + misc */
            { wantUsage, (pool->reqBindFlags & ~D3D11_BIND_DECODER) | D3D11_BIND_SHADER_RESOURCE,
              pool->reqMiscFlags },
            /* If SHARED_KEYEDMUTEX failed, try plain SHARED */
            { D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE,
              (pool->reqMiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)
                  ? static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED) : 0u },
            { D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u },
            { D3D11_USAGE_DEFAULT, 0u, 0u },
        };

        HRESULT lastHr = E_FAIL;
        for (const Candidate &c : cands) {
            desc.Usage = c.usage;
            desc.BindFlags = c.bind;
            desc.MiscFlags = c.misc;
            desc.CPUAccessFlags = (c.usage == D3D11_USAGE_DYNAMIC) ? D3D11_CPU_ACCESS_WRITE : 0u;
            lastHr = dev->CreateTexture2D(&desc, nullptr, &tex);
            if (SUCCEEDED(lastHr) && tex) {
                pool->effUsage = c.usage;
                pool->effBindFlags = c.bind;
                pool->effMiscFlags = c.misc;
                pool->effResolved = true;
                *ppTex = tex;
                return S_OK;
            }
        }
        return lastHr;
    }

    HRESULT UploadToD3D11TextureLocked(ID3D11Device *dev, ID3D11DeviceContext *d3dCtx,
                                       ID3D11Texture2D *dstTex, UINT dstSubres,
                                       D3D11_USAGE dstUsage, UINT dstMiscFlags,
                                       const uint8_t *yCpu, const uint8_t *uvCpu, uint32_t srcStride,
                                       uint32_t outW, uint32_t outH, uint32_t alignedCodedH,
                                       uint32_t cropX, uint32_t cropY,
                                       bool src10Bit, bool dst10Bit)
    {
        uint32_t texW = (outW + 1u) & ~1u;
        uint32_t texH = (outH + 1u) & ~1u;
        DXGI_FORMAT fmt = dst10Bit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
        bool isP010ToNv12Fallback = src10Bit && !dst10Bit;

        D3D11_TEXTURE2D_DESC dstDesc{};
        dstTex->GetDesc(&dstDesc);
        if (dstDesc.Format != fmt || dstDesc.Width < texW || dstDesc.Height < texH)
            return E_INVALIDARG;

        IDXGIKeyedMutex *km = nullptr;
        bool kmAcquired = false;
        if ((dstMiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0u &&
            SUCCEEDED(dstTex->QueryInterface(IID_IDXGIKeyedMutex, reinterpret_cast<void **>(&km))) && km) {
            HRESULT kmHr = km->AcquireSync(0, 5000);
            if (kmHr != S_OK) {
                km->Release();
                return FAILED(kmHr) ? kmHr : E_FAIL;
            }
            kmAcquired = true;
        }

        HRESULT hr = S_OK;
        /* Single-copy fast path: zero staging texture ONLY when dstTex matches exact (texW, texH),
         * uncropped, aligned height, no P010->NV12 conversion, and UV immediately follows outH rows of Y! */
        bool exactDstMatch = (dstSubres == 0u) &&
                             (dstDesc.Width == texW && dstDesc.Height == texH) &&
                             (dstDesc.ArraySize == 1u && dstDesc.MipLevels == 1u);
        bool canDirectUpdate = exactDstMatch &&
                               (dstUsage == D3D11_USAGE_DEFAULT) &&
                               (cropX == 0u && cropY == 0u) &&
                               (texW == outW && texH == outH) &&
                               (outH == alignedCodedH) &&
                               !isP010ToNv12Fallback &&
                               (uvCpu == yCpu + static_cast<size_t>(outH) * srcStride);

        if (canDirectUpdate) {
            d3dCtx->UpdateSubresource(dstTex, 0, nullptr, yCpu, srcStride, 0);
        } else {
            /* Reuse ONE persistent m_stgTex (zero per-frame CreateTexture2D). */
            if (!m_stgTex || m_stgW != texW || m_stgH != texH || m_stgFmt != fmt) {
                if (m_stgTex) {
                    m_stgTex->Release();
                    m_stgTex = nullptr;
                }
                D3D11_TEXTURE2D_DESC stgDesc{};
                stgDesc.Width = texW;
                stgDesc.Height = texH;
                stgDesc.MipLevels = 1;
                stgDesc.ArraySize = 1;
                stgDesc.Format = fmt;
                stgDesc.SampleDesc.Count = 1;
                stgDesc.Usage = D3D11_USAGE_STAGING;
                stgDesc.BindFlags = 0;
                stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                hr = dev->CreateTexture2D(&stgDesc, nullptr, &m_stgTex);
                if (FAILED(hr) || !m_stgTex) {
                    m_stgTex = nullptr;
                    m_stgW = m_stgH = 0u;
                    m_stgFmt = DXGI_FORMAT_UNKNOWN;
                    goto done;
                }
                m_stgW = texW;
                m_stgH = texH;
                m_stgFmt = fmt;
            }

            D3D11_MAPPED_SUBRESOURCE mapped{};
            hr = d3dCtx->Map(m_stgTex, 0, D3D11_MAP_WRITE, 0, &mapped);
            uint32_t rowBytes = texW * (dst10Bit ? 2u : 1u);
            if (SUCCEEDED(hr) && mapped.pData && mapped.RowPitch >= rowBytes) {
                uint8_t *dstY = static_cast<uint8_t *>(mapped.pData);
                CopyPlane8Or16(dstY, mapped.RowPitch, yCpu, srcStride,
                               outW, outH, texW, texH, src10Bit, dst10Bit);
                uint8_t *dstUV = dstY + static_cast<size_t>(texH) * mapped.RowPitch;
                CopyPlane8Or16(dstUV, mapped.RowPitch, uvCpu, srcStride,
                               outW, (outH + 1u) / 2u, texW, texH / 2u, src10Bit, dst10Bit);
                d3dCtx->Unmap(m_stgTex, 0);
                if (exactDstMatch) {
                    d3dCtx->CopyResource(dstTex, m_stgTex);
                } else {
                    D3D11_BOX srcBox{ 0u, 0u, 0u, texW, texH, 1u };
                    d3dCtx->CopySubresourceRegion(dstTex, dstSubres, 0, 0, 0, m_stgTex, 0, &srcBox);
                }
            } else {
                if (SUCCEEDED(hr))
                    d3dCtx->Unmap(m_stgTex, 0);
                hr = E_FAIL;
            }
        }

    done:
        if (km) {
            if (kmAcquired)
                (void)km->ReleaseSync(0);
            km->Release();
        }
        if ((dstMiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) != 0u)
            d3dCtx->Flush();
        return hr;
    }

    HRESULT CreateD3D11SampleLocked(const uint8_t *yCpu, const uint8_t *uvCpu, uint32_t srcStride,
                                    uint32_t outW, uint32_t outH, uint32_t alignedCodedH,
                                    uint32_t cropX, uint32_t cropY,
                                    bool src10Bit, bool dst10Bit,
                                    int64_t pts, int64_t dur, bool discontinuity,
                                    IMFSample **ppSample)
    {
        ID3D11Device *dev = nullptr;
        HRESULT hr = LockD3DDeviceLocked(&dev);
        if (FAILED(hr) || !dev)
            return FAILED(hr) ? hr : E_FAIL;

        struct DevUnlockGuard {
            IMFDXGIDeviceManager *mgr;
            HANDLE h;
            ~DevUnlockGuard() { mgr->UnlockDevice(h, FALSE); }
        } unlockGuard{m_dxgiManager, m_dxgiDevHandle};

        uint32_t texW = (outW + 1u) & ~1u;
        uint32_t texH = (outH + 1u) & ~1u;
        DXGI_FORMAT fmt = dst10Bit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;

        UINT32 reqBind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DECODER;
        UINT32 reqUsage = D3D11_USAGE_DEFAULT;
        UINT32 reqShared = 0u;
        UINT32 reqSharedNoMutex = 0u;
        if (m_outAttrs) {
            (void)m_outAttrs->GetUINT32(AURORA_MF_SA_D3D11_BINDFLAGS, &reqBind);
            (void)m_outAttrs->GetUINT32(AURORA_MF_SA_D3D11_USAGE, &reqUsage);
            (void)m_outAttrs->GetUINT32(AURORA_MF_SA_D3D11_SHARED, &reqShared);
            (void)m_outAttrs->GetUINT32(AURORA_MF_SA_D3D11_SHARED_WITHOUT_MUTEX, &reqSharedNoMutex);
        }
        UINT reqMisc = 0u;
        if (reqSharedNoMutex)
            reqMisc |= D3D11_RESOURCE_MISC_SHARED;
        else if (reqShared)
            reqMisc |= D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

        if (!m_texPool || !m_texPool->Matches(texW, texH, fmt, reqUsage, reqBind, reqMisc)) {
            AbandonTexturePoolLocked();
            m_texPool = new (std::nothrow) TexturePoolState(texW, texH, fmt, reqUsage, reqBind, reqMisc);
            if (!m_texPool) {
                dev->Release();
                return E_OUTOFMEMORY;
            }
        }

        ID3D11Texture2D *dstTex = nullptr;
        hr = CreatePooledTextureLocked(dev, m_texPool, &dstTex);
        if (FAILED(hr) || !dstTex) {
            dev->Release();
            return FAILED(hr) ? hr : E_FAIL;
        }

        ID3D11DeviceContext *d3dCtx = nullptr;
        dev->GetImmediateContext(&d3dCtx);
        if (!d3dCtx) {
            dstTex->Release();
            dev->Release();
            return E_FAIL;
        }

        hr = UploadToD3D11TextureLocked(dev, d3dCtx, dstTex, 0u,
                                        m_texPool->effUsage, m_texPool->effMiscFlags,
                                        yCpu, uvCpu, srcStride,
                                        outW, outH, alignedCodedH, cropX, cropY,
                                        src10Bit, dst10Bit);
        d3dCtx->Release();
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
        IMFTrackedSample *tracked = nullptr;
        if (SUCCEEDED(MFCreateTrackedSample(&tracked)) && tracked) {
            if (SUCCEEDED(tracked->QueryInterface(IID_IMFSample, reinterpret_cast<void **>(&sample))) && sample) {
                auto *cb = new (std::nothrow) TrackedSampleReturnCallback(m_texPool);
                if (cb) {
                    (void)tracked->SetAllocator(cb, nullptr);
                    cb->Release();
                }
            }
            tracked->Release();
        }
        if (!sample) {
            hr = MFCreateSample(&sample);
            if (FAILED(hr)) {
                dxgiBuf->Release();
                return hr;
            }
        }

        sample->AddBuffer(dxgiBuf);
        dxgiBuf->Release();
        sample->SetSampleTime(pts);
        sample->SetSampleDuration(dur);
        sample->SetUINT32(AURORA_MFSampleExtension_CleanPoint, TRUE);
        if (discontinuity)
            sample->SetUINT32(AURORA_MFSampleExtension_Discontinuity, TRUE);
        *ppSample = sample;
        return S_OK;
    }

    HRESULT CreateCpuSampleLocked(const uint8_t *yCpu, const uint8_t *uvCpu, uint32_t srcStride,
                                  uint32_t outW, uint32_t outH,
                                  bool src10Bit, bool dst10Bit,
                                  int64_t pts, int64_t dur, bool discontinuity,
                                  IMFSample **ppSample)
    {
        uint32_t rowBytes = outW * (dst10Bit ? 2u : 1u);
        uint32_t uvRows = (outH + 1u) / 2u;
        size_t yBytes = static_cast<size_t>(rowBytes) * outH;
        size_t uvBytes = static_cast<size_t>(rowBytes) * uvRows;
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
        CopyPlane8Or16(dst, rowBytes, yCpu, srcStride, outW, outH, outW, outH, src10Bit, dst10Bit);
        CopyPlane8Or16(dst + yBytes, rowBytes, uvCpu, srcStride, outW, uvRows, outW, uvRows, src10Bit, dst10Bit);
        memBuf->Unlock();
        memBuf->SetCurrentLength(totalBytes);

        sample->AddBuffer(memBuf);
        memBuf->Release();
        sample->SetSampleTime(pts);
        sample->SetSampleDuration(dur);
        sample->SetUINT32(AURORA_MFSampleExtension_CleanPoint, TRUE);
        if (discontinuity)
            sample->SetUINT32(AURORA_MFSampleExtension_Discontinuity, TRUE);
        *ppSample = sample;
        return S_OK;
    }

    HRESULT CreateOutputSampleLocked(const uint8_t *yCpu, const uint8_t *uvCpu, uint32_t srcStride,
                                     uint32_t outW, uint32_t outH, uint32_t alignedCodedH,
                                     uint32_t cropX, uint32_t cropY,
                                     bool src10Bit, bool dst10Bit,
                                     int64_t pts, int64_t dur, bool discontinuity,
                                     IMFSample **ppSample)
    {
        if (m_dxgiManager && m_dxgiDevHandle) {
            HRESULT hr = CreateD3D11SampleLocked(yCpu, uvCpu, srcStride,
                                                 outW, outH, alignedCodedH, cropX, cropY,
                                                 src10Bit, dst10Bit, pts, dur, discontinuity, ppSample);
            if (SUCCEEDED(hr))
                return S_OK;
        }
        return CreateCpuSampleLocked(yCpu, uvCpu, srcStride, outW, outH,
                                     src10Bit, dst10Bit, pts, dur, discontinuity, ppSample);
    }

    HRESULT CopySampleToCallerLocked(IMFSample *ready, IMFSample *callerSample,
                                     uint32_t w, uint32_t h, bool isP010)
    {
        IMFMediaBuffer *srcBuf = nullptr;
        IMFMediaBuffer *dstBuf = nullptr;
        HRESULT hr = ready->GetBufferByIndex(0, &srcBuf);
        if (FAILED(hr) || !srcBuf)
            return FAILED(hr) ? hr : E_FAIL;
        hr = callerSample->GetBufferByIndex(0, &dstBuf);
        if (FAILED(hr) || !dstBuf) {
            srcBuf->Release();
            return FAILED(hr) ? hr : E_FAIL;
        }

        IMFDXGIBuffer *srcDxgi = nullptr;
        IMFDXGIBuffer *dstDxgi = nullptr;
        (void)srcBuf->QueryInterface(IID_IMFDXGIBuffer, reinterpret_cast<void **>(&srcDxgi));
        (void)dstBuf->QueryInterface(IID_IMFDXGIBuffer, reinterpret_cast<void **>(&dstDxgi));

        if (srcDxgi && dstDxgi && m_dxgiManager && m_dxgiDevHandle) {
            /* Case A: D3D11 -> D3D11 GPU copy */
            ID3D11Texture2D *sTex = nullptr, *dTex = nullptr;
            UINT sSub = 0, dSub = 0;
            hr = srcDxgi->GetResource(IID_ID3D11Texture2D, reinterpret_cast<void **>(&sTex));
            if (SUCCEEDED(hr))
                hr = dstDxgi->GetResource(IID_ID3D11Texture2D, reinterpret_cast<void **>(&dTex));
            if (SUCCEEDED(hr)) {
                (void)srcDxgi->GetSubresourceIndex(&sSub);
                (void)dstDxgi->GetSubresourceIndex(&dSub);
                ID3D11Device *dev = nullptr;
                hr = LockD3DDeviceLocked(&dev);
                if (SUCCEEDED(hr) && dev) {
                    D3D11_TEXTURE2D_DESC sd{}, dd{};
                    sTex->GetDesc(&sd);
                    dTex->GetDesc(&dd);
                    uint32_t copyW = (sd.Width < dd.Width) ? sd.Width : dd.Width;
                    uint32_t copyH = (sd.Height < dd.Height) ? sd.Height : dd.Height;
                    if (sd.Format != dd.Format || copyW == 0u || copyH == 0u) {
                        hr = E_INVALIDARG;
                    } else {
                        ID3D11DeviceContext *ctx = nullptr;
                        dev->GetImmediateContext(&ctx);
                        if (ctx) {
                            D3D11_BOX srcBox{ 0u, 0u, 0u, copyW, copyH, 1u };
                            ctx->CopySubresourceRegion(dTex, dSub, 0, 0, 0, sTex, sSub, &srcBox);
                            ctx->Release();
                        } else {
                            hr = E_FAIL;
                        }
                    }
                    dev->Release();
                    m_dxgiManager->UnlockDevice(m_dxgiDevHandle, FALSE);
                }
            }
            if (sTex) sTex->Release();
            if (dTex) dTex->Release();
        } else if (srcDxgi && !dstDxgi && m_dxgiManager && m_dxgiDevHandle) {
            /* Case B: D3D11 -> CPU (IMF2DBuffer or IMFMediaBuffer) via staging readback */
            ID3D11Texture2D *sTex = nullptr;
            UINT sSub = 0;
            hr = srcDxgi->GetResource(IID_ID3D11Texture2D, reinterpret_cast<void **>(&sTex));
            if (SUCCEEDED(hr) && sTex) {
                (void)srcDxgi->GetSubresourceIndex(&sSub);
                ID3D11Device *dev = nullptr;
                hr = LockD3DDeviceLocked(&dev);
                if (SUCCEEDED(hr) && dev) {
                    D3D11_TEXTURE2D_DESC desc{};
                    sTex->GetDesc(&desc);
                    D3D11_TEXTURE2D_DESC rbDesc = desc;
                    rbDesc.ArraySize = 1;
                    rbDesc.MipLevels = 1;
                    rbDesc.Usage = D3D11_USAGE_STAGING;
                    rbDesc.BindFlags = 0;
                    rbDesc.MiscFlags = 0;
                    rbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    ID3D11Texture2D *rb = nullptr;
                    hr = dev->CreateTexture2D(&rbDesc, nullptr, &rb);
                    if (SUCCEEDED(hr) && rb) {
                        ID3D11DeviceContext *ctx = nullptr;
                        dev->GetImmediateContext(&ctx);
                        if (ctx) {
                            ctx->CopySubresourceRegion(rb, 0, 0, 0, 0, sTex, sSub, nullptr);
                            D3D11_MAPPED_SUBRESOURCE map{};
                            hr = ctx->Map(rb, 0, D3D11_MAP_READ, 0, &map);
                            if (SUCCEEDED(hr) && map.pData) {
                                uint32_t rowBytes = w * (isP010 ? 2u : 1u);
                                uint32_t uvRows = (h + 1u) / 2u;
                                const uint8_t *sy = static_cast<const uint8_t *>(map.pData);
                                const uint8_t *suv = sy + static_cast<size_t>(desc.Height) * map.RowPitch;
                                hr = CopyPlanesToCpuBuffer(dstBuf, sy, suv, map.RowPitch, w, h, rowBytes, uvRows);
                                ctx->Unmap(rb, 0);
                            }
                            ctx->Release();
                        } else {
                            hr = E_FAIL;
                        }
                        rb->Release();
                    }
                    dev->Release();
                    m_dxgiManager->UnlockDevice(m_dxgiDevHandle, FALSE);
                }
                sTex->Release();
            }
        } else if (!srcDxgi && dstDxgi && m_dxgiManager && m_dxgiDevHandle) {
            /* Case C: CPU -> D3D11 caller texture */
            ID3D11Texture2D *dTex = nullptr;
            UINT dSub = 0;
            hr = dstDxgi->GetResource(IID_ID3D11Texture2D, reinterpret_cast<void **>(&dTex));
            if (SUCCEEDED(hr) && dTex) {
                (void)dstDxgi->GetSubresourceIndex(&dSub);
                BYTE *sp = nullptr;
                DWORD slen = 0;
                hr = srcBuf->Lock(&sp, nullptr, &slen);
                if (SUCCEEDED(hr) && sp) {
                    uint32_t rowBytes = w * (isP010 ? 2u : 1u);
                    size_t need = static_cast<size_t>(rowBytes) * (h + (h + 1u) / 2u);
                    if (slen >= need) {
                        ID3D11Device *dev = nullptr;
                        hr = LockD3DDeviceLocked(&dev);
                        if (SUCCEEDED(hr) && dev) {
                            D3D11_TEXTURE2D_DESC dd{};
                            dTex->GetDesc(&dd);
                            ID3D11DeviceContext *ctx = nullptr;
                            dev->GetImmediateContext(&ctx);
                            if (ctx) {
                                hr = UploadToD3D11TextureLocked(
                                    dev, ctx, dTex, dSub, dd.Usage, dd.MiscFlags,
                                    sp, sp + static_cast<size_t>(rowBytes) * h, rowBytes,
                                    w, h, h, 0u, 0u, isP010, isP010);
                                ctx->Release();
                            } else {
                                hr = E_FAIL;
                            }
                            dev->Release();
                            m_dxgiManager->UnlockDevice(m_dxgiDevHandle, FALSE);
                        }
                    } else {
                        hr = E_FAIL;
                    }
                    srcBuf->Unlock();
                }
                dTex->Release();
            }
        } else {
            /* Case D: CPU -> CPU (IMF2DBuffer pitch-aware or contiguous IMFMediaBuffer) */
            BYTE *sp = nullptr;
            DWORD slen = 0;
            hr = srcBuf->Lock(&sp, nullptr, &slen);
            if (SUCCEEDED(hr) && sp) {
                uint32_t rowBytes = w * (isP010 ? 2u : 1u);
                uint32_t uvRows = (h + 1u) / 2u;
                size_t yBytes = static_cast<size_t>(rowBytes) * h;
                if (slen >= yBytes + static_cast<size_t>(rowBytes) * uvRows) {
                    hr = CopyPlanesToCpuBuffer(dstBuf, sp, sp + yBytes, rowBytes, w, h, rowBytes, uvRows);
                } else {
                    hr = E_FAIL;
                }
                srcBuf->Unlock();
            }
        }

        if (srcDxgi) srcDxgi->Release();
        if (dstDxgi) dstDxgi->Release();
        srcBuf->Release();
        dstBuf->Release();

        if (SUCCEEDED(hr)) {
            LONGLONG st = 0, sd = 0;
            if (SUCCEEDED(ready->GetSampleTime(&st)))
                callerSample->SetSampleTime(st);
            if (SUCCEEDED(ready->GetSampleDuration(&sd)))
                callerSample->SetSampleDuration(sd);
            callerSample->SetUINT32(AURORA_MFSampleExtension_CleanPoint, TRUE);
            UINT32 disc = 0;
            if (SUCCEEDED(ready->GetUINT32(AURORA_MFSampleExtension_Discontinuity, &disc)) && disc)
                callerSample->SetUINT32(AURORA_MFSampleExtension_Discontinuity, TRUE);
        }
        return hr;
    }

    static HRESULT CopyPlanesToCpuBuffer(IMFMediaBuffer *dstBuf,
                                         const uint8_t *srcY, const uint8_t *srcUV,
                                         uint32_t srcPitch, uint32_t /*w*/, uint32_t h,
                                         uint32_t rowBytes, uint32_t uvRows)
    {
        IMF2DBuffer *dst2d = nullptr;
        if (SUCCEEDED(dstBuf->QueryInterface(IID_IMF2DBuffer, reinterpret_cast<void **>(&dst2d))) && dst2d) {
            BYTE *scan0 = nullptr;
            LONG pitch = 0;
            HRESULT hr = dst2d->Lock2D(&scan0, &pitch);
            if (SUCCEEDED(hr) && scan0 && pitch >= static_cast<LONG>(rowBytes)) {
                for (uint32_t y = 0; y < h; ++y)
                    memcpy(scan0 + static_cast<size_t>(y) * static_cast<size_t>(pitch),
                           srcY + static_cast<size_t>(y) * srcPitch, rowBytes);
                BYTE *dUV = scan0 + static_cast<size_t>(h) * static_cast<size_t>(pitch);
                for (uint32_t y = 0; y < uvRows; ++y)
                    memcpy(dUV + static_cast<size_t>(y) * static_cast<size_t>(pitch),
                           srcUV + static_cast<size_t>(y) * srcPitch, rowBytes);
                dst2d->Unlock2D();
                DWORD contig = 0;
                if (SUCCEEDED(dst2d->GetContiguousLength(&contig)))
                    (void)dstBuf->SetCurrentLength(contig);
                dst2d->Release();
                return S_OK;
            }
            if (SUCCEEDED(hr))
                dst2d->Unlock2D();
            dst2d->Release();
        }

        DWORD totalBytes = static_cast<DWORD>(static_cast<size_t>(rowBytes) * (h + uvRows));
        BYTE *dp = nullptr;
        DWORD dmax = 0;
        HRESULT hr = dstBuf->Lock(&dp, &dmax, nullptr);
        if (FAILED(hr) || !dp)
            return FAILED(hr) ? hr : E_FAIL;
        if (dmax < totalBytes) {
            dstBuf->Unlock();
            return MF_E_BUFFERTOOSMALL;
        }
        for (uint32_t y = 0; y < h; ++y)
            memcpy(dp + static_cast<size_t>(y) * rowBytes,
                   srcY + static_cast<size_t>(y) * srcPitch, rowBytes);
        BYTE *dUV = dp + static_cast<size_t>(rowBytes) * h;
        for (uint32_t y = 0; y < uvRows; ++y)
            memcpy(dUV + static_cast<size_t>(y) * rowBytes,
                   srcUV + static_cast<size_t>(y) * srcPitch, rowBytes);
        dstBuf->Unlock();
        dstBuf->SetCurrentLength(totalBytes);
        return S_OK;
    }

    /* ---------------- Transient AppleAvd Handle & Decoupled DMA Buffers ---------------- */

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
        FreeAvdBufLocked(&m_linearOutBuf);
        for (auto &sb : m_slotBufs)
            FreeAvdBufLocked(&sb);
        m_slotBufs.clear();
        for (uint32_t i = 0; i < AVD_VP9_MAX_DPB_SLOTS; ++i)
            FreeAvdBufLocked(&m_vp9SlotBufs[i]);
        for (uint32_t i = 0; i < AVD_AV1_MAX_DPB_SLOTS; ++i)
            FreeAvdBufLocked(&m_av1SlotBufs[i]);
        for (uint32_t i = 0; i < AVD_H264_MAX_DPB_SLOTS; ++i)
            memset(&m_h264.Dpb[i], 0, sizeof(m_h264.Dpb[i]));
        m_h264.DpbSlotCount = 0u;
        for (uint32_t i = 0; i < AVD_HEVC_MAX_DPB_SLOTS; ++i)
            memset(&m_hevc.Dpb[i], 0, sizeof(m_hevc.Dpb[i]));
        m_hevc.DpbSlotCount = 0u;
        for (uint32_t i = 0; i < AVD_VP9_MAX_DPB_SLOTS; ++i)
            memset(&m_vp9.Dpb[i], 0, sizeof(m_vp9.Dpb[i]));
        for (uint32_t i = 0; i < AVD_AV1_MAX_DPB_SLOTS; ++i)
            memset(&m_av1.Dpb[i], 0, sizeof(m_av1.Dpb[i]));
        AvdAv1ResetState(&m_av1);
        m_bufsAllocated = false;
        m_allocW = m_allocH = m_allocBitDepth = 0u;
        m_allocHevcTiles = false;
        m_vp9ScratchValid = false;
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
        uint32_t needCap = CodecRequiredCap(m_codec);
        if (needCap == 0u)
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

        m_hDev = CreateFileA(APPLE_AVD_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (m_hDev == INVALID_HANDLE_VALUE)
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

        AVD_CAPS_OUT liveCaps{};
        DWORD br = 0;
        if (!DeviceIoControl(m_hDev, IOCTL_AVD_GET_CAPS, nullptr, 0,
                             &liveCaps, sizeof(liveCaps), &br, nullptr) ||
            !AvdCapsReady(&liveCaps) || (liveCaps.Capabilities & needCap) == 0u) {
            CloseHandle(m_hDev);
            m_hDev = INVALID_HANDLE_VALUE;
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }
        m_caps = liveCaps;
        m_h264.Quirks = m_caps.Quirks;
        m_h264.HwVersion = m_caps.HwVersion;
        m_hevc.Quirks = m_caps.Quirks;
        m_hevc.HwVersion = m_caps.HwVersion;
        m_vp9.Quirks = m_caps.Quirks;
        m_vp9.HwVersion = m_caps.HwVersion;
        m_av1.Quirks = m_caps.Quirks;
        m_av1.HwVersion = m_caps.HwVersion;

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

    bool EnsureLinearOutBufLocked(uint64_t needBytes)
    {
        if (m_linearOutBuf.Handle != 0 && m_linearOutBuf.Size >= needBytes)
            return true;
        FreeAvdBufLocked(&m_linearOutBuf);
        if (!AllocAvdBufLocked(needBytes, &m_linearOutBuf))
            return false;
        memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_linearOutBuf.UserVa)),
               0, static_cast<size_t>(m_linearOutBuf.Size));
        return true;
    }

    HRESULT EnsureH264BuffersLocked(const AVD_H264_SPS &sps)
    {
        uint32_t bd = 8u + sps.BitDepthLumaMinus8;
        if (m_bufsAllocated && m_allocW == sps.CodedWidth &&
            m_allocH == sps.CodedHeight && m_allocBitDepth == bd)
            return S_OK;

        if (!AvdH264CalcBufferLayout(&sps, m_caps.Quirks, 0u, &m_h264Layout))
            return MF_E_INVALIDMEDIATYPE;

        /* Preserve m_sliceBuf; reallocate scratch, ONE shared linear output buffer,
         * and Comp/MV-only DPB ref slots. */
        FreeFrameAndScratchBuffersLocked();
        ReleaseSlotSamplesLocked();
        AvdH264ResetDpb(&m_h264);

        if (!AllocAvdBufLocked(m_h264Layout.ScratchBufSize, &m_scratchBuf))
            return E_OUTOFMEMORY;
        memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_scratchBuf.UserVa)),
               0, static_cast<size_t>(m_scratchBuf.Size));
        AvdH264FillScratchIovas(m_scratchBuf.Iova, &m_h264Layout, &m_h264Scratch);

        if (!EnsureLinearOutBufLocked(m_h264Layout.LinearBufSize)) {
            FreeFrameAndScratchBuffersLocked();
            return E_OUTOFMEMORY;
        }
        uint64_t linY = m_linearOutBuf.Iova;
        uint64_t linUv = m_linearOutBuf.Iova + m_h264Layout.YSize;

        uint32_t slots = sps.MaxNumRefFrames + 3u;
        if (slots < 4u) slots = 4u;
        if (slots > AVD_H264_MAX_DPB_SLOTS) slots = AVD_H264_MAX_DPB_SLOTS;

        m_slotBufs.resize(slots);
        for (uint32_t i = 0; i < slots; ++i) {
            if (!AllocAvdBufLocked(m_h264Layout.RefSlotBufSize, &m_slotBufs[i])) {
                FreeFrameAndScratchBuffersLocked();
                return E_OUTOFMEMORY;
            }
            memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_slotBufs[i].UserVa)),
                   0, static_cast<size_t>(m_slotBufs[i].Size));
            AvdH264BindRefSlot(&m_h264, i, m_slotBufs[i].Iova, linY, linUv,
                               &m_h264Layout, &m_slotBufs[i]);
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
        bool tiles = pps.TilesEnabledFlag;

        if (m_bufsAllocated && m_scratchBuf.Handle != 0 &&
            m_allocW == sps.PicWidthInLumaSamples &&
            m_allocH == sps.PicHeightInLumaSamples && m_allocBitDepth == bd) {
            /* If ONLY pps.TilesEnabledFlag toggled, reallocate scratch without flushing DPB! */
            if (m_allocHevcTiles == tiles)
                return S_OK;
            AVD_HEVC_BUF_LAYOUT newLayout{};
            if (!AvdHevcCalcBufferLayout(&sps, &pps, 0u, &newLayout))
                return MF_E_INVALIDMEDIATYPE;
            FreeAvdBufLocked(&m_scratchBuf);
            if (!AllocAvdBufLocked(newLayout.ScratchBufSize, &m_scratchBuf)) {
                m_bufsAllocated = false;
                memset(&m_hevcScratch, 0, sizeof(m_hevcScratch));
                return E_OUTOFMEMORY;
            }
            memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_scratchBuf.UserVa)),
                   0, static_cast<size_t>(m_scratchBuf.Size));
            m_hevcLayout = newLayout;
            AvdHevcFillScratchIovas(m_scratchBuf.Iova, &m_hevcLayout, &m_hevcScratch);
            m_allocHevcTiles = tiles;
            return S_OK;
        }

        if (!AvdHevcCalcBufferLayout(&sps, &pps, 0u, &m_hevcLayout))
            return MF_E_INVALIDMEDIATYPE;

        /* Preserve m_sliceBuf; reallocate scratch, ONE shared linear output buffer,
         * and Comp/MV-only DPB ref slots. */
        FreeFrameAndScratchBuffersLocked();
        ReleaseSlotSamplesLocked();
        AvdHevcResetDpb(&m_hevc);

        if (!AllocAvdBufLocked(m_hevcLayout.ScratchBufSize, &m_scratchBuf))
            return E_OUTOFMEMORY;
        memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_scratchBuf.UserVa)),
               0, static_cast<size_t>(m_scratchBuf.Size));
        AvdHevcFillScratchIovas(m_scratchBuf.Iova, &m_hevcLayout, &m_hevcScratch);

        if (!EnsureLinearOutBufLocked(m_hevcLayout.LinearBufSize)) {
            FreeFrameAndScratchBuffersLocked();
            return E_OUTOFMEMORY;
        }
        uint64_t linY = m_linearOutBuf.Iova;
        uint64_t linUv = m_linearOutBuf.Iova + m_hevcLayout.YSize;

        uint32_t slots = static_cast<uint32_t>(sps.MaxDecPicBufferingMinus1) + 4u;
        if (slots < 6u) slots = 6u;
        if (slots > AVD_HEVC_MAX_DPB_SLOTS) slots = AVD_HEVC_MAX_DPB_SLOTS;

        m_slotBufs.resize(slots);
        for (uint32_t i = 0; i < slots; ++i) {
            if (!AllocAvdBufLocked(m_hevcLayout.RefSlotBufSize, &m_slotBufs[i])) {
                FreeFrameAndScratchBuffersLocked();
                return E_OUTOFMEMORY;
            }
            memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_slotBufs[i].UserVa)),
                   0, static_cast<size_t>(m_slotBufs[i].Size));
            AvdHevcBindRefSlot(&m_hevc, i, m_slotBufs[i].Iova, linY, linUv,
                               &m_hevcLayout, &m_slotBufs[i]);
        }

        m_bufsAllocated = true;
        m_allocW = sps.PicWidthInLumaSamples;
        m_allocH = sps.PicHeightInLumaSamples;
        m_allocBitDepth = bd;
        m_allocHevcTiles = tiles;
        return S_OK;
    }

    HRESULT EnsureVp9BuffersLocked(const AVD_VP9_FRAME_HDR &hdr, int32_t currSlot,
                                   AVD_VP9_FRAME_LAYOUT *outFrameLayout)
    {
        if (!AvdVp9CalcFrameLayout(hdr.Width, hdr.Height, hdr.BitDepth, outFrameLayout))
            return MF_E_INVALIDMEDIATYPE;

        AVD_VP9_SCRATCH_LAYOUT newScratch{};
        if (!AvdVp9CalcScratchLayout(hdr.Width, hdr.Height, hdr.BitDepth, &newScratch))
            return MF_E_INVALIDMEDIATYPE;

        if (!m_vp9ScratchValid ||
            m_vp9Scratch.AlignedWidth != newScratch.AlignedWidth ||
            m_vp9Scratch.AlignedHeight != newScratch.AlignedHeight ||
            m_vp9Scratch.BitDepth != newScratch.BitDepth ||
            m_scratchBuf.Handle == 0 || m_scratchBuf.Size < newScratch.TotalSize) {
            FreeAvdBufLocked(&m_scratchBuf);
            if (!AllocAvdBufLocked(newScratch.TotalSize, &m_scratchBuf)) {
                m_vp9ScratchValid = false;
                return E_OUTOFMEMORY;
            }
            memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_scratchBuf.UserVa)),
                   0, static_cast<size_t>(m_scratchBuf.Size));
            m_vp9Scratch = newScratch;
            m_vp9ScratchValid = true;
            /* Preserve m_vp9.LastValid for prev_was_key adaptation; mark seg buffer for reset. */
            m_vp9.PendingSegReset = true;
        }

        if (!EnsureLinearOutBufLocked(outFrameLayout->LinearBufSize))
            return E_OUTOFMEMORY;

        /* Reallocate ONLY the overwritten Comp-only DPB slot so active references at
         * different resolutions survive dynamic resolution changes intact! */
        AVD_ALLOC_BUF_OUT &slotBuf = m_vp9SlotBufs[currSlot];
        if (slotBuf.Handle == 0 || slotBuf.Size < outFrameLayout->CompSlotBufSize) {
            FreeAvdBufLocked(&slotBuf);
            if (!AllocAvdBufLocked(outFrameLayout->CompSlotBufSize, &slotBuf))
                return E_OUTOFMEMORY;
            memset(reinterpret_cast<void *>(static_cast<uintptr_t>(slotBuf.UserVa)),
                   0, static_cast<size_t>(slotBuf.Size));
        }
        AvdVp9BindCompSlot(&m_vp9, static_cast<uint32_t>(currSlot), slotBuf.Iova,
                           hdr.Width, hdr.Height, hdr.BitDepth,
                           &outFrameLayout->Comp, &slotBuf);
        m_bufsAllocated = true;
        return S_OK;
    }

    HRESULT EnsureAv1BuffersLocked(const AVD_AV1_FRAME &frame, int32_t currSlot,
                                   AVD_AV1_FRAME_LAYOUT *outFrameLayout,
                                   AVD_AV1_WORK_LAYOUT *outWorkLayout)
    {
        if (!AvdAv1CalcFrameLayout(frame.UpscaledW, frame.CodedH, frame.BitDepth, outFrameLayout))
            return MF_E_INVALIDMEDIATYPE;

        AvdAv1WorkLayout(&frame, outWorkLayout);
        if (outWorkLayout->Total == 0u || outWorkLayout->Total > AVD_AV1_MAX_BUF_BYTES)
            return MF_E_INVALIDMEDIATYPE;

        if (m_scratchBuf.Handle == 0 || m_scratchBuf.Size < outWorkLayout->Total) {
            FreeAvdBufLocked(&m_scratchBuf);
            if (!AllocAvdBufLocked(outWorkLayout->Total, &m_scratchBuf))
                return E_OUTOFMEMORY;
        }
        memset(reinterpret_cast<void *>(static_cast<uintptr_t>(m_scratchBuf.UserVa)),
               0, outWorkLayout->Total);

        if (!EnsureLinearOutBufLocked(outFrameLayout->LinearBufSize))
            return E_OUTOFMEMORY;

        /* Reallocate ONLY the overwritten decoupled Comp+MotionField+SegMap slot so
         * active references at other resolutions survive dynamic resolution changes. */
        AVD_ALLOC_BUF_OUT &slotBuf = m_av1SlotBufs[currSlot];
        if (slotBuf.Handle == 0 || slotBuf.Size < outFrameLayout->RefSlotBufSize) {
            FreeAvdBufLocked(&slotBuf);
            if (!AllocAvdBufLocked(outFrameLayout->RefSlotBufSize, &slotBuf))
                return E_OUTOFMEMORY;
            memset(reinterpret_cast<void *>(static_cast<uintptr_t>(slotBuf.UserVa)),
                   0, static_cast<size_t>(slotBuf.Size));
        }
        AvdAv1BindRefSlot(&m_av1, static_cast<uint32_t>(currSlot), slotBuf.Iova,
                          outFrameLayout, &slotBuf);
        m_bufsAllocated = true;
        return S_OK;
    }

    HRESULT SubmitAvdProgramLocked(uint32_t codec, const uint32_t *words, uint32_t count,
                                   uint32_t ppKicks, PendingEventBatch &batch)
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

        /* ALWAYS probe IOCTL_AVD_GET_CAPS before setting m_fatalError; ONLY gate
         * IOCTL_AVD_RESET on !noReset so NO_RECOVERY_RESET SoCs keep decoding if
         * the kernel driver already recovered or the device remains Ready. */
        if (m_consecHwErrors < 3u) {
            AVD_CAPS_OUT liveCaps{};
            DWORD cbr = 0;
            if (DeviceIoControl(m_hDev, IOCTL_AVD_GET_CAPS, nullptr, 0,
                                &liveCaps, sizeof(liveCaps), &cbr, nullptr) &&
                AvdCapsReady(&liveCaps)) {
                m_caps = liveCaps;
                recovered = true;
            } else if (!noReset) {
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
                            AvdCapsReady(&liveCaps)) {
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
            batch.AddSimple(MEError, MF_E_UNSUPPORTED_BYTESTREAM_TYPE);
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }
        return E_FAIL;
    }

    void UpdateGeometryAndCheckFormatChangeLocked(uint32_t codedW, uint32_t codedH,
                                                  uint32_t dispW, uint32_t dispH,
                                                  uint32_t cropX, uint32_t cropY,
                                                  bool is10Bit, const AVD_VUI_INFO *vui)
    {
        if (vui)
            ApplyVuiLocked(*vui);

        bool bitDepthMismatch = (m_outIsP010 != is10Bit) &&
                                !(is10Bit && !m_outIsP010 && m_accepted10To8Fallback);
        bool needStreamChange = m_outType &&
            (m_outWidth != dispW || m_outHeight != dispH || bitDepthMismatch);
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
            sentinel.newFpsNum = m_fpsNum;
            sentinel.newFpsDen = m_fpsDen;
            sentinel.newParNum = m_parNum;
            sentinel.newParDen = m_parDen;
            sentinel.newVui = m_vui;
            sentinel.newHdrMeta = m_hdrMeta;
            m_outQueue.push_back(std::move(sentinel));
        } else if (m_outQueue.empty() && !m_awaitingFormatReconfig) {
            SyncAdvertisedGeometryLocked();
        }
    }

    /* Immediately copy decoded linear Y/UV from shared m_linearOutBuf into slot reorder cache. */
    void CaptureDecodedLinearToSlotLocked(int32_t slot, uint32_t codedW, uint32_t codedH,
                                          uint32_t alignedCodedH, uint32_t yStride, uint32_t ySize,
                                          uint32_t dispW, uint32_t dispH,
                                          uint32_t cropX, uint32_t cropY,
                                          bool src10Bit, bool hasPts)
    {
        if (slot < 0 || static_cast<size_t>(slot) >= kMaxDpbSlotSamples ||
            m_linearOutBuf.UserVa == 0)
            return;

        if (m_slotSamples[slot]) {
            m_slotSamples[slot]->Release();
            m_slotSamples[slot] = nullptr;
        }
        m_slotDeferred[slot].clear();
        m_slotHasPts[slot] = hasPts;

        const uint8_t *base = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(m_linearOutBuf.UserVa));
        uint32_t cx = (cropX + dispW <= codedW) ? (cropX & ~1u) : 0u;
        uint32_t cy = (cropY + dispH <= codedH) ? (cropY & ~1u) : 0u;
        size_t xBytes = static_cast<size_t>(cx) * (src10Bit ? 2u : 1u);
        const uint8_t *yPtr = base + static_cast<size_t>(cy) * yStride + xBytes;
        const uint8_t *uvPtr = base + ySize + static_cast<size_t>(cy / 2u) * yStride + xBytes;

        if (HasPendingFormatChangeSentinelLocked()) {
            /* Format-change boundary frame: keep cropped raw bytes until SetOutputType completes. */
            uint32_t rowBytes = dispW * (src10Bit ? 2u : 1u);
            uint32_t uvRows = (dispH + 1u) / 2u;
            size_t yBytes = static_cast<size_t>(rowBytes) * dispH;
            m_slotDeferred[slot].resize(yBytes + static_cast<size_t>(rowBytes) * uvRows);
            CopyPlane8Or16(m_slotDeferred[slot].data(), rowBytes, yPtr, yStride,
                           dispW, dispH, dispW, dispH, src10Bit, src10Bit);
            CopyPlane8Or16(m_slotDeferred[slot].data() + yBytes, rowBytes, uvPtr, yStride,
                           dispW, uvRows, dispW, uvRows, src10Bit, src10Bit);
            m_slotDefUvOff[slot] = yBytes;
            m_slotDefStride[slot] = rowBytes;
            m_slotDefW[slot] = dispW;
            m_slotDefH[slot] = dispH;
            m_slotDefAlignedH[slot] = dispH;
            m_slotDefSrc10Bit[slot] = src10Bit;
            return;
        }

        bool dst10Bit = m_outType ? m_outIsP010 : src10Bit;
        IMFSample *samp = nullptr;
        if (SUCCEEDED(CreateOutputSampleLocked(yPtr, uvPtr, yStride,
                                               dispW, dispH, alignedCodedH, cx, cy,
                                               src10Bit, dst10Bit, 0, 0, false, &samp))) {
            m_slotSamples[slot] = samp;
        }
    }

    void PushPoppedSlotToOutQueueLocked(int32_t slot, int64_t rawPts, int64_t dur)
    {
        if (slot < 0 || static_cast<size_t>(slot) >= kMaxDpbSlotSamples)
            return;

        int64_t outPts = m_slotHasPts[slot]
            ? rawPts : static_cast<int64_t>(m_outputFrames * static_cast<uint64_t>(dur));
        m_outputFrames++;
        bool disc = m_discontinuityPending;
        m_discontinuityPending = false;

        if (m_slotSamples[slot]) {
            IMFSample *samp = m_slotSamples[slot];
            m_slotSamples[slot] = nullptr;
            samp->SetSampleTime(outPts);
            samp->SetSampleDuration(dur);
            samp->SetUINT32(AURORA_MFSampleExtension_CleanPoint, TRUE);
            if (disc)
                samp->SetUINT32(AURORA_MFSampleExtension_Discontinuity, TRUE);
            OutputItem item{};
            item.sample = samp;
            m_outQueue.push_back(std::move(item));
        } else if (!m_slotDeferred[slot].empty()) {
            OutputItem item{};
            item.deferredRaw = std::move(m_slotDeferred[slot]);
            item.deferredUvOff = m_slotDefUvOff[slot];
            item.deferredStride = m_slotDefStride[slot];
            item.deferredW = m_slotDefW[slot];
            item.deferredH = m_slotDefH[slot];
            item.deferredAlignedH = m_slotDefAlignedH[slot];
            item.deferredSrc10Bit = m_slotDefSrc10Bit[slot];
            item.deferredPts = outPts;
            item.deferredDur = dur;
            item.deferredDiscontinuity = disc;
            m_outQueue.push_back(std::move(item));
        }
    }

    void PopReadyOutputsLocked(bool drain)
    {
        if (m_codec == APPLE_AVD_CODEC_H264) {
            int32_t slot;
            while ((slot = AvdH264PopOutput(&m_h264, drain)) >= 0) {
                const AVD_H264_DPB_SLOT &ds = m_h264.Dpb[slot];
                PushPoppedSlotToOutQueueLocked(slot, ds.Pts, ds.Duration);
                AvdH264ReleaseOutputSlot(&m_h264, slot);
            }
        } else if (m_codec == APPLE_AVD_CODEC_HEVC) {
            int32_t slot;
            while ((slot = AvdHevcPopOutput(&m_hevc, drain)) >= 0) {
                const AVD_HEVC_DPB_SLOT &ds = m_hevc.Dpb[slot];
                PushPoppedSlotToOutQueueLocked(slot, ds.Pts, ds.Duration);
                AvdHevcReleaseOutputSlot(&m_hevc, slot);
            }
        }
        PromoteReadyDeferredMarkersLocked();
    }

    void DrainDpbToOutputQueueLocked()
    {
        PopReadyOutputsLocked(true);
    }

    /* ---------------- H.264 Sample Decode ---------------- */

    HRESULT DecodeH264SampleLocked(const uint8_t *data, size_t len,
                                   bool hasPts, int64_t pts, int64_t dur,
                                   PendingEventBatch &batch)
    {
        if (!data || len == 0u)
            return S_OK;

        uint8_t lenSize = 0u;
        AVD_NAL_FRAMING_MODE mode = AvdSelectNalFraming(m_inSubtypeIsLenPrefixed,
                                                        m_mpeg2NalLenSize,
                                                        m_h264.NalLengthSize,
                                                        data, len, &lenSize);
        AVD_NAL_ITER it;
        bool useRawSingle = false;
        if (mode == AVD_NAL_FRAMING_LENGTH_PREFIXED) {
            if (!AvdNalIterInitLengthPrefixed(&it, data, len, lenSize))
                return MF_E_INVALID_FORMAT;
        } else if (mode == AVD_NAL_FRAMING_ANNEX_B) {
            AvdNalIterInitAnnexB(&it, data, len);
        } else {
            useRawSingle = true;
        }

        if (!EnsureSliceBufLocked(len + static_cast<size_t>(AVD_H264_MAX_SLICES) * 96u))
            return E_OUTOFMEMORY;

        uint8_t *sliceCpu = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_sliceBuf.UserVa));
        size_t sliceOff = 0u;

        m_h264Slices.resize(AVD_H264_MAX_SLICES);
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
                if (!AvdH264ParseSliceHeader(&m_h264, nal, nlen, &m_h264Slices[numSlices].Hdr))
                    return false;
                sliceOff = AvdAlignUpU64(sliceOff, 16ULL);
                if (sliceOff + nlen + 64u > m_sliceBuf.Size)
                    return false;
                memcpy(sliceCpu + sliceOff, nal, nlen);
                memset(sliceCpu + sliceOff + nlen, 0, 64u);
                m_h264Slices[numSlices].NalIova = m_sliceBuf.Iova + sliceOff;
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
            if (it.Error)
                return MF_E_INVALID_FORMAT;
        }

        if (numSlices == 0u)
            return S_OK;

        const AVD_H264_PPS &pps = m_h264.Pps[m_h264Slices[0].Hdr.PpsId];
        const AVD_H264_SPS &sps = m_h264.Sps[pps.SpsId];

        uint32_t newCropX = sps.CropLeft * 2u;
        uint32_t newCropY = sps.CropTop * 2u;
        uint32_t newBd = 8u + sps.BitDepthLumaMinus8;
        bool geomChanged = m_bufsAllocated &&
            (m_allocW != sps.CodedWidth || m_allocH != sps.CodedHeight ||
             m_allocBitDepth != newBd || m_dispWidth != sps.DisplayWidth ||
             m_dispHeight != sps.DisplayHeight || m_cropX != newCropX || m_cropY != newCropY);
        if ((m_h264Slices[0].Hdr.IsIdr || geomChanged) && m_bufsAllocated)
            PopReadyOutputsLocked(true);

        UpdateGeometryAndCheckFormatChangeLocked(sps.CodedWidth, sps.CodedHeight,
                                                 sps.DisplayWidth, sps.DisplayHeight,
                                                 newCropX, newCropY,
                                                 sps.BitDepthLumaMinus8 != 0u, &sps.Vui);

        HRESULT hr = EnsureH264BuffersLocked(sps);
        if (FAILED(hr))
            return hr;

        AVD_H264_FRAME_PREP prep{};
        if (!AvdH264BeginFrame(&m_h264, m_h264Slices.data(), numSlices, pts, dur, &prep))
            return S_OK;

        m_progWords.resize(APPLE_AVD_MAX_PROG_WORDS);
        AVD_PROG_BUILDER pb{};
        AvdProgInit(&pb, m_progWords.data(), static_cast<uint32_t>(m_progWords.size()));
        uint32_t ppKicks = 1u;
        if (!AvdH264BuildProgram(&m_h264, &m_h264Layout, &m_h264Scratch,
                                 m_h264Slices.data(), numSlices, &prep, &pb, &ppKicks)) {
            AvdH264ReleaseOutputSlot(&m_h264, prep.CurrSlot);
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }

        hr = SubmitAvdProgramLocked(APPLE_AVD_CODEC_H264, pb.Words, pb.Count, ppKicks, batch);
        if (FAILED(hr)) {
            AvdH264ReleaseOutputSlot(&m_h264, prep.CurrSlot);
            return hr;
        }

        AvdH264EndFrame(&m_h264, &m_h264Slices[0].Hdr, &prep);
        m_decodedFrames++;

        /* Immediately copy out of shared linear Y/UV DMA buffer into reorder queue IMFSample. */
        if (m_h264.Dpb[prep.CurrSlot].OutputNeeded) {
            CaptureDecodedLinearToSlotLocked(prep.CurrSlot,
                                             m_h264Layout.CodedWidth, m_h264Layout.CodedHeight,
                                             m_h264Layout.CodedHeight,
                                             m_h264Layout.YStride, m_h264Layout.YSize,
                                             m_dispWidth, m_dispHeight,
                                             m_cropX, m_cropY, false, hasPts);
        }
        PopReadyOutputsLocked(false);
        return S_OK;
    }

    /* ---------------- HEVC Sample Decode ---------------- */

    HRESULT DecodeHevcSampleLocked(const uint8_t *data, size_t len,
                                   bool hasPts, int64_t pts, int64_t dur,
                                   PendingEventBatch &batch)
    {
        if (!data || len < 2u)
            return S_OK;

        uint8_t lenSize = 0u;
        AVD_NAL_FRAMING_MODE mode = AvdSelectNalFraming(m_inSubtypeIsLenPrefixed,
                                                        m_mpeg2NalLenSize,
                                                        m_hevc.NalLengthSize,
                                                        data, len, &lenSize);
        AVD_NAL_ITER it;
        bool useRawSingle = false;
        if (mode == AVD_NAL_FRAMING_LENGTH_PREFIXED) {
            if (!AvdNalIterInitLengthPrefixed(&it, data, len, lenSize))
                return MF_E_INVALID_FORMAT;
        } else if (mode == AVD_NAL_FRAMING_ANNEX_B) {
            AvdNalIterInitAnnexB(&it, data, len);
        } else {
            useRawSingle = true;
        }

        if (!EnsureSliceBufLocked(len + static_cast<size_t>(AVD_HEVC_MAX_SLICES) * 96u))
            return E_OUTOFMEMORY;

        uint8_t *sliceCpu = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_sliceBuf.UserVa));
        size_t sliceOff = 0u;

        /* Heap-backed vector avoids overflowing MF worker thread stacks for 256 slices. */
        m_hevcSlices.resize(AVD_HEVC_MAX_SLICES);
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
                if (!AvdHevcParseSliceHeader(&m_hevc, nal, nlen, lastIndep, &m_hevcSlices[numSlices].Hdr))
                    return false;
                if (!m_hevcSlices[numSlices].Hdr.DependentSliceSegmentFlag)
                    lastIndep = &m_hevcSlices[numSlices].Hdr;
                sliceOff = AvdAlignUpU64(sliceOff, 16ULL);
                if (sliceOff + nlen + 64u > m_sliceBuf.Size)
                    return false;
                memcpy(sliceCpu + sliceOff, nal, nlen);
                memset(sliceCpu + sliceOff + nlen, 0, 64u);
                m_hevcSlices[numSlices].NalIova = m_sliceBuf.Iova + sliceOff;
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
            if (it.Error)
                return MF_E_INVALID_FORMAT;
        }

        if (numSlices == 0u)
            return S_OK;

        const AVD_HEVC_PPS &pps = m_hevc.Pps[m_hevcSlices[0].Hdr.PpsId];
        const AVD_HEVC_SPS &sps = m_hevc.Sps[pps.SpsId];
        uint8_t n0 = m_hevcSlices[0].Hdr.NalUnitType;

        uint32_t newCropX = sps.ConfWinLeft * 2u;
        uint32_t newCropY = sps.ConfWinTop * 2u;
        uint32_t newBd = 8u + sps.BitDepthLumaMinus8;
        bool geomChanged = m_bufsAllocated &&
            (m_allocW != sps.PicWidthInLumaSamples || m_allocH != sps.PicHeightInLumaSamples ||
             m_allocBitDepth != newBd || m_dispWidth != sps.DisplayWidth ||
             m_dispHeight != sps.DisplayHeight || m_cropX != newCropX || m_cropY != newCropY);
        bool cleanIrap = AvdHevcIsIdrNal(n0) || AvdHevcIsBlaNal(n0);
        if ((cleanIrap || geomChanged) && m_bufsAllocated)
            PopReadyOutputsLocked(true);

        UpdateGeometryAndCheckFormatChangeLocked(sps.PicWidthInLumaSamples, sps.PicHeightInLumaSamples,
                                                 sps.DisplayWidth, sps.DisplayHeight,
                                                 newCropX, newCropY,
                                                 sps.BitDepthLumaMinus8 != 0u, &sps.Vui);

        HRESULT hr = EnsureHevcBuffersLocked(sps, pps);
        if (FAILED(hr))
            return hr;

        memset(&m_hevcPrep, 0, sizeof(m_hevcPrep));
        if (!AvdHevcBeginFrame(&m_hevc, m_hevcSlices.data(), numSlices, pts, dur, &m_hevcPrep))
            return S_OK;

        m_progWords.resize(APPLE_AVD_MAX_PROG_WORDS);
        AVD_PROG_BUILDER pb{};
        AvdProgInit(&pb, m_progWords.data(), static_cast<uint32_t>(m_progWords.size()));
        uint32_t ppKicks = 1u;
        if (!AvdHevcBuildProgram(&m_hevc, &m_hevcLayout, &m_hevcScratch,
                                 m_hevcSlices.data(), numSlices, &m_hevcPrep, &pb, &ppKicks)) {
            AvdHevcReleaseOutputSlot(&m_hevc, m_hevcPrep.CurrSlot);
            return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
        }

        hr = SubmitAvdProgramLocked(APPLE_AVD_CODEC_HEVC, pb.Words, pb.Count, ppKicks, batch);
        if (FAILED(hr)) {
            AvdHevcReleaseOutputSlot(&m_hevc, m_hevcPrep.CurrSlot);
            return hr;
        }

        AvdHevcEndFrame(&m_hevc, &m_hevcSlices[0].Hdr, &m_hevcPrep);
        m_decodedFrames++;

        if (m_hevc.Dpb[m_hevcPrep.CurrSlot].OutputNeeded) {
            uint32_t alignedH = AvdAlignUpU32(m_hevcLayout.CodedHeight, 16u);
            CaptureDecodedLinearToSlotLocked(m_hevcPrep.CurrSlot,
                                             m_hevcLayout.CodedWidth, m_hevcLayout.CodedHeight,
                                             alignedH,
                                             m_hevcLayout.YStride, m_hevcLayout.YSize,
                                             m_dispWidth, m_dispHeight,
                                             m_cropX, m_cropY, m_is10Bit, hasPts);
        }
        PopReadyOutputsLocked(false);
        return S_OK;
    }

    /* ---------------- VP9 Sample Decode (Superframe + Altref + Dynamic Res) ---------------- */

    void EmitVp9VisibleFrameLocked(const uint8_t *yPtr, const uint8_t *uvPtr, uint32_t srcStride,
                                   uint32_t outW, uint32_t outH, uint32_t alignedH,
                                   bool src10Bit, bool hasPts, int64_t pts, int64_t dur)
    {
        int64_t outPts = hasPts
            ? pts : static_cast<int64_t>(m_outputFrames * static_cast<uint64_t>(dur));
        m_outputFrames++;
        bool disc = m_discontinuityPending;
        m_discontinuityPending = false;

        if (HasPendingFormatChangeSentinelLocked()) {
            uint32_t rowBytes = outW * (src10Bit ? 2u : 1u);
            uint32_t uvRows = (outH + 1u) / 2u;
            size_t yBytes = static_cast<size_t>(rowBytes) * outH;
            OutputItem item{};
            item.deferredRaw.resize(yBytes + static_cast<size_t>(rowBytes) * uvRows);
            CopyPlane8Or16(item.deferredRaw.data(), rowBytes, yPtr, srcStride,
                           outW, outH, outW, outH, src10Bit, src10Bit);
            CopyPlane8Or16(item.deferredRaw.data() + yBytes, rowBytes, uvPtr, srcStride,
                           outW, uvRows, outW, uvRows, src10Bit, src10Bit);
            item.deferredUvOff = yBytes;
            item.deferredStride = rowBytes;
            item.deferredW = outW;
            item.deferredH = outH;
            item.deferredAlignedH = outH;
            item.deferredSrc10Bit = src10Bit;
            item.deferredPts = outPts;
            item.deferredDur = dur;
            item.deferredDiscontinuity = disc;
            m_outQueue.push_back(std::move(item));
            return;
        }

        bool dst10Bit = m_outType ? m_outIsP010 : src10Bit;
        IMFSample *samp = nullptr;
        if (SUCCEEDED(CreateOutputSampleLocked(yPtr, uvPtr, srcStride,
                                               outW, outH, alignedH, 0u, 0u,
                                               src10Bit, dst10Bit, outPts, dur, disc, &samp))) {
            OutputItem item{};
            item.sample = samp;
            m_outQueue.push_back(std::move(item));
        }
    }

    HRESULT DecodeVp9SampleLocked(const uint8_t *data, size_t len,
                                  bool hasPts, int64_t pts, int64_t dur,
                                  PendingEventBatch &batch)
    {
        if (!data || len == 0u)
            return S_OK;

        AVD_VP9_SUBFRAME subframes[AVD_VP9_MAX_SUPERFRAME_FRAMES];
        uint32_t numSubframes = 0u;
        if (!AvdVp9SplitSuperframe(data, len, subframes, &numSubframes) || numSubframes == 0u)
            return MF_E_INVALID_FORMAT;

        for (uint32_t sf = 0; sf < numSubframes; ++sf) {
            const uint8_t *fData = subframes[sf].Data;
            size_t fLen = subframes[sf].Size;

            AVD_VP9_FRAME_HDR hdr{};
            if (!AvdVp9ParseUncompressedHeader(&m_vp9, fData, fLen, &hdr))
                return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

            if (hdr.ShowExistingFrame) {
                int32_t slot = m_vp9.RefMap[hdr.FrameToShowMapIdx & 7u];
                if (slot >= 0 && slot < static_cast<int32_t>(AVD_VP9_MAX_DPB_SLOTS) &&
                    m_vp9SlotCache[slot].valid) {
                    const Vp9AltrefCache &c = m_vp9SlotCache[slot];
                    UpdateGeometryAndCheckFormatChangeLocked(c.w, c.h, c.w, c.h, 0u, 0u,
                                                             c.is10Bit, nullptr);
                    EmitVp9VisibleFrameLocked(c.pixels.data(), c.pixels.data() + c.uvOff,
                                              c.stride, c.w, c.h, c.h,
                                              c.is10Bit, hasPts, pts, dur);
                }
                continue;
            }

            if (!EnsureSliceBufLocked(fLen + 256u))
                return E_OUTOFMEMORY;
            uint8_t *bsCpu = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_sliceBuf.UserVa));
            memcpy(bsCpu, fData, fLen);
            memset(bsCpu + fLen, 0, 64u);

            int32_t currSlot = AvdVp9PickFreeSlot(&m_vp9);
            if (currSlot < 0)
                return E_FAIL;

            AVD_VP9_FRAME_LAYOUT flay{};
            HRESULT hr = EnsureVp9BuffersLocked(hdr, currSlot, &flay);
            if (FAILED(hr))
                return hr;

            uint8_t *scCpu = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_scratchBuf.UserVa));
            auto *probsCpu = reinterpret_cast<AVD_VP9_AVD_PROBS *>(scCpu + m_vp9Scratch.ProbsOff);
            auto *countsCpu = reinterpret_cast<AVD_VP9_AVD_COUNTS *>(scCpu + m_vp9Scratch.CountsOff);
            memset(countsCpu, 0, sizeof(*countsCpu));

            const uint8_t *compPtr = bsCpu + hdr.UncompressedHeaderSize;
            uint8_t txMode = AVD_VP9_TX_ONLY_4X4;
            uint8_t refMode = AVD_VP9_REF_SINGLE;
            uint8_t activeCtx = 0u;
            if (!AvdVp9PrepareProbs(&m_vp9, &hdr, compPtr, hdr.CompressedHeaderSize,
                                    probsCpu, &txMode, &refMode, &activeCtx))
                return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

            m_progWords.resize(APPLE_AVD_MAX_PROG_WORDS);
            AVD_PROG_BUILDER pb{};
            AvdProgInit(&pb, m_progWords.data(), static_cast<uint32_t>(m_progWords.size()));
            uint32_t ppKicks = 1u;
            bool segReset = false;
            if (!AvdVp9BuildProgram(&m_vp9, &hdr, currSlot, txMode, refMode,
                                    m_scratchBuf.Iova, &m_vp9Scratch,
                                    m_linearOutBuf.Iova, m_linearOutBuf.Iova + flay.YSize,
                                    flay.YStride,
                                    bsCpu, fLen, m_sliceBuf.Iova,
                                    &segReset, &pb, &ppKicks)) {
                /* Skip unreferenceable inter frame cleanly after seek until next keyframe. */
                continue;
            }
            if (segReset)
                memset(scCpu + m_vp9Scratch.SegOff, 0, m_vp9Scratch.SegSize);

            hr = SubmitAvdProgramLocked(APPLE_AVD_CODEC_VP9, pb.Words, pb.Count, ppKicks, batch);
            if (FAILED(hr))
                return hr;

            AvdVp9EndFrame(&m_vp9, &hdr, currSlot, countsCpu, txMode, refMode, activeCtx);
            m_decodedFrames++;

            const uint8_t *linCpu =
                reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(m_linearOutBuf.UserVa));
            const uint8_t *yPtr = linCpu;
            const uint8_t *uvPtr = linCpu + flay.YSize;
            bool is10 = (hdr.BitDepth > 8u);

            if (hdr.ShowFrame) {
                UpdateGeometryAndCheckFormatChangeLocked(hdr.Width, hdr.Height,
                                                         hdr.Width, hdr.Height,
                                                         0u, 0u, is10,
                                                         hdr.Vui.HasColor ? &hdr.Vui : nullptr);
                EmitVp9VisibleFrameLocked(yPtr, uvPtr, flay.YStride,
                                          hdr.Width, hdr.Height, flay.AlignedHeight,
                                          is10, hasPts, pts, dur);
            }
            /* Evict host pixel caches for slots no longer referenced by RefMap[0..7] BEFORE
             * budget accounting so replaced slots never falsely trip the 256 MiB cap. */
            for (uint32_t s = 0; s < AVD_VP9_MAX_DPB_SLOTS; ++s) {
                if (m_vp9SlotCache[s].valid && !AvdVp9SlotIsReferenced(&m_vp9, static_cast<int32_t>(s))) {
                    m_vp9SlotCache[s].valid = false;
                    m_vp9SlotCache[s].pixels.clear();
                    m_vp9SlotCache[s].pixels.shrink_to_fit();
                }
            }

            /* Cache cropped linear pixels ONLY when the frame refreshes at least one reference
             * slot (invisible altrefs at any resolution, plus <=1080p visible frames), capped at
             * 256 MiB total and guarded against std::bad_alloc crossing the COM ABI. */
            static constexpr size_t kMaxVp9CacheBytes = 256u * 1024u * 1024u;
            bool wantCache = (hdr.RefreshFrameFlags != 0u) &&
                             (!hdr.ShowFrame ||
                              static_cast<uint64_t>(hdr.Width) * hdr.Height <= 1920ULL * 1088ULL);
            if (wantCache) {
                Vp9AltrefCache &c = m_vp9SlotCache[currSlot];
                uint32_t rowBytes = hdr.Width * (is10 ? 2u : 1u);
                uint32_t uvRows = (hdr.Height + 1u) / 2u;
                size_t yBytes = static_cast<size_t>(rowBytes) * hdr.Height;
                size_t needBytes = yBytes + static_cast<size_t>(rowBytes) * uvRows;

                size_t otherBytes = 0u;
                for (uint32_t s = 0; s < AVD_VP9_MAX_DPB_SLOTS; ++s) {
                    if (static_cast<int32_t>(s) != currSlot && m_vp9SlotCache[s].valid)
                        otherBytes += m_vp9SlotCache[s].pixels.size();
                }

                if (needBytes <= kMaxVp9CacheBytes && otherBytes + needBytes <= kMaxVp9CacheBytes) {
                    try {
                        c.pixels.resize(needBytes);
                        CopyPlane8Or16(c.pixels.data(), rowBytes, yPtr, flay.YStride,
                                       hdr.Width, hdr.Height, hdr.Width, hdr.Height, is10, is10);
                        CopyPlane8Or16(c.pixels.data() + yBytes, rowBytes, uvPtr, flay.YStride,
                                       hdr.Width, uvRows, hdr.Width, uvRows, is10, is10);
                        c.w = hdr.Width;
                        c.h = hdr.Height;
                        c.stride = rowBytes;
                        c.is10Bit = is10;
                        c.uvOff = yBytes;
                        c.valid = true;
                    } catch (const std::bad_alloc &) {
                        c.valid = false;
                        c.pixels.clear();
                        c.pixels.shrink_to_fit();
                    }
                } else {
                    c.valid = false;
                    c.pixels.clear();
                    c.pixels.shrink_to_fit();
                }
            } else {
                m_vp9SlotCache[currSlot].valid = false;
                m_vp9SlotCache[currSlot].pixels.clear();
                m_vp9SlotCache[currSlot].pixels.shrink_to_fit();
            }
        }
        return S_OK;
    }

    /* ---------------- AV1 Sample Decode (Temporal Units + Altref + Film Grain) ---------------- */

    void EmitAv1VisibleFrameLocked(const uint8_t *cleanY, const uint8_t *cleanUv,
                                   uint32_t srcStride, uint32_t outW, uint32_t outH,
                                   uint32_t alignedH, bool src10Bit,
                                   const AVD_AV1_FILM_GRAIN *fg,
                                   bool hasPts, int64_t pts, int64_t dur)
    {
        if (fg && fg->ApplyGrain) {
            uint32_t bpc = src10Bit ? 2u : 1u;
            uint32_t rowBytes = AvdAlignUpU32(((outW + 1u) & ~1u) * bpc, 16u);
            uint32_t uvRows = (outH + 1u) / 2u;
            size_t yBytes = static_cast<size_t>(rowBytes) * outH;
            size_t uvBytes = static_cast<size_t>(rowBytes) * uvRows;
            size_t planeBytes = static_cast<size_t>(AvdAlignUpU64(yBytes + uvBytes, 16ULL));
            size_t workBytes = AvdAv1GrainWorkSize(outW);
            size_t totalBytes = planeBytes + workBytes;
            bool grainOk = false;
            try {
                if (m_av1GrainBuf.size() < totalBytes)
                    m_av1GrainBuf.resize(totalBytes);
                AVD_AV1_GRAIN_IMAGE srcImg{};
                srcImg.Y = const_cast<uint8_t *>(cleanY);
                srcImg.Uv = const_cast<uint8_t *>(cleanUv);
                srcImg.Pitch = srcStride;
                AVD_AV1_GRAIN_IMAGE dstImg{};
                dstImg.Y = m_av1GrainBuf.data();
                dstImg.Uv = m_av1GrainBuf.data() + yBytes;
                dstImg.Pitch = rowBytes;
                /* Synthesize strictly into separate m_av1GrainBuf so cleanY/cleanUv
                 * (reference / cached pixels) are NEVER mutated! */
                grainOk = AvdAv1ApplyGrain(fg, src10Bit ? 10u : 8u, outW, outH,
                                           &srcImg, &dstImg,
                                           m_av1GrainBuf.data() + planeBytes);
            } catch (const std::bad_alloc &) {
                grainOk = false;
            }
            if (grainOk) {
                EmitVp9VisibleFrameLocked(m_av1GrainBuf.data(),
                                          m_av1GrainBuf.data() + yBytes,
                                          rowBytes, outW, outH, outH,
                                          src10Bit, hasPts, pts, dur);
                return;
            }
        }
        EmitVp9VisibleFrameLocked(cleanY, cleanUv, srcStride, outW, outH, alignedH,
                                  src10Bit, hasPts, pts, dur);
    }

    HRESULT DecodeAv1SampleLocked(const uint8_t *data, size_t len,
                                  bool hasPts, int64_t pts, int64_t dur,
                                  PendingEventBatch &batch)
    {
        if (!data || len == 0u)
            return S_OK;

        /* Stage entire Temporal Unit once in m_sliceBuf so every tile in every
         * frame of the TU addresses m_sliceBuf.Iova + tile.DataOffset directly. */
        if (!EnsureSliceBufLocked(len + 256u))
            return E_OUTOFMEMORY;
        uint8_t *bsCpu = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_sliceBuf.UserVa));
        memcpy(bsCpu, data, len);
        memset(bsCpu + len, 0, 64u);

        AVD_AV1_TU_ITER tu{};
        AvdAv1TuIterInit(&tu, bsCpu, len);

        for (;;) {
            AVD_AV1_PARSE_RESULT pr = AvdAv1ParseNextFrame(&m_av1, &tu, &m_av1Parsed);
            if (pr == AVD_AV1_PARSE_EOF)
                break;
            if (pr == AVD_AV1_PARSE_UNSUPPORTED)
                return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
            if (pr != AVD_AV1_PARSE_FRAME)
                return MF_E_INVALID_FORMAT;

            if (m_av1.HdrMeta.HasCll || m_av1.HdrMeta.HasMdcv)
                m_hdrMeta = m_av1.HdrMeta;

            if (m_av1Parsed.Pic.ShowExistingFrame) {
                int32_t slot = -1;
                if (AvdAv1CommitShowExistingFrame(&m_av1, &m_av1Parsed.Pic, &slot) &&
                    slot >= 0 && slot < static_cast<int32_t>(AVD_AV1_MAX_DPB_SLOTS) &&
                    m_av1SlotCache[slot].valid) {
                    const Vp9AltrefCache &c = m_av1SlotCache[slot];
                    UpdateGeometryAndCheckFormatChangeLocked(c.w, c.h, c.w, c.h, 0u, 0u,
                                                             c.is10Bit,
                                                             m_av1Parsed.HasVui ? &m_av1Parsed.Vui : nullptr);
                    EmitAv1VisibleFrameLocked(c.pixels.data(), c.pixels.data() + c.uvOff,
                                              c.stride, c.w, c.h, c.h,
                                              c.is10Bit, &m_av1Parsed.Pic.FilmGrain,
                                              hasPts, pts, dur);
                }
                for (uint32_t s = 0u; s < AVD_AV1_MAX_DPB_SLOTS; ++s) {
                    if (m_av1SlotCache[s].valid && !AvdAv1SlotIsReferenced(&m_av1, static_cast<int32_t>(s))) {
                        m_av1SlotCache[s].valid = false;
                        m_av1SlotCache[s].pixels.clear();
                        m_av1SlotCache[s].pixels.shrink_to_fit();
                    }
                }
                continue;
            }

            int32_t currSlot = AvdAv1PickFreeSlot(&m_av1);
            if (currSlot < 0 || currSlot >= static_cast<int32_t>(AVD_AV1_MAX_DPB_SLOTS))
                return E_FAIL;
            m_av1Parsed.Pic.CurrSlot = static_cast<uint8_t>(currSlot);

            const char *why = AvdAv1CheckFrame(&m_av1Parsed.Pic, m_av1Parsed.Tiles,
                                               m_av1Parsed.TileCount, len, &m_av1Frame);
            if (why)
                return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;

            AVD_AV1_PROGRAM_INFO pinfo{};
            pinfo.HwVersion = m_caps.HwVersion;
            pinfo.Frame = &m_av1Frame;

            bool anyValidRef = false;
            for (uint32_t i = 0u; i < AVD_AV1_REFS; ++i) {
                uint8_t rsurf = m_av1Frame.RefSurface[i];
                if (rsurf >= AVD_AV1_MAX_DPB_SLOTS || !m_av1.Dpb[rsurf].Pic.Valid)
                    continue;
                anyValidRef = true;
                if (AvdAv1CheckRef(&m_av1Frame, &m_av1.Dpb[rsurf].Pic) != nullptr)
                    return MF_E_UNSUPPORTED_BYTESTREAM_TYPE;
                pinfo.Ref[i] = &m_av1.Dpb[rsurf].Pic;
                for (uint32_t k = 0u; k < 4u; ++k)
                    pinfo.RefAddr[i].Comp[k] = m_av1.Dpb[rsurf].CompIova + m_av1.Dpb[rsurf].Comp.Offsets[k];
                pinfo.RefAddr[i].MotionField = m_av1.Dpb[rsurf].MotionFieldIova;
            }
            if (!m_av1Frame.Intra && !anyValidRef) {
                /* Skip unreferenceable inter frame cleanly after seek/flush until next keyframe. */
                continue;
            }

            AVD_AV1_FRAME_LAYOUT flay{};
            AVD_AV1_WORK_LAYOUT wlay{};
            HRESULT hr = EnsureAv1BuffersLocked(m_av1Frame, currSlot, &flay, &wlay);
            if (FAILED(hr))
                return hr;

            AVD_AV1_PICTURE *curPic = &m_av1.Dpb[currSlot].Pic;
            curPic->Valid = false;
            AvdAv1InitPicture(&m_av1Frame, pinfo.Ref, curPic);

            uint8_t *scCpu = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_scratchBuf.UserVa));
            uint8_t *cdfInCpu = scCpu + wlay.CdfIn;
            uint8_t *cdfOutCpu = scCpu + wlay.CdfOut;
            AvdAv1LoadCdfs(&m_av1Frame, pinfo.Ref, &curPic->Cdfs);
            memcpy(cdfInCpu, &curPic->Cdfs, sizeof(curPic->Cdfs));
            memcpy(cdfOutCpu, &curPic->Cdfs, sizeof(curPic->Cdfs));

            int prevSegRef = AvdAv1PrevSegmentRef(&m_av1Frame, pinfo.Ref);
            uint8_t *slotCpu = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(m_av1SlotBufs[currSlot].UserVa));
            uint8_t *segCpu = slotCpu + flay.SegMapOff;
            if (!m_av1Frame.Pic.SegEnabled || (!m_av1Frame.Pic.SegUpdateMap && prevSegRef < 0)) {
                memset(segCpu, 0, flay.SegMapSize);
            } else if (!m_av1Frame.Pic.SegUpdateMap) {
                uint8_t prSlot = m_av1Frame.RefSurface[prevSegRef];
                const uint8_t *prCpu = reinterpret_cast<const uint8_t *>(
                    static_cast<uintptr_t>(m_av1SlotBufs[prSlot].UserVa));
                uint32_t copySz = AvdAv1SegmentMapSize(m_av1Frame.CodedW, m_av1Frame.CodedH);
                if (copySz > flay.SegMapSize)
                    copySz = flay.SegMapSize;
                if (copySz > m_av1.Dpb[prSlot].SegMapSize)
                    copySz = m_av1.Dpb[prSlot].SegMapSize;
                memcpy(segCpu, prCpu + m_av1.Dpb[prSlot].SegMapOff, copySz);
            }

            pinfo.Cur = curPic;
            for (uint32_t k = 0u; k < 4u; ++k)
                pinfo.CurAddr.Comp[k] = m_av1.Dpb[currSlot].CompIova + m_av1.Dpb[currSlot].Comp.Offsets[k];
            pinfo.CurAddr.MotionField = m_av1.Dpb[currSlot].MotionFieldIova;
            pinfo.Bitstream = m_sliceBuf.Iova;
            pinfo.Y = m_linearOutBuf.Iova;
            pinfo.Uv = m_linearOutBuf.Iova + flay.YSize;
            pinfo.BytesPerLine = flay.YStride;
            pinfo.Seg = m_av1.Dpb[currSlot].SegMapIova;
            pinfo.PrevSeg = (prevSegRef >= 0)
                ? m_av1.Dpb[m_av1Frame.RefSurface[prevSegRef]].SegMapIova
                : (m_scratchBuf.Iova + wlay.NoPrevSeg);
            pinfo.Work = m_scratchBuf.Iova;
            pinfo.WorkLayout = &wlay;

            m_progWords.resize(APPLE_AVD_MAX_PROG_WORDS);
            uint32_t ppKicks = 1u;
            uint32_t progCount = AvdAv1BuildProgram(&pinfo, m_progWords.data(),
                                                    static_cast<uint32_t>(m_progWords.size()),
                                                    &ppKicks);
            if (progCount == 0u)
                return E_OUTOFMEMORY;

            hr = SubmitAvdProgramLocked(APPLE_AVD_CODEC_AV1, m_progWords.data(), progCount, ppKicks, batch);
            if (FAILED(hr))
                return hr;

            AvdAv1EndFrame(&m_av1, &m_av1Parsed.Pic, currSlot,
                           reinterpret_cast<const AVD_AV1_CDFS *>(cdfOutCpu));
            m_decodedFrames++;

            /* Evict cached pixels for slots no longer referenced by RefMap[0..7] BEFORE
             * budget accounting so replaced slots never falsely trip the 256 MiB cap. */
            for (uint32_t s = 0u; s < AVD_AV1_MAX_DPB_SLOTS; ++s) {
                if (m_av1SlotCache[s].valid && !AvdAv1SlotIsReferenced(&m_av1, static_cast<int32_t>(s))) {
                    m_av1SlotCache[s].valid = false;
                    m_av1SlotCache[s].pixels.clear();
                    m_av1SlotCache[s].pixels.shrink_to_fit();
                }
            }

            const uint8_t *linCpu =
                reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(m_linearOutBuf.UserVa));
            const uint8_t *yPtr = linCpu;
            const uint8_t *uvPtr = linCpu + flay.YSize;
            uint32_t dispW = m_av1Frame.UpscaledW;
            uint32_t dispH = m_av1Frame.CodedH;
            bool is10 = (m_av1Frame.BitDepth > 8u);

            /* Cache CLEAN (grain-free!) cropped linear pixels for showable_frame /
             * invisible altref slots within 256 MiB budget, exception-safe across COM ABI. */
            static constexpr size_t kMaxAv1CacheBytes = 256u * 1024u * 1024u;
            bool wantCache = (m_av1Parsed.Pic.RefreshFrameFlags != 0u) &&
                             (!m_av1Parsed.Pic.ShowFrame ||
                              (m_av1Parsed.Pic.ShowableFrame &&
                               static_cast<uint64_t>(dispW) * dispH <= 1920ULL * 1088ULL));
            if (wantCache) {
                Vp9AltrefCache &c = m_av1SlotCache[currSlot];
                uint32_t bpc = is10 ? 2u : 1u;
                uint32_t cacheStride = AvdAlignUpU32(((dispW + 1u) & ~1u) * bpc, 16u);
                uint32_t uvRows = (dispH + 1u) / 2u;
                size_t yBytes = static_cast<size_t>(cacheStride) * dispH;
                size_t needBytes = yBytes + static_cast<size_t>(cacheStride) * uvRows;

                size_t otherBytes = 0u;
                for (uint32_t s = 0u; s < AVD_AV1_MAX_DPB_SLOTS; ++s) {
                    if (static_cast<int32_t>(s) != currSlot && m_av1SlotCache[s].valid)
                        otherBytes += m_av1SlotCache[s].pixels.size();
                }

                if (needBytes <= kMaxAv1CacheBytes && otherBytes + needBytes <= kMaxAv1CacheBytes) {
                    try {
                        c.pixels.resize(needBytes);
                        CopyPlane8Or16(c.pixels.data(), cacheStride, yPtr, flay.YStride,
                                       dispW, dispH, dispW, dispH, is10, is10);
                        CopyPlane8Or16(c.pixels.data() + yBytes, cacheStride, uvPtr, flay.YStride,
                                       (dispW + 1u) & ~1u, uvRows, (dispW + 1u) & ~1u, uvRows, is10, is10);
                        c.w = dispW;
                        c.h = dispH;
                        c.stride = cacheStride;
                        c.is10Bit = is10;
                        c.uvOff = yBytes;
                        c.valid = true;
                    } catch (const std::bad_alloc &) {
                        c.valid = false;
                        c.pixels.clear();
                        c.pixels.shrink_to_fit();
                    }
                } else {
                    c.valid = false;
                    c.pixels.clear();
                    c.pixels.shrink_to_fit();
                }
            } else {
                m_av1SlotCache[currSlot].valid = false;
                m_av1SlotCache[currSlot].pixels.clear();
                m_av1SlotCache[currSlot].pixels.shrink_to_fit();
            }

            if (m_av1Parsed.Pic.ShowFrame) {
                UpdateGeometryAndCheckFormatChangeLocked(dispW, dispH, dispW, dispH,
                                                         0u, 0u, is10,
                                                         m_av1Parsed.HasVui ? &m_av1Parsed.Vui : nullptr);
                EmitAv1VisibleFrameLocked(yPtr, uvPtr, flay.YStride,
                                          dispW, dispH, flay.AlignedHeight,
                                          is10, &m_av1Parsed.Pic.FilmGrain,
                                          hasPts, pts, dur);
            }
        }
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
    TexturePoolState *m_texPool = nullptr;
    ID3D11Texture2D *m_stgTex = nullptr;
    uint32_t m_stgW = 0u;
    uint32_t m_stgH = 0u;
    DXGI_FORMAT m_stgFmt = DXGI_FORMAT_UNKNOWN;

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
    AVD_HEVC_FRAME_PREP m_hevcPrep{};

    AVD_VP9_CTX m_vp9{};
    AVD_VP9_SCRATCH_LAYOUT m_vp9Scratch{};
    bool m_vp9ScratchValid = false;

    AVD_AV1_CTX m_av1{};
    AVD_AV1_PARSED_FRAME m_av1Parsed{};
    AVD_AV1_FRAME m_av1Frame{};

    AVD_ALLOC_BUF_OUT m_sliceBuf{};
    AVD_ALLOC_BUF_OUT m_scratchBuf{};
    AVD_ALLOC_BUF_OUT m_linearOutBuf{};
    std::vector<AVD_ALLOC_BUF_OUT> m_slotBufs;
    AVD_ALLOC_BUF_OUT m_vp9SlotBufs[AVD_VP9_MAX_DPB_SLOTS]{};
    Vp9AltrefCache m_vp9SlotCache[AVD_VP9_MAX_DPB_SLOTS]{};
    AVD_ALLOC_BUF_OUT m_av1SlotBufs[AVD_AV1_MAX_DPB_SLOTS]{};
    Vp9AltrefCache m_av1SlotCache[AVD_AV1_MAX_DPB_SLOTS]{};
    std::vector<uint8_t> m_av1GrainBuf;

    IMFSample *m_slotSamples[kMaxDpbSlotSamples]{};
    bool m_slotHasPts[kMaxDpbSlotSamples]{};
    std::vector<uint8_t> m_slotDeferred[kMaxDpbSlotSamples];
    size_t m_slotDefUvOff[kMaxDpbSlotSamples]{};
    uint32_t m_slotDefStride[kMaxDpbSlotSamples]{};
    uint32_t m_slotDefW[kMaxDpbSlotSamples]{};
    uint32_t m_slotDefH[kMaxDpbSlotSamples]{};
    uint32_t m_slotDefAlignedH[kMaxDpbSlotSamples]{};
    bool m_slotDefSrc10Bit[kMaxDpbSlotSamples]{};

    bool m_bufsAllocated = false;
    uint32_t m_allocW = 0u;
    uint32_t m_allocH = 0u;
    uint32_t m_allocBitDepth = 0u;
    bool m_allocHevcTiles = false;

    bool m_inSubtypeIsLenPrefixed = false;
    uint8_t m_mpeg2NalLenSize = 0u;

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
    bool m_accepted10To8Fallback = false;
    bool m_haveSpsGeometry = false;

    uint32_t m_fpsNum = 30u;
    uint32_t m_fpsDen = 1u;
    uint32_t m_parNum = 1u;
    uint32_t m_parDen = 1u;
    uint32_t m_advFpsNum = 30u;
    uint32_t m_advFpsDen = 1u;
    uint32_t m_advParNum = 1u;
    uint32_t m_advParDen = 1u;
    bool m_inHasFps = false;
    bool m_inHasPar = false;
    AVD_VUI_INFO m_vui{};
    AVD_VUI_INFO m_advVui{};
    AVD_AV1_HDR_META m_hdrMeta{};
    AVD_AV1_HDR_META m_advHdrMeta{};

    bool m_needInputPending = false;
    bool m_haveOutputPending = false;
    bool m_draining = false;
    bool m_eos = false;
    bool m_shutdown = false;
    bool m_awaitingFormatReconfig = false;
    bool m_discontinuityPending = false;
    bool m_fatalError = false;
    uint32_t m_consecHwErrors = 0u;
    uint64_t m_inputFrames = 0u;
    uint64_t m_outputFrames = 0u;
    uint64_t m_decodedFrames = 0u;

    std::vector<AVD_H264_SLICE_INPUT> m_h264Slices;
    std::vector<AVD_HEVC_SLICE_INPUT> m_hevcSlices;
    std::vector<uint32_t> m_progWords;
    std::vector<uint8_t> m_submitScratch;
    std::deque<OutputItem> m_outQueue;
    std::deque<DeferredMarker> m_deferredMarkers;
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
                                  const MFT_REGISTER_TYPE_INFO *inTypes, UINT32 inCount,
                                  bool supportP010, const wchar_t *dllPath)
{
    HRESULT hr = RegisterComClsid(clsid, name, dllPath);
    if (FAILED(hr))
        return hr;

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
                     inCount, const_cast<MFT_REGISTER_TYPE_INFO *>(inTypes),
                     outCount, outTypes, attrs);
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
    else if (IsEqualCLSID(rclsid, CLSID_AuroraAvdVp9Dec))
        codec = APPLE_AVD_CODEC_VP9;
    else if (IsEqualCLSID(rclsid, CLSID_AuroraAvdAv1Dec))
        codec = APPLE_AVD_CODEC_AV1;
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

    static const MFT_REGISTER_TYPE_INFO kH264InTypes[3] = {
        { MFMediaType_Video, MFVideoFormat_H264 },
        { MFMediaType_Video, AURORA_MFVideoFormat_H264_ES },
        { MFMediaType_Video, AURORA_MFVideoFormat_AVC1 },
    };
    static const MFT_REGISTER_TYPE_INFO kHevcInTypes[3] = {
        { MFMediaType_Video, AURORA_MFVideoFormat_HEVC },
        { MFMediaType_Video, AURORA_MFVideoFormat_HEVC_ES },
        { MFMediaType_Video, AURORA_MFVideoFormat_HVC1 },
    };
    static const MFT_REGISTER_TYPE_INFO kVp9InTypes[1] = {
        { MFMediaType_Video, AURORA_MFVideoFormat_VP90 },
    };
    static const MFT_REGISTER_TYPE_INFO kAv1InTypes[1] = {
        { MFMediaType_Video, AURORA_MFVideoFormat_AV1 },
    };

    HRESULT hr = RegisterOneDecoder(CLSID_AuroraAvdH264Dec,
                                    L"Apple Silicon Hardware H.264 Decoder",
                                    L"AuroraAppleAvdH264",
                                    kH264InTypes, 3, false, dllPath);
    if (FAILED(hr))
        return hr;

    hr = RegisterOneDecoder(CLSID_AuroraAvdHevcDec,
                            L"Apple Silicon Hardware HEVC Decoder",
                            L"AuroraAppleAvdHevc",
                            kHevcInTypes, 3, true, dllPath);
    if (FAILED(hr))
        return hr;

    hr = RegisterOneDecoder(CLSID_AuroraAvdVp9Dec,
                            L"Apple Silicon Hardware VP9 Decoder",
                            L"AuroraAppleAvdVp9",
                            kVp9InTypes, 1, true, dllPath);
    if (FAILED(hr))
        return hr;

    hr = RegisterOneDecoder(CLSID_AuroraAvdAv1Dec,
                            L"Apple Silicon Hardware AV1 Decoder",
                            L"AuroraAppleAvdAv1",
                            kAv1InTypes, 1, true, dllPath);
    return hr;
}

extern "C" HRESULT WINAPI DllUnregisterServer()
{
    MFTUnregister(CLSID_AuroraAvdH264Dec);
    MFTUnregister(CLSID_AuroraAvdHevcDec);
    MFTUnregister(CLSID_AuroraAvdVp9Dec);
    MFTUnregister(CLSID_AuroraAvdAv1Dec);
    UnregisterComClsid(CLSID_AuroraAvdH264Dec);
    UnregisterComClsid(CLSID_AuroraAvdHevcDec);
    UnregisterComClsid(CLSID_AuroraAvdVp9Dec);
    UnregisterComClsid(CLSID_AuroraAvdAv1Dec);
    return S_OK;
}
