/* SPDX-License-Identifier: MIT */
/*
 * isp-capture.c - End-to-end Windows ARM64 Media Foundation capture & telemetry
 * tool for AppleIsp (T8142 / J813 ISP17a + Sony IMX958).
 *
 * Self-contained Win32 ARM64 executable (kernel32.dll static import only;
 * dynamically loads setupapi.dll, newdev.dll, ole32.dll, mfplat.dll, mf.dll,
 * mfreadwrite.dll):
 *
 *   isp-capture.exe --install-root <full_path_to_AppleIsp.inf>
 *       Creates a ROOT\AURORA_ISP Camera PDO and installs the signed INF.
 *
 *   isp-capture.exe [--frames N] [--out C:\Temp\frame.nv12]
 *       1. Enumerates KSCATEGORY_VIDEO_CAMERA, reads NTASI_ISP_PROPERTY_TELEMETRY
 *          and NTASI_ISP_PROPERTY_FWLOG via IOCTL_KS_PROPERTY.
 *       2. Opens Apple FaceTime Camera via Media Foundation IMFSourceReader,
 *          selects 1280x720 NV12, captures N live frames (default 30), computes
 *          per-frame Y-plane luma stats + FPS, writes the last frame to disk.
 *       3. Stops cleanly and runs a 2nd start/stop cycle (5 frames) to verify
 *          repeated streaming stability, then re-reads driver telemetry.
 *
 *   isp-capture.exe --60fps [DIR]
 *       The 60 fps modes of the main camera; the last frame of each is saved
 *       in DIR.  Exit code 100: they work but are slower than 60 fps.
 *
 *   isp-capture.exe --desk-view [DIR]
 *       Main camera, Desk View camera (1920x1440), main camera again, and the
 *       Desk View camera while the main one runs: it must be refused and the
 *       main one must go on.  The last frame of both is saved in DIR
 *       (C:\Temp) as raw NV12.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <setupapi.h>
#include <objbase.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdint.h>

/* Avoid pulling full ks.h/ksmedia.h user conflicts; define exact KS property ABI */
typedef struct _ISP_KSPROPERTY {
    GUID Set;
    ULONG Id;
    ULONG Flags;
} ISP_KSPROPERTY;

#define ISP_IOCTL_KS_PROPERTY 0x002F0003u /* CTL_CODE(FILE_DEVICE_KS, 0, METHOD_NEITHER, FILE_ANY_ACCESS) */
#define ISP_KSPROPERTY_TYPE_GET 0x00000001u

/* {0D5B2F21-9E31-4F7A-9C2E-4B1F1C9A5D80} */
static const GUID kPropSetTelemetry = {
    0x0D5B2F21u, 0x9E31u, 0x4F7Au,
    { 0x9Cu, 0x2Eu, 0x4Bu, 0x1Fu, 0x1Cu, 0x9Au, 0x5Du, 0x80u }
};

/* KSCATEGORY_VIDEO_CAMERA {E5323777-F976-4F5B-9B55-B94699C46E44} */
static const GUID kCatVideoCamera = {
    0xE5323777u, 0xF976u, 0x4F5Bu,
    { 0x9Bu, 0x55u, 0xB9u, 0x46u, 0x99u, 0xC4u, 0x6Eu, 0x44u }
};

/* GUID_DEVCLASS_CAMERA {CA3E7AB9-B4C3-4AE6-8251-579EF933890F} */
static const GUID kDevClassCamera = {
    0xCA3E7AB9u, 0xB4C3u, 0x4AE6u,
    { 0x82u, 0x51u, 0x57u, 0x9Eu, 0xF9u, 0x33u, 0x89u, 0x0Fu }
};

/* Media Foundation GUIDs defined explicitly (zero mfuuid.lib dependency) */
static const GUID kMF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE = {
    0xc60ac5feu, 0x252au, 0x478fu, { 0xa0u, 0xefu, 0xbcu, 0x8fu, 0xa5u, 0xf7u, 0xcau, 0xd3u }
};
static const GUID kMF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID = {
    0x8ac3587au, 0x4ae7u, 0x42d8u, { 0x99u, 0xe0u, 0x0au, 0x60u, 0x13u, 0xeeu, 0xf9u, 0x0fu }
};
static const GUID kMF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME = {
    0x60d0e559u, 0x52f8u, 0x4fa2u, { 0xbbu, 0xceu, 0xacu, 0xdbu, 0x34u, 0xa8u, 0xecu, 0x01u }
};
static const GUID kMF_MT_MAJOR_TYPE = {
    0x48eba18eu, 0xf8c9u, 0x4687u, { 0xbfu, 0x11u, 0x0au, 0x74u, 0xc9u, 0xf9u, 0x6au, 0x8fu }
};
static const GUID kMF_MT_SUBTYPE = {
    0xf7e34c9au, 0x42e8u, 0x4714u, { 0xb7u, 0x4bu, 0xcbu, 0x29u, 0xd7u, 0x2cu, 0x35u, 0xe5u }
};
static const GUID kMF_MT_FRAME_RATE = {
    0xc459a2e8, 0x3d2c, 0x4e44, {0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0}};
