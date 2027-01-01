/* SPDX-License-Identifier: MIT */
/*
 * Uses the Apple cameras the way a Windows program does: through Media
 * Foundation and the camera service, with its switches for the picture.
 *
 *     camera-app-test.exe FOLDER plain|effects
 *
 * plain: the driver alone; effects: with AuroraCameraMft.dll.
 *
 * What can go wrong and is checked here: a camera is missing or cannot be
 * opened; a format gives no, black or too few pictures; the service refuses the
 * plug-in; the switches do not reach it; the noise filter, a fixed window or
 * automatic framing does nothing; the camera does not come back after a stop.
 * The pictures stay in FOLDER, to look at. Exit code: number of failed checks.
 */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <io.h>
#include <math.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "../effects/device-transform.h"

#ifndef __IMFExtendedCameraControl_INTERFACE_DEFINED__
#define __IMFExtendedCameraControl_INTERFACE_DEFINED__
MIDL_INTERFACE("38E33520-FCA1-4845-A27A-68B7C6AB3789")
IMFExtendedCameraControl : public IUnknown {
    virtual ULONGLONG STDMETHODCALLTYPE GetCapabilities() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetFlags(ULONGLONG flags) = 0;
    virtual ULONGLONG STDMETHODCALLTYPE GetFlags() = 0;
    virtual HRESULT STDMETHODCALLTYPE LockPayload(BYTE **payload, ULONG *size) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnlockPayload() = 0;
    virtual HRESULT STDMETHODCALLTYPE CommitSettings() = 0;
};
__CRT_UUID_DECL(IMFExtendedCameraControl, 0x38e33520, 0xfca1, 0x4845, 0xa2, 0x7a, 0x68, 0xb7, 0xc6, 0xab, 0x37, 0x89)
#endif

#ifndef __IMFExtendedCameraController_INTERFACE_DEFINED__
#define __IMFExtendedCameraController_INTERFACE_DEFINED__
MIDL_INTERFACE("B91EBFEE-CA03-4AF4-8A82-A31752F4A0FC")
IMFExtendedCameraController : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetExtendedCameraControl(DWORD stream, ULONG property, IMFExtendedCameraControl **control) = 0;
};
__CRT_UUID_DECL(IMFExtendedCameraController, 0xb91ebfee, 0xca03, 0x4af4, 0x8a, 0x82, 0xa3, 0x17, 0x52, 0xf4, 0xa0, 0xfc)
#endif

static const DWORD kVideo = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
static const DWORD kWholeCamera = 0xffffffffu; /* MF_CAPTURE_ENGINE_MEDIASOURCE */
static const LONG kOne = 1 << 24;

static FILE *g_log;
static const char *g_folder;
static const char *g_call = "";
static int g_failed;
static char g_step[160];
static volatile LONG64 g_deadline;

static void Say(const char *format, ...)
{
    char line[512];
    va_list args;

    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    puts(line);
    fflush(stdout);
    if (g_log) {
        fprintf(g_log, "%s\n", line);
        fflush(g_log);
        FlushFileBuffers((HANDLE)_get_osfhandle(_fileno(g_log)));
    }
}

static bool Check(bool ok, const char *format, ...)
{
    char line[400];
    va_list args;

    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    Say("%s  %s", ok ? "PASS" : "FAIL", line);
    g_failed += !ok;
    return ok;
}

/* The camera calls have no time limit of their own. */
static void Step(int seconds, const char *format, ...)
{
    va_list args;

    InterlockedExchange64(&g_deadline, 0);
    va_start(args, format);
    vsnprintf(g_step, sizeof(g_step), format, args);
    va_end(args);
    InterlockedExchange64(&g_deadline, (LONG64)GetTickCount64() + seconds * 1000);
}

static DWORD WINAPI TimeLimit(void *)
{
    for (;;) {
        const LONG64 end = InterlockedCompareExchange64(&g_deadline, 0, 0);

        if (end && (LONG64)GetTickCount64() > end) {
            Say("FAIL  no answer: %s", g_step);
            TerminateProcess(GetCurrentProcess(), 99);
        }
        Sleep(100);
    }
    return 0;
}

