/* SPDX-License-Identifier: MIT */
/* Host OS/COM boundary model. Real DDI/import/pool bodies are injected by run.py. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxw_contract.h"
#include "agx_d3dkmt_core.h"
#define APIENTRY
#define WINAPI
#define STDMETHODCALLTYPE
#define TR_LOG(...) ((void)0)
#define TRITON_DDI_GUARD(p,ret) do { if (!(p)) { ret; } } while (0)
typedef int32_t HRESULT; typedef unsigned UINT,ULONG,DWORD; typedef int BOOL,DXGI_FORMAT,D3D11_USAGE,D3D11_TEXTURE_LAYOUT,D3DDDIFORMAT; typedef size_t SIZE_T; typedef void *HANDLE;
typedef struct {uint32_t a;uint16_t b,c;uint8_t d[8];} GUID;typedef const GUID *REFIID;
#define TRUE 1
#define FALSE 0
#define S_OK 0
#define E_FAIL ((HRESULT)0x80004005)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_OUTOFMEMORY ((HRESULT)0x8007000e)
#define DXGI_ERROR_UNSUPPORTED ((HRESULT)0x887a0004)
#define FAILED(x) ((HRESULT)(x)<0)
#define SUCCEEDED(x) ((HRESULT)(x)>=0)
#define HRESULT_FROM_WIN32(x) E_FAIL
#define DXGI_FORMAT_UNKNOWN 0
#define DXGI_FORMAT_A8_UNORM 65
#define DXGI_FORMAT_BC1_TYPELESS 70
#define DXGI_FORMAT_BC5_SNORM 84
#define DXGI_FORMAT_BC6H_TYPELESS 94
#define DXGI_FORMAT_BC7_UNORM_SRGB 99
#define DXGI_FORMAT_R16G16B16A16_FLOAT 10
#define DXGI_FORMAT_R10G10B10A2_UNORM 24
#define D3DDDIFMT_A8 28
#define D3DDDIFMT_A2B10G10R10 31
#define D3DDDIFMT_A2R10G10B10 35
#define D3DDDIFMT_A16B16G16R16F 113
typedef int32_t LONG;
typedef uintptr_t ULONG_PTR;
static LONG InterlockedIncrement(volatile LONG *n) { return ++*n; }
static void tritonFdLog(const char *fmt, ...) { (void)fmt; }
#define DXGI_FORMAT_B8G8R8A8_UNORM 87
#define DXGI_FORMAT_B8G8R8A8_UNORM_SRGB 91
#define DXGI_FORMAT_B8G8R8X8_UNORM 88
#define DXGI_FORMAT_B8G8R8X8_UNORM_SRGB 93
#define DXGI_FORMAT_R8G8B8A8_UNORM 28
#define D3DDDIFMT_A8R8G8B8 21
#define D3DDDIFMT_X8R8G8B8 22
#define D3DDDIFMT_A8B8G8R8 32
#define D3D11_USAGE_DEFAULT 0
#define D3D10_DDI_USAGE_DEFAULT 0
#define D3D11_BIND_RENDER_TARGET 32
#define D3D11_BIND_SHADER_RESOURCE 8
#define D3D10_DDI_BIND_RENDER_TARGET 32
#define D3D10_DDI_BIND_SHADER_RESOURCE 8
#define D3D10_DDI_BIND_PRESENT 256
#define D3D11_RESOURCE_MISC_SHARED 2
#define D3D11_RESOURCE_MISC_SHARED_NTHANDLE 2048
#define D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX 256
#define D3D11_TEXTURE_LAYOUT_UNDEFINED 0
#define TRITON_D3D11_MISC_LINEAR_EXPORT 0x40000000u
typedef uint32_t D3DKMT_HANDLE;
typedef struct {UINT Count,Quality;} DXGI_SAMPLE_DESC;
typedef struct {UINT Width,Height,MipLevels,ArraySize;DXGI_FORMAT Format;DXGI_SAMPLE_DESC SampleDesc;D3D11_USAGE Usage;UINT BindFlags,CPUAccessFlags,MiscFlags;D3D11_TEXTURE_LAYOUT TextureLayout;} D3D11_TEXTURE2D_DESC1;
typedef D3D11_TEXTURE2D_DESC1 D3D11_TEXTURE2D_DESC;
typedef struct {void *pDrvPrivate;} D3D10DDI_HDEVICE,D3D10DDI_HRESOURCE;
typedef struct {void *handle;} D3D10DDI_HRTRESOURCE;
typedef struct {uint32_t handle;} HRESOURCE;
typedef struct {UINT hAllocation;void *pPrivateDriverData;UINT PrivateDriverDataSize;} D3DDDI_OPENALLOCATIONINFO2;
typedef struct {UINT NumAllocations;D3DDDI_OPENALLOCATIONINFO2 *pOpenAllocationInfo2;HRESOURCE hKMResource;} D3D10DDIARG_OPENRESOURCE;
typedef struct {UINT hAllocation;void *pPrivateDriverData;UINT PrivateDriverDataSize;struct{UINT Primary;}Flags;UINT VidPnSourceId;} D3DDDI_ALLOCATIONINFO2;
typedef struct {void *pPrivateDriverData;UINT PrivateDriverDataSize;HANDLE hResource;UINT NumAllocations;D3DDDI_ALLOCATIONINFO2 *pAllocationInfo2;UINT hKMResource;} D3DDDICB_ALLOCATE;
typedef struct {
    HANDLE hResource;
    UINT NumAllocations;
    const D3DKMT_HANDLE *HandleList;
} D3DDDICB_DEALLOCATE;
struct agx_bo;typedef struct {struct agx_bo *bo;unsigned refs;} ID3D11Texture2D;typedef ID3D11Texture2D ID3D11Resource;
typedef struct {unsigned refs;} ID3D11Device1;
typedef struct {ID3D11Device1 *pDev1;D3D10DDI_HRTRESOURCE hRTDevice;struct{HRESULT(*pfnAllocateCb)(HANDLE,D3DDDICB_ALLOCATE*);HRESULT(*pfnDeallocateCb)(HANDLE,D3DDDICB_DEALLOCATE*);}KTCallbacks;HRESULT error;void *pCtx1;BOOL presentLockInit;} TRITON_DEVICE,*PTRITON_DEVICE;
typedef struct {ID3D11Resource *pResource;ID3D11Texture2D *pPresentStaging;SIZE_T PresentAllocationSize,ScanoutRowPitch;BOOL CreatedAsPrimary,IsLinearScanout,UsesCpuPresentCopy,DeallocateByRuntimeResource,IsShared,OwnsKmResource,IsPresentable,HoldsDeviceRef;UINT hKMResource,hKMAllocation,Width,Height,Depth,MipLevels,ArraySize,BindFlags;DXGI_FORMAT Format;DXGI_SAMPLE_DESC SampleDesc;D3D11_USAGE Usage;D3D10DDI_HRTRESOURCE hRTResource,hAllocationRTResource;} TRITON_RESOURCE,*PTRITON_RESOURCE;
static unsigned checks;
static void check(bool q,const char *s){if(!q){fprintf(stderr,"FAIL %s\n",s);abort();}checks++;printf("PASS %s\n",s);}
static void ID3D11Resource_Release(ID3D11Resource*);
#define ID3D11Texture2D_Release ID3D11Resource_Release
static void ID3D11Device1_AddRef(ID3D11Device1*d){d->refs++;}
static void ID3D11Device1_Release(ID3D11Device1*d){assert(d->refs);d->refs--;}
static HRESULT ID3D11Device1_QueryInterface(ID3D11Device1*,REFIID,void**);
static void tritonSetError(PTRITON_DEVICE d,HRESULT h){d->error=h;}
static BOOL tritonBridgeRuntimeDeviceRequested(void);
static void tritonDeallocateRuntimeResource(PTRITON_DEVICE d,HANDLE h,UINT a);
static DWORD GetLastError(void){return 1;}
static BOOL CloseHandle(HANDLE h){(void)h;return TRUE;}

static HRESULT tritonDeviceFlushAndWait(PTRITON_DEVICE d) { (void)d; abort(); }
