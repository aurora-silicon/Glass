/* SPDX-License-Identifier: MIT */
/*
 * The camera plug-in (Device MFT). Windows' camera service puts it between
 * the AppleIsp driver and every program: for FaceTime it applies the noise
 * filter and Center Stage to NV12 pictures; for Desk View it applies the
 * ultra-wide lens dewarp and overhead homography (NV12 and RGB32) plus
 * optional noise filtering and manual zoom.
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

#include "../AppleIspDeskViewCaps.h"
#include "device-transform.h"
#include "camera-effects.h"
#include "desk-view.h"

#include <cstdlib>
#include <cstring>
#include <new>

/* {0D5B2F22-9E31-4F7A-9C2E-4B1F1C9A5D80} -- AppleIsp Desk View capability handshake */
static const GUID kPropSetDeskView = NTASI_ISP_DESKVIEW_PROPSET_GUID_INIT;

/* {F999BBEE-2FF7-4A10-B82A-5D106EC6523A} -- Apple FaceTime Camera */
static const CLSID kPluginClsid = {
    0xf999bbee, 0x2ff7, 0x4a10, { 0xb8, 0x2a, 0x5d, 0x10, 0x6e, 0xc6, 0x52, 0x3a } };
/* {4A7F2E18-9C63-4B5D-A81E-3C9B2F4D7E10} -- Apple Desk View Camera */
static const CLSID kDeskViewClsid = {
    0x4a7f2e18, 0x9c63, 0x4b5d, { 0xa8, 0x1e, 0x3c, 0x9b, 0x2f, 0x4d, 0x7e, 0x10 } };

