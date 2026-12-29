/* SPDX-License-Identifier: MIT */
/* J813 unified VidPN target shape: VIDPN-SHAPE-FAILURES.md.
 * Actual bodies (vidpn-shape.inc, extracted by vidpn-shape-run.py from common/display/AppleDisplay.c):
 * the explicit signal fill, the J813 DMM block (its predicate, the sample fill and the
 * AppleDisplayFillDmmSignalInfo macro), the signal compare, the source and target add and rebuild checks with
 * their census helpers, the cofunc enumeration (inner), the pinned-mode check, RecommendMonitorModes (inner) with
 * its census, and AppleDisplayLibraryGetVSyncFrequency (what DescribeAllocation reports). Real cores:
 * AppleDisplayModeCore.c, AppleDisplayEdidCore.c, AppleDisplayDirectDmmCore.c.
 * Modeled: dxgkrnl/DMM (mode sets, VidPN, topology, the target-add rule per driver kind as observed on hardware,
 * monitor.sys's mode from the EDID DTD), the registry diag writes, the fast mutex, the J813 owner (active).
 * Usage: workflow CASES_DIR EDID_BIN all|embedded|opposite */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define _In_
#define _In_z_
#define _Out_
#define _Inout_
#define _In_reads_bytes_(n)
#define _Inout_updates_bytes_(n)
typedef int32_t NTSTATUS; typedef int32_t LONG; typedef uint32_t ULONG; typedef uint32_t UINT; typedef uint8_t UINT8;
typedef uint64_t ULONGLONG; typedef uint8_t BOOLEAN; typedef void VOID; typedef void *PVOID; typedef PVOID HANDLE;
typedef size_t SIZE_T; typedef const wchar_t *PCWSTR; typedef uint32_t D3DDDI_VIDEO_PRESENT_SOURCE_ID;
typedef uint32_t D3DDDI_VIDEO_PRESENT_TARGET_ID; typedef int KIRQL;
#include "AppleDisplayDirectCore.h"
#include "AppleDisplayModeCore.h"
#include "AppleDisplayEdidCore.h"
#include "AppleDisplayPresentCore.h"
#include "AppleDisplayModeSetCensus.h"
#include "AppleDisplayRuntimeTelemetry.h"
#include "agxw_unified_admission.h" /* agxw_unified_cadence_matches: the flip start's cadence check (059647b) */

