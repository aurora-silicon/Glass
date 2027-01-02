/* SPDX-License-Identifier: MIT */
/*
 * mft-decode-test.cpp - Live Windows ARM64 E2E test for AuroraVideoDecMft.dll
 * (AppleAvd Media Foundation Hardware H.264 & HEVC Decoder MFT).
 *
 * Exercises:
 *   1. MFTEnumEx / MFTEnum2 hardware decoder discovery for both H.264 & HEVC CLSIDs
 *   2. H.264 128x128 proven IDR vector (CPU NV12) vs FFmpeg reference pixels + CRC32 + PSNR
 *   3. H.264 5-frame High CABAC I/P/B/B/P GOP (CPU NV12 + reorder + drain + flush)
 *   4. H.264 D3D11/DXGI surface output path (MFT_MESSAGE_SET_D3D_MANAGER -> ID3D11Texture2D NV12)
 *   5. HEVC 4-frame Main 8-bit I/P/B/B GOP (CPU NV12 + reorder + drain)
 *   6. HEVC D3D11/DXGI surface output path + IMFShutdown + DllCanUnloadNow refcount hygiene
 *
 * Usage:
 *   mft-decode-test.exe [--dll PATH] [--report PATH] [--require-enum] [--no-d3d11]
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

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../AppleAvdIoctl.h"
#include "../tools/avd-test-vec.h"
#include "mft-test-vecs.h"

/* CLSIDs matching AuroraVideoDecMft.cpp and AppleAvd.inx */
static const CLSID kClsidH264Dec = {
    0xa5d81420, 0x4832, 0x4634, { 0x80, 0x01, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41 }
};
static const CLSID kClsidHevcDec = {
    0xa5d81420, 0x4845, 0x5643, { 0x80, 0x02, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41 }
};
static const CLSID kClsidVp9Dec = {
    0xa5d81420, 0x5650, 0x3930, { 0x80, 0x03, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41 }
};
static const CLSID kClsidAv1Dec = {
    0xa5d81420, 0x4156, 0x3031, { 0x80, 0x04, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41 }
};
static const GUID kSubHevc = {
    0x43564548, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};
static const GUID kAttrD3d11Aware = {
    0x206b4fc8, 0xfcf9, 0x4c51, { 0xaf, 0xe3, 0x97, 0x64, 0x36, 0x9e, 0x33, 0xa0 }
};
static const GUID kAttrAdapterLuid = {
    0x1d39518c, 0xe220, 0x4da8, { 0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1 }
};

struct FrameMetrics {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t byteSize = 0;
    uint32_t crc32 = 0;
    uint32_t expectedCrc32 = 0;
    uint32_t diffBytes = 0;
    uint32_t maxAbsDiff = 0;
    double psnrDb = 0.0;
    bool exactMatch = false;
    bool d3d11Surface = false;
};

struct CaseResult {
    std::string name;
    std::string status; /* "PASS", "FAIL", "SKIP" */
    std::string detail;
    std::vector<FrameMetrics> frames;
};

static HMODULE g_dll = nullptr;
static std::vector<CaseResult> g_results;
static int g_failures = 0;

static uint32_t CalcCrc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b)
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xedb88320u) : (crc >> 1);
    }
    return ~crc;
}

static FrameMetrics CompareNv12(const uint8_t *got, size_t gotLen,
                                const uint8_t *ref, size_t refLen,
                                uint32_t w, uint32_t h, uint32_t expCrc, bool isD3d11)
{
    FrameMetrics m{};
    m.width = w;
    m.height = h;
    m.byteSize = static_cast<uint32_t>(gotLen);
    m.crc32 = CalcCrc32(got, gotLen);
    m.expectedCrc32 = expCrc ? expCrc : CalcCrc32(ref, refLen);
    m.d3d11Surface = isD3d11;

    size_t n = (gotLen < refLen) ? gotLen : refLen;
    double mseSum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        int d = static_cast<int>(got[i]) - static_cast<int>(ref[i]);
        uint32_t ad = static_cast<uint32_t>(d < 0 ? -d : d);
        if (ad != 0u) {
            m.diffBytes++;
            if (ad > m.maxAbsDiff)
                m.maxAbsDiff = ad;
            mseSum += static_cast<double>(ad) * static_cast<double>(ad);
        }
    }
    if (gotLen != refLen) {
        size_t extra = (gotLen > refLen) ? (gotLen - refLen) : (refLen - gotLen);
        m.diffBytes += static_cast<uint32_t>(extra);
        m.maxAbsDiff = 255u;
        mseSum += static_cast<double>(extra) * 255.0 * 255.0;
        n = (gotLen > refLen) ? gotLen : refLen;
    }

    m.exactMatch = (m.diffBytes == 0u && gotLen == refLen);
    if (m.exactMatch) {
        m.psnrDb = 999.0; /* represents +inf in JSON */
    } else if (n > 0u && mseSum > 0.0) {
        double mse = mseSum / static_cast<double>(n);
        m.psnrDb = 10.0 * std::log10((255.0 * 255.0) / mse);
    }
    return m;
}

static bool ProbeAvdCaps(AVD_CAPS_OUT *caps)
{
    memset(caps, 0, sizeof(*caps));
    HANDLE h = CreateFileA(APPLE_AVD_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD br = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_AVD_GET_CAPS, nullptr, 0,
                              caps, sizeof(*caps), &br, nullptr);
    CloseHandle(h);
    return ok != FALSE;
}

