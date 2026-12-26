/* SPDX-License-Identifier: MIT */
/*
 * Runs AuroraCameraMft.dll without a camera: this program plays the camera and
 * the Windows camera service around it.
 *
 *     camera-mft-test.exe [folder of the DLL] [portrait.gray WIDTH HEIGHT]
 *
 * What can go wrong and is checked here: the plug-in is refused (interfaces,
 * streams, formats); a format change hangs or is lost; a picture is dropped,
 * doubled, late after a stop, or comes back with another time; a switch has
 * the wrong size or value; pictures with rows wider than the picture; formats
 * that must stay untouched; Center Stage does not follow; the effects take
 * longer than a picture lasts; something is not released at the end.
 */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mferror.h>
#include <stdio.h>
#include <stdlib.h>

#include "../effects/device-transform.h"

static const CLSID kPluginClsid = {
    0xf999bbee, 0x2ff7, 0x4a10, { 0xb8, 0x2a, 0x5d, 0x10, 0x6e, 0xc6, 0x52, 0x3a } };
static const LONG kOne = 1 << 24;
static int g_bad;

#define CHECK(x, ...)                             \
    do {                                          \
        if (!(x)) {                               \
            printf("FAIL line %d: ", __LINE__);   \
            printf(__VA_ARGS__);                  \
            printf("\n");                         \
            if (++g_bad > 20)                     \
                exit(1);                          \
        }                                         \
    } while (0)