static const GUID kMF_MT_FRAME_SIZE = {
    0x1652c33du, 0xd6b2u, 0x4012u, { 0xb8u, 0x34u, 0x72u, 0x03u, 0x08u, 0x49u, 0xa3u, 0x7du }
};
static const GUID kMFMediaType_Video = {
    0x73646976u, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u }
};
static const GUID kMFVideoFormat_NV12 = {
    0x3231564eu, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u }
};
static const GUID kIID_IMFMediaSource = {
    0x279a808du, 0xaec7u, 0x40c8u, { 0x9cu, 0x6bu, 0xa6u, 0xb4u, 0x92u, 0xc7u, 0x8au, 0x66u }
};

/* Exact mirror of NTASI_ISP_TELEMETRY from AppleIsp.h */
typedef struct _ISP_TELEMETRY_V3 {
    ULONG Version;
    ULONG Size;
    ULONG Phase;
    LONG  FailureStatus;
    ULONG FailedBootStep;
    ULONG FirmwareMappingChecked;
    ULONG FirmwareMappingIntact;
    ULONGLONG InheritedIova0Physical;
    ULONGLONG ExpectedIova0Physical;
    ULONG Stage1Magic;
    ULONG ChannelCount;
    ULONG ChannelCountExpected;
    ULONG ExtraHeapSize;
    ULONG SensorVersion;
    ULONG FirmwareVersion;
    ULONG PresetCount;
    ULONG TimestampFrequency;
    ULONG FramesDelivered;
    ULONG FramesDropped;
    ULONG CommandTimeouts;
    ULONG BuffersSubmitted;
    ULONG BuffersReturned;
    ULONG FramesRendered;
    ULONG ReturnsUnmatched;
    ULONG SubmitFailures;
    ULONG ShortKsBuffers;
    ULONG ClientStarved;
    ULONG LumaValid;
    ULONG LumaMean;
    ULONG LumaMin;
    ULONG LumaMax;
    ULONG BesWidth;
    ULONG BesHeight;
    ULONG ConfigIndexPinned;
    ULONG PublishedModeCount;
    ULONG InterruptConnected;
    ULONG Gsiv;
    ULONG CalibrationLoaded;
    ULONG PollTimerActive;
    ULONG ServiceTicks;
    ULONG StreamsLost;      /* from version 3 on */
    ULONG StreamsRestarted;
} ISP_TELEMETRY_V3;

/* ----------------------------------------------------- Minimal Output Helpers */

static void out_str(const char *s)
{
    DWORD n = 0, len = 0;
    while (s[len]) len++;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, len, &n, NULL);
}

static void out_wstr(const wchar_t *ws)
{
    char buf[512];
    int i = 0;
    while (ws && ws[i] && i < 510) {
        buf[i] = (ws[i] >= 0x20 && ws[i] < 0x7f) ? (char)ws[i] : '?';
        i++;
    }
    buf[i] = 0;
    out_str(buf);
}

static void out_u64(uint64_t v)
{
    char buf[32], rev[32];
    int i = 0;
    do { buf[i++] = (char)('0' + (v % 10ULL)); v /= 10ULL; } while (v);
    for (int j = 0; j < i; ++j) rev[j] = buf[i - 1 - j];
    rev[i] = 0;
    out_str(rev);
}

static void out_hex(uint64_t v, int min_digits)
{
    static const char hex[] = "0123456789abcdef";
    char buf[24], rev[24];
    int i = 0;
    do { buf[i++] = hex[v & 0xfULL]; v >>= 4; } while (v || i < min_digits);
    for (int j = 0; j < i; ++j) rev[j] = buf[i - 1 - j];
    rev[i] = 0;
    out_str(rev);
}

static void mem_zero(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (size_t i = 0; i < n; ++i) b[i] = 0;
}

static int guid_eq(const GUID *a, const GUID *b)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int i = 0; i < 16; ++i)
        if (pa[i] != pb[i]) return 0;
    return 1;
}

static int wstr_contains(const wchar_t *hay, const wchar_t *needle)
{
    if (!hay || !needle) return 0;
    for (const wchar_t *p = hay; *p; ++p) {
        const wchar_t *a = p, *b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (*b == 0) return 1;
    }
    return 0;
}

/* ----------------------------------------------------- Root PDO Installer */