#define TRUE 1
#define FALSE 0
#define PASSIVE_LEVEL 0
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define C_ASSERT(e) _Static_assert(e, #e)
#define RtlZeroMemory(p, n) memset((void *)(p), 0, (n))
#define UNREFERENCED_PARAMETER(p) ((void)(p))
/* ntstatus.h, Windows SDK 26100.6584 */
#define STATUS_SUCCESS ((NTSTATUS)0x00000000)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000D)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BB)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3)
#define STATUS_NO_MEMORY ((NTSTATUS)0xC0000017)
#define STATUS_GRAPHICS_INVALID_FREQUENCY ((NTSTATUS)0xC01E030A)
#define STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET ((NTSTATUS)0xC01E0314)
#define STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ((NTSTATUS)0x401E034C)
#define STATUS_GRAPHICS_DATASET_IS_EMPTY ((NTSTATUS)0x401E034B)
#define STATUS_GRAPHICS_INVALID_VIDPN ((NTSTATUS)0xC01E0303)
#define STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE ((NTSTATUS)0xC01E0304)
#define STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET ((NTSTATUS)0xC01E0305)
#define STATUS_GRAPHICS_INVALID_VIDPN_SOURCEMODESET ((NTSTATUS)0xC01E0308)
#define STATUS_GRAPHICS_INVALID_VIDPN_TARGETMODESET ((NTSTATUS)0xC01E0309)
#define STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE ((NTSTATUS)0xC01E0310)
#define STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE ((NTSTATUS)0xC01E0311)
#define STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED ((NTSTATUS)0xC01E0348)
#define STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED ((NTSTATUS)0xC01E0306)

/* d3dkmdt.h / d3dukmdt.h / dispmprt.h (WDK 26100.6584): the fields the extracted bodies use, same names. */
#define D3DKMDT_DIMENSION_NOTSPECIFIED (UINT)(~1)
#define D3DKMDT_FREQUENCY_NOTSPECIFIED (UINT)(~1)
enum { D3DKMDT_VSS_OTHER = 255 };
enum { D3DDDI_VSSLO_UNINITIALIZED = 0, D3DDDI_VSSLO_PROGRESSIVE = 1 };
typedef enum { D3DKMDT_MP_UNINITIALIZED = 0, D3DKMDT_MP_PREFERRED = 1, D3DKMDT_MP_NOTPREFERRED = 2 } D3DKMDT_MODE_PREFERENCE;
typedef enum { D3DKMDT_MCO_UNINITIALIZED = 0, D3DKMDT_MCO_MONITORDESCRIPTOR = 2, D3DKMDT_MCO_DRIVER = 5 }
    D3DKMDT_MONITOR_CAPABILITIES_ORIGIN;
typedef enum { D3DKMDT_CB_UNINITIALIZED = 0, D3DKMDT_CB_INTENSITY = 1, D3DKMDT_CB_SRGB = 2, D3DKMDT_CB_SCRGB = 3 }
    D3DKMDT_COLOR_BASIS;
typedef enum { D3DKMDT_RMT_UNINITIALIZED = 0, D3DKMDT_RMT_GRAPHICS = 1 } D3DKMDT_VIDPN_SOURCE_MODE_TYPE;
typedef enum { D3DKMDT_PVAM_UNINITIALIZED = 0, D3DKMDT_PVAM_DIRECT = 1 } D3DKMDT_PIXEL_VALUE_ACCESS_MODE;
typedef enum { D3DDDIFMT_A8R8G8B8 = 21, D3DDDIFMT_X8R8G8B8 = 22,
               D3DDDIFMT_A8B8G8R8 = 32, D3DDDIFMT_A2R10G10B10 = 35 } D3DDDIFORMAT;
typedef enum { D3DKMDT_VPPS_UNINITIALIZED = 0, D3DKMDT_VPPS_IDENTITY = 1, D3DKMDT_VPPS_CENTERED = 2,
               D3DKMDT_VPPS_STRETCHED = 3, D3DKMDT_VPPS_ASPECTRATIOCENTEREDMAX = 4,
               D3DKMDT_VPPS_UNPINNED = 254, D3DKMDT_VPPS_NOTSPECIFIED = 255 }
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING;
typedef enum { D3DKMDT_VPPR_UNINITIALIZED = 0, D3DKMDT_VPPR_IDENTITY = 1, D3DKMDT_VPPR_ROTATE90 = 2,
               D3DKMDT_VPPR_ROTATE180 = 3, D3DKMDT_VPPR_ROTATE270 = 4, D3DKMDT_VPPR_UNPINNED = 254,
               D3DKMDT_VPPR_NOTSPECIFIED = 255 } D3DKMDT_VIDPN_PRESENT_PATH_ROTATION;
typedef enum { D3DKMDT_EPT_UNINITIALIZED = 0, D3DKMDT_EPT_VIDPNSOURCE = 1, D3DKMDT_EPT_VIDPNTARGET = 2,
               D3DKMDT_EPT_SCALING = 3, D3DKMDT_EPT_ROTATION = 4, D3DKMDT_EPT_NOPIVOT = 5 }
    D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE;
enum { D3DDDI_GAMMARAMP_UNINITIALIZED = 0, D3DDDI_GAMMARAMP_DEFAULT = 1 };
typedef struct { LONG cx, cy; } D3DKMDT_2DREGION;
typedef struct { UINT Numerator, Denominator; } D3DDDI_RATIONAL;
typedef struct _D3DKMDT_VIDEO_SIGNAL_INFO {
    UINT VideoStandard;
    D3DKMDT_2DREGION TotalSize;
    D3DKMDT_2DREGION ActiveSize;
    D3DDDI_RATIONAL VSyncFreq;
    D3DDDI_RATIONAL HSyncFreq;
    SIZE_T PixelRate;
    union {
        struct { UINT ScanLineOrdering : 3; UINT VSyncFreqDivider : 6; UINT Reserved : 23; } AdditionalSignalInfo;
        UINT ScanLineOrdering;
    };
} D3DKMDT_VIDEO_SIGNAL_INFO;
typedef struct { UINT Id; D3DKMDT_VIDEO_SIGNAL_INFO VideoSignalInfo; D3DKMDT_MODE_PREFERENCE Preference; }
    D3DKMDT_VIDPN_TARGET_MODE;
typedef struct { D3DKMDT_2DREGION PrimSurfSize; D3DKMDT_2DREGION VisibleRegionSize; UINT Stride;
                 D3DDDIFORMAT PixelFormat; D3DKMDT_COLOR_BASIS ColorBasis;
                 D3DKMDT_PIXEL_VALUE_ACCESS_MODE PixelValueAccessMode; } D3DKMDT_GRAPHICS_RENDERING_FORMAT;
typedef struct { UINT Id; D3DKMDT_VIDPN_SOURCE_MODE_TYPE Type;
                 union { D3DKMDT_GRAPHICS_RENDERING_FORMAT Graphics; } Format; } D3DKMDT_VIDPN_SOURCE_MODE;
typedef struct { UINT FirstChannel, SecondChannel, ThirdChannel, FourthChannel; } D3DKMDT_COLOR_COEFF_DYNAMIC_RANGES;
typedef struct { UINT Id; D3DKMDT_VIDEO_SIGNAL_INFO VideoSignalInfo; D3DKMDT_COLOR_BASIS ColorBasis;
                 D3DKMDT_COLOR_COEFF_DYNAMIC_RANGES ColorCoeffDynamicRanges;
                 D3DKMDT_MONITOR_CAPABILITIES_ORIGIN Origin; D3DKMDT_MODE_PREFERENCE Preference; }
    D3DKMDT_MONITOR_SOURCE_MODE;
typedef struct { UINT Identity : 1; UINT Centered : 1; UINT Stretched : 1; UINT AspectRatioCenteredMax : 1;
                 UINT Custom : 1; UINT Reserved : 27; } D3DKMDT_VIDPN_PRESENT_PATH_SCALING_SUPPORT;
typedef struct { UINT Identity : 1; UINT Rotate90 : 1; UINT Rotate180 : 1; UINT Rotate270 : 1; UINT Offset0 : 1;
                 UINT Offset90 : 1; UINT Offset180 : 1; UINT Offset270 : 1; UINT Reserved : 24; }
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT;
typedef struct { D3DKMDT_VIDPN_PRESENT_PATH_SCALING Scaling;
                 D3DKMDT_VIDPN_PRESENT_PATH_SCALING_SUPPORT ScalingSupport;
                 D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;
                 D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT RotationSupport; }
    D3DKMDT_VIDPN_PRESENT_PATH_TRANSFORMATION;
typedef struct { UINT Type; } D3DKMDT_GAMMA_RAMP;
typedef struct { D3DDDI_VIDEO_PRESENT_SOURCE_ID VidPnSourceId; D3DDDI_VIDEO_PRESENT_TARGET_ID VidPnTargetId;
                 D3DKMDT_VIDPN_PRESENT_PATH_TRANSFORMATION ContentTransformation;
                 D3DKMDT_COLOR_BASIS VidPnTargetColorBasis; D3DKMDT_GAMMA_RAMP GammaRamp; }
    D3DKMDT_VIDPN_PRESENT_PATH;
typedef struct mset *D3DKMDT_HVIDPNSOURCEMODESET, *D3DKMDT_HVIDPNTARGETMODESET, *D3DKMDT_HMONITORSOURCEMODESET;
typedef struct vidpn *D3DKMDT_HVIDPN;
typedef struct vidpn *D3DKMDT_HVIDPNTOPOLOGY;
typedef struct {
    NTSTATUS (*pfnCreateNewModeInfo)(D3DKMDT_HVIDPNSOURCEMODESET, D3DKMDT_VIDPN_SOURCE_MODE **);
    NTSTATUS (*pfnAddMode)(D3DKMDT_HVIDPNSOURCEMODESET, D3DKMDT_VIDPN_SOURCE_MODE *);
    NTSTATUS (*pfnReleaseModeInfo)(D3DKMDT_HVIDPNSOURCEMODESET, const D3DKMDT_VIDPN_SOURCE_MODE *);
    NTSTATUS (*pfnAcquireFirstModeInfo)(D3DKMDT_HVIDPNSOURCEMODESET, const D3DKMDT_VIDPN_SOURCE_MODE **);
    NTSTATUS (*pfnAcquireNextModeInfo)(D3DKMDT_HVIDPNSOURCEMODESET, const D3DKMDT_VIDPN_SOURCE_MODE *,
                                       const D3DKMDT_VIDPN_SOURCE_MODE **);
    NTSTATUS (*pfnAcquirePinnedModeInfo)(D3DKMDT_HVIDPNSOURCEMODESET, const D3DKMDT_VIDPN_SOURCE_MODE **);
} DXGK_VIDPNSOURCEMODESET_INTERFACE;
typedef struct {
    NTSTATUS (*pfnCreateNewModeInfo)(D3DKMDT_HVIDPNTARGETMODESET, D3DKMDT_VIDPN_TARGET_MODE **);
    NTSTATUS (*pfnAddMode)(D3DKMDT_HVIDPNTARGETMODESET, D3DKMDT_VIDPN_TARGET_MODE *);
    NTSTATUS (*pfnReleaseModeInfo)(D3DKMDT_HVIDPNTARGETMODESET, const D3DKMDT_VIDPN_TARGET_MODE *);
    NTSTATUS (*pfnAcquireFirstModeInfo)(D3DKMDT_HVIDPNTARGETMODESET, const D3DKMDT_VIDPN_TARGET_MODE **);
    NTSTATUS (*pfnAcquireNextModeInfo)(D3DKMDT_HVIDPNTARGETMODESET, const D3DKMDT_VIDPN_TARGET_MODE *,
                                       const D3DKMDT_VIDPN_TARGET_MODE **);
    NTSTATUS (*pfnAcquirePinnedModeInfo)(D3DKMDT_HVIDPNTARGETMODESET, const D3DKMDT_VIDPN_TARGET_MODE **);
} DXGK_VIDPNTARGETMODESET_INTERFACE;
typedef struct {
    NTSTATUS (*pfnCreateNewModeInfo)(D3DKMDT_HMONITORSOURCEMODESET, D3DKMDT_MONITOR_SOURCE_MODE **);
    NTSTATUS (*pfnAddMode)(D3DKMDT_HMONITORSOURCEMODESET, D3DKMDT_MONITOR_SOURCE_MODE *);
    NTSTATUS (*pfnReleaseModeInfo)(D3DKMDT_HMONITORSOURCEMODESET, const D3DKMDT_MONITOR_SOURCE_MODE *);
    NTSTATUS (*pfnGetNumModes)(D3DKMDT_HMONITORSOURCEMODESET, SIZE_T *);
    NTSTATUS (*pfnAcquirePreferredModeInfo)(D3DKMDT_HMONITORSOURCEMODESET, const D3DKMDT_MONITOR_SOURCE_MODE **);
    NTSTATUS (*pfnAcquireFirstModeInfo)(D3DKMDT_HMONITORSOURCEMODESET, const D3DKMDT_MONITOR_SOURCE_MODE **);
    NTSTATUS (*pfnAcquireNextModeInfo)(D3DKMDT_HMONITORSOURCEMODESET, const D3DKMDT_MONITOR_SOURCE_MODE *,
                                       const D3DKMDT_MONITOR_SOURCE_MODE **);
} DXGK_MONITORSOURCEMODESET_INTERFACE;
typedef struct {
    NTSTATUS (*pfnAcquireFirstPathInfo)(D3DKMDT_HVIDPNTOPOLOGY, const D3DKMDT_VIDPN_PRESENT_PATH **);
    NTSTATUS (*pfnAcquireNextPathInfo)(D3DKMDT_HVIDPNTOPOLOGY, const D3DKMDT_VIDPN_PRESENT_PATH *,
                                       const D3DKMDT_VIDPN_PRESENT_PATH **);
    NTSTATUS (*pfnReleasePathInfo)(D3DKMDT_HVIDPNTOPOLOGY, const D3DKMDT_VIDPN_PRESENT_PATH *);
    NTSTATUS (*pfnUpdatePathSupportInfo)(D3DKMDT_HVIDPNTOPOLOGY, const D3DKMDT_VIDPN_PRESENT_PATH *);
} DXGK_VIDPNTOPOLOGY_INTERFACE;
typedef struct {
    NTSTATUS (*pfnGetTopology)(D3DKMDT_HVIDPN, D3DKMDT_HVIDPNTOPOLOGY *, const DXGK_VIDPNTOPOLOGY_INTERFACE **);
    NTSTATUS (*pfnAcquireSourceModeSet)(D3DKMDT_HVIDPN, D3DDDI_VIDEO_PRESENT_SOURCE_ID, D3DKMDT_HVIDPNSOURCEMODESET *,
                                        const DXGK_VIDPNSOURCEMODESET_INTERFACE **);
    NTSTATUS (*pfnReleaseSourceModeSet)(D3DKMDT_HVIDPN, D3DKMDT_HVIDPNSOURCEMODESET);
    NTSTATUS (*pfnCreateNewSourceModeSet)(D3DKMDT_HVIDPN, D3DDDI_VIDEO_PRESENT_SOURCE_ID,
                                          D3DKMDT_HVIDPNSOURCEMODESET *, const DXGK_VIDPNSOURCEMODESET_INTERFACE **);
    NTSTATUS (*pfnAssignSourceModeSet)(D3DKMDT_HVIDPN, D3DDDI_VIDEO_PRESENT_SOURCE_ID, D3DKMDT_HVIDPNSOURCEMODESET);
    NTSTATUS (*pfnAcquireTargetModeSet)(D3DKMDT_HVIDPN, D3DDDI_VIDEO_PRESENT_TARGET_ID, D3DKMDT_HVIDPNTARGETMODESET *,
                                        const DXGK_VIDPNTARGETMODESET_INTERFACE **);
    NTSTATUS (*pfnReleaseTargetModeSet)(D3DKMDT_HVIDPN, D3DKMDT_HVIDPNTARGETMODESET);
    NTSTATUS (*pfnCreateNewTargetModeSet)(D3DKMDT_HVIDPN, D3DDDI_VIDEO_PRESENT_TARGET_ID,
                                          D3DKMDT_HVIDPNTARGETMODESET *, const DXGK_VIDPNTARGETMODESET_INTERFACE **);
    NTSTATUS (*pfnAssignTargetModeSet)(D3DKMDT_HVIDPN, D3DDDI_VIDEO_PRESENT_TARGET_ID, D3DKMDT_HVIDPNTARGETMODESET);
} DXGK_VIDPN_INTERFACE;
#define DXGK_VIDPN_INTERFACE_VERSION_V1 1
typedef struct { D3DDDI_VIDEO_PRESENT_SOURCE_ID VidPnSourceId; D3DDDI_VIDEO_PRESENT_TARGET_ID VidPnTargetId; }
    DXGK_ENUMVIDPNCOFUNCMODALITY_PIVOT;
typedef struct { D3DKMDT_HVIDPN hConstrainingVidPn; D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE EnumPivotType;
                 DXGK_ENUMVIDPNCOFUNCMODALITY_PIVOT EnumPivot; } DXGKARG_ENUMVIDPNCOFUNCMODALITY;
typedef struct { D3DDDI_VIDEO_PRESENT_TARGET_ID VideoPresentTargetId;
                 D3DKMDT_HMONITORSOURCEMODESET hMonitorSourceModeSet;
                 const DXGK_MONITORSOURCEMODESET_INTERFACE *pMonitorSourceModeSetInterface; }
    DXGKARG_RECOMMENDMONITORMODES;
typedef struct { NTSTATUS (*DxgkCbQueryVidPnInterface)(D3DKMDT_HVIDPN, UINT, const DXGK_VIDPN_INTERFACE **); }
    DXGKRNL_INTERFACE;
typedef struct { int held; int acquisitions; } FAST_MUTEX;

/* APPLE_DISPLAY_DEVICE: the fields the extracted bodies read, with AppleDisplay.h's types. */
typedef struct _APPLE_DISPLAY_DEVICE {
    DXGKRNL_INTERFACE DxgkInterface;
    struct asi_disp_surface FrameBuffer;
    struct asi_disp_timing NativeTiming;
    uint32_t ActiveRefreshHz;
    uint32_t ActiveRefreshMilliHz;   /* what the caps report and the cadence check compares */
    uint32_t ActiveVsyncPeriod100ns; /* what the unified flip start arms its nominal timer from */
    BOOLEAN ActiveFixed120Enabled;
    BOOLEAN PathEverLive;
    struct apple_display_runtime_telemetry_v1 RuntimeTelemetry;
    FAST_MUTEX DcpRuntimeLock;
} APPLE_DISPLAY_DEVICE, *PAPPLE_DISPLAY_DEVICE;

/* ---- modeled kernel services ---- */
static int g_fail;
static int g_checks;
static FILE *g_trace;
static BOOLEAN g_owner_active = TRUE;
static BOOLEAN g_AppleDisplayHdrEdidValid;
static KIRQL KeGetCurrentIrql(void) { return PASSIVE_LEVEL; }
static void ExAcquireFastMutex(FAST_MUTEX *m) { if (m->held) { fprintf(stderr, "FAIL mutex: recursive\n"); g_fail++; } m->held = 1; m->acquisitions++; }
static void ExReleaseFastMutex(FAST_MUTEX *m) { if (!m->held) { fprintf(stderr, "FAIL mutex: not held\n"); g_fail++; } m->held = 0; }
static LONG InterlockedCompareExchange(volatile LONG *p, LONG x, LONG c) { LONG o = *p; if (o == c) *p = x; return o; }
static LONG InterlockedExchange(volatile LONG *p, LONG x) { LONG o = *p; *p = x; return o; }
static BOOLEAN AppleDisplayDirectOwnerActive(void) { return g_owner_active; }

#define MAXDIAG 96
static struct { char name[64]; ULONG value; int writes; } g_diag[MAXDIAG];
static int g_ndiag;
static void diag_reset(void) { g_ndiag = 0; memset(g_diag, 0, sizeof(g_diag)); }
static int diag_find(const char *n) { for (int i = 0; i < g_ndiag; i++) if (!strcmp(g_diag[i].name, n)) return i; return -1; }
static void diag_put(PCWSTR Name, ULONG v)
{
    char n[64]; size_t i;
    for (i = 0; i + 1 < sizeof(n) && Name[i]; i++) n[i] = (char)Name[i];
    n[i] = 0;
    int k = diag_find(n);
    if (k < 0) { k = g_ndiag++; snprintf(g_diag[k].name, sizeof(g_diag[k].name), "%s", n); }
    g_diag[k].value = v; g_diag[k].writes++;
    if (g_trace) fprintf(g_trace, "diag %s=0x%08x\n", n, v);
}
static int diag_has(const char *n, ULONG *v) { int k = diag_find(n); if (k < 0) return 0; if (v) *v = g_diag[k].value; return 1; }
static VOID AppleDisplayWriteDiagValue(PAPPLE_DISPLAY_DEVICE Device, PCWSTR Name, ULONG Value, BOOLEAN Flush)
{
    (void)Device; (void)Flush; diag_put(Name, Value);
}
static NTSTATUS AppleDisplayWriteDiagBinary(PAPPLE_DISPLAY_DEVICE Device, PCWSTR Name, const VOID *Data, ULONG Size,
                                            BOOLEAN Flush)
{
    (void)Device; (void)Data; (void)Flush; diag_put(Name, Size); return STATUS_SUCCESS;
}
static APPLE_DISPLAY_DEVICE *g_dev;
static PAPPLE_DISPLAY_DEVICE AppleDisplayFromContext(VOID *Context) { return Context == (VOID *)g_dev ? g_dev : NULL; }

/* ---- modeled dxgkrnl / DMM ---- */
enum rule { RULE_FULL_WDDM2, RULE_DISPLAY_ONLY };
static enum rule g_rule;
static const char *rule_name(enum rule r) { return r == RULE_FULL_WDDM2 ? "full-wddm2" : "display-only"; }
enum kind { K_SOURCE, K_TARGET, K_MONITOR };
#define MAXM (3 * ASI_DISP_MAX_SCALED_MODES) /* up to three formats per resolution */
struct mset {
    enum kind kind;
    int n;
    void *modes[MAXM];
    int acquired[MAXM];
    int pinned;          /* index, -1 none */
    int owner;           /* 0 = assigned to the VidPN / monitor, 1 = created, not yet assigned */
    int handles_out;
};
struct vidpn {
    struct mset *src, *tgt;
    D3DKMDT_VIDPN_PRESENT_PATH path;
    int paths_out;
    int path_updates;
    struct mset *pending[4];
    int npending;
};
static void *g_created[16];
static int g_ncreated;
static uint32_t g_next_id = 100;
static struct { int target_creates, target_adds, target_add_rejects, monitor_creates, monitor_adds, source_adds; } g_calls;

static void model_error(const char *what) { fprintf(stderr, "FAIL model: %s\n", what); g_fail++; }
static int created_index(const void *m) { for (int i = 0; i < g_ncreated; i++) if (g_created[i] == m) return i; return -1; }
static void created_remove(int i) { g_created[i] = g_created[--g_ncreated]; }
static size_t mode_size(enum kind k)
{
    return k == K_SOURCE ? sizeof(D3DKMDT_VIDPN_SOURCE_MODE)
         : k == K_TARGET ? sizeof(D3DKMDT_VIDPN_TARGET_MODE) : sizeof(D3DKMDT_MONITOR_SOURCE_MODE);
}
static struct mset *mset_new(enum kind k) { struct mset *s = calloc(1, sizeof(*s)); s->kind = k; s->pinned = -1; return s; }
static void mset_free(struct mset *s) { if (!s) return; for (int i = 0; i < s->n; i++) free(s->modes[i]); free(s); }
static void *mset_append(struct mset *s, const void *m)
{
    void *c = malloc(mode_size(s->kind)); memcpy(c, m, mode_size(s->kind)); s->modes[s->n] = c; s->acquired[s->n] = 0; s->n++;
    return c;
}
static int mset_index(struct mset *s, const void *m) { for (int i = 0; i < s->n; i++) if (s->modes[i] == m) return i; return -1; }
static const D3DKMDT_VIDEO_SIGNAL_INFO *mode_signal(enum kind k, const void *m)
{
    return k == K_TARGET ? &((const D3DKMDT_VIDPN_TARGET_MODE *)m)->VideoSignalInfo
                         : &((const D3DKMDT_MONITOR_SOURCE_MODE *)m)->VideoSignalInfo;
}
/* The model's own field-for-field compare (not the driver's): every member, the union as one word. */
static int model_signal_equal(const D3DKMDT_VIDEO_SIGNAL_INFO *a, const D3DKMDT_VIDEO_SIGNAL_INFO *b)
{
    return a->VideoStandard == b->VideoStandard && a->TotalSize.cx == b->TotalSize.cx &&
           a->TotalSize.cy == b->TotalSize.cy && a->ActiveSize.cx == b->ActiveSize.cx &&
           a->ActiveSize.cy == b->ActiveSize.cy && a->VSyncFreq.Numerator == b->VSyncFreq.Numerator &&
           a->VSyncFreq.Denominator == b->VSyncFreq.Denominator && a->HSyncFreq.Numerator == b->HSyncFreq.Numerator &&
           a->HSyncFreq.Denominator == b->HSyncFreq.Denominator && a->PixelRate == b->PixelRate &&
           a->ScanLineOrdering == b->ScanLineOrdering;
}
static int signal_frequency_specified(const D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    return s->VSyncFreq.Numerator != D3DKMDT_FREQUENCY_NOTSPECIFIED &&
           s->VSyncFreq.Denominator != D3DKMDT_FREQUENCY_NOTSPECIFIED &&
           s->HSyncFreq.Numerator != D3DKMDT_FREQUENCY_NOTSPECIFIED &&
           s->HSyncFreq.Denominator != D3DKMDT_FREQUENCY_NOTSPECIFIED &&
           s->PixelRate != (SIZE_T)D3DKMDT_FREQUENCY_NOTSPECIFIED;
}
static void trace_signal(const char *tag, const D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    if (g_trace)
        fprintf(g_trace, "%s vss=%u total=%dx%d active=%dx%d vsync=%u/%u hsync=%u/%u pixel=%llu scan=0x%x\n", tag,
                s->VideoStandard, s->TotalSize.cx, s->TotalSize.cy, s->ActiveSize.cx, s->ActiveSize.cy,
                s->VSyncFreq.Numerator, s->VSyncFreq.Denominator, s->HSyncFreq.Numerator, s->HSyncFreq.Denominator,
                (unsigned long long)s->PixelRate, s->ScanLineOrdering);
}

static NTSTATUS m_create(struct mset *s, void **out)
{
    void *m = calloc(1, mode_size(s->kind));
    *(UINT *)m = g_next_id++;
    g_created[g_ncreated++] = m;
    if (s->kind == K_TARGET) g_calls.target_creates++;
    if (s->kind == K_MONITOR) g_calls.monitor_creates++;
    *out = m;
    return STATUS_SUCCESS;
}
static NTSTATUS m_add(struct mset *s, void *m)
{
    int ci = created_index(m);
    if (ci < 0) { model_error("pfnAddMode of a mode not from pfnCreateNewModeInfo"); return STATUS_INVALID_PARAMETER; }
    if (s->n == MAXM) return STATUS_NO_MEMORY;
    if (s->kind == K_TARGET) {
        const D3DKMDT_VIDEO_SIGNAL_INFO *sig = mode_signal(K_TARGET, m);
        int specified = signal_frequency_specified(sig);
        g_calls.target_adds++;
        trace_signal("target-add", sig);
        /* AppleDisplayDirectDmmTests.c:6-20: full WDDM2 rejects NOTSPECIFIED (0.1.155) and accepts explicit (0.1.221+);
         * display-only rejects explicit (J813 boot 73, J414s 0.5.1.0) and accepts NOTSPECIFIED (BasicDisplay). */
        if ((g_rule == RULE_FULL_WDDM2 && !specified) || (g_rule == RULE_DISPLAY_ONLY && specified)) {
            g_calls.target_add_rejects++;
            if (g_trace) fprintf(g_trace, "target-add rejected 0x%08x\n", (uint32_t)STATUS_GRAPHICS_INVALID_FREQUENCY);
            return STATUS_GRAPHICS_INVALID_FREQUENCY;
        }
        for (int i = 0; i < s->n; i++)
            if (model_signal_equal(mode_signal(K_TARGET, s->modes[i]), sig)) return STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET;
    }
    if (s->kind == K_MONITOR) {
        g_calls.monitor_adds++;
        trace_signal("monitor-add", mode_signal(K_MONITOR, m));
        /* No dedupe on this OS (.268/.269: a byte-identical DRIVER/PREFERRED entry became a second mode). */
    }
    if (s->kind == K_SOURCE) g_calls.source_adds++;
    s->modes[s->n] = m; s->acquired[s->n] = 0; s->n++;
    created_remove(ci);
    return STATUS_SUCCESS;
}
static NTSTATUS m_release(struct mset *s, const void *m)
{
    int ci = created_index(m);
    if (ci >= 0) { free(g_created[ci]); created_remove(ci); return STATUS_SUCCESS; }
    int i = mset_index(s, m);
    if (i < 0 || s->acquired[i] == 0) { model_error("pfnReleaseModeInfo of a mode not acquired"); return STATUS_INVALID_PARAMETER; }
    s->acquired[i]--;
    return STATUS_SUCCESS;
}
static NTSTATUS m_first(struct mset *s, const void **out)
{
    if (s->n == 0) { *out = NULL; return STATUS_GRAPHICS_DATASET_IS_EMPTY; }
    s->acquired[0]++; *out = s->modes[0]; return STATUS_SUCCESS;
}
static NTSTATUS m_next(struct mset *s, const void *cur, const void **out)
{
    int i = mset_index(s, cur);
    if (i < 0) { model_error("pfnAcquireNextModeInfo of a foreign mode"); return STATUS_INVALID_PARAMETER; }
    if (i + 1 >= s->n) { *out = NULL; return STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET; }
    s->acquired[i + 1]++; *out = s->modes[i + 1]; return STATUS_SUCCESS;
}
static NTSTATUS m_pinned(struct mset *s, const void **out)
{
    if (s->pinned < 0) { *out = NULL; return STATUS_SUCCESS; }
    s->acquired[s->pinned]++; *out = s->modes[s->pinned]; return STATUS_SUCCESS;
}
#define WRAP(K, T, H)                                                                                                \
    static NTSTATUS K##_create(H h, T **m) { return m_create(h, (void **)m); }                                     \
    static NTSTATUS K##_add(H h, T *m) { return m_add(h, m); }                                                      \
    static NTSTATUS K##_release(H h, const T *m) { return m_release(h, m); }                                        \
    static NTSTATUS K##_first(H h, const T **m) { return m_first(h, (const void **)m); }                            \
    static NTSTATUS K##_next(H h, const T *c, const T **m) { return m_next(h, c, (const void **)m); }               \
    static NTSTATUS K##_pinned(H h, const T **m) { return m_pinned(h, (const void **)m); }
WRAP(src, D3DKMDT_VIDPN_SOURCE_MODE, D3DKMDT_HVIDPNSOURCEMODESET)
WRAP(tgt, D3DKMDT_VIDPN_TARGET_MODE, D3DKMDT_HVIDPNTARGETMODESET)
WRAP(mon, D3DKMDT_MONITOR_SOURCE_MODE, D3DKMDT_HMONITORSOURCEMODESET)
static NTSTATUS mon_count(D3DKMDT_HMONITORSOURCEMODESET h, SIZE_T *n) { *n = (SIZE_T)h->n; return STATUS_SUCCESS; }
static NTSTATUS mon_preferred(D3DKMDT_HMONITORSOURCEMODESET h, const D3DKMDT_MONITOR_SOURCE_MODE **m)
{
    /* Modeled: the last PREFERRED entry (boots 84-86: the driver's sample mode, added after the EDID one, was the
     * preferred mode). */
    for (int i = h->n - 1; i >= 0; i--)
        if (((D3DKMDT_MONITOR_SOURCE_MODE *)h->modes[i])->Preference == D3DKMDT_MP_PREFERRED) {
            h->acquired[i]++; *m = h->modes[i]; return STATUS_SUCCESS;
        }
    *m = NULL; return STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET;
}
static const DXGK_VIDPNSOURCEMODESET_INTERFACE g_src_if = {src_create, src_add, src_release, src_first, src_next, src_pinned};
static const DXGK_VIDPNTARGETMODESET_INTERFACE g_tgt_if = {tgt_create, tgt_add, tgt_release, tgt_first, tgt_next, tgt_pinned};
static const DXGK_MONITORSOURCEMODESET_INTERFACE g_mon_if = {mon_create, mon_add, mon_release, mon_count,
                                                             mon_preferred, mon_first, mon_next};

static NTSTATUS t_first(D3DKMDT_HVIDPNTOPOLOGY v, const D3DKMDT_VIDPN_PRESENT_PATH **p)
{
    D3DKMDT_VIDPN_PRESENT_PATH *c = malloc(sizeof(*c)); *c = v->path; v->paths_out++; *p = c; return STATUS_SUCCESS;
}
static NTSTATUS t_next(D3DKMDT_HVIDPNTOPOLOGY v, const D3DKMDT_VIDPN_PRESENT_PATH *p, const D3DKMDT_VIDPN_PRESENT_PATH **n)
{
    (void)v; (void)p; *n = NULL; return STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET;
}
static NTSTATUS t_release(D3DKMDT_HVIDPNTOPOLOGY v, const D3DKMDT_VIDPN_PRESENT_PATH *p)
{
    if (v->paths_out <= 0) { model_error("pfnReleasePathInfo without an acquired path"); return STATUS_INVALID_PARAMETER; }
    v->paths_out--; free((void *)p); return STATUS_SUCCESS;
}
static NTSTATUS t_update(D3DKMDT_HVIDPNTOPOLOGY v, const D3DKMDT_VIDPN_PRESENT_PATH *p)
{
    v->path.ContentTransformation.ScalingSupport = p->ContentTransformation.ScalingSupport;
    v->path.ContentTransformation.RotationSupport = p->ContentTransformation.RotationSupport;
    v->path_updates++;
    return STATUS_SUCCESS;
}
static const DXGK_VIDPNTOPOLOGY_INTERFACE g_topo_if = {t_first, t_next, t_release, t_update};

static NTSTATUS v_topology(D3DKMDT_HVIDPN v, D3DKMDT_HVIDPNTOPOLOGY *t, const DXGK_VIDPNTOPOLOGY_INTERFACE **i)
{
    *t = v; *i = &g_topo_if; return STATUS_SUCCESS;
}
static int pending_index(struct vidpn *v, struct mset *s) { for (int i = 0; i < v->npending; i++) if (v->pending[i] == s) return i; return -1; }
static NTSTATUS v_acquire(struct vidpn *v, struct mset *s, struct mset **out) { s->handles_out++; *out = s; (void)v; return STATUS_SUCCESS; }
static NTSTATUS v_release(struct vidpn *v, struct mset *s)
{
    int pi = pending_index(v, s);
    if (pi >= 0) { v->pending[pi] = v->pending[--v->npending]; mset_free(s); return STATUS_SUCCESS; }
    if ((s != v->src && s != v->tgt) || s->handles_out <= 0) { model_error("mode-set release of an unheld set"); return STATUS_INVALID_PARAMETER; }
    s->handles_out--;
    return STATUS_SUCCESS;
}
static NTSTATUS v_create(struct vidpn *v, enum kind k, struct mset **out)
{
    struct mset *s = mset_new(k); s->owner = 1; v->pending[v->npending++] = s; *out = s; return STATUS_SUCCESS;
}
static NTSTATUS v_assign(struct vidpn *v, struct mset **slot, struct mset *s)
{
    int pi = pending_index(v, s);
    if (pi < 0) { model_error("assign of a set not created for this VidPN"); return STATUS_GRAPHICS_INVALID_VIDPN; }
    if ((*slot)->handles_out != 0) { model_error("assign while the old set is still held"); return STATUS_INVALID_PARAMETER; }
    v->pending[pi] = v->pending[--v->npending];
    mset_free(*slot); s->owner = 0; *slot = s;
    return STATUS_SUCCESS;
}
static NTSTATUS vs_acquire(D3DKMDT_HVIDPN v, D3DDDI_VIDEO_PRESENT_SOURCE_ID id, D3DKMDT_HVIDPNSOURCEMODESET *h,
                           const DXGK_VIDPNSOURCEMODESET_INTERFACE **i)
{ if (id != 0) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE; *i = &g_src_if; return v_acquire(v, v->src, h); }
static NTSTATUS vs_release(D3DKMDT_HVIDPN v, D3DKMDT_HVIDPNSOURCEMODESET h) { return v_release(v, h); }
static NTSTATUS vs_create(D3DKMDT_HVIDPN v, D3DDDI_VIDEO_PRESENT_SOURCE_ID id, D3DKMDT_HVIDPNSOURCEMODESET *h,
                          const DXGK_VIDPNSOURCEMODESET_INTERFACE **i)
{ (void)id; *i = &g_src_if; return v_create(v, K_SOURCE, h); }
static NTSTATUS vs_assign(D3DKMDT_HVIDPN v, D3DDDI_VIDEO_PRESENT_SOURCE_ID id, D3DKMDT_HVIDPNSOURCEMODESET h)
{ (void)id; return v_assign(v, &v->src, h); }
static NTSTATUS vt_acquire(D3DKMDT_HVIDPN v, D3DDDI_VIDEO_PRESENT_TARGET_ID id, D3DKMDT_HVIDPNTARGETMODESET *h,
                           const DXGK_VIDPNTARGETMODESET_INTERFACE **i)
{ if (id != 0) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET; *i = &g_tgt_if; return v_acquire(v, v->tgt, h); }
static NTSTATUS vt_release(D3DKMDT_HVIDPN v, D3DKMDT_HVIDPNTARGETMODESET h) { return v_release(v, h); }
static NTSTATUS vt_create(D3DKMDT_HVIDPN v, D3DDDI_VIDEO_PRESENT_TARGET_ID id, D3DKMDT_HVIDPNTARGETMODESET *h,
                          const DXGK_VIDPNTARGETMODESET_INTERFACE **i)
{ (void)id; *i = &g_tgt_if; return v_create(v, K_TARGET, h); }
static NTSTATUS vt_assign(D3DKMDT_HVIDPN v, D3DDDI_VIDEO_PRESENT_TARGET_ID id, D3DKMDT_HVIDPNTARGETMODESET h)
{ (void)id; return v_assign(v, &v->tgt, h); }
static const DXGK_VIDPN_INTERFACE g_vidpn_if = {v_topology, vs_acquire, vs_release, vs_create, vs_assign,
                                                vt_acquire, vt_release, vt_create, vt_assign};
static NTSTATUS query_vidpn_interface(D3DKMDT_HVIDPN v, UINT version, const DXGK_VIDPN_INTERFACE **i)
{
    (void)v;
    if (version != DXGK_VIDPN_INTERFACE_VERSION_V1) return STATUS_NOT_SUPPORTED;
    *i = &g_vidpn_if; return STATUS_SUCCESS;
}

/* ---- the actual driver bodies ---- */
#include "vidpn-shape.inc"

/* ---- cases ---- */
static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) { fprintf(stderr, "FAIL %s\n", what); g_fail++; }
    if (g_trace) fprintf(g_trace, "check %s %s\n", ok ? "ok" : "FAIL", what);
}
static int balanced(struct vidpn *v)
{
    int ok = v->paths_out == 0 && v->npending == 0 && g_ncreated == 0 && v->src->handles_out == 0 &&
             v->tgt->handles_out == 0 && !g_dev->DcpRuntimeLock.held;
    for (int i = 0; i < v->src->n; i++) ok = ok && v->src->acquired[i] == 0;
    for (int i = 0; i < v->tgt->n; i++) ok = ok && v->tgt->acquired[i] == 0;
    return ok;
}
static uint32_t gcd32(uint32_t a, uint32_t b) { while (b) { uint32_t r = a % b; a = b; b = r; } return a; }