struct Picture {
    BYTE *bytes;
    DWORD size;
    LONGLONG time;
};

static HRESULT Read(IMFSourceReader *reader, Picture *p)
{
    *p = {};
    for (;;) {
        IMFSample *sample = nullptr;
        IMFMediaBuffer *buffer;
        DWORD flags = 0, length = 0;
        BYTE *from;
        HRESULT hr = reader->ReadSample(kVideo, 0, nullptr, &flags, &p->time, &sample);

        if (FAILED(hr))
            return hr;
        if (!sample) {
            if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))
                return MF_E_END_OF_STREAM;
            continue;
        }
        hr = sample->ConvertToContiguousBuffer(&buffer);
        sample->Release();
        if (FAILED(hr))
            return hr;
        hr = buffer->Lock(&from, nullptr, &length);
        if (SUCCEEDED(hr)) {
            p->bytes = (BYTE *)malloc(length);
            p->size = length;
            if (p->bytes)
                memcpy(p->bytes, from, length);
            else
                hr = E_OUTOFMEMORY;
            buffer->Unlock();
        }
        buffer->Release();
        return hr;
    }
}

/* Grey (8 bit) or RGB32, both top row first. */
static void Save(const char *name, const BYTE *bytes, UINT32 width, UINT32 height, int bits)
{
    char path[MAX_PATH];
    const DWORD palette = bits == 8 ? 1024 : 0;
    BITMAPFILEHEADER file = {};
    BITMAPINFOHEADER info = {};
    FILE *f;

    snprintf(path, sizeof(path), "%s\\%s", g_folder, name);
    f = fopen(path, "wb");
    if (!f) {
        Say("cannot write %s", path);
        return;
    }
    file.bfType = 0x4d42;
    file.bfOffBits = sizeof(file) + sizeof(info) + palette;
    file.bfSize = file.bfOffBits + width * height * (DWORD)bits / 8;
    info.biSize = sizeof(info);
    info.biWidth = (LONG)width;
    info.biHeight = -(LONG)height;
    info.biPlanes = 1;
    info.biBitCount = (WORD)bits;
    fwrite(&file, sizeof(file), 1, f);
    fwrite(&info, sizeof(info), 1, f);
    for (DWORD i = 0; i < palette / 4; i++) {
        const BYTE c[4] = { (BYTE)i, (BYTE)i, (BYTE)i, 0 };

        fwrite(c, 4, 1, f);
    }
    fwrite(bytes, 1, (size_t)width * height * (size_t)bits / 8, f);
    fclose(f);
}

static void SaveRaw(const char *name, const BYTE *bytes, size_t size)
{
    char path[MAX_PATH];
    FILE *f;

    snprintf(path, sizeof(path), "%s\\%s", g_folder, name);
    f = fopen(path, "wb");
    if (!f) {
        Say("cannot write %s", path);
        return;
    }
    fwrite(bytes, 1, size, f);
    fclose(f);
}

static HRESULT Use(IMFSourceReader *reader, DWORD index, GUID *subtype, UINT32 *w, UINT32 *h, double *fps)
{
    IMFMediaType *type;
    UINT32 n = 0, d = 1;
    HRESULT hr = reader->GetNativeMediaType(kVideo, index, &type);

    if (FAILED(hr))
        return hr;
    type->GetGUID(MF_MT_SUBTYPE, subtype);
    MFGetAttributeSize(type, MF_MT_FRAME_SIZE, w, h);
    MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &n, &d);
    *fps = d ? (double)n / d : 0;
    hr = reader->SetCurrentMediaType(kVideo, nullptr, type);
    type->Release();
    return hr;
}