#define OK(call)                                                         \
    do {                                                                 \
        HRESULT hr_ = (call);                                            \
        CHECK(SUCCEEDED(hr_), "%s: 0x%08lx", #call, (unsigned long)hr_); \
    } while (0)

static const struct {
    const GUID *subtype;
    UINT32 width, height, fps;
} kFormats[] = {
    { &MFVideoFormat_RGB32, 1280, 720, 30 },
    { &MFVideoFormat_NV12, 1920, 1080, 30 },
    { &MFVideoFormat_NV12, 1280, 720, 30 },
    { &MFVideoFormat_NV12, 640, 480, 30 },
    { &MFVideoFormat_NV12, 1920, 1080, 60 },
};

/* The camera as the plug-in sees it. */
class Camera final : public IMFDeviceTransform, public IKsControl {
public:
    LONG refs = 1;
    int properties = 0;

    STDMETHODIMP QueryInterface(REFIID iid, void **out) override
    {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFDeviceTransform))
            *out = static_cast<IMFDeviceTransform *>(this);
        else if (iid == IID_IKsControl)
            *out = static_cast<IKsControl *>(this);
        else
            return *out = nullptr, E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override { return (ULONG)InterlockedDecrement(&refs); }

    STDMETHODIMP GetStreamCount(DWORD *in, DWORD *out) override { return *in = 0, *out = 1, S_OK; }
    STDMETHODIMP GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *out) override { return *out = 7, S_OK; }
    STDMETHODIMP GetOutputAvailableType(DWORD id, DWORD i, IMFMediaType **type) override
    {
        CHECK(id == 7, "stream %lu", (unsigned long)id);
        if (i >= ARRAYSIZE(kFormats))
            return MF_E_NO_MORE_TYPES;
        OK(MFCreateMediaType(type));
        OK((*type)->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        OK((*type)->SetGUID(MF_MT_SUBTYPE, *kFormats[i].subtype));
        OK(MFSetAttributeSize(*type, MF_MT_FRAME_SIZE, kFormats[i].width, kFormats[i].height));
        OK(MFSetAttributeRatio(*type, MF_MT_FRAME_RATE, kFormats[i].fps, 1));
        return S_OK;
    }
    STDMETHODIMP GetOutputStreamAttributes(DWORD, IMFAttributes **out) override
    {
        OK(MFCreateAttributes(out, 1));
        return (*out)->SetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, 4711);
    }
    STDMETHODIMP KsProperty(PKSPROPERTY, ULONG, void *, ULONG, ULONG *) override { return properties++, 0x5a5a; }
    STDMETHODIMP KsMethod(PKSMETHOD, ULONG, void *, ULONG, ULONG *) override { return S_OK; }
    STDMETHODIMP KsEvent(PKSEVENT, ULONG, void *, ULONG, ULONG *) override { return S_OK; }

    STDMETHODIMP InitializeTransform(IMFAttributes *) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputAvailableType(DWORD, DWORD, IMFMediaType **) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputCurrentType(DWORD, IMFMediaType **) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputStreamAttributes(DWORD, IMFAttributes **) override { return E_NOTIMPL; }
    STDMETHODIMP GetOutputCurrentType(DWORD, IMFMediaType **) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessInput(DWORD, IMFSample *, DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE, ULONG_PTR) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessOutput(DWORD, DWORD, MFT_OUTPUT_DATA_BUFFER *, DWORD *) override { return E_NOTIMPL; }
    STDMETHODIMP SetInputStreamState(DWORD, IMFMediaType *, DeviceStreamState, DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputStreamState(DWORD, DeviceStreamState *) override { return E_NOTIMPL; }
    STDMETHODIMP SetOutputStreamState(DWORD, IMFMediaType *, DeviceStreamState, DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP GetOutputStreamState(DWORD, DeviceStreamState *) override { return E_NOTIMPL; }
    STDMETHODIMP GetInputStreamPreferredState(DWORD, DeviceStreamState *, IMFMediaType **) override { return E_NOTIMPL; }
    STDMETHODIMP FlushInputStream(DWORD, DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP FlushOutputStream(DWORD, DWORD) override { return E_NOTIMPL; }
};

static IMFDeviceTransform *g_plugin;
static IMFMediaEventGenerator *g_events;
static IKsControl *g_control;
static HRESULT g_cameraAnswer = S_OK;
static volatile bool g_ignoreChanges;
static LONG g_ready, g_changes;

/* The camera service's own thread: takes the events, changes the camera when asked. */
static DWORD WINAPI Service(void *)
{
    IMFMediaEvent *event;

    while (SUCCEEDED(g_events->GetEvent(0, &event))) {
        MediaEventType type = MEUnknown;
        UINT32 id = 0;

        event->GetType(&type);
        if (type == METransformHaveOutput) {
            InterlockedIncrement(&g_ready);
        } else if (type == METransformInputStreamStateChanged && !g_ignoreChanges) {
            IMFMediaType *want = nullptr;
            DeviceStreamState state;

            OK(event->GetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, &id));
            CHECK(id == 7, "event for stream %u", id);
            OK(g_plugin->GetInputStreamPreferredState(id, &state, &want));
            InterlockedIncrement(&g_changes);
            OK(g_plugin->SetInputStreamState(id, want, state, (DWORD)g_cameraAnswer));
            if (want)
                want->Release();
        }
        event->Release();
    }
    return 0;
}

static ULONG ReadyCount()
{
    for (int i = 0; i < 200 && !InterlockedCompareExchange(&g_ready, 0, 0); i++)
        Sleep(1);
    return (ULONG)InterlockedExchange(&g_ready, 0);
}

static BYTE *g_face;
static UINT32 g_faceW, g_faceH;

/* A grey room; with a portrait of a given height at x, y when there is one. */
static void Paint(BYTE *y, BYTE *uv, UINT32 stride, UINT32 w, UINT32 h, int t, float fx, float fy, float size)
{
    for (UINT32 r = 0; r < h; r++)
        for (UINT32 c = 0; c < w; c++)
            y[r * stride + c] = (BYTE)(70 + c * 60 / w + ((c * 7 + r * 13 + (UINT32)t * 31) % 9));
    memset(uv, 128, (size_t)stride * (h / 2));
    if (!g_face || size <= 0)
        return;
    const UINT32 fh = (UINT32)(size * (float)h), fw = fh * g_faceW / g_faceH;

    for (UINT32 r = 0; r < fh; r++)
        for (UINT32 c = 0; c < fw; c++) {
            const UINT32 px = (UINT32)(fx * (float)w) + c, py = (UINT32)(fy * (float)h) + r;

            if (px < w && py < h)
                y[py * stride + px] = (BYTE)(16 + g_face[r * g_faceH / fh * g_faceW + c * g_faceW / fw] * 219 / 255);
        }
}

static IMFSample *Picture(UINT32 w, UINT32 h, bool twoD, LONGLONG time, int t, float fx, float fy, float size)
{
    IMFSample *sample;
    IMFMediaBuffer *buffer;
    IMF2DBuffer *b2 = nullptr;
    BYTE *y;
    LONG pitch = (LONG)w;

    if (twoD) {
        OK(MFCreate2DMediaBuffer(w, h, MFVideoFormat_NV12.Data1, FALSE, &buffer));
        OK(buffer->QueryInterface(__uuidof(IMF2DBuffer), (void **)&b2));
        OK(b2->Lock2D(&y, &pitch));
    } else {
        OK(MFCreateMemoryBuffer(w * h * 3 / 2, &buffer));
        OK(buffer->Lock(&y, nullptr, nullptr));
        OK(buffer->SetCurrentLength(w * h * 3 / 2));
    }
    Paint(y, y + (size_t)pitch * h, (UINT32)pitch, w, h, t, fx, fy, size);
    if (b2) {
        b2->Unlock2D();
        b2->Release();
    } else {
        buffer->Unlock();
    }
    OK(MFCreateSample(&sample));
    OK(sample->AddBuffer(buffer));
    OK(sample->SetSampleTime(time));
    OK(sample->SetSampleDuration(333333));
    OK(sample->SetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, (UINT32)t));
    buffer->Release();
    return sample;
}