/* monitor.sys's mode from the EDID's first DTD. Modeled on what the J414s 60 Hz census measured equal to
 * AppleDisplayFillSignalInfo's arithmetic (.268/.269: two exact matches): pixel rate = DTD clock x 10 kHz,
 * totals = active + blanking, both sync rates as reduced ratios, VSS_OTHER, progressive, descriptor origin,
 * preferred. The J813's own EDID-mode fields were never recorded on hardware (boots 84-86 recorded only the
 * preferred mode, which was the driver's sample). */
static int monitor_sys_mode_from_edid(const uint8_t *edid, D3DKMDT_MONITOR_SOURCE_MODE *m)
{
    struct asi_disp_timing t; uint32_t wmm = 0, hmm = 0;
    if (asi_disp_edid_dtd_parse(edid, ASI_DISP_EDID_SIZE, &t, &wmm, &hmm) != ASI_DISP_OK) return -1;
    uint32_t ht = (uint32_t)t.hactive + t.hblank, vt = (uint32_t)t.vactive + t.vblank;
    uint32_t pr = t.pclk_10khz * 10000u, g;
    memset(m, 0, sizeof(*m));
    m->Id = 1;
    m->VideoSignalInfo.VideoStandard = D3DKMDT_VSS_OTHER;
    m->VideoSignalInfo.TotalSize.cx = (LONG)ht; m->VideoSignalInfo.TotalSize.cy = (LONG)vt;
    m->VideoSignalInfo.ActiveSize.cx = t.hactive; m->VideoSignalInfo.ActiveSize.cy = t.vactive;
    g = gcd32(pr, ht);
    m->VideoSignalInfo.HSyncFreq.Numerator = pr / g; m->VideoSignalInfo.HSyncFreq.Denominator = ht / g;
    g = gcd32(pr, ht * vt);
    m->VideoSignalInfo.VSyncFreq.Numerator = pr / g; m->VideoSignalInfo.VSyncFreq.Denominator = ht * vt / g;
    m->VideoSignalInfo.PixelRate = pr;
    m->VideoSignalInfo.ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
    m->ColorBasis = D3DKMDT_CB_SRGB;
    m->ColorCoeffDynamicRanges.FirstChannel = m->ColorCoeffDynamicRanges.SecondChannel =
        m->ColorCoeffDynamicRanges.ThirdChannel = 8;
    m->Origin = D3DKMDT_MCO_MONITORDESCRIPTOR;
    m->Preference = D3DKMDT_MP_PREFERRED;
    return 0;
}

