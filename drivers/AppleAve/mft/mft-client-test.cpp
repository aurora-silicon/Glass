/* SPDX-License-Identifier: MIT */
/*
 * mft-client-test.cpp - drives AuroraVideoEncMft the way browsers do.
 *
 * mft-encode-test encodes one stream from start to end. A video call does more:
 * it flushes, changes the picture size and the bitrate, asks for key frames and
 * goes away while it still waits for an event. This client does the same, with
 * BeginGetEvent and the generator as its state, like Chromium.
 *
 * What can go wrong, one case each:
 *   flush      after a drain the encoder never asks for input again: the call freezes
 *   discard    after a flush an old output or a lost request blocks the stream
 *   shutdown   the encoder session outlives its client: after a few calls none is free
 *   resize     the new size keeps the old parameter sets, or no request arrives
 *   baseline   a peer that agreed on constrained baseline gets a High stream
 *   frameqp    a caller that sets a QP per frame gets a stream that ignores it
 *   padding    a browser's throw-away frame (QP hint, layer 0) ends the stream
 *   fixedqp    a QP set for the whole stream is ignored
 *   late       settings made after the media types are ignored
 *   keyframe   a requested key frame comes late or without parameter sets
 *   bitrate    a new bitrate does not reach the encoder
 *   credit     input nobody asked for is accepted, or a short buffer is read past its end
 *   list       (with the plug-in registered) a program that asks for the encoders of a display adapter gets none
 *
 * Built with AVE_STAND_IN the plug-in is compiled in and a stand-in answers for
 * AppleAve.sys, so that the message flow can be tested without the hardware.
 * Built without it the program uses the registered encoder, or --dll PATH.
 */

#ifdef AVE_STAND_IN
#include <windows.h>
static HANDLE StandInOpen(const char *path);
static BOOL StandInIoctl(HANDLE h, DWORD code, void *in, DWORD inLen, void *out, DWORD outLen, DWORD *got);
static BOOL StandInClose(HANDLE h);
#define CreateFileA(path, a, s, sec, d, f, t) StandInOpen(path)
#define DeviceIoControl(h, c, i, il, o, ol, g, ov) StandInIoctl(h, c, i, il, o, ol, g)
#define CloseHandle(h) StandInClose(h)
#ifndef AVE_MFT_SOURCE
#define AVE_MFT_SOURCE "AuroraVideoEncMft.cpp"
#endif
#include AVE_MFT_SOURCE
#undef CreateFileA
#undef DeviceIoControl
#undef CloseHandle
#include "../AppleAveImage.h"
#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>
#endif
#include <dxgi.h>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#define CGUID(name, ...) static const GUID name = { __VA_ARGS__ }
CGUID(kClsidH264, 0xa5e81420, 0x4832, 0x4634, { 0x80, 0x01, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41 });
CGUID(kClsidHevc, 0xa5e81420, 0x4845, 0x5643, { 0x80, 0x02, 0x41, 0x55, 0x52, 0x4f, 0x52, 0x41 });
CGUID(kHevc, 0x43564548, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 });
CGUID(kRcMode, 0x1c0608e9, 0x370c, 0x4710, { 0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23 });
CGUID(kMeanRate, 0xf7222374, 0x2144, 0x4815, { 0xb5, 0x50, 0xa3, 0x7f, 0x8e, 0x12, 0xee, 0x52 });
CGUID(kGop, 0x95f31b26, 0x95a4, 0x41aa, { 0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1 });
CGUID(kForceKey, 0x398c1b98, 0x8353, 0x475a, { 0x9e, 0xf2, 0x8f, 0x26, 0x5d, 0x26, 0x03, 0x45 });
CGUID(kEncodeQp, 0x2cb5696b, 0x23fb, 0x4ce1, { 0xa0, 0xf9, 0xef, 0x5b, 0x90, 0xfd, 0x55, 0xca });
CGUID(kSelectLayer, 0xeb1084f5, 0x6aaa, 0x4914, { 0xbb, 0x2f, 0x61, 0x47, 0x22, 0x7f, 0x12, 0xe7 });
#ifndef AVE_STAND_IN
CGUID(kAdapterLuid, 0x1d39518c, 0xe220, 0x4da8, { 0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1 });
#endif

static int g_failed;
static const char *g_case = "";
static bool g_hevc;

static bool Check(bool ok, const char *what, long long got = 0, long long want = 0)
{
    if (!ok) {
        printf("  FAIL %s: %s (got %lld / 0x%llx, want %lld)\n", g_case, what, got,
               (unsigned long long)got & 0xffffffffull, want);
        g_failed++;
    }
    return ok;
}
#define HR(expr) ((hr = (expr)), Check(SUCCEEDED(hr), #expr, hr))