static const LONG kOne = 1 << 24; /* 1.0 in the digital window property */
static const LONG kMinWindow = kOne / 3 + 1;
static const DWORD kAnswerTimeoutMs = 25000; /* cold restart plus CH_START (15 s limit) */
static const UINT32 kNoiseFilterMaxFps = 31;
static const size_t kMaxRgb32Stride = 64u * 1024u * 1024u;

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
    explicit OpenPicture(IMFSample *sample, UINT32 width, UINT32 height, UINT32 defaultStride)
    {
        BYTE *first = nullptr, *start = nullptr;
        LONG pitch = 0;
        DWORD size = 0, count = 0;

        if (!width || height < 2 || (height & 1u) != 0 ||
            FAILED(sample->GetBufferCount(&count)) || count != 1 ||
            FAILED(sample->GetBufferByIndex(0, &m_buffer)))
            return;
        if (SUCCEEDED(m_buffer->QueryInterface(IID_PPV_ARGS(&m_2d2))) &&
            SUCCEEDED(m_2d2->Lock2DSize(MF2DBuffer_LockFlags_ReadWrite, &first, &pitch, &start, &size))) {
            m_locked2d = true;
            if (first < start || (size_t)(first - start) > size)
                return;
            size -= (DWORD)(first - start);
        } else if (SUCCEEDED(m_buffer->Lock(&first, nullptr, &size))) {
            m_locked = true;
            pitch = (LONG)(defaultStride >= width ? defaultStride : width);
        } else {
            return;
        }
        if (pitch < (LONG)width)
            return;
        /*
         * NV12 chroma starts immediately after `height` luma rows; never derive
         * luma height from total buffer size / 3 * 2, which shifts chroma down
         * whenever the backing allocation has 4 KiB / 64 KiB trailing padding.
         */
        const size_t luma = height;
        const size_t totalRows = luma + (size_t)(height / 2);
        const size_t need = (totalRows - 1) * (size_t)pitch + width;

        if (size < need)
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

/* One 32-bit BGRA (MFVideoFormat_RGB32) media buffer, top-down or bottom-up. */
class OpenRgb32Picture {
public:
    explicit OpenRgb32Picture(IMFSample *sample, UINT32 width, UINT32 height, LONG defaultStride)
    {
        BYTE *first = nullptr, *start = nullptr;
        LONG pitch = 0;
        DWORD size = 0, count = 0;

        if (!width || !height || width > 4096u || height > 4096u ||
            FAILED(sample->GetBufferCount(&count)) || count != 1 ||
            FAILED(sample->GetBufferByIndex(0, &m_buffer)))
            return;
        const size_t rowBytes = (size_t)width * 4u;

        if (SUCCEEDED(m_buffer->QueryInterface(IID_PPV_ARGS(&m_2d2))) &&
            SUCCEEDED(m_2d2->Lock2DSize(MF2DBuffer_LockFlags_ReadWrite, &first, &pitch, &start, &size))) {
            m_locked2d = true;
            if (!first || !start)
                return;
        } else if (SUCCEEDED(m_buffer->Lock(&first, nullptr, &size))) {
            m_locked = true;
            if (!first)
                return;
            start = first;
            pitch = defaultStride ? defaultStride : (LONG)rowBytes;
            const LONGLONG absDefault = pitch >= 0 ? (LONGLONG)pitch : -(LONGLONG)pitch;

            if (absDefault < (LONGLONG)rowBytes || (size_t)absDefault > kMaxRgb32Stride)
                return;
            const size_t span = (size_t)(height - 1u) * (size_t)absDefault;

            if (span + rowBytes > size)
                return;
            if (pitch < 0)
                first = start + span;
        } else {
            return;
        }
        const LONGLONG absPitchLl = pitch >= 0 ? (LONGLONG)pitch : -(LONGLONG)pitch;

        if (absPitchLl < (LONGLONG)rowBytes || (size_t)absPitchLl > kMaxRgb32Stride)
            return;
        const size_t absPitch = (size_t)absPitchLl;
        const size_t span = (size_t)(height - 1u) * absPitch;
        const uintptr_t bufLo = (uintptr_t)start;
        const uintptr_t bufHi = bufLo + size;
        const uintptr_t r0 = (uintptr_t)first;
        uintptr_t imgLo, imgHi;

        if (bufHi < bufLo || span + rowBytes > size)
            return;
        if (pitch >= 0) {
            if (r0 > UINTPTR_MAX - span - rowBytes)
                return;
            imgLo = r0;
            imgHi = r0 + span + rowBytes;
        } else {
            if (r0 < span || r0 > UINTPTR_MAX - rowBytes)
                return;
            imgLo = r0 - span;
            imgHi = r0 + rowBytes;
        }
        if (imgLo < bufLo || imgHi > bufHi || imgHi < imgLo)
            return;
        row0 = first;
        stride = (ptrdiff_t)pitch;
    }
    ~OpenRgb32Picture()
    {
        if (m_locked2d)
            m_2d2->Unlock2D();
        if (m_locked)
            m_buffer->Unlock();
        Drop(m_2d2);
        Drop(m_buffer);
    }
    OpenRgb32Picture(const OpenRgb32Picture &) = delete;
    OpenRgb32Picture &operator=(const OpenRgb32Picture &) = delete;

    BYTE *row0 = nullptr;
    ptrdiff_t stride = 0;

private:
    IMFMediaBuffer *m_buffer = nullptr;
    IMF2DBuffer2 *m_2d2 = nullptr;
    bool m_locked2d = false, m_locked = false;
};

/*
 * The attributes of the stream. Windows also asks this object for the controls of
 * the stream; those go to the camera.
 */
class StreamAttributes final : public IMFAttributes, public IKsControl {
public:
    StreamAttributes(IMFAttributes *items, IKsControl *control) : m_items(Keep(items)), m_control(Keep(control))
    {
        InterlockedIncrement(&g_objects);
    }

    STDMETHODIMP QueryInterface(REFIID iid, void **out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFAttributes))
            *out = static_cast<IMFAttributes *>(this);
        else if (iid == IID_IKsControl)
            *out = static_cast<IKsControl *>(this);
        else
            return E_NOINTERFACE;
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

    STDMETHODIMP KsProperty(PKSPROPERTY property, ULONG propertySize, void *data, ULONG size, ULONG *returned) override
    {
        return m_control->KsProperty(property, propertySize, data, size, returned);
    }
    STDMETHODIMP KsMethod(PKSMETHOD method, ULONG methodSize, void *data, ULONG size, ULONG *returned) override
    {
        return m_control->KsMethod(method, methodSize, data, size, returned);
    }
    STDMETHODIMP KsEvent(PKSEVENT event, ULONG eventSize, void *data, ULONG size, ULONG *returned) override
    {
        return m_control->KsEvent(event, eventSize, data, size, returned);
    }

    STDMETHODIMP GetItem(REFGUID k, PROPVARIANT *v) override { return m_items->GetItem(k, v); }
    STDMETHODIMP GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE *t) override { return m_items->GetItemType(k, t); }
    STDMETHODIMP CompareItem(REFGUID k, REFPROPVARIANT v, WINBOOL *same) override
    {
        return m_items->CompareItem(k, v, same);
    }
    STDMETHODIMP Compare(IMFAttributes *theirs, MF_ATTRIBUTES_MATCH_TYPE how, WINBOOL *same) override
    {
        return m_items->Compare(theirs, how, same);
    }
    STDMETHODIMP GetUINT32(REFGUID k, UINT32 *v) override { return m_items->GetUINT32(k, v); }
    STDMETHODIMP GetUINT64(REFGUID k, UINT64 *v) override { return m_items->GetUINT64(k, v); }
    STDMETHODIMP GetDouble(REFGUID k, double *v) override { return m_items->GetDouble(k, v); }
    STDMETHODIMP GetGUID(REFGUID k, GUID *v) override { return m_items->GetGUID(k, v); }
    STDMETHODIMP GetStringLength(REFGUID k, UINT32 *n) override { return m_items->GetStringLength(k, n); }
    STDMETHODIMP GetString(REFGUID k, LPWSTR v, UINT32 size, UINT32 *n) override
    {
        return m_items->GetString(k, v, size, n);
    }
    STDMETHODIMP GetAllocatedString(REFGUID k, LPWSTR *v, UINT32 *n) override
    {
        return m_items->GetAllocatedString(k, v, n);
    }
    STDMETHODIMP GetBlobSize(REFGUID k, UINT32 *n) override { return m_items->GetBlobSize(k, n); }
    STDMETHODIMP GetBlob(REFGUID k, UINT8 *v, UINT32 size, UINT32 *n) override { return m_items->GetBlob(k, v, size, n); }
    STDMETHODIMP GetAllocatedBlob(REFGUID k, UINT8 **v, UINT32 *n) override { return m_items->GetAllocatedBlob(k, v, n); }
    STDMETHODIMP GetUnknown(REFGUID k, REFIID iid, void **v) override { return m_items->GetUnknown(k, iid, v); }
    STDMETHODIMP SetItem(REFGUID k, REFPROPVARIANT v) override { return m_items->SetItem(k, v); }
    STDMETHODIMP DeleteItem(REFGUID k) override { return m_items->DeleteItem(k); }
    STDMETHODIMP DeleteAllItems() override { return m_items->DeleteAllItems(); }
    STDMETHODIMP SetUINT32(REFGUID k, UINT32 v) override { return m_items->SetUINT32(k, v); }
    STDMETHODIMP SetUINT64(REFGUID k, UINT64 v) override { return m_items->SetUINT64(k, v); }
    STDMETHODIMP SetDouble(REFGUID k, double v) override { return m_items->SetDouble(k, v); }
    STDMETHODIMP SetGUID(REFGUID k, REFGUID v) override { return m_items->SetGUID(k, v); }
    STDMETHODIMP SetString(REFGUID k, LPCWSTR v) override { return m_items->SetString(k, v); }
    STDMETHODIMP SetBlob(REFGUID k, const UINT8 *v, UINT32 size) override { return m_items->SetBlob(k, v, size); }
    STDMETHODIMP SetUnknown(REFGUID k, IUnknown *v) override { return m_items->SetUnknown(k, v); }
    STDMETHODIMP LockStore() override { return m_items->LockStore(); }
    STDMETHODIMP UnlockStore() override { return m_items->UnlockStore(); }
    STDMETHODIMP GetCount(UINT32 *n) override { return m_items->GetCount(n); }
    STDMETHODIMP GetItemByIndex(UINT32 i, GUID *k, PROPVARIANT *v) override { return m_items->GetItemByIndex(i, k, v); }
    STDMETHODIMP CopyAllItems(IMFAttributes *to) override { return m_items->CopyAllItems(to); }

