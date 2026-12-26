/* SPDX-License-Identifier: MIT */
/* AppleJpegIoctl.h - what programs send to \\.\AppleJpeg. */
#pragma once

#include <stdint.h>

#define APPLE_JPEG_DEVICE_NAME  L"\\Device\\AppleJpeg"
#define APPLE_JPEG_LINK_NAME    L"\\DosDevices\\AppleJpeg"
#define APPLE_JPEG_USER_PATH_W  L"\\\\.\\AppleJpeg"

#define FILE_DEVICE_APPLE_JPEG  0x00008371u
#define APPLE_JPEG_ABI          1u

#define IOCTL_JPEG_INFO         CTL_CODE(FILE_DEVICE_APPLE_JPEG, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_JPEG_DECODE       CTL_CODE(FILE_DEVICE_APPLE_JPEG, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_JPEG_ENCODE       CTL_CODE(FILE_DEVICE_APPLE_JPEG, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

/* Where the two planes of a picture lie in the program's buffer: Y at 0, CbCr pairs at ChromaOffset. */
typedef struct _JPEG_PLANES {
    uint32_t LumaStride;
    uint32_t ChromaStride;
    uint32_t ChromaOffset;
} JPEG_PLANES;

typedef struct _JPEG_INFO {
    uint32_t Abi;
    uint32_t Engines;               /* that take jobs now */
    uint32_t Revision;              /* engine register +0x1c4 */
    uint32_t DartVersion;
    uint32_t MaxBytes;              /* of either buffer */
    uint32_t Reserved;
    uint64_t Decoded;
    uint64_t Encoded;
    uint64_t Failed;
    uint64_t TimedOut;
    uint32_t LastStatus;            /* engine registers of the last failed job */
    uint32_t LastCause;
    uint32_t LastDartError;
    uint32_t LastReset;             /* 1: the engine did not answer its reset */
} JPEG_INFO;

/*
 * Decode: Source is a baseline JPEG with its Huffman tables, Target the picture.
 * Encode: Source is the picture, Target the JPEG.
 * Sampling is that of the picture; a decode may ask for another than the JPEG has.
 */
typedef struct _JPEG_REQUEST {
    uint32_t Abi;
    uint32_t Sampling;              /* 0: 4:2:0 (NV12), 1: 4:2:2 (NV16), 2: 4:4:4 (NV24), 3: grey, encode only */
    uint64_t Source;                /* user addresses */
    uint64_t Target;
    uint32_t SourceBytes;
    uint32_t TargetBytes;
    uint32_t Width;                 /* must be the JPEG's for a decode */
    uint32_t Height;
    JPEG_PLANES Planes;
    uint32_t Quality;               /* encode: 1 to 100 */
    uint32_t RestartInterval;       /* encode: in blocks of the coding grid, 0 for none */
    uint32_t Reserved;
} JPEG_REQUEST;

typedef struct _JPEG_REPLY {
    uint32_t BytesWritten;          /* encode: the JPEG's size */
    uint32_t CodedSampling;         /* decode: what the JPEG had */
    uint32_t EngineStatus;
    uint32_t EngineCause;
    uint32_t EngineMicroseconds;
    uint32_t Engine;
} JPEG_REPLY;