static uint8_t g_edid_received[ASI_DISP_EDID_SIZE];

/* The timing selection as AppleDisplayStartDevice runs it (AppleDisplay.c: RefreshHz from
 * asi_disp_j414s_select_fixed_refresh, the J813 owner's asi_disp_timing_j813_fixed(RefreshHz), the period from
 * asi_disp_fixed_refresh_period_100ns(RefreshHz), ActiveRefreshMilliHz = RefreshHz * 1000u; the runner checks those
 * lines), over every input the selection takes; every accepted J813 selection must give the same figures. */
static uint32_t g_sel_hz, g_sel_period, g_sel_mhz;
static unsigned g_sel_accepted, g_sel_disagree;
static void j813_timing_selection(void)
{
    static const uint32_t fps[] = {60u << 16, (60u << 16) - 0x80u, 120u << 16, (120u << 16) + 0x80u, 59u << 16, 0u};
    for (int takeover = 0; takeover < 2; takeover++)
        for (int iomfb = 0; iomfb < 2; iomfb++)
            for (int f120 = 0; f120 < 2; f120++)
                for (unsigned i = 0; i < sizeof(fps) / sizeof(fps[0]); i++) {
                    uint32_t hz = 0, period = 0;
                    struct asi_disp_timing t;
                    if (asi_disp_j414s_select_fixed_refresh(takeover, iomfb, f120, fps[i], &hz) != ASI_DISP_OK ||
                        asi_disp_timing_j813_fixed(hz, &t) != ASI_DISP_OK ||
                        asi_disp_fixed_refresh_period_100ns(hz, &period) != ASI_DISP_OK)
                        continue;
                    if (g_sel_accepted++ && (hz != g_sel_hz || period != g_sel_period || hz * 1000u != g_sel_mhz))
                        g_sel_disagree++;
                    g_sel_hz = hz; g_sel_period = period; g_sel_mhz = hz * 1000u;
                }
}