static HRESULT CreateMftInstance(REFCLSID clsid, IMFTransform **ppMft)
{
    *ppMft = nullptr;
    IClassFactory *cf = nullptr;
    HRESULT hr = E_FAIL;
    if (g_dll) {
        using FnGetClassObj = HRESULT(WINAPI *)(REFCLSID, REFIID, LPVOID *);
        auto fn = reinterpret_cast<FnGetClassObj>(
            reinterpret_cast<void *>(GetProcAddress(g_dll, "DllGetClassObject")));
        if (!fn)
            return E_FAIL;
        hr = fn(clsid, IID_IClassFactory, reinterpret_cast<void **>(&cf));
    } else {
        hr = CoGetClassObject(clsid, CLSCTX_INPROC_SERVER, nullptr,
                              IID_IClassFactory, reinterpret_cast<void **>(&cf));
    }
    if (FAILED(hr) || !cf)
        return FAILED(hr) ? hr : E_FAIL;
    hr = cf->CreateInstance(nullptr, IID_IMFTransform, reinterpret_cast<void **>(ppMft));
    cf->Release();
    return hr;
}

static bool ReadBackD3D11Nv12(IMFSample *sample, ID3D11Device *dev,
                              uint32_t expectedW, uint32_t expectedH,
                              std::vector<uint8_t> *outNv12, std::string *err)
{
    IMFMediaBuffer *buf = nullptr;
    HRESULT hr = sample->GetBufferByIndex(0, &buf);
    if (FAILED(hr) || !buf) {
        *err = "sample->GetBufferByIndex failed";
        return false;
    }

    IMFDXGIBuffer *dxgiBuf = nullptr;
    hr = buf->QueryInterface(IID_IMFDXGIBuffer, reinterpret_cast<void **>(&dxgiBuf));
    buf->Release();
    if (FAILED(hr) || !dxgiBuf) {
        *err = "output buffer does not expose IMFDXGIBuffer";
        return false;
    }

    ID3D11Texture2D *tex = nullptr;
    hr = dxgiBuf->GetResource(IID_ID3D11Texture2D, reinterpret_cast<void **>(&tex));
    dxgiBuf->Release();
    if (FAILED(hr) || !tex) {
        *err = "IMFDXGIBuffer::GetResource(ID3D11Texture2D) failed";
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12 || desc.Width != expectedW || desc.Height != expectedH) {
        char msg[160];
        snprintf(msg, sizeof(msg), "unexpected D3D11 texture fmt=%u size=%ux%u (want NV12 %ux%u)",
                 static_cast<unsigned>(desc.Format), desc.Width, desc.Height, expectedW, expectedH);
        *err = msg;
        tex->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC stgDesc = desc;
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.BindFlags = 0;
    stgDesc.MiscFlags = 0;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D *stg = nullptr;
    hr = dev->CreateTexture2D(&stgDesc, nullptr, &stg);
    if (FAILED(hr) || !stg) {
        *err = "CreateTexture2D(staging readback) failed";
        tex->Release();
        return false;
    }

    ID3D11DeviceContext *ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    ctx->CopyResource(stg, tex);
    tex->Release();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = ctx->Map(stg, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
        ctx->Release();
        stg->Release();
        *err = "staging Map(READ) failed";
        return false;
    }

    outNv12->resize(static_cast<size_t>(expectedW) * expectedH * 3u / 2u);
    const uint8_t *srcY = static_cast<const uint8_t *>(mapped.pData);
    for (uint32_t y = 0; y < expectedH; ++y)
        memcpy(outNv12->data() + static_cast<size_t>(y) * expectedW,
               srcY + static_cast<size_t>(y) * mapped.RowPitch, expectedW);
    const uint8_t *srcUV = srcY + static_cast<size_t>(expectedH) * mapped.RowPitch;
    uint8_t *dstUV = outNv12->data() + static_cast<size_t>(expectedW) * expectedH;
    for (uint32_t y = 0; y < expectedH / 2u; ++y)
        memcpy(dstUV + static_cast<size_t>(y) * expectedW,
               srcUV + static_cast<size_t>(y) * mapped.RowPitch, expectedW);

    ctx->Unmap(stg, 0);
    ctx->Release();
    stg->Release();
    return true;
}

static bool ReadBackCpuNv12(IMFSample *sample, std::vector<uint8_t> *outNv12, std::string *err)
{
    IMFMediaBuffer *buf = nullptr;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buf);
    if (FAILED(hr) || !buf) {
        *err = "ConvertToContiguousBuffer failed";
        return false;
    }
    BYTE *p = nullptr;
    DWORD len = 0;
    hr = buf->Lock(&p, nullptr, &len);
    if (FAILED(hr) || !p) {
        buf->Release();
        *err = "IMFMediaBuffer::Lock failed";
        return false;
    }
    outNv12->assign(p, p + len);
    buf->Unlock();
    buf->Release();
    return true;
}

struct DecodedOutput {
    std::vector<uint8_t> nv12;
    bool d3d11 = false;
    LONGLONG pts = 0;
};

