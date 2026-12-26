/* SPDX-License-Identifier: MIT */
/*
 * What programs send to AppleScaler.sys (\\.\AppleScaler): one picture in, one
 * picture out. All addresses are the calling program's own.
 */
#ifndef APPLE_SCALER_IOCTL_H
#define APPLE_SCALER_IOCTL_H

#include <stdint.h>

#define APPLE_SCALER_ABI            1u
#define APPLE_SCALER_DEVICE_NAME    L"\\Device\\AppleScaler"
#define APPLE_SCALER_LINK_NAME      L"\\DosDevices\\AppleScaler"
#define APPLE_SCALER_USER_PATH_W    L"\\\\.\\AppleScaler"
#define FILE_DEVICE_APPLE_SCALER    0x8373u

#define IOCTL_SCALER_INFO CTL_CODE(FILE_DEVICE_APPLE_SCALER, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_SCALER_RUN \
    CTL_CODE(FILE_DEVICE_APPLE_SCALER, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

typedef enum _SCALER_FORMAT {
    ScalerBgra,                 /* bytes B, G, R, A */
    ScalerNv12,                 /* 4:2:0, 8 bit */
    ScalerNv16,                 /* 4:2:2, 8 bit */
    ScalerNv24,                 /* 4:4:4, 8 bit */
    ScalerP010,                 /* 4:2:0, 10 bit in the high bits of 16 */
    ScalerGrey,                 /* 8 bit; only to ScalerGrey */
    ScalerFormats
} SCALER_FORMAT;

typedef enum _SCALER_MATRIX {
    ScalerBt601,
    ScalerBt709,
    ScalerBt2020,
    ScalerMatrices
} SCALER_MATRIX;

/*
 * A part of a larger picture is the same thing with other addresses: those of
 * its first pixel, with the strides of the whole.
 */
typedef struct _SCALER_PICTURE {
    uint64_t Plane[2];          /* pixels or Y, then CbCr pairs (else 0) */
    uint32_t Stride[2];
    uint32_t Width;
    uint32_t Height;
    uint32_t Format;
    uint32_t Reserved;
} SCALER_PICTURE;

#define SCALER_FLAG_MIRROR_X    0x1u    /* left to right, after the turn */
#define SCALER_FLAG_MIRROR_Y    0x2u    /* top to bottom, after the turn */
#define SCALER_FLAG_FULL_RANGE  0x4u    /* Y'CbCr uses all values, not 16 to 235 */
#define SCALER_FLAGS            0x7u

typedef struct _SCALER_REQUEST {
    uint32_t Abi;
    uint32_t Flags;
    uint32_t Turns;             /* clockwise quarter turns, 0 to 3 */
    uint32_t Matrix;            /* of the Y'CbCr side; both sides have the same */
    SCALER_PICTURE Source;
    SCALER_PICTURE Target;
} SCALER_REQUEST;

typedef struct _SCALER_REPLY {
    uint32_t EngineMicroseconds;
    uint32_t Reserved;
} SCALER_REPLY;

typedef struct _SCALER_INFO {
    uint32_t Abi;
    uint32_t Ready;             /* 0: the engine did not go off and waits for a restart */
    uint32_t EngineId;
    uint32_t DartVersion;
    uint32_t Window[3];         /* the DART's window as the last start found it */
    uint32_t StartMicroseconds; /* of the last start */
    uint32_t LastStatus[4];     /* of the last job that failed */
    uint32_t LastState[3];
    uint32_t LastDartError;
    uint64_t Started;
    uint64_t Done;
    uint64_t Failed;
    uint64_t TimedOut;
} SCALER_INFO;

#endif