typedef HDEVINFO (WINAPI *PFN_SetupDiCreateDeviceInfoList)(const GUID *, HWND);
typedef BOOL (WINAPI *PFN_SetupDiCreateDeviceInfoW)(HDEVINFO, PCWSTR, const GUID *, PCWSTR, HWND, DWORD, PSP_DEVINFO_DATA);
typedef BOOL (WINAPI *PFN_SetupDiSetDeviceRegistryPropertyW)(HDEVINFO, PSP_DEVINFO_DATA, DWORD, const BYTE *, DWORD);
typedef BOOL (WINAPI *PFN_SetupDiCallClassInstaller)(DI_FUNCTION, HDEVINFO, PSP_DEVINFO_DATA);
typedef BOOL (WINAPI *PFN_SetupDiDestroyDeviceInfoList)(HDEVINFO);
typedef HDEVINFO (WINAPI *PFN_SetupDiGetClassDevsW)(const GUID *, PCWSTR, HWND, DWORD);
typedef BOOL (WINAPI *PFN_SetupDiEnumDeviceInterfaces)(HDEVINFO, PSP_DEVINFO_DATA, const GUID *, DWORD, PSP_DEVICE_INTERFACE_DATA);
typedef BOOL (WINAPI *PFN_SetupDiGetDeviceInterfaceDetailW)(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_W, DWORD, PDWORD, PSP_DEVINFO_DATA);
typedef BOOL (WINAPI *PFN_UpdateDriverForPlugAndPlayDevicesW)(HWND, LPCWSTR, LPCWSTR, DWORD, PBOOL);

static int install_root_pdo(const wchar_t *infPath)
{
    HMODULE hSetup = LoadLibraryA("setupapi.dll");
    HMODULE hNewdev = LoadLibraryA("newdev.dll");
    if (!hSetup || !hNewdev) {
        out_str("ERR: failed to load setupapi.dll/newdev.dll\r\n");
        return 1;
    }

    PFN_SetupDiCreateDeviceInfoList pCreateList = (PFN_SetupDiCreateDeviceInfoList)GetProcAddress(hSetup, "SetupDiCreateDeviceInfoList");
    PFN_SetupDiCreateDeviceInfoW pCreateInfo = (PFN_SetupDiCreateDeviceInfoW)GetProcAddress(hSetup, "SetupDiCreateDeviceInfoW");
    PFN_SetupDiSetDeviceRegistryPropertyW pSetProp = (PFN_SetupDiSetDeviceRegistryPropertyW)GetProcAddress(hSetup, "SetupDiSetDeviceRegistryPropertyW");
    PFN_SetupDiCallClassInstaller pCallInst = (PFN_SetupDiCallClassInstaller)GetProcAddress(hSetup, "SetupDiCallClassInstaller");
    PFN_SetupDiDestroyDeviceInfoList pDestroy = (PFN_SetupDiDestroyDeviceInfoList)GetProcAddress(hSetup, "SetupDiDestroyDeviceInfoList");
    PFN_UpdateDriverForPlugAndPlayDevicesW pUpdate = (PFN_UpdateDriverForPlugAndPlayDevicesW)GetProcAddress(hNewdev, "UpdateDriverForPlugAndPlayDevicesW");

    HDEVINFO hDevInfo = pCreateList(&kDevClassCamera, NULL);
    if (hDevInfo == INVALID_HANDLE_VALUE) {
        out_str("ERR: SetupDiCreateDeviceInfoList failed err="); out_u64(GetLastError()); out_str("\r\n");
        return 2;
    }

    SP_DEVINFO_DATA devData;
    mem_zero(&devData, sizeof(devData));
    devData.cbSize = sizeof(devData);

    if (!pCreateInfo(hDevInfo, L"Camera", &kDevClassCamera, L"Apple FaceTime Camera",
                     NULL, DICD_GENERATE_ID, &devData)) {
        out_str("ERR: SetupDiCreateDeviceInfoW failed err="); out_u64(GetLastError()); out_str("\r\n");
        pDestroy(hDevInfo);
        return 3;
    }

    static const wchar_t kHwId[] = L"ROOT\\AURORA_ISP\0";
    if (!pSetProp(hDevInfo, &devData, SPDRP_HARDWAREID,
                  (const BYTE *)kHwId, sizeof(kHwId))) {
        out_str("ERR: SetupDiSetDeviceRegistryPropertyW failed err="); out_u64(GetLastError()); out_str("\r\n");
        pDestroy(hDevInfo);
        return 4;
    }

    if (!pCallInst(DIF_REGISTERDEVICE, hDevInfo, &devData)) {
        out_str("ERR: DIF_REGISTERDEVICE failed err="); out_u64(GetLastError()); out_str("\r\n");
        pDestroy(hDevInfo);
        return 5;
    }

    out_str("Registered ROOT\\AURORA_ISP PDO; installing driver: "); out_wstr(infPath); out_str("\r\n");
    BOOL reboot = FALSE;
    BOOL ok = pUpdate(NULL, L"ROOT\\AURORA_ISP", infPath, 1 /* INSTALLFLAG_FORCE */, &reboot);
    DWORD err = ok ? 0 : GetLastError();
    pDestroy(hDevInfo);

    out_str("UpdateDriverForPlugAndPlayDevices: ok="); out_u64(ok ? 1 : 0);
    out_str(" err="); out_u64(err);
    out_str(" reboot="); out_u64(reboot ? 1 : 0);
    out_str("\r\n");
    return ok ? 0 : 6;
}

/* ----------------------------------------------------- KS Telemetry Reader */