static void device_init(APPLE_DISPLAY_DEVICE *d)
{
    /* StartDevice's values for the J813 owner (AppleDisplay.c start: asi_disp_timing_j813_fixed(RefreshHz),
     * ActiveRefreshHz = RefreshHz, ActiveFixed120Enabled = RefreshHz == 120; the J813 timing is 60 Hz only). */
    memset(d, 0, sizeof(*d));
    d->DxgkInterface.DxgkCbQueryVidPnInterface = query_vidpn_interface;
    d->FrameBuffer.width = asi_dcp_board_j813.panel_width;
    d->FrameBuffer.height = asi_dcp_board_j813.panel_height;
    d->FrameBuffer.stride = asi_dcp_board_j813.panel_stride;
    if (asi_disp_timing_j813_fixed(g_sel_hz, &d->NativeTiming) != ASI_DISP_OK) model_error("j813 timing");
    d->ActiveVsyncPeriod100ns = g_sel_period;
    d->ActiveRefreshMilliHz = g_sel_mhz;
    d->ActiveRefreshHz = g_sel_hz;
    d->ActiveFixed120Enabled = d->ActiveRefreshHz == ASI_DISP_J414S_REFRESH_HZ;
    d->RuntimeTelemetry.target_native_add_status = 0x7777;
    d->RuntimeTelemetry.target_fallback_add_status = 0x7777;
}

