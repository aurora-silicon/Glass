/* SPDX-License-Identifier: MIT */
/* Jackson Sparks was here.. */
/*
 * AppleDisplayExtIdd.c -- UMDF 2.33 + IddCx 1.10 Indirect Display Driver
 * for Apple Silicon external DisplayPort (dcpext0/1 / AppleDisplayExt.sys).
 *
 * Exposes the USB-C DP Alt Mode monitor of each port as a native Windows 11
 * display (Extend / Duplicate, SDR & HDR10), receiving DWM frames rendered by
 * the Apple M5 GPU (AppleAgxWddm.sys) and streaming them to
 * \\.\AppleDisplayExt\<port> via IOCTL_APPLE_DISPEXT_PRESENT_FRAME.
 */

#define COBJMACROS
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cfgmgr32.h>
#include <wdf.h>
#include <IddCx.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <string.h>

#include "../AppleDisplayExt/AppleDisplayExtIoctl.h"
#include "AppleDisplayExtIddHdrCore.h"
#include "AppleDisplayPortLink.h"

int _fltused = 0;

static SRWLOCK g_HdrLutsLock = SRWLOCK_INIT;
static IDD_EXT_HDR_LUTS g_HdrLuts;

static VOID EnsureHdrLutsInitialized(VOID)
{
    if (g_HdrLuts.Initialized != 0u) {
        return;
    }
    AcquireSRWLockExclusive(&g_HdrLutsLock);
    if (g_HdrLuts.Initialized == 0u) {
        IddExtInitHdrLuts(&g_HdrLuts);
    }
    ReleaseSRWLockExclusive(&g_HdrLutsLock);
}

#pragma function(memset)
void * __cdecl memset(void *dst, int val, size_t len)
{
    unsigned char *p = (unsigned char *)dst;
    uint64_t v64 = (unsigned char)val;
    v64 |= v64 << 8;
    v64 |= v64 << 16;
    v64 |= v64 << 32;
    while (len >= 8u && (((uintptr_t)p) & 7u) == 0u) {
        *(uint64_t *)p = v64;
        p += 8u;
        len -= 8u;
    }
    while (len--) *p++ = (unsigned char)val;
    return dst;
}
#pragma function(memcpy)
void * __cdecl memcpy(void *dst, const void *src, size_t len)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7u) == 0u) {
        while (len >= 8u) {
            *(uint64_t *)d = *(const uint64_t *)s;
            d += 8u;
            s += 8u;
            len -= 8u;
        }
    }
    while (len--) *d++ = *s++;
    return dst;
}

static volatile LONG g_ForceWarpFallback = 0;
static volatile LONG g_ConsecAccessLost = 0;

static VOID IddTrace(_In_ const char *Msg)
{
    UNREFERENCED_PARAMETER(Msg);
}

static VOID IddTraceHex(_In_ const char *Tag, UINT64 Val)
{
    char buf[128];
    const char *hex = "0123456789ABCDEF";
    int p = 0, i;
    while (Tag[p] && p < 90) { buf[p] = Tag[p]; p++; }
    buf[p++] = ' '; buf[p++] = '0'; buf[p++] = 'x';
    for (i = 60; i >= 0; i -= 4) buf[p++] = hex[(Val >> i) & 0xF];
    buf[p] = 0;
    IddTrace(buf);
}

/* Valid 128-byte EDID 1.4 block: DTD#1 1920x1080@60Hz (preferred), DTD#2 2560x1664@60Hz (Clone), Name "Display 2" */
static const BYTE kDefaultEdid[128] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00,
    0x06, 0x10, 0x01, 0x81, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x24, 0x01, 0x04, 0xA5, 0x35, 0x1E, 0x78,
    0x02, 0xEE, 0x95, 0xA3, 0x54, 0x4C, 0x99, 0x26,
    0x0F, 0x50, 0x54, 0x21, 0x08, 0x00, 0xD1, 0xC0,
    0x81, 0xC0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x3A,
    0x80, 0x18, 0x71, 0x38, 0x2D, 0x40, 0x58, 0x2C,
    0x45, 0x00, 0x0F, 0x28, 0x21, 0x00, 0x00, 0x1E,
    0x00, 0x00, 0x00, 0xFD, 0x00, 0x18, 0xF0, 0x1E,
    0xFF, 0x3C, 0x00, 0x0A, 0x20, 0x20, 0x20, 0x20,
    0x20, 0x20, 0x00, 0x00, 0x00, 0xFC, 0x00, 0x44,
    0x69, 0x73, 0x70, 0x6C, 0x61, 0x79, 0x20, 0x32,
    0x0A, 0x20, 0x20, 0x20, 0x14, 0x6D, 0x00, 0xA0,
    0xA0, 0x80, 0x2F, 0x60, 0x30, 0x20, 0x36, 0x00,
    0x0F, 0x57, 0x21, 0x00, 0x00, 0x1E, 0x00, 0xB8
};

#define IDD_PORT_COUNT APPLE_DISPEXT_MAX_PORTS

enum {
    IDD_OUT_SDR8  = 0u,
    IDD_OUT_SDR10 = 1u,
    IDD_OUT_HDR10 = 2u,
};

/* One USB-C port: at most one monitor, with its own hotplug thread. */
typedef struct _IDD_PORT_CTX {
    UINT32        Port;
    IDDCX_ADAPTER Adapter;
    IDDCX_MONITOR Monitor;
    UINT32        ActiveWidth;
    UINT32        ActiveHeight;
    UINT32        ActiveFps;
    UINT32        CloneWidth;
    UINT32        CloneHeight;
    UINT32        CloneFpsNum;
    UINT32        CloneFpsDen;
    UINT32        HwModeCount;
    APPLE_DISPEXT_TIMING_MODE HwModes[APPLE_DISPEXT_MAX_MODES];
    IDD_EXT_COLOR_CAPS ColorCaps;
    volatile LONG ActiveOutputMode;
    HANDLE        HotplugStopEvent;
    HANDLE        HotplugThread;
    IDD_PORT_LINK HotplugLink;             /* the hotplug thread's */
    BYTE          DynamicEdid[IDD_EDID_HDR_SIZE];
    UINT32        DynamicEdidSize;
} IDD_PORT_CTX, *PIDD_PORT_CTX;

typedef struct _IDD_ADAPTER_CTX {
    WDFDEVICE     WdfDevice;
    IDDCX_ADAPTER Adapter;
    HANDLE        PresenceStopEvent;
    HANDLE        PresenceThread;
    IDD_PORT_LINK PresenceLinks[IDD_PORT_COUNT];   /* the presence thread's */
    LONG          AdapterInitInFlight;
    LONG          AdapterInitSucceeded;
    UINT32        AdapterInitGen;
    IDD_PORT_CTX  Ports[IDD_PORT_COUNT];   /* used in the adapter object's context only */
} IDD_ADAPTER_CTX, *PIDD_ADAPTER_CTX;

#define IDD_CONV_WORKERS 3u

typedef struct _IDD_CONV_JOB {
    UINT32        Kind;
    const UINT8  *Src;
    UINT32        SrcPitch;
    UINT8        *Dst;
    UINT32        DstPitch;
    UINT32        Width;
    UINT32        StartY;
    UINT32        RowCount;
} IDD_CONV_JOB;

typedef struct _IDD_MONITOR_CTX IDD_MONITOR_CTX, *PIDD_MONITOR_CTX;

typedef struct _IDD_CONV_WORKER_ARG {
    PIDD_MONITOR_CTX MCtx;
    UINT32           Slot;
} IDD_CONV_WORKER_ARG;

struct _IDD_MONITOR_CTX {
    PIDD_PORT_CTX        PortCtx;
    SRWLOCK              SwapChainLock;
    BOOL                 MonitorClosing;
    IDDCX_SWAPCHAIN      SwapChain;
    HANDLE               AvailableEvent;
    HANDLE               StopEvent;
    HANDLE               ThreadHandle;
    ID3D11Device        *D3dDevice;
    ID3D11DeviceContext *D3dCtx;
    ID3D11Texture2D     *StagingTex;
    UINT32               StagingW;
    UINT32               StagingH;
    DXGI_FORMAT          StagingFmt;
    IDD_PORT_LINK        PresentLink;    /* the swap chain thread's */
    UINT8               *ConvBuf;
    UINT32               ConvBufBytes;
    UINT8               *ScaleBuf;
    UINT32               ScaleBufBytes;
    HANDLE               ConvWorkers[IDD_CONV_WORKERS];
    HANDLE               ConvStartEvents[IDD_CONV_WORKERS];
    HANDLE               ConvDoneEvents[IDD_CONV_WORKERS];
    IDD_CONV_JOB         ConvJobs[IDD_CONV_WORKERS];
    IDD_CONV_WORKER_ARG  ConvWorkerArgs[IDD_CONV_WORKERS];
    volatile LONG        ConvStop;
    BOOL                 ConvPoolReady;
    LUID                 RenderLuid;
    BOOL                 UsingHardwareGpu;
    BOOL                 HasDefaultHdrMeta;
    IDDCX_HDR10_METADATA DefaultHdrMeta;
};

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(IDD_ADAPTER_CTX, IddGetAdapterCtx)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(IDD_MONITOR_CTX, IddGetMonitorCtx)

/* EvtIddCxParseMonitorDescription only gets the EDID; its serial number names the port. */
typedef struct _IDD_MODE_CACHE {
    APPLE_DISPEXT_TIMING_MODE HwModes[APPLE_DISPEXT_MAX_MODES];
    UINT32 HwModeCount;
    UINT32 ActiveWidth;
    UINT32 ActiveHeight;
    UINT32 ActiveFps;
    UINT32 CloneWidth;
    UINT32 CloneHeight;
    UINT32 CloneFpsNum;
    UINT32 CloneFpsDen;
    UINT32 HdrSupported;
    UINT32 Sdr10Supported;
} IDD_MODE_CACHE;

static SRWLOCK g_ModeCacheLock = SRWLOCK_INIT;
static IDD_MODE_CACHE g_ModeCache[IDD_PORT_COUNT];
static SRWLOCK g_AdapterStateLock = SRWLOCK_INIT;
static volatile WDFDEVICE g_IddWdfDevice = NULL;
static BOOL   g_WarpLuidCached = FALSE;
static LUID   g_WarpLuid = { 0, 0 };