static void print_telemetry(const ISP_TELEMETRY_V3 *t)
{
    static const char *const kPhases[18] = {
        "unstarted", "resources-mapped", "dart-adopted", "firmware-mapping-verified",
        "power-domains-up", "coproc-reset", "firmware-alive", "surfaces-mapped",
        "stage2-complete", "channels-resolved", "command-channel-live", "sensor-identified",
        "config-selected", "capture-configured", "buffers-submitted", "streaming",
        "first-buffer-returned", "first-frame-rendered"
    };
    const char *pname = (t->Phase < 18u) ? kPhases[t->Phase] : "unknown";
    out_str("ISP_TELEMETRY: phase="); out_u64(t->Phase);
    out_str(" ("); out_str(pname); out_str(")");
    out_str(" fail=0x"); out_hex((uint32_t)t->FailureStatus, 8);
    out_str(" magic=0x"); out_hex(t->Stage1Magic, 8);
    out_str(" chans="); out_u64(t->ChannelCount);
    out_str(" extra=0x"); out_hex(t->ExtraHeapSize, 1);
    out_str("\r\n");

    out_str("  SENSOR: ver=0x"); out_hex(t->SensorVersion, 4);
    out_str(" presets="); out_u64(t->PresetCount);
    out_str(" ts_hz="); out_u64(t->TimestampFrequency);
    out_str(" calib="); out_u64(t->CalibrationLoaded);
    out_str(" iova0=0x"); out_hex(t->InheritedIova0Physical, 11);
    out_str("\r\n");

    out_str("  STREAM: sub="); out_u64(t->BuffersSubmitted);
    out_str(" ret="); out_u64(t->BuffersReturned);
    out_str(" ren="); out_u64(t->FramesRendered);
    out_str(" deliv="); out_u64(t->FramesDelivered);
    out_str(" drop="); out_u64(t->FramesDropped);
    out_str(" unmatch="); out_u64(t->ReturnsUnmatched);
    out_str(" subfail="); out_u64(t->SubmitFailures);
    out_str(" cmdto="); out_u64(t->CommandTimeouts);
    out_str(" short="); out_u64(t->ShortKsBuffers);
    out_str(" starved="); out_u64(t->ClientStarved);
    out_str(" ticks="); out_u64(t->ServiceTicks);
    if (t->Version >= 3u) {
        out_str(" lost="); out_u64(t->StreamsLost);
        out_str(" restarted="); out_u64(t->StreamsRestarted);
    }
    out_str("\r\n");

    out_str("  LUMA: valid="); out_u64(t->LumaValid);
    out_str(" mean="); out_u64(t->LumaMean);
    out_str(" min="); out_u64(t->LumaMin);
    out_str(" max="); out_u64(t->LumaMax);
    out_str(" bes="); out_u64(t->BesWidth); out_str("x"); out_u64(t->BesHeight);
    out_str("\r\n");
}

static int query_isp_telemetry(int dump_log)
{
    HMODULE hSetup = LoadLibraryA("setupapi.dll");
    if (!hSetup) return 0;

    PFN_SetupDiGetClassDevsW pGetClass = (PFN_SetupDiGetClassDevsW)GetProcAddress(hSetup, "SetupDiGetClassDevsW");
    PFN_SetupDiEnumDeviceInterfaces pEnum = (PFN_SetupDiEnumDeviceInterfaces)GetProcAddress(hSetup, "SetupDiEnumDeviceInterfaces");
    PFN_SetupDiGetDeviceInterfaceDetailW pDetail = (PFN_SetupDiGetDeviceInterfaceDetailW)GetProcAddress(hSetup, "SetupDiGetDeviceInterfaceDetailW");
    PFN_SetupDiDestroyDeviceInfoList pDestroy = (PFN_SetupDiDestroyDeviceInfoList)GetProcAddress(hSetup, "SetupDiDestroyDeviceInfoList");

    HDEVINFO hDev = pGetClass(&kCatVideoCamera, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hDev == INVALID_HANDLE_VALUE)
        return 0;

    int found = 0;
    for (DWORD idx = 0; idx < 16u; ++idx) {
        SP_DEVICE_INTERFACE_DATA ifData;
        mem_zero(&ifData, sizeof(ifData));
        ifData.cbSize = sizeof(ifData);
        if (!pEnum(hDev, NULL, &kCatVideoCamera, idx, &ifData))
            break;

        uint8_t detBuf[1024];
        mem_zero(detBuf, sizeof(detBuf));
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W det = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)detBuf;
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!pDetail(hDev, &ifData, det, sizeof(detBuf), NULL, NULL))
            continue;

        out_str("KS_CAMERA["); out_u64(idx); out_str("]: "); out_wstr(det->DevicePath); out_str("\r\n");

        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            out_str("  open failed err="); out_u64(GetLastError()); out_str("\r\n");
            continue;
        }

        ISP_KSPROPERTY prop;
        prop.Set = kPropSetTelemetry;
        prop.Id = 0u;
        prop.Flags = ISP_KSPROPERTY_TYPE_GET;
        ISP_TELEMETRY_V3 tel;
        mem_zero(&tel, sizeof(tel));
        DWORD br = 0;
        if (DeviceIoControl(h, ISP_IOCTL_KS_PROPERTY, &prop, sizeof(prop),
                            &tel, sizeof(tel), &br, NULL) &&
            br >= (DWORD)((uint8_t *)&tel.StreamsLost - (uint8_t *)&tel)) {
            found = 1;
            print_telemetry(&tel);

            if (dump_log) {
                prop.Id = 1u;
                char *logBuf = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 32768u);
                if (logBuf) {
                    br = 0;
                    if (DeviceIoControl(h, ISP_IOCTL_KS_PROPERTY, &prop, sizeof(prop),
                                        logBuf, 32767u, &br, NULL) && br > 0u) {
                        logBuf[br] = 0;
                        out_str("=== ISP FW LOG ("); out_u64(br); out_str("B) ===\r\n");
                        out_str(logBuf);
                        out_str("\r\n");
                    }
                    HeapFree(GetProcessHeap(), 0, logBuf);
                }
            }
        }
        CloseHandle(h);
    }

    pDestroy(hDev);
    return found;
}