#ifdef AVE_STAND_IN
/* ---------------- stand-in for AppleAve.sys ---------------- */
struct StandIn {
    bool open = false;
    AVE_OPEN_SESSION_IN cfg{};
    std::vector<uint8_t> in, out;
    uint32_t frames = 0;
};
static std::atomic<int> g_sessions{0};
static uint32_t g_lastBitrate;
static AVE_OPEN_SESSION_IN g_lastCfg;
static uint32_t g_standInCaps = APPLE_AVE_CAP_H264 | APPLE_AVE_CAP_HEVC | APPLE_AVE_CAP_FORCE_KEY;

static HANDLE StandInOpen(const char *) { return reinterpret_cast<HANDLE>(new StandIn); }

static BOOL StandInClose(HANDLE h)
{
    StandIn *d = reinterpret_cast<StandIn *>(h);
    if (d->open)
        g_sessions--;
    delete d;
    return TRUE;
}

static BOOL StandInIoctl(HANDLE h, DWORD code, void *in, DWORD, void *out, DWORD, DWORD *got)
{
    StandIn *d = reinterpret_cast<StandIn *>(h);
    *got = 0;
    if (code == IOCTL_AVE_GET_CAPS) {
        AVE_CAPS_OUT *c = static_cast<AVE_CAPS_OUT *>(out);
        c->Ready = 1;
        c->LayoutId = APPLE_AVE_LAYOUT_9003_78_0;
        c->Capabilities = g_standInCaps;
        return TRUE;
    }
    if (code == IOCTL_AVE_OPEN_SESSION) {
        if (g_sessions >= 2 || d->open) /* AVE_MAX_SESSIONS */
            return FALSE;
        g_sessions++;
        d->open = true;
        d->cfg = g_lastCfg = *static_cast<AVE_OPEN_SESSION_IN *>(in);
        AVE_OPEN_SESSION_OUT *o = static_cast<AVE_OPEN_SESSION_OUT *>(out);
        o->Stride = (d->cfg.Width + 63u) & ~63u;
        o->InputSize = o->Stride * d->cfg.Height * 3u / 2u;
        o->MaxCodedSize = 4096;
        d->in.resize(o->InputSize);
        d->out.resize(o->MaxCodedSize);
        o->InputUserVa = reinterpret_cast<uint64_t>(d->in.data());
        o->OutputUserVa = reinterpret_cast<uint64_t>(d->out.data());
        return TRUE;
    }
    if (code == IOCTL_AVE_CLOSE_SESSION) {
        if (d->open)
            g_sessions--;
        d->open = false;
        return TRUE;
    }
    if (code != IOCTL_AVE_ENCODE_FRAME || !d->open)
        return FALSE;
    const AVE_ENCODE_FRAME_IN *e = static_cast<AVE_ENCODE_FRAME_IN *>(in);
    AVE_ENCODE_FRAME_OUT *o = static_cast<AVE_ENCODE_FRAME_OUT *>(out);
    if (e->Bitrate)
        g_lastBitrate = e->Bitrate;
    bool force = (e->Flags & APPLE_AVE_ENC_FORCE_KEY) && (g_standInCaps & APPLE_AVE_CAP_FORCE_KEY);
    bool key = d->frames % d->cfg.GopSize == 0 || force;
    uint8_t prof = d->cfg.Profile == APPLE_AVE_H264_BASELINE ? 66 : d->cfg.Profile == APPLE_AVE_H264_MAIN ? 77 : 100;
    std::vector<uint8_t> b;
    auto nal = [&](std::initializer_list<uint8_t> v) {
        b.insert(b.end(), { 0, 0, 0, 1 });
        b.insert(b.end(), v);
    };
    bool hevc = d->cfg.Codec == APPLE_AVE_CODEC_HEVC;
    if (key) {
        if (hevc) {
            nal({ 0x40, 1, 9 });
            nal({ 0x42, 1, 9 });
            nal({ 0x44, 1, 9 });
        } else {
            nal({ 0x67, prof, 0, 40, (uint8_t)(d->cfg.Width / 16u) });
            nal({ 0x68, 9 });
        }
        o->ParamSetBytes = static_cast<uint32_t>(b.size());
    }
    if (hevc)
        nal({ (uint8_t)(key ? 0x26 : 0x02), 1, 0x88 });
    else
        nal({ (uint8_t)(key ? 0x65 : 0x41), 0x88, d->in[0] });
    memcpy(d->out.data(), b.data(), b.size());
    o->CodedBytes = static_cast<uint32_t>(b.size());
    o->IsKeyframe = key;
    o->FrameOrdinal = d->frames++;
    return TRUE;
}
#endif

