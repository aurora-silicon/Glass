/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

#ifndef CTL_CODE
#define FILE_DEVICE_UNKNOWN 0x00000022
#define METHOD_BUFFERED     0
#define METHOD_IN_DIRECT    1
#define FILE_ANY_ACCESS     0
#define CTL_CODE(DeviceType, Function, Method, Access) \
    (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#endif

#define APPLE_DISPEXT_NT_DEVICE_NAME      L"\\Device\\AppleDisplayExt"
#define APPLE_DISPEXT_DOS_DEVICE_NAME     L"\\DosDevices\\AppleDisplayExt"
#define APPLE_DISPEXT_WIN32_DEVICE_NAME   "\\\\.\\AppleDisplayExt"
#define APPLE_DISPEXT_WIN32_DEVICE_NAME_W L"\\\\.\\AppleDisplayExt"

/* "<device name>\\<port>" addresses one USB-C port, numbered as AppleTypeC does. Several
 * ports can share one display engine; a port that has none reads as STATE_INIT. */
#define APPLE_DISPEXT_MAX_PORTS           4u

#define APPLE_DISPEXT_MAX_MODES           128u

/* Driver state machine values */
#define APPLE_DISPEXT_STATE_INIT          0u
#define APPLE_DISPEXT_STATE_RTKIT_UP      1u
#define APPLE_DISPEXT_STATE_DPTX_READY    2u
#define APPLE_DISPEXT_STATE_HPD_HIGH      3u
#define APPLE_DISPEXT_STATE_STREAMING     4u
#define APPLE_DISPEXT_STATE_ERROR         5u

typedef struct _APPLE_DISPEXT_TIMING_MODE {
    uint32_t Valid;
    uint32_t Width;
    uint32_t Height;
    uint16_t FpsFrac;
    uint16_t FpsInt;
    uint32_t Reserved[2];
} APPLE_DISPEXT_TIMING_MODE;

typedef struct _APPLE_DISPEXT_STATUS {
    uint32_t Version;
    uint32_t State;
    uint32_t PortIndex;
    uint32_t DpConnected;
    uint32_t Hpd;
    uint32_t PowerOn;
    uint32_t LinkRateMbps;
    uint32_t ActiveLanes;
    uint32_t TimingModeCount;
    uint32_t ColorModeCount;
    uint32_t ActiveWidth;
    uint32_t ActiveHeight;
    uint32_t ActiveFps;
    uint32_t ActiveStride;
    uint32_t SwapCount;
    uint32_t DptxApCallCount;
    int32_t  LastError;
    uint32_t LastStep;
    uint64_t RtkitEndpointsMask;
    uint64_t FbIova[2];
    APPLE_DISPEXT_TIMING_MODE Modes[APPLE_DISPEXT_MAX_MODES];
} APPLE_DISPEXT_STATUS;

typedef struct _APPLE_DISPEXT_SET_MODE_REQ {
    uint32_t Width;
    uint32_t Height;
    uint32_t FpsInt;
} APPLE_DISPEXT_SET_MODE_REQ;

#define APPLE_DISPEXT_PRESENT_FLAG_BLANK  1u

typedef struct _APPLE_DISPEXT_PRESENT_REQ {
    uint32_t Width;
    uint32_t Height;
    uint32_t Pitch;
    uint32_t Flags;
} APPLE_DISPEXT_PRESENT_REQ;

#define IOCTL_APPLE_DISPEXT_GET_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_SET_MODE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_PRESENT_FRAME \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_IN_DIRECT, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_TEST_PATTERN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_RECONNECT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _APPLE_DISPEXT_COLOR_MODE {
    uint32_t Valid;
    uint32_t Colorimetry;
    uint32_t Eotf;
    uint32_t Encoding;
    uint32_t Bpp;
    uint32_t Pad;
} APPLE_DISPEXT_COLOR_MODE;

typedef struct _APPLE_DISPEXT_COLOR_INFO {
    uint32_t ActiveColorIdx;
    uint32_t ColorModeCount;
    uint32_t LayerFmt;
    uint32_t LayerColorspace;
    uint32_t LayerEotf;
    uint32_t UseSetSurface;
    APPLE_DISPEXT_COLOR_MODE Modes[16];
} APPLE_DISPEXT_COLOR_INFO;

typedef struct _APPLE_DISPEXT_COLOR_CFG {
    uint32_t ColorIdx;       /* 0xFFFFFFFF = keep current */
    uint32_t LayerFmt;       /* 0 = keep current */
    uint32_t LayerColorspace;/* 0xFFFFFFFF = keep current */
    uint32_t LayerEotf;      /* 0 = keep current */
    uint32_t UseSetSurface;  /* 0 = SWAP_SET_LAYER, 1 = SET_SURFACE */
} APPLE_DISPEXT_COLOR_CFG;