/* ----------------------------------------------------- Media Foundation Capture */

typedef HRESULT (WINAPI *PFN_CoInitializeEx)(LPVOID, DWORD);
typedef void (WINAPI *PFN_CoUninitialize)(void);
typedef void (WINAPI *PFN_CoTaskMemFree)(LPVOID);
typedef HRESULT (WINAPI *PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT (WINAPI *PFN_MFShutdown)(void);
typedef HRESULT (WINAPI *PFN_MFCreateAttributes)(IMFAttributes **, UINT32);
typedef HRESULT (WINAPI *PFN_MFEnumDeviceSources)(IMFAttributes *, IMFActivate ***, UINT32 *);
typedef HRESULT (WINAPI *PFN_MFCreateSourceReaderFromMediaSource)(IMFMediaSource *, IMFAttributes *, IMFSourceReader **);

/*
 * Reads numFrames from the camera whose name contains `camera`.  With `rival`,
 * the other camera is tried after half of them, and must not deliver a frame.
 */
static uint32_t g_wantFps = 30u;      /* the rate run_mf_capture() picks */
static uint32_t g_fpsX10;             /* and what it measured */

static int run_mf_capture(const WCHAR *camera, uint32_t numFrames, const char *savePath,
                          uint32_t wantW, uint32_t wantH, const WCHAR *rival)
{
    int rivalRan = 0;

    HMODULE hOle = LoadLibraryA("ole32.dll");
    HMODULE hMfPlat = LoadLibraryA("mfplat.dll");
    HMODULE hMf = LoadLibraryA("mf.dll");
    HMODULE hMfRw = LoadLibraryA("mfreadwrite.dll");
    if (!hOle || !hMfPlat || !hMf || !hMfRw) {
        out_str("ERR: failed to load Media Foundation DLLs\r\n");
        return 1;
    }

    PFN_CoInitializeEx pCoInit = (PFN_CoInitializeEx)GetProcAddress(hOle, "CoInitializeEx");
    PFN_CoUninitialize pCoUninit = (PFN_CoUninitialize)GetProcAddress(hOle, "CoUninitialize");
    PFN_CoTaskMemFree pCoFree = (PFN_CoTaskMemFree)GetProcAddress(hOle, "CoTaskMemFree");
    PFN_MFStartup pMfStartup = (PFN_MFStartup)GetProcAddress(hMfPlat, "MFStartup");
    PFN_MFShutdown pMfShutdown = (PFN_MFShutdown)GetProcAddress(hMfPlat, "MFShutdown");
    PFN_MFCreateAttributes pCreateAttr = (PFN_MFCreateAttributes)GetProcAddress(hMfPlat, "MFCreateAttributes");
    PFN_MFEnumDeviceSources pEnumSrc = (PFN_MFEnumDeviceSources)GetProcAddress(hMf, "MFEnumDeviceSources");
    PFN_MFCreateSourceReaderFromMediaSource pCreateReader =
        (PFN_MFCreateSourceReaderFromMediaSource)GetProcAddress(hMfRw, "MFCreateSourceReaderFromMediaSource");

    (void)pCoInit(NULL, COINIT_MULTITHREADED);
    HRESULT hr = pMfStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        out_str("ERR: MFStartup failed hr=0x"); out_hex((uint32_t)hr, 8); out_str("\r\n");
        pCoUninit();
        return 2;
    }

    IMFAttributes *attr = NULL;
    hr = pCreateAttr(&attr, 1);
    if (FAILED(hr)) {
        out_str("ERR: MFCreateAttributes failed\r\n");
        pMfShutdown(); pCoUninit();
        return 3;
    }
    IMFAttributes_SetGUID(attr, &kMF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                          &kMF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate **devs = NULL;
    UINT32 count = 0;
    hr = pEnumSrc(attr, &devs, &count);
    IMFAttributes_Release(attr);
    if (FAILED(hr) || count == 0u) {
        out_str("ERR: MFEnumDeviceSources hr=0x"); out_hex((uint32_t)hr, 8);
        out_str(" count="); out_u64(count); out_str("\r\n");
        pMfShutdown(); pCoUninit();
        return 4;
    }

    out_str("MF_CAMERAS: count="); out_u64(count); out_str("\r\n");
    UINT32 pick = count;
    for (UINT32 i = 0; i < count; ++i) {
        WCHAR *name = NULL;
        UINT32 cch = 0;
        if (SUCCEEDED(IMFActivate_GetAllocatedString(devs[i], &kMF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &cch))) {
            out_str("  ["); out_u64(i); out_str("] "); out_wstr(name); out_str("\r\n");
            if (wstr_contains(name, camera))
                pick = i;
            pCoFree(name);
        }
    }

    IMFMediaSource *src = NULL;
    hr = pick < count
             ? IMFActivate_ActivateObject(devs[pick], &kIID_IMFMediaSource, (void **)&src)
             : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    for (UINT32 i = 0; i < count; ++i) IMFActivate_Release(devs[i]);
    pCoFree(devs);
    if (FAILED(hr) || !src) {
        out_str("ERR: ActivateObject failed hr=0x"); out_hex((uint32_t)hr, 8); out_str("\r\n");
        pMfShutdown(); pCoUninit();
        return 5;
    }

    IMFSourceReader *reader = NULL;
    hr = pCreateReader(src, NULL, &reader);
    if (FAILED(hr) || !reader) {
        out_str("ERR: MFCreateSourceReaderFromMediaSource failed hr=0x"); out_hex((uint32_t)hr, 8); out_str("\r\n");
        IMFMediaSource_Shutdown(src);
        IMFMediaSource_Release(src);
        pMfShutdown(); pCoUninit();
        return 6;
    }

    /* Enumerate native NV12 formats and select wantW x wantH */
    UINT32 selW = 0, selH = 0;
    for (DWORD mi = 0; mi < 32u; ++mi) {
        IMFMediaType *mt = NULL;
        hr = IMFSourceReader_GetNativeMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, mi, &mt);
        if (FAILED(hr) || !mt) break;
        GUID maj, sub;
        UINT64 fs = 0, fr = 0;
        uint32_t fps;
        mem_zero(&maj, sizeof(maj)); mem_zero(&sub, sizeof(sub));
        IMFMediaType_GetGUID(mt, &kMF_MT_MAJOR_TYPE, &maj);
        IMFMediaType_GetGUID(mt, &kMF_MT_SUBTYPE, &sub);
        IMFMediaType_GetUINT64(mt, &kMF_MT_FRAME_SIZE, &fs);
        IMFMediaType_GetUINT64(mt, &kMF_MT_FRAME_RATE, &fr);
        fps = (uint32_t)fr ? (uint32_t)(((fr >> 32) + (uint32_t)fr / 2u) / (uint32_t)fr) : 0u;
        UINT32 w = (UINT32)(fs >> 32), h = (UINT32)(fs & 0xffffffffu);
        out_str("  NATIVE_FMT["); out_u64(mi); out_str("]: "); out_u64(w); out_str("x"); out_u64(h);
        out_str(guid_eq(&sub, &kMFVideoFormat_NV12) ? " NV12 " : " other ");
        out_u64(fps); out_str(" fps");
        out_str("\r\n");
        if (guid_eq(&maj, &kMFMediaType_Video) && guid_eq(&sub, &kMFVideoFormat_NV12) &&
            w == wantW && h == wantH && fps == g_wantFps && selW == 0u) {
            hr = IMFSourceReader_SetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt);
            if (SUCCEEDED(hr)) {
                selW = w; selH = h;
                out_str("  SELECTED: "); out_u64(selW); out_str("x"); out_u64(selH); out_str(" NV12\r\n");
            }
        }
        IMFMediaType_Release(mt);
    }

    /* Capture loop */
    uint32_t got = 0;
    uint32_t nonBlank = 0;
    LONGLONG firstTs = 0, lastTs = 0;
    LARGE_INTEGER freq, tStart, tEnd;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&tStart);

    for (uint32_t attempt = 0; attempt < numFrames + 60u && got < numFrames; ++attempt) {
        if (rival && got == numFrames / 2u) {
            out_str("  --- the other camera, which must be refused ---\r\n");
            rivalRan = run_mf_capture(rival, 1u, NULL, 1920u, 1440u, NULL) == 0;
            out_str(rivalRan ? "ERR: both cameras delivered\r\n" : "  --- refused ---\r\n");
            rival = NULL;
        }
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = NULL;
        hr = IMFSourceReader_ReadSample(reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                        0, &streamIdx, &flags, &ts, &sample);
        if (attempt < 3u) {
            out_str("  READ["); out_u64(attempt); out_str("]: hr=0x"); out_hex((uint32_t)hr, 8);
            out_str(" flags=0x"); out_hex(flags, 8);
            out_str(" sample="); out_u64(sample ? 1 : 0); out_str("\r\n");
        }
        if (FAILED(hr)) {
            out_str("ERR: ReadSample failed hr=0x"); out_hex((uint32_t)hr, 8); out_str("\r\n");
            break;
        }
        if (!sample)
            continue;

        IMFMediaBuffer *buf = NULL;
        hr = IMFSample_ConvertToContiguousBuffer(sample, &buf);
        if (SUCCEEDED(hr) && buf) {
            BYTE *ptr = NULL;
            DWORD maxLen = 0, curLen = 0;
            if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &ptr, &maxLen, &curLen)) && ptr && curLen > 0u) {
                got++;
                if (got == 1u) firstTs = ts;
                lastTs = ts;

                /* Compute Y-plane stats */
                uint32_t yBytes = (selW && selH) ? (selW * selH) : (curLen * 2u / 3u);
                if (yBytes > curLen) yBytes = curLen;
                uint64_t sum = 0;
                uint8_t mn = 255u, mx = 0u;
                for (uint32_t k = 0; k < yBytes; k += 4u) {
                    uint8_t v = ptr[k];
                    sum += v;
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
                uint32_t mean = (uint32_t)(sum / ((yBytes + 3u) / 4u));
                if (mx > mn && mean > 0u)
                    nonBlank++;

                if (got == 1u || got == 10u || got == 20u || got == numFrames) {
                    out_str("  FRAME["); out_u64(got); out_str("]: bytes="); out_u64(curLen);
                    out_str(" y_mean="); out_u64(mean);
                    out_str(" y_min="); out_u64(mn);
                    out_str(" y_max="); out_u64(mx);
                    out_str(" ts_ms="); out_u64((uint64_t)(ts / 10000LL));
                    out_str("\r\n");
                }

                if (got == numFrames && savePath && savePath[0]) {
                    HANDLE hf = CreateFileA(savePath, GENERIC_WRITE, 0, NULL,
                                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                    if (hf != INVALID_HANDLE_VALUE) {
                        DWORD wr = 0;
                        WriteFile(hf, ptr, curLen, &wr, NULL);
                        CloseHandle(hf);
                        out_str("  SAVED "); out_str(savePath);
                        out_str(" ("); out_u64(wr); out_str(" bytes)\r\n");
                    }
                }
                IMFMediaBuffer_Unlock(buf);
            }
            IMFMediaBuffer_Release(buf);
        }
        IMFSample_Release(sample);
    }

    QueryPerformanceCounter(&tEnd);
    uint64_t elapsedMs = (uint64_t)((tEnd.QuadPart - tStart.QuadPart) * 1000LL / freq.QuadPart);
    out_str("CAPTURE_SUMMARY: got="); out_u64(got); out_str("/"); out_u64(numFrames);
    out_str(" non_blank="); out_u64(nonBlank);
    out_str(" elapsed_ms="); out_u64(elapsedMs);
    if (elapsedMs > 0u && got > 1u) {
        out_str(" fps_x10="); out_u64((uint64_t)got * 10000ULL / elapsedMs);
    }
    /* Without the time the stream took to start. */
    g_fpsX10 = lastTs > firstTs
                   ? (uint32_t)((uint64_t)(got - 1u) * 100000000ULL / (uint64_t)(lastTs - firstTs))
                   : 0u;
    out_str(" stream_fps_x10="); out_u64(g_fpsX10);
    out_str("\r\n");

    IMFSourceReader_Release(reader);
    IMFMediaSource_Shutdown(src);
    IMFMediaSource_Release(src);
    pMfShutdown();
    pCoUninit();

    return (got == numFrames && nonBlank > 0u && !rivalRan) ? 0 : 10;
}

