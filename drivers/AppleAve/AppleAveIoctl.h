/* SPDX-License-Identifier: MIT */
/*
 * AppleAveIoctl.h - Shared kernel/user IOCTL ABI for AppleAve.sys
 * (Apple M5 / T8142 Hardware Video Encoder driver).
 */
#ifndef APPLE_AVE_IOCTL_H_
#define APPLE_AVE_IOCTL_H_

#if defined(_KERNEL_MODE)
#include <ntddk.h>
typedef unsigned char uint8_t;
typedef signed char int8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef signed int int32_t;
typedef unsigned long long uint64_t;
typedef signed long long int64_t;
#else
#include <windows.h>
#include <winioctl.h>
#include <stdint.h>
#endif

#define APPLE_AVE_DEVICE_NAME      L"\\Device\\AppleAve"
#define APPLE_AVE_DOS_DEVICE_NAME  L"\\DosDevices\\AppleAve"
#define APPLE_AVE_USER_PATH        "\\\\.\\AppleAve"
#define APPLE_AVE_DEV0_NAME        L"\\Device\\AppleAve0"
#define APPLE_AVE_DOS0_NAME        L"\\DosDevices\\AppleAve0"
#define APPLE_AVE_DEV1_NAME        L"\\Device\\AppleAve1"
#define APPLE_AVE_DOS1_NAME        L"\\DosDevices\\AppleAve1"

#define FILE_DEVICE_APPLE_AVE      0x00008361u