/* ---------------- client ---------------- */
class Events final : public IMFAsyncCallback {
public:
    Events() { InitializeCriticalSection(&m_cs); m_ready = CreateSemaphoreW(nullptr, 0, 100000, nullptr); }
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        if (!IsEqualIID(riid, IID_IUnknown) && !IsEqualIID(riid, IID_IMFAsyncCallback)) {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        *ppv = this;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override
    {
        long r = --m_ref;
        if (!r) delete this;
        return r;
    }
    STDMETHODIMP GetParameters(DWORD *, DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult *res) override
    {
        IMFMediaEventGenerator *gen = nullptr;
        IUnknown *state = nullptr;
        MediaEventType type = MEError;
        if (SUCCEEDED(res->GetState(&state)) && state) {
            state->QueryInterface(IID_IMFMediaEventGenerator, reinterpret_cast<void **>(&gen));
            state->Release();
        }
        IMFMediaEvent *ev = nullptr;
        HRESULT hr = gen ? gen->EndGetEvent(res, &ev) : E_FAIL;
        if (SUCCEEDED(hr) && ev) {
            ev->GetType(&type);
            ev->Release();
            Push(type);
            /* A shutdown between the two calls is reported here and not by a further callback. */
            hr = gen->BeginGetEvent(this, gen);
            if (FAILED(hr))
                Push(hr == MF_E_SHUTDOWN ? MEUnknown : MEError);
        } else {
            Push(hr == MF_E_SHUTDOWN ? MEUnknown : MEError); /* MEUnknown: the queue was shut down */
        }
        if (gen) gen->Release();
        return S_OK;
    }
    /* False when nothing arrives in time. */
    bool Next(MediaEventType *type, DWORD ms)
    {
        if (WaitForSingleObject(m_ready, ms) != WAIT_OBJECT_0)
            return false;
        EnterCriticalSection(&m_cs);
        *type = m_q.front();
        m_q.pop_front();
        LeaveCriticalSection(&m_cs);
        return true;
    }

private:
    ~Events() { DeleteCriticalSection(&m_cs); CloseHandle(m_ready); }
    void Push(MediaEventType t)
    {
        EnterCriticalSection(&m_cs);
        m_q.push_back(t);
        LeaveCriticalSection(&m_cs);
        ReleaseSemaphore(m_ready, 1, nullptr);
    }
    std::atomic<long> m_ref{1};
    CRITICAL_SECTION m_cs;
    HANDLE m_ready;
    std::deque<MediaEventType> m_q;
};

struct Frame {
    std::vector<uint8_t> data;
    std::vector<uint8_t> nals;
    LONGLONG time = -1;
    bool key = false;
};

#ifndef AVE_STAND_IN
static HMODULE g_dll;
#endif

struct Client {
    IMFTransform *mft = nullptr;
    ICodecAPI *api = nullptr;
    IMFMediaEventGenerator *gen = nullptr;
    Events *events = nullptr;
    IMFMediaType *out = nullptr, *in = nullptr;
    uint32_t w = 1280, h = 720;
    int need = 0;      /* METransformNeedInput not answered yet */
    bool drained = false, stopped = false, broken = false;
    /*
     * A request sent just before the end of a stream may be read after the next
     * start, so the count is one too high. Chromium keeps a frame that was not
     * accepted and sends it again with the next request. Only cases that restart
     * the stream this way may set this; elsewhere a refused frame is a failure.
     */
    bool staleRequest = false;
    int refused = 0;
    bool texture = false; /* moving noise; the plain pictures cost next to nothing at any QP */
    bool closing = false; /* outputs still announced are not fetched any more */
    int64_t n = 0;     /* frames sent */
    std::vector<Frame> frames;
    HRESULT hr = S_OK;