static void Format(IMFSourceReader *reader, const char *camera, DWORD index)
{
    GUID subtype = {};
    UINT32 w = 0, h = 0;
    double fps = 0, sum = 0, got;
    LONGLONG first = 0, last = 0;
    HRESULT hr;
    BYTE lowest = 255, highest = 0;
    size_t samples = 0;
    char name[32], file[64];

    Step(25, "%s, format %lu", camera, (unsigned long)index);
    hr = Use(reader, index, &subtype, &w, &h, &fps);
    snprintf(name, sizeof(name), "%s", subtype == MFVideoFormat_NV12 ? "NV12" : subtype == MFVideoFormat_RGB32 ? "RGB32" : "?");
    if (FAILED(hr)) {
        Check(false, "%s %s %ux%u at %.0f: refused, 0x%08lx", camera, name, w, h, fps, (unsigned long)hr);
        return;
    }
    const DWORD want = subtype == MFVideoFormat_NV12 ? w * h * 3 / 2 : w * h * 4;
    const int skip = 12, count = fps > 45 ? 90 : 45;

    for (int i = 0; i < skip + count; i++) {
        Picture p;

        hr = Read(reader, &p);
        if (FAILED(hr) || p.size != want) {
            Check(false, "%s %s %ux%u at %.0f: picture %d, 0x%08lx, %lu bytes instead of %lu", camera, name, w, h, fps, i,
                  (unsigned long)hr, (unsigned long)p.size, (unsigned long)want);
            free(p.bytes);
            return;
        }
        if (i == skip)
            first = p.time;
        last = p.time;
        if (i == skip + count - 1) {
            for (size_t b = 1; b < (size_t)w * h; b += 97) {
                const BYTE v = p.bytes[b];

                sum += v;
                samples++;
                lowest = v < lowest ? v : lowest;
                highest = v > highest ? v : highest;
            }
            if (subtype == MFVideoFormat_RGB32) {
                snprintf(file, sizeof(file), "%s colour %ux%u.bmp", camera, w, h);
                Save(file, p.bytes, w, h, 32);
            } else if (w >= 1920) {
                snprintf(file, sizeof(file), "%s grey %ux%u at %.0f.bmp", camera, w, h, fps);
                Save(file, p.bytes, w, h, 8);
            }
        }
        free(p.bytes);
    }
    got = last > first ? (count - 1) * 1e7 / (double)(last - first) : 0;
    /* In a dark room the camera takes its time for each picture, 15 a second in every mode, the 60 ones too: a note, not an error. */
    Check(got > (fps < 30 ? fps : 30) * .3 && highest > lowest + 4, "%s %s %ux%u at %.0f: %.1f pictures a second%s, brightness %.0f (%u to %u)",
          camera, name, w, h, fps, got, got < fps * .9 ? " (SLOW)" : "", sum / (double)samples, lowest, highest);
}

/*
 * The camera's switches. The source gives them out only as a service: asked
 * through IMFSourceReader::GetServiceForStream with GUID_NULL, which is a plain
 * QueryInterface, it says that there are none. g_call is the call that failed.
 */
static HRESULT Control(IMFMediaSource *source, ULONG property, IMFExtendedCameraControl **control)
{
    IMFExtendedCameraController *controller = nullptr;
    IMFGetService *service = nullptr;
    HRESULT hr;

    *control = nullptr;
    g_call = "IMFGetService";
    hr = source->QueryInterface(IID_PPV_ARGS(&service));
    if (SUCCEEDED(hr)) {
        g_call = "GetService";
        hr = service->GetService(GUID_NULL, __uuidof(IMFExtendedCameraController), (void **)&controller);
        service->Release();
    }
    if (SUCCEEDED(hr)) {
        g_call = "GetExtendedCameraControl";
        hr = controller->GetExtendedCameraControl(kWholeCamera, property, control);
        controller->Release();
    }
    return hr;
}

static const char *At(HRESULT hr)
{
    static char text[64];

    snprintf(text, sizeof(text), FAILED(hr) ? "0x%08lx from %s" : "0x%08lx", (unsigned long)hr, g_call);
    return text;
}