static bool RunDecodeSequence(REFCLSID clsid, const GUID &inSubtype,
                              uint32_t width, uint32_t height,
                              const std::vector<std::vector<uint8_t>> &accessUnits,
                              IMFDXGIDeviceManager *dxgiMgr, ID3D11Device *d3dDev,
                              bool doPostFlushIdrTest,
                              std::vector<DecodedOutput> *outFrames,
                              std::string *err)
{
    outFrames->clear();
    IMFTransform *mft = nullptr;
    HRESULT hr = CreateMftInstance(clsid, &mft);
    if (FAILED(hr) || !mft) {
        char msg[128];
        snprintf(msg, sizeof(msg), "CreateMftInstance failed hr=0x%08lx",
                 static_cast<unsigned long>(hr));
        *err = msg;
        return false;
    }

    IMFMediaEventGenerator *gen = nullptr;
    IMFShutdown *shut = nullptr;
    IMFAttributes *attrs = nullptr;
    IMFMediaType *inType = nullptr;
    IMFMediaType *outType = nullptr;

    auto cleanup = [&]() {
        if (dxgiMgr && mft)
            (void)mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
        if (shut) {
            (void)shut->Shutdown();
            MFSHUTDOWN_STATUS st = MFSHUTDOWN_INITIATED;
            (void)shut->GetShutdownStatus(&st);
            shut->Release();
        }
        if (outType) outType->Release();
        if (inType) inType->Release();
        if (attrs) attrs->Release();
        if (gen) gen->Release();
        if (mft) mft->Release();
    };

    hr = mft->GetAttributes(&attrs);
    if (FAILED(hr) || !attrs) {
        *err = "GetAttributes failed";
        cleanup();
        return false;
    }
    UINT32 isAsync = 0, isD3d11 = 0;
    if (FAILED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) || !isAsync) {
        *err = "MF_TRANSFORM_ASYNC != TRUE";
        cleanup();
        return false;
    }
    if (FAILED(attrs->GetUINT32(kAttrD3d11Aware, &isD3d11)) || !isD3d11) {
        *err = "MF_SA_D3D11_AWARE != TRUE";
        cleanup();
        return false;
    }
    attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);

    if (FAILED(mft->QueryInterface(IID_IMFMediaEventGenerator, reinterpret_cast<void **>(&gen))) ||
        FAILED(mft->QueryInterface(IID_IMFShutdown, reinterpret_cast<void **>(&shut)))) {
        *err = "QI IMFMediaEventGenerator/IMFShutdown failed";
        cleanup();
        return false;
    }

    if (dxgiMgr) {
        hr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                 reinterpret_cast<ULONG_PTR>(dxgiMgr));
        if (FAILED(hr)) {
            char msg[128];
            snprintf(msg, sizeof(msg), "MFT_MESSAGE_SET_D3D_MANAGER failed hr=0x%08lx",
                     static_cast<unsigned long>(hr));
            *err = msg;
            cleanup();
            return false;
        }
    }

    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, inSubtype);
    MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(inType, MF_MT_FRAME_RATE, 30, 1);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = mft->SetInputType(0, inType, 0);
    if (FAILED(hr)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "SetInputType failed hr=0x%08lx", static_cast<unsigned long>(hr));
        *err = msg;
        cleanup();
        return false;
    }

    hr = mft->GetOutputAvailableType(0, 0, &outType);
    if (FAILED(hr) || !outType) {
        char msg[128];
        snprintf(msg, sizeof(msg), "GetOutputAvailableType failed hr=0x%08lx",
                 static_cast<unsigned long>(hr));
        *err = msg;
        cleanup();
        return false;
    }
    hr = mft->SetOutputType(0, outType, 0);
    if (FAILED(hr)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "SetOutputType failed hr=0x%08lx", static_cast<unsigned long>(hr));
        *err = msg;
        cleanup();
        return false;
    }

    hr = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (SUCCEEDED(hr))
        hr = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "BEGIN/START_OF_STREAM failed hr=0x%08lx",
                 static_cast<unsigned long>(hr));
        *err = msg;
        cleanup();
        return false;
    }

    auto feedAndDrain = [&](const std::vector<std::vector<uint8_t>> &aus,
                            std::vector<DecodedOutput> *dest) -> bool {
        size_t sent = 0;
        bool drainSent = false;
        bool drainDone = false;
        int guard = 0;

        while (!drainDone && guard++ < 512) {
            IMFMediaEvent *ev = nullptr;
            hr = gen->GetEvent(0, &ev);
            if (FAILED(hr) || !ev) {
                char msg[128];
                snprintf(msg, sizeof(msg), "GetEvent failed hr=0x%08lx",
                         static_cast<unsigned long>(hr));
                *err = msg;
                return false;
            }
            MediaEventType met = MEUnknown;
            HRESULT evStatus = S_OK;
            ev->GetType(&met);
            ev->GetStatus(&evStatus);
            ev->Release();

            if (met == MEError || FAILED(evStatus)) {
                char msg[128];
                snprintf(msg, sizeof(msg), "MEError / event failure status=0x%08lx",
                         static_cast<unsigned long>(evStatus));
                *err = msg;
                return false;
            }
            if (met == METransformNeedInput) {
                if (sent < aus.size()) {
                    const auto &au = aus[sent];
                    IMFSample *inSamp = nullptr;
                    IMFMediaBuffer *inBuf = nullptr;
                    MFCreateSample(&inSamp);
                    MFCreateMemoryBuffer(static_cast<DWORD>(au.size()), &inBuf);
                    BYTE *dst = nullptr;
                    inBuf->Lock(&dst, nullptr, nullptr);
                    memcpy(dst, au.data(), au.size());
                    inBuf->Unlock();
                    inBuf->SetCurrentLength(static_cast<DWORD>(au.size()));
                    inSamp->AddBuffer(inBuf);
                    inBuf->Release();
                    inSamp->SetSampleTime(static_cast<LONGLONG>(sent) * 333333LL);
                    inSamp->SetSampleDuration(333333LL);

                    hr = mft->ProcessInput(0, inSamp, 0);
                    inSamp->Release();
                    if (FAILED(hr)) {
                        char msg[128];
                        snprintf(msg, sizeof(msg), "ProcessInput(au=%zu) failed hr=0x%08lx",
                                 sent, static_cast<unsigned long>(hr));
                        *err = msg;
                        return false;
                    }
                    sent++;
                } else if (!drainSent) {
                    drainSent = true;
                    hr = mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
                    if (FAILED(hr)) {
                        char msg[128];
                        snprintf(msg, sizeof(msg), "COMMAND_DRAIN failed hr=0x%08lx",
                                 static_cast<unsigned long>(hr));
                        *err = msg;
                        return false;
                    }
                }
            } else if (met == METransformHaveOutput) {
                MFT_OUTPUT_DATA_BUFFER odb{};
                DWORD status = 0;
                hr = mft->ProcessOutput(0, 1, &odb, &status);
                if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                    IMFMediaType *newOut = nullptr;
                    if (FAILED(mft->GetOutputAvailableType(0, 0, &newOut)) ||
                        FAILED(mft->SetOutputType(0, newOut, 0))) {
                        if (newOut) newOut->Release();
                        *err = "stream change renegotiation failed";
                        return false;
                    }
                    newOut->Release();
                    continue;
                }
                if (FAILED(hr) || !odb.pSample) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "ProcessOutput failed hr=0x%08lx",
                             static_cast<unsigned long>(hr));
                    *err = msg;
                    return false;
                }

                DecodedOutput item{};
                odb.pSample->GetSampleTime(&item.pts);
                bool okRead = false;
                if (dxgiMgr && d3dDev) {
                    item.d3d11 = true;
                    okRead = ReadBackD3D11Nv12(odb.pSample, d3dDev, width, height, &item.nv12, err);
                } else {
                    okRead = ReadBackCpuNv12(odb.pSample, &item.nv12, err);
                }
                odb.pSample->Release();
                if (!okRead)
                    return false;
                dest->push_back(std::move(item));
            } else if (met == METransformDrainComplete) {
                drainDone = true;
            }
        }

        if (!drainDone) {
            *err = "event loop hit iteration guard before METransformDrainComplete";
            return false;
        }
        return true;
    };

    if (!feedAndDrain(accessUnits, outFrames)) {
        cleanup();
        return false;
    }

    if (doPostFlushIdrTest && !accessUnits.empty()) {
        hr = mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        if (SUCCEEDED(hr))
            hr = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        if (FAILED(hr)) {
            *err = "post-flush START_OF_STREAM failed";
            cleanup();
            return false;
        }
        std::vector<std::vector<uint8_t>> oneAu = { accessUnits[0] };
        std::vector<DecodedOutput> postFlush;
        if (!feedAndDrain(oneAu, &postFlush) || postFlush.size() != 1u) {
            if (err->empty())
                *err = "post-flush IDR decode returned wrong frame count";
            cleanup();
            return false;
        }
    }

    cleanup();
    return true;
}