    bool Create()
    {
        IClassFactory *cf = nullptr;
        const CLSID &id = g_hevc ? kClsidHevc : kClsidH264;
#ifdef AVE_STAND_IN
        hr = DllGetClassObject(id, IID_IClassFactory, reinterpret_cast<void **>(&cf));
#else
        if (g_dll) {
            auto get = reinterpret_cast<HRESULT(WINAPI *)(REFCLSID, REFIID, LPVOID *)>(
                reinterpret_cast<void *>(GetProcAddress(g_dll, "DllGetClassObject")));
            hr = get ? get(id, IID_IClassFactory, reinterpret_cast<void **>(&cf)) : E_FAIL;
        } else {
            hr = CoGetClassObject(id, CLSCTX_INPROC_SERVER, nullptr, IID_IClassFactory, reinterpret_cast<void **>(&cf));
        }
#endif
        if (!Check(SUCCEEDED(hr), "class factory", hr))
            return false;
        hr = cf->CreateInstance(nullptr, IID_IMFTransform, reinterpret_cast<void **>(&mft));
        cf->Release();
        if (!Check(SUCCEEDED(hr), "create the encoder", hr))
            return false;
        IMFAttributes *a = nullptr;
        if (HR(mft->GetAttributes(&a))) {
            a->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            a->Release();
        }
        HR(mft->QueryInterface(IID_ICodecAPI, reinterpret_cast<void **>(&api)));
        HR(mft->QueryInterface(IID_IMFMediaEventGenerator, reinterpret_cast<void **>(&gen)));
        events = new Events;
        return SUCCEEDED(hr);
    }
    HRESULT Set(const GUID &id, uint32_t v)
    {
        VARIANT var;
        VariantInit(&var);
        var.vt = VT_UI4;
        var.ulVal = v;
        return api->SetValue(&id, &var);
    }
    HRESULT SetQp(uint64_t v)
    {
        VARIANT var;
        VariantInit(&var);
        var.vt = VT_UI8;
        var.ullVal = v;
        return api->SetValue(&kEncodeQp, &var);
    }
    HRESULT Types(uint32_t rate, uint32_t profile)
    {
        if (!out) MFCreateMediaType(&out);
        if (!in) MFCreateMediaType(&in);
        for (IMFMediaType *t : { out, in }) {
            t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            MFSetAttributeSize(t, MF_MT_FRAME_SIZE, w, h);
            MFSetAttributeRatio(t, MF_MT_FRAME_RATE, 30, 1);
            t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        }
        out->SetGUID(MF_MT_SUBTYPE, g_hevc ? kHevc : MFVideoFormat_H264);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (rate) out->SetUINT32(MF_MT_AVG_BITRATE, rate);
        if (profile) out->SetUINT32(MF_MT_MPEG2_PROFILE, profile);
        hr = mft->SetOutputType(0, out, 0);
        return FAILED(hr) ? hr : (hr = mft->SetInputType(0, in, 0));
    }
    bool Start(bool first)
    {
        if (first) {
            HR(gen->BeginGetEvent(events, gen));
            HR(mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0));
        }
        return HR(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0)) &&
               HR(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    }
    /* A fixed tile of 256x256 values between 64 and 191. */
    static BYTE Noise(uint32_t x, uint32_t y)
    {
        uint32_t v = ((y & 255) << 8 | (x & 255)) * 2654435761u;
        v = (v ^ (v >> 15)) * 2246822519u;
        return static_cast<BYTE>(64 + ((v >> 16) & 127));
    }
    IMFSample *Sample(uint8_t luma, size_t bytes = 0)
    {
        size_t full = size_t(w) * h * 3u / 2u;
        DWORD len = static_cast<DWORD>(bytes ? bytes : full);
        IMFSample *s = nullptr;
        IMFMediaBuffer *b = nullptr;
        BYTE *p = nullptr;
        MFCreateSample(&s);
        MFCreateMemoryBuffer(len, &b);
        b->Lock(&p, nullptr, nullptr);
        for (DWORD i = 0; i < len; ++i) {
            uint32_t x = i % w, y = i / w;
            p[i] = y >= h ? 128 : texture ? Noise(x + 4 * uint32_t(n), y + 2 * uint32_t(n))
                                          : static_cast<BYTE>(luma + (x >> 3));
        }
        b->Unlock();
        b->SetCurrentLength(len);
        s->AddBuffer(b);
        b->Release();
        s->SetSampleTime(n * 333333);
        s->SetSampleDuration(333333);
        return s;
    }
    void Take()
    {
        MFT_OUTPUT_DATA_BUFFER o{};
        DWORD st = 0;
        hr = mft->ProcessOutput(0, 1, &o, &st);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) /* announced before a flush */
            return;
        if (!Check(SUCCEEDED(hr) && o.pSample, "ProcessOutput", hr)) {
            broken = true;
            return;
        }
        Frame f;
        IMFMediaBuffer *b = nullptr;
        BYTE *p = nullptr;
        DWORD len = 0;
        UINT32 clean = 0;
        o.pSample->GetSampleTime(&f.time);
        o.pSample->GetUINT32(MFSampleExtension_CleanPoint, &clean);
        f.key = clean != 0;
        if (SUCCEEDED(o.pSample->ConvertToContiguousBuffer(&b))) {
            b->Lock(&p, nullptr, &len);
            f.data.assign(p, p + len);
            b->Unlock();
            b->Release();
        }
        o.pSample->Release();
        for (size_t i = 0; i + 4 < f.data.size(); ++i)
            if (!f.data[i] && !f.data[i + 1] && f.data[i + 2] == 1)
                f.nals.push_back(g_hevc ? (f.data[i + 3] >> 1) & 63 : f.data[i + 3] & 31);
        frames.push_back(f);
    }
    /* Handles events until cond() holds. False when nothing comes for ms. */
    template <typename F> bool Pump(F cond, DWORD ms = 3000)
    {
        while (!cond()) {
            MediaEventType t = MEError;
            if (broken || !events->Next(&t, ms))
                return false;
            if (t == METransformNeedInput) need++;
            else if (t == METransformHaveOutput) { if (!closing) Take(); }
            else if (t == METransformDrainComplete) { drained = true; need = 0; }
            else if (t == MEUnknown) stopped = true;
            else if (t == MEError) { broken = true; Check(false, "error event"); }
        }
        return true;
    }
    bool Encode(int count)
    {
        for (int i = 0; i < count; ++i) {
            if (!Check(Pump([&] { return need > 0; }), "no request for input arrives", n))
                return false;
            IMFSample *s = Sample(static_cast<uint8_t>(16 + n * 3));
            hr = mft->ProcessInput(0, s, 0);
            if (hr == MF_E_NOTACCEPTING && staleRequest) {
                int seen = need;
                refused++;
                if (Check(Pump([&] { return need > seen; }), "no request after a refused frame", n))
                    hr = mft->ProcessInput(0, s, 0);
            }
            s->Release();
            if (!Check(SUCCEEDED(hr), "ProcessInput", hr))
                return false;
            need--;
            n++;
        }
        size_t want = frames.size() + 1;
        return count == 0 || Check(Pump([&] {
            return frames.size() >= want || (!frames.empty() && frames.back().time == (n - 1) * 333333);
        }), "no output arrives", frames.size());
    }
    bool Drain()
    {
        drained = false;
        return HR(mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0)) &&
               Check(Pump([&] { return drained; }), "the drain does not complete");
    }
    /* What IMFActivate::ShutdownObject does. */
    HRESULT Shutdown()
    {
        IMFShutdown *s = nullptr;
        hr = mft->QueryInterface(IID_IMFShutdown, reinterpret_cast<void **>(&s));
        if (SUCCEEDED(hr)) {
            hr = s->Shutdown();
            s->Release();
        }
        return hr;
    }
    void Close(bool shutdown = true)
    {
        closing = true;
        if (mft && shutdown)
            Shutdown();
        if (events && !stopped && shutdown)
            Pump([&] { return stopped; }, 500);
        if (out) out->Release();
        if (in) in->Release();
        if (api) api->Release();
        if (gen) gen->Release();
        if (mft) mft->Release();
        if (events) events->Release();
        mft = nullptr; api = nullptr; gen = nullptr; events = nullptr; out = in = nullptr;
    }
    ~Client() { Close(); }

    bool Open(uint32_t rate = 2000000, uint32_t profile = 0, uint32_t mode = eAVEncCommonRateControlMode_CBR)
    {
        if (!Create())
            return false;
        HR(Set(kRcMode, mode));
        if (rate) HR(Set(kMeanRate, rate));
        HR(Set(kGop, 3000));
        return Check(SUCCEEDED(Types(rate, profile)), "media types", hr) && Start(true);
    }
    bool StartsWithSets(const Frame &f)
    {
        uint8_t sps = g_hevc ? 33 : 7, pps = g_hevc ? 34 : 8;
        bool a = false, b = false;
        for (uint8_t t : f.nals) { a |= t == sps; b |= t == pps; }
        return f.key && a && b;
    }
};