private:
    ~StreamAttributes()
    {
        Drop(m_items);
        Drop(m_control);
        InterlockedDecrement(&g_objects);
    }

    LONG m_refs = 1;
    IMFAttributes *m_items;
    IKsControl *m_control;
};

class CameraPlugin final : public IMFDeviceTransform, public IKsControl, public IMFRealTimeClientEx,
                           public IMFMediaEventGenerator, public IMFShutdown,
                           public IMFSampleAllocatorControl {
public:
    explicit CameraPlugin(bool deskView = false) : m_deskView(deskView) { InterlockedIncrement(&g_objects); }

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
        IKsControl *control = nullptr, *streamControl = nullptr;
        IMFAttributes *stream = nullptr, *copy = nullptr, *own = nullptr;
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
        /* The camera wants a place for the inputs even when it has none. */
        if (SUCCEEDED(hr))
            hr = camera->GetStreamIDs(inputs, &unused, 1, &id);
        if (SUCCEEDED(hr))
            hr = MFCreateAttributes(&copy, 8);
        if (SUCCEEDED(hr) && SUCCEEDED(camera->GetOutputStreamAttributes(id, &stream)) && stream)
            hr = stream->CopyAllItems(copy);
        if (SUCCEEDED(hr)) {
            if (!stream || FAILED(stream->QueryInterface(IID_IKsControl, (void **)&streamControl)))
                streamControl = Keep(control);
            own = new (std::nothrow) StreamAttributes(copy, streamControl);
            if (!own)
                hr = E_OUTOFMEMORY;
        }
        Drop(streamControl);
        Drop(stream);
        bool deskSwDewarp = false;
        desk_view_params deskParams = {};
        desk_view_params_default(&deskParams);
        if (SUCCEEDED(hr) && m_deskView)
            QueryDeskViewCaps(control, deskSwDewarp, deskParams);
        if (SUCCEEDED(hr)) {
            Lock lock(m_lock);

            if (m_shutdown) {
                hr = MF_E_SHUTDOWN;
            } else if (m_camera) {
                hr = MF_E_ALREADY_INITIALIZED;
            } else {
                m_camera = Keep(camera);
                m_control = Keep(control);
                m_attributes = Keep(own);
                m_id = id;
                m_deskSoftwareDewarp = deskSwDewarp;
                m_deskParams = deskParams;
            }
        }
        Drop(own);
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
        /* A caller may ask for one side only. */
        if ((inputSize && !inputs) || (outputSize && !outputs))
            return E_POINTER;
        if (!inputSize && !outputSize)
            return MF_E_BUFFERTOOSMALL;
        if (inputSize)
            *inputs = m_id;
        if (outputSize)
            *outputs = m_id;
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

            if (m_shutdown) {
                hr = MF_E_SHUTDOWN;
            } else {
                if (!wanted)
                    wanted = Keep(m_out.type);
                if (!wanted && state == DeviceStreamState_Run) {
                    hr = MF_E_TRANSFORM_TYPE_NOT_SET;
                } else if (state == m_out.state && SameFormat(wanted, m_out.type)) {
                    hr = S_OK;
                } else {
                    if (state != DeviceStreamState_Run || !SameFormat(wanted, m_out.type))
                        DropQueue();
                    if (state != m_in.state || !SameFormat(wanted, m_in.type)) {
                        Drop(m_wanted.type);
                        m_wanted.type = Keep(wanted);
                        m_wanted.state = state;
                        request = ++m_request;
                        m_pendingRequest = request;
                    } else {
                        Drop(m_out.type);
                        m_out.type = Keep(wanted);
                        m_out.state = state;
                    }
                }
            }
        }
        if (!request) {
            Drop(wanted);
            return hr;
        }
        /* The camera has to change first: ask for it and wait for SetInputStreamState. */
        hr = Announce(METransformInputStreamStateChanged);
        if (SUCCEEDED(hr))
            hr = WaitForInput(request);
        {
            Lock lock(m_lock);

            if (m_shutdown) {
                hr = MF_E_SHUTDOWN;
            } else if (SUCCEEDED(hr)) {
                Drop(m_out.type);
                m_out.type = Keep(wanted);
                m_out.state = state;
            } else if (m_pendingRequest == request) {
                m_pendingRequest = 0;
                ResetWanted();
            }
        }
        Drop(wanted);
        return hr;
    }
    STDMETHODIMP GetInputStreamPreferredState(DWORD id, DeviceStreamState *state, IMFMediaType **type) override
    {
        HRESULT hr = Check(id);

        if (FAILED(hr))
            return hr;
        if (!type)
            return E_POINTER;
        Lock lock(m_lock);

        if (m_shutdown)
            return MF_E_SHUTDOWN;
        const Stream &from = m_pendingRequest ? m_wanted : m_in;

        *type = nullptr;
        if (from.type) {
            hr = CloneType(from.type, type);
            if (FAILED(hr))
                return hr;
        }
        if (m_pendingRequest)
            m_handedRequest = m_pendingRequest;
        if (state)
            *state = from.state;
        return S_OK;
    }
    /* flags is the camera's own answer to the change. */
    STDMETHODIMP SetInputStreamState(DWORD id, IMFMediaType *type, DeviceStreamState state, DWORD flags) override
    {
        const HRESULT answer = (HRESULT)flags;
        IMFMediaType *copy = nullptr;
        HRESULT hr = Check(id);
        bool wake = false;

        if (FAILED(hr))
            return hr;
        if (SUCCEEDED(answer) && type)
            hr = CloneType(type, &copy);
        {
            Lock effects(m_effectsLock);
            Lock lock(m_lock);

            if (m_shutdown) {
                hr = MF_E_SHUTDOWN;
            } else {
                const ULONG handed = m_handedRequest;

                m_handedRequest = 0;
                if (handed != 0 && handed != m_pendingRequest) {
                    /*
                     * Delayed answer to an earlier request that already failed or
                     * timed out: ignore it so it cannot wake a newer waiter or
                     * leave m_in running while m_out is stopped.
                     */
                } else {
                    const bool hasPending = m_pendingRequest != 0;

                    if (SUCCEEDED(answer) && SUCCEEDED(hr) &&
                        (hasPending || state != DeviceStreamState_Run ||
                         m_out.state == DeviceStreamState_Run)) {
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
                    if (hasPending) {
                        m_answer = FAILED(answer) ? answer : hr;
                        m_answered = m_pendingRequest;
                        m_pendingRequest = 0;
                        if (FAILED(m_answer))
                            ResetWanted();
                        wake = true;
                    }
                }
            }
        }
        if (wake)
            WakeAllConditionVariable(&m_answerCame);
        Drop(copy);
        return hr;
    }
    STDMETHODIMP GetInputStreamState(DWORD id, DeviceStreamState *state) override { return State(id, m_in, state); }
    STDMETHODIMP GetOutputStreamState(DWORD id, DeviceStreamState *state) override { return State(id, m_out, state); }

    /*
     * IMFDeviceTransform: pictures. The camera service gives its reference of the
     * picture away, whatever the answer is: without a Release the camera would soon
     * have no buffer left.
     */
    STDMETHODIMP ProcessInput(DWORD id, IMFSample *sample, DWORD flags) override
    {
        const HRESULT hr = TakePicture(id, sample, flags);

        Drop(sample);
        return hr;
    }
    HRESULT TakePicture(DWORD id, IMFSample *sample, DWORD flags)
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
    /* No picture is no error: a stop or a flush may have come between the event and this call. */
    STDMETHODIMP ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER *out, DWORD *status) override
    {
        HRESULT hr = Ready();

        if (FAILED(hr))
            return hr;
        if (flags || !count || !out || !status)
            return E_INVALIDARG;
        *status = 0;
        Lock lock(m_lock);

        if (m_shutdown)
            return MF_E_SHUTDOWN;
        for (DWORD i = 0; i < count; i++) {
            if (out[i].dwStreamID != m_id)
                return MF_E_INVALIDSTREAMNUMBER;
        }
        for (DWORD i = 0; i < count; i++) {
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
        }
        return S_OK;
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
        if (!usage)
            return E_POINTER;
        if (inputId)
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
            m_pendingRequest = 0;
            m_handedRequest = 0;
            DropQueue();
            camera_effects_destroy(m_effects);
            m_effects = nullptr;
            DestroyDeskRgb();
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
        DestroyDeskRgb();
        Drop(m_events);
        InterlockedDecrement(&g_objects);
    }

    void DestroyDeskRgb()
    {
        desk_view_destroy(m_deskRgb);
        m_deskRgb = nullptr;
        std::free(m_deskRgbBuf);
        m_deskRgbBuf = nullptr;
        std::free(m_deskRgbBuf2);
        m_deskRgbBuf2 = nullptr;
        std::free(m_zoomRgbX);
        m_zoomRgbX = nullptr;
    }

    /*
     * Query AppleIsp.sys for Desk View hardware capability and optical
     * intrinsics.  Must be called without holding m_lock / m_effectsLock.
     *
     * - When the driver reports HW_TILE_GDC (e.g. T8132 BesProc Tile GDC),
     *   bypass software dewarp so frames are never double-warped.
     * - When the driver reports SUPPORTED + HAS_INTRINSICS without HW_TILE_GDC,
     *   convert its fixed-point intrinsics to double and pass to desk_view_create().
     * - Only when speaking to an older AppleIsp.sys that returns PROPSET_NOT_FOUND
     *   / NOT_FOUND, fall back to the J813/IMX958 defaults for backward compatibility.
     */
    static void QueryDeskViewCaps(IKsControl *control, bool &swDewarp, desk_view_params &params)
    {
        swDewarp = false;
        desk_view_params_default(&params);
        if (!control)
            return;

        KSPROPERTY prop = {};
        NTASI_ISP_DESKVIEW_CAPS caps = {};
        ULONG returned = 0;

        prop.Set = kPropSetDeskView;
        prop.Id = NTASI_ISP_PROPERTY_DESKVIEW_CAPS;
        prop.Flags = KSPROPERTY_TYPE_GET;
        const HRESULT hr = control->KsProperty(&prop, sizeof(prop), &caps, sizeof(caps), &returned);

        if (hr == S_OK && returned >= sizeof(caps) &&
            caps.Version == NTASI_ISP_DESKVIEW_CAPS_VERSION &&
            caps.Size >= sizeof(caps)) {
            if ((caps.Flags & NTASI_ISP_DESKVIEW_FLAG_HW_TILE_GDC) != 0u ||
                (caps.Flags & NTASI_ISP_DESKVIEW_FLAG_SUPPORTED) == 0u ||
                (caps.Flags & NTASI_ISP_DESKVIEW_FLAG_HAS_INTRINSICS) == 0u) {
                swDewarp = false;
                return;
            }
            desk_view_params queried = {};
            queried.sensor_w = (double)caps.SensorW;
            queried.sensor_h = (double)caps.SensorH;
            queried.focal_px = (double)caps.FocalMilliPx / (double)NTASI_ISP_DESKVIEW_SCALE_MILLI;
            queried.radial_k1 = (double)caps.RadialK1Micro / (double)NTASI_ISP_DESKVIEW_SCALE_MICRO;
            queried.radius_limit = (double)caps.RadiusLimitMilliPx / (double)NTASI_ISP_DESKVIEW_SCALE_MILLI;
            queried.tilt_up_deg = (double)caps.TiltUpMilliDeg / (double)NTASI_ISP_DESKVIEW_SCALE_MILLI;
            queried.z_near = (double)caps.ZNearMicro / (double)NTASI_ISP_DESKVIEW_SCALE_MICRO;
            queried.z_far = (double)caps.ZFarMicro / (double)NTASI_ISP_DESKVIEW_SCALE_MICRO;
            if (desk_view_params_valid(&queried)) {
                params = queried;
                swDewarp = true;
            }
            return;
        }

        if (hr == HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND) ||
            hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) ||
            hr == (HRESULT)0xD0000230L || /* HRESULT_FROM_NT(STATUS_PROPSET_NOT_FOUND) */
            hr == (HRESULT)0xD0000225L) { /* HRESULT_FROM_NT(STATUS_NOT_FOUND) */
            desk_view_params_default(&params);
            swDewarp = true;
        }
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

            if (now >= end) {
                if (m_pendingRequest == request) {
                    m_pendingRequest = 0;
                    ResetWanted();
                }
                return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            }
            SleepConditionVariableSRW(&m_answerCame, &m_lock, (DWORD)(end - now), 0);
        }
        return m_shutdown ? MF_E_SHUTDOWN : m_answer;
    }

    /* Caller holds m_lock. */
    void ResetWanted()
    {
        Drop(m_wanted.type);
        m_wanted.type = Keep(m_in.type);
        m_wanted.state = m_in.state;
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
        UINT32 width = 0, height = 0, rate = 0, per = 0, rawStride = 0;
        const bool haveSub = SUCCEEDED(m_in.type->GetGUID(MF_MT_SUBTYPE, &subtype));
        const bool haveSize = SUCCEEDED(MFGetAttributeSize(m_in.type, MF_MT_FRAME_SIZE, &width, &height));

        m_nv12 = haveSub && haveSize && subtype == MFVideoFormat_NV12;
        m_rgb32 = haveSub && haveSize && subtype == MFVideoFormat_RGB32;
        if (FAILED(MFGetAttributeRatio(m_in.type, MF_MT_FRAME_RATE, &rate, &per)) || !per)
            rate = per = 1;
        /* The noise filter has no time left at 60 pictures a second. */
        m_slowEnough = rate / per <= kNoiseFilterMaxFps;
        m_defaultStride = width;
        m_rgbDefaultStride = (width <= 4096u) ? (LONG)(width * 4u) : 0;
        if (SUCCEEDED(m_in.type->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
            const LONG stride = (LONG)rawStride;

            if (m_nv12 && stride >= (LONG)width)
                m_defaultStride = (UINT32)stride;
            if (m_rgb32 && width <= 4096u) {
                const LONGLONG absStride = stride >= 0 ? (LONGLONG)stride : -(LONGLONG)stride;

                if (absStride >= (LONGLONG)width * 4 && (size_t)absStride <= kMaxRgb32Stride)
                    m_rgbDefaultStride = stride;
            }
        }
        if (width != m_width || height != m_height || !m_nv12) {
            camera_effects_destroy(m_effects);
            m_effects = nullptr;
        }
        if (width != m_width || height != m_height || !m_rgb32)
            DestroyDeskRgb();
        m_width = width;
        m_height = height;
    }

    void ApplyEffects(IMFSample *sample)
    {
        camera_settings set = {};
        desk_view_params deskParams = {};
        camera_window shown = { 0, 0, 1 };
        LONGLONG time = 0;
        Lock effects(m_effectsLock);

        if (m_shutdown)
            return;
        if (m_deskView && m_rgb32) {
            camera_window win;
            bool swDewarp;
            {
                Lock lock(m_lock);
                win = m_window;
                swDewarp = m_deskSoftwareDewarp;
                deskParams = m_deskParams;
            }
            if (!swDewarp) {
                if (win.size >= 1.0f) {
                    Lock lock(m_lock);
                    m_shown = shown;
                    return;
                }
                if (m_width < 32u || m_height < 32u || m_width > 4096u || m_height > 4096u ||
                    ((m_width | m_height) & 1u) != 0u)
                    return;
                const size_t rowBytes = (size_t)m_width * 4u;
                const size_t frameBytes = rowBytes * (size_t)m_height;

                if (!m_deskRgbBuf)
                    m_deskRgbBuf = static_cast<BYTE *>(std::malloc(frameBytes));
                if (!m_zoomRgbX)
                    m_zoomRgbX = static_cast<uint16_t *>(std::malloc((size_t)m_width * sizeof(uint16_t)));
                if (!m_deskRgbBuf || !m_zoomRgbX)
                    return;
                OpenRgb32Picture pic(sample, m_width, m_height, m_rgbDefaultStride);

                if (!pic.row0)
                    return;
                for (UINT32 r = 0; r < m_height; r++)
                    std::memcpy(m_deskRgbBuf + (size_t)r * rowBytes, pic.row0 + (ptrdiff_t)r * pic.stride, rowBytes);
                desk_view_zoom_rgb32_frame(m_width, m_height, m_zoomRgbX,
                                           m_deskRgbBuf, (ptrdiff_t)rowBytes,
                                           pic.row0, pic.stride,
                                           win.x, win.y, win.size);
                shown = win;
                Lock lock(m_lock);
                m_shown = shown;
                return;
            }
            if (!m_deskRgb)
                m_deskRgb = desk_view_create(m_width, m_height, &deskParams);
            if (!m_deskRgb)
                return;
            const size_t rowBytes = (size_t)m_width * 4u;
            const size_t frameBytes = rowBytes * (size_t)m_height;

            if (!m_deskRgbBuf)
                m_deskRgbBuf = static_cast<BYTE *>(std::malloc(frameBytes));
            if (!m_deskRgbBuf)
                return;
            OpenRgb32Picture pic(sample, m_width, m_height, m_rgbDefaultStride);

            if (!pic.row0)
                return;
            for (UINT32 r = 0; r < m_height; r++)
                std::memcpy(m_deskRgbBuf + (size_t)r * rowBytes, pic.row0 + (ptrdiff_t)r * pic.stride, rowBytes);
            if (win.size < 1.0f) {
                if (!m_deskRgbBuf2)
                    m_deskRgbBuf2 = static_cast<BYTE *>(std::malloc(frameBytes));
                if (m_deskRgbBuf2) {
                    desk_view_run_rgb32(m_deskRgb, m_deskRgbBuf, (ptrdiff_t)rowBytes,
                                        m_deskRgbBuf2, (ptrdiff_t)rowBytes);
                    desk_view_zoom_rgb32(m_deskRgb, m_deskRgbBuf2, (ptrdiff_t)rowBytes,
                                         pic.row0, pic.stride, win.x, win.y, win.size);
                    shown = win;
                } else {
                    desk_view_run_rgb32(m_deskRgb, m_deskRgbBuf, (ptrdiff_t)rowBytes,
                                        pic.row0, pic.stride);
                }
            } else {
                desk_view_run_rgb32(m_deskRgb, m_deskRgbBuf, (ptrdiff_t)rowBytes,
                                    pic.row0, pic.stride);
            }
            Lock lock(m_lock);
            m_shown = shown;
            return;
        }
        if (!m_nv12)
            return;
        {
            Lock lock(m_lock);

            set.clean = m_noise != kDenoisingOff && m_slowEnough;
            set.desk_view = m_deskView && m_deskSoftwareDewarp;
            deskParams = m_deskParams;
            set.desk_params = &deskParams;
            set.view = (!m_deskView && m_follow) ? CAMERA_VIEW_FOLLOW : CAMERA_VIEW_FIXED;
            set.window = m_window;
        }
        if (!set.desk_view && !set.clean && set.view != CAMERA_VIEW_FOLLOW && set.window.size >= 1.0f) {
            if (m_effects)
                camera_effects_reset(m_effects);
            Lock lock(m_lock);

            m_shown = shown;
            return;
        }
        if (!m_effects)
            m_effects = camera_effects_create(m_width, m_height);
        if (!m_effects)
            return;
        if (FAILED(sample->GetSampleTime(&time)) || time < 0)
            time = 0;
        OpenPicture picture(sample, m_width, m_height, m_defaultStride);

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
        if (flags & KSPROPERTY_TYPE_BASICSUPPORT) {
            if (size >= sizeof(ULONG)) {
                if (!data) {
                    *hr = E_POINTER;
                } else {
                    *static_cast<ULONG *>(data) = access | KSPROPERTY_TYPE_BASICSUPPORT;
                    *returned = sizeof(ULONG);
                    *hr = S_OK;
                }
            } else {
                *returned = sizeof(ULONG);
                *hr = size ? HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) : HRESULT_FROM_WIN32(ERROR_MORE_DATA);
            }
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
        HRESULT hr = Ready();

        if (FAILED(hr))
            return hr;
        if (!Sized(flags, KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET, data, size, sizeof(*p), returned, &hr))
            return hr;
        Lock lock(m_lock);

        if (m_shutdown)
            return MF_E_SHUTDOWN;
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
        HRESULT hr = Ready();

        if (FAILED(hr))
            return hr;
        if (!Sized(flags, KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET, data, size, sizeof(*p), returned, &hr))
            return hr;
        Lock lock(m_lock);

        if (m_shutdown)
            return MF_E_SHUTDOWN;
        if (flags & KSPROPERTY_TYPE_SET) {
            const CameraWindowSetting w = p->window;

            /* The rule for this property: only while a program uses the camera. */
            if (m_out.state != DeviceStreamState_Run)
                return HRESULT_FROM_WIN32(ERROR_BAD_COMMAND);
            if (p->header.Flags == kWindowAutoFaceFraming) {
                if (m_deskView)
                    return E_INVALIDARG;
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
        const bool following = !m_deskView && m_follow;
        const camera_window &now = following ? m_shown : m_window;
        const ULONGLONG caps = m_deskView ? kWindowManual : (kWindowManual | kWindowAutoFaceFraming);

        FillHeader(&p->header, sizeof(*p), following ? kWindowAutoFaceFraming : kWindowManual, caps);
        p->window = { (LONG)(now.x * kOne), (LONG)(now.y * kOne), (LONG)(now.size * kOne), 0 };
        *returned = sizeof(*p);
        return S_OK;
    }

    /* One entry for each supported size of the camera (NV12, plus RGB32 for Desk View). */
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
            if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) &&
                (subtype == MFVideoFormat_NV12 || (m_deskView && subtype == MFVideoFormat_RGB32)))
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
    ULONG m_request = 0, m_pendingRequest = 0, m_handedRequest = 0, m_answered = 0;
    HRESULT m_answer = S_OK;

    IMFSample *m_queue[16] = {};
    ULONG m_first = 0, m_queued = 0, m_flushes = 0;

    camera_effects *m_effects = nullptr;
    desk_view *m_deskRgb = nullptr;
    BYTE *m_deskRgbBuf = nullptr, *m_deskRgbBuf2 = nullptr;
    uint16_t *m_zoomRgbX = nullptr;
    UINT32 m_width = 0, m_height = 0, m_defaultStride = 0;
    LONG m_rgbDefaultStride = 0;
    bool m_nv12 = false, m_rgb32 = false, m_slowEnough = false;

    ULONGLONG m_noise = kDenoisingAuto;
    bool m_deskView = false;
    bool m_deskSoftwareDewarp = false;
    desk_view_params m_deskParams = {};
    bool m_follow = false;
    camera_window m_window = { 0, 0, 1 }, m_shown = { 0, 0, 1 };
};

class Factory final : public IClassFactory {
public:
    constexpr explicit Factory(bool deskView) : m_deskView(deskView) {}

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
        plugin = new (std::nothrow) CameraPlugin(m_deskView);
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

private:
    bool m_deskView;
};

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **out)
{
    static Factory faceTimeFactory(false);
    static Factory deskViewFactory(true);

    if (!out)
        return E_POINTER;
    *out = nullptr;
    if (clsid == kPluginClsid)
        return faceTimeFactory.QueryInterface(iid, out);
    if (clsid == kDeskViewClsid)
        return deskViewFactory.QueryInterface(iid, out);
    return CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllCanUnloadNow()
{
    return InterlockedCompareExchange(&g_objects, 0, 0) ? S_FALSE : S_OK;
}