static void TestMftEnumeration(bool requireEnum, bool hasAv1Cap)
{
    CaseResult r{};
    r.name = "mft_enum_hardware_decoders";

    bool foundH264Ex = false, foundHevcEx = false, foundVp9Ex = false, foundAv1Ex = false;
    IMFActivate **acts = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                           MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT,
                           nullptr, nullptr, &acts, &count);
    if (SUCCEEDED(hr) && acts) {
        for (UINT32 i = 0; i < count; ++i) {
            CLSID id{};
            if (SUCCEEDED(acts[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &id))) {
                if (IsEqualCLSID(id, kClsidH264Dec)) foundH264Ex = true;
                if (IsEqualCLSID(id, kClsidHevcDec)) foundHevcEx = true;
                if (IsEqualCLSID(id, kClsidVp9Dec)) foundVp9Ex = true;
                if (IsEqualCLSID(id, kClsidAv1Dec)) foundAv1Ex = true;
            }
            acts[i]->Release();
        }
        CoTaskMemFree(acts);
    }

    /* Also exercise per-adapter MFTEnum2 (Chromium / Edge query path). */
    bool foundH264Adapter = false, foundHevcAdapter = false, foundVp9Adapter = false, foundAv1Adapter = false;
    using FnEnum2 = HRESULT(WINAPI *)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO *,
                                      const MFT_REGISTER_TYPE_INFO *, IMFAttributes *,
                                      IMFActivate ***, UINT32 *);
    auto fnEnum2 = reinterpret_cast<FnEnum2>(
        reinterpret_cast<void *>(GetProcAddress(GetModuleHandleA("mfplat.dll"), "MFTEnum2")));
    IDXGIFactory1 *fac = nullptr;
    if (fnEnum2 && SUCCEEDED(CreateDXGIFactory1(IID_IDXGIFactory1, reinterpret_cast<void **>(&fac)))) {
        for (UINT idx = 0;; ++idx) {
            IDXGIAdapter1 *ad = nullptr;
            if (fac->EnumAdapters1(idx, &ad) == DXGI_ERROR_NOT_FOUND)
                break;
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(ad->GetDesc1(&desc))) {
                IMFAttributes *a = nullptr;
                if (SUCCEEDED(MFCreateAttributes(&a, 1))) {
                    UINT64 luid = (static_cast<UINT64>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
                                  static_cast<uint32_t>(desc.AdapterLuid.LowPart);
                    a->SetUINT64(kAttrAdapterLuid, luid);
                    IMFActivate **a2 = nullptr;
                    UINT32 c2 = 0;
                    if (SUCCEEDED(fnEnum2(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_HARDWARE,
                                          nullptr, nullptr, a, &a2, &c2)) && a2) {
                        for (UINT32 j = 0; j < c2; ++j) {
                            CLSID id{};
                            if (SUCCEEDED(a2[j]->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &id))) {
                                if (IsEqualCLSID(id, kClsidH264Dec)) foundH264Adapter = true;
                                if (IsEqualCLSID(id, kClsidHevcDec)) foundHevcAdapter = true;
                                if (IsEqualCLSID(id, kClsidVp9Dec)) foundVp9Adapter = true;
                                if (IsEqualCLSID(id, kClsidAv1Dec)) foundAv1Adapter = true;
                            }
                            a2[j]->Release();
                        }
                        CoTaskMemFree(a2);
                    }
                    a->Release();
                }
            }
            ad->Release();
        }
        fac->Release();
    }

    char detail[256];
    snprintf(detail, sizeof(detail),
             "MFTEnumEx(H264=%d,HEVC=%d,VP9=%d,AV1=%d) MFTEnum2(H264=%d,HEVC=%d,VP9=%d,AV1=%d) total_enum=%u",
             foundH264Ex ? 1 : 0, foundHevcEx ? 1 : 0, foundVp9Ex ? 1 : 0, foundAv1Ex ? 1 : 0,
             foundH264Adapter ? 1 : 0, foundHevcAdapter ? 1 : 0, foundVp9Adapter ? 1 : 0, foundAv1Adapter ? 1 : 0,
             count);
    r.detail = detail;

    bool av1Ok = !hasAv1Cap || (foundAv1Ex && count >= 4u);
    if (foundH264Ex && foundHevcEx && foundVp9Ex && av1Ok) {
        r.status = "PASS";
    } else if (!requireEnum) {
        r.status = "SKIP";
        r.detail += " (unregistered --dll mode)";
    } else {
        r.status = "FAIL";
        g_failures++;
    }
    printf("[%s] %s: %s\n", r.status.c_str(), r.name.c_str(), r.detail.c_str());
    g_results.push_back(std::move(r));
}