static NTSTATUS enum_pass(struct vidpn *v, D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE pivot, int pass,
                          APPLE_DISPLAY_ENUM_DIAGNOSTICS *dg, uint32_t *step)
{
    DXGKARG_ENUMVIDPNCOFUNCMODALITY a = {v, pivot, {0, 0}};
    int adds = g_calls.target_adds;
    NTSTATUS s = AppleDisplayEnumVidPnCofuncModalityInner((HANDLE)g_dev, &a, step, dg);
    if (g_trace)
        fprintf(g_trace, "pass %d pivot=%d status=0x%08x step=%u src_rebuilds=%u tgt_rebuilds=%u path_updates=%u "
                         "target_adds=%d src_modes=%d tgt_modes=%d\n", pass, (int)pivot, (uint32_t)s, *step, dg->SourceRebuilds,
                dg->TargetRebuilds, dg->PathUpdates, g_calls.target_adds - adds, v->src->n, v->tgt->n);
    if (!balanced(v)) { fprintf(stderr, "FAIL pass %d: unbalanced acquire/release or a leaked mode/set\n", pass); g_fail++; }
    return s;
}

struct outcome {
    int first_ok, later_rebuilds, later_adds, later_fail, legacy_rebuild, pinned_rebuilds, pinned_matches, both_pinned;
    ULONG desired_tgt_shape, desired_src_shape;
    D3DKMDT_VIDEO_SIGNAL_INFO target;
    int target_present;
    NTSTATUS first_status; uint32_t first_step;
    int monitor_creates, monitor_adds, monitor_modes_after; ULONG mon_skipped, mon_status, mon_match, mon_count;
    int mon_skipped_set, mon_status_set, mon_match_set, mon_count_set;
    int monitor_equal_to_target;  /* model compare, across the monitor set */
    int edid_equal_to_target;
    UINT da_num, da_den;
    uint32_t mhz_after, period_after, hz_after;
    int32_t native_slot, fallback_slot;
    ULONG target_add_status; int target_add_status_set;
};

/* Under the accepting host DMM, each native or scaled resolution should retain
 * every published RGB format. The first mode remains native for boot. */
static int source_modes_complete(const struct mset *set)
{
    const struct asi_dcp_board_config *b = &asi_dcp_board_j813;
    struct asi_disp_mode_size sizes[ASI_DISP_MAX_SCALED_MODES];
    uint32_t count = asi_disp_scaled_modes_for_panel(b->panel_width, b->panel_height, sizes,
                                                     ASI_DISP_MAX_SCALED_MODES);
    if (count < 2 || set->n != 3u * count)
        return 0;
    for (uint32_t i = 0; i < count; ++i) {
        unsigned formats = 0;
        for (unsigned j = 0; j < 3; ++j) {
            const D3DKMDT_VIDPN_SOURCE_MODE *mode = set->modes[3 * i + j];
            const D3DKMDT_GRAPHICS_RENDERING_FORMAT *f = &mode->Format.Graphics;
            if (f->PrimSurfSize.cx != sizes[i].width || f->PrimSurfSize.cy != sizes[i].height)
                return 0;
            if (f->PixelFormat == D3DDDIFMT_A8R8G8B8) formats |= 1;
            if (f->PixelFormat == D3DDDIFMT_X8R8G8B8) formats |= 2;
            if (f->PixelFormat == D3DDDIFMT_A8B8G8R8) formats |= 4;
        }
        if (formats != 7)
            return 0;
    }
    return sizes[0].width == b->panel_width && sizes[0].height == b->panel_height &&
           (sizes[1].width < b->panel_width || sizes[1].height < b->panel_height);
}

