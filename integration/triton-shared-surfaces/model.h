/* SPDX-License-Identifier: MIT */
/* What the cut-out driver functions need from Windows and the backend. Flag
 * values are those of d3d10umddi.h and d3d11.h. The GPU is one counter: how
 * often the driver waited for it. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define APIENTRY
#define CALLBACK
#define TRUE 1
#define FALSE 0
#define S_OK 0
#define E_FAIL ((HRESULT)0x80004005)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define FAILED(hr) ((hr) < 0)
#define MAX_PATH 260
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))
#define TR_LOG(...) ((void)0)
#define tritonFdLog(...) ((void)0)
#define FD_COUNT(c) ((void)0)
#define TRITON_DDI_GUARD(owner, failure) ((void)0)
#define TRITON_DDI_PROGRESS() ((void)0)
typedef int BOOL, HRESULT;
typedef int32_t LONG;
typedef unsigned UINT;
typedef uint32_t DWORD;
typedef uint16_t WCHAR;
typedef void *PVOID, *HANDLE;
typedef int INIT_ONCE, *PINIT_ONCE;
#define INIT_ONCE_STATIC_INIT 0
#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedDecrement(p) __atomic_sub_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedCompareExchange(p, v, old) \
    ((void)(v), (void)(old), __atomic_load_n((p), __ATOMIC_SEQ_CST))

/* d3d10umddi.h */
#define D3D10_DDI_BIND_SHADER_RESOURCE 0x8u
#define D3D10_DDI_BIND_RENDER_TARGET 0x20u
#define D3D10_DDI_BIND_PRESENT 0x80u
#define D3D10_DDI_USAGE_DEFAULT 0u
#define D3D10_DDI_RESOURCE_MISC_SHARED 0x2u
#define D3D10_DDI_RESOURCE_MISC_REMOTE 0x400u
#define D3D11_1DDI_RESOURCE_MISC_RESTRICTED_CONTENT 0x800u
#define D3D11_1DDI_RESOURCE_MISC_RESTRICT_SHARED_RESOURCE_DRIVER 0x1000u
/* d3d11.h */
#define D3D11_BIND_SHADER_RESOURCE 0x8u
#define D3D11_BIND_RENDER_TARGET 0x20u
enum { D3D10DDIRESOURCE_BUFFER = 1, D3D10DDIRESOURCE_TEXTURE1D, D3D10DDIRESOURCE_TEXTURE2D,
       D3D10DDIRESOURCE_TEXTURE3D, D3D10DDIRESOURCE_TEXTURECUBE };
enum { D3D11_RTV_DIMENSION_BUFFER = 1, D3D11_RTV_DIMENSION_TEXTURE1D, D3D11_RTV_DIMENSION_TEXTURE1DARRAY,
       D3D11_RTV_DIMENSION_TEXTURE2D, D3D11_RTV_DIMENSION_TEXTURE2DARRAY, D3D11_RTV_DIMENSION_TEXTURE2DMS,
       D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY, D3D11_RTV_DIMENSION_TEXTURE3D };

typedef struct { void *pDrvPrivate; } D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, D3D10DDI_HRENDERTARGETVIEW,
    D3D10DDI_HRTRENDERTARGETVIEW;
typedef struct { void *handle; } D3D10DDI_HRTRESOURCE;
typedef struct { UINT Count, Quality; } DXGI_SAMPLE_DESC;
typedef struct { UINT TexelWidth, TexelHeight, TexelDepth; } D3D10DDI_MIPINFO;
typedef struct {
    const D3D10DDI_MIPINFO *pMipInfoList;
    UINT Format, MipLevels, ArraySize, BindFlags, MiscFlags, MapFlags, Usage, ByteStride;
    DXGI_SAMPLE_DESC SampleDesc;
    const void *pPrimaryDesc;
} D3D11DDIARG_CREATERESOURCE;
typedef struct { struct { UINT handle; } hKMResource; } D3D10DDIARG_OPENRESOURCE;
typedef struct { UINT hAllocation; } D3DDDI_OPENALLOCATIONINFO2;
typedef struct { UINT BindFlags; } D3D11_TEXTURE2D_DESC;
typedef struct { UINT FirstElement, NumElements, MipSlice, FirstArraySlice, ArraySize, FirstWSlice, FirstW, WSize,
                 PlaneSlice; } VIEW_FIELDS;
