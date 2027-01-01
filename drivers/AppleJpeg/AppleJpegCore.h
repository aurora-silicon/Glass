/* SPDX-License-Identifier: MIT */
/*
 * AppleJpegCore.h - what one job on the Apple JPEG engine looks like.
 *
 * No I/O and no allocation: every function turns numbers into a list of
 * register writes, or into buffer sizes. The driver plays the lists, and the
 * host test compares them.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "AppleJpegIoctl.h"

#define JPEG_REG_BYTES          0x4000u

/* Engine revision (+0x1c4) this code programs; the stepping is ignored.
 * M5 family (T8142, T6050, T6051) shares 0x00110010. */
#define JPEG_REV_MASK           0xffff0fffu
#define JPEG_REV_M5             0x00110010u
#define JPEG_REV_T8142          JPEG_REV_M5

/* Registers the driver itself reads or writes. */
#define JPEG_RUN                0x0000u
#define JPEG_PHASE              0x0008u
#define JPEG_INT_ENABLE         0x0020u
#define JPEG_STATUS             0x0024u
#define JPEG_DIRECTION          0x002cu
#define JPEG_PREFETCH_IN        0x0154u
#define JPEG_PREFETCH_OUT       0x0158u
#define JPEG_REVISION           0x01c4u
#define JPEG_START              0x1004u
#define JPEG_RESTART            0x1014u
#define JPEG_BYTES_WRITTEN      0x1020u
#define JPEG_INT_CAUSE          0x102cu
#define JPEG_BAD_STREAM         0x1030u

#define JPEG_STATUS_DONE        0x01u
#define JPEG_STATUS_ERRORS      0xfeu
#define JPEG_INT_CAUSE_DONE     0x80000000u

/* Values of JPEG_PHASE. */
#define JPEG_PHASE_RESET        0x100u
#define JPEG_PHASE_SETUP        0x13eu
#define JPEG_PHASE_IDENTIFY     0x147u
#define JPEG_PHASE_OPEN         0x17fu
#define JPEG_PHASE_IDLE         0x743u
#define JPEG_PHASE_ENCODE       0x74fu
#define JPEG_PHASE_DECODE       0x757u

/* How often the colour planes are sampled. */
typedef enum _JPEG_SAMPLING {
    JpegSampling420 = 0,
    JpegSampling422 = 1,
    JpegSampling444 = 2,
    JpegSamplingGrey = 3
} JPEG_SAMPLING;

typedef struct _JPEG_WRITE {
    uint32_t Offset;
    uint32_t Value;
} JPEG_WRITE;

/* The longest list (an encode job) has 236 writes. */
#define JPEG_MAX_WRITES         320u

typedef struct _JPEG_LIST {
    uint32_t Count;
    uint32_t Overflow;
    JPEG_WRITE Writes[JPEG_MAX_WRITES];
} JPEG_LIST;

/* Two planes in one buffer: Y, then CbCr pairs. */
typedef struct _JPEG_SURFACE {
    uint32_t LumaStride;
    uint32_t ChromaStride;
    uint32_t ChromaOffset;
    uint32_t Bytes;
} JPEG_SURFACE;

typedef struct _JPEG_PICTURE {
    uint32_t Width;
    uint32_t Height;
    uint32_t Sampling;          /* JPEG_SAMPLING */
} JPEG_PICTURE;

typedef struct _JPEG_DECODE {
    JPEG_PICTURE Picture;
    uint32_t OutputSampling;    /* 420, 422 or 444 */
    uint64_t Input;             /* device addresses, all aligned to 32 */
    uint32_t InputBytes;
    uint64_t Output;
    uint32_t OutputBytes;
} JPEG_DECODE;

typedef struct _JPEG_ENCODE {
    JPEG_PICTURE Picture;
    uint32_t Quality;           /* 1 to 100 */
    uint32_t RestartInterval;   /* in MCUs, 0 for none */
    uint64_t Input;
    uint32_t InputBytes;
    uint64_t Output;
    uint32_t OutputBytes;
} JPEG_ENCODE;

typedef enum _JPEG_RESULT {
    JpegOk = 0,
    JpegBadArgument,
    JpegNotSupported,           /* a valid JPEG this engine does not decode */
    JpegBadStream,
    JpegBufferTooSmall
} JPEG_RESULT;

/* Reads a JPEG's headers. HasHuffman is 0 for camera frames without tables. */
JPEG_RESULT JpegParse(const uint8_t *Data, size_t Bytes, JPEG_PICTURE *Picture, uint32_t *HasHuffman);

/* The buffer a decode fills (whole MCUs) and the one an encode reads. */
JPEG_RESULT JpegDecodeSurface(const JPEG_PICTURE *Picture, uint32_t OutputSampling, JPEG_SURFACE *Surface);
JPEG_RESULT JpegEncodeSurface(const JPEG_PICTURE *Picture, JPEG_SURFACE *Surface);

/* What a program sees of a picture: no padding, and rows where it wants them. */
typedef struct _JPEG_ROWS {
    uint32_t LumaBytes, LumaRows;
    uint32_t ChromaBytes, ChromaRows;
} JPEG_ROWS;

void JpegVisibleRows(const JPEG_PICTURE *Picture, uint32_t Sampling, JPEG_ROWS *Rows);
JPEG_RESULT JpegPlanesFit(const JPEG_ROWS *Rows, const JPEG_PLANES *Planes, uint32_t Bytes);

/* Register lists. The driver polls between Reset and Streams, see AppleJpeg.c. */
void JpegListReset(JPEG_LIST *List);
void JpegListStreams(JPEG_LIST *List, uint32_t Stream);
JPEG_RESULT JpegListDecode(JPEG_LIST *List, const JPEG_DECODE *Job);
JPEG_RESULT JpegListEncode(JPEG_LIST *List, const JPEG_ENCODE *Job);