/* A tightly packed copy. */
static BYTE *Bytes(IMFSample *sample, size_t *size)
{
    IMFMediaBuffer *buffer;
    BYTE *from, *copy;
    DWORD length;

    OK(sample->ConvertToContiguousBuffer(&buffer));
    OK(buffer->Lock(&from, nullptr, &length));
    copy = (BYTE *)malloc(length);
    memcpy(copy, from, length);
    buffer->Unlock();
    buffer->Release();
    *size = length;
    return copy;
}

static IMFSample *Take()
{
    MFT_OUTPUT_DATA_BUFFER out = {};
    DWORD status;
    HRESULT hr;

    out.dwStreamID = 7;
    hr = g_plugin->ProcessOutput(0, 1, &out, &status);
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
        return nullptr;
    OK(hr);
    return out.pSample;
}

/* In and out again; the time and the attributes must survive. */
static IMFSample *Through(IMFSample *in, double *ms)
{
    LARGE_INTEGER a, b, f;
    LONGLONG sent = 0, got = -1;
    UINT32 tagIn = 0, tagOut = 1;
    IMFSample *out;
    ULONG n;

    in->GetSampleTime(&sent);
    QueryPerformanceCounter(&a);
    OK(g_plugin->ProcessInput(7, in, 0));
    QueryPerformanceCounter(&b);
    QueryPerformanceFrequency(&f);
    if (ms)
        *ms = (double)(b.QuadPart - a.QuadPart) * 1e3 / (double)f.QuadPart;
    n = ReadyCount();
    CHECK(n == 1, "%lu pictures announced for one", (unsigned long)n);
    in->GetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, &tagIn);
    out = Take();
    CHECK(out, "no picture came out");
    if (!out)
        exit(1);
    out->GetSampleTime(&got);
    out->GetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, &tagOut);
    if (tagIn || tagOut != 1)
        CHECK(sent == got && tagIn == tagOut, "time or attributes changed");
    return out;
}

static HRESULT Property(ULONG id, ULONG flags, void *data, ULONG size, ULONG *returned)
{
    KSPROPERTY p = {};

    p.Set = kExtendedCameraControl;
    p.Id = id;
    p.Flags = flags;
    return g_control->KsProperty(&p, sizeof(p), data, size, returned);
}

struct WindowPayload {
    CameraPropertyHeader header;
    CameraWindowSetting window;
};
struct NoisePayload {
    CameraPropertyHeader header;
    ULONGLONG value;
};

static HRESULT SetWindow(ULONGLONG mode, LONG x, LONG y, LONG size)
{
    WindowPayload p = { { 1, kFilterScope, sizeof(p), 0, mode, 0 }, { x, y, size, 0 } };
    ULONG n;

    return Property(kPropertyDigitalWindow, KSPROPERTY_TYPE_SET, &p, sizeof(p), &n);
}
static HRESULT SetNoise(ULONGLONG mode)
{
    NoisePayload p = { { 1, kFilterScope, sizeof(p), 0, mode, 0 }, 0 };
    ULONG n;

    return Property(kPropertyVideoTemporalDenoising, KSPROPERTY_TYPE_SET, &p, sizeof(p), &n);
}