typedef struct { D3D10DDI_HRESOURCE hDrvResource; UINT Format, ResourceDimension;
                 VIEW_FIELDS Buffer, Tex1D, Tex2D, Tex3D, TexCube;
} D3D10DDIARG_CREATERENDERTARGETVIEW, D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW;
typedef struct { UINT Format, ViewDimension; VIEW_FIELDS Buffer, Texture1D, Texture1DArray, Texture2D, Texture2DArray,
                 Texture2DMSArray, Texture3D; } D3D11_RENDER_TARGET_VIEW_DESC, D3D11_RENDER_TARGET_VIEW_DESC1;

/* The backend: a view creation that can be told to fail. */
typedef struct { int unused; } ID3D11RenderTargetView, ID3D11RenderTargetView1;
static ID3D11RenderTargetView host_view;
static BOOL host_view_fails;
static HRESULT host_create_view(void *resource, ID3D11RenderTargetView **out)
{
    assert(resource != NULL);
    *out = host_view_fails ? NULL : &host_view;
    return host_view_fails ? E_FAIL : S_OK;
}
#define ID3D11Device1_CreateRenderTargetView(dev, res, desc, out) ((void)(desc), host_create_view((res), (out)))
#define ID3D11Device3_CreateRenderTargetView1(dev, res, desc, out) \
    ((void)(desc), host_create_view((res), (ID3D11RenderTargetView **)(out)))
#define ID3D11DeviceContext1_Flush(ctx) ((void)(ctx))
#define ID3D11DeviceContext3_Flush1(ctx, type, event) ((void)(ctx), (void)(type))
#define tritonContextFlagToEnum(type) (type)

typedef enum { TRITON_VIEW_RTV } TRITON_VIEW_KIND;
typedef struct TRITON_VIEWLINK { TRITON_VIEW_KIND kind; struct TRITON_VIEWLINK *pNext, **ppPrev; } TRITON_VIEWLINK;
typedef struct { void *pDev1, *pDev3, *pCtx1, *pCtx3; volatile LONG sharedSurfacesLive; HRESULT error;
} TRITON_DEVICE, *PTRITON_DEVICE;
typedef struct {
    void *pResource;
    D3D10DDI_HRTRESOURCE hRTResource;
    UINT Format, Width, Height, Depth, MipLevels, ArraySize, BindFlags, MiscFlags, MapFlags, Usage, ByteStride;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT hKMResource, hKMAllocation;
    BOOL IsPresentable, IsShared, OwnsKmResource, CountsSharedSurface, IsOpenedSurface, CreatedAsPrimary;
    TRITON_VIEWLINK *pViewList;
} TRITON_RESOURCE, *PTRITON_RESOURCE;
typedef struct { TRITON_VIEWLINK link; PTRITON_RESOURCE pResource; ID3D11RenderTargetView *pRTV;
} TRITON_RTVIEW, *PTRITON_RTVIEW;

static unsigned host_waits;
static BOOL host_is_dwm, host_wait_switch;
static HRESULT tritonDeviceFlushAndWait(PTRITON_DEVICE pD) { (void)pD; ++host_waits; return S_OK; }
static BOOL tritonCheckDeviceRemoved(PTRITON_DEVICE pD) { (void)pD; return FALSE; }
static int tritonSharedFlushWaitOn(void) { return host_wait_switch; }
static DWORD GetModuleFileNameW(void *module, WCHAR *out, DWORD cap) { (void)module; (void)cap; out[0] = 0; return 1; }
static int tritonFdBaseNameIs(const uint16_t *image, DWORD len, const char *name)
{ (void)image; (void)len; assert(!strcmp(name, "dwm.exe")); return host_is_dwm; }
static void InitOnceExecuteOnce(INIT_ONCE *once, BOOL (*fn)(PINIT_ONCE, PVOID, PVOID *), PVOID param, PVOID *ctx)
{ if (!*once) { *once = 1; (void)fn(once, param, ctx); } }
static void tritonSetError(PTRITON_DEVICE pD, HRESULT hr) { if (pD) pD->error = hr; }
static void tritonResourceHoldDevice(PTRITON_DEVICE pD, PTRITON_RESOURCE r) { (void)pD; (void)r; }