#define IOCTL_AVE_GET_CAPS \
    CTL_CODE(FILE_DEVICE_APPLE_AVE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_AVE_OPEN_SESSION \
    CTL_CODE(FILE_DEVICE_APPLE_AVE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_AVE_ENCODE_FRAME \
    CTL_CODE(FILE_DEVICE_APPLE_AVE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_AVE_CLOSE_SESSION \
    CTL_CODE(FILE_DEVICE_APPLE_AVE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_AVE_RESET \
    CTL_CODE(FILE_DEVICE_APPLE_AVE, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define APPLE_AVE_ABI_VERSION      1u

/* Codec identifiers (matching Apple AVE wire protocol) */
#define APPLE_AVE_CODEC_H264       1u
#define APPLE_AVE_CODEC_HEVC       2u

/* Rate-control modes (matching Apple AVE firmware) */
#define APPLE_AVE_RC_CBR           2u
#define APPLE_AVE_RC_CQ            3u
#define APPLE_AVE_RC_VBR           4u

/* H.264 / HEVC profile identifiers */
#define APPLE_AVE_PROF_AUTO        0u
#define APPLE_AVE_H264_BASELINE    2u
#define APPLE_AVE_H264_MAIN        4u
#define APPLE_AVE_H264_HIGH        6u
#define APPLE_AVE_HEVC_MAIN        1u

/* Layout identifiers */
#define APPLE_AVE_LAYOUT_UNKNOWN   0u
#define APPLE_AVE_LAYOUT_9003_78_0 1u
#define APPLE_AVE_LAYOUT_26A428    2u
#define APPLE_AVE_LAYOUT_26B123    3u

/* Capabilities bitmask */
#define APPLE_AVE_CAP_H264         (1u << 0)
#define APPLE_AVE_CAP_HEVC         (1u << 1)
#define APPLE_AVE_CAP_FORCE_KEY    (1u << 2) /* APPLE_AVE_ENC_FORCE_KEY works on any frame */

/* Firmware states */
#define APPLE_AVE_FW_OFF           0u
#define APPLE_AVE_FW_RUNNING       1u
#define APPLE_AVE_FW_HALTED        2u
#define APPLE_AVE_FW_BROKEN        3u

/* Encode flags */
#define APPLE_AVE_ENC_FORCE_KEY    (1u << 0)

typedef struct _AVE_CAPS_OUT {
    uint32_t AbiVersion;
    uint32_t Ready;
    uint32_t FwState;
    uint32_t Capabilities;
    uint32_t LayoutId;
    uint32_t BootStage;
    uint32_t BootDeviceId;
    uint32_t DeviceType;
    uint32_t TextSize;
    uint32_t DataSize;
    uint32_t TextCrc32;
    uint32_t DataCrc32;
    uint32_t Hello[4];
    uint32_t CoprocCtrl;
    uint32_t CoprocStatus;
    uint32_t BootArgAfter;
    uint32_t MboxStatus;
    uint32_t DartVersion;
    uint32_t DartVaWidth;
    uint32_t DartPaWidth;
    uint32_t DartPageSize;
    uint32_t IoSlots;
    uint32_t T2hSlots;
    uint32_t LastError;
    uint32_t LastDartError;
    uint64_t Vcbar;
    uint64_t IpcFwBase;
    uint64_t LastDartFaultAddr;
    uint64_t FramesEncoded;
    uint64_t EncodeErrors;
    uint64_t ColdBoots;
    uint32_t ActiveSessions;
    uint32_t PowerOffs;       /* times the unused encoder was powered off (0 from older drivers) */
    char FwLogTail[256];
} AVE_CAPS_OUT;

typedef struct _AVE_OPEN_SESSION_IN {
    uint32_t Codec;           /* APPLE_AVE_CODEC_H264 or APPLE_AVE_CODEC_HEVC */
    uint32_t Width;           /* Visible width (pixels, even, 128..4096) */
    uint32_t Height;          /* Visible height (pixels, even, 128..2160) */
    uint32_t FpsNum;          /* Frame rate numerator (e.g. 60, 30) */
    uint32_t FpsDen;          /* Frame rate denominator (e.g. 1) */
    uint32_t Bitrate;         /* Target bitrate in bits/sec (e.g. 8000000) */
    uint32_t MaxBitrate;      /* Peak bitrate in VBR (0 = 2 * Bitrate) */
    uint32_t RcMode;          /* APPLE_AVE_RC_CBR / CQ / VBR */
    uint32_t Quality;         /* 0..100 for CQ mode */
    uint32_t GopSize;         /* Keyframe interval (0 = 120, 1 = intra-only H.264) */
    uint32_t Profile;         /* APPLE_AVE_PROF_AUTO or codec profile enum */
    uint32_t PrioritizeSpeed; /* 1 = throughput mode 5 (HEVC > 720p) */
    uint32_t Flags;           /* Reserved (0) */
    uint32_t Reserved[3];
} AVE_OPEN_SESSION_IN;

typedef struct _AVE_OPEN_SESSION_OUT {
    uint32_t Status;          /* 0 = OK */
    uint32_t Stride;          /* Required NV12 line stride in bytes (ALIGN(Width, 64)) */
    uint32_t InputSize;       /* Total NV12 buffer size mapped at InputUserVa */
    uint32_t MaxCodedSize;    /* Output buffer capacity mapped at OutputUserVa */
    uint32_t ActiveSlots;     /* Firmware Process slots (3 for low-delay IPPP) */
    uint32_t Level;           /* Selected 1-based level enum */
    uint64_t InputUserVa;     /* Caller user-mode VA for zero-copy NV12 input */
    uint64_t OutputUserVa;    /* Caller user-mode VA for assembled Annex-B output */
} AVE_OPEN_SESSION_OUT;

typedef struct _AVE_ENCODE_FRAME_IN {
    uint32_t Bitrate;         /* Dynamic bitrate update in bps (0 = keep current) */
    uint32_t Flags;           /* APPLE_AVE_ENC_FORCE_KEY */
    uint64_t Pts;             /* Caller timestamp echo */
    uint32_t TimeoutMs;       /* 0 = default (5000 ms) */
    uint32_t Reserved;
} AVE_ENCODE_FRAME_IN;

typedef struct _AVE_ENCODE_FRAME_OUT {
    uint32_t Status;          /* 0 = OK, non-zero = firmware/driver error */
    uint32_t FwStatus;        /* Raw firmware reply status word */
    uint32_t CodedBytes;      /* Valid Annex-B bytes written to OutputUserVa */
    uint32_t ParamSetBytes;   /* Prefix SPS/PPS/VPS bytes inside CodedBytes */
    uint32_t SliceHdrBytes;   /* HEVC slice header bytes inside CodedBytes */
    uint32_t IsKeyframe;      /* 1 if IDR / CRA / BLA */
    uint32_t FrameOrdinal;    /* 0-based frame counter */
    uint32_t ElapsedUs;       /* Hardware encode wall-clock microseconds */
    uint32_t DartError;       /* Non-zero if a DART fault occurred */
    uint32_t Reserved;
    uint64_t DartFaultAddr;
    uint64_t Pts;
} AVE_ENCODE_FRAME_OUT;

typedef struct _AVE_RESET_IN {
    uint32_t BootDeviceId;    /* 0 = keep current / default */
    uint32_t DeviceType;      /* 0 = keep current / default */
    uint32_t Flags;           /* 1 = force cold reboot immediately */
    uint32_t Reserved;
} AVE_RESET_IN;

#endif /* APPLE_AVE_IOCTL_H_ */