/* ---------------- cases ---------------- */
static void Flush()
{
    Client c;
    if (!c.Open() || !c.Encode(5) || !c.Drain())
        return;
    Check(c.frames.size() == 5, "frames before the flush", c.frames.size(), 5);
    HRESULT hr;
    HR(c.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    if (!c.Encode(5) || !c.Drain())
        return;
    Check(c.frames.size() == 10, "frames after the flush", c.frames.size(), 10);
}

static void Discard()
{
    Client c;
    HRESULT hr;
    if (!c.Open() || !c.Encode(2) || !Check(c.Pump([&] { return c.need > 0; }), "request"))
        return;
    /* A frame goes in and the stream is flushed before anybody fetches the result. */
    IMFSample *s = c.Sample(40);
    HR(c.mft->ProcessInput(0, s, 0));
    HR(c.mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0));
    c.need = 0;
    hr = c.mft->ProcessInput(0, s, 0);
    Check(hr == MF_E_NOTACCEPTING, "input between flush and start", hr, (long)MF_E_NOTACCEPTING);
    s->Release();
    size_t before = c.frames.size();
    HR(c.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    c.n = 100;
    if (c.Encode(3) && c.Drain()) {
        Check(c.frames.size() == before + 3, "frames after the flush", c.frames.size(), before + 3);
        if (c.frames.size() > before)
            Check(c.frames[before].time == 100 * 333333 && c.StartsWithSets(c.frames[before]),
                  "the first frame after a flush is a new key frame", c.frames[before].time, 100 * 333333);
    }
}

/*
 * Does the system's own event queue call a waiting client back when it is shut
 * down? Wine's does not, so there the plug-in cannot be blamed for it.
 */
struct QueueProbe final : IMFAsyncCallback {
    HANDLE woken = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
    {
        *ppv = riid == IID_IUnknown || riid == IID_IMFAsyncCallback ? this : nullptr;
        return *ppv ? S_OK : E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP GetParameters(DWORD *, DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult *) override { SetEvent(woken); return S_OK; }
};
static bool QueueWakesClient()
{
    static QueueProbe probe; /* stays valid if a late callback comes */
    static int result = -1;
    IMFMediaEventQueue *q = nullptr;
    if (result < 0 && SUCCEEDED(MFCreateEventQueue(&q))) {
        q->BeginGetEvent(&probe, nullptr);
        q->Shutdown();
        q->Release();
        result = WaitForSingleObject(probe.woken, 1000) == WAIT_OBJECT_0;
        if (!result)
            printf("  NOTE this system's event queue does not wake a waiting client at shutdown; that check is skipped\n");
    }
    return result > 0;
}
static void ShutdownCase()
{
    for (int i = 0; i < 6; ++i) { /* more than there are sessions */
        Client c;
        if (!c.Open() || !c.Encode(2))
            return;
        HRESULT hr = c.Shutdown();
        if (!Check(SUCCEEDED(hr), "IMFShutdown::Shutdown", hr))
            return;
        if (QueueWakesClient())
            Check(c.Pump([&] { return c.stopped; }), "the pending wait does not end");
        IMFMediaEvent *ev = nullptr;
        hr = c.gen->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        Check(hr == MF_E_SHUTDOWN, "events after the shutdown", hr, (long)MF_E_SHUTDOWN);
        IMFSample *s = c.Sample(40);
        hr = c.mft->ProcessInput(0, s, 0);
        s->Release();
        Check(hr == MF_E_SHUTDOWN, "input after the shutdown", hr, (long)MF_E_SHUTDOWN);
#ifdef AVE_STAND_IN
        Check(g_sessions == 0, "sessions still open", g_sessions, 0);
        c.Close(false);
        for (int k = 0; k < 50 && g_dllRefCount; ++k)
            Sleep(10);
        Check(g_dllRefCount == 0, "objects still alive", g_dllRefCount, 0);
#endif
    }
}

static void Resize()
{
    Client c;
    HRESULT hr;
    if (!c.Open() || !c.Encode(3))
        return;
    c.need = 0;
    c.staleRequest = true;
    HR(c.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0));
    HR(c.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0));
    HR(c.mft->SetInputType(0, nullptr, 0));
    HR(c.mft->SetOutputType(0, nullptr, 0));
    c.w = 640;
    c.h = 360;
    if (!Check(SUCCEEDED(c.Types(0, 0)), "new media types", c.hr) || !c.Start(false))
        return;
    size_t before = c.frames.size();
    if (!c.Encode(3) || !c.Drain() || !Check(c.frames.size() == before + 3, "frames", c.frames.size(), before + 3))
        return;
    for (size_t i = 0; i < 3; ++i)
        Check(c.frames[before + i].time == LONGLONG(3 + i) * 333333, "order of the frames after the new size",
              c.frames[before + i].time, LONGLONG(3 + i) * 333333);
    Check(c.StartsWithSets(c.frames[before]), "the new size starts with a key frame and its parameter sets");
#ifdef AVE_STAND_IN
    if (!g_hevc)
        Check(c.frames[before].data[8] == 40, "width in the parameter sets", c.frames[before].data[8], 40);
#endif
}