static HRESULT Start(DWORD format)
{
    IMFMediaType *type;
    HRESULT hr;

    OK(g_plugin->GetOutputAvailableType(7, format, &type));
    hr = g_plugin->SetOutputStreamState(7, type, DeviceStreamState_Run, 0);
    type->Release();
    return hr;
}

static void Switches()
{
    BYTE data[2048];
    ULONG n = 0;
    WindowPayload w;
    NoisePayload d;
    HRESULT hr;

    hr = Property(kPropertyDigitalWindow, KSPROPERTY_TYPE_GET, nullptr, 0, &n);
    CHECK(hr == HRESULT_FROM_WIN32(ERROR_MORE_DATA) && n == 48, "window size: 0x%08lx %lu", (unsigned long)hr, (unsigned long)n);
    OK(Property(kPropertyDigitalWindow, KSPROPERTY_TYPE_GET, &w, sizeof(w), &n));
    CHECK(w.header.Version == 1 && w.header.PinId == kFilterScope && w.header.Size == 48 && !w.header.Result &&
              !w.header.Flags && w.header.Capability == kWindowAutoFaceFraming && w.window.WindowSize == kOne,
          "window header");
    OK(Property(kPropertyVideoTemporalDenoising, KSPROPERTY_TYPE_GET, &d, sizeof(d), &n));
    CHECK(n == 40 && d.header.Flags == kDenoisingAuto && d.header.Capability == 7, "noise header");
    CHECK(FAILED(SetNoise(3)) && FAILED(SetNoise(0)), "bad noise value accepted");
    hr = Property(kPropertyDigitalWindowConfigCaps, KSPROPERTY_TYPE_GET, nullptr, 0, &n);
    CHECK(hr == HRESULT_FROM_WIN32(ERROR_MORE_DATA) && n == 32 + 8 + 3 * 40, "caps size %lu", (unsigned long)n);
    OK(Property(kPropertyDigitalWindowConfigCaps, KSPROPERTY_TYPE_GET, data, sizeof(data), &n));
    const CameraWindowCapsHeader *caps = (const CameraWindowCapsHeader *)(data + 32);
    const CameraWindowCaps *first = (const CameraWindowCaps *)(caps + 1);
    CHECK(caps->Count == 3 && caps->Size == 8 + 3 * 40 && first->ResolutionX == 1920 && first->ResolutionY == 1080, "caps");
    CHECK(FAILED(Property(kPropertyDigitalWindowConfigCaps, KSPROPERTY_TYPE_SET, data, sizeof(data), &n)), "caps can be set");
    OK(Property(kPropertyDigitalWindow, KSPROPERTY_TYPE_BASICSUPPORT, data, sizeof(ULONG), &n));
    CHECK(n == 4 && (*(ULONG *)data & 3) == 3, "support flags");
    CHECK(Property(5, KSPROPERTY_TYPE_GET, data, sizeof(data), &n) == 0x5a5a, "other properties must reach the driver");
}

/* The grey part, to look at. */
static void Save(const char *name, IMFSample *sample, UINT32 width, UINT32 height)
{
    size_t size;
    BYTE *p = Bytes(sample, &size);
    FILE *f = fopen(name, "wb");

    CHECK(f, "cannot write %s", name);
    if (f) {
        fprintf(f, "P5 %u %u 255\n", width, height);
        fwrite(p, 1, (size_t)width * height, f);
        fclose(f);
    }
    free(p);
}