static void run_schedule(const char *name, enum rule rule, struct outcome *o, const char *cases)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.trace", cases, name);
    g_trace = fopen(path, "w");
    if (!g_trace) { perror(path); exit(2); }
    fprintf(g_trace, "scenario %s rule=%s\n", name, rule_name(rule));
    memset(o, 0, sizeof(*o));
    memset(&g_calls, 0, sizeof(g_calls));
    g_next_id = 100; g_rule = rule; diag_reset();
    APPLE_DISPLAY_DEVICE dev; device_init(&dev); g_dev = &dev;
    (void)InterlockedExchange(&AppleDisplayTargetModeCensusPublished, 0);
    (void)InterlockedExchange(&AppleDisplaySourceModeCensusPublished, 0);

    struct vidpn v; memset(&v, 0, sizeof(v));
    v.src = mset_new(K_SOURCE); v.tgt = mset_new(K_TARGET);
    v.path.VidPnSourceId = 0; v.path.VidPnTargetId = 0;
    v.path.ContentTransformation.Scaling = D3DKMDT_VPPS_UNPINNED;
    v.path.ContentTransformation.ScalingSupport.Identity = 1; v.path.ContentTransformation.ScalingSupport.Centered = 1;
    v.path.ContentTransformation.Rotation = D3DKMDT_VPPR_UNPINNED;
    v.path.ContentTransformation.RotationSupport.Identity = 1; v.path.ContentTransformation.RotationSupport.Offset0 = 1;
    v.path.VidPnTargetColorBasis = D3DKMDT_CB_UNINITIALIZED;
    v.path.GammaRamp.Type = D3DDDI_GAMMARAMP_DEFAULT;

    /* RecommendMonitorModes first, as dxgkrnl calls it on monitor arrival (once on boot 73). The set holds
     * monitor.sys's mode from the EDID the driver publishes. */
    struct mset *mon = mset_new(K_MONITOR);
    D3DKMDT_MONITOR_SOURCE_MODE edid_mode;
    if (monitor_sys_mode_from_edid(g_edid_received, &edid_mode) != 0) model_error("edid dtd");
    mset_append(mon, &edid_mode);
    trace_signal("monitor-edid", &edid_mode.VideoSignalInfo);
    DXGKARG_RECOMMENDMONITORMODES r = {0, mon, &g_mon_if};
    NTSTATUS rs = AppleDisplayRecommendMonitorModesInner((HANDLE)&dev, &r);
    if (g_trace) fprintf(g_trace, "recommend status=0x%08x modes=%d\n", (uint32_t)rs, mon->n);
    for (int i = 0; i < mon->n; i++) if (mon->acquired[i]) model_error("monitor mode left acquired");
    if (g_ncreated) model_error("monitor mode created and never added or released");
    o->monitor_creates = g_calls.monitor_creates; o->monitor_adds = g_calls.monitor_adds; o->monitor_modes_after = mon->n;
    o->mon_skipped_set = diag_has("AgxDiagMonitorAddSkipped", &o->mon_skipped);
    o->mon_status_set = diag_has("AgxDiagMonitorAddStatus", &o->mon_status);
    o->mon_match_set = diag_has("AgxDiagMonitorMatchCount", &o->mon_match);
    o->mon_count_set = diag_has("AgxDiagMonitorModeCount", &o->mon_count);

    /* Pass 1: no pivot, empty sets: the driver publishes its source and target modes. */
    APPLE_DISPLAY_ENUM_DIAGNOSTICS dg; uint32_t step = 0;
    int pass = 1;
    o->first_status = enum_pass(&v, D3DKMDT_EPT_NOPIVOT, pass++, &dg, &step);
    o->first_step = step;
    o->first_ok = NT_SUCCESS(o->first_status) && dg.TargetRebuilds == 1 && dg.SourceRebuilds == 1 && v.tgt->n == 1;
    o->target_add_status_set = diag_has("AgxDiagTargetAddStatus", &o->target_add_status);
    o->native_slot = dev.RuntimeTelemetry.target_native_add_status;
    o->fallback_slot = dev.RuntimeTelemetry.target_fallback_add_status;
    if (v.tgt->n == 1) { o->target = ((D3DKMDT_VIDPN_TARGET_MODE *)v.tgt->modes[0])->VideoSignalInfo; o->target_present = 1; }
    if (o->target_present) trace_signal("target", &o->target);
    if (rule == RULE_FULL_WDDM2)
        check(o->first_ok && source_modes_complete(v.src), "J813: native and scaled RGB sources are published");
    if (o->first_ok) {
        /* Four DMM rounds over every pivot with the sets as assigned, unpinned. */
        const D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE pivots[5] = {D3DKMDT_EPT_VIDPNSOURCE, D3DKMDT_EPT_VIDPNTARGET,
                                                                  D3DKMDT_EPT_SCALING, D3DKMDT_EPT_ROTATION,
                                                                  D3DKMDT_EPT_NOPIVOT};
        for (int round = 0; round < 4; round++)
            for (int k = 0; k < 5; k++) {
                int adds = g_calls.target_adds;
                NTSTATUS s = enum_pass(&v, pivots[k], pass++, &dg, &step);
                if (!NT_SUCCESS(s)) o->later_fail++;
                o->later_rebuilds += (int)(dg.TargetRebuilds + dg.SourceRebuilds);
                o->later_adds += g_calls.target_adds - adds;
                if (round > 0 && dg.PathUpdates) o->later_rebuilds += 1000; /* the path support is a fixed point */
            }
        /* A DMM-supplied constraint holding the legacy NOTSPECIFIED target representation (AppleDisplay.c,
         * AppleDisplayTargetModeMatches): kept, not rebuilt. */
        {
            struct mset *saved = v.tgt, *legacy = mset_new(K_TARGET);
            D3DKMDT_VIDPN_TARGET_MODE lm; memset(&lm, 0, sizeof(lm));
            AppleDisplayFillNotSpecifiedSignalInfo(&dev, &lm.VideoSignalInfo);
            lm.Id = 7; lm.Preference = D3DKMDT_MP_PREFERRED;
            mset_append(legacy, &lm);
            v.tgt = legacy;
            NTSTATUS s = enum_pass(&v, D3DKMDT_EPT_VIDPNSOURCE, pass++, &dg, &step);
            o->legacy_rebuild = !NT_SUCCESS(s) || dg.TargetRebuilds != 0 || v.tgt != legacy;
            mset_free(v.tgt); v.tgt = saved;
        }
        /* DMM pins the source mode and the target mode the driver published, then a round over every pivot. */
        v.src->pinned = 0; v.tgt->pinned = 0;
        {
            const D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE pv[5] = {D3DKMDT_EPT_VIDPNSOURCE, D3DKMDT_EPT_VIDPNTARGET,
                                                                  D3DKMDT_EPT_SCALING, D3DKMDT_EPT_ROTATION,
                                                                  D3DKMDT_EPT_NOPIVOT};
            for (int k = 0; k < 5; k++) {
                NTSTATUS s = enum_pass(&v, pv[k], pass++, &dg, &step);
                if (!NT_SUCCESS(s)) o->later_fail++;
                o->pinned_rebuilds += (int)(dg.TargetRebuilds + dg.SourceRebuilds);
            }
        }
        BOOLEAN m = FALSE, both = FALSE;
        NTSTATUS ps = AppleDisplayPinnedModesMatch(&dev, &g_vidpn_if, &v,
                                                   v.path.ContentTransformation.Scaling, &m, &both);
        if (!balanced(&v)) { fprintf(stderr, "FAIL pinned check: unbalanced\n"); g_fail++; }
        o->pinned_matches = NT_SUCCESS(ps) && m; o->both_pinned = both;
        diag_has("AgxDiagDesiredTgtPinned", &o->desired_tgt_shape);
        diag_has("AgxDiagDesiredSrcPinned", &o->desired_src_shape);
        if (g_trace) fprintf(g_trace, "pinned status=0x%08x matches=%d both=%d passes=%d\n", (uint32_t)ps, m, both, pass - 1);
    }
    /* BML's pairing condition: monitor modes equal to the target, field for field (the model's compare). */
    if (o->target_present) {
        for (int i = 0; i < mon->n; i++)
            o->monitor_equal_to_target += model_signal_equal(mode_signal(K_MONITOR, mon->modes[i]), &o->target);
        o->edid_equal_to_target = model_signal_equal(&edid_mode.VideoSignalInfo, &o->target);
    }
    AppleDisplayLibraryGetVSyncFrequency((PVOID)&dev, &o->da_num, &o->da_den);
    if (g_trace) fprintf(g_trace, "describe-allocation vsync=%u/%u\n", o->da_num, o->da_den);
    /* What the unified flip start reads after everything above ran (Adapter->Display is this struct). */
    o->mhz_after = dev.ActiveRefreshMilliHz; o->period_after = dev.ActiveVsyncPeriod100ns;
    o->hz_after = dev.ActiveRefreshHz;
    if (g_trace) fprintf(g_trace, "flip-start-inputs refresh_millihz=%u period_100ns=%u refresh_hz=%u\n",
                         o->mhz_after, o->period_after, o->hz_after);
    mset_free(mon); mset_free(v.src); mset_free(v.tgt);
    fprintf(g_trace, "end\n");
}

static void write_json(const char *cases, const char *name, const struct outcome *o, enum rule rule)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.json", cases, name);
    if (fclose(g_trace) != 0) { perror("trace"); exit(2); }
    g_trace = NULL;
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(2); }
    fprintf(f, "{\"scenario\": \"%s\", \"rule\": \"%s\", \"first_status\": %u, \"first_step\": %u, "
               "\"target\": {\"total\": [%d, %d], \"active\": [%d, %d], \"vsync\": [%u, %u], \"hsync\": [%u, %u], "
               "\"pixel_rate\": %llu}, \"later_rebuilds\": %d, \"later_target_adds\": %d, \"legacy_rebuild\": %d, "
               "\"pinned_rebuilds\": %d, \"pinned_matches\": %d, \"desired_tgt_shape\": %u, \"monitor_creates\": %d, "
               "\"monitor_adds\": %d, \"monitor_modes_after\": %d, \"monitor_add_skipped\": %s, "
               "\"monitor_add_status\": %s, \"monitor_match_count\": %u, \"monitor_equal_to_target\": %d, "
               "\"edid_equal_to_target\": %d, \"describe_allocation\": [%u, %u], \"target_add_status\": %u, "
               "\"native_slot\": %d, \"fallback_slot\": %d, \"flip_start_refresh_millihz\": %u, "
               "\"flip_start_period_100ns\": %u}\n",
            name, rule_name(rule), (uint32_t)o->first_status, o->first_step, o->target.TotalSize.cx,
            o->target.TotalSize.cy, o->target.ActiveSize.cx, o->target.ActiveSize.cy, o->target.VSyncFreq.Numerator,
            o->target.VSyncFreq.Denominator, o->target.HSyncFreq.Numerator, o->target.HSyncFreq.Denominator,
            (unsigned long long)o->target.PixelRate, o->later_rebuilds, o->later_adds, o->legacy_rebuild,
            o->pinned_rebuilds, o->pinned_matches, o->desired_tgt_shape, o->monitor_creates, o->monitor_adds,
            o->monitor_modes_after, o->mon_skipped_set ? (o->mon_skipped ? "1" : "0") : "null",
            o->mon_status_set ? "\"written\"" : "null", o->mon_match, o->monitor_equal_to_target,
            o->edid_equal_to_target, o->da_num, o->da_den, o->target_add_status, o->native_slot, o->fallback_slot,
            o->mhz_after, o->period_after);
    if (fclose(f) != 0) { perror(path); exit(2); }
}