static void Baseline()
{
    Client c;
    if (!c.Open(2000000, 256 /* eAVEncH264VProfile_ConstrainedBase */) || !c.Encode(1) || c.frames.empty())
        return;
    const std::vector<uint8_t> &d = c.frames[0].data;
    int prof = -1;
    for (size_t i = 0; i + 4 < d.size() && prof < 0; ++i)
        if (!d[i] && !d[i + 1] && d[i + 2] == 1 && (d[i + 3] & 31) == 7)
            prof = d[i + 4];
    Check(prof == 66, "profile_idc", prof, 66);
}

static void FrameQp()
{
    Client c;
    HRESULT hr;
    if (!c.Create())
        return;
    HR(c.Set(kRcMode, eAVEncCommonRateControlMode_Quality));
    HR(c.Set(kGop, 3000));
    hr = c.Types(0, 0);
    Check(FAILED(hr), "a stream with neither quality nor bitrate is accepted", hr);
}

static void Padding()
{
    Client c;
    HRESULT hr;
    if (!c.Open() || !c.Encode(2))
        return;
    HR(c.Set(kSelectLayer, 0));
    HR(c.SetQp(51));
    if (c.Encode(2) && c.Drain())
        Check(c.frames.size() == 4, "frames", c.frames.size(), 4);
    Check(FAILED(c.Set(kSelectLayer, 1)), "a second layer is accepted");
}

