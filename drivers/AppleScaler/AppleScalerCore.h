/* SPDX-License-Identifier: MIT */
/*
 * The scaler of Apple Silicon Macs with the M5: how a job looks in memory. A
 * small processor in front of the engine takes a list of blocks, streams them
 * into the engine's registers and cuts the picture into tiles itself. No
 * hardware access here.
 */
#ifndef APPLE_SCALER_CORE_H
#define APPLE_SCALER_CORE_H

#include <stddef.h>
#include <stdint.h>

#include "AppleScalerIoctl.h"

#define SCALER_MIN_SIDE         64u
#define SCALER_MAX_SIDE         4096u
#define SCALER_MAX_PIXELS       (3840u * 2160u)
#define SCALER_MAX_RATIO        4u              /* down or up, per axis */

/* Block lists hold a place in the first 2 GB of the DART's window, in steps of 128 bytes. */
#define SCALER_WINDOW_BYTES     0x80000000u
#define SCALER_IMAGE_BYTES      0x14000u        /* all blocks of one job */
#define SCALER_BLOCKS           10u
#define SCALER_RECORD_WORDS     (4u + 2u * SCALER_BLOCKS)
#define SCALER_NUMBER_MASK      0xffffffu

typedef enum _SCALER_RESULT {
    ScalerOk,
    ScalerBadArgument,
    ScalerNotSupported
} SCALER_RESULT;

/* A picture as the driver keeps it for the engine. */
typedef struct _SCALER_SURFACE {
    uint32_t Planes;
    uint32_t Stride[2];
    uint32_t RowBytes[2];       /* without padding */
    uint32_t Rows[2];
    uint32_t Offset[2];
    uint32_t Bytes;
} SCALER_SURFACE;

typedef struct _SCALER_SIDE {
    uint32_t Format;
    uint32_t Width;
    uint32_t Height;
} SCALER_SIDE;

typedef struct _SCALER_JOB {
    SCALER_SIDE Source;
    SCALER_SIDE Target;
    uint32_t Flags;
    uint32_t Turns;
    uint32_t Matrix;
} SCALER_JOB;

/* Where the parts of a job are, as the engine sees them. */
typedef struct _SCALER_PLACES {
    uint64_t Source[2];
    uint64_t Target[2];
    uint64_t Lines;
    uint32_t Number;            /* 1 to SCALER_NUMBER_MASK */
} SCALER_PLACES;

SCALER_RESULT ScalerSurface(const SCALER_SIDE *Side, SCALER_SURFACE *Surface);

/* Only what the engine was seen to do right. */
SCALER_RESULT ScalerCheck(const SCALER_JOB *Job);

/*
 * Fills the blocks of a job, SCALER_IMAGE_BYTES at Image, without its places.
 * *LineBytes is how much memory the engine wants for lines between its tiles.
 */
SCALER_RESULT ScalerBuild(const SCALER_JOB *Job, uint32_t *Image, uint32_t *LineBytes);
void ScalerPlace(uint32_t *Image, const SCALER_PLACES *Places);

/* The block list for blocks at ImageOffset in the window. */
void ScalerRecord(uint32_t Record[SCALER_RECORD_WORDS], uint32_t ImageOffset, uint32_t Number);

/* Moves a ring pointer: bit 31 flips with every round. */
uint32_t ScalerAdvance(uint32_t Pointer, uint32_t Words, uint32_t RingWords);

#endif