/* Center Stage: a person on the right, then on the left. */
static void Follow(UINT32 width, UINT32 height)
{
    WindowPayload w;
    ULONG n;
    float seen[2] = {}, room[2] = {};

    if (!g_face) {
        printf("no portrait given: Center Stage not checked\n");
        return;
    }
    OK(SetWindow(kWindowAutoFaceFraming, 0, 0, 0));
    for (int t = 0; t < 240; t++) {
        const bool right = t < 120;
        IMFSample *in = Picture(width, height, true, 400000000ll + t * 333333ll, t, right ? .6f : .02f, .25f, .65f);
        IMFSample *out = Through(in, nullptr);

        if (t == 119 || t == 239)
            Save(right ? "center-stage-right.pgm" : "center-stage-left.pgm", out, width, height);
        out->Release();
        in->Release();
        if (t == 119 || t == 239) {
            OK(Property(kPropertyDigitalWindow, KSPROPERTY_TYPE_GET, &w, sizeof(w), &n));
            CHECK(w.header.Flags == kWindowAutoFaceFraming, "framing not on");
            seen[!right] = (float)w.window.OriginX / (float)kOne;
            printf("Center Stage, person %s: window x %.2f y %.2f size %.2f\n", right ? "right" : "left",
                   seen[!right], (float)w.window.OriginY / (float)kOne, (float)w.window.WindowSize / (float)kOne);
            room[!right] = (float)(kOne - w.window.WindowSize) / (float)kOne;
            CHECK(room[!right] > .1f, "no closer view");
        }
    }
    /* Both people stand nearer to the side than half a window: it must go all the way. */
    CHECK(seen[0] > room[0] - .01f && seen[1] < .01f, "the window did not follow");
    OK(SetWindow(kWindowManual, 0, 0, kOne));
}

static void Speed(DWORD format, const char *what)
{
    double sum = 0, worst = 0, ms;

    for (int t = 0; t < 40; t++) {
        IMFSample *in = Picture(kFormats[format].width, kFormats[format].height, true, 900000000ll + t * 333333ll, t, .4f, .3f, .4f);
        IMFSample *out = Through(in, &ms);

        out->Release();
        in->Release();
        if (t >= 10) {
            sum += ms;
            worst = ms > worst ? ms : worst;
        }
    }
    printf("%ux%u at %u, %s: %.2f ms a picture, longest %.2f\n", kFormats[format].width, kFormats[format].height,
           kFormats[format].fps, what, sum / 30, worst);
}

static DWORD WINAPI StopSoon(void *shutdown)
{
    Sleep(300);
    return (DWORD)((IMFShutdown *)shutdown)->Shutdown();
}

