/* SPDX-License-Identifier: MIT */
/*
 * The camera plug-in (Device MFT). Windows' camera service puts it between
 * the AppleIsp driver and every program, and it applies the noise filter and
 * Center Stage to NV12 pictures. Everything else passes through as it is.
 *
 * Pictures are changed in place, so the plug-in allocates none, and it starts
 * no threads: all work happens inside ProcessInput.
 */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mferror.h>

#include "device-transform.h"
#include "camera-effects.h"

#include <new>

/* {F999BBEE-2FF7-4A10-B82A-5D106EC6523A} */
static const CLSID kPluginClsid = {
    0xf999bbee, 0x2ff7, 0x4a10, { 0xb8, 0x2a, 0x5d, 0x10, 0x6e, 0xc6, 0x52, 0x3a } };

static const LONG kOne = 1 << 24; /* 1.0 in the digital window property */
static const LONG kMinWindow = kOne / 3 + 1;
static const DWORD kAnswerTimeoutMs = 15000; /* starting the camera takes a second or two */
static const UINT32 kNoiseFilterMaxFps = 31;

static LONG g_objects;

template <class T> static void Drop(T *&p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

template <class T> static T *Keep(T *p)
{
    if (p)
        p->AddRef();
    return p;
}

struct Lock {
    explicit Lock(SRWLOCK &l) : lock(l) { AcquireSRWLockExclusive(&lock); }
    ~Lock() { ReleaseSRWLockExclusive(&lock); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
    SRWLOCK &lock;
};

static bool SameFormat(IMFMediaType *a, IMFMediaType *b)
{
    const DWORD need = MF_MEDIATYPE_EQUAL_MAJOR_TYPES | MF_MEDIATYPE_EQUAL_FORMAT_TYPES |
                       MF_MEDIATYPE_EQUAL_FORMAT_DATA;
    DWORD equal = 0;

    if (a == b)
        return true;
    return a && b && SUCCEEDED(a->IsEqual(b, &equal)) && (equal & need) == need;
}

static HRESULT CloneType(IMFMediaType *type, IMFMediaType **out)
{
    IMFMediaType *copy;
    HRESULT hr;

    *out = nullptr;
    if (!type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    hr = MFCreateMediaType(&copy);
    if (FAILED(hr))
        return hr;
    hr = type->CopyAllItems(copy);
    if (FAILED(hr)) {
        copy->Release();
        return hr;
    }
    *out = copy;
    return S_OK;
}

/* One media buffer, open for reading and writing. */
class OpenPicture {
public:
    explicit OpenPicture(IMFSample *sample, UINT32 width, UINT32 height)
    {
        BYTE *first = nullptr, *start = nullptr;
        LONG pitch = 0;
        DWORD size = 0, count = 0;

        if (FAILED(sample->GetBufferCount(&count)) || count != 1 ||
            FAILED(sample->GetBufferByIndex(0, &m_buffer)))
            return;
        if (SUCCEEDED(m_buffer->QueryInterface(IID_PPV_ARGS(&m_2d2))) &&
            SUCCEEDED(m_2d2->Lock2DSize(MF2DBuffer_LockFlags_ReadWrite, &first, &pitch, &start, &size))) {
            m_locked2d = true;
            size -= first >= start && (size_t)(first - start) <= size ? (DWORD)(first - start) : size;
        } else if (SUCCEEDED(m_buffer->Lock(&first, nullptr, &size))) {
            m_locked = true;
            pitch = (LONG)width;
        } else {
            return;
        }
        if (pitch < (LONG)width)
            return;
        /* Some buffers have spare rows below each plane, some end with the last pixel. */
        const size_t rows = (size + (size_t)pitch - width) / (size_t)pitch;
        const size_t luma = m_locked2d ? rows * 2 / 3 : height;

        if (luma < height || luma + height / 2 > rows)
            return;
        y = first;
        uv = first + luma * (size_t)pitch;
        stride = (UINT32)pitch;
    }
    ~OpenPicture()
    {
        if (m_locked2d)
            m_2d2->Unlock2D();
        if (m_locked)
            m_buffer->Unlock();
        Drop(m_2d2);
        Drop(m_buffer);
    }
    OpenPicture(const OpenPicture &) = delete;
    OpenPicture &operator=(const OpenPicture &) = delete;

    BYTE *y = nullptr, *uv = nullptr;
    UINT32 stride = 0;

private:
    IMFMediaBuffer *m_buffer = nullptr;
    IMF2DBuffer2 *m_2d2 = nullptr;
    bool m_locked2d = false, m_locked = false;
};

class CameraPlugin final : public IMFDeviceTransform, public IKsControl, public IMFRealTimeClientEx,
                           public IMFMediaEventGenerator, public IMFShutdown,
                           public IMFSampleAllocatorControl {
public:
    CameraPlugin() { InterlockedIncrement(&g_objects); }

    HRESULT Construct() { return MFCreateEventQueue(&m_events); }

    /* IUnknown */
    STDMETHODIMP QueryInterface(REFIID iid, void **out) override
    {
        if (!out)
            return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFDeviceTransform))
            *out = static_cast<IMFDeviceTransform *>(this);
        else if (iid == IID_IKsControl)
            *out = static_cast<IKsControl *>(this);
        else if (iid == __uuidof(IMFRealTimeClientEx))
            *out = static_cast<IMFRealTimeClientEx *>(this);
        else if (iid == __uuidof(IMFMediaEventGenerator))
            *out = static_cast<IMFMediaEventGenerator *>(this);
        else if (iid == __uuidof(IMFShutdown))
            *out = static_cast<IMFShutdown *>(this);
        else if (iid == __uuidof(IMFSampleAllocatorControl))
            *out = static_cast<IMFSampleAllocatorControl *>(this);
        else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const LONG left = InterlockedDecrement(&m_refs);

        if (!left)
            delete this;
        return (ULONG)left;
    }

    /* IMFDeviceTransform: setup */
    STDMETHODIMP InitializeTransform(IMFAttributes *attributes) override
    {
        IMFDeviceTransform *camera = nullptr;
        IKsControl *control = nullptr;
        IMFAttributes *stream = nullptr, *copy = nullptr;
        IUnknown *before = nullptr;
        DWORD inputs = 0, outputs = 0, id = 0, unused = 0;
        HRESULT hr;

        if (!attributes)
            return E_POINTER;
        hr = attributes->GetUnknown(kConnectedFilterKsControl, IID_PPV_ARGS(&before));
        if (SUCCEEDED(hr))
            hr = before->QueryInterface(IID_PPV_ARGS(&camera));
        if (SUCCEEDED(hr))
            hr = before->QueryInterface(IID_IKsControl, (void **)&control);
        Drop(before);
        if (SUCCEEDED(hr))
            hr = camera->GetStreamCount(&inputs, &outputs);
        /* Our camera has one stream. */
        if (SUCCEEDED(hr) && (outputs != 1 || inputs > 1))
            hr = MF_E_INVALIDREQUEST;
        if (SUCCEEDED(hr))
            hr = camera->GetStreamIDs(inputs, inputs ? &unused : nullptr, 1, &id);
        if (SUCCEEDED(hr))
            hr = MFCreateAttributes(&copy, 8);
        if (SUCCEEDED(hr) && SUCCEEDED(camera->GetOutputStreamAttributes(id, &stream)) && stream)
            hr = stream->CopyAllItems(copy);
        Drop(stream);
        if (SUCCEEDED(hr)) {
            Lock lock(m_lock);

            if (m_shutdown) {
                hr = MF_E_SHUTDOWN;
            } else if (m_camera) {
                hr = MF_E_ALREADY_INITIALIZED;
            } else {
                m_camera = Keep(camera);
                m_control = Keep(control);
                m_attributes = Keep(copy);
                m_id = id;
            }
        }
        Drop(copy);
        Drop(control);
        Drop(camera);
        return hr;
    }
    STDMETHODIMP GetStreamCount(DWORD *inputs, DWORD *outputs) override
    {
        if (!inputs || !outputs)
            return E_POINTER;
        *inputs = *outputs = 1;
        return Ready();
    }
    STDMETHODIMP GetStreamIDs(DWORD inputSize, DWORD *inputs, DWORD outputSize, DWORD *outputs) override
    {
        if (!inputs || !outputs)
            return E_POINTER;
        if (inputSize < 1 || outputSize < 1)
            return MF_E_BUFFERTOOSMALL;
        *inputs = *outputs = m_id;
        return Ready();
    }
    STDMETHODIMP GetInputAvailableType(DWORD id, DWORD index, IMFMediaType **type) override
    {
        return AvailableType(id, index, type);
    }
    STDMETHODIMP GetOutputAvailableType(DWORD id, DWORD index, IMFMediaType **type) override
    {
        return AvailableType(id, index, type);
    }
    STDMETHODIMP GetInputCurrentType(DWORD id, IMFMediaType **type) override { return CurrentType(id, m_in, type); }
    STDMETHODIMP GetOutputCurrentType(DWORD id, IMFMediaType **type) override { return CurrentType(id, m_out, type); }
    STDMETHODIMP GetInputStreamAttributes(DWORD id, IMFAttributes **out) override { return Attributes(id, out); }
    STDMETHODIMP GetOutputStreamAttributes(DWORD id, IMFAttributes **out) override { return Attributes(id, out); }

    /* IMFDeviceTransform: format and state */
    STDMETHODIMP SetOutputStreamState(DWORD id, IMFMediaType *type, DeviceStreamState state, DWORD flags) override
    {
        IMFMediaType *wanted = nullptr;
        ULONG request = 0;
        HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (flags)
            return E_INVALIDARG;
        if (type) {
            hr = CloneType(type, &wanted);
            if (FAILED(hr))
                return hr;
        }
        {
            Lock lock(m_lock);

            if (!wanted)
                wanted = Keep(m_out.type);
            if (!wanted && state == DeviceStreamState_Run)
                return MF_E_TRANSFORM_TYPE_NOT_SET;
            if (state == m_out.state && SameFormat(wanted, m_out.type)) {
                Drop(wanted);
                return S_OK;
            }
            if (state != DeviceStreamState_Run || !SameFormat(wanted, m_out.type))
                DropQueue();
            if (state != m_in.state || !SameFormat(wanted, m_in.type)) {
                Drop(m_wanted.type);
                m_wanted.type = Keep(wanted);
                m_wanted.state = state;
                request = ++m_request;
            }
        }
        /* The camera has to change first: ask for it and wait for SetInputStreamState. */
        if (request) {
            hr = Announce(METransformInputStreamStateChanged);
            if (SUCCEEDED(hr))
                hr = WaitForInput(request);
        }
        if (SUCCEEDED(hr)) {
            Lock lock(m_lock);

            Drop(m_out.type);
            m_out.type = Keep(wanted);
            m_out.state = state;
        }
        Drop(wanted);
        return hr;
    }
    STDMETHODIMP GetInputStreamPreferredState(DWORD id, DeviceStreamState *state, IMFMediaType **type) override
    {
        HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (!state || !type)
            return E_POINTER;
        Lock lock(m_lock);
        const Stream &from = m_request ? m_wanted : m_in;

        *state = from.state;
        *type = nullptr;
        return from.type ? CloneType(from.type, type) : S_OK;
    }
    /* flags is the camera's own answer to the change. */
    STDMETHODIMP SetInputStreamState(DWORD id, IMFMediaType *type, DeviceStreamState state, DWORD flags) override
    {
        const HRESULT answer = (HRESULT)flags;
        IMFMediaType *copy = nullptr;
        HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (SUCCEEDED(answer) && type)
            hr = CloneType(type, &copy);
        {
            Lock effects(m_effectsLock);
            Lock lock(m_lock);

            if (SUCCEEDED(answer) && SUCCEEDED(hr)) {
                if (copy && !SameFormat(copy, m_in.type)) {
                    Drop(m_in.type);
                    m_in.type = Keep(copy);
                    ReadFormat();
                }
                if (state == DeviceStreamState_Run && m_in.state != DeviceStreamState_Run)
                    camera_effects_reset(m_effects);
                m_in.state = state;
                if (state != DeviceStreamState_Run)
                    DropQueue();
            }
            m_answer = FAILED(answer) ? answer : hr;
            m_answered = m_request;
        }
        WakeAllConditionVariable(&m_answerCame);
        Drop(copy);
        return hr;
    }
    STDMETHODIMP GetInputStreamState(DWORD id, DeviceStreamState *state) override { return State(id, m_in, state); }
    STDMETHODIMP GetOutputStreamState(DWORD id, DeviceStreamState *state) override { return State(id, m_out, state); }

    /* IMFDeviceTransform: pictures */
    STDMETHODIMP ProcessInput(DWORD id, IMFSample *sample, DWORD flags) override
    {
        ULONG flushes;
        HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (!sample || flags)
            return E_INVALIDARG;
        {
            Lock lock(m_lock);

            if (!m_in.type)
                return MF_E_TRANSFORM_TYPE_NOT_SET;
            flushes = m_flushes;
        }
        ApplyEffects(sample);
        {
            Lock lock(m_lock);

            /* Stopped or flushed meanwhile: nothing old may come out. */
            if (m_shutdown || flushes != m_flushes || m_in.state != DeviceStreamState_Run ||
                m_queued == ARRAYSIZE(m_queue))
                return S_OK;
            m_queue[(m_first + m_queued++) % ARRAYSIZE(m_queue)] = Keep(sample);
        }
        return m_events->QueueEventParamVar(METransformHaveOutput, GUID_NULL, S_OK, nullptr);
    }
    STDMETHODIMP ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER *out, DWORD *status) override
    {
        bool any = false;
        HRESULT hr = Ready();

        if (FAILED(hr))
            return hr;
        if (flags || !count || !out || !status)
            return E_INVALIDARG;
        *status = 0;
        Lock lock(m_lock);

        for (DWORD i = 0; i < count; i++) {
            if (out[i].dwStreamID != m_id)
                return MF_E_INVALIDSTREAMNUMBER;
            out[i].dwStatus = 0;
            if (!m_queued) {
                out[i].dwStatus = MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE;
                continue;
            }
            IMFSample *next = m_queue[m_first];

            if (out[i].pSample) {
                /* The caller brought a sample: hand our picture over in it. */
                hr = MoveInto(next, out[i].pSample);
                if (FAILED(hr))
                    return hr;
                next->Release();
            } else {
                out[i].pSample = next;
            }
            m_queue[m_first] = nullptr;
            m_first = (m_first + 1) % ARRAYSIZE(m_queue);
            m_queued--;
            any = true;
        }
        return any ? S_OK : MF_E_TRANSFORM_NEED_MORE_INPUT;
    }
    /* "Not implemented" tells Windows to send the camera's events on by itself. */
    STDMETHODIMP ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }
    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE message, ULONG_PTR) override
    {
        const HRESULT hr = Ready();

        if (SUCCEEDED(hr) && message == MFT_MESSAGE_COMMAND_FLUSH)
            Flush();
        return hr;
    }
    STDMETHODIMP FlushInputStream(DWORD id, DWORD) override { return FlushStream(id); }
    STDMETHODIMP FlushOutputStream(DWORD id, DWORD) override { return FlushStream(id); }

    /* IKsControl: our two switches, the rest goes to the driver */
    STDMETHODIMP KsProperty(PKSPROPERTY property, ULONG propertySize, void *data, ULONG size, ULONG *returned) override
    {
        IKsControl *control;
        ULONG ignored;
        HRESULT hr;

        if (!property || propertySize < sizeof(KSPROPERTY))
            return E_INVALIDARG;
        if (!returned)
            returned = &ignored;
        if (property->Set == kExtendedCameraControl) {
            switch (property->Id) {
            case kPropertyVideoTemporalDenoising:
                return NoiseSwitch(property->Flags, data, size, returned);
            case kPropertyDigitalWindow:
                return WindowSwitch(property->Flags, data, size, returned);
            case kPropertyDigitalWindowConfigCaps:
                return WindowCaps(property->Flags, data, size, returned);
            }
        }
        hr = Control(&control);
        if (SUCCEEDED(hr)) {
            hr = control->KsProperty(property, propertySize, data, size, returned);
            control->Release();
        }
        return hr;
    }
    STDMETHODIMP KsMethod(PKSMETHOD method, ULONG methodSize, void *data, ULONG size, ULONG *returned) override
    {
        IKsControl *control;
        HRESULT hr = Control(&control);

        if (SUCCEEDED(hr)) {
            hr = control->KsMethod(method, methodSize, data, size, returned);
            control->Release();
        }
        return hr;
    }
    STDMETHODIMP KsEvent(PKSEVENT event, ULONG eventSize, void *data, ULONG size, ULONG *returned) override
    {
        IKsControl *control;
        HRESULT hr = Control(&control);

        if (SUCCEEDED(hr)) {
            hr = control->KsEvent(event, eventSize, data, size, returned);
            control->Release();
        }
        return hr;
    }

    /* IMFRealTimeClientEx: no threads of our own */
    STDMETHODIMP RegisterThreadsEx(DWORD *, LPCWSTR, LONG) override { return S_OK; }
    STDMETHODIMP UnregisterThreads() override { return S_OK; }
    STDMETHODIMP SetWorkQueueEx(DWORD, LONG) override { return S_OK; }

    /* IMFSampleAllocatorControl: the camera's own samples go out */
    STDMETHODIMP SetDefaultAllocator(DWORD id, IUnknown *) override { return Check(id); }
    STDMETHODIMP GetAllocatorUsage(DWORD id, DWORD *inputId, MFSampleAllocatorUsage *usage) override
    {
        const HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (!inputId || !usage)
            return E_POINTER;
        *inputId = m_id;
        *usage = MFSampleAllocatorUsage_DoesNotAllocate;
        return S_OK;
    }

    /* IMFMediaEventGenerator */
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent **event) override { return m_events->GetEvent(flags, event); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback *callback, IUnknown *state) override
    {
        return m_events->BeginGetEvent(callback, state);
    }
    STDMETHODIMP EndGetEvent(IMFAsyncResult *result, IMFMediaEvent **event) override
    {
        return m_events->EndGetEvent(result, event);
    }
    STDMETHODIMP QueueEvent(MediaEventType type, REFGUID extended, HRESULT status, const PROPVARIANT *value) override
    {
        return m_events->QueueEventParamVar(type, extended, status, value);
    }

    /* IMFShutdown */
    STDMETHODIMP Shutdown() override
    {
        {
            Lock effects(m_effectsLock);
            Lock lock(m_lock);

            if (m_shutdown)
                return MF_E_SHUTDOWN;
            m_shutdown = true;
            DropQueue();
            camera_effects_destroy(m_effects);
            m_effects = nullptr;
            ReleaseAll();
        }
        WakeAllConditionVariable(&m_answerCame);
        return m_events->Shutdown();
    }
    STDMETHODIMP GetShutdownStatus(MFSHUTDOWN_STATUS *status) override
    {
        Lock lock(m_lock);

        if (!status)
            return E_POINTER;
        if (!m_shutdown)
            return MF_E_INVALIDREQUEST;
        *status = MFSHUTDOWN_COMPLETED;
        return S_OK;
    }