static int is_j813_raster(const D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    return s->VideoStandard == D3DKMDT_VSS_OTHER && s->TotalSize.cx == 2640 && s->TotalSize.cy == 1688 &&
           s->ActiveSize.cx == 2560 && s->ActiveSize.cy == 1664 && s->PixelRate == 267370000u &&
           s->HSyncFreq.Numerator == 3342125u && s->HSyncFreq.Denominator == 33u &&
           s->VSyncFreq.Numerator == 3342125u && s->VSyncFreq.Denominator == 55704u &&
           s->ScanLineOrdering == D3DDDI_VSSLO_PROGRESSIVE;
}

/* Common to every accepting schedule: the passes after the first rebuild nothing (VS2). */
static void check_converges(const struct outcome *o, const char *tag)
{
    char w[160];
    snprintf(w, sizeof(w), "%s: pass 1 publishes one source set and one target mode", tag); check(o->first_ok, w);
    snprintf(w, sizeof(w), "%s: 20 unpinned passes over every pivot rebuild nothing and add no target mode", tag);
    check(o->first_ok && o->later_rebuilds == 0 && o->later_adds == 0 && o->later_fail == 0, w);
    snprintf(w, sizeof(w), "%s: a DMM-supplied legacy NOTSPECIFIED constraint is kept", tag);
    check(o->first_ok && !o->legacy_rebuild, w);
    snprintf(w, sizeof(w), "%s: 5 pinned passes rebuild nothing", tag);
    check(o->first_ok && o->pinned_rebuilds == 0, w);
    snprintf(w, sizeof(w), "%s: the pinned target and source match (pinned-shape diagnostic 1 = ours)", tag);
    check(o->pinned_matches && o->both_pinned && o->desired_tgt_shape == 1u && o->desired_src_shape == 1u, w);
    snprintf(w, sizeof(w), "%s: exactly one monitor mode equals the target field for field (BML pair, no duplicate)", tag);
    check(o->monitor_equal_to_target == 1, w);
    snprintf(w, sizeof(w), "%s: the census counts that one match", tag);
    check(o->mon_match_set && o->mon_match == 1u, w);
}

int main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "usage: workflow CASES_DIR EDID_BIN all|embedded|opposite\n"); return 2; }
    const char *cases = argv[1], *which = argv[3];
    FILE *ef = fopen(argv[2], "rb");
    if (!ef || fread(g_edid_received, 1, sizeof(g_edid_received), ef) != sizeof(g_edid_received)) {
        fprintf(stderr, "FAIL edid input\n"); return 2;
    }
    fclose(ef);
    int all = !strcmp(which, "all");
    j813_timing_selection();
    int ran = 0;

    /* VS4: the EDID the driver builds for the J813 (start: asi_disp_edid_build(POST 2560x1664, 302x196 mm)) is
     * the EDID Windows received on boot 74, byte for byte. */
    const struct asi_dcp_board_config *board = &asi_dcp_board_j813;
    uint8_t built[ASI_DISP_EDID_SIZE];
    g_AppleDisplayHdrEdidValid = board->panel_peak_nits > board->panel_max_nits;
    check(!g_AppleDisplayHdrEdidValid && board->preferred_refresh_hz == 60u &&
          board->panel_width == ASI_DISP_J813_WIDTH && board->panel_height == ASI_DISP_J813_HEIGHT &&
          board->panel_stride == ASI_DISP_J813_STRIDE, "J813 board has the expected SDR panel and 60 Hz timing");
    check(asi_disp_edid_build(board->panel_width, board->panel_height, board->panel_width_mm,
                              board->panel_height_mm, built) == ASI_DISP_OK &&
          memcmp(built, g_edid_received, sizeof(built)) == 0,
          "edid: the driver's J813 EDID equals boot 74's received EDID byte for byte");

    if (all || !strcmp(which, "embedded")) {
        struct outcome o;
        /* unified: full WDDM2, the evidence rule (explicit accepted, NOTSPECIFIED rejected). */
        run_schedule("embedded", RULE_FULL_WDDM2, &o, cases);
        check(o.target_present && is_j813_raster(&o.target),
              "unified: the published target is explicit, the J813 raster (2640x1688, 267370000, 3342125/33, 3342125/55704)");
        check(o.first_ok && o.target_add_status_set && o.target_add_status == 0u,
              "unified: the target add is accepted under the full-WDDM2 rule (AgxDiagTargetAddStatus 0)");
        check(o.native_slot == 0 && o.fallback_slot == (int32_t)STATUS_NOT_SUPPORTED,
              "unified: telemetry records the explicit add in the native slot, fallback not attempted");
        check(o.monitor_creates == 0 && o.monitor_adds == 0 && o.monitor_modes_after == 1,
              "unified: RecommendMonitorModes adds no driver monitor mode at 60 Hz (no create, no add)");
        check(o.mon_skipped_set && o.mon_skipped == 1u && !o.mon_status_set,
              "unified: AgxDiagMonitorAddSkipped = 1 and AgxDiagMonitorAddStatus not written");
        check(o.edid_equal_to_target,
              "unified: the explicit target equals monitor.sys's EDID mode field for field (boot 74's EDID)");
        check(o.mon_count_set && o.mon_count == 1u, "unified: the census sees one monitor mode");
        check(o.da_num == o.target.VSyncFreq.Numerator && o.da_den == o.target.VSyncFreq.Denominator &&
              o.da_num == 3342125u && o.da_den == 55704u,
              "unified: DescribeAllocation reports the target's VSyncFreq (3342125/55704)");
        {
            /* The flip timer keeps the selected nominal cadence even though the published
             * raster frequency differs slightly. */
            const uint64_t exact = UINT64_C(10000000000);
            uint64_t sc = (uint64_t)o.period_after * o.mhz_after;
            uint64_t delta = sc > exact ? sc - exact : exact - sc;
            uint64_t raster_mhz = o.target.VSyncFreq.Denominator
                ? ((uint64_t)o.target.VSyncFreq.Numerator * 1000u + o.target.VSyncFreq.Denominator / 2u) /
                  o.target.VSyncFreq.Denominator : 0;
            uint64_t sc_mixed = (uint64_t)o.period_after * raster_mhz;
            uint64_t delta_mixed = sc_mixed > exact ? sc_mixed - exact : exact - sc_mixed;
            char x[400];
            check(g_sel_accepted > 0 && g_sel_disagree == 0 && g_sel_hz == 60u && g_sel_period == 166667u &&
                  g_sel_mhz == 60000u,
                  "unified: every J813 timing selection gives RefreshHz 60, period 166667, 60000 mHz");
            check(o.mhz_after == g_sel_mhz && o.period_after == g_sel_period && o.hz_after == g_sel_hz,
                  "unified: ActiveRefreshMilliHz and ActiveVsyncPeriod100ns are unchanged after the whole schedule");
            check(agxw_unified_cadence_matches(o.period_after, o.mhz_after) && delta == 20000u && o.mhz_after == 60000u,
                  "unified: the real cadence check passes the flip start's inputs: |166667 x 60000 - 10^10| = 20000, "
                  "allowed 60000 (one third of a step)");
            check(raster_mhz == 59998u && !agxw_unified_cadence_matches(o.period_after, (uint32_t)raster_mhz) &&
                      delta_mixed == 313334u,
                  "unified: counterfactual: had the raster's 59998 mHz reached the check beside 166667, it would refuse "
                  "(313334 > 59998)");
            snprintf(x, sizeof(x), "flip-start-margin delta=%llu allowed=%u mixed_raster_mhz=%llu mixed_delta=%llu "
                     "selections=%u\n", (unsigned long long)delta, o.mhz_after, (unsigned long long)raster_mhz,
                     (unsigned long long)delta_mixed, g_sel_accepted);
            if (g_trace) fputs(x, g_trace);
        }
        check_converges(&o, "embedded");
        write_json(cases, "embedded", &o, g_rule);
        ran++;
    }
    if (all || !strcmp(which, "opposite")) {
        /* VS8: the other dxgkrnl rule. The add sites run in the DDIs, after StartDevice returned: a
         * rejection fails the enumeration at TARGET_ADD_MODE with the raw status recorded, and that is all. */
        struct outcome o;
        run_schedule("opposite", RULE_DISPLAY_ONLY, &o, cases);
        check(o.first_status == STATUS_GRAPHICS_INVALID_FREQUENCY && o.first_step == APPLE_DISPLAY_ENUM_STEP_TARGET_ADD_MODE,
              "opposite rule: the enumeration fails at TARGET_ADD_MODE with STATUS_GRAPHICS_INVALID_FREQUENCY");
        check(o.target_add_status_set && o.target_add_status == (ULONG)STATUS_GRAPHICS_INVALID_FREQUENCY,
              "opposite rule: AgxDiagTargetAddStatus holds the raw 0xC01E030A");
        check(o.native_slot == (int32_t)STATUS_GRAPHICS_INVALID_FREQUENCY, "opposite rule: the native slot holds it");
        check(!o.target_present, "opposite rule: no target mode remains for DMM to pin");
        write_json(cases, "opposite", &o, g_rule);
        ran++;
    }
    if (!ran) { fprintf(stderr, "FAIL no scenario selected\n"); g_fail++; }
    printf("{\"result\": \"%s\", \"checks\": %d, \"failures\": %d, \"scenarios\": %d}\n",
           g_fail ? "FAIL" : "PASS", g_checks, g_fail, ran);
    return g_fail ? 1 : 0;
}