#define IOCTL_APPLE_DISPEXT_GET_COLOR_INFO \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_APPLE_DISPEXT_SET_COLOR_CFG \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* -------------------------------------------------------------------------
 * Bring-up diagnostics: read-only snapshot of one port's dcpext ASC and DARTs.
 * STATUS_DEVICE_NOT_READY until a display has made the driver map that dcpext.
 * ------------------------------------------------------------------------- */
#define APPLE_DISPEXT_DIAG_MAX_RUNS       96u

typedef struct _APPLE_DISPEXT_DART_RUN {
    uint64_t Iova;
    uint64_t Pa;
    uint32_t Pages;          /* 16 KiB pages */
    uint32_t OsOwnedPages;   /* pages inside the OS-managed physical memory ranges */
    uint64_t PteFlags;       /* PTE with the address field removed */
} APPLE_DISPEXT_DART_RUN;

typedef struct _APPLE_DISPEXT_DART_DIAG {
    uint64_t Pa;
    uint64_t RootPa;
    uint32_t Sid;
    uint32_t Params1;
    uint32_t Params3;
    uint32_t Params4;
    uint32_t Protect;
    uint32_t ProtectLock;
    uint32_t Tcr;
    uint32_t Ttbr;
    uint32_t TlbCmd;
    uint32_t Error;
    uint32_t ErrorMask;
    uint32_t ErrorAddrLo;
    uint32_t ErrorAddrHi;
    uint32_t ErrorStreams;
    uint32_t ErrIrqStatus;
    uint32_t RootOsOwned;
    uint32_t L1Valid;
    uint32_t L2OsOwned;
    uint32_t TotalPages;
    uint32_t TotalOsOwnedPages;
    uint32_t RunCount;       /* total runs found; only the first MAX_RUNS are stored */
    uint32_t Reserved;
    APPLE_DISPEXT_DART_RUN Runs[APPLE_DISPEXT_DIAG_MAX_RUNS];
} APPLE_DISPEXT_DART_DIAG;

/* State around RTKit boot attempts; First* is never overwritten by a retry. */
typedef struct _APPLE_DISPEXT_BOOT_RECORD {
    uint32_t Attempts;
    int32_t  FirstResult;
    int32_t  LastResult;
    uint32_t FirstBootStep;
    uint32_t FirstBootMode;
    uint32_t CpuControlBefore;
    uint32_t CpuStatusBefore;
    uint32_t A2iBefore;
    uint32_t I2aBefore;
    uint32_t DartErrorBefore;
    uint32_t CpuStatusAfter;
    uint32_t A2iAfter;
    uint32_t I2aAfter;
    uint32_t DartErrorAfter;
    uint32_t DartErrorAddrLoAfter;
    uint32_t DartErrorAddrHiAfter;
} APPLE_DISPEXT_BOOT_RECORD;

typedef struct _APPLE_DISPEXT_HW_DIAG {
    uint32_t Version;
    uint32_t PortIndex;
    uint32_t HwSource;
    uint32_t ActivePort;
    uint64_t CoprocPa;
    uint32_t CpuControl;
    uint32_t CpuStatus;
    uint32_t A2iControl;
    uint32_t I2aControl;
    APPLE_DISPEXT_BOOT_RECORD Boot;
    APPLE_DISPEXT_DART_DIAG DcpDart;
    APPLE_DISPEXT_DART_DIAG DispDart;
} APPLE_DISPEXT_HW_DIAG;

/* in: uint32_t port index; out: APPLE_DISPEXT_HW_DIAG */
#define IOCTL_APPLE_DISPEXT_GET_HW_DIAG \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x808, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* in: uint32_t port index used by handles without a port; both ports stay up */
#define IOCTL_APPLE_DISPEXT_SELECT_PORT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x809, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _APPLE_DISPEXT_WAIT_EVENT_REQ {
    uint32_t LastSeq;
} APPLE_DISPEXT_WAIT_EVENT_REQ;

typedef struct _APPLE_DISPEXT_WAIT_EVENT_RESP {
    uint32_t EventSeq;
    uint32_t OnlineMask; /* bit p = 1 when port p is STREAMING with HPD high */
} APPLE_DISPEXT_WAIT_EVENT_RESP;

/* in: APPLE_DISPEXT_WAIT_EVENT_REQ; out: APPLE_DISPEXT_WAIT_EVENT_RESP.
 * Completes immediately if EventSeq != LastSeq, otherwise pends until any
 * port's streaming/HPD state changes. */
#define IOCTL_APPLE_DISPEXT_WAIT_EVENT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x80A, METHOD_BUFFERED, FILE_ANY_ACCESS)