static std::vector<uint8_t> BuildProvenIdrAu()
{
    std::vector<uint8_t> au;
    const uint8_t sc[4] = { 0, 0, 0, 1 };
    au.insert(au.end(), sc, sc + 4);
    au.insert(au.end(), g_AvdVecIdrSps, g_AvdVecIdrSps + sizeof(g_AvdVecIdrSps));
    au.insert(au.end(), sc, sc + 4);
    au.insert(au.end(), g_AvdVecIdrPps, g_AvdVecIdrPps + sizeof(g_AvdVecIdrPps));
    au.insert(au.end(), sc, sc + 4);
    au.insert(au.end(), g_AvdVecH264Idr, g_AvdVecH264Idr + sizeof(g_AvdVecH264Idr));
    return au;
}

static std::string FormatAvdDiagTail()
{
    AVD_CAPS_OUT c{};
    if (!ProbeAvdCaps(&c))
        return "";
    char buf[192];
    snprintf(buf, sizeof(buf),
             " [avd decoded=%llu errs=%llu resets=%llu last_err=0x%x dart=0x%x fault=0x%llx]",
             static_cast<unsigned long long>(c.FramesDecoded),
             static_cast<unsigned long long>(c.FrameErrors),
             static_cast<unsigned long long>(c.Resets),
             c.LastError, c.LastDartError,
             static_cast<unsigned long long>(c.LastDartFaultAddr));
    return std::string(buf);
}