private:
    struct Stream {
        IMFMediaType *type = nullptr;
        DeviceStreamState state = DeviceStreamState_Stop;
    };

    ~CameraPlugin()
    {
        DropQueue();
        ReleaseAll();
        camera_effects_destroy(m_effects);
        Drop(m_events);
        InterlockedDecrement(&g_objects);
    }

    void ReleaseAll()
    {
        Drop(m_in.type);
        Drop(m_out.type);
        Drop(m_wanted.type);
        Drop(m_attributes);
        Drop(m_control);
        Drop(m_camera);
    }

    HRESULT Ready()
    {
        Lock lock(m_lock);

        return m_shutdown ? MF_E_SHUTDOWN : m_camera ? S_OK : MF_E_NOT_INITIALIZED;
    }
    HRESULT Check(DWORD id)
    {
        const HRESULT hr = Ready();

        return FAILED(hr) ? hr : id == m_id ? S_OK : MF_E_INVALIDSTREAMNUMBER;
    }
    HRESULT Control(IKsControl **out)
    {
        const HRESULT hr = Ready();

        if (FAILED(hr))
            return hr;
        Lock lock(m_lock);

        *out = Keep(m_control);
        return *out ? S_OK : MF_E_SHUTDOWN;
    }

    /* The camera's formats are the plug-in's formats, on both sides. */
    HRESULT AvailableType(DWORD id, DWORD index, IMFMediaType **type)
    {
        IMFDeviceTransform *camera;
        IMFMediaType *theirs = nullptr;
        HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (!type)
            return E_POINTER;
        *type = nullptr;
        {
            Lock lock(m_lock);

            camera = Keep(m_camera);
        }
        if (!camera)
            return MF_E_SHUTDOWN;
        hr = camera->GetOutputAvailableType(id, index, &theirs);
        if (SUCCEEDED(hr))
            hr = CloneType(theirs, type);
        Drop(theirs);
        Drop(camera);
        return hr;
    }
    HRESULT CurrentType(DWORD id, const Stream &stream, IMFMediaType **type)
    {
        const HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (!type)
            return E_POINTER;
        Lock lock(m_lock);

        return CloneType(stream.type, type);
    }
    HRESULT Attributes(DWORD id, IMFAttributes **out)
    {
        const HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (!out)
            return E_POINTER;
        Lock lock(m_lock);

        *out = Keep(m_attributes);
        return *out ? S_OK : MF_E_SHUTDOWN;
    }
    HRESULT State(DWORD id, const Stream &stream, DeviceStreamState *state)
    {
        const HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (!state)
            return E_POINTER;
        Lock lock(m_lock);

        *state = stream.state;
        return S_OK;
    }

    HRESULT Announce(MediaEventType type)
    {
        IMFMediaEvent *event = nullptr;
        HRESULT hr = MFCreateMediaEvent(type, GUID_NULL, S_OK, nullptr, &event);

        if (SUCCEEDED(hr))
            hr = event->SetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, m_id);
        if (SUCCEEDED(hr))
            hr = m_events->QueueEvent(event);
        Drop(event);
        return hr;
    }
    HRESULT WaitForInput(ULONG request)
    {
        const ULONGLONG end = GetTickCount64() + kAnswerTimeoutMs;
        Lock lock(m_lock);

        while (!m_shutdown && (LONG)(m_answered - request) < 0) {
            const ULONGLONG now = GetTickCount64();

            if (now >= end)
                return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            SleepConditionVariableSRW(&m_answerCame, &m_lock, (DWORD)(end - now), 0);
        }
        return m_shutdown ? MF_E_SHUTDOWN : m_answer;
    }

    /* Caller holds m_lock. */
    void DropQueue()
    {
        for (; m_queued; m_queued--) {
            Drop(m_queue[m_first]);
            m_first = (m_first + 1) % ARRAYSIZE(m_queue);
        }
        m_flushes++;
    }
    void Flush()
    {
        Lock effects(m_effectsLock);
        Lock lock(m_lock);

        DropQueue();
        camera_effects_reset(m_effects);
    }
    HRESULT FlushStream(DWORD id)
    {
        const HRESULT hr = Check(id);

        if (SUCCEEDED(hr))
            Flush();
        return hr;
    }

    static HRESULT MoveInto(IMFSample *from, IMFSample *to)
    {
        IMFMediaBuffer *buffer = nullptr;
        LONGLONG time;
        DWORD count = 0;
        HRESULT hr = to->RemoveAllBuffers();

        if (SUCCEEDED(hr))
            hr = from->CopyAllItems(to);
        if (SUCCEEDED(hr))
            hr = from->GetBufferCount(&count);
        for (DWORD i = 0; SUCCEEDED(hr) && i < count; i++) {
            hr = from->GetBufferByIndex(i, &buffer);
            if (SUCCEEDED(hr))
                hr = to->AddBuffer(buffer);
            Drop(buffer);
        }
        if (SUCCEEDED(hr) && SUCCEEDED(from->GetSampleTime(&time)))
            hr = to->SetSampleTime(time);
        if (SUCCEEDED(hr) && SUCCEEDED(from->GetSampleDuration(&time)))
            hr = to->SetSampleDuration(time);
        return hr;
    }

    /* Caller holds both locks. */
    void ReadFormat()
    {
        GUID subtype = GUID_NULL;
        UINT32 width = 0, height = 0, rate = 0, per = 0;

        m_nv12 = SUCCEEDED(m_in.type->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12 &&
                 SUCCEEDED(MFGetAttributeSize(m_in.type, MF_MT_FRAME_SIZE, &width, &height));
        if (FAILED(MFGetAttributeRatio(m_in.type, MF_MT_FRAME_RATE, &rate, &per)) || !per)
            rate = per = 1;
        /* The noise filter has no time left at 60 pictures a second. */
        m_slowEnough = rate / per <= kNoiseFilterMaxFps;
        if (width != m_width || height != m_height || !m_nv12) {
            camera_effects_destroy(m_effects);
            m_effects = nullptr;
        }
        m_width = width;
        m_height = height;
    }

    void ApplyEffects(IMFSample *sample)
    {
        camera_settings set;
        camera_window shown = { 0, 0, 1 };
        LONGLONG time = 0;
        Lock effects(m_effectsLock);

        if (!m_nv12 || m_shutdown)
            return;
        {
            Lock lock(m_lock);

            set.clean = m_noise != kDenoisingOff && m_slowEnough;
            set.view = m_follow ? CAMERA_VIEW_FOLLOW : CAMERA_VIEW_FIXED;
            set.window = m_window;
        }
        if (!m_effects)
            m_effects = camera_effects_create(m_width, m_height);
        if (!m_effects)
            return;
        if (FAILED(sample->GetSampleTime(&time)) || time < 0)
            time = 0;
        OpenPicture picture(sample, m_width, m_height);

        if (!picture.y)
            return;
        camera_effects_run(m_effects, picture.y, picture.stride, picture.uv, picture.stride,
                           (uint64_t)time * 100u, &set, &shown);
        Lock lock(m_lock);

        m_shown = shown;
    }

    /* Common part of the properties. true: go on and fill or read `size` bytes. */
    static bool Sized(ULONG flags, ULONG access, void *data, ULONG size, ULONG need, ULONG *returned, HRESULT *hr)
    {
        *returned = 0;
        if ((flags & KSPROPERTY_TYPE_BASICSUPPORT) && data && size >= sizeof(ULONG)) {
            *static_cast<ULONG *>(data) = access | KSPROPERTY_TYPE_BASICSUPPORT;
            *returned = sizeof(ULONG);
            *hr = S_OK;
        } else if (!(flags & access))
            *hr = HRESULT_FROM_WIN32(ERROR_INVALID_FUNCTION);
        else if (size >= need)
            return data ? true : (*hr = E_POINTER, false);
        else if (flags & KSPROPERTY_TYPE_SET)
            *hr = HRESULT_FROM_WIN32(ERROR_INVALID_USER_BUFFER);
        else {
            *returned = need;
            *hr = size ? HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) : HRESULT_FROM_WIN32(ERROR_MORE_DATA);
        }
        return false;
    }
    static void FillHeader(CameraPropertyHeader *header, ULONG size, ULONGLONG flags, ULONGLONG capability)
    {
        header->Version = 1;
        header->PinId = kFilterScope;
        header->Size = size;
        header->Result = 0;
        header->Flags = flags;
        header->Capability = capability;
    }

    HRESULT NoiseSwitch(ULONG flags, void *data, ULONG size, ULONG *returned)
    {
        struct Payload {
            CameraPropertyHeader header;
            ULONGLONG value;
        } *p = static_cast<Payload *>(data);
        HRESULT hr;

        if (!Sized(flags, KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET, data, size, sizeof(*p), returned, &hr))
            return hr;
        Lock lock(m_lock);

        if (flags & KSPROPERTY_TYPE_SET) {
            const ULONGLONG want = p->header.Flags;

            if (want != kDenoisingAuto && want != kDenoisingOn && want != kDenoisingOff)
                return E_INVALIDARG;
            m_noise = want;
            return S_OK;
        }
        FillHeader(&p->header, sizeof(*p), m_noise, kDenoisingAuto | kDenoisingOn | kDenoisingOff);
        p->value = 0;
        *returned = sizeof(*p);
        return S_OK;
    }

    HRESULT WindowSwitch(ULONG flags, void *data, ULONG size, ULONG *returned)
    {
        struct Payload {
            CameraPropertyHeader header;
            CameraWindowSetting window;
        } *p = static_cast<Payload *>(data);
        HRESULT hr;

        if (!Sized(flags, KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET, data, size, sizeof(*p), returned, &hr))
            return hr;
        Lock lock(m_lock);

        if (flags & KSPROPERTY_TYPE_SET) {
            const CameraWindowSetting w = p->window;

            /* The rule for this property: only while a program uses the camera. */
            if (m_out.state != DeviceStreamState_Run)
                return HRESULT_FROM_WIN32(ERROR_BAD_COMMAND);
            if (p->header.Flags == kWindowAutoFaceFraming) {
                m_follow = true;
                return S_OK;
            }
            if (p->header.Flags != kWindowManual || w.WindowSize < kMinWindow || w.WindowSize > kOne ||
                w.OriginX < 0 || w.OriginY < 0 || w.OriginX > kOne - w.WindowSize ||
                w.OriginY > kOne - w.WindowSize)
                return E_INVALIDARG;
            m_follow = false;
            m_window = { (float)w.OriginX / kOne, (float)w.OriginY / kOne, (float)w.WindowSize / kOne };
            return S_OK;
        }
        const camera_window &now = m_follow ? m_shown : m_window;

        FillHeader(&p->header, sizeof(*p), m_follow ? kWindowAutoFaceFraming : kWindowManual,
                   kWindowManual | kWindowAutoFaceFraming);
        p->window = { (LONG)(now.x * kOne), (LONG)(now.y * kOne), (LONG)(now.size * kOne), 0 };
        *returned = sizeof(*p);
        return S_OK;
    }

    /* One entry for each NV12 size of the camera. */
    HRESULT WindowCaps(ULONG flags, void *data, ULONG size, ULONG *returned)
    {
        CameraWindowCaps caps[32] = {};
        ULONG count = 0;
        HRESULT hr;

        hr = Ready();
        if (FAILED(hr))
            return hr;
        for (DWORD i = 0; count < ARRAYSIZE(caps); i++) {
            IMFMediaType *type = nullptr;
            GUID subtype = GUID_NULL;
            UINT32 w = 0, h = 0;
            ULONG k = 0;

            if (FAILED(AvailableType(m_id, i, &type)))
                break;
            if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12)
                MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &w, &h);
            type->Release();
            while (k < count && (caps[k].ResolutionX != (LONG)w || caps[k].ResolutionY != (LONG)h))
                k++;
            if (w && h && k == count)
                caps[count++] = { (LONG)w, (LONG)h, 0, 0, kOne, kOne, kOne, kMinWindow, kOne, 0 };
        }

        const ULONG list = (ULONG)(sizeof(CameraWindowCapsHeader) + count * sizeof(caps[0]));
        const ULONG need = (ULONG)sizeof(CameraPropertyHeader) + list;

        if (!Sized(flags, KSPROPERTY_TYPE_GET, data, size, need, returned, &hr))
            return hr;
        BYTE *to = static_cast<BYTE *>(data);
        const CameraWindowCapsHeader header = { list, count };

        FillHeader(reinterpret_cast<CameraPropertyHeader *>(to), need, 0, 0);
        memcpy(to + sizeof(CameraPropertyHeader), &header, sizeof(header));
        memcpy(to + sizeof(CameraPropertyHeader) + sizeof(header), caps, count * sizeof(caps[0]));
        *returned = need;
        return S_OK;
    }

    LONG m_refs = 1;
    IMFMediaEventQueue *m_events = nullptr;

    /* Order: m_effectsLock before m_lock. The camera is never called under a lock. */
    SRWLOCK m_effectsLock = SRWLOCK_INIT;
    SRWLOCK m_lock = SRWLOCK_INIT;
    CONDITION_VARIABLE m_answerCame = CONDITION_VARIABLE_INIT;

    IMFDeviceTransform *m_camera = nullptr;
    IKsControl *m_control = nullptr;
    IMFAttributes *m_attributes = nullptr;
    DWORD m_id = 0;
    bool m_shutdown = false;

    Stream m_in, m_out, m_wanted;
    ULONG m_request = 0, m_answered = 0;
    HRESULT m_answer = S_OK;

    IMFSample *m_queue[16] = {};
    ULONG m_first = 0, m_queued = 0, m_flushes = 0;

    camera_effects *m_effects = nullptr;
    UINT32 m_width = 0, m_height = 0;
    bool m_nv12 = false, m_slowEnough = false;

    ULONGLONG m_noise = kDenoisingAuto;
    bool m_follow = false;
    camera_window m_window = { 0, 0, 1 }, m_shown = { 0, 0, 1 };
};

class Factory final : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID iid, void **out) override
    {
        if (!out)
            return E_POINTER;
        *out = iid == __uuidof(IUnknown) || iid == __uuidof(IClassFactory) ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    /* Lives as long as the DLL. */
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown *outer, REFIID iid, void **out) override
    {
        CameraPlugin *plugin;
        HRESULT hr;

        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (outer)
            return CLASS_E_NOAGGREGATION;
        plugin = new (std::nothrow) CameraPlugin();
        if (!plugin)
            return E_OUTOFMEMORY;
        hr = plugin->Construct();
        if (SUCCEEDED(hr))
            hr = plugin->QueryInterface(iid, out);
        plugin->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL lock) override
    {
        if (lock)
            InterlockedIncrement(&g_objects);
        else
            InterlockedDecrement(&g_objects);
        return S_OK;
    }
};

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **out)
{
    static Factory factory;

    if (!out)
        return E_POINTER;
    *out = nullptr;
    return clsid == kPluginClsid ? factory.QueryInterface(iid, out) : CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllCanUnloadNow()
{
    return InterlockedCompareExchange(&g_objects, 0, 0) ? S_FALSE : S_OK;
}