static HANDLE OpenPort(UINT32 Port)
{
    char Name[] = APPLE_DISPEXT_WIN32_DEVICE_NAME "\\0";

    Name[sizeof(Name) - 2u] = (char)('0' + Port);
    return CreateFileA(Name, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static HANDLE OpenDispExtOverlapped(UINT32 UnusedPort)
{
    UNREFERENCED_PARAMETER(UnusedPort);
    return CreateFileA(
        APPLE_DISPEXT_WIN32_DEVICE_NAME,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
}

/*
 * Wait for a state-change notification from AppleDisplayExt.sys via
 * IOCTL_APPLE_DISPEXT_WAIT_EVENT, or until StopEvent is signaled or
 * FallbackMs elapses. Returns FALSE iff StopEvent was signaled.
 * Reuses IDD_PORT_LINK (AppleDisplayPortLink.h L1-L17) so PnP QUERYREMOVE /
 * REMOVECOMPLETE cancel the overlapped IO, close the handle safely, unregister
 * CM notifications without leaking, and reopen cleanly after live updates.
 */
static BOOL WaitDispExtEvent(
    _Inout_ PIDD_PORT_LINK Link,
    _In_opt_ HANDLE IoEvent,
    _In_ HANDLE StopEvent,
    _Inout_ UINT32 *pLastSeq,
    _In_ DWORD FallbackMs,
    _Inout_ BOOL *pSupported)
{
    APPLE_DISPEXT_WAIT_EVENT_REQ Req;
    APPLE_DISPEXT_WAIT_EVENT_RESP Resp;
    OVERLAPPED Ov;
    DWORD Bytes = 0u;
    HANDLE Handles[3];
    HANDLE h = INVALID_HANDLE_VALUE;
    IDD_LINK_RESULT LinkRes;
    BOOL Sent = FALSE;
    BOOL Failed = FALSE;
    DWORD Err = 0u;
    DWORD W;

    if (WaitForSingleObject(StopEvent, 0u) == WAIT_OBJECT_0) {
        return FALSE;
    }
    if (!*pSupported || IoEvent == NULL ||
        Link->WakeEvent == NULL || Link->IdleEvent == NULL) {
        return WaitForSingleObject(StopEvent, FallbackMs) == WAIT_TIMEOUT;
    }

    LinkRes = IddLinkBegin(Link, 0u, OpenDispExtOverlapped, &h);
    if (LinkRes != IddLinkOpen) {
        DWORD WaitMs = (LinkRes == IddLinkAsked && FallbackMs > 50u) ? 50u : FallbackMs;
        return WaitForSingleObject(StopEvent, WaitMs) == WAIT_TIMEOUT;
    }

    /* Link->Lock is held and h is valid; submit overlapped IO under Lock (L2, L15). */
    memset(&Req, 0, sizeof(Req));
    memset(&Resp, 0, sizeof(Resp));
    memset(&Ov, 0, sizeof(Ov));
    Req.LastSeq = *pLastSeq;
    ResetEvent(IoEvent);
    Ov.hEvent = IoEvent;

    Sent = DeviceIoControl(h, IOCTL_APPLE_DISPEXT_WAIT_EVENT,
                           &Req, sizeof(Req), &Resp, sizeof(Resp), &Bytes, &Ov);
    if (Sent) {
        if (Bytes >= sizeof(Resp)) {
            *pLastSeq = Resp.EventSeq;
        }
        IddLinkEnd(Link, FALSE);
        return WaitForSingleObject(StopEvent, 0u) != WAIT_OBJECT_0;
    }

    Err = GetLastError();
    if (Err != ERROR_IO_PENDING) {
        if (Err == ERROR_INVALID_FUNCTION || Err == ERROR_NOT_SUPPORTED) {
            *pSupported = FALSE;
        }
        IddLinkEnd(Link, TRUE);
        return WaitForSingleObject(StopEvent, FallbackMs) == WAIT_TIMEOUT;
    }

    IddLinkMarkPending(Link);

    Handles[0] = StopEvent;
    Handles[1] = IoEvent;
    Handles[2] = Link->WakeEvent;
    W = WaitForMultipleObjects(3u, Handles, FALSE, FallbackMs);
    if (W == WAIT_OBJECT_0 + 1u) {
        if (GetOverlappedResult(h, &Ov, &Bytes, FALSE)) {
            if (Bytes >= sizeof(Resp)) {
                *pLastSeq = Resp.EventSeq;
            }
        } else {
            DWORD ResErr = GetLastError();
            if (ResErr == ERROR_INVALID_FUNCTION || ResErr == ERROR_NOT_SUPPORTED) {
                *pSupported = FALSE;
            }
            Failed = TRUE;
        }
        IddLinkEndOverlapped(Link, Failed);
        return WaitForSingleObject(StopEvent, 0u) != WAIT_OBJECT_0;
    }

    (VOID)CancelIoEx(h, &Ov);
    if (GetOverlappedResult(h, &Ov, &Bytes, TRUE)) {
        if (Bytes >= sizeof(Resp)) {
            *pLastSeq = Resp.EventSeq;
        }
    } else if (GetLastError() != ERROR_OPERATION_ABORTED) {
        Failed = TRUE;
    }
    IddLinkEndOverlapped(Link, Failed);
    if (W == WAIT_OBJECT_0) {
        return FALSE;
    }
    if (W == WAIT_OBJECT_0 + 2u) {
        /* Woken by PnP removal notice; pause briefly without holding any handle. */
        return WaitForSingleObject(StopEvent, 50u) == WAIT_TIMEOUT;
    }
    return WaitForSingleObject(StopEvent, 0u) != WAIT_OBJECT_0;
}

typedef LONG (WINAPI *PFN_GetDisplayConfigBufferSizes)(UINT32, UINT32 *, UINT32 *);
typedef LONG (WINAPI *PFN_QueryDisplayConfig)(
    UINT32, UINT32 *, DISPLAYCONFIG_PATH_INFO *, UINT32 *, DISPLAYCONFIG_MODE_INFO *,
    DISPLAYCONFIG_TOPOLOGY_ID *);
typedef LONG (WINAPI *PFN_RegOpenKeyExA)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
typedef LONG (WINAPI *PFN_RegEnumKeyExA)(HKEY, DWORD, LPSTR, LPDWORD, LPDWORD, LPSTR, LPDWORD, PFILETIME);
typedef LONG (WINAPI *PFN_RegQueryValueExA)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LONG (WINAPI *PFN_RegCloseKey)(HKEY);

static UINT32 RoundDivU32(UINT32 Num, UINT32 Den)
{
    UINT64 Den64 = (Den != 0u) ? (UINT64)Den : 1ULL;
    UINT64 Val = ((UINT64)Num + (Den64 / 2ULL)) / Den64;
    return (Val > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (UINT32)Val;
}

static BOOL StrHasPrefixA(const char *S, const char *Prefix)
{
    while (*Prefix) {
        if (*S != *Prefix) return FALSE;
        S++;
        Prefix++;
    }
    return TRUE;
}

static BOOL FirstSegmentContainsA(const char *S, const char *Needle)
{
    size_t nLen = 0;
    const char *p;
    while (Needle[nLen]) nLen++;
    if (nLen == 0) return FALSE;
    for (p = S; *p && *p != '+' && *p != '^'; p++) {
        size_t i = 0;
        while (i < nLen && p[i] && p[i] != '+' && p[i] != '^' && p[i] == Needle[i]) i++;
        if (i == nLen) return TRUE;
    }
    return FALSE;
}

/*
 * Dynamically discover the built-in internal panel's resolution and exact rational
 * refresh rate so Win+P Duplicate/Clone matches any Apple Silicon MacBook/iMac
 * (M1-M6) rather than hardcoding a single panel geometry.
 */
static VOID QueryInternalPanelMode(_Inout_ PIDD_PORT_CTX ACtx)
{
    UINT32 BestW = 0u, BestH = 0u, BestNum = 60u, BestDen = 1u;
    BOOL Found = FALSE;

    /* Primary: QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS) via user32.dll for the exact
     * internal display source resolution and target rational vSyncFreq. */
    {
        HMODULE hUser32 = LoadLibraryA("user32.dll");
        if (hUser32 != NULL) {
            PFN_GetDisplayConfigBufferSizes pGetSizes =
                (PFN_GetDisplayConfigBufferSizes)(void *)GetProcAddress(hUser32, "GetDisplayConfigBufferSizes");
            PFN_QueryDisplayConfig pQuery =
                (PFN_QueryDisplayConfig)(void *)GetProcAddress(hUser32, "QueryDisplayConfig");
            if (pGetSizes != NULL && pQuery != NULL) {
                UINT32 PathCount = 0u, ModeCount = 0u;
                if (pGetSizes(QDC_ONLY_ACTIVE_PATHS, &PathCount, &ModeCount) == ERROR_SUCCESS &&
                    PathCount > 0u && ModeCount > 0u && PathCount <= 32u && ModeCount <= 128u) {
                    DISPLAYCONFIG_PATH_INFO *Paths = (DISPLAYCONFIG_PATH_INFO *)HeapAlloc(
                        GetProcessHeap(), 0, sizeof(DISPLAYCONFIG_PATH_INFO) * PathCount);
                    DISPLAYCONFIG_MODE_INFO *Modes = (DISPLAYCONFIG_MODE_INFO *)HeapAlloc(
                        GetProcessHeap(), 0, sizeof(DISPLAYCONFIG_MODE_INFO) * ModeCount);
                    if (Paths != NULL && Modes != NULL &&
                        pQuery(QDC_ONLY_ACTIVE_PATHS, &PathCount, Paths, &ModeCount, Modes, NULL) == ERROR_SUCCESS) {
                        UINT32 Pass, i;
                        /* Pass 0: strictly INTERNAL panel; Pass 1: any non-external-DP active output */
                        for (Pass = 0u; Pass < 2u && !Found; Pass++) {
                            for (i = 0u; i < PathCount; i++) {
                                UINT32 sIdx = Paths[i].sourceInfo.modeInfoIdx;
                                UINT32 tIdx = Paths[i].targetInfo.modeInfoIdx;
                                DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech = Paths[i].targetInfo.outputTechnology;
                                if (Pass == 0u && tech != DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL) {
                                    continue;
                                }
                                if (Pass == 1u && tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL) {
                                    continue;
                                }
                                if (sIdx < ModeCount && Modes[sIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                                    UINT32 W = Modes[sIdx].sourceMode.width;
                                    UINT32 H = Modes[sIdx].sourceMode.height;
                                    if (W >= 640u && H >= 480u && W <= 8192u && H <= 8192u) {
                                        BestW = W;
                                        BestH = H;
                                        BestNum = 60u;
                                        BestDen = 1u;
                                        if (tIdx < ModeCount && Modes[tIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
                                            UINT32 n = Modes[tIdx].targetMode.targetVideoSignalInfo.vSyncFreq.Numerator;
                                            UINT32 d = Modes[tIdx].targetMode.targetVideoSignalInfo.vSyncFreq.Denominator;
                                            if (n > 0u && d > 0u && (n / d) >= 24u && (n / d) <= 240u) {
                                                BestNum = n;
                                                BestDen = d;
                                            }
                                        }
                                        Found = TRUE;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (Paths != NULL) HeapFree(GetProcessHeap(), 0, Paths);
                    if (Modes != NULL) HeapFree(GetProcessHeap(), 0, Modes);
                }
            }
            FreeLibrary(hUser32);
        }
    }

    /* Secondary: hardware DXGI adapter output (AppleAgxWddm) */
    if (!Found) {
        IDXGIFactory2 *Factory = NULL;
        if (SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&Factory)) && Factory != NULL) {
            IDXGIAdapter1 *Adapter = NULL;
            UINT aIdx;
            for (aIdx = 0u; !Found && SUCCEEDED(IDXGIFactory2_EnumAdapters1(Factory, aIdx, &Adapter)); aIdx++) {
                DXGI_ADAPTER_DESC1 ADesc;
                memset(&ADesc, 0, sizeof(ADesc));
                IDXGIAdapter1_GetDesc1(Adapter, &ADesc);
                if ((ADesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0u && ADesc.VendorId != 0x1414u) {
                    IDXGIOutput *Output = NULL;
                    if (SUCCEEDED(IDXGIAdapter1_EnumOutputs(Adapter, 0u, &Output)) && Output != NULL) {
                        DXGI_OUTPUT_DESC ODesc;
                        memset(&ODesc, 0, sizeof(ODesc));
                        if (SUCCEEDED(IDXGIOutput_GetDesc(Output, &ODesc))) {
                            LONG W = ODesc.DesktopCoordinates.right - ODesc.DesktopCoordinates.left;
                            LONG H = ODesc.DesktopCoordinates.bottom - ODesc.DesktopCoordinates.top;
                            if (W >= 640 && H >= 480 && W <= 8192 && H <= 8192) {
                                UINT ModeCnt = 0u;
                                BestW = (UINT32)W;
                                BestH = (UINT32)H;
                                BestNum = 60u;
                                BestDen = 1u;
                                if (SUCCEEDED(IDXGIOutput_GetDisplayModeList(
                                        Output, DXGI_FORMAT_B8G8R8A8_UNORM, 0u, &ModeCnt, NULL)) &&
                                    ModeCnt > 0u && ModeCnt <= 256u) {
                                    DXGI_MODE_DESC *List = (DXGI_MODE_DESC *)HeapAlloc(
                                        GetProcessHeap(), 0, sizeof(DXGI_MODE_DESC) * ModeCnt);
                                    if (List != NULL) {
                                        if (SUCCEEDED(IDXGIOutput_GetDisplayModeList(
                                                Output, DXGI_FORMAT_B8G8R8A8_UNORM, 0u, &ModeCnt, List))) {
                                            UINT m;
                                            for (m = 0u; m < ModeCnt; m++) {
                                                if (List[m].Width == BestW && List[m].Height == BestH &&
                                                    List[m].RefreshRate.Numerator > 0u &&
                                                    List[m].RefreshRate.Denominator > 0u) {
                                                    BestNum = List[m].RefreshRate.Numerator;
                                                    BestDen = List[m].RefreshRate.Denominator;
                                                }
                                            }
                                        }
                                        HeapFree(GetProcessHeap(), 0, List);
                                    }
                                }
                                Found = TRUE;
                            }
                        }
                        IDXGIOutput_Release(Output);
                    }
                }
                IDXGIAdapter1_Release(Adapter);
                Adapter = NULL;
            }
            IDXGIFactory2_Release(Factory);
        }
    }

    /* Tertiary (Session 0 WUDFHost-safe): read Windows CCD GraphicsDrivers\Configuration
     * for the most recent primary internal panel entry (ActiveSize + exact rational VSyncFreq). */
    if (!Found) {
        HMODULE hAdv = LoadLibraryA("advapi32.dll");
        if (hAdv != NULL) {
            PFN_RegOpenKeyExA pOpen  = (PFN_RegOpenKeyExA)(void *)GetProcAddress(hAdv, "RegOpenKeyExA");
            PFN_RegEnumKeyExA pEnum  = (PFN_RegEnumKeyExA)(void *)GetProcAddress(hAdv, "RegEnumKeyExA");
            PFN_RegQueryValueExA pQry = (PFN_RegQueryValueExA)(void *)GetProcAddress(hAdv, "RegQueryValueExA");
            PFN_RegCloseKey pClose   = (PFN_RegCloseKey)(void *)GetProcAddress(hAdv, "RegCloseKey");
            if (pOpen != NULL && pEnum != NULL && pQry != NULL && pClose != NULL) {
                HKEY hCfg = NULL;
                if (pOpen(HKEY_LOCAL_MACHINE,
                          "SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers\\Configuration",
                          0u, KEY_READ, &hCfg) == ERROR_SUCCESS && hCfg != NULL) {
                    UINT64 BestTs = 0ULL;
                    BOOL BestHasRat = FALSE;
                    DWORD idx;
                    for (idx = 0u; idx < 256u; idx++) {
                        char Name[512];
                        DWORD NameLen = sizeof(Name);
                        LONG EnumRc;
                        HKEY hSet = NULL, hSub = NULL;
                        UINT64 Ts = 0ULL;
                        DWORD Sz, Type;
                        DWORD Cx = 0u, Cy = 0u, VNum = 0u, VDen = 0u;

                        EnumRc = pEnum(hCfg, idx, Name, &NameLen, NULL, NULL, NULL, NULL);
                        if (EnumRc == ERROR_MORE_DATA) {
                            continue;
                        }
                        if (EnumRc != ERROR_SUCCESS) {
                            break;
                        }
                        /* Skip simulated/generic keys and our own IddCx EDID (year 2026 = _01_07EA_) */
                        if (StrHasPrefixA(Name, "SIMULATED") ||
                            StrHasPrefixA(Name, "NOEDID") ||
                            StrHasPrefixA(Name, "MSNIL") ||
                            FirstSegmentContainsA(Name, "_01_07EA_")) {
                            continue;
                        }
                        if (pOpen(hCfg, Name, 0u, KEY_READ, &hSet) != ERROR_SUCCESS || hSet == NULL) {
                            continue;
                        }
                        Sz = sizeof(Ts);
                        Type = 0u;
                        (VOID)pQry(hSet, "Timestamp", NULL, &Type, (LPBYTE)&Ts, &Sz);

                        if (pOpen(hSet, "00\\00", 0u, KEY_READ, &hSub) == ERROR_SUCCESS && hSub != NULL) {
                            Sz = sizeof(Cx);   (VOID)pQry(hSub, "ActiveSize.cx", NULL, NULL, (LPBYTE)&Cx, &Sz);
                            Sz = sizeof(Cy);   (VOID)pQry(hSub, "ActiveSize.cy", NULL, NULL, (LPBYTE)&Cy, &Sz);
                            Sz = sizeof(VNum); (VOID)pQry(hSub, "VSyncFreq.Numerator", NULL, NULL, (LPBYTE)&VNum, &Sz);
                            Sz = sizeof(VDen); (VOID)pQry(hSub, "VSyncFreq.Denominator", NULL, NULL, (LPBYTE)&VDen, &Sz);
                            pClose(hSub);
                        }
                        pClose(hSet);

                        if (Cx >= 640u && Cy >= 480u && Cx <= 8192u && Cy <= 8192u) {
                            BOOL HasRat = FALSE;
                            UINT32 CandNum = 60u, CandDen = 1u;
                            if (VNum > 0u && VDen > 0u && VNum < 0x80000000u && VDen < 0x80000000u) {
                                UINT32 Hz = RoundDivU32(VNum, VDen);
                                if (Hz >= 24u && Hz <= 240u) {
                                    CandNum = VNum;
                                    CandDen = VDen;
                                    HasRat = TRUE;
                                }
                            }
                            /* Prefer entries with an exact rational VSyncFreq (single-panel CCD
                             * keys often store 0xFFFFFFFE = UNSPECIFIED); tie-break by Timestamp. */
                            if (!Found || (HasRat && !BestHasRat) || (HasRat == BestHasRat && Ts >= BestTs)) {
                                BestTs     = Ts;
                                BestHasRat = HasRat;
                                BestW      = Cx;
                                BestH      = Cy;
                                BestNum    = CandNum;
                                BestDen    = CandDen;
                                Found      = TRUE;
                            }
                        }
                    }
                    pClose(hCfg);
                }
            }
            FreeLibrary(hAdv);
        }
    }

    if (Found) {
        ACtx->CloneWidth  = BestW;
        ACtx->CloneHeight = BestH;
        ACtx->CloneFpsNum = BestNum;
        ACtx->CloneFpsDen = BestDen;
    } else if (ACtx->CloneWidth < 640u || ACtx->CloneHeight < 480u) {
        ACtx->CloneWidth  = 2560u;
        ACtx->CloneHeight = 1664u;
        ACtx->CloneFpsNum = 60u;
        ACtx->CloneFpsDen = 1u;
    }
}

static VOID WriteEdidDtd(_Out_writes_(18) BYTE *Dtd, UINT32 W, UINT32 H, UINT32 Fps, UINT16 WidthMm, UINT16 HeightMm)
{
    /* Reduced-blanking CVT-style timing descriptor for clean EDID 1.4 parsing */
    UINT32 HBlank = (W >= 3840u) ? 160u : ((W == 1920u && H == 1080u) ? 280u : 160u);
    UINT32 VBlank = (H >= 2160u) ? 62u : ((W == 1920u && H == 1080u) ? 45u : 45u);
    UINT32 HSyncOff = (W == 1920u && H == 1080u) ? 88u : 48u;
    UINT32 HSyncW   = (W == 1920u && H == 1080u) ? 44u : 32u;
    UINT32 VSyncOff = 4u;
    UINT32 VSyncW   = 5u;
    UINT64 PclkHz   = (UINT64)(W + HBlank) * (UINT64)(H + VBlank) * (UINT64)(Fps ? Fps : 60u);
    UINT32 Pclk10k  = (UINT32)((PclkHz + 5000ULL) / 10000ULL);
    if (Pclk10k == 0u) Pclk10k = 14850u;
    if (Pclk10k > 65535u) Pclk10k = 65535u;

    memset(Dtd, 0, 18);
    Dtd[0]  = (BYTE)(Pclk10k & 0xFFu);
    Dtd[1]  = (BYTE)((Pclk10k >> 8) & 0xFFu);
    Dtd[2]  = (BYTE)(W & 0xFFu);
    Dtd[3]  = (BYTE)(HBlank & 0xFFu);
    Dtd[4]  = (BYTE)((((W >> 8) & 0x0Fu) << 4) | ((HBlank >> 8) & 0x0Fu));
    Dtd[5]  = (BYTE)(H & 0xFFu);
    Dtd[6]  = (BYTE)(VBlank & 0xFFu);
    Dtd[7]  = (BYTE)((((H >> 8) & 0x0Fu) << 4) | ((VBlank >> 8) & 0x0Fu));
    Dtd[8]  = (BYTE)(HSyncOff & 0xFFu);
    Dtd[9]  = (BYTE)(HSyncW & 0xFFu);
    Dtd[10] = (BYTE)(((VSyncOff & 0x0Fu) << 4) | (VSyncW & 0x0Fu));
    Dtd[11] = (BYTE)((((HSyncOff >> 8) & 0x03u) << 6) | (((HSyncW >> 8) & 0x03u) << 4) |
                     (((VSyncOff >> 4) & 0x03u) << 2) | ((VSyncW >> 4) & 0x03u));
    Dtd[12] = (BYTE)(WidthMm & 0xFFu);
    Dtd[13] = (BYTE)(HeightMm & 0xFFu);
    Dtd[14] = (BYTE)((((WidthMm >> 8) & 0x0Fu) << 4) | ((HeightMm >> 8) & 0x0Fu));
    Dtd[15] = 0u;
    Dtd[16] = 0u;
    Dtd[17] = 0x1Eu; /* Non-interlaced, digital separate sync, +H +V */
}

static VOID HwModeToRational(UINT16 FpsInt, UINT16 FpsFrac, _Out_ UINT32 *Num, _Out_ UINT32 *Den);

static BOOL HasRealHwModes(_In_reads_(Count) const APPLE_DISPEXT_TIMING_MODE *Modes, UINT32 Count)
{
    UINT32 i;
    for (i = 0; i < Count && i < APPLE_DISPEXT_MAX_MODES; i++) {
        UINT32 W = Modes[i].Width;
        UINT32 H = Modes[i].Height;
        if (!Modes[i].Valid || W < 640u || H < 480u) continue;
        if ((UINT64)(((W * 4u) + 63u) & ~63u) * (UINT64)H > (36u * 1024u * 1024u)) continue;
        if ((Modes[i].Reserved[0] & 0x40u) == 0u) {
            return TRUE;
        }
    }
    return FALSE;
}

static VOID SelectPreferredHwMode(
    _In_reads_(HwModeCount) const APPLE_DISPEXT_TIMING_MODE *HwModes,
    UINT32 HwModeCount,
    UINT32 FallbackW,
    UINT32 FallbackH,
    UINT32 FallbackFps,
    _Out_ UINT32 *OutW,
    _Out_ UINT32 *OutH,
    _Out_ UINT32 *OutNum,
    _Out_ UINT32 *OutDen)
{
    UINT32 BestW = (FallbackW >= 640u) ? FallbackW : 1920u;
    UINT32 BestH = (FallbackH >= 480u) ? FallbackH : 1080u;
    UINT32 BestNum = (FallbackFps >= 24u) ? FallbackFps : 60u;
    UINT32 BestDen = 1u;
    BOOL FilterSynthetic = HasRealHwModes(HwModes, HwModeCount);
    UINT32 i;

    /*
     * Pick the native (largest area <= 36 MiB) standard resolution first,
     * preferring the highest refresh rate at that resolution that fits cleanly
     * inside uncompressed HBR3 4-lane bandwidth (<= 550 Mpix/s, e.g.
     * 3840x2160@60Hz HDR10 or 2560x1440@144Hz). Higher-refresh DSC modes
     * (3840x2160@120/144Hz) remain in the reported mode table for explicit
     * selection in Display Settings.
     */
    {
        UINT64 BestPixels = 0ULL;
        UINT32 BestHz = 0u;
        for (i = 0u; i < HwModeCount && i < APPLE_DISPEXT_MAX_MODES; i++) {
            UINT32 W = HwModes[i].Width;
            UINT32 H = HwModes[i].Height;
            UINT32 Num = 60u, Den = 1u;
            UINT32 Hz;
            UINT32 EffW;
            UINT64 Pixels;
            UINT64 PixRate;
            if (!HwModes[i].Valid || W < 640u || H < 480u) continue;
            if (FilterSynthetic && (HwModes[i].Reserved[0] & 0x40u) != 0u) continue;
            if ((UINT64)(((W * 4u) + 63u) & ~63u) * (UINT64)H > (36u * 1024u * 1024u)) continue;
            HwModeToRational(HwModes[i].FpsInt, HwModes[i].FpsFrac, &Num, &Den);
            Hz = RoundDivU32(Num, Den);
            if (Hz < 24u || Hz > 240u) continue;
            /* Keep standard 16:9 UHD (3840x2160) ahead of synthetic DCI 4096x2160. */
            EffW = (W == 4096u && H == 2160u) ? 3839u : W;
            Pixels = (UINT64)EffW * (UINT64)H;
            PixRate = Pixels * (UINT64)Hz;
            if (PixRate > 550000000ULL) continue;
            if (Pixels > BestPixels || (Pixels == BestPixels && Hz > BestHz)) {
                BestPixels = Pixels;
                BestHz = Hz;
                BestW = W;
                BestH = H;
                BestNum = Num;
                BestDen = Den;
            }
        }
    }

    *OutW = BestW;
    *OutH = BestH;
    *OutNum = BestNum;
    *OutDen = BestDen;
}

static VOID BuildDynamicEdid(
    _In_ const IDD_PORT_CTX *ACtx,
    _Out_writes_(IDD_EDID_HDR_SIZE) BYTE *Edid,
    _Out_ UINT32 *OutSize)
{
    BYTE BaseEdid[IDD_EDID_SDR_SIZE];
    UINT32 PrefW = 1920u, PrefH = 1080u, PrefNum = 60u, PrefDen = 1u;
    UINT32 PrefFps;
    UINT32 MinHz, MaxHz;
    UINT32 MaxW, MaxH;
    BOOL FilterSynthetic = HasRealHwModes(ACtx->HwModes, ACtx->HwModeCount);
    UINT32 i;
    UINT16 WidthMm = 527u, HeightMm = 296u; /* 24" 16:9 default */
    BYTE Sum = 0;

    SelectPreferredHwMode(
        ACtx->HwModes, ACtx->HwModeCount,
        ACtx->ActiveWidth, ACtx->ActiveHeight, ACtx->ActiveFps,
        &PrefW, &PrefH, &PrefNum, &PrefDen);
    PrefFps = RoundDivU32(PrefNum, PrefDen);
    if (PrefFps < 24u) PrefFps = 60u;
    MinHz = PrefFps;
    MaxHz = PrefFps;
    MaxW = PrefW;
    MaxH = PrefH;

    for (i = 0; i < ACtx->HwModeCount && i < APPLE_DISPEXT_MAX_MODES; i++) {
        UINT32 W = ACtx->HwModes[i].Width;
        UINT32 H = ACtx->HwModes[i].Height;
        UINT32 Hz = (UINT32)ACtx->HwModes[i].FpsInt + ((ACtx->HwModes[i].FpsFrac >= 32768u) ? 1u : 0u);
        if (!ACtx->HwModes[i].Valid || W < 640u || H < 480u) continue;
        if (FilterSynthetic && (ACtx->HwModes[i].Reserved[0] & 0x40u) != 0u) continue;
        if (Hz >= 24u && Hz < MinHz) MinHz = Hz;
        if (Hz <= 240u && Hz > MaxHz) MaxHz = Hz;
        if ((UINT64)W * (UINT64)H > (UINT64)MaxW * (UINT64)MaxH) {
            MaxW = W;
            MaxH = H;
        }
    }
    if (MinHz < 24u) MinHz = 24u;
    if (MaxHz < 60u) MaxHz = 60u;
    if (MaxHz > 240u) MaxHz = 240u;

    /* Scale physical size cleanly for 4K / ultrawide / 16:10 panels */
    if (MaxW >= 3840u) {
        WidthMm = 597u; HeightMm = 336u; /* 27" 16:9 */
    } else if (PrefW * 10u == PrefH * 16u) {
        WidthMm = 518u; HeightMm = 324u; /* 24" 16:10 */
    }

    memcpy(BaseEdid, kDefaultEdid, IDD_EDID_SDR_SIZE);

    /* Unique product code reflecting live preferred timing so Windows tracks per-monitor settings */
    BaseEdid[10] = (BYTE)((PrefW >> 4) & 0xFFu);
    BaseEdid[11] = (BYTE)(((PrefH >> 4) & 0x7Fu) | 0x80u);
    /* Serial number = port + 1: settings stay with the port */
    BaseEdid[12] = (BYTE)(ACtx->Port + 1u);
    /* Physical size in cm */
    BaseEdid[21] = (BYTE)((WidthMm + 5u) / 10u);
    BaseEdid[22] = (BYTE)((HeightMm + 5u) / 10u);

    /* Descriptor 1 (offset 54): Preferred hardware timing from dcpext0 */
    WriteEdidDtd(&BaseEdid[54], PrefW, PrefH, PrefFps, WidthMm, HeightMm);

    /* Descriptor 2 (offset 72): Monitor Range Limits reflecting live HwModes[] */
    BaseEdid[72] = 0x00; BaseEdid[73] = 0x00; BaseEdid[74] = 0x00; BaseEdid[75] = 0xFD; BaseEdid[76] = 0x00;
    BaseEdid[77] = (BYTE)MinHz;
    BaseEdid[78] = (BYTE)MaxHz;
    BaseEdid[79] = 30u;  /* Min H-rate kHz */
    BaseEdid[80] = 255u; /* Max H-rate kHz */
    BaseEdid[81] = 255u; /* Max pixel clock 2550 MHz (supports 4K 120/144Hz+) */
    BaseEdid[82] = 0x00; BaseEdid[83] = 0x0A;
    memset(&BaseEdid[84], 0x20, 6);

    /* Descriptor 3 (offset 90): Monitor Name, one per port */
    BaseEdid[90] = 0x00; BaseEdid[91] = 0x00; BaseEdid[92] = 0x00; BaseEdid[93] = 0xFC; BaseEdid[94] = 0x00;
    {
        memcpy(&BaseEdid[95], "USB-C 1\n     ", 13);
        BaseEdid[101] = (BYTE)('1' + ACtx->Port);
    }

    /* Descriptor 4 (offset 108): dynamically discovered internal panel DTD so Duplicate/Clone works on any Mac */
    {
        UINT32 CloneW = (ACtx->CloneWidth >= 640u && ACtx->CloneWidth <= 4095u) ? ACtx->CloneWidth : 2560u;
        UINT32 CloneH = (ACtx->CloneHeight >= 480u && ACtx->CloneHeight <= 4095u) ? ACtx->CloneHeight : 1664u;
        UINT32 CloneHz = (ACtx->CloneFpsDen != 0u)
            ? RoundDivU32(ACtx->CloneFpsNum, ACtx->CloneFpsDen)
            : 60u;
        if (CloneHz < 24u || CloneHz > 240u) CloneHz = 60u;
        WriteEdidDtd(&BaseEdid[108], CloneW, CloneH, CloneHz, WidthMm, HeightMm);
    }

    /* Recompute EDID 1.4 base block checksum */
    for (i = 0; i < 127u; i++) {
        Sum = (BYTE)(Sum + BaseEdid[i]);
    }
    BaseEdid[127] = (BYTE)(0u - Sum);

    if (ACtx->ColorCaps.HdrSupported != 0u) {
        IddExtAppendHdrCtaBlock(BaseEdid, Edid);
        *OutSize = IDD_EDID_HDR_SIZE;
    } else {
        memcpy(Edid, BaseEdid, IDD_EDID_SDR_SIZE);
        *OutSize = IDD_EDID_SDR_SIZE;
    }
}



static __declspec(noinline) VOID QueryHardwareMode(_Inout_ PIDD_PORT_CTX Ctx)
{
    HANDLE h = OpenPort(Ctx->Port);
    Ctx->ActiveWidth  = 1920u;
    Ctx->ActiveHeight = 1080u;
    Ctx->ActiveFps    = 60u;
    Ctx->HwModeCount  = 0u;
    memset(&Ctx->ColorCaps, 0, sizeof(Ctx->ColorCaps));
    InterlockedExchange(&Ctx->ActiveOutputMode, (LONG)IDD_OUT_SDR8);
    if (h != INVALID_HANDLE_VALUE) {
        APPLE_DISPEXT_STATUS st;
        APPLE_DISPEXT_COLOR_INFO cinfo;
        DWORD br = 0;
        memset(&st, 0, sizeof(st));
        if (DeviceIoControl(h, IOCTL_APPLE_DISPEXT_GET_STATUS, NULL, 0, &st, sizeof(st), &br, NULL)) {
            if (st.ActiveWidth >= 640u && st.ActiveHeight >= 480u) {
                Ctx->ActiveWidth  = st.ActiveWidth;
                Ctx->ActiveHeight = st.ActiveHeight;
                Ctx->ActiveFps    = (st.ActiveFps >= 24u) ? st.ActiveFps : 60u;
            }
            if (st.TimingModeCount > 0u) {
                UINT32 cnt = (st.TimingModeCount > APPLE_DISPEXT_MAX_MODES) ? APPLE_DISPEXT_MAX_MODES : st.TimingModeCount;
                memcpy(Ctx->HwModes, st.Modes, sizeof(APPLE_DISPEXT_TIMING_MODE) * cnt);
                Ctx->HwModeCount = cnt;
            }
        }
        memset(&cinfo, 0, sizeof(cinfo));
        br = 0;
        if (DeviceIoControl(h, IOCTL_APPLE_DISPEXT_GET_COLOR_INFO, NULL, 0, &cinfo, sizeof(cinfo), &br, NULL)) {
            IddExtSelectColorModes(&cinfo, &Ctx->ColorCaps);
        }
        CloseHandle(h);
    }
    QueryInternalPanelMode(Ctx);

    AcquireSRWLockExclusive(&g_ModeCacheLock);
    {
        IDD_MODE_CACHE *Cache = &g_ModeCache[Ctx->Port];
        memcpy(Cache->HwModes, Ctx->HwModes, sizeof(Cache->HwModes));
        Cache->HwModeCount  = Ctx->HwModeCount;
        Cache->ActiveWidth  = Ctx->ActiveWidth;
        Cache->ActiveHeight = Ctx->ActiveHeight;
        Cache->ActiveFps    = Ctx->ActiveFps;
        Cache->CloneWidth   = Ctx->CloneWidth;
        Cache->CloneHeight  = Ctx->CloneHeight;
        Cache->CloneFpsNum  = Ctx->CloneFpsNum;
        Cache->CloneFpsDen  = Ctx->CloneFpsDen;
        Cache->HdrSupported = Ctx->ColorCaps.HdrSupported;
        Cache->Sdr10Supported = Ctx->ColorCaps.Sdr10Supported;
    }
    ReleaseSRWLockExclusive(&g_ModeCacheLock);
}

static VOID HwModeToRational(UINT16 FpsInt, UINT16 FpsFrac, _Out_ UINT32 *Num, _Out_ UINT32 *Den)
{
    if (FpsInt == 59u && FpsFrac > 50000u) {
        *Num = 60000u; *Den = 1001u;
    } else if (FpsInt == 29u && FpsFrac > 50000u) {
        *Num = 30000u; *Den = 1001u;
    } else if (FpsInt == 23u && FpsFrac > 50000u) {
        *Num = 24000u; *Den = 1001u;
    } else {
        UINT32 hz = (UINT32)FpsInt + ((FpsFrac >= 32768u) ? 1u : 0u);
        if (hz < 24u) hz = 60u;
        *Num = hz; *Den = 1u;
    }
}

static VOID FillSignalInfoRational(
    _Out_ DISPLAYCONFIG_VIDEO_SIGNAL_INFO *Sig,
    UINT32 W, UINT32 H, UINT32 FpsNum, UINT32 FpsDen, UINT32 VSyncDiv)
{
    UINT32 DenSafe = (FpsDen != 0u) ? FpsDen : 1u;
    UINT32 FpsApprox = RoundDivU32(FpsNum, DenSafe);
    UINT64 hNum = (UINT64)FpsNum * (UINT64)H;
    UINT64 hDen = (UINT64)DenSafe;
    while (hNum > 0xFFFFFFFFULL && hDen > 1ULL) {
        hNum >>= 1;
        hDen >>= 1;
    }
    if (hNum > 0xFFFFFFFFULL) {
        hNum = (UINT64)(FpsApprox ? FpsApprox : 60u) * (UINT64)H;
        hDen = 1ULL;
    }
    memset(Sig, 0, sizeof(*Sig));
    Sig->totalSize.cx = W;
    Sig->totalSize.cy = H;
    Sig->activeSize.cx = W;
    Sig->activeSize.cy = H;
    Sig->AdditionalSignalInfo.vSyncFreqDivider = VSyncDiv;
    Sig->AdditionalSignalInfo.videoStandard = 255;
    Sig->vSyncFreq.Numerator = FpsNum;
    Sig->vSyncFreq.Denominator = DenSafe;
    Sig->hSyncFreq.Numerator = (UINT32)hNum;
    Sig->hSyncFreq.Denominator = (UINT32)(hDen ? hDen : 1ULL);
    Sig->pixelRate = (UINT64)(FpsApprox ? FpsApprox : 60u) * (UINT64)W * (UINT64)H;
    Sig->scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
}

static VOID FillSignalInfo(_Out_ DISPLAYCONFIG_VIDEO_SIGNAL_INFO *Sig, UINT32 W, UINT32 H, UINT32 Fps, UINT32 VSyncDiv)
{
    FillSignalInfoRational(Sig, W, H, Fps, 1u, VSyncDiv);
}

typedef struct _IDD_KMT_ADAPTERINFO {
    UINT32 hAdapter;
    LUID   AdapterLuid;
    UINT32 NumOfSources;
    INT32  bPrecisePresentRegionsPreferred;
} IDD_KMT_ADAPTERINFO;

typedef struct _IDD_KMT_ENUMADAPTERS2 {
    UINT32               NumAdapters;
    IDD_KMT_ADAPTERINFO *pAdapters;
} IDD_KMT_ENUMADAPTERS2;

typedef struct _IDD_KMT_QUERYADAPTERINFO {
    UINT32 hAdapter;
    UINT32 Type;
    VOID  *pPrivateDriverData;
    UINT32 PrivateDriverDataSize;
} IDD_KMT_QUERYADAPTERINFO;

typedef struct _IDD_KMT_CLOSEADAPTER {
    UINT32 hAdapter;
} IDD_KMT_CLOSEADAPTER;

typedef LONG (WINAPI *PFN_D3DKMTEnumAdapters2)(IDD_KMT_ENUMADAPTERS2 *);
typedef LONG (WINAPI *PFN_D3DKMTQueryAdapterInfo)(IDD_KMT_QUERYADAPTERINFO *);
typedef LONG (WINAPI *PFN_D3DKMTCloseAdapter)(IDD_KMT_CLOSEADAPTER *);

/*
 * Discover a real hardware render GPU LUID via D3DKMTEnumAdapters2 +
 * KMTQAITYPE_ADAPTERTYPE (15). Unlike DXGI EnumAdapters1, this explicitly
 * excludes display-only / IndirectDisplayDevice adapters (e.g. our own
 * IndirectKmd adapter) and software adapters (WARP).
 */
static BOOL FindHardwareAdapterLuid(_Out_ LUID *OutLuid)
{
    HMODULE hGdi;
    PFN_D3DKMTEnumAdapters2 pEnum;
    PFN_D3DKMTQueryAdapterInfo pQuery;
    PFN_D3DKMTCloseAdapter pClose;
    IDD_KMT_ENUMADAPTERS2 EnumInfo;
    IDD_KMT_ADAPTERINFO *Infos = NULL;
    UINT32 i;
    BOOL Found = FALSE;

    OutLuid->LowPart = 0;
    OutLuid->HighPart = 0;

    hGdi = LoadLibraryA("gdi32.dll");
    if (hGdi == NULL) {
        return FALSE;
    }
    pEnum  = (PFN_D3DKMTEnumAdapters2)(void *)GetProcAddress(hGdi, "D3DKMTEnumAdapters2");
    pQuery = (PFN_D3DKMTQueryAdapterInfo)(void *)GetProcAddress(hGdi, "D3DKMTQueryAdapterInfo");
    pClose = (PFN_D3DKMTCloseAdapter)(void *)GetProcAddress(hGdi, "D3DKMTCloseAdapter");
    if (pEnum == NULL || pQuery == NULL || pClose == NULL) {
        FreeLibrary(hGdi);
        return FALSE;
    }

    memset(&EnumInfo, 0, sizeof(EnumInfo));
    if (pEnum(&EnumInfo) < 0 || EnumInfo.NumAdapters == 0u || EnumInfo.NumAdapters > 64u) {
        FreeLibrary(hGdi);
        return FALSE;
    }

    Infos = (IDD_KMT_ADAPTERINFO *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(IDD_KMT_ADAPTERINFO) * EnumInfo.NumAdapters);
    if (Infos == NULL) {
        FreeLibrary(hGdi);
        return FALSE;
    }

    EnumInfo.pAdapters = Infos;
    if (pEnum(&EnumInfo) >= 0) {
        for (i = 0u; i < EnumInfo.NumAdapters; i++) {
            UINT32 TypeVal = 0u;
            IDD_KMT_QUERYADAPTERINFO Q;
            LONG qst;

            memset(&Q, 0, sizeof(Q));
            Q.hAdapter = Infos[i].hAdapter;
            Q.Type = 15u; /* KMTQAITYPE_ADAPTERTYPE */
            Q.pPrivateDriverData = &TypeVal;
            Q.PrivateDriverDataSize = sizeof(TypeVal);
            qst = pQuery(&Q);

            /* Require RenderSupported (bit 0) and exclude SoftwareDevice (bit 2)
             * and IndirectDisplayDevice (bit 6). */
            if (!Found && qst >= 0 &&
                (TypeVal & 0x01u) != 0u &&
                (TypeVal & 0x04u) == 0u &&
                (TypeVal & 0x40u) == 0u) {
                *OutLuid = Infos[i].AdapterLuid;
                Found = TRUE;
            }
        }
        for (i = 0u; i < EnumInfo.NumAdapters; i++) {
            if (Infos[i].hAdapter != 0u) {
                IDD_KMT_CLOSEADAPTER Ca;
                Ca.hAdapter = Infos[i].hAdapter;
                pClose(&Ca);
            }
        }
    }

    HeapFree(GetProcessHeap(), 0, Infos);
    FreeLibrary(hGdi);
    return Found;
}

static BOOL FindWarpAdapterLuid(_Out_ LUID *OutLuid)
{
    IDXGIFactory2 *Factory = NULL;
    IDXGIAdapter1 *Adapter = NULL;
    UINT i;
    BOOL Found = FALSE;

    AcquireSRWLockShared(&g_ModeCacheLock);
    if (g_WarpLuidCached) {
        *OutLuid = g_WarpLuid;
        ReleaseSRWLockShared(&g_ModeCacheLock);
        return TRUE;
    }
    ReleaseSRWLockShared(&g_ModeCacheLock);

    OutLuid->LowPart = 0;
    OutLuid->HighPart = 0;

    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&Factory))) {
        return FALSE;
    }

    for (i = 0; ; i++) {
        DXGI_ADAPTER_DESC1 Desc;
        if (FAILED(IDXGIFactory2_EnumAdapters1(Factory, i, &Adapter))) {
            break;
        }
        memset(&Desc, 0, sizeof(Desc));
        IDXGIAdapter1_GetDesc1(Adapter, &Desc);
        if ((Desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            *OutLuid = Desc.AdapterLuid;
            Found = TRUE;
            IDXGIAdapter1_Release(Adapter);
            break;
        }
        IDXGIAdapter1_Release(Adapter);
    }

    IDXGIFactory2_Release(Factory);
    if (Found) {
        AcquireSRWLockExclusive(&g_ModeCacheLock);
        g_WarpLuid = *OutLuid;
        g_WarpLuidCached = TRUE;
        ReleaseSRWLockExclusive(&g_ModeCacheLock);
    }
    return Found;
}

static HRESULT CreateD3dDeviceForLuid(LUID AdapterLuid, ID3D11Device **OutDev, ID3D11DeviceContext **OutCtx)
{
    IDXGIFactory2 *Factory = NULL;
    IDXGIAdapter1 *Adapter = NULL;
    HRESULT hr;
    UINT i;

    *OutDev = NULL;
    *OutCtx = NULL;

    hr = CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&Factory);
    if (FAILED(hr)) return hr;

    for (i = 0; ; i++) {
        DXGI_ADAPTER_DESC1 Desc;
        hr = IDXGIFactory2_EnumAdapters1(Factory, i, &Adapter);
        if (FAILED(hr)) break;
        memset(&Desc, 0, sizeof(Desc));
        IDXGIAdapter1_GetDesc1(Adapter, &Desc);
        if (Desc.AdapterLuid.LowPart == AdapterLuid.LowPart &&
            Desc.AdapterLuid.HighPart == AdapterLuid.HighPart) {
            break;
        }
        IDXGIAdapter1_Release(Adapter);
        Adapter = NULL;
    }

    if (Adapter != NULL) {
        D3D_FEATURE_LEVEL Fl;
        hr = D3D11CreateDevice(
            (IDXGIAdapter *)Adapter,
            D3D_DRIVER_TYPE_UNKNOWN,
            NULL,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            NULL, 0,
            D3D11_SDK_VERSION,
            OutDev, &Fl, OutCtx);
        IDXGIAdapter1_Release(Adapter);
    } else {
        D3D_FEATURE_LEVEL Fl;
        hr = D3D11CreateDevice(
            NULL,
            D3D_DRIVER_TYPE_HARDWARE,
            NULL,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            NULL, 0,
            D3D11_SDK_VERSION,
            OutDev, &Fl, OutCtx);
    }

    IDXGIFactory2_Release(Factory);
    return hr;
}

static VOID SendBlankFrame(UINT32 Port)
{
    HANDLE h = OpenPort(Port);
    if (h != INVALID_HANDLE_VALUE) {
        APPLE_DISPEXT_PRESENT_REQ Req;
        DWORD br = 0;
        memset(&Req, 0, sizeof(Req));
        Req.Flags = APPLE_DISPEXT_PRESENT_FLAG_BLANK;
        DeviceIoControl(h, IOCTL_APPLE_DISPEXT_PRESENT_FRAME, &Req, sizeof(Req), NULL, 0, &br, NULL);
        CloseHandle(h);
    }
}

static VOID ScaleBgraAspectFit(
    _In_ const UINT8 *Src, UINT32 SrcW, UINT32 SrcH, UINT32 SrcPitch,
    _Out_ UINT8 *Dst, UINT32 DstW, UINT32 DstH)
{
    UINT32 dstStride = DstW * 4u;
    UINT32 fitW, fitH, offX, offY, y, x;

    /* Clear letterbox/pillarbox margins to opaque black */
    for (y = 0; y < DstH; y++) {
        UINT32 *Row = (UINT32 *)(Dst + (size_t)y * dstStride);
        for (x = 0; x < DstW; x++) Row[x] = 0xFF000000u;
    }

    if (SrcW == 0u || SrcH == 0u || DstW == 0u || DstH == 0u) return;

    if ((UINT64)SrcW * DstH >= (UINT64)DstW * SrcH) {
        fitW = DstW;
        fitH = (UINT32)(((UINT64)DstW * SrcH) / SrcW);
    } else {
        fitH = DstH;
        fitW = (UINT32)(((UINT64)DstH * SrcW) / SrcH);
    }
    if (fitW == 0u) fitW = 1u;
    if (fitH == 0u) fitH = 1u;
    offX = (DstW - fitW) / 2u;
    offY = (DstH - fitH) / 2u;

    for (y = 0; y < fitH; y++) {
        UINT64 fy = ((UINT64)y * ((UINT64)SrcH << 8)) / fitH;
        UINT32 sy0 = (UINT32)(fy >> 8);
        UINT32 sy1 = (sy0 + 1u < SrcH) ? (sy0 + 1u) : (SrcH - 1u);
        UINT32 wy = (UINT32)(fy & 0xFFu);
        UINT32 iwy = 256u - wy;
        const UINT32 *sRow0 = (const UINT32 *)(Src + (size_t)sy0 * SrcPitch);
        const UINT32 *sRow1 = (const UINT32 *)(Src + (size_t)sy1 * SrcPitch);
        UINT32 *dRow = (UINT32 *)(Dst + (size_t)(y + offY) * dstStride) + offX;
        for (x = 0; x < fitW; x++) {
            UINT64 fx = ((UINT64)x * ((UINT64)SrcW << 8)) / fitW;
            UINT32 sx0 = (UINT32)(fx >> 8);
            UINT32 sx1 = (sx0 + 1u < SrcW) ? (sx0 + 1u) : (SrcW - 1u);
            UINT32 wx = (UINT32)(fx & 0xFFu);
            UINT32 iwx = 256u - wx;
            UINT32 p00 = sRow0[sx0], p01 = sRow0[sx1];
            UINT32 p10 = sRow1[sx0], p11 = sRow1[sx1];
            UINT32 rb0 = ((((p00 & 0x00FF00FFu) * iwx) + ((p01 & 0x00FF00FFu) * wx)) >> 8) & 0x00FF00FFu;
            UINT32 rb1 = ((((p10 & 0x00FF00FFu) * iwx) + ((p11 & 0x00FF00FFu) * wx)) >> 8) & 0x00FF00FFu;
            UINT32 rb  = (((rb0 * iwy) + (rb1 * wy)) >> 8) & 0x00FF00FFu;
            UINT32 g0  = ((((p00 & 0x0000FF00u) * iwx) + ((p01 & 0x0000FF00u) * wx)) >> 8) & 0x0000FF00u;
            UINT32 g1  = ((((p10 & 0x0000FF00u) * iwx) + ((p11 & 0x0000FF00u) * wx)) >> 8) & 0x0000FF00u;
            UINT32 g   = (((g0 * iwy) + (g1 * wy)) >> 8) & 0x0000FF00u;
            dRow[x] = 0xFF000000u | rb | g;
        }
    }
}

enum {
    IDD_CONV_NONE             = 0u,
    IDD_CONV_FP16_TO_W30R_HDR = 1u,
    IDD_CONV_R10A2_TO_W30R_HDR= 2u,
    IDD_CONV_BGRA_TO_W30R_HDR = 3u,
    IDD_CONV_FP16_TO_W30R_SDR = 4u,
    IDD_CONV_R10A2_TO_W30R    = 5u,
    IDD_CONV_BGRA_TO_W30R     = 6u,
    IDD_CONV_RGBA_TO_W30R     = 7u,
    IDD_CONV_FP16_TO_BGRA     = 8u,
    IDD_CONV_RGBA_TO_BGRA     = 9u,
};

static VOID ExecuteConvStrip(_In_ const IDD_CONV_JOB *Job)
{
    const UINT8 *s;
    UINT8 *d;

    if (Job == NULL || Job->RowCount == 0u || Job->Width == 0u) {
        return;
    }
    s = Job->Src + (size_t)Job->StartY * Job->SrcPitch;
    d = Job->Dst + (size_t)Job->StartY * Job->DstPitch;
    switch (Job->Kind) {
    case IDD_CONV_FP16_TO_W30R_HDR:
        IddExtConvertFp16ScRgbToW30RDcpHdr(
            &g_HdrLuts, s, Job->SrcPitch, d, Job->DstPitch, Job->Width, Job->RowCount);
        break;
    case IDD_CONV_R10A2_TO_W30R_HDR:
        IddExtConvertR10G10B10A2PqToW30RDcpHdr(
            &g_HdrLuts, s, Job->SrcPitch, d, Job->DstPitch, Job->Width, Job->RowCount);
        break;
    case IDD_CONV_BGRA_TO_W30R_HDR:
        IddExtConvertBgraToW30RDcpHdr(
            &g_HdrLuts, s, Job->SrcPitch, d, Job->DstPitch, Job->Width, Job->RowCount);
        break;
    case IDD_CONV_FP16_TO_W30R_SDR:
        IddExtConvertFp16ScRgbToW30RSdr(
            &g_HdrLuts, s, Job->SrcPitch, d, Job->DstPitch, Job->Width, Job->RowCount);
        break;
    case IDD_CONV_R10A2_TO_W30R:
        IddExtConvertR10G10B10A2ToW30R(
            s, Job->SrcPitch, d, Job->DstPitch, Job->Width, Job->RowCount);
        break;
    case IDD_CONV_BGRA_TO_W30R:
        IddExtConvertBgraToW30R(
            s, Job->SrcPitch, d, Job->DstPitch, Job->Width, Job->RowCount);
        break;
    case IDD_CONV_RGBA_TO_W30R:
        IddExtConvertRgbaToW30R(
            s, Job->SrcPitch, d, Job->DstPitch, Job->Width, Job->RowCount);
        break;
    case IDD_CONV_FP16_TO_BGRA:
        IddExtConvertFp16ScRgbToBgraSdr(
            &g_HdrLuts, s, Job->SrcPitch, d, Job->DstPitch, Job->Width, Job->RowCount);
        break;
    case IDD_CONV_RGBA_TO_BGRA:
        IddExtConvertRgbaToBgra(
            s, Job->SrcPitch, d, Job->DstPitch, Job->Width, Job->RowCount);
        break;
    default:
        break;
    }
}

static DWORD WINAPI ConvWorkerThreadProc(LPVOID Param)
{
    const IDD_CONV_WORKER_ARG *Arg = (const IDD_CONV_WORKER_ARG *)Param;
    PIDD_MONITOR_CTX MCtx = Arg->MCtx;
    UINT32 Slot = Arg->Slot;

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    for (;;) {
        if (WaitForSingleObject(MCtx->ConvStartEvents[Slot], INFINITE) != WAIT_OBJECT_0) {
            break;
        }
        if (InterlockedCompareExchange(&MCtx->ConvStop, 0, 0) != 0) {
            break;
        }
        ExecuteConvStrip(&MCtx->ConvJobs[Slot]);
        SetEvent(MCtx->ConvDoneEvents[Slot]);
    }
    return 0;
}

static VOID StopConvPool(_Inout_ PIDD_MONITOR_CTX MCtx)
{
    UINT32 i;

    InterlockedExchange(&MCtx->ConvStop, 1);
    for (i = 0u; i < IDD_CONV_WORKERS; i++) {
        if (MCtx->ConvStartEvents[i] != NULL) {
            SetEvent(MCtx->ConvStartEvents[i]);
        }
    }
    for (i = 0u; i < IDD_CONV_WORKERS; i++) {
        if (MCtx->ConvWorkers[i] != NULL) {
            WaitForSingleObject(MCtx->ConvWorkers[i], 2000);
            CloseHandle(MCtx->ConvWorkers[i]);
            MCtx->ConvWorkers[i] = NULL;
        }
        if (MCtx->ConvStartEvents[i] != NULL) {
            CloseHandle(MCtx->ConvStartEvents[i]);
            MCtx->ConvStartEvents[i] = NULL;
        }
        if (MCtx->ConvDoneEvents[i] != NULL) {
            CloseHandle(MCtx->ConvDoneEvents[i]);
            MCtx->ConvDoneEvents[i] = NULL;
        }
    }
    MCtx->ConvPoolReady = FALSE;
    InterlockedExchange(&MCtx->ConvStop, 0);
}

static BOOL EnsureConvPool(_Inout_ PIDD_MONITOR_CTX MCtx)
{
    UINT32 i;

    if (MCtx->ConvPoolReady) {
        return TRUE;
    }
    InterlockedExchange(&MCtx->ConvStop, 0);
    for (i = 0u; i < IDD_CONV_WORKERS; i++) {
        MCtx->ConvStartEvents[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
        MCtx->ConvDoneEvents[i]  = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (MCtx->ConvStartEvents[i] == NULL || MCtx->ConvDoneEvents[i] == NULL) {
            StopConvPool(MCtx);
            return FALSE;
        }
        MCtx->ConvWorkerArgs[i].MCtx = MCtx;
        MCtx->ConvWorkerArgs[i].Slot = i;
        MCtx->ConvWorkers[i] = CreateThread(
            NULL, 0, ConvWorkerThreadProc, &MCtx->ConvWorkerArgs[i], 0, NULL);
        if (MCtx->ConvWorkers[i] == NULL) {
            StopConvPool(MCtx);
            return FALSE;
        }
    }
    MCtx->ConvPoolReady = TRUE;
    return TRUE;
}

static VOID RunConversionBand(
    _Inout_ PIDD_MONITOR_CTX MCtx,
    UINT32 Kind,
    _In_ const UINT8 *Src, UINT32 SrcPitch,
    _Out_ UINT8 *Dst, UINT32 DstPitch,
    UINT32 Width, UINT32 StartY, UINT32 RowCount)
{
    IDD_CONV_JOB LocalJob;
    UINT32 TotalStrips = IDD_CONV_WORKERS + 1u;
    UINT32 Chunk, CurY, Rem, i;

    if (RowCount < 256u || !EnsureConvPool(MCtx)) {
        LocalJob.Kind = Kind;
        LocalJob.Src = Src;
        LocalJob.SrcPitch = SrcPitch;
        LocalJob.Dst = Dst;
        LocalJob.DstPitch = DstPitch;
        LocalJob.Width = Width;
        LocalJob.StartY = StartY;
        LocalJob.RowCount = RowCount;
        ExecuteConvStrip(&LocalJob);
        return;
    }

    Chunk = RowCount / TotalStrips;
    CurY = StartY;
    Rem = RowCount;

    LocalJob.Kind = Kind;
    LocalJob.Src = Src;
    LocalJob.SrcPitch = SrcPitch;
    LocalJob.Dst = Dst;
    LocalJob.DstPitch = DstPitch;
    LocalJob.Width = Width;
    LocalJob.StartY = CurY;
    LocalJob.RowCount = Chunk;
    CurY += Chunk;
    Rem -= Chunk;

    for (i = 0u; i < IDD_CONV_WORKERS; i++) {
        UINT32 Rows = (i + 1u == IDD_CONV_WORKERS) ? Rem : Chunk;
        MCtx->ConvJobs[i].Kind = Kind;
        MCtx->ConvJobs[i].Src = Src;
        MCtx->ConvJobs[i].SrcPitch = SrcPitch;
        MCtx->ConvJobs[i].Dst = Dst;
        MCtx->ConvJobs[i].DstPitch = DstPitch;
        MCtx->ConvJobs[i].Width = Width;
        MCtx->ConvJobs[i].StartY = CurY;
        MCtx->ConvJobs[i].RowCount = Rows;
        CurY += Rows;
        Rem -= Rows;
        SetEvent(MCtx->ConvStartEvents[i]);
    }

    ExecuteConvStrip(&LocalJob);
    WaitForMultipleObjects(IDD_CONV_WORKERS, MCtx->ConvDoneEvents, TRUE, INFINITE);
}

static BOOL IsBgra8CompatibleFormat(DXGI_FORMAT Fmt)
{
    return (Fmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
            Fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
            Fmt == DXGI_FORMAT_B8G8R8X8_UNORM ||
            Fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB);
}

static VOID PresentCpuFrame(
    _Inout_ PIDD_MONITOR_CTX MCtx,
    _In_ const UINT8 *SrcData,
    UINT32 SrcWidth,
    UINT32 SrcHeight,
    UINT32 SrcPitch,
    DXGI_FORMAT SrcFormat,
    UINT32 DirtyStartY,
    UINT32 DirtyRowCount)
{
    HANDLE Port;

    if (SrcData == NULL || SrcWidth == 0u || SrcHeight == 0u || SrcPitch == 0u) {
        return;
    }
    if (IddLinkBegin(&MCtx->PresentLink, MCtx->PortCtx->Port, OpenPort, &Port) != IddLinkOpen) {
        return;
    }

    {
        UINT32 DstW = (UINT32)InterlockedCompareExchange(
            (volatile LONG *)&MCtx->PortCtx->ActiveWidth, 0, 0);
        UINT32 DstH = (UINT32)InterlockedCompareExchange(
            (volatile LONG *)&MCtx->PortCtx->ActiveHeight, 0, 0);
        UINT32 OutMode = (UINT32)InterlockedCompareExchange(
            &MCtx->PortCtx->ActiveOutputMode, 0, 0);
        BOOL W30rActive = (OutMode != IDD_OUT_SDR8);
        const UINT8 *FrameData = SrcData;
        UINT32 FramePitch = SrcPitch;
        BOOL ReadyToPresent = TRUE;
        BOOL Sent = TRUE;
        UINT32 ConvKind = IDD_CONV_NONE;
        APPLE_DISPEXT_PRESENT_REQ Req;
        DWORD br = 0;

        if (OutMode == IDD_OUT_HDR10) {
            if (SrcFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                EnsureHdrLutsInitialized();
                ConvKind = IDD_CONV_FP16_TO_W30R_HDR;
            } else if (SrcFormat == DXGI_FORMAT_R10G10B10A2_UNORM) {
                EnsureHdrLutsInitialized();
                ConvKind = IDD_CONV_R10A2_TO_W30R_HDR;
            } else if (IsBgra8CompatibleFormat(SrcFormat)) {
                EnsureHdrLutsInitialized();
                ConvKind = IDD_CONV_BGRA_TO_W30R_HDR;
            } else {
                ReadyToPresent = FALSE;
            }
        } else if (OutMode == IDD_OUT_SDR10) {
            if (IsBgra8CompatibleFormat(SrcFormat)) {
                ConvKind = IDD_CONV_BGRA_TO_W30R;
            } else if (SrcFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                EnsureHdrLutsInitialized();
                ConvKind = IDD_CONV_FP16_TO_W30R_SDR;
            } else if (SrcFormat == DXGI_FORMAT_R10G10B10A2_UNORM) {
                ConvKind = IDD_CONV_R10A2_TO_W30R;
            } else if (SrcFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
                       SrcFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
                ConvKind = IDD_CONV_RGBA_TO_W30R;
            } else {
                ReadyToPresent = FALSE;
            }
        } else if (!IsBgra8CompatibleFormat(SrcFormat)) {
            if (SrcFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                EnsureHdrLutsInitialized();
                ConvKind = IDD_CONV_FP16_TO_BGRA;
            } else if (SrcFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
                       SrcFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
                ConvKind = IDD_CONV_RGBA_TO_BGRA;
            } else {
                ReadyToPresent = FALSE;
            }
        }

        /* Convert pixel format whenever the swapchain format does not
         * match the active dcpext scanout format (BGRA8 for SDR,
         * W30R / X2R10G10B10 for HDR10). Update only dirty scanlines
         * in persistent ConvBuf when the backing buffer is already warm. */
        if (ReadyToPresent && ConvKind != IDD_CONV_NONE) {
            UINT32 ConvPitch = SrcWidth * 4u;
            UINT32 ConvNeeded = ConvPitch * SrcHeight;
            UINT32 ConvStartY = DirtyStartY;
            UINT32 ConvRows = DirtyRowCount;
            if (MCtx->ConvBuf == NULL || MCtx->ConvBufBytes < ConvNeeded) {
                if (MCtx->ConvBuf != NULL) {
                    HeapFree(GetProcessHeap(), 0, MCtx->ConvBuf);
                }
                MCtx->ConvBuf = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, ConvNeeded);
                MCtx->ConvBufBytes = (MCtx->ConvBuf != NULL) ? ConvNeeded : 0u;
                ConvStartY = 0u;
                ConvRows = SrcHeight;
            }
            if (MCtx->ConvBuf == NULL) {
                ReadyToPresent = FALSE;
            } else {
                if (ConvStartY >= SrcHeight || ConvRows == 0u ||
                    ConvStartY + ConvRows > SrcHeight) {
                    ConvStartY = 0u;
                    ConvRows = SrcHeight;
                }
                RunConversionBand(
                    MCtx, ConvKind,
                    SrcData, SrcPitch,
                    MCtx->ConvBuf, ConvPitch,
                    SrcWidth, ConvStartY, ConvRows);
                FrameData = MCtx->ConvBuf;
                FramePitch = ConvPitch;
            }
        }

        if (ReadyToPresent && SrcWidth == DstW && SrcHeight == DstH) {
            Req.Width  = SrcWidth;
            Req.Height = SrcHeight;
            Req.Pitch  = FramePitch;
            Req.Flags  = 0;
            Sent = DeviceIoControl(
                Port,
                IOCTL_APPLE_DISPEXT_PRESENT_FRAME,
                &Req, sizeof(Req),
                (LPVOID)FrameData, FramePitch * SrcHeight,
                &br, NULL);
        } else if (ReadyToPresent && DstW >= 640u && DstH >= 480u) {
            UINT32 Needed = DstW * DstH * 4u;
            if (MCtx->ScaleBuf == NULL || MCtx->ScaleBufBytes < Needed) {
                if (MCtx->ScaleBuf != NULL) {
                    HeapFree(GetProcessHeap(), 0, MCtx->ScaleBuf);
                }
                MCtx->ScaleBuf = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, Needed);
                MCtx->ScaleBufBytes = (MCtx->ScaleBuf != NULL) ? Needed : 0u;
            }
            if (MCtx->ScaleBuf != NULL) {
                if (W30rActive) {
                    IddExtScaleW30RAspectFit(
                        FrameData, SrcWidth, SrcHeight, FramePitch,
                        MCtx->ScaleBuf, DstW, DstH);
                } else {
                    ScaleBgraAspectFit(
                        FrameData, SrcWidth, SrcHeight, FramePitch,
                        MCtx->ScaleBuf, DstW, DstH);
                }
                Req.Width  = DstW;
                Req.Height = DstH;
                Req.Pitch  = DstW * 4u;
                Req.Flags  = 0;
                Sent = DeviceIoControl(
                    Port,
                    IOCTL_APPLE_DISPEXT_PRESENT_FRAME,
                    &Req, sizeof(Req),
                    MCtx->ScaleBuf, Needed,
                    &br, NULL);
            }
        }
        IddLinkEnd(&MCtx->PresentLink, !Sent);
    }
}

static DWORD WINAPI SwapChainThreadProc(LPVOID Param)
{
    PIDD_MONITOR_CTX MCtx = (PIDD_MONITOR_CTX)Param;
    HANDLE WaitHandles[2] = { MCtx->StopEvent, MCtx->AvailableEvent };
    IDDCX_SWAPCHAIN SwapChain = MCtx->SwapChain;
    BOOL Lost = FALSE;
    BOOL PresentedFirstFrame = FALSE;
    UINT32 PrevOutMode = IDD_OUT_SDR8;
    UINT32 PrevSrcW = 0u;
    UINT32 PrevSrcH = 0u;
    DXGI_FORMAT PrevSrcFmt = DXGI_FORMAT_UNKNOWN;
    UINT32 ConsecMapFail = 0u;

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);

    while (!Lost) {
        DWORD w = WaitForMultipleObjects(2, WaitHandles, FALSE, 100);
        if (w == WAIT_OBJECT_0) {
            break;
        }
        if (w != WAIT_OBJECT_0 + 1) {
            continue;
        }

        for (;;) {
            IDXGIResource *AcquiredSurface = NULL;
            IDDCX_SYSTEM_BUFFER_INFO SysBuf;
            BOOL HasSysBuf = FALSE;
            BOOL SkipEmptyFrame = FALSE;
            UINT DirtyRectCount = 0u;
            UINT MoveRegionCount = 0u;
            RECT DirtyRects[64];
            UINT DirtyRectsLoaded = 0u;
            HRESULT hr;

            memset(&SysBuf, 0, sizeof(SysBuf));
            if (IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainReleaseAndAcquireBuffer2)) {
                IDARG_IN_RELEASEANDACQUIREBUFFER2 AcqIn2;
                IDARG_OUT_RELEASEANDACQUIREBUFFER2 AcqOut2;
                memset(&AcqIn2, 0, sizeof(AcqIn2));
                memset(&AcqOut2, 0, sizeof(AcqOut2));
                AcqIn2.Size = sizeof(AcqIn2);
                AcqIn2.AcquireSystemMemoryBuffer = FALSE;
                hr = IddCxSwapChainReleaseAndAcquireBuffer2(MCtx->SwapChain, &AcqIn2, &AcqOut2);
                if (SUCCEEDED(hr)) {
                    AcquiredSurface = AcqOut2.MetaData.pSurface;
                    DirtyRectCount = AcqOut2.MetaData.DirtyRectCount;
                    if ((AcqOut2.MetaData.ValidFlags & IDDCX_METADATA2_VALID_FLAGS_SYSTEMBUFFERINFO) != 0 &&
                        AcqOut2.MetaData.SystemBufferInfo.pBuffer != NULL) {
                        SysBuf = AcqOut2.MetaData.SystemBufferInfo;
                        HasSysBuf = TRUE;
                    }
                }
            } else {
                IDARG_OUT_RELEASEANDACQUIREBUFFER AcqOut;
                memset(&AcqOut, 0, sizeof(AcqOut));
                hr = IddCxSwapChainReleaseAndAcquireBuffer(MCtx->SwapChain, &AcqOut);
                if (SUCCEEDED(hr)) {
                    AcquiredSurface = AcqOut.MetaData.pSurface;
                    DirtyRectCount = AcqOut.MetaData.DirtyRectCount;
                    MoveRegionCount = AcqOut.MetaData.MoveRegionCount;
                }
            }
            if (hr == E_PENDING) {
                break;
            }
            if (FAILED(hr)) {
                IddTraceHex("SwapThread: Acquire FAILED=", (UINT32)hr);
                Lost = TRUE;
                break;
            }
            static UINT32 sLoggedFrames = 0;
            if (sLoggedFrames < 3) {
                sLoggedFrames++;
                IddTraceHex("SwapThread: Frame #", sLoggedFrames);
                if (sLoggedFrames == 1) {
                    IddTraceHex("SwapThread: HasSysBuf=", HasSysBuf ? 1u : 0u);
                }
            }

            if (PresentedFirstFrame && MoveRegionCount == 0u) {
                if (DirtyRectCount == 0u) {
                    SkipEmptyFrame = TRUE;
                } else if (DirtyRectCount <= ARRAYSIZE(DirtyRects)) {
                    IDARG_IN_GETDIRTYRECTS DrIn;
                    IDARG_OUT_GETDIRTYRECTS DrOut;
                    DrIn.DirtyRectInCount = DirtyRectCount;
                    DrIn.pDirtyRects = DirtyRects;
                    memset(&DrOut, 0, sizeof(DrOut));
                    if (SUCCEEDED(IddCxSwapChainGetDirtyRects(MCtx->SwapChain, &DrIn, &DrOut)) &&
                        DrOut.DirtyRectOutCount > 0u &&
                        DrOut.DirtyRectOutCount <= ARRAYSIZE(DirtyRects)) {
                        DirtyRectsLoaded = DrOut.DirtyRectOutCount;
                        if (DirtyRectsLoaded == 1u &&
                            DirtyRects[0].left == 0 && DirtyRects[0].top == 0 &&
                            DirtyRects[0].right == 0 && DirtyRects[0].bottom == 0) {
                            SkipEmptyFrame = TRUE;
                        }
                    }
                }
            }

            if (SkipEmptyFrame) {
                IddCxSwapChainFinishedProcessingFrame(MCtx->SwapChain);
                if (AcquiredSurface != NULL) {
                    IDXGIResource_Release(AcquiredSurface);
                }
                continue;
            }

            if (HasSysBuf) {
                UINT32 CurOutMode = (UINT32)InterlockedCompareExchange(&MCtx->PortCtx->ActiveOutputMode, 0, 0);
                UINT32 StartY = 0u, RowCount = SysBuf.Height;
                if (PresentedFirstFrame && CurOutMode == PrevOutMode &&
                    SysBuf.Width == PrevSrcW && SysBuf.Height == PrevSrcH &&
                    SysBuf.Format == PrevSrcFmt && DirtyRectsLoaded > 0u) {
                    UINT32 MinY = 0u, MaxY = 0u;
                    if (!IddExtComputeDirtyBand(
                            (const int32_t *)DirtyRects, DirtyRectsLoaded,
                            SysBuf.Width, SysBuf.Height, &MinY, &MaxY)) {
                        IddCxSwapChainFinishedProcessingFrame(MCtx->SwapChain);
                        if (AcquiredSurface != NULL) {
                            IDXGIResource_Release(AcquiredSurface);
                        }
                        continue;
                    }
                    StartY = MinY;
                    RowCount = MaxY - MinY;
                }
                ConsecMapFail = 0u;
                PresentCpuFrame(
                    MCtx,
                    (const UINT8 *)SysBuf.pBuffer,
                    SysBuf.Width,
                    SysBuf.Height,
                    SysBuf.Pitch,
                    SysBuf.Format,
                    StartY,
                    RowCount);
                IddCxSwapChainFinishedProcessingFrame(MCtx->SwapChain);
                if (AcquiredSurface != NULL) {
                    IDXGIResource_Release(AcquiredSurface);
                }
                PresentedFirstFrame = TRUE;
                PrevOutMode = CurOutMode;
                PrevSrcW = SysBuf.Width;
                PrevSrcH = SysBuf.Height;
                PrevSrcFmt = SysBuf.Format;
                continue;
            }

            if (AcquiredSurface != NULL && MCtx->D3dDevice != NULL && MCtx->D3dCtx != NULL) {
                ID3D11Texture2D *SrcTex = NULL;
                if (SUCCEEDED(IDXGIResource_QueryInterface(AcquiredSurface, &IID_ID3D11Texture2D, (void **)&SrcTex))) {
                    D3D11_TEXTURE2D_DESC Desc;
                    UINT32 CurOutMode = (UINT32)InterlockedCompareExchange(&MCtx->PortCtx->ActiveOutputMode, 0, 0);
                    BOOL NeedFullFrame;
                    UINT32 CopyStartY = 0u;
                    UINT32 CopyRows = 0u;
                    ID3D11Texture2D_GetDesc(SrcTex, &Desc);
                    NeedFullFrame = (!PresentedFirstFrame ||
                                     CurOutMode != PrevOutMode ||
                                     Desc.Width != PrevSrcW ||
                                     Desc.Height != PrevSrcH ||
                                     Desc.Format != PrevSrcFmt);

                    if (MCtx->StagingTex == NULL ||
                        MCtx->StagingW != Desc.Width ||
                        MCtx->StagingH != Desc.Height ||
                        MCtx->StagingFmt != Desc.Format) {
                        if (MCtx->StagingTex != NULL) {
                            ID3D11Texture2D_Release(MCtx->StagingTex);
                            MCtx->StagingTex = NULL;
                        }
                        D3D11_TEXTURE2D_DESC SDesc = Desc;
                        SDesc.Usage = D3D11_USAGE_STAGING;
                        SDesc.BindFlags = 0;
                        SDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        SDesc.MiscFlags = 0;
                        SDesc.MipLevels = 1;
                        SDesc.ArraySize = 1;
                        if (SUCCEEDED(ID3D11Device_CreateTexture2D(MCtx->D3dDevice, &SDesc, NULL, &MCtx->StagingTex))) {
                            MCtx->StagingW = Desc.Width;
                            MCtx->StagingH = Desc.Height;
                            MCtx->StagingFmt = Desc.Format;
                        }
                        NeedFullFrame = TRUE;
                    }

                    CopyStartY = 0u;
                    CopyRows = Desc.Height;
                    if (!NeedFullFrame && DirtyRectsLoaded > 0u) {
                        UINT32 MinY = 0u, MaxY = 0u;
                        if (!IddExtComputeDirtyBand(
                                (const int32_t *)DirtyRects, DirtyRectsLoaded,
                                Desc.Width, Desc.Height, &MinY, &MaxY)) {
                            ID3D11Texture2D_Release(SrcTex);
                            IddCxSwapChainFinishedProcessingFrame(MCtx->SwapChain);
                            IDXGIResource_Release(AcquiredSurface);
                            continue;
                        }
                        CopyStartY = MinY;
                        CopyRows = MaxY - MinY;
                    }

                    /* Complete GPU->staging copy + Map(D3D11_MAP_READ) BEFORE releasing
                     * SrcTex and signaling IddCxSwapChainFinishedProcessingFrame so
                     * DWM cannot overwrite SrcTex mid-copy during rapid animations. */
                    {
                        D3D11_MAPPED_SUBRESOURCE Mapped;
                        BOOL MappedOk = FALSE;
                        if (MCtx->StagingTex != NULL) {
                            if (CopyStartY == 0u && CopyRows == Desc.Height) {
                                ID3D11DeviceContext_CopyResource(
                                    MCtx->D3dCtx,
                                    (ID3D11Resource *)MCtx->StagingTex,
                                    (ID3D11Resource *)SrcTex);
                            } else {
                                D3D11_BOX SrcBox;
                                SrcBox.left = 0u;
                                SrcBox.top = CopyStartY;
                                SrcBox.front = 0u;
                                SrcBox.right = Desc.Width;
                                SrcBox.bottom = CopyStartY + CopyRows;
                                SrcBox.back = 1u;
                                ID3D11DeviceContext_CopySubresourceRegion(
                                    MCtx->D3dCtx,
                                    (ID3D11Resource *)MCtx->StagingTex,
                                    0u, 0u, CopyStartY, 0u,
                                    (ID3D11Resource *)SrcTex,
                                    0u, &SrcBox);
                            }
                            MappedOk = SUCCEEDED(ID3D11DeviceContext_Map(
                                MCtx->D3dCtx,
                                (ID3D11Resource *)MCtx->StagingTex,
                                0, D3D11_MAP_READ, 0, &Mapped));
                        }
                        ID3D11Texture2D_Release(SrcTex);
                        IddCxSwapChainFinishedProcessingFrame(MCtx->SwapChain);
                        IDXGIResource_Release(AcquiredSurface);
                        AcquiredSurface = NULL;

                        if (!MappedOk) {
                            ConsecMapFail++;
                            if (MCtx->UsingHardwareGpu && ConsecMapFail == 3u) {
                                LUID WarpLuid;
                                if (FindWarpAdapterLuid(&WarpLuid)) {
                                    IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
                                    memset(&SetRender, 0, sizeof(SetRender));
                                    SetRender.PreferredRenderAdapter = WarpLuid;
                                    InterlockedExchange(&g_ForceWarpFallback, 1);
                                    IddCxAdapterSetRenderAdapter(MCtx->PortCtx->Adapter, &SetRender);
                                }
                            }
                        } else {
                            ConsecMapFail = 0u;
                            PresentCpuFrame(
                                MCtx,
                                (const UINT8 *)Mapped.pData,
                                Desc.Width,
                                Desc.Height,
                                Mapped.RowPitch,
                                Desc.Format,
                                CopyStartY,
                                CopyRows);
                            PresentedFirstFrame = TRUE;
                            PrevOutMode = CurOutMode;
                            PrevSrcW = Desc.Width;
                            PrevSrcH = Desc.Height;
                            PrevSrcFmt = Desc.Format;
                            ID3D11DeviceContext_Unmap(MCtx->D3dCtx, (ID3D11Resource *)MCtx->StagingTex, 0);
                        }
                    }
                    continue;
                }
            }

            IddCxSwapChainFinishedProcessingFrame(MCtx->SwapChain);
            if (AcquiredSurface != NULL) {
                IDXGIResource_Release(AcquiredSurface);
            }
        }
    }

    /* Deleting the swap chain makes the OS assign a new one if the monitor still needs it. */
    WdfObjectDelete((WDFOBJECT)SwapChain);
    return 0;
}

static VOID StopSwapChain(_Inout_ PIDD_MONITOR_CTX MCtx, _In_ BOOL Closing);

/* A swap chain thread that ended on its own leaves its link open; Windows may still use the link. */
static VOID IddEvtMonitorCleanup(_In_ WDFOBJECT Object)
{
    StopSwapChain(IddGetMonitorCtx(Object), TRUE);
}

static __declspec(noinline) NTSTATUS CreateAndArriveMonitor(_Inout_ PIDD_PORT_CTX ACtx)
{
    WDF_OBJECT_ATTRIBUTES Attr;
    IDDCX_MONITOR_INFO MonInfo;
    IDARG_IN_MONITORCREATE MonCreate;
    IDARG_OUT_MONITORCREATE MonOut;
    IDARG_OUT_MONITORARRIVAL ArrOut;
    PIDD_MONITOR_CTX MCtx;
    NTSTATUS Status;

    if (ACtx->Monitor != NULL) {
        return STATUS_SUCCESS;
    }

    QueryHardwareMode(ACtx);

    memset(&MonInfo, 0, sizeof(MonInfo));
    MonInfo.Size = sizeof(MonInfo);
    MonInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL;
    MonInfo.ConnectorIndex = ACtx->Port;
    MonInfo.MonitorDescription.Size = sizeof(MonInfo.MonitorDescription);
    BuildDynamicEdid(ACtx, ACtx->DynamicEdid, &ACtx->DynamicEdidSize);
    MonInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    MonInfo.MonitorDescription.DataSize = ACtx->DynamicEdidSize;
    MonInfo.MonitorDescription.pData = (PVOID)ACtx->DynamicEdid;
    /* Deterministic ContainerID so Windows remembers Win+P layout across reboots */
    static const GUID kMonitorContainerId = {
        0xA8181D00u, 0x5054u, 0x414Cu, { 0x54, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 }
    };
    MonInfo.MonitorContainerId = kMonitorContainerId;
    MonInfo.MonitorContainerId.Data4[7] = (BYTE)(ACtx->Port + 1u);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IDD_MONITOR_CTX);
    Attr.EvtCleanupCallback = IddEvtMonitorCleanup;
    memset(&MonCreate, 0, sizeof(MonCreate));
    MonCreate.ObjectAttributes = &Attr;
    MonCreate.pMonitorInfo = &MonInfo;

    memset(&MonOut, 0, sizeof(MonOut));
    Status = IddCxMonitorCreate(ACtx->Adapter, &MonCreate, &MonOut);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    ACtx->Monitor = MonOut.MonitorObject;
    MCtx = IddGetMonitorCtx(MonOut.MonitorObject);
    memset(MCtx, 0, sizeof(*MCtx));
    MCtx->SwapChainLock = (SRWLOCK)SRWLOCK_INIT;
    MCtx->PortCtx = ACtx;

    memset(&ArrOut, 0, sizeof(ArrOut));
    Status = IddCxMonitorArrival(MonOut.MonitorObject, &ArrOut);
    if (!NT_SUCCESS(Status)) {
        ACtx->Monitor = NULL;
        WdfObjectDelete((WDFOBJECT)MonOut.MonitorObject);
    }
    return Status;
}

/* FALSE: the port did not answer. */
static BOOL QueryStreaming(_In_ HANDLE Port, _Out_ BOOL *Streaming)
{
    APPLE_DISPEXT_STATUS st;
    DWORD br = 0;

    memset(&st, 0, sizeof(st));
    *Streaming = FALSE;
    if (!DeviceIoControl(Port, IOCTL_APPLE_DISPEXT_GET_STATUS, NULL, 0, &st, sizeof(st), &br, NULL)) {
        return FALSE;
    }
    *Streaming = st.State == APPLE_DISPEXT_STATE_STREAMING && st.Hpd != 0u;
    return TRUE;
}

/* FALSE: Windows is asking whether AppleDisplayExt can go; the screen's state is not known. */
static BOOL PollStreaming(UINT32 Port, _Inout_ PIDD_PORT_LINK Link, _Out_ BOOL *Streaming)
{
    HANDLE h;

    *Streaming = FALSE;
    switch (IddLinkBegin(Link, Port, OpenPort, &h)) {
    case IddLinkOpen:
        IddLinkEnd(Link, !QueryStreaming(h, Streaming));
        return TRUE;
    case IddLinkAsked:
        return FALSE;
    default:
        return TRUE;
    }
}

static BOOL IsExternalDisplayStreaming(UINT32 Port)
{
    HANDLE h = OpenPort(Port);
    BOOL Streaming = FALSE;

    if (h != INVALID_HANDLE_VALUE) {
        (VOID)QueryStreaming(h, &Streaming);
        CloseHandle(h);
    }
    return Streaming;
}

static DWORD WINAPI HotplugThreadProc(LPVOID Param)
{
    PIDD_PORT_CTX PCtx = (PIDD_PORT_CTX)Param;
    IDD_PORT_LINK EvtLink;
    HANDLE IoEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    UINT32 LastSeq = 0u;
    BOOL EvtSupported = TRUE;
    DWORD FallbackMs = 0u;

    (VOID)IddLinkInitOverlapped(&EvtLink);
    for (;;) {
        if (FallbackMs != 0u) {
            if (!WaitDispExtEvent(&EvtLink, IoEvent, PCtx->HotplugStopEvent,
                                  &LastSeq, FallbackMs, &EvtSupported)) {
                break;
            }
        } else if (WaitForSingleObject(PCtx->HotplugStopEvent, 0u) == WAIT_OBJECT_0) {
            break;
        }

        {
            BOOL Online = FALSE;
            FallbackMs = EvtSupported ? 1000u : 50u;
            if (!PollStreaming(PCtx->Port, &PCtx->HotplugLink, &Online)) {
                FallbackMs = 50u;
                continue;
            }
            if (Online && PCtx->Monitor == NULL) {
                if (!NT_SUCCESS(CreateAndArriveMonitor(PCtx))) {
                    if (WaitForSingleObject(PCtx->HotplugStopEvent, 1000u) != WAIT_TIMEOUT) {
                        break;
                    }
                    FallbackMs = 0u;
                }
            } else if (!Online && PCtx->Monitor != NULL) {
                IDDCX_MONITOR OldMon = PCtx->Monitor;
                PCtx->Monitor = NULL;
                (VOID)IddCxMonitorDeparture(OldMon);
            }
        }
    }
    IddLinkDestroyOverlapped(&EvtLink);
    if (IoEvent != NULL) {
        CloseHandle(IoEvent);
    }
    return 0;
}

static VOID StartHotplugThreads(_Inout_ PIDD_ADAPTER_CTX ACtx)
{
    UINT32 i;

    for (i = 0; i < IDD_PORT_COUNT; i++) {
        PIDD_PORT_CTX PCtx = &ACtx->Ports[i];
        if (PCtx->Adapter == NULL || PCtx->HotplugThread != NULL) {
            continue;
        }
        if (PCtx->HotplugStopEvent == NULL) {
            PCtx->HotplugStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        } else {
            ResetEvent(PCtx->HotplugStopEvent);
        }
        if (PCtx->HotplugStopEvent != NULL) {
            PCtx->HotplugThread = CreateThread(NULL, 0, HotplugThreadProc, PCtx, 0, NULL);
        }
    }
}

static NTSTATUS IddEvtAdapterInitFinished(
    _In_ IDDCX_ADAPTER AdapterObject,
    _In_ const IDARG_IN_ADAPTER_INIT_FINISHED *pInArgs)
{
    PIDD_ADAPTER_CTX ACtx = IddGetAdapterCtx(AdapterObject);
    PIDD_ADAPTER_CTX DevCtx = NULL;
    WDFDEVICE WdfDev = NULL;
    UINT32 i;

    AcquireSRWLockExclusive(&g_AdapterStateLock);
    if (ACtx != NULL && ACtx->WdfDevice != NULL) {
        WdfDev = ACtx->WdfDevice;
    } else {
        WdfDev = g_IddWdfDevice;
        if (ACtx != NULL && WdfDev != NULL) {
            ACtx->WdfDevice = WdfDev;
        }
    }
    if (WdfDev != NULL) {
        DevCtx = IddGetAdapterCtx(WdfDev);
    }

    if (!NT_SUCCESS(pInArgs->AdapterInitStatus)) {
        if (DevCtx != NULL) {
            DevCtx->Adapter = NULL;
            DevCtx->AdapterInitInFlight = 0;
            DevCtx->AdapterInitSucceeded = 0;
        }
        ReleaseSRWLockExclusive(&g_AdapterStateLock);
        return pInArgs->AdapterInitStatus;
    }

    ACtx->Adapter = AdapterObject;
    if (DevCtx != NULL) {
        DevCtx->Adapter = AdapterObject;
        DevCtx->AdapterInitSucceeded = 1;
        DevCtx->AdapterInitInFlight = 0;
    }
    ReleaseSRWLockExclusive(&g_AdapterStateLock);

    for (i = 0; i < IDD_PORT_COUNT; i++) {
        ACtx->Ports[i].Port = i;
        ACtx->Ports[i].Adapter = AdapterObject;
        ACtx->Ports[i].ActiveWidth = 1920u;
        ACtx->Ports[i].ActiveHeight = 1080u;
        ACtx->Ports[i].ActiveFps = 60u;
    }

    {
        LUID PrefLuid;
        BOOL HavePref = FALSE;
        /*
         * Prefer the real hardware render GPU (AppleAgxWddm) so DWM composites
         * external 4K 144Hz monitors with full hardware acceleration, rounded
         * corners, and Mica/Acrylic without falling back to CPU WARP.
         * Automatic WARP fallback remains armed via g_ForceWarpFallback if
         * hardware swapchain acquisition ever fails.
         */
        if (InterlockedCompareExchange(&g_ForceWarpFallback, 0, 0) == 0 &&
            FindHardwareAdapterLuid(&PrefLuid)) {
            IddTraceHex("AdapterInitFinished: prefer HW LUID.Low=", PrefLuid.LowPart);
            HavePref = TRUE;
        } else if (FindWarpAdapterLuid(&PrefLuid)) {
            IddTraceHex("AdapterInitFinished: prefer WARP LUID.Low=", PrefLuid.LowPart);
            HavePref = TRUE;
        }
        if (HavePref) {
            IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
            memset(&SetRender, 0, sizeof(SetRender));
            SetRender.PreferredRenderAdapter = PrefLuid;
            IddCxAdapterSetRenderAdapter(AdapterObject, &SetRender);
        }
    }

    StartHotplugThreads(ACtx);
    return STATUS_SUCCESS;
}

static VOID ApplyPortColorMode(_Inout_ PIDD_PORT_CTX PCtx, BOOL WantHdr, BOOL Want10BitSdr)
{
    HANDLE h;
    APPLE_DISPEXT_COLOR_CFG Cfg;
    DWORD br = 0;
    BOOL Ok;
    UINT32 TargetMode;

    if (!PCtx->ColorCaps.HasColorInfo) {
        InterlockedExchange(&PCtx->ActiveOutputMode, (LONG)IDD_OUT_SDR8);
        return;
    }
    if (WantHdr && !PCtx->ColorCaps.HdrSupported) {
        WantHdr = FALSE;
    }
    if (Want10BitSdr && !PCtx->ColorCaps.Sdr10Supported) {
        Want10BitSdr = FALSE;
    }

    h = OpenPort(PCtx->Port);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    memset(&Cfg, 0, sizeof(Cfg));
    if (WantHdr) {
        TargetMode = IDD_OUT_HDR10;
        Cfg.ColorIdx = PCtx->ColorCaps.HdrColorIdx;
        Cfg.LayerFmt = IDD_DCP_FMT_W30R;
        Cfg.LayerColorspace = PCtx->ColorCaps.HdrLayerColorspace;
        Cfg.LayerEotf = IDD_DCP_EOTF_HDR_PQ;
        Cfg.UseSetSurface = 0u;
    } else if (Want10BitSdr) {
        TargetMode = IDD_OUT_SDR10;
        Cfg.ColorIdx = PCtx->ColorCaps.Sdr10ColorIdx;
        Cfg.LayerFmt = IDD_DCP_FMT_W30R;
        Cfg.LayerColorspace = IDD_DCP_LAYER_CS_SDR;
        Cfg.LayerEotf = IDD_DCP_EOTF_SDR;
        Cfg.UseSetSurface = 0u;
    } else {
        TargetMode = IDD_OUT_SDR8;
        Cfg.ColorIdx = PCtx->ColorCaps.SdrColorIdx;
        Cfg.LayerFmt = IDD_DCP_FMT_BGRA;
        Cfg.LayerColorspace = IDD_DCP_LAYER_CS_SDR;
        Cfg.LayerEotf = IDD_DCP_EOTF_SDR;
        Cfg.UseSetSurface = 0u;
    }
    Ok = DeviceIoControl(h, IOCTL_APPLE_DISPEXT_SET_COLOR_CFG, &Cfg, sizeof(Cfg), NULL, 0, &br, NULL);
    if (Ok) {
        InterlockedExchange(&PCtx->ActiveOutputMode, (LONG)TargetMode);
    } else if (TargetMode != IDD_OUT_SDR8) {
        /* If 10-bit or HDR10 switch was declined (e.g. DP link bandwidth), fall back to 8-bit SDR. */
        memset(&Cfg, 0, sizeof(Cfg));
        Cfg.ColorIdx = PCtx->ColorCaps.SdrColorIdx;
        Cfg.LayerFmt = IDD_DCP_FMT_BGRA;
        Cfg.LayerColorspace = IDD_DCP_LAYER_CS_SDR;
        Cfg.LayerEotf = IDD_DCP_EOTF_SDR;
        Cfg.UseSetSurface = 0u;
        (VOID)DeviceIoControl(h, IOCTL_APPLE_DISPEXT_SET_COLOR_CFG, &Cfg, sizeof(Cfg), NULL, 0, &br, NULL);
        InterlockedExchange(&PCtx->ActiveOutputMode, (LONG)IDD_OUT_SDR8);
    }
    CloseHandle(h);
}

static NTSTATUS IddEvtAdapterQueryTargetInfo(
    _In_ IDDCX_ADAPTER AdapterObject,
    _In_ IDARG_IN_QUERYTARGET_INFO *pInArgs,
    _Out_ IDARG_OUT_QUERYTARGET_INFO *pOutArgs)
{
    UNREFERENCED_PARAMETER(AdapterObject);
    UNREFERENCED_PARAMETER(pInArgs);

    memset(pOutArgs, 0, sizeof(*pOutArgs));
    pOutArgs->TargetCaps =
        IDDCX_TARGET_CAPS_WIDE_COLOR_SPACE | IDDCX_TARGET_CAPS_HIGH_COLOR_SPACE;
    pOutArgs->DitheringSupport.Rgb = IDDCX_BITS_PER_COMPONENT_NONE;
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtMonitorSetGammaRamp(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_SET_GAMMARAMP *pInArgs)
{
    UNREFERENCED_PARAMETER(MonitorObject);
    UNREFERENCED_PARAMETER(pInArgs);
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtMonitorSetDefaultHdrMetaData(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_MONITOR_SET_DEFAULT_HDR_METADATA *pInArgs)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    if (pInArgs != NULL &&
        pInArgs->Type == IDDCX_HDRMETADATA_TYPE_HDR10 &&
        pInArgs->Data.pHdr10 != NULL &&
        pInArgs->Size >= sizeof(IDDCX_HDR10_METADATA)) {
        MCtx->DefaultHdrMeta = *pInArgs->Data.pHdr10;
        MCtx->HasDefaultHdrMeta = TRUE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtAdapterCommitModes2(
    _In_ IDDCX_ADAPTER AdapterObject,
    _In_ const IDARG_IN_COMMITMODES2 *pInArgs)
{
    UINT32 i;

    UNREFERENCED_PARAMETER(AdapterObject);
    for (i = 0; i < pInArgs->PathCount; i++) {
        const IDDCX_PATH2 *P = &pInArgs->pPaths[i];
        if ((P->Flags & IDDCX_PATH_FLAGS_ACTIVE) != 0) {
            UINT32 W = P->TargetVideoSignalInfo.activeSize.cx;
            UINT32 H = P->TargetVideoSignalInfo.activeSize.cy;
            UINT32 Num = P->TargetVideoSignalInfo.vSyncFreq.Numerator;
            UINT32 Den = P->TargetVideoSignalInfo.vSyncFreq.Denominator;
            UINT32 FpsInt = (Den != 0u) ? RoundDivU32(Num, Den) : 60u;
            PIDD_PORT_CTX PCtx = IddGetMonitorCtx(P->MonitorObject)->PortCtx;
            BOOL WantHdr = (P->WireFormatInfo.ColorSpace == IDDCX_COLOR_SPACE_G2084_P2020 &&
                            PCtx->ColorCaps.HdrSupported != 0u);
            BOOL Want10BitSdr = (!WantHdr &&
                                 (P->WireFormatInfo.BitsPerComponent.Rgb & IDDCX_BITS_PER_COMPONENT_10) != 0 &&
                                 PCtx->ColorCaps.Sdr10Supported != 0u);
            if (W >= 640u && H >= 480u && FpsInt >= 24u) {
                HANDLE h = OpenPort(PCtx->Port);
                if (h == INVALID_HANDLE_VALUE) {
                    return STATUS_DEVICE_NOT_CONNECTED;
                }
                {
                    APPLE_DISPEXT_SET_MODE_REQ Req;
                    DWORD br = 0;
                    BOOL Ok;
                    Req.Width = W;
                    Req.Height = H;
                    Req.FpsInt = FpsInt;
                    Ok = DeviceIoControl(h, IOCTL_APPLE_DISPEXT_SET_MODE, &Req, sizeof(Req), NULL, 0, &br, NULL);
                    DWORD Err = Ok ? ERROR_SUCCESS : GetLastError();
                    CloseHandle(h);
                    if (!Ok) {
                        if (Err == ERROR_NOT_SUPPORTED && IsExternalDisplayStreaming(PCtx->Port)) {
                            ApplyPortColorMode(PCtx, WantHdr, Want10BitSdr);
                            continue;
                        }
                        return STATUS_DEVICE_NOT_CONNECTED;
                    }
                    InterlockedExchange((volatile LONG *)&PCtx->ActiveWidth, (LONG)W);
                    InterlockedExchange((volatile LONG *)&PCtx->ActiveHeight, (LONG)H);
                    InterlockedExchange((volatile LONG *)&PCtx->ActiveFps, (LONG)FpsInt);
                }
            }
            ApplyPortColorMode(PCtx, WantHdr, Want10BitSdr);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtAdapterCommitModes(
    _In_ IDDCX_ADAPTER AdapterObject,
    _In_ const IDARG_IN_COMMITMODES *pInArgs)
{
    UINT32 i;

    UNREFERENCED_PARAMETER(AdapterObject);
    for (i = 0; i < pInArgs->PathCount; i++) {
        const IDDCX_PATH *P = &pInArgs->pPaths[i];
        if ((P->Flags & IDDCX_PATH_FLAGS_ACTIVE) != 0) {
            UINT32 W = P->TargetVideoSignalInfo.activeSize.cx;
            UINT32 H = P->TargetVideoSignalInfo.activeSize.cy;
            UINT32 Num = P->TargetVideoSignalInfo.vSyncFreq.Numerator;
            UINT32 Den = P->TargetVideoSignalInfo.vSyncFreq.Denominator;
            UINT32 FpsInt = (Den != 0u) ? RoundDivU32(Num, Den) : 60u;
            if (W >= 640u && H >= 480u && FpsInt >= 24u) {
                PIDD_PORT_CTX PCtx = IddGetMonitorCtx(P->MonitorObject)->PortCtx;
                HANDLE h = OpenPort(PCtx->Port);
                if (h == INVALID_HANDLE_VALUE) {
                    return STATUS_DEVICE_NOT_CONNECTED;
                }
                {
                    APPLE_DISPEXT_SET_MODE_REQ Req;
                    DWORD br = 0;
                    BOOL Ok;
                    Req.Width = W;
                    Req.Height = H;
                    Req.FpsInt = FpsInt;
                    Ok = DeviceIoControl(h, IOCTL_APPLE_DISPEXT_SET_MODE, &Req, sizeof(Req), NULL, 0, &br, NULL);
                    DWORD Err = Ok ? ERROR_SUCCESS : GetLastError();
                    CloseHandle(h);
                    if (!Ok) {
                        /*
                         * Windows Duplicate/Clone can request the internal panel resolution
                         * (e.g. 2560x1664) which the external sink does not expose natively.
                         * Keep the monitor active if dcpext is still streaming and let
                         * SwapChainThreadProc aspect-fit scale into the active scanout mode.
                         */
                        if (Err == ERROR_NOT_SUPPORTED && IsExternalDisplayStreaming(PCtx->Port)) {
                            continue;
                        }
                        return STATUS_DEVICE_NOT_CONNECTED;
                    }
                    InterlockedExchange((volatile LONG *)&PCtx->ActiveWidth, (LONG)W);
                    InterlockedExchange((volatile LONG *)&PCtx->ActiveHeight, (LONG)H);
                    InterlockedExchange((volatile LONG *)&PCtx->ActiveFps, (LONG)FpsInt);
                }
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtParseMonitorDescription(
    _In_ const IDARG_IN_PARSEMONITORDESCRIPTION *pInArgs,
    _Out_ IDARG_OUT_PARSEMONITORDESCRIPTION *pOutArgs)
{
    struct { UINT32 W; UINT32 H; UINT32 Num; UINT32 Den; } List[APPLE_DISPEXT_MAX_MODES + 4u];
    UINT32 Total = 0u, i, j;
    const BYTE *Edid = (const BYTE *)pInArgs->MonitorDescription.pData;
    UINT32 Port = 0u;
    const IDD_MODE_CACHE *M;

    if (Edid != NULL && pInArgs->MonitorDescription.DataSize >= 128u &&
        Edid[12] >= 1u && Edid[12] <= IDD_PORT_COUNT) {
        Port = Edid[12] - 1u;
    }
    AcquireSRWLockShared(&g_ModeCacheLock);
    M = &g_ModeCache[Port];

    /* Index 0: highest pixel-rate native hardware mode (preferred), followed by active mode */
    SelectPreferredHwMode(
        M->HwModes, M->HwModeCount,
        M->ActiveWidth, M->ActiveHeight, M->ActiveFps,
        &List[Total].W, &List[Total].H, &List[Total].Num, &List[Total].Den);
    Total++;
    {
        UINT32 ActW = (M->ActiveWidth >= 640u) ? M->ActiveWidth : 1920u;
        UINT32 ActH = (M->ActiveHeight >= 480u) ? M->ActiveHeight : 1080u;
        UINT32 ActFps = (M->ActiveFps >= 24u) ? M->ActiveFps : 60u;
        if (List[0].W != ActW || List[0].H != ActH || List[0].Num != ActFps || List[0].Den != 1u) {
            List[Total].W = ActW;
            List[Total].H = ActH;
            List[Total].Num = ActFps;
            List[Total].Den = 1u;
            Total++;
        }
    }

    /* Add every deduplicated real hardware resolution & refresh rate from dcpext.
     * Skip DCP virtual/converter-synthetic entries (Reserved[0] bit 0x40) whenever
     * real EDID modes exist, so Windows does not advertise unsupported virtual modes
     * like 2560x1600 on a 1080p sink. */
    {
        BOOL HasRealModes = HasRealHwModes(M->HwModes, M->HwModeCount);
        for (i = 0; i < M->HwModeCount && i < APPLE_DISPEXT_MAX_MODES && Total < APPLE_DISPEXT_MAX_MODES + 1u; i++) {
            UINT32 W = M->HwModes[i].Width;
            UINT32 H = M->HwModes[i].Height;
            UINT32 Num = 60u, Den = 1u;
            BOOL Dup = FALSE;
            if (!M->HwModes[i].Valid || W < 640u || H < 480u) continue;
            if ((UINT64)(((W * 4u) + 63u) & ~63u) * (UINT64)H > (36u * 1024u * 1024u)) continue;
            if (HasRealModes && (M->HwModes[i].Reserved[0] & 0x40u) != 0u) continue;
            HwModeToRational(M->HwModes[i].FpsInt, M->HwModes[i].FpsFrac, &Num, &Den);
            for (j = 0; j < Total; j++) {
                if (List[j].W == W && List[j].H == H && List[j].Num == Num && List[j].Den == Den) {
                    Dup = TRUE;
                    break;
                }
            }
            if (!Dup) {
                List[Total].W = W;
                List[Total].H = H;
                List[Total].Num = Num;
                List[Total].Den = Den;
                Total++;
            }
        }
    }

    /* Include dynamically discovered internal panel resolution & exact rational refresh for Duplicate/Clone */
    if (M->CloneWidth >= 640u && M->CloneHeight >= 480u) {
        UINT32 CloneHz = (M->CloneFpsDen != 0u)
            ? RoundDivU32(M->CloneFpsNum, M->CloneFpsDen)
            : 60u;
        BOOL DupInt = FALSE, DupRat = FALSE;
        if (CloneHz < 24u || CloneHz > 240u) CloneHz = 60u;
        for (j = 0; j < Total; j++) {
            if (List[j].W == M->CloneWidth && List[j].H == M->CloneHeight) {
                if (List[j].Num == CloneHz && List[j].Den == 1u) DupInt = TRUE;
                if (List[j].Num == M->CloneFpsNum && List[j].Den == M->CloneFpsDen) DupRat = TRUE;
            }
        }
        if (!DupInt && Total < ARRAYSIZE(List)) {
            List[Total].W = M->CloneWidth;
            List[Total].H = M->CloneHeight;
            List[Total].Num = CloneHz;
            List[Total].Den = 1u;
            Total++;
        }
        if (!DupRat && M->CloneFpsDen > 1u && Total < ARRAYSIZE(List)) {
            List[Total].W = M->CloneWidth;
            List[Total].H = M->CloneHeight;
            List[Total].Num = M->CloneFpsNum;
            List[Total].Den = M->CloneFpsDen;
            Total++;
        }
    }

    ReleaseSRWLockShared(&g_ModeCacheLock);

    pOutArgs->MonitorModeBufferOutputCount = Total;
    if (pInArgs->MonitorModeBufferInputCount < Total) {
        return (pInArgs->MonitorModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    memset(&pInArgs->pMonitorModes[0], 0, sizeof(IDDCX_MONITOR_MODE) * Total);
    for (i = 0; i < Total; i++) {
        pInArgs->pMonitorModes[i].Size = sizeof(IDDCX_MONITOR_MODE);
        pInArgs->pMonitorModes[i].Origin = (i == 0u)
            ? IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR
            : IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        FillSignalInfoRational(&pInArgs->pMonitorModes[i].MonitorVideoSignalInfo,
                               List[i].W, List[i].H, List[i].Num, List[i].Den, 0u);
    }
    pOutArgs->PreferredMonitorModeIdx = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtParseMonitorDescription2(
    _In_ const IDARG_IN_PARSEMONITORDESCRIPTION2 *pInArgs,
    _Out_ IDARG_OUT_PARSEMONITORDESCRIPTION *pOutArgs)
{
    struct { UINT32 W; UINT32 H; UINT32 Num; UINT32 Den; } List[APPLE_DISPEXT_MAX_MODES + 4u];
    UINT32 Total = 0u, i, j;
    const BYTE *Edid = (const BYTE *)pInArgs->MonitorDescription.pData;
    UINT32 Port = 0u;
    UINT32 HdrSupported = 0u;
    UINT32 Sdr10Supported = 0u;
    const IDD_MODE_CACHE *M;

    if (Edid != NULL && pInArgs->MonitorDescription.DataSize >= 128u &&
        Edid[12] >= 1u && Edid[12] <= IDD_PORT_COUNT) {
        Port = Edid[12] - 1u;
    }
    AcquireSRWLockShared(&g_ModeCacheLock);
    M = &g_ModeCache[Port];
    HdrSupported = M->HdrSupported;
    Sdr10Supported = M->Sdr10Supported;

    SelectPreferredHwMode(
        M->HwModes, M->HwModeCount,
        M->ActiveWidth, M->ActiveHeight, M->ActiveFps,
        &List[Total].W, &List[Total].H, &List[Total].Num, &List[Total].Den);
    Total++;
    {
        UINT32 ActW = (M->ActiveWidth >= 640u) ? M->ActiveWidth : 1920u;
        UINT32 ActH = (M->ActiveHeight >= 480u) ? M->ActiveHeight : 1080u;
        UINT32 ActFps = (M->ActiveFps >= 24u) ? M->ActiveFps : 60u;
        if (List[0].W != ActW || List[0].H != ActH || List[0].Num != ActFps || List[0].Den != 1u) {
            List[Total].W = ActW;
            List[Total].H = ActH;
            List[Total].Num = ActFps;
            List[Total].Den = 1u;
            Total++;
        }
    }

    for (i = 0; i < M->HwModeCount && i < APPLE_DISPEXT_MAX_MODES && Total < APPLE_DISPEXT_MAX_MODES + 1u; i++) {
        UINT32 W = M->HwModes[i].Width;
        UINT32 H = M->HwModes[i].Height;
        UINT32 Num = 60u, Den = 1u;
        BOOL Dup = FALSE;
        if (!M->HwModes[i].Valid || W < 640u || H < 480u) continue;
        if ((UINT64)(((W * 4u) + 63u) & ~63u) * (UINT64)H > (36u * 1024u * 1024u)) continue;
        HwModeToRational(M->HwModes[i].FpsInt, M->HwModes[i].FpsFrac, &Num, &Den);
        for (j = 0; j < Total; j++) {
            if (List[j].W == W && List[j].H == H && List[j].Num == Num && List[j].Den == Den) {
                Dup = TRUE;
                break;
            }
        }
        if (!Dup) {
            List[Total].W = W;
            List[Total].H = H;
            List[Total].Num = Num;
            List[Total].Den = Den;
            Total++;
        }
    }

    if (M->CloneWidth >= 640u && M->CloneHeight >= 480u) {
        UINT32 CloneHz = (M->CloneFpsDen != 0u)
            ? RoundDivU32(M->CloneFpsNum, M->CloneFpsDen)
            : 60u;
        BOOL DupInt = FALSE, DupRat = FALSE;
        if (CloneHz < 24u || CloneHz > 240u) CloneHz = 60u;
        for (j = 0; j < Total; j++) {
            if (List[j].W == M->CloneWidth && List[j].H == M->CloneHeight) {
                if (List[j].Num == CloneHz && List[j].Den == 1u) DupInt = TRUE;
                if (List[j].Num == M->CloneFpsNum && List[j].Den == M->CloneFpsDen) DupRat = TRUE;
            }
        }
        if (!DupInt && Total < ARRAYSIZE(List)) {
            List[Total].W = M->CloneWidth;
            List[Total].H = M->CloneHeight;
            List[Total].Num = CloneHz;
            List[Total].Den = 1u;
            Total++;
        }
        if (!DupRat && M->CloneFpsDen > 1u && Total < ARRAYSIZE(List)) {
            List[Total].W = M->CloneWidth;
            List[Total].H = M->CloneHeight;
            List[Total].Num = M->CloneFpsNum;
            List[Total].Den = M->CloneFpsDen;
            Total++;
        }
    }

    ReleaseSRWLockShared(&g_ModeCacheLock);

    pOutArgs->MonitorModeBufferOutputCount = Total;
    if (pInArgs->MonitorModeBufferInputCount < Total) {
        return (pInArgs->MonitorModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    memset(&pInArgs->pMonitorModes[0], 0, sizeof(IDDCX_MONITOR_MODE2) * Total);
    for (i = 0; i < Total; i++) {
        pInArgs->pMonitorModes[i].Size = sizeof(IDDCX_MONITOR_MODE2);
        pInArgs->pMonitorModes[i].Origin = (i == 0u)
            ? IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR
            : IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        FillSignalInfoRational(&pInArgs->pMonitorModes[i].MonitorVideoSignalInfo,
                               List[i].W, List[i].H, List[i].Num, List[i].Den, 0u);
        pInArgs->pMonitorModes[i].BitsPerComponent.Rgb = Sdr10Supported
            ? IDDCX_BITS_PER_COMPONENT_10
            : (HdrSupported
                ? (IDDCX_BITS_PER_COMPONENT)(IDDCX_BITS_PER_COMPONENT_8 | IDDCX_BITS_PER_COMPONENT_10)
                : IDDCX_BITS_PER_COMPONENT_8);
    }
    pOutArgs->PreferredMonitorModeIdx = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtMonitorGetDefaultModes(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_GETDEFAULTDESCRIPTIONMODES *pInArgs,
    _Out_ IDARG_OUT_GETDEFAULTDESCRIPTIONMODES *pOutArgs)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    pOutArgs->DefaultMonitorModeBufferOutputCount = 1;
    if (pInArgs->DefaultMonitorModeBufferInputCount < 1) {
        return (pInArgs->DefaultMonitorModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    memset(&pInArgs->pDefaultMonitorModes[0], 0, sizeof(IDDCX_MONITOR_MODE));
    pInArgs->pDefaultMonitorModes[0].Size = sizeof(IDDCX_MONITOR_MODE);
    pInArgs->pDefaultMonitorModes[0].Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    FillSignalInfo(&pInArgs->pDefaultMonitorModes[0].MonitorVideoSignalInfo,
                   MCtx->PortCtx->ActiveWidth, MCtx->PortCtx->ActiveHeight, MCtx->PortCtx->ActiveFps, 0u);
    pOutArgs->PreferredMonitorModeIdx = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtMonitorQueryTargetModes(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_QUERYTARGETMODES *pInArgs,
    _Out_ IDARG_OUT_QUERYTARGETMODES *pOutArgs)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    PIDD_PORT_CTX ACtx = MCtx->PortCtx;
    struct { UINT32 W; UINT32 H; UINT32 Num; UINT32 Den; } List[APPLE_DISPEXT_MAX_MODES + 4u];
    UINT32 Total = 0u, i, j;

    /* Start with the preferred native hardware mode, then the currently active mode */
    SelectPreferredHwMode(
        ACtx->HwModes, ACtx->HwModeCount,
        ACtx->ActiveWidth, ACtx->ActiveHeight, ACtx->ActiveFps,
        &List[Total].W, &List[Total].H, &List[Total].Num, &List[Total].Den);
    Total++;
    if (List[0].W != ACtx->ActiveWidth || List[0].H != ACtx->ActiveHeight ||
        List[0].Num != ACtx->ActiveFps || List[0].Den != 1u) {
        List[Total].W = ACtx->ActiveWidth;
        List[Total].H = ACtx->ActiveHeight;
        List[Total].Num = ACtx->ActiveFps;
        List[Total].Den = 1u;
        Total++;
    }

    /* Add every real hardware resolution & refresh rate reported by dcpext,
     * skipping DCP virtual/converter-synthetic entries (Reserved[0] bit 0x40)
     * whenever real EDID modes exist. */
    {
        BOOL HasRealModes = HasRealHwModes(ACtx->HwModes, ACtx->HwModeCount);
        for (i = 0; i < ACtx->HwModeCount && i < APPLE_DISPEXT_MAX_MODES && Total < APPLE_DISPEXT_MAX_MODES + 1u; i++) {
            UINT32 W = ACtx->HwModes[i].Width;
            UINT32 H = ACtx->HwModes[i].Height;
            UINT32 Num = 60u, Den = 1u;
            BOOL Dup = FALSE;
            if (!ACtx->HwModes[i].Valid || W < 640u || H < 480u) continue;
            if ((UINT64)(((W * 4u) + 63u) & ~63u) * (UINT64)H > (36u * 1024u * 1024u)) continue;
            if (HasRealModes && (ACtx->HwModes[i].Reserved[0] & 0x40u) != 0u) continue;
            HwModeToRational(ACtx->HwModes[i].FpsInt, ACtx->HwModes[i].FpsFrac, &Num, &Den);
            for (j = 0; j < Total; j++) {
                if (List[j].W == W && List[j].H == H && List[j].Num == Num && List[j].Den == Den) {
                    Dup = TRUE;
                    break;
                }
            }
            if (!Dup) {
                List[Total].W = W;
                List[Total].H = H;
                List[Total].Num = Num;
                List[Total].Den = Den;
                Total++;
            }
        }
    }

    /* Include dynamically discovered internal panel resolution & exact rational refresh for Duplicate/Clone */
    if (ACtx->CloneWidth >= 640u && ACtx->CloneHeight >= 480u) {
        UINT32 CloneHz = (ACtx->CloneFpsDen != 0u)
            ? RoundDivU32(ACtx->CloneFpsNum, ACtx->CloneFpsDen)
            : 60u;
        BOOL DupInt = FALSE, DupRat = FALSE;
        if (CloneHz < 24u || CloneHz > 240u) CloneHz = 60u;
        for (j = 0; j < Total; j++) {
            if (List[j].W == ACtx->CloneWidth && List[j].H == ACtx->CloneHeight) {
                if (List[j].Num == CloneHz && List[j].Den == 1u) DupInt = TRUE;
                if (List[j].Num == ACtx->CloneFpsNum && List[j].Den == ACtx->CloneFpsDen) DupRat = TRUE;
            }
        }
        if (!DupInt && Total < ARRAYSIZE(List)) {
            List[Total].W = ACtx->CloneWidth;
            List[Total].H = ACtx->CloneHeight;
            List[Total].Num = CloneHz;
            List[Total].Den = 1u;
            Total++;
        }
        if (!DupRat && ACtx->CloneFpsDen > 1u && Total < ARRAYSIZE(List)) {
            List[Total].W = ACtx->CloneWidth;
            List[Total].H = ACtx->CloneHeight;
            List[Total].Num = ACtx->CloneFpsNum;
            List[Total].Den = ACtx->CloneFpsDen;
            Total++;
        }
    }

    pOutArgs->TargetModeBufferOutputCount = Total;
    if (pInArgs->TargetModeBufferInputCount < Total) {
        return (pInArgs->TargetModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    memset(&pInArgs->pTargetModes[0], 0, sizeof(IDDCX_TARGET_MODE) * Total);
    for (i = 0; i < Total; i++) {
        pInArgs->pTargetModes[i].Size = sizeof(IDDCX_TARGET_MODE);
        FillSignalInfoRational(&pInArgs->pTargetModes[i].TargetVideoSignalInfo.targetVideoSignalInfo,
                               List[i].W, List[i].H, List[i].Num, List[i].Den, 1u);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtMonitorQueryTargetModes2(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_QUERYTARGETMODES2 *pInArgs,
    _Out_ IDARG_OUT_QUERYTARGETMODES *pOutArgs)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    PIDD_PORT_CTX ACtx = MCtx->PortCtx;
    struct { UINT32 W; UINT32 H; UINT32 Num; UINT32 Den; } List[APPLE_DISPEXT_MAX_MODES + 4u];
    UINT32 Total = 0u, i, j;
    IDDCX_BITS_PER_COMPONENT RgbBpc = ACtx->ColorCaps.Sdr10Supported
        ? IDDCX_BITS_PER_COMPONENT_10
        : (ACtx->ColorCaps.HdrSupported
            ? (IDDCX_BITS_PER_COMPONENT)(IDDCX_BITS_PER_COMPONENT_8 | IDDCX_BITS_PER_COMPONENT_10)
            : IDDCX_BITS_PER_COMPONENT_8);

    SelectPreferredHwMode(
        ACtx->HwModes, ACtx->HwModeCount,
        ACtx->ActiveWidth, ACtx->ActiveHeight, ACtx->ActiveFps,
        &List[Total].W, &List[Total].H, &List[Total].Num, &List[Total].Den);
    Total++;
    if (List[0].W != ACtx->ActiveWidth || List[0].H != ACtx->ActiveHeight ||
        List[0].Num != ACtx->ActiveFps || List[0].Den != 1u) {
        List[Total].W = ACtx->ActiveWidth;
        List[Total].H = ACtx->ActiveHeight;
        List[Total].Num = ACtx->ActiveFps;
        List[Total].Den = 1u;
        Total++;
    }

    for (i = 0; i < ACtx->HwModeCount && i < APPLE_DISPEXT_MAX_MODES && Total < APPLE_DISPEXT_MAX_MODES + 1u; i++) {
        UINT32 W = ACtx->HwModes[i].Width;
        UINT32 H = ACtx->HwModes[i].Height;
        UINT32 Num = 60u, Den = 1u;
        BOOL Dup = FALSE;
        if (!ACtx->HwModes[i].Valid || W < 640u || H < 480u) continue;
        if ((UINT64)(((W * 4u) + 63u) & ~63u) * (UINT64)H > (36u * 1024u * 1024u)) continue;
        HwModeToRational(ACtx->HwModes[i].FpsInt, ACtx->HwModes[i].FpsFrac, &Num, &Den);
        for (j = 0; j < Total; j++) {
            if (List[j].W == W && List[j].H == H && List[j].Num == Num && List[j].Den == Den) {
                Dup = TRUE;
                break;
            }
        }
        if (!Dup) {
            List[Total].W = W;
            List[Total].H = H;
            List[Total].Num = Num;
            List[Total].Den = Den;
            Total++;
        }
    }

    if (ACtx->CloneWidth >= 640u && ACtx->CloneHeight >= 480u) {
        UINT32 CloneHz = (ACtx->CloneFpsDen != 0u)
            ? RoundDivU32(ACtx->CloneFpsNum, ACtx->CloneFpsDen)
            : 60u;
        BOOL DupInt = FALSE, DupRat = FALSE;
        if (CloneHz < 24u || CloneHz > 240u) CloneHz = 60u;
        for (j = 0; j < Total; j++) {
            if (List[j].W == ACtx->CloneWidth && List[j].H == ACtx->CloneHeight) {
                if (List[j].Num == CloneHz && List[j].Den == 1u) DupInt = TRUE;
                if (List[j].Num == ACtx->CloneFpsNum && List[j].Den == ACtx->CloneFpsDen) DupRat = TRUE;
            }
        }
        if (!DupInt && Total < ARRAYSIZE(List)) {
            List[Total].W = ACtx->CloneWidth;
            List[Total].H = ACtx->CloneHeight;
            List[Total].Num = CloneHz;
            List[Total].Den = 1u;
            Total++;
        }
        if (!DupRat && ACtx->CloneFpsDen > 1u && Total < ARRAYSIZE(List)) {
            List[Total].W = ACtx->CloneWidth;
            List[Total].H = ACtx->CloneHeight;
            List[Total].Num = ACtx->CloneFpsNum;
            List[Total].Den = ACtx->CloneFpsDen;
            Total++;
        }
    }

    pOutArgs->TargetModeBufferOutputCount = Total;
    if (pInArgs->TargetModeBufferInputCount < Total) {
        return (pInArgs->TargetModeBufferInputCount == 0) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
    }
    memset(&pInArgs->pTargetModes[0], 0, sizeof(IDDCX_TARGET_MODE2) * Total);
    for (i = 0; i < Total; i++) {
        pInArgs->pTargetModes[i].Size = sizeof(IDDCX_TARGET_MODE2);
        FillSignalInfoRational(&pInArgs->pTargetModes[i].TargetVideoSignalInfo.targetVideoSignalInfo,
                               List[i].W, List[i].H, List[i].Num, List[i].Den, 1u);
        pInArgs->pTargetModes[i].BitsPerComponent.Rgb = RgbBpc;
    }
    return STATUS_SUCCESS;
}

static VOID ReleaseDetachedD3d(
    _In_opt_ ID3D11Texture2D *StagingTex,
    _In_opt_ ID3D11DeviceContext *D3dCtx,
    _In_opt_ ID3D11Device *D3dDevice)
{
    if (StagingTex != NULL) {
        ID3D11Texture2D_Release(StagingTex);
    }
    if (D3dCtx != NULL) {
        ID3D11DeviceContext_Release(D3dCtx);
    }
    if (D3dDevice != NULL) {
        ID3D11Device_Release(D3dDevice);
    }
}

/* Caller must hold MCtx->SwapChainLock exclusive. */
static VOID StopSwapChainHoldingLock(
    _Inout_ PIDD_MONITOR_CTX MCtx,
    _Out_ ID3D11Texture2D **OutStagingTex,
    _Out_ ID3D11DeviceContext **OutD3dCtx,
    _Out_ ID3D11Device **OutD3dDevice)
{
    *OutStagingTex = NULL;
    *OutD3dCtx = NULL;
    *OutD3dDevice = NULL;

    if (MCtx->StopEvent != NULL) {
        SetEvent(MCtx->StopEvent);
    }
    if (MCtx->ThreadHandle != NULL) {
        /* The thread uses everything freed below; a present can block for up to 5 s. */
        while (WaitForSingleObject(MCtx->ThreadHandle, 100) == WAIT_TIMEOUT) {
            CancelSynchronousIo(MCtx->ThreadHandle);
        }
        CloseHandle(MCtx->ThreadHandle);
        MCtx->ThreadHandle = NULL;
    }
    StopConvPool(MCtx);
    IddLinkClose(&MCtx->PresentLink);
    if (MCtx->StopEvent != NULL) {
        CloseHandle(MCtx->StopEvent);
        MCtx->StopEvent = NULL;
    }
    *OutStagingTex = MCtx->StagingTex;
    MCtx->StagingTex = NULL;
    MCtx->StagingW = 0u;
    MCtx->StagingH = 0u;
    MCtx->StagingFmt = DXGI_FORMAT_UNKNOWN;
    *OutD3dCtx = MCtx->D3dCtx;
    MCtx->D3dCtx = NULL;
    *OutD3dDevice = MCtx->D3dDevice;
    MCtx->D3dDevice = NULL;
    if (MCtx->ConvBuf != NULL) {
        HeapFree(GetProcessHeap(), 0, MCtx->ConvBuf);
        MCtx->ConvBuf = NULL;
        MCtx->ConvBufBytes = 0;
    }
    if (MCtx->ScaleBuf != NULL) {
        HeapFree(GetProcessHeap(), 0, MCtx->ScaleBuf);
        MCtx->ScaleBuf = NULL;
        MCtx->ScaleBufBytes = 0;
    }
    MCtx->SwapChain = NULL;
    MCtx->AvailableEvent = NULL;
}

static VOID StopSwapChain(_Inout_ PIDD_MONITOR_CTX MCtx, _In_ BOOL Closing)
{
    ID3D11Texture2D *StagingTex = NULL;
    ID3D11DeviceContext *D3dCtx = NULL;
    ID3D11Device *D3dDevice = NULL;

    AcquireSRWLockExclusive(&MCtx->SwapChainLock);
    if (Closing) {
        MCtx->MonitorClosing = TRUE;
    }
    StopSwapChainHoldingLock(MCtx, &StagingTex, &D3dCtx, &D3dDevice);
    ReleaseSRWLockExclusive(&MCtx->SwapChainLock);

    ReleaseDetachedD3d(StagingTex, D3dCtx, D3dDevice);
}

static NTSTATUS IddEvtMonitorAssignSwapChain(
    _In_ IDDCX_MONITOR MonitorObject,
    _In_ const IDARG_IN_SETSWAPCHAIN *pInArgs)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    ID3D11Device *NewDev = NULL;
    ID3D11DeviceContext *NewCtx = NULL;
    IDXGIDevice *DxgiDev = NULL;
    IDARG_IN_SWAPCHAINSETDEVICE SetDev;
    ID3D11Texture2D *OldStaging = NULL;
    ID3D11DeviceContext *OldCtx = NULL;
    ID3D11Device *OldDev = NULL;
    HANDLE NewStopEvent = NULL;
    HANDLE Thread = NULL;
    LUID WarpLuid;
    BOOL IsWarp = FALSE;
    HRESULT hr;

    IddTraceHex("AssignSwapChain: RenderLuid.Low=", pInArgs->RenderAdapterLuid.LowPart);
    StopSwapChain(MCtx, FALSE);

    memset(&WarpLuid, 0, sizeof(WarpLuid));
    if (FindWarpAdapterLuid(&WarpLuid) &&
        WarpLuid.LowPart == pInArgs->RenderAdapterLuid.LowPart &&
        WarpLuid.HighPart == pInArgs->RenderAdapterLuid.HighPart) {
        IsWarp = TRUE;
    }

    hr = CreateD3dDeviceForLuid(pInArgs->RenderAdapterLuid, &NewDev, &NewCtx);
    IddTraceHex("AssignSwapChain: CreateD3d=", (UINT32)hr);
    if (FAILED(hr)) {
        if (!IsWarp && (WarpLuid.LowPart != 0 || WarpLuid.HighPart != 0)) {
            IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
            memset(&SetRender, 0, sizeof(SetRender));
            SetRender.PreferredRenderAdapter = WarpLuid;
            InterlockedExchange(&g_ForceWarpFallback, 1);
            IddCxAdapterSetRenderAdapter(MCtx->PortCtx->Adapter, &SetRender);
            return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
        }
        WdfObjectDelete((WDFOBJECT)pInArgs->hSwapChain);
        return STATUS_SUCCESS;
    }

    hr = ID3D11Device_QueryInterface(NewDev, &IID_IDXGIDevice, (void **)&DxgiDev);
    IddTraceHex("AssignSwapChain: QI DxgiDev=", (UINT32)hr);
    if (FAILED(hr)) {
        ReleaseDetachedD3d(NULL, NewCtx, NewDev);
        if (!IsWarp && (WarpLuid.LowPart != 0 || WarpLuid.HighPart != 0)) {
            IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
            memset(&SetRender, 0, sizeof(SetRender));
            SetRender.PreferredRenderAdapter = WarpLuid;
            InterlockedExchange(&g_ForceWarpFallback, 1);
            IddCxAdapterSetRenderAdapter(MCtx->PortCtx->Adapter, &SetRender);
            return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
        }
        WdfObjectDelete((WDFOBJECT)pInArgs->hSwapChain);
        return STATUS_SUCCESS;
    }

    memset(&SetDev, 0, sizeof(SetDev));
    SetDev.pDevice = DxgiDev;
    hr = IddCxSwapChainSetDevice(pInArgs->hSwapChain, &SetDev);
    IddTraceHex("AssignSwapChain: SetDevice=", (UINT32)hr);
    IDXGIDevice_Release(DxgiDev);
    if (FAILED(hr)) {
        ReleaseDetachedD3d(NULL, NewCtx, NewDev);
        /* DXGI_ERROR_ACCESS_LOST (0x887A0026) is normal when DWM replaces a
         * transient swapchain during initial mode/topology setup. Do not abandon
         * the hardware GPU on transient ACCESS_LOST unless it persists. */
        BOOL ShouldFallback = (hr != (HRESULT)0x887A0026u);
        if (!ShouldFallback && !IsWarp) {
            if (InterlockedIncrement(&g_ConsecAccessLost) >= 16) {
                ShouldFallback = TRUE;
            }
        }
        if (ShouldFallback && !IsWarp && (WarpLuid.LowPart != 0 || WarpLuid.HighPart != 0)) {
            IDARG_IN_ADAPTERSETRENDERADAPTER SetRender;
            memset(&SetRender, 0, sizeof(SetRender));
            SetRender.PreferredRenderAdapter = WarpLuid;
            InterlockedExchange(&g_ForceWarpFallback, 1);
            IddCxAdapterSetRenderAdapter(MCtx->PortCtx->Adapter, &SetRender);
            return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
        }
        /* Per Microsoft IddCx docs, return STATUS_SUCCESS on stale/disconnected swapchain */
        WdfObjectDelete((WDFOBJECT)pInArgs->hSwapChain);
        return STATUS_SUCCESS;
    }
    InterlockedExchange(&g_ConsecAccessLost, 0);

    NewStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (NewStopEvent == NULL) {
        ReleaseDetachedD3d(NULL, NewCtx, NewDev);
        WdfObjectDelete((WDFOBJECT)pInArgs->hSwapChain);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    AcquireSRWLockExclusive(&MCtx->SwapChainLock);
    if (MCtx->MonitorClosing) {
        ReleaseSRWLockExclusive(&MCtx->SwapChainLock);
        CloseHandle(NewStopEvent);
        ReleaseDetachedD3d(NULL, NewCtx, NewDev);
        WdfObjectDelete((WDFOBJECT)pInArgs->hSwapChain);
        return STATUS_SUCCESS;
    }
    StopSwapChainHoldingLock(MCtx, &OldStaging, &OldCtx, &OldDev);
    MCtx->RenderLuid = pInArgs->RenderAdapterLuid;
    MCtx->UsingHardwareGpu = !IsWarp;
    MCtx->D3dDevice = NewDev;
    MCtx->D3dCtx = NewCtx;
    MCtx->SwapChain = pInArgs->hSwapChain;
    MCtx->AvailableEvent = pInArgs->hNextSurfaceAvailable;
    MCtx->StopEvent = NewStopEvent;
    MCtx->ThreadHandle = CreateThread(NULL, 0, SwapChainThreadProc, MCtx, 0, NULL);
    Thread = MCtx->ThreadHandle;
    if (Thread == NULL) {
        ID3D11Texture2D *FailStaging = NULL;
        ID3D11DeviceContext *FailCtx = NULL;
        ID3D11Device *FailDev = NULL;
        IDDCX_SWAPCHAIN Sc = MCtx->SwapChain;
        StopSwapChainHoldingLock(MCtx, &FailStaging, &FailCtx, &FailDev);
        ReleaseSRWLockExclusive(&MCtx->SwapChainLock);
        ReleaseDetachedD3d(OldStaging, OldCtx, OldDev);
        ReleaseDetachedD3d(FailStaging, FailCtx, FailDev);
        if (Sc != NULL) {
            WdfObjectDelete((WDFOBJECT)Sc);
        }
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ReleaseSRWLockExclusive(&MCtx->SwapChainLock);
    ReleaseDetachedD3d(OldStaging, OldCtx, OldDev);

    IddTraceHex("AssignSwapChain: Thread=", (UINT64)Thread);
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtMonitorUnassignSwapChain(_In_ IDDCX_MONITOR MonitorObject)
{
    PIDD_MONITOR_CTX MCtx = IddGetMonitorCtx(MonitorObject);
    StopSwapChain(MCtx, FALSE);
    InterlockedExchange(&g_ConsecAccessLost, 0);
    /* Only blank if this exact monitor is still attached; departing monitors
     * (including a stale monitor after rapid unplug/replug) must not blank
     * a newly arrived monitor. */
    if (MCtx->PortCtx != NULL && MCtx->PortCtx->Monitor == MonitorObject) {
        SendBlankFrame(MCtx->PortCtx->Port);
    }
    return STATUS_SUCCESS;
}

static VOID StopHotplugThreads(_Inout_ PIDD_ADAPTER_CTX ACtx)
{
    UINT32 i;

    for (i = 0; i < IDD_PORT_COUNT; i++) {
        if (ACtx->Ports[i].HotplugStopEvent != NULL) {
            SetEvent(ACtx->Ports[i].HotplugStopEvent);
        }
    }
    for (i = 0; i < IDD_PORT_COUNT; i++) {
        PIDD_PORT_CTX PCtx = &ACtx->Ports[i];
        if (PCtx->HotplugThread != NULL) {
            for (;;) {
                CancelSynchronousIo(PCtx->HotplugThread);
                if (WaitForSingleObject(PCtx->HotplugThread, 100) == WAIT_OBJECT_0) {
                    break;
                }
            }
            CloseHandle(PCtx->HotplugThread);
            PCtx->HotplugThread = NULL;
        }
        IddLinkClose(&PCtx->HotplugLink);
        if (PCtx->HotplugStopEvent != NULL) {
            CloseHandle(PCtx->HotplugStopEvent);
            PCtx->HotplugStopEvent = NULL;
        }
    }
}

static VOID IddEvtAdapterCleanup(_In_ WDFOBJECT Object)
{
    PIDD_ADAPTER_CTX ACtx = IddGetAdapterCtx(Object);
    if (ACtx != NULL) {
        StopHotplugThreads(ACtx);
    }
}

static NTSTATUS StartIddAdapter(_Inout_ PIDD_ADAPTER_CTX DevCtx)
{
    IDDCX_ADAPTER_CAPS Caps;
    IDARG_IN_ADAPTER_INIT InitIn;
    IDARG_OUT_ADAPTER_INIT InitOut;
    WDF_OBJECT_ATTRIBUTES Attr;
    WDFDEVICE WdfDev;
    UINT32 StartGen;
    NTSTATUS Status;

    if (DevCtx == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&g_AdapterStateLock);
    WdfDev = DevCtx->WdfDevice;
    if (WdfDev == NULL) {
        ReleaseSRWLockExclusive(&g_AdapterStateLock);
        return STATUS_INVALID_PARAMETER;
    }
    if (DevCtx->Adapter != NULL || DevCtx->AdapterInitSucceeded != 0) {
        ReleaseSRWLockExclusive(&g_AdapterStateLock);
        return STATUS_SUCCESS;
    }
    StartGen = DevCtx->AdapterInitGen;
    ReleaseSRWLockExclusive(&g_AdapterStateLock);

    memset(&Caps, 0, sizeof(Caps));
    Caps.Size = IDD_STRUCTURE_SIZE(IDDCX_ADAPTER_CAPS);
    Caps.MaxMonitorsSupported = IDD_PORT_COUNT;
    Caps.Flags = IDDCX_ADAPTER_FLAGS_PREFER_PRECISE_PRESENT_REGIONS;
    if (IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainReleaseAndAcquireBuffer2)) {
        Caps.Flags |= IDDCX_ADAPTER_FLAGS_CAN_PROCESS_FP16;
    }
    Caps.EndPointDiagnostics.Size = sizeof(Caps.EndPointDiagnostics);
    Caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    Caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    Caps.EndPointDiagnostics.pEndPointFriendlyName = L"Display 2";
    Caps.EndPointDiagnostics.pEndPointManufacturerName = L"Aurora Silicon";
    Caps.EndPointDiagnostics.pEndPointModelName = L"Display 2";
    static IDDCX_ENDPOINT_VERSION kEpVer = { sizeof(IDDCX_ENDPOINT_VERSION), 1, 0, 0, 0 };
    Caps.EndPointDiagnostics.pFirmwareVersion = &kEpVer;
    Caps.EndPointDiagnostics.pHardwareVersion = &kEpVer;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IDD_ADAPTER_CTX);
    Attr.EvtCleanupCallback = IddEvtAdapterCleanup;
    memset(&InitIn, 0, sizeof(InitIn));
    InitIn.WdfDevice = WdfDev;
    InitIn.pCaps = &Caps;
    InitIn.ObjectAttributes = &Attr;

    memset(&InitOut, 0, sizeof(InitOut));
    Status = IddCxAdapterInitAsync(&InitIn, &InitOut);
    IddTraceHex("StartIddAdapter: IddCxAdapterInitAsync=", (UINT32)Status);
    if (NT_SUCCESS(Status)) {
        AcquireSRWLockExclusive(&g_AdapterStateLock);
        if (DevCtx->AdapterInitGen == StartGen &&
            (DevCtx->AdapterInitInFlight != 0 || DevCtx->AdapterInitSucceeded != 0)) {
            /* The adapter object's context is populated in EvtIddCxAdapterInitFinished. */
            PIDD_ADAPTER_CTX AdapterObjCtx = IddGetAdapterCtx(InitOut.AdapterObject);
            if (AdapterObjCtx != NULL) {
                AdapterObjCtx->WdfDevice = WdfDev;
            }
            DevCtx->Adapter = InitOut.AdapterObject;
        } else {
            /* IddEvtAdapterInitFinished already failed before IddCxAdapterInitAsync returned;
             * do not overwrite DevCtx->Adapter with the failed adapter handle. */
            Status = STATUS_UNSUCCESSFUL;
        }
        ReleaseSRWLockExclusive(&g_AdapterStateLock);
    }
    return Status;
}

/*
 * Defer IddCxAdapterInitAsync until at least one external DisplayPort / HDMI
 * port is actually streaming. Registering an idle IndirectKmd adapter at boot
 * exposes a display-only DXGI adapter with RenderSupported=0 ahead of the
 * hardware render GPU in Session 0, causing D3D12CreateDevice(NULL) to return
 * DXGI_ERROR_DRIVER_INTERNAL_ERROR (0x887A0020).
 *
 * Once initialized, keep the IddCx adapter alive across monitor unplug/replug
 * cycles (HotplugThreadProc handles IddCxMonitorDeparture/Arrival per port).
 * Calling WdfDeviceSetFailed(WdfDeviceFailedAttemptRestart) on a ROOT\
 * IndirectKmd display devnode tears the stack down into persistent Code 43
 * (CM_PROB_FAILED_POST_START), leaving subsequent replugs stuck on the
 * AppleDisplayExt test pattern.
 */
static DWORD WINAPI PresenceMonitorThreadProc(LPVOID Param)
{
    PIDD_ADAPTER_CTX DevCtx = (PIDD_ADAPTER_CTX)Param;
    IDD_PORT_LINK EvtLink;
    HANDLE IoEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    UINT32 LastSeq = 0u;
    BOOL EvtSupported = TRUE;
    DWORD FallbackMs = 0u;
    UINT32 i;

    (VOID)IddLinkInitOverlapped(&EvtLink);

    for (;;) {
        BOOL AnyOnline = FALSE;
        BOOL Known = TRUE;
        BOOL NeedStart = FALSE;
        BOOL InitDone = FALSE;

        if (FallbackMs != 0u) {
            if (!WaitDispExtEvent(&EvtLink, IoEvent, DevCtx->PresenceStopEvent,
                                  &LastSeq, FallbackMs, &EvtSupported)) {
                break;
            }
        } else if (WaitForSingleObject(DevCtx->PresenceStopEvent, 0u) == WAIT_OBJECT_0) {
            break;
        }

        FallbackMs = EvtSupported ? 2000u : 250u;

        AcquireSRWLockExclusive(&g_AdapterStateLock);
        InitDone = (DevCtx->AdapterInitSucceeded != 0);
        ReleaseSRWLockExclusive(&g_AdapterStateLock);
        if (InitDone) {
            break;
        }

        for (i = 0u; i < IDD_PORT_COUNT; i++) {
            BOOL Online;
            if (!PollStreaming(i, &DevCtx->PresenceLinks[i], &Online)) {
                Known = FALSE;
            } else if (Online) {
                AnyOnline = TRUE;
            }
        }
        if (!Known) {
            FallbackMs = 250u;
            continue;
        }

        if (AnyOnline) {
            AcquireSRWLockExclusive(&g_AdapterStateLock);
            if (DevCtx->Adapter == NULL &&
                DevCtx->AdapterInitInFlight == 0 &&
                DevCtx->AdapterInitSucceeded == 0) {
                DevCtx->AdapterInitInFlight = 1;
                DevCtx->AdapterInitGen++;
                NeedStart = TRUE;
            }
            ReleaseSRWLockExclusive(&g_AdapterStateLock);
        }

        if (NeedStart && !NT_SUCCESS(StartIddAdapter(DevCtx))) {
            AcquireSRWLockExclusive(&g_AdapterStateLock);
            if (DevCtx->AdapterInitSucceeded == 0) {
                DevCtx->Adapter = NULL;
                DevCtx->AdapterInitInFlight = 0;
            }
            ReleaseSRWLockExclusive(&g_AdapterStateLock);
            if (WaitForSingleObject(DevCtx->PresenceStopEvent, 1000u) != WAIT_TIMEOUT) {
                break;
            }
            FallbackMs = 0u;
        }
    }

    IddLinkDestroyOverlapped(&EvtLink);
    if (IoEvent != NULL) {
        CloseHandle(IoEvent);
    }
    return 0;
}

static VOID StartPresenceMonitorThread(_Inout_ PIDD_ADAPTER_CTX DevCtx)
{
    if (DevCtx == NULL || DevCtx->PresenceThread != NULL) {
        return;
    }
    if (DevCtx->PresenceStopEvent == NULL) {
        DevCtx->PresenceStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    } else {
        ResetEvent(DevCtx->PresenceStopEvent);
    }
    if (DevCtx->PresenceStopEvent != NULL) {
        DevCtx->PresenceThread = CreateThread(NULL, 0, PresenceMonitorThreadProc, DevCtx, 0, NULL);
    }
}

static VOID StopPresenceMonitorThread(_Inout_ PIDD_ADAPTER_CTX DevCtx)
{
    UINT32 i;

    if (DevCtx == NULL) {
        return;
    }
    if (DevCtx->PresenceStopEvent != NULL) {
        SetEvent(DevCtx->PresenceStopEvent);
    }
    if (DevCtx->PresenceThread != NULL) {
        for (;;) {
            CancelSynchronousIo(DevCtx->PresenceThread);
            if (WaitForSingleObject(DevCtx->PresenceThread, 100) == WAIT_OBJECT_0) {
                break;
            }
        }
        CloseHandle(DevCtx->PresenceThread);
        DevCtx->PresenceThread = NULL;
    }
    for (i = 0u; i < IDD_PORT_COUNT; i++) {
        IddLinkClose(&DevCtx->PresenceLinks[i]);
    }
    if (DevCtx->PresenceStopEvent != NULL) {
        CloseHandle(DevCtx->PresenceStopEvent);
        DevCtx->PresenceStopEvent = NULL;
    }
}

static NTSTATUS IddEvtDeviceD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PIDD_ADAPTER_CTX ACtx = IddGetAdapterCtx(Device);
    IDDCX_ADAPTER Adapter = NULL;
    UNREFERENCED_PARAMETER(TargetState);
    if (ACtx != NULL) {
        StopPresenceMonitorThread(ACtx);
        AcquireSRWLockExclusive(&g_AdapterStateLock);
        Adapter = ACtx->Adapter;
        ReleaseSRWLockExclusive(&g_AdapterStateLock);
        if (Adapter != NULL) {
            PIDD_ADAPTER_CTX AdapterObjCtx = IddGetAdapterCtx(Adapter);
            if (AdapterObjCtx != NULL) {
                StopHotplugThreads(AdapterObjCtx);
            }
        }
    }
    return STATUS_SUCCESS;
}

static VOID IddEvtDeviceCleanup(_In_ WDFOBJECT Object)
{
    PIDD_ADAPTER_CTX ACtx = IddGetAdapterCtx(Object);
    AcquireSRWLockExclusive(&g_AdapterStateLock);
    if (g_IddWdfDevice == (WDFDEVICE)Object) {
        g_IddWdfDevice = NULL;
    }
    ReleaseSRWLockExclusive(&g_AdapterStateLock);
    if (ACtx != NULL) {
        StopPresenceMonitorThread(ACtx);
    }
}

static NTSTATUS IddEvtDeviceD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PIDD_ADAPTER_CTX ACtx = IddGetAdapterCtx(Device);
    IDDCX_ADAPTER Adapter = NULL;
    LONG InitSucceeded = 0;

    UNREFERENCED_PARAMETER(PreviousState);

    IddTrace("D0Entry: enter");
    AcquireSRWLockExclusive(&g_AdapterStateLock);
    Adapter = ACtx->Adapter;
    InitSucceeded = ACtx->AdapterInitSucceeded;
    ReleaseSRWLockExclusive(&g_AdapterStateLock);
    if (Adapter != NULL && InitSucceeded != 0) {
        PIDD_ADAPTER_CTX AdapterObjCtx = IddGetAdapterCtx(Adapter);
        if (AdapterObjCtx != NULL) {
            StartHotplugThreads(AdapterObjCtx);
        }
    } else {
        StartPresenceMonitorThread(ACtx);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS IddEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS PnpCallbacks;
    IDD_CX_CLIENT_CONFIG IddConfig;
    WDF_OBJECT_ATTRIBUTES Attr;
    WDFDEVICE Device;
    PIDD_ADAPTER_CTX ACtx;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);

    IddTrace("EvtDeviceAdd: enter");
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
    PnpCallbacks.EvtDeviceD0Entry = IddEvtDeviceD0Entry;
    PnpCallbacks.EvtDeviceD0Exit = IddEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

    IDD_CX_CLIENT_CONFIG_INIT(&IddConfig);
    IddConfig.EvtIddCxAdapterInitFinished = IddEvtAdapterInitFinished;
    IddConfig.EvtIddCxMonitorGetDefaultDescriptionModes = IddEvtMonitorGetDefaultModes;
    IddConfig.EvtIddCxMonitorAssignSwapChain = IddEvtMonitorAssignSwapChain;
    IddConfig.EvtIddCxMonitorUnassignSwapChain = IddEvtMonitorUnassignSwapChain;
    IddConfig.EvtIddCxMonitorSetGammaRamp = IddEvtMonitorSetGammaRamp;
    if (IDD_IS_FIELD_AVAILABLE(IDD_CX_CLIENT_CONFIG, EvtIddCxParseMonitorDescription2)) {
        IddConfig.EvtIddCxParseMonitorDescription2 = IddEvtParseMonitorDescription2;
        IddConfig.EvtIddCxAdapterQueryTargetInfo = IddEvtAdapterQueryTargetInfo;
        IddConfig.EvtIddCxMonitorQueryTargetModes2 = IddEvtMonitorQueryTargetModes2;
        IddConfig.EvtIddCxAdapterCommitModes2 = IddEvtAdapterCommitModes2;
        IddConfig.EvtIddCxMonitorSetDefaultHdrMetaData = IddEvtMonitorSetDefaultHdrMetaData;
    } else {
        IddConfig.EvtIddCxParseMonitorDescription = IddEvtParseMonitorDescription;
        IddConfig.EvtIddCxMonitorQueryTargetModes = IddEvtMonitorQueryTargetModes;
        IddConfig.EvtIddCxAdapterCommitModes = IddEvtAdapterCommitModes;
    }

    Status = IddCxDeviceInitConfig(DeviceInit, &IddConfig);
    if (!NT_SUCCESS(Status)) {
        IddTrace("EvtDeviceAdd: IddCxDeviceInitConfig FAILED");
        return Status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IDD_ADAPTER_CTX);
    Attr.EvtCleanupCallback = IddEvtDeviceCleanup;
    Status = WdfDeviceCreate(&DeviceInit, &Attr, &Device);
    if (!NT_SUCCESS(Status)) {
        IddTrace("EvtDeviceAdd: WdfDeviceCreate FAILED");
        return Status;
    }

    ACtx = IddGetAdapterCtx(Device);
    memset(ACtx, 0, sizeof(*ACtx));
    ACtx->WdfDevice = Device;

    AcquireSRWLockExclusive(&g_AdapterStateLock);
    g_IddWdfDevice = Device;
    ReleaseSRWLockExclusive(&g_AdapterStateLock);

    Status = IddCxDeviceInitialize(Device);
    if (!NT_SUCCESS(Status)) {
        AcquireSRWLockExclusive(&g_AdapterStateLock);
        if (g_IddWdfDevice == Device) {
            g_IddWdfDevice = NULL;
        }
        ReleaseSRWLockExclusive(&g_AdapterStateLock);
    }
    IddTrace(NT_SUCCESS(Status) ? "EvtDeviceAdd: OK" : "EvtDeviceAdd: IddCxDeviceInitialize FAILED");
    return Status;
}

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    IddTrace("DriverEntry: enter");
    EnsureHdrLutsInitialized();
    WDF_DRIVER_CONFIG_INIT(&Config, IddEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE);
}

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD Reason, LPVOID Reserved)
{
    UNREFERENCED_PARAMETER(hInst);
    UNREFERENCED_PARAMETER(Reason);
    UNREFERENCED_PARAMETER(Reserved);
    return TRUE;
}