static void TestH264Idr(bool useD3d11, IMFDXGIDeviceManager *mgr, ID3D11Device *dev)
{
    CaseResult r{};
    r.name = useD3d11 ? "h264_idr_128x128_d3d11" : "h264_idr_128x128_cpu";

    std::vector<std::vector<uint8_t>> aus = { BuildProvenIdrAu() };
    std::vector<DecodedOutput> out;
    std::string err;
    bool ok = RunDecodeSequence(kClsidH264Dec, MFVideoFormat_H264,
                                AVD_VEC_WIDTH, AVD_VEC_HEIGHT, aus,
                                useD3d11 ? mgr : nullptr, useD3d11 ? dev : nullptr,
                                false, &out, &err);
    if (!ok || out.size() != 1u) {
        r.status = "FAIL";
        r.detail = (ok ? "expected 1 output frame" : err) + FormatAvdDiagTail();
        g_failures++;
    } else {
        FrameMetrics fm = CompareNv12(out[0].nv12.data(), out[0].nv12.size(),
                                      g_AvdVecRefNv12, sizeof(g_AvdVecRefNv12),
                                      AVD_VEC_WIDTH, AVD_VEC_HEIGHT, 0u, out[0].d3d11);
        r.frames.push_back(fm);
        bool pass = fm.exactMatch || fm.psnrDb >= 45.0;
        r.status = pass ? "PASS" : "FAIL";
        if (!pass)
            g_failures++;
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "bytes=%u crc=0x%08x ref_crc=0x%08x diff=%u max_diff=%u psnr=%.2fdB d3d11=%d",
                 fm.byteSize, fm.crc32, fm.expectedCrc32, fm.diffBytes, fm.maxAbsDiff,
                 fm.psnrDb, fm.d3d11Surface ? 1 : 0);
        r.detail = msg;
    }
    printf("[%s] %s: %s\n", r.status.c_str(), r.name.c_str(), r.detail.c_str());
    g_results.push_back(std::move(r));
}

static void TestH264Gop()
{
    CaseResult r{};
    r.name = "h264_gop_5frames_ipbbp_cpu";

    std::vector<std::vector<uint8_t>> aus;
    for (uint32_t i = 0; i < MFT_VEC_H264_GOP_FRAMES; ++i) {
        const uint8_t *p = g_MftVecH264GopEs + g_MftVecH264GopAuOff[i];
        aus.emplace_back(p, p + g_MftVecH264GopAuLen[i]);
    }

    std::vector<DecodedOutput> out;
    std::string err;
    bool ok = RunDecodeSequence(kClsidH264Dec, MFVideoFormat_H264,
                                MFT_VEC_H264_GOP_W, MFT_VEC_H264_GOP_H, aus,
                                nullptr, nullptr, true, &out, &err);
    if (!ok || out.size() != MFT_VEC_H264_GOP_FRAMES) {
        r.status = "FAIL";
        char msg[192];
        snprintf(msg, sizeof(msg), "got %zu frames (want %u): %s",
                 out.size(), MFT_VEC_H264_GOP_FRAMES, err.c_str());
        r.detail = std::string(msg) + FormatAvdDiagTail();
        g_failures++;
    } else {
        const uint8_t *refBase = reinterpret_cast<const uint8_t *>(g_MftVecH264GopRefNv12U64);
        const size_t frameBytes = static_cast<size_t>(MFT_VEC_H264_GOP_W) * MFT_VEC_H264_GOP_H * 3u / 2u;
        bool allPass = true;
        uint32_t exactCount = 0;
        double minPsnr = 999.0;
        for (uint32_t i = 0; i < MFT_VEC_H264_GOP_FRAMES; ++i) {
            FrameMetrics fm = CompareNv12(out[i].nv12.data(), out[i].nv12.size(),
                                          refBase + i * frameBytes, frameBytes,
                                          MFT_VEC_H264_GOP_W, MFT_VEC_H264_GOP_H,
                                          g_MftVecH264GopCrc32[i], false);
            r.frames.push_back(fm);
            if (fm.exactMatch) exactCount++;
            if (fm.psnrDb < minPsnr) minPsnr = fm.psnrDb;
            if (!fm.exactMatch && fm.psnrDb < 45.0)
                allPass = false;
        }
        r.status = allPass ? "PASS" : "FAIL";
        if (!allPass) g_failures++;
        char msg[160];
        snprintf(msg, sizeof(msg), "frames=%zu exact=%u/%u min_psnr=%.2fdB flush_ok=1",
                 out.size(), exactCount, MFT_VEC_H264_GOP_FRAMES, minPsnr);
        r.detail = msg;
    }
    printf("[%s] %s: %s\n", r.status.c_str(), r.name.c_str(), r.detail.c_str());
    g_results.push_back(std::move(r));
}

