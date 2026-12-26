/* SPDX-License-Identifier: MIT */
/*
 * The parts of the Windows SDK a camera plug-in needs and the open headers of
 * llvm-mingw do not have yet: interface layouts, IDs and camera properties.
 */
#ifndef AURORA_DEVICE_TRANSFORM_H
#define AURORA_DEVICE_TRANSFORM_H

#include <windows.h>
#include <mfidl.h>
#include <mftransform.h>
#include <ks.h>
#include <ksproxy.h>

#ifndef __IMFDeviceTransform_INTERFACE_DEFINED__
#define __IMFDeviceTransform_INTERFACE_DEFINED__
typedef enum _DeviceStreamState {
    DeviceStreamState_Stop = 0,
    DeviceStreamState_Pause = 1,
    DeviceStreamState_Run = 2,
    DeviceStreamState_Disabled = 3,
} DeviceStreamState;

MIDL_INTERFACE("D818FBD8-FC46-42F2-87AC-1EA2D1F9BF32")
IMFDeviceTransform : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE InitializeTransform(IMFAttributes *attributes) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetInputAvailableType(DWORD id, DWORD index, IMFMediaType **type) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetInputCurrentType(DWORD id, IMFMediaType **type) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetInputStreamAttributes(DWORD id, IMFAttributes **attributes) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetOutputAvailableType(DWORD id, DWORD index, IMFMediaType **type) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetOutputCurrentType(DWORD id, IMFMediaType **type) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetOutputStreamAttributes(DWORD id, IMFAttributes **attributes) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStreamCount(DWORD *inputs, DWORD *outputs) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStreamIDs(DWORD inputSize, DWORD *inputs, DWORD outputSize, DWORD *outputs) = 0;
    virtual HRESULT STDMETHODCALLTYPE ProcessEvent(DWORD id, IMFMediaEvent *event) = 0;
    virtual HRESULT STDMETHODCALLTYPE ProcessInput(DWORD id, IMFSample *sample, DWORD flags) = 0;
    virtual HRESULT STDMETHODCALLTYPE ProcessMessage(MFT_MESSAGE_TYPE message, ULONG_PTR param) = 0;
    virtual HRESULT STDMETHODCALLTYPE ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetInputStreamState(DWORD id, IMFMediaType *type, DeviceStreamState state, DWORD flags) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetInputStreamState(DWORD id, DeviceStreamState *state) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetOutputStreamState(DWORD id, IMFMediaType *type, DeviceStreamState state, DWORD flags) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetOutputStreamState(DWORD id, DeviceStreamState *state) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetInputStreamPreferredState(DWORD id, DeviceStreamState *state, IMFMediaType **type) = 0;
    virtual HRESULT STDMETHODCALLTYPE FlushInputStream(DWORD id, DWORD flags) = 0;
    virtual HRESULT STDMETHODCALLTYPE FlushOutputStream(DWORD id, DWORD flags) = 0;
};
__CRT_UUID_DECL(IMFDeviceTransform, 0xd818fbd8, 0xfc46, 0x42f2, 0x87, 0xac, 0x1e, 0xa2, 0xd1, 0xf9, 0xbf, 0x32)
#endif

#ifndef __IMFRealTimeClientEx_INTERFACE_DEFINED__
#define __IMFRealTimeClientEx_INTERFACE_DEFINED__
MIDL_INTERFACE("03910848-AB16-4611-B100-17B88AE2F248")
IMFRealTimeClientEx : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE RegisterThreadsEx(DWORD *taskIndex, LPCWSTR className, LONG basePriority) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnregisterThreads() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetWorkQueueEx(DWORD queue, LONG basePriority) = 0;
};
__CRT_UUID_DECL(IMFRealTimeClientEx, 0x03910848, 0xab16, 0x4611, 0xb1, 0x00, 0x17, 0xb8, 0x8a, 0xe2, 0xf2, 0x48)
#endif

#ifndef __IMFSampleAllocatorControl_INTERFACE_DEFINED__
#define __IMFSampleAllocatorControl_INTERFACE_DEFINED__
typedef enum MFSampleAllocatorUsage {
    MFSampleAllocatorUsage_UsesProvidedAllocator = 0,
    MFSampleAllocatorUsage_UsesCustomAllocator = 1,
    MFSampleAllocatorUsage_DoesNotAllocate = 2,
} MFSampleAllocatorUsage;

MIDL_INTERFACE("DA62B958-3A38-4A97-BD27-149C640C0771")
IMFSampleAllocatorControl : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetDefaultAllocator(DWORD outputId, IUnknown *allocator) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAllocatorUsage(DWORD outputId, DWORD *inputId, MFSampleAllocatorUsage *usage) = 0;
};
__CRT_UUID_DECL(IMFSampleAllocatorControl, 0xda62b958, 0x3a38, 0x4a97, 0xbd, 0x27, 0x14, 0x9c, 0x64, 0x0c, 0x07, 0x71)
#endif

/* MF_DEVICEMFT_CONNECTED_FILTER_KSCONTROL */
static const GUID kConnectedFilterKsControl = {
    0x6a2c4fa6, 0xd179, 0x41cd, { 0x95, 0x23, 0x82, 0x23, 0x71, 0xea, 0x40, 0xe5 } };

/* KSPROPERTYSETID_ExtendedCameraControl */
static const GUID kExtendedCameraControl = {
    0x1cb79112, 0xc0d2, 0x4213, { 0x9c, 0xa6, 0xcd, 0x4f, 0xdb, 0x92, 0x79, 0x72 } };

enum {
    kPropertyVideoTemporalDenoising = 37,
    kPropertyDigitalWindowConfigCaps = 42,
    kPropertyDigitalWindow = 43,
};

enum : ULONGLONG {
    kDenoisingAuto = 1,
    kDenoisingOff = 2,
    kDenoisingOn = 4,
    kWindowManual = 0,
    kWindowAutoFaceFraming = 1,
};

/* KSCAMERA_EXTENDEDPROP_HEADER */
struct CameraPropertyHeader {
    ULONG Version;
    ULONG PinId;
    ULONG Size;
    ULONG Result;
    ULONGLONG Flags;
    ULONGLONG Capability;
};
static const ULONG kFilterScope = 0xffffffffu;

/* KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_SETTING; fractions with 24 bits after the point. */
struct CameraWindowSetting {
    LONG OriginX, OriginY, WindowSize;
    ULONG Reserved;
};

/* KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_CONFIGCAPSHEADER and _CONFIGCAPS */
struct CameraWindowCapsHeader {
    ULONG Size, Count;
};
struct CameraWindowCaps {
    LONG ResolutionX, ResolutionY;
    LONG PorchTop, PorchLeft, PorchBottom, PorchRight;
    LONG NonUpscalingWindowSize, MinWindowSize, MaxWindowSize;
    LONG Reserved;
};

static_assert(sizeof(CameraPropertyHeader) == 32, "property header");
static_assert(sizeof(CameraWindowSetting) == 16, "digital window");
static_assert(sizeof(CameraWindowCaps) == 40, "digital window caps");

#endif