/* The same question without that service, as a driver gets it: for the log, to tell where a refusal comes from. */
static void AskDirectly(IMFMediaSource *source, const char *camera)
{
    struct {
        CameraPropertyHeader header;
        CameraWindowSetting window;
    } answer = {};
    KSPROPERTY property = {};
    IKsControl *control = nullptr;
    ULONG returned = 0;
    HRESULT hr = source->QueryInterface(IID_IKsControl, (void **)&control);

    if (FAILED(hr)) {
        Say("      %s, asked directly: no IKsControl, 0x%08lx", camera, (unsigned long)hr);
        return;
    }
    property.Set = kExtendedCameraControl;
    property.Id = kPropertyDigitalWindow;
    property.Flags = KSPROPERTY_TYPE_GET;
    answer.header.Version = 1;
    answer.header.PinId = kFilterScope;
    answer.header.Size = sizeof(answer);
    hr = control->KsProperty(&property, sizeof(property), &answer, sizeof(answer), &returned);
    control->Release();
    Say("      %s, asked directly for its window: 0x%08lx, %lu bytes, can do 0x%llx, does 0x%llx", camera, (unsigned long)hr,
        (unsigned long)returned, answer.header.Capability, answer.header.Flags);
}

static HRESULT Set(IMFMediaSource *source, ULONG property, ULONGLONG flags, const CameraWindowSetting *window)
{
    IMFExtendedCameraControl *control;
    HRESULT hr = Control(source, property, &control);
    BYTE *payload;
    ULONG size;

    if (FAILED(hr))
        return hr;
    if (window && SUCCEEDED(control->LockPayload(&payload, &size))) {
        if (size >= sizeof(*window))
            memcpy(payload + size - sizeof(*window), window, sizeof(*window));
        control->UnlockPayload();
    }
    g_call = "SetFlags";
    hr = control->SetFlags(flags);
    if (SUCCEEDED(hr)) {
        g_call = "CommitSettings";
        hr = control->CommitSettings();
    }
    control->Release();
    return hr;
}

static HRESULT Window(IMFMediaSource *source, ULONGLONG *flags, CameraWindowSetting *window)
{
    IMFExtendedCameraControl *control;
    HRESULT hr = Control(source, kPropertyDigitalWindow, &control);
    BYTE *payload;
    ULONG size;

    if (FAILED(hr))
        return hr;
    *flags = control->GetFlags();
    g_call = "LockPayload";
    hr = control->LockPayload(&payload, &size);
    if (SUCCEEDED(hr)) {
        if (size >= sizeof(*window))
            memcpy(window, payload + size - sizeof(*window), sizeof(*window));
        else
            hr = E_UNEXPECTED;
        control->UnlockPayload();
    }
    control->Release();
    return hr;
}

/* The mean of the last pictures (w * h grey, free it) and the change from one to the next. */
static BYTE *Average(IMFSourceReader *reader, UINT32 w, UINT32 h, int skip, int count, double *change)
{
    const size_t n = (size_t)w * h;
    UINT32 *sum = (UINT32 *)calloc(n, sizeof(*sum));
    BYTE *mean = (BYTE *)malloc(n), *before = nullptr;
    double all = 0;

    for (int i = 0; i < skip + count; i++) {
        Picture p;

        if (FAILED(Read(reader, &p)) || p.size < n) {
            free(p.bytes);
            free(before);
            free(sum);
            free(mean);
            return nullptr;
        }
        if (i < skip) {
            free(p.bytes);
            continue;
        }
        if (before) {
            ULONGLONG d = 0;

            for (size_t b = 0; b < n; b++)
                d += (ULONGLONG)abs(p.bytes[b] - before[b]);
            all += (double)d / (double)n;
        }
        for (size_t b = 0; b < n; b++)
            sum[b] += p.bytes[b];
        free(before);
        before = p.bytes;
    }
    for (size_t b = 0; b < n; b++)
        mean[b] = (BYTE)(sum[b] / (UINT32)count);
    free(before);
    free(sum);
    if (change)
        *change = all / (count - 1);
    return mean;
}