/* The 60 fps modes, and 30 fps before and after them.  In a dark room exposure
 * lowers the rate, so a slow stream is not a failure of the mode by itself. */
static int run_60fps(const char *dir)
{
    static const WCHAR kMain[] = L"Apple FaceTime";
    static const struct { uint32_t w, h, fps; const char *file; } kRun[] = {
        {1920u, 1080u, 30u, "\\cam-1080p30.nv12"},
        {1920u, 1080u, 60u, "\\cam-1080p60.nv12"},
        {1280u, 720u, 60u, "\\cam-720p60.nv12"},
        {640u, 480u, 60u, "\\cam-480p60.nv12"},
        {1920u, 1080u, 30u, "\\cam-1080p30-after.nv12"},
    };
    char file[300];
    int n = 0, i, slow = 0;

    for (; dir[n] && n < 259; ++n) file[n] = dir[n];
    for (uint32_t r = 0; r < sizeof(kRun) / sizeof(kRun[0]); ++r) {
        for (i = 0; (file[n + i] = kRun[r].file[i]) != 0; ++i) { }
        out_str("=== "); out_u64(kRun[r].w); out_str("x"); out_u64(kRun[r].h);
        out_str(" at "); out_u64(kRun[r].fps); out_str(" fps ===\r\n");
        g_wantFps = kRun[r].fps;
        if (run_mf_capture(kMain, kRun[r].fps * 4u, file, kRun[r].w, kRun[r].h, NULL) != 0) {
            out_str("FAIL: no picture in this mode\r\n");
            return (int)r + 1;
        }
        if (g_fpsX10 < kRun[r].fps * 9u) {
            out_str("SLOW: below 90 % of the rate; repeat it in bright light\r\n");
            slow = 1;
        }
    }
    out_str(slow ? "PASS with SLOW modes\r\n" : "PASS: 30 and 60 fps\r\n");
    return slow ? 100 : 0;
}