static void TestHevcGop(bool useD3d11, IMFDXGIDeviceManager *mgr, ID3D11Device *dev)
{
    CaseResult r{};
    r.name = useD3d11 ? "hevc_gop_d3d11" : "hevc_gop_4frames_ipbb_cpu";

    uint32_t wantFrames = useD3d11 ? 1u : MFT_VEC_HEVC_GOP_FRAMES;
    std::vector<std::vector<uint8_t>> aus;
    for (uint32_t i = 0; i < wantFrames; ++i) {
        const uint8_t *p = g_MftVecHevcGopEs + g_MftVecHevcGopAuOff[i];
        aus.emplace_back(p, p + g_MftVecHevcGopAuLen[i]);
    }

    std::vector<DecodedOutput> out;
    std::string err;
    bool ok = RunDecodeSequence(kClsidHevcDec, kSubHevc,
                                MFT_VEC_HEVC_GOP_W, MFT_VEC_HEVC_GOP_H, aus,
                                useD3d11 ? mgr : nullptr, useD3d11 ? dev : nullptr,
                                false, &out, &err);
    if (!ok || out.size() != wantFrames) {
        r.status = "FAIL";
        char msg[192];
        snprintf(msg, sizeof(msg), "got %zu frames (want %u): %s",
                 out.size(), wantFrames, err.c_str());
        r.detail = std::string(msg) + FormatAvdDiagTail();
        g_failures++;
    } else {
        const uint8_t *refBase = reinterpret_cast<const uint8_t *>(g_MftVecHevcGopRefNv12U64);
        const size_t frameBytes = static_cast<size_t>(MFT_VEC_HEVC_GOP_W) * MFT_VEC_HEVC_GOP_H * 3u / 2u;
        bool allPass = true;
        uint32_t exactCount = 0;
        double minPsnr = 999.0;
        for (uint32_t i = 0; i < wantFrames; ++i) {
            FrameMetrics fm = CompareNv12(out[i].nv12.data(), out[i].nv12.size(),
                                          refBase + i * frameBytes, frameBytes,
                                          MFT_VEC_HEVC_GOP_W, MFT_VEC_HEVC_GOP_H,
                                          g_MftVecHevcGopCrc32[i], out[i].d3d11);
            r.frames.push_back(fm);
            if (fm.exactMatch) exactCount++;
            if (fm.psnrDb < minPsnr) minPsnr = fm.psnrDb;
            if (!fm.exactMatch && fm.psnrDb < 45.0)
                allPass = false;
        }
        r.status = allPass ? "PASS" : "FAIL";
        if (!allPass) g_failures++;
        char msg[160];
        snprintf(msg, sizeof(msg), "frames=%zu exact=%u/%u min_psnr=%.2fdB d3d11=%d",
                 out.size(), exactCount, wantFrames, minPsnr, useD3d11 ? 1 : 0);
        r.detail = msg;
    }
    printf("[%s] %s: %s\n", r.status.c_str(), r.name.c_str(), r.detail.c_str());
    g_results.push_back(std::move(r));
}

static bool WriteJsonReport(const char *path, const AVD_CAPS_OUT &caps, bool capsOk)
{
    FILE *fp = fopen(path, "wb");
    if (!fp)
        return false;
    fprintf(fp, "{\n");
    fprintf(fp, "  \"avd_caps\": {\n");
    fprintf(fp, "    \"probed\": %s,\n", capsOk ? "true" : "false");
    fprintf(fp, "    \"hw_version\": \"0x%08x\",\n", caps.HwVersion);
    fprintf(fp, "    \"ready\": %u,\n", caps.Ready);
    fprintf(fp, "    \"qfw_active\": %u,\n", caps.QfwActive);
    fprintf(fp, "    \"capabilities\": \"0x%08x\",\n", caps.Capabilities);
    fprintf(fp, "    \"quirks\": \"0x%08x\"\n", caps.Quirks);
    fprintf(fp, "  },\n");
    fprintf(fp, "  \"failures\": %d,\n", g_failures);
    fprintf(fp, "  \"cases\": [\n");
    for (size_t i = 0; i < g_results.size(); ++i) {
        const auto &c = g_results[i];
        fprintf(fp, "    {\n");
        fprintf(fp, "      \"name\": \"%s\",\n", c.name.c_str());
        fprintf(fp, "      \"status\": \"%s\",\n", c.status.c_str());
        fprintf(fp, "      \"detail\": \"%s\",\n", c.detail.c_str());
        fprintf(fp, "      \"frames\": [\n");
        for (size_t j = 0; j < c.frames.size(); ++j) {
            const auto &f = c.frames[j];
            fprintf(fp,
                    "        {\"w\":%u,\"h\":%u,\"bytes\":%u,\"crc32\":\"0x%08x\","
                    "\"ref_crc32\":\"0x%08x\",\"diff_bytes\":%u,\"max_abs_diff\":%u,"
                    "\"psnr_db\":%.2f,\"exact\":%s,\"d3d11\":%s}%s\n",
                    f.width, f.height, f.byteSize, f.crc32, f.expectedCrc32,
                    f.diffBytes, f.maxAbsDiff, f.psnrDb,
                    f.exactMatch ? "true" : "false",
                    f.d3d11Surface ? "true" : "false",
                    (j + 1 < c.frames.size()) ? "," : "");
        }
        fprintf(fp, "      ]\n");
        fprintf(fp, "    }%s\n", (i + 1 < g_results.size()) ? "," : "");
    }
    fprintf(fp, "  ]\n}\n");
    fclose(fp);
    return true;
}