/* After a start the camera looks for its exposure for some seconds. The comparisons below need a picture that stands still. */
static void Settle(IMFSourceReader *reader, UINT32 w, UINT32 h)
{
    double before = -1000, now = 0;
    int still = 0, blocks = 0;

    while (still < 2 && blocks < 20) {
        BYTE *mean = Average(reader, w, h, 7, 3, nullptr);
        double sum = 0;

        if (!mean)
            return;
        for (size_t b = 0; b < (size_t)w * h; b++)
            sum += mean[b];
        free(mean);
        now = sum / ((double)w * h);
        still = fabs(now - before) < .5 ? still + 1 : 0;
        before = now;
        blocks++;
    }
    Say("      brightness %.1f after %d pictures%s", now, blocks * 10, still < 2 ? ", STILL CHANGING" : "");
}

static void Effects(IMFMediaSource *source, IMFSourceReader *reader)
{
    const UINT32 w = 1920, h = 1080;
    const CameraWindowSetting full = { 0, 0, kOne, 0 }, middle = { kOne / 4, kOne / 4, kOne / 2, 0 };
    CameraWindowSetting now = {};
    ULONGLONG flags = 0;
    double noisy = 0, quiet = 0, same = 0, other = 0, moved = 0;
    HRESULT hr = E_FAIL;

    Step(25, "start for the effects");
    for (DWORD i = 0;; i++) {
        IMFMediaType *type;
        GUID subtype;
        UINT32 tw, th, n, d;

        if (FAILED(reader->GetNativeMediaType(kVideo, i, &type)))
            break;
        type->GetGUID(MF_MT_SUBTYPE, &subtype);
        MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &tw, &th);
        MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &n, &d);
        if (subtype == MFVideoFormat_NV12 && tw == w && th == h && n == 30 * d)
            hr = reader->SetCurrentMediaType(kVideo, nullptr, type);
        type->Release();
        if (SUCCEEDED(hr))
            break;
    }
    free(Average(reader, w, h, 0, 5, nullptr));
    if (!Check(SUCCEEDED(hr), "NV12 1920x1080 at 30 for the effects: 0x%08lx", (unsigned long)hr))
        return;

    Step(25, "brightness for the effects");
    Settle(reader, w, h);

    Step(25, "noise filter");
    hr = Set(source, kPropertyVideoTemporalDenoising, kDenoisingOff, nullptr);
    Check(SUCCEEDED(hr), "noise filter off: %s", At(hr));
    hr = Set(source, kPropertyDigitalWindow, kWindowManual, &full);
    Check(SUCCEEDED(hr), "whole view: %s", At(hr));
    BYTE *plain = Average(reader, w, h, 15, 15, &noisy);
    hr = Set(source, kPropertyVideoTemporalDenoising, kDenoisingOn, nullptr);
    Check(SUCCEEDED(hr), "noise filter on: %s", At(hr));
    BYTE *clean = Average(reader, w, h, 30, 15, &quiet);
    if (plain && clean) {
        Check(quiet < noisy * .7, "change from picture to picture: %.2f without the noise filter, %.2f with it", noisy, quiet);
        Save("effects whole view.bmp", clean, w, h, 8);
    }
    {
        Picture snap;
        if (SUCCEEDED(Read(reader, &snap)) && snap.bytes) {
            SaveRaw("effects-facetime-whole.nv12", snap.bytes, snap.size);
            free(snap.bytes);
        }
    }

    Step(25, "fixed window");
    hr = Set(source, kPropertyDigitalWindow, kWindowManual, &middle);
    Check(SUCCEEDED(hr), "window on the middle: %s", At(hr));
    BYTE *closer = Average(reader, w, h, 15, 5, nullptr);
    /* The whole view once more: the enlarged one is compared with the mean of before and after. */
    hr = Set(source, kPropertyDigitalWindow, kWindowManual, &full);
    BYTE *again = Average(reader, w, h, 15, 5, nullptr);
    if (Check(SUCCEEDED(hr) && clean && closer && again, "pictures before, in and after the window: 0x%08lx", (unsigned long)hr)) {
        for (size_t b = 0; b < (size_t)w * h; b++) {
            moved += abs(clean[b] - again[b]);
            clean[b] = (BYTE)((clean[b] + again[b] + 1) / 2);
        }
        moved /= (double)w * h;
        for (UINT32 y = 0; y < h / 2; y++)
            for (UINT32 x = 0; x < w / 2; x++) {
                const BYTE *c = closer + (size_t)y * 2 * w + x * 2;
                const int v = (c[0] + c[1] + c[w] + c[w + 1] + 2) / 4;

                same += abs(v - clean[(size_t)(y + h / 4) * w + x + w / 4]);
                other += abs(v - clean[(size_t)y * 2 * w + x * 2]);
            }
        same /= w / 2 * (h / 2);
        other /= w / 2 * (h / 2);
        Check(same < other * .6, "middle of the view, enlarged: differs by %.1f from the middle, by %.1f from the whole view; the view itself changed by %.1f",
              same, other, moved);
        Save("effects window.bmp", closer, w, h, 8);
    }

    hr = Set(source, kPropertyDigitalWindow, kWindowAutoFaceFraming, nullptr);
    Check(SUCCEEDED(hr), "automatic framing on: %s", At(hr));
    Say("      now move a little to the left and to the right for 10 seconds");
    for (int second = 1; second <= 10; second++) {
        Step(15, "automatic framing");
        BYTE *mean = Average(reader, w, h, 29, 1, nullptr);

        hr = Window(source, &flags, &now);
        Say("      %2d s: window x %.2f y %.2f size %.2f", second, now.OriginX / (double)kOne, now.OriginY / (double)kOne,
            now.WindowSize / (double)kOne);
        if (mean && second == 10) {
            Save("effects automatic framing.bmp", mean, w, h, 8);
            Picture snap;
            if (SUCCEEDED(Read(reader, &snap)) && snap.bytes) {
                SaveRaw("effects-facetime-centerstage.nv12", snap.bytes, snap.size);
                free(snap.bytes);
            }
        }
        free(mean);
    }
    Check(SUCCEEDED(hr) && flags == kWindowAutoFaceFraming && now.WindowSize < kOne, "automatic framing gives a closer view: %s, mode %llu",
          At(hr), flags);
    /* Nobody in the view: the middle at 1.5x. */
    if (labs(now.OriginX - kOne / 6) < kOne / 200 && labs(now.WindowSize - kOne / 3 * 2) < kOne / 200)
        Say("NOTE  no face was found at the end");
    hr = Set(source, kPropertyDigitalWindow, kWindowManual, &full);
    Check(SUCCEEDED(hr), "whole view again: %s", At(hr));
    Set(source, kPropertyVideoTemporalDenoising, kDenoisingAuto, nullptr);
    free(plain);
    free(clean);
    free(closer);
    free(again);
}