static int run_desk_view(const char *dir)
{
    static const WCHAR kMain[] = L"Apple FaceTime", kDesk[] = L"Apple Desk View";
    char mainFile[300], deskFile[300];
    int n = 0, i, rc;

    for (; dir[n] && n < 259; ++n) mainFile[n] = deskFile[n] = dir[n];
    for (i = 0; (mainFile[n + i] = "\\main-1280x720.nv12"[i]) != 0; ++i) { }
    for (i = 0; (deskFile[n + i] = "\\desk-1920x1440.nv12"[i]) != 0; ++i) { }

    out_str("=== DESK VIEW 1/5: main camera ===\r\n");
    rc = run_mf_capture(kMain, 30u, mainFile, 1280u, 720u, NULL);
    if (rc != 0) return 1;
    out_str("=== DESK VIEW 2/5: Desk View camera ===\r\n");
    rc = run_mf_capture(kDesk, 30u, deskFile, 1920u, 1440u, NULL);
    if (rc != 0) return 2;
    out_str("=== DESK VIEW 3/5: main camera again ===\r\n");
    rc = run_mf_capture(kMain, 30u, NULL, 1280u, 720u, NULL);
    if (rc != 0) return 3;
    out_str("=== DESK VIEW 4/5: Desk View while the main camera runs ===\r\n");
    rc = run_mf_capture(kMain, 30u, NULL, 1280u, 720u, kDesk);
    if (rc != 0) return 4;
    out_str("=== DESK VIEW 5/5: Desk View camera again ===\r\n");
    rc = run_mf_capture(kDesk, 15u, NULL, 1920u, 1440u, NULL);
    return rc != 0 ? 5 : 0;
}

