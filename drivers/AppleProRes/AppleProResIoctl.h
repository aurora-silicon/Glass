/* SPDX-License-Identifier: MIT */
/*
 * What programs send to AppleProRes.sys (\\.\AppleProRes): whole frames.
 * All addresses are the calling program's own.
 */
#ifndef APPLE_PRORES_IOCTL_H
#define APPLE_PRORES_IOCTL_H

#include <stdint.h>

#define APPLE_PRORES_ABI            1u
#define APPLE_PRORES_DEVICE_NAME    L"\\Device\\AppleProRes"
#define APPLE_PRORES_LINK_NAME      L"\\DosDevices\\AppleProRes"
#define APPLE_PRORES_USER_PATH_W    L"\\\\.\\AppleProRes"
#define FILE_DEVICE_APPLE_PRORES    0x8372u

#define IOCTL_PRORES_INFO   CTL_CODE(FILE_DEVICE_APPLE_PRORES, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_PRORES_DECODE CTL_CODE(FILE_DEVICE_APPLE_PRORES, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_PRORES_ENCODE CTL_CODE(FILE_DEVICE_APPLE_PRORES, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

/* A picture has a Y plane and a CbCr plane. 16-bit samples have their data in the high bits. */
typedef enum _PRORES_LAYOUT {
    ProResNv16 = 0,             /* 4:2:2, 8 bit */
    ProResP216 = 1,             /* 4:2:2, 16 bit */
    ProResNv24 = 2,             /* 4:4:4, 8 bit */
    ProResP416 = 3,             /* 4:4:4, 16 bit */
    ProResLayouts
} PRORES_LAYOUT;

#define PRORES_LAYOUT_16_BIT 1u
#define PRORES_LAYOUT_444    2u

typedef enum _PRORES_PROFILE {
    ProResProxy,
    ProResLt,
    ProResStandard,
    ProResHq,
    ProRes4444,
    ProRes4444Xq,
    ProResProfiles
} PRORES_PROFILE;

typedef struct _PRORES_PLANES {
    uint32_t LumaStride;
    uint32_t ChromaStride;
    uint32_t ChromaOffset;
} PRORES_PLANES;

typedef struct _PRORES_REQUEST {
    uint32_t Abi;
    uint32_t Layout;            /* of the picture; must match the frame's 4:2:2 or 4:4:4 */
    uint64_t Source;
    uint64_t Target;
    uint32_t SourceBytes;
    uint32_t TargetBytes;
    uint32_t Width;
    uint32_t Height;
    PRORES_PLANES Planes;
    uint32_t Profile;           /* encode only, else 0 */
    uint8_t Primaries;          /* encode only: colour codes of ITU-T H.273 */
    uint8_t Transfer;
    uint8_t Matrix;
    uint8_t Reserved;
    uint32_t Reserved2;
} PRORES_REQUEST;

typedef struct _PRORES_REPLY {
    uint32_t BytesWritten;      /* encode: size of the frame */
    uint32_t EngineMicroseconds;
    uint32_t EngineStatus;
    uint32_t Reserved;
} PRORES_REPLY;

typedef struct _PRORES_INFO {
    uint32_t Abi;
    uint32_t Ready;             /* 0: the engine did not stop and waits for a restart */
    uint32_t EngineId;
    uint32_t DartVersion;
    uint32_t MaxBytes;
    uint32_t LastStatus;        /* of the last job that failed */
    uint32_t LastState[3];
    uint32_t LastDartError;
    uint64_t Decoded;
    uint64_t Encoded;
    uint64_t Failed;
    uint64_t TimedOut;
} PRORES_INFO;

#endif