static void FixedQp()
{
    size_t bytes[2] = {};
    for (int i = 0; i < 2; ++i) {
        Client c;
        HRESULT hr;
        c.texture = true;
        if (!c.Create())
            return;
        HR(c.Set(kRcMode, eAVEncCommonRateControlMode_Quality));
        HR(c.SetQp(i ? 40 : 18));
        HR(c.Set(kGop, 3000));
        if (!Check(SUCCEEDED(c.Types(0, 0)), "media types", c.hr) || !c.Start(true) || !c.Encode(4) || !c.Drain())
            return;
        for (const Frame &f : c.frames)
            bytes[i] += f.data.size();
        Check(FAILED(c.SetQp(30)), "a new QP in the middle of the stream is accepted");
#ifdef AVE_STAND_IN
        Check(g_lastCfg.RcMode == APPLE_AVE_RC_CQ && g_AveCqQp[g_lastCfg.Quality] == (i ? 40 : 18), "QP of the session",
              g_AveCqQp[g_lastCfg.Quality <= 100 ? g_lastCfg.Quality : 0], i ? 40 : 18);
#endif
    }
#ifndef AVE_STAND_IN
    printf("  QP 18: %zu bytes, QP 40: %zu bytes\n", bytes[0], bytes[1]);
    Check(bytes[0] > 2 * bytes[1], "QP 18 needs far more bytes than QP 40", bytes[0], 2 * bytes[1]);
#endif
}

static void Late()
{
    Client c;
    HRESULT hr;
    if (!c.Create())
        return;
    if (!Check(SUCCEEDED(c.Types(2000000, 0)), "media types", c.hr))
        return;
    HR(c.Set(kGop, 4));
    if (!c.Start(true) || !c.Encode(9) || !c.Drain())
        return;
    for (size_t i = 0; i < c.frames.size(); ++i)
        Check(c.frames[i].key == (i % 4 == 0), "key frame every 4 frames, at", i);
    if (!c.frames.empty())
        Check(c.StartsWithSets(c.frames[0]), "the stream starts with parameter sets");
}

static void KeyFrame()
{
    Client c;
    HRESULT hr;
    if (!c.Open() || !c.Encode(5))
        return;
    HR(c.Set(kForceKey, 1));
    if (!c.Encode(5) || !c.Drain() || !Check(c.frames.size() == 10, "frames", c.frames.size(), 10))
        return;
    for (size_t i = 0; i < 10; ++i)
        Check(c.frames[i].key == (i == 0 || i == 5), "key frame only at 0 and 5, wrong at", i);
    Check(c.StartsWithSets(c.frames[5]), "the requested key frame has its parameter sets");
}

static void Bitrate()
{
    Client c;
    HRESULT hr;
    if (!c.Open(4000000) || !c.Encode(30))
        return;
    HR(c.Set(kMeanRate, 400000));
    if (!c.Encode(60) || !c.Drain() || !Check(c.frames.size() == 90, "frames", c.frames.size(), 90))
        return;
#ifdef AVE_STAND_IN
    Check(g_lastBitrate == 400000, "bitrate at the encoder", g_lastBitrate, 400000);
#else
    size_t a = 0, b = 0;
    for (int i = 1; i < 30; ++i) a += c.frames[i].data.size();
    for (int i = 61; i < 90; ++i) b += c.frames[i].data.size();
    printf("  29 frames at 4 Mbit/s: %zu bytes, 29 frames at 0.4 Mbit/s: %zu bytes\n", a, b);
    Check(b < a, "the lower bitrate gives fewer bytes", b, a);
#endif
}

static void Credit()
{
    Client c;
    if (!c.Open() || !Check(c.Pump([&] { return c.need > 0; }), "request"))
        return;
    IMFSample *s = c.Sample(40, size_t(c.w) * c.h);
    HRESULT hr = c.mft->ProcessInput(0, s, 0);
    s->Release();
    Check(hr == MF_E_BUFFERTOOSMALL, "a buffer without chroma", hr, (long)MF_E_BUFFERTOOSMALL);
    if (!c.Encode(2)) /* the request is still open */
        return;
    if (!Check(c.Pump([&] { return c.need > 0; }), "request"))
        return;
    HR(c.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0));
    s = c.Sample(40);
    hr = c.mft->ProcessInput(0, s, 0);
    s->Release();
    Check(hr == MF_E_NOTACCEPTING, "input after the end of the stream", hr, (long)MF_E_NOTACCEPTING);
}

#ifndef AVE_STAND_IN
/* How Chromium looks for encoders: once per display adapter. True if some adapter has one for each codec, so if the plug-in is registered
 * in a way that such a program finds. */