static void DeskViewEffects(IMFMediaSource *source, IMFSourceReader *reader)
{
    const UINT32 w = 1920, h = 1440;
    const CameraWindowSetting full = { 0, 0, kOne, 0 }, middle = { kOne / 4, kOne / 4, kOne / 2, 0 };
    HRESULT hr = E_FAIL;

    Step(25, "start for Desk View effects");
    for (DWORD i = 0;; i++) {
        IMFMediaType *type;
        GUID subtype;
        UINT32 tw, th;

        if (FAILED(reader->GetNativeMediaType(kVideo, i, &type)))
            break;
        type->GetGUID(MF_MT_SUBTYPE, &subtype);
        MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &tw, &th);
        if (subtype == MFVideoFormat_NV12 && tw == w && th == h)
            hr = reader->SetCurrentMediaType(kVideo, nullptr, type);
        type->Release();
        if (SUCCEEDED(hr))
            break;
    }
    if (!Check(SUCCEEDED(hr), "Desk View NV12 1920x1440 for effects: 0x%08lx", (unsigned long)hr))
        return;

    free(Average(reader, w, h, 0, 5, nullptr));
    Step(25, "Desk View brightness settle");
    Settle(reader, w, h);

    Step(25, "Desk View wide capture");
    Check(FAILED(Set(source, kPropertyDigitalWindow, kWindowAutoFaceFraming, nullptr)),
          "Desk View refuses automatic face framing");
    hr = Set(source, kPropertyVideoTemporalDenoising, kDenoisingOn, nullptr);
    Check(SUCCEEDED(hr), "Desk View noise filter on: %s", At(hr));
    hr = Set(source, kPropertyDigitalWindow, kWindowManual, &full);
    Check(SUCCEEDED(hr), "Desk View whole view: %s", At(hr));

    BYTE *wide = Average(reader, w, h, 20, 10, nullptr);
    if (wide)
        Save("effects desk view.bmp", wide, w, h, 8);
    {
        Picture snap;
        if (SUCCEEDED(Read(reader, &snap)) && snap.bytes) {
            SaveRaw("effects-deskview-1920x1440.nv12", snap.bytes, snap.size);
            free(snap.bytes);
        }
    }

    Step(25, "Desk View manual 2x zoom");
    hr = Set(source, kPropertyDigitalWindow, kWindowManual, &middle);
    Check(SUCCEEDED(hr), "Desk View 2x zoom: %s", At(hr));
    BYTE *zoomed = Average(reader, w, h, 15, 5, nullptr);
    if (zoomed)
        Save("effects desk view zoom.bmp", zoomed, w, h, 8);
    {
        Picture snap;
        if (SUCCEEDED(Read(reader, &snap)) && snap.bytes) {
            SaveRaw("effects-deskview-zoom.nv12", snap.bytes, snap.size);
            free(snap.bytes);
        }
    }
    hr = Set(source, kPropertyDigitalWindow, kWindowManual, &full);
    Check(SUCCEEDED(hr), "Desk View whole view restored: %s", At(hr));
    BYTE *again = Average(reader, w, h, 15, 5, nullptr);
    if (Check(wide && zoomed && again, "Desk View pictures before, in and after zoom")) {
        double same = 0, other = 0;
        for (size_t b = 0; b < (size_t)w * h; b++)
            wide[b] = (BYTE)((wide[b] + again[b] + 1) / 2);
        for (UINT32 y = 0; y < h / 2; y++)
            for (UINT32 x = 0; x < w / 2; x++) {
                const BYTE *c = zoomed + (size_t)y * 2 * w + x * 2;
                const int v = (c[0] + c[1] + c[w] + c[w + 1] + 2) / 4;
                same += abs(v - wide[(size_t)(y + h / 4) * w + x + w / 4]);
                other += abs(v - wide[(size_t)y * 2 * w + x * 2]);
            }
        same /= (double)(w / 2) * (h / 2);
        other /= (double)(w / 2) * (h / 2);
        Check(same < other * .75, "Desk View 2x zoom matches centre (diff %.1f vs whole %.1f)", same, other);
    }
    Set(source, kPropertyVideoTemporalDenoising, kDenoisingAuto, nullptr);
    free(wide);
    free(zoomed);
    free(again);
}