/* ----------------------------------------------------- Entry Point */

static int streq(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

void mainCRTStartup(void)
{
    const char *cmd = GetCommandLineA();
    /* Parse simple args: [--install-root <path>] | [--telemetry-only] | [--desk-view [dir]] */
    char arg1[260], arg2[260];
    arg1[0] = 0; arg2[0] = 0;

    if (cmd) {
        const char *p = cmd;
        /* Skip argv[0] */
        if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p == '"') p++; }
        else { while (*p && *p != ' ' && *p != '\t') p++; }
        while (*p == ' ' || *p == '\t') p++;
        int i = 0;
        while (*p && *p != ' ' && *p != '\t' && i < 258) arg1[i++] = *p++;
        arg1[i] = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '"') p++;
        i = 0;
        while (*p && *p != '"' && *p != ' ' && *p != '\t' && i < 258) arg2[i++] = *p++;
        arg2[i] = 0;
    }

    if (streq(arg1, "--install-root") && arg2[0]) {
        wchar_t wpath[260];
        int i = 0;
        for (; arg2[i] && i < 258; ++i) wpath[i] = (wchar_t)(uint8_t)arg2[i];
        wpath[i] = 0;
        ExitProcess((UINT)install_root_pdo(wpath));
    }

    out_str("=== STEP 1: Query AppleIsp KS Telemetry ===\r\n");
    int found = query_isp_telemetry(1);
    if (!found) {
        out_str("ERR: AppleIsp KSCATEGORY_VIDEO_CAMERA device not found\r\n");
        ExitProcess(1);
    }

    if (streq(arg1, "--telemetry-only"))
        ExitProcess(0);

    if (streq(arg1, "--60fps")) {
        int bad = run_60fps(arg2[0] ? arg2 : "C:\\Temp");
        ExitProcess((UINT)bad);
    }

    if (streq(arg1, "--desk-view")) {
        int bad = run_desk_view(arg2[0] ? arg2 : "C:\\Temp");
        query_isp_telemetry(1);
        out_str(bad ? "FAIL: Desk View\r\n" : "PASS: Desk View and main camera\r\n");
        ExitProcess((UINT)bad);
    }

    out_str("=== STEP 2: Media Foundation Capture (1280x720 NV12, 30 frames) ===\r\n");
    int rc = run_mf_capture(L"Apple FaceTime", 30u, "C:\\Temp\\j813_camera_1280x720.nv12", 1280u, 720u, NULL);
    if (rc != 0) {
        out_str("=== POST-FAIL TELEMETRY ===\r\n");
        query_isp_telemetry(1);
        ExitProcess((UINT)(10 + rc));
    }

    out_str("=== STEP 3: 2nd Start/Stop Cycle (1280x720 NV12, 5 frames) ===\r\n");
    rc = run_mf_capture(L"Apple FaceTime", 5u, NULL, 1280u, 720u, NULL);
    if (rc != 0) {
        query_isp_telemetry(1);
        ExitProcess((UINT)(30 + rc));
    }

    out_str("=== STEP 4: Final AppleIsp KS Telemetry ===\r\n");
    query_isp_telemetry(0);
    out_str("PASS: Apple J813 ISP17a + IMX958 Camera E2E verified (35/35 frames, 2 cycles)\r\n");
    ExitProcess(0);
}