int main(int argc, char **argv)
{
    char path[MAX_PATH];
    Camera camera;
    IClassFactory *factory;
    IMFAttributes *attributes;
    IMFMediaType *type;
    IMFShutdown *shutdown;
    IUnknown *extra;
    HANDLE thread;
    DWORD ins, outs, id, id2, count = 0;
    size_t size, size2;

    if (argc > 4) {
        FILE *f = fopen(argv[2], "rb");

        g_faceW = (UINT32)atoi(argv[3]);
        g_faceH = (UINT32)atoi(argv[4]);
        g_face = (BYTE *)malloc((size_t)g_faceW * g_faceH);
        CHECK(f && fread(g_face, 1, (size_t)g_faceW * g_faceH, f) == (size_t)g_faceW * g_faceH, "cannot read %s", argv[2]);
        if (f)
            fclose(f);
    }
    snprintf(path, sizeof(path), "%s\\AuroraCameraMft.dll", argc > 1 ? argv[1] : ".");
    OK(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    OK(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    HMODULE dll = LoadLibraryA(path);
    CHECK(dll, "cannot load %s: %lu", path, (unsigned long)GetLastError());
    if (!dll)
        return 1;
    auto get = (HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, void **))(void *)GetProcAddress(dll, "DllGetClassObject");
    auto canUnload = (HRESULT(STDAPICALLTYPE *)())(void *)GetProcAddress(dll, "DllCanUnloadNow");
    CHECK(get(GUID_NULL, __uuidof(IClassFactory), (void **)&factory) == CLASS_E_CLASSNOTAVAILABLE, "wrong class accepted");
    OK(get(kPluginClsid, __uuidof(IClassFactory), (void **)&factory));
    OK(factory->CreateInstance(nullptr, __uuidof(IMFDeviceTransform), (void **)&g_plugin));
    CHECK(canUnload() == S_FALSE, "would unload while in use");

    /* What the camera service asks for. */
    OK(g_plugin->QueryInterface(__uuidof(IMFMediaEventGenerator), (void **)&g_events));
    OK(g_plugin->QueryInterface(IID_IKsControl, (void **)&g_control));
    OK(g_plugin->QueryInterface(__uuidof(IMFShutdown), (void **)&shutdown));
    const IID others[] = { __uuidof(IMFRealTimeClientEx), __uuidof(IMFSampleAllocatorControl) };
    for (const IID &iid : others) {
        OK(g_plugin->QueryInterface(iid, (void **)&extra));
        extra->Release();
    }

    CHECK(g_plugin->GetStreamCount(&ins, &outs) == MF_E_NOT_INITIALIZED, "usable before setup");
    OK(MFCreateAttributes(&attributes, 1));
    CHECK(FAILED(g_plugin->InitializeTransform(attributes)), "setup without a camera accepted");
    OK(attributes->SetUnknown(kConnectedFilterKsControl, static_cast<IKsControl *>(&camera)));
    OK(g_plugin->InitializeTransform(attributes));
    attributes->Release();
    OK(g_plugin->GetStreamCount(&ins, &outs));
    OK(g_plugin->GetStreamIDs(ins, &id, outs, &id2));
    CHECK(ins == 1 && outs == 1 && id == 7 && id2 == 7, "streams");
    OK(g_plugin->GetOutputStreamAttributes(7, &attributes));
    OK(attributes->GetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, (UINT32 *)&count));
    CHECK(count == 4711, "stream attributes lost");
    attributes->Release();
    for (count = 0; SUCCEEDED(g_plugin->GetOutputAvailableType(7, count, &type)); count++)
        type->Release();
    CHECK(count == ARRAYSIZE(kFormats), "%lu formats", (unsigned long)count);
    CHECK(g_plugin->GetOutputCurrentType(7, &type) == MF_E_TRANSFORM_TYPE_NOT_SET, "format before start");
    CHECK(g_plugin->GetOutputAvailableType(8, 0, &type) == MF_E_INVALIDSTREAMNUMBER, "unknown stream accepted");

    thread = CreateThread(nullptr, 0, Service, nullptr, 0, nullptr);
    Switches();
    CHECK(SetWindow(kWindowAutoFaceFraming, 0, 0, 0) == HRESULT_FROM_WIN32(ERROR_BAD_COMMAND), "window set while stopped");

    /* The camera refuses the first start: the program must hear it, and the next start must work. */
    g_cameraAnswer = E_ACCESSDENIED;
    CHECK(Start(1) == E_ACCESSDENIED, "the camera's error got lost");
    g_cameraAnswer = S_OK;
    OK(Start(1));
    CHECK(g_changes == 2, "%ld camera changes", (long)g_changes);
    OK(Start(1));
    CHECK(g_changes == 2, "camera changed although nothing differs");

    /* All off: not one byte may change, for both kinds of buffer. */
    OK(SetNoise(kDenoisingOff));
    for (int t = 0; t < 4; t++) {
        IMFSample *in = Picture(1920, 1080, t & 1, 10000000ll + t, t, .3f, .3f, .4f);
        BYTE *before = Bytes(in, &size);
        IMFSample *out = Through(in, nullptr);
        BYTE *after = Bytes(out, &size2);

        CHECK(size == size2 && !memcmp(before, after, size), "changed with everything off");
        free(before);
        free(after);
        in->Release();
        out->Release();
    }
    /* Noise filter: the first picture stays, then the noise goes down. */
    OK(SetNoise(kDenoisingAuto));
    for (int t = 0; t < 30; t++) {
        IMFSample *in = Picture(1920, 1080, t & 1, 20000000ll + t * 333333ll, t, .3f, .3f, 0);
        BYTE *before = Bytes(in, &size);
        IMFSample *out = Through(in, nullptr);
        BYTE *after = Bytes(out, &size2);

        if (t == 0)
            CHECK(!memcmp(before, after, size), "first picture changed");
        if (t == 29) {
            double a = 0, b = 0;

            for (UINT32 c = 401; c < 800; c++) {
                a += abs(before[540 * 1920 + c] - before[540 * 1920 + c - 1]);
                b += abs(after[540 * 1920 + c] - after[540 * 1920 + c - 1]);
            }
            printf("noise between neighbours: %.2f before, %.2f after\n", a / 399, b / 399);
            CHECK(b < a / 2, "the noise filter does nothing");
        }
        free(before);
        free(after);
        in->Release();
        out->Release();
    }

    CHECK(SetWindow(kWindowManual, kOne / 2, 0, kOne / 4 * 3) == E_INVALIDARG, "window over the edge accepted");
    CHECK(SetWindow(kWindowManual, 0, 0, kOne / 4) == E_INVALIDARG, "too small a window accepted");
    Speed(1, "noise filter");
    OK(SetWindow(kWindowAutoFaceFraming, 0, 0, 0));
    Speed(1, "noise filter and Center Stage");
    OK(SetWindow(kWindowManual, 0, 0, kOne));
    Follow(1920, 1080);

    /* Another size while running, then 60 pictures a second. */
    OK(Start(2));
    Follow(1280, 720);
    OK(Start(4));
    OK(SetWindow(kWindowAutoFaceFraming, 0, 0, 0));
    Speed(4, "Center Stage");
    OK(SetWindow(kWindowManual, 0, 0, kOne));

    /* RGB32 stays as it is. */
    OK(Start(0));
    {
        IMFSample *in;
        IMFMediaBuffer *buffer;
        BYTE *p;

        OK(MFCreateMemoryBuffer(1280 * 720 * 4, &buffer));
        OK(buffer->Lock(&p, nullptr, nullptr));
        for (int i = 0; i < 1280 * 720 * 4; i++)
            p[i] = (BYTE)(i * 7);
        buffer->Unlock();
        OK(buffer->SetCurrentLength(1280 * 720 * 4));
        OK(MFCreateSample(&in));
        OK(in->AddBuffer(buffer));
        OK(in->SetSampleTime(0));
        BYTE *before = Bytes(in, &size);
        IMFSample *out = Through(in, nullptr);
        BYTE *after = Bytes(out, &size2);
        CHECK(size == size2 && !memcmp(before, after, size), "RGB32 changed");
        free(before);
        free(after);
        out->Release();
        in->Release();
        buffer->Release();
    }

    /* Nothing old may come out after a flush or a stop, and a late picture is swallowed. */
    OK(Start(3));
    IMFSample *late = Picture(640, 480, true, 1, 1, 0, 0, 0);
    OK(g_plugin->ProcessInput(7, late, 0));
    OK(g_plugin->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0));
    CHECK(!Take(), "a picture survived the flush");
    OK(g_plugin->ProcessInput(7, late, 0));
    OK(g_plugin->SetOutputStreamState(7, nullptr, DeviceStreamState_Stop, 0));
    CHECK(!Take(), "a picture survived the stop");
    OK(g_plugin->ProcessInput(7, late, 0));
    CHECK(!Take(), "a picture after the stop");
    late->Release();
    ReadyCount();

    /* The service goes away in the middle of a change: the plug-in must come back at once. */
    g_ignoreChanges = true;
    HANDLE stopper = CreateThread(nullptr, 0, StopSoon, shutdown, 0, nullptr);
    const ULONGLONG t0 = GetTickCount64();
    const HRESULT hr = Start(1);
    CHECK(hr == MF_E_SHUTDOWN && GetTickCount64() - t0 < 3000, "shutdown during a change: 0x%08lx", (unsigned long)hr);
    WaitForSingleObject(stopper, 5000);
    CHECK(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0, "events still open after shutdown");
    CHECK(g_plugin->GetStreamCount(&ins, &outs) == MF_E_SHUTDOWN, "usable after shutdown");

    shutdown->Release();
    g_control->Release();
    g_events->Release();
    CHECK(g_plugin->Release() == 0, "plug-in still referenced");
    CHECK(canUnload() == S_OK, "cannot unload at the end");
    CHECK(camera.refs == 1, "camera still referenced %ld times", (long)camera.refs);
    CloseHandle(stopper);
    CloseHandle(thread);
    MFShutdown();
    if (g_bad)
        printf("%d problems\n", g_bad);
    else
        printf("camera plug-in: all checks passed\n");
    return g_bad ? 1 : 0;
}