static void Test(IMFActivate *device, const char *camera, bool effects, bool main)
{
    IMFMediaSource *source = nullptr;
    IMFSourceReader *reader = nullptr;
    IMFAttributes *attributes = nullptr;
    IMFExtendedCameraControl *control = nullptr;
    IMFMediaType *type;
    HRESULT hr;

    Step(30, "opening %s", camera);
    hr = device->ActivateObject(__uuidof(IMFMediaSource), (void **)&source);
    if (!Check(SUCCEEDED(hr), "%s: the camera service opens it: 0x%08lx", camera, (unsigned long)hr))
        goto out;
    hr = MFCreateAttributes(&attributes, 1);
    if (SUCCEEDED(hr))
        hr = attributes->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, TRUE);
    if (SUCCEEDED(hr))
        hr = MFCreateSourceReaderFromMediaSource(source, attributes, &reader);
    if (!Check(SUCCEEDED(hr), "%s opens: 0x%08lx", camera, (unsigned long)hr))
        goto out;

    AskDirectly(source, camera);
    hr = Control(source, kPropertyDigitalWindow, &control);
    if (main && effects) {
        const ULONGLONG can = control ? control->GetCapabilities() : 0;

        Check(SUCCEEDED(hr) && can == kWindowAutoFaceFraming, "the camera service uses the plug-in: %s, can do 0x%llx", At(hr), can);
    } else if (!main && effects) {
        const ULONGLONG can = control ? control->GetCapabilities() : ~0ULL;

        Check(SUCCEEDED(hr) && can == kWindowManual,
              "Desk View window control via plug-in: %s (caps 0x%llx)", At(hr), can);
        IMFExtendedCameraControl *noiseCtl = nullptr;
        HRESULT hrNoise = Control(source, kPropertyVideoTemporalDenoising, &noiseCtl);
        const ULONGLONG ncan = noiseCtl ? noiseCtl->GetCapabilities() : 0;

        Check(SUCCEEDED(hrNoise) && ncan == (kDenoisingAuto | kDenoisingOn | kDenoisingOff),
              "Desk View noise control via plug-in: %s (caps 0x%llx)", At(hrNoise), ncan);
        if (noiseCtl)
            noiseCtl->Release();
    } else {
        /* A source that cannot even be asked says nothing about the plug-in. */
        Check(FAILED(hr) && strcmp(g_call, "IMFGetService"), "%s: no plug-in, as expected (%s)", camera, At(hr));
    }
    if (control)
        control->Release();

    for (DWORD i = 0; SUCCEEDED(reader->GetNativeMediaType(kVideo, i, &type)); i++) {
        type->Release();
        Format(reader, camera, i);
    }
    if (main && effects)
        Effects(source, reader);
    else if (!main && effects)
        DeskViewEffects(source, reader);