int main(int argc, char **argv)
{
    const char *dllPath = nullptr;
    const char *reportPath = nullptr;
    bool requireEnum = false;
    bool requireEnumExplicit = false;
    bool enableD3d11 = true;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--dll") == 0 && i + 1 < argc) {
            dllPath = argv[++i];
        } else if (strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
            reportPath = argv[++i];
        } else if (strcmp(argv[i], "--require-enum") == 0) {
            requireEnum = true;
            requireEnumExplicit = true;
        } else if (strcmp(argv[i], "--no-d3d11") == 0) {
            enableD3d11 = false;
        } else {
            fprintf(stderr,
                    "Usage: mft-decode-test.exe [--dll PATH] [--report PATH] "
                    "[--require-enum] [--no-d3d11]\n");
            return 2;
        }
    }
    if (!requireEnumExplicit)
        requireEnum = (dllPath == nullptr);

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        fprintf(stderr, "CoInitializeEx failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return 1;
    }
    hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        fprintf(stderr, "MFStartup failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        CoUninitialize();
        return 1;
    }

    if (dllPath) {
        g_dll = LoadLibraryA(dllPath);
        if (!g_dll) {
            fprintf(stderr, "LoadLibraryA(%s) failed: %lu\n", dllPath, GetLastError());
            MFShutdown();
            CoUninitialize();
            return 1;
        }
    }

    AVD_CAPS_OUT caps{};
    bool capsOk = ProbeAvdCaps(&caps);
    printf("AppleAvd caps: probed=%d hw_ver=0x%08x ready=%u qfw=%u caps=0x%08x quirks=0x%08x\n",
           capsOk ? 1 : 0, caps.HwVersion, caps.Ready, caps.QfwActive,
           caps.Capabilities, caps.Quirks);

    TestMftEnumeration(requireEnum, capsOk && ((caps.Capabilities & APPLE_AVD_CAP_AV1) != 0u));

    /* Create D3D11 device + IMFDXGIDeviceManager (try hardware first, fallback to WARP). */
    ID3D11Device *d3dDev = nullptr;
    IMFDXGIDeviceManager *dxgiMgr = nullptr;
    if (enableD3d11) {
        D3D_FEATURE_LEVEL flOut{};
        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0
        };
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               levels, 3, D3D11_SDK_VERSION, &d3dDev, &flOut, nullptr);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   levels, 3, D3D11_SDK_VERSION, &d3dDev, &flOut, nullptr);
        }
        if (SUCCEEDED(hr) && d3dDev) {
            ID3D10Multithread *mt = nullptr;
            if (SUCCEEDED(d3dDev->QueryInterface(IID_ID3D10Multithread, reinterpret_cast<void **>(&mt)))) {
                mt->SetMultithreadProtected(TRUE);
                mt->Release();
            }
            UINT resetToken = 0;
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken, &dxgiMgr)) && dxgiMgr) {
                if (FAILED(dxgiMgr->ResetDevice(d3dDev, resetToken))) {
                    dxgiMgr->Release();
                    dxgiMgr = nullptr;
                }
            }
        }
    }

    if (!capsOk || !caps.Ready || (!caps.QfwActive && (caps.Quirks & APPLE_AVD_QUIRK_DIRECT_HOST) == 0u)) {
        CaseResult r{};
        r.name = "avd_device_ready";
        r.status = "FAIL";
        r.detail = "AppleAvd device unavailable or not ready";
        g_failures++;
        printf("[FAIL] %s: %s\n", r.name.c_str(), r.detail.c_str());
        g_results.push_back(std::move(r));
    } else {
        if (caps.Capabilities & APPLE_AVD_CAP_H264) {
            TestH264Idr(false, nullptr, nullptr);
            TestH264Gop();
            if (enableD3d11) {
                if (dxgiMgr && d3dDev) {
                    TestH264Idr(true, dxgiMgr, d3dDev);
                } else {
                    CaseResult r{ "h264_idr_128x128_d3d11", "FAIL",
                                  "D3D11 device / IMFDXGIDeviceManager unavailable", {} };
                    g_failures++;
                    printf("[FAIL] %s: %s\n", r.name.c_str(), r.detail.c_str());
                    g_results.push_back(std::move(r));
                }
            }
        }
        if (caps.Capabilities & APPLE_AVD_CAP_HEVC) {
            TestHevcGop(false, nullptr, nullptr);
            if (enableD3d11 && dxgiMgr && d3dDev)
                TestHevcGop(true, dxgiMgr, d3dDev);
        } else {
            CaseResult r{ "hevc_gop_4frames_ipbb_cpu", "SKIP",
                          "APPLE_AVD_CAP_HEVC not advertised by hardware", {} };
            printf("[SKIP] %s: %s\n", r.name.c_str(), r.detail.c_str());
            g_results.push_back(std::move(r));
        }
    }

    if (dxgiMgr) dxgiMgr->Release();
    if (d3dDev) d3dDev->Release();

    if (g_dll) {
        using FnCanUnload = HRESULT(WINAPI *)();
        auto fnUnload = reinterpret_cast<FnCanUnload>(
            reinterpret_cast<void *>(GetProcAddress(g_dll, "DllCanUnloadNow")));
        CaseResult r{};
        r.name = "dll_can_unload_now";
        if (fnUnload && fnUnload() == S_OK) {
            r.status = "PASS";
            r.detail = "DllCanUnloadNow returned S_OK (zero leaked references)";
        } else {
            r.status = "FAIL";
            r.detail = "DllCanUnloadNow != S_OK (leaked COM/MFT refcount)";
            g_failures++;
        }
        printf("[%s] %s: %s\n", r.status.c_str(), r.name.c_str(), r.detail.c_str());
        g_results.push_back(std::move(r));
        FreeLibrary(g_dll);
        g_dll = nullptr;
    }

    if (reportPath) {
        if (WriteJsonReport(reportPath, caps, capsOk))
            printf("Wrote JSON report: %s\n", reportPath);
        else
            fprintf(stderr, "WARNING: failed to write report %s\n", reportPath);
    }

    MFShutdown();
    CoUninitialize();
    printf("mft-decode-test summary: %d failure(s)\n", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