static bool Enumerate()
{
    UINT32 found[2] = {};
    typedef HRESULT(WINAPI *Enum2)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO *, const MFT_REGISTER_TYPE_INFO *,
                                   IMFAttributes *, IMFActivate ***, UINT32 *);
    Enum2 enum2 = reinterpret_cast<Enum2>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleA("mfplat.dll"), "MFTEnum2")));
    IDXGIFactory1 *f = nullptr;
    if (!enum2 || FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, reinterpret_cast<void **>(&f)))) {
        printf("ENUM: no MFTEnum2 or no DXGI\n");
        return false;
    }
    IDXGIAdapter *a = nullptr;
    for (UINT i = 0; SUCCEEDED(f->EnumAdapters(i, &a)); ++i) {
        DXGI_ADAPTER_DESC d{};
        a->GetDesc(&d);
        a->Release();
        for (const GUID *sub : { &MFVideoFormat_H264, &kHevc }) {
            MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, MFVideoFormat_NV12 }, out = { MFMediaType_Video, *sub };
            IMFAttributes *at = nullptr;
            IMFActivate **acts = nullptr;
            UINT32 n = 0;
            MFCreateAttributes(&at, 1);
            at->SetBlob(kAdapterLuid, reinterpret_cast<UINT8 *>(&d.AdapterLuid), sizeof(LUID));
            HRESULT hr = enum2(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                               &in, &out, at, &acts, &n);
            printf("ENUM: adapter %u vendor 0x%04x %s: hr=0x%08lx, %u hardware encoder(s)\n", i, d.VendorId,
                   sub == &kHevc ? "HEVC" : "H.264", (unsigned long)hr, n);
            found[sub == &kHevc] += n;
            for (UINT32 k = 0; k < n; ++k) {
                wchar_t name[128] = {};
                acts[k]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 128, nullptr);
                printf("  '%ls'\n", name);
                acts[k]->Release();
            }
            if (acts) CoTaskMemFree(acts);
            at->Release();
        }
    }
    f->Release();
    return found[0] && found[1];
}

/* Pictures per second with one stream, for MF_VIDEO_MAX_MB_PER_SEC. */
static void Speed(uint32_t w, uint32_t h)
{
    Client c;
    c.w = w;
    c.h = h;
    LARGE_INTEGER f, a, b;
    if (!c.Open(20000000) || !c.Encode(5))
        return;
    IMFSample *s = c.Sample(40);
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    int done = 0;
    for (; done < 120; ++done) {
        if (!Check(c.Pump([&] { return c.need > 0; }), "request"))
            break;
        s->SetSampleTime(c.n++ * 333333);
        if (!Check(SUCCEEDED(c.mft->ProcessInput(0, s, 0)), "ProcessInput"))
            break;
        c.need--;
    }
    s->Release();
    /* The clock runs until the last picture is out. */
    if (!c.Drain() || !Check(c.frames.size() == size_t(5 + done), "frames", c.frames.size(), 5 + done))
        return;
    QueryPerformanceCounter(&b);
    double fps = done * double(f.QuadPart) / double(b.QuadPart - a.QuadPart);
    printf("SPEED: %s %ux%u: %.1f pictures/s, %.0f macroblocks/s\n", g_hevc ? "HEVC" : "H.264", w, h, fps,
           fps * ((w + 15) / 16) * ((h + 15) / 16));
}
#endif

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char *only = nullptr;
#ifndef AVE_STAND_IN
    for (int i = 1; i + 1 < argc; ++i)
        if (!strcmp(argv[i], "--dll") && !(g_dll = LoadLibraryA(argv[i + 1]))) {
            printf("FAIL: cannot load %s (%lu)\n", argv[i + 1], (unsigned long)GetLastError());
            return 2;
        }
#endif
    for (int i = 1; i + 1 < argc; ++i)
        if (!strcmp(argv[i], "--case"))
            only = argv[i + 1];
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        printf("FAIL: Media Foundation does not start\n");
        return 2;
    }
#ifndef AVE_STAND_IN
    if (only && !strcmp(only, "list")) { /* only this, with the plug-in registered */
        bool ok = Enumerate();
        printf("%s list\n", ok ? "PASS" : "FAIL");
        MFShutdown();
        CoUninitialize();
        return ok ? 0 : 1;
    }
    if (!only)
        Enumerate();
#endif
    static const struct { const char *name; void (*run)(); } cases[] = {
        { "flush", Flush }, { "discard", Discard }, { "shutdown", ShutdownCase }, { "resize", Resize },
        { "baseline", Baseline }, { "frameqp", FrameQp }, { "padding", Padding }, { "fixedqp", FixedQp },
        { "late", Late }, { "keyframe", KeyFrame }, { "bitrate", Bitrate }, { "credit", Credit },
    };
    int bad = 0, ran = 0;
    for (int hevc = 0; hevc < 2; ++hevc) {
        g_hevc = hevc != 0;
        for (const auto &t : cases) {
            if ((only && strcmp(only, t.name)) || (g_hevc && t.run == Baseline)) /* a profile of H.264 only */
                continue;
            int before = g_failed;
            g_case = t.name;
            t.run();
            ran++;
            bad += g_failed != before;
            printf("%s %s %s\n", g_failed == before ? "PASS" : "FAIL", hevc ? "HEVC " : "H.264", t.name);
#ifdef AVE_STAND_IN
            g_sessions = 0; /* one case that leaks must not fail the next ones */
#endif
        }
#ifndef AVE_STAND_IN
        if (!only) {
            int before = g_failed;
            g_case = "speed";
            Speed(1920, 1080);
            Speed(3840, 2160);
            ran++;
            bad += g_failed != before;
        }
#endif
    }
    printf("CLIENT_TEST: %d of %d cases passed\n", ran - bad, ran);
    MFShutdown();
    CoUninitialize();
    return bad ? 1 : 0;
}