out:
    Step(30, "closing %s", camera);
    if (reader)
        reader->Release();
    if (attributes)
        attributes->Release();
    if (source) {
        source->Shutdown();
        source->Release();
    }
    device->ShutdownObject();
}

int main(int argc, char **argv)
{
    IMFAttributes *attributes;
    IMFActivate **devices = nullptr;
    UINT32 count = 0;
    char path[MAX_PATH];
    int cameras = 0;
    HRESULT hr;

    if (argc < 3 || (strcmp(argv[2], "plain") && strcmp(argv[2], "effects"))) {
        puts("usage: camera-app-test.exe FOLDER plain|effects");
        return 2;
    }
    g_folder = argv[1];
    snprintf(path, sizeof(path), "%s\\camera-app-test-%s.txt", g_folder, argv[2]);
    g_log = fopen(path, "w");
    CloseHandle(CreateThread(nullptr, 0, TimeLimit, nullptr, 0, nullptr));
    Step(30, "looking for cameras");
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (SUCCEEDED(hr))
        hr = MFCreateAttributes(&attributes, 1);
    if (SUCCEEDED(hr))
        hr = attributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (SUCCEEDED(hr))
        hr = MFEnumDeviceSources(attributes, &devices, &count);
    Check(SUCCEEDED(hr) && count, "%u cameras: 0x%08lx", count, (unsigned long)hr);
    for (UINT32 i = 0; i < count; i++) {
        WCHAR wide[128] = L"";
        char name[128];

        devices[i]->GetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, wide, 128, nullptr);
        WideCharToMultiByte(CP_UTF8, 0, wide, -1, name, sizeof(name), nullptr, nullptr);
        Say("      camera %u%s: %s", i + 1, i ? "" : " (the first one, which many programs take)", name);
    }
    for (int round = 0; round < 2; round++)
        for (UINT32 i = 0; i < count; i++) {
            WCHAR wide[128] = L"";
            const WCHAR *want = round ? L"Apple Desk View Camera" : L"Apple FaceTime Camera";

            devices[i]->GetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, wide, 128, nullptr);
            if (wcscmp(wide, want))
                continue;
            cameras++;
            Test(devices[i], round ? "Desk View" : "FaceTime", !strcmp(argv[2], "effects"), !round);
        }
    Check(cameras == 2, "%d of 2 Apple cameras tested", cameras);
    Step(15, "the end");
    MFShutdown();
    Say(g_failed ? "camera-app-test: %d FAILED" : "camera-app-test: all passed", g_failed);
    return g_failed;
}
