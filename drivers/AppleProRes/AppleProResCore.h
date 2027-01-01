/* SPDX-License-Identifier: MIT */
/*
 * The ProRes engine of Apple Silicon Macs: registers, job descriptors and the
 * checks a frame must pass before the engine sees it. No hardware access here.
 */
#ifndef APPLE_PRORES_CORE_H
#define APPLE_PRORES_CORE_H

#include <stddef.h>
#include <stdint.h>

#include "AppleProResIoctl.h"

/* Engine registers. */
#define PRORES_REG_BYTES        0x4000u
#define PRORES_ID               0x000u
#define PRORES_ID_APR_L0        0x40018u
#define PRORES_ID_T8142         PRORES_ID_APR_L0
#define PRORES_MODE             0x008u
#define PRORES_MODE_OFF         0x0u
#define PRORES_MODE_RUN         0xdu
#define PRORES_INT_ENABLE       0x00cu
#define PRORES_INT_STATUS       0x010u          /* written ones clear */
#define PRORES_INT_DONE         0x1u
#define PRORES_INT_ERROR        0x2u
#define PRORES_STATE(n)         (0x014u + 4u * (n))
#define PRORES_LAST_JOB         PRORES_STATE(1u) /* high half: number of the last finished decode */
#define PRORES_RING_BYTES       0x100u
#define PRORES_RING_LOW         0x104u
#define PRORES_RING_HIGH        0x108u
#define PRORES_RING_HEAD        0x10cu
#define PRORES_RING_TAIL        0x110u
#define PRORES_SCRATCH_LOW(n)   ((n) != 0u ? 0x70cu : 0x38cu)
#define PRORES_SCRATCH_HIGH(n)  ((n) != 0u ? 0x710u : 0x390u)
#define PRORES_WEIGHT(chroma, set, i) (((chroma) != 0u ? 0x1000u : 0x800u) + 0x80u * (set) + 4u * (i))
#define PRORES_WEIGHT_SETS      5u
#define PRORES_WEIGHT_WORDS     32u
#define PRORES_DC(i)            (0x1800u + 4u * (i))
#define PRORES_DC_WORDS         112u

#define PRORES_RING_SIZE        0x20000u
#define PRORES_RING_POINTER     0x1ffffffu
#define PRORES_SCRATCH_SIZE     0x200000u
#define PRORES_DECODE_BYTES     0x100u
#define PRORES_ENCODE_BYTES     0x180u
#define PRORES_ENCODE_MIN       0x1000u         /* smallest output buffer */

#define PRORES_MIN_SIDE         16u
#define PRORES_MAX_SIDE         0xffffu
#define PRORES_MAX_PIXELS       0x10000000u

typedef enum _PRORES_RESULT {
    ProResOk,
    ProResBadArgument,
    ProResNotSupported,
    ProResBadStream,
    ProResBufferTooSmall
} PRORES_RESULT;

typedef struct _PRORES_PICTURE {
    uint32_t Width;
    uint32_t Height;
    uint32_t Is444;
    uint32_t HasAlpha;          /* the engine leaves it out */
    uint8_t Primaries;
    uint8_t Transfer;
    uint8_t Matrix;
} PRORES_PICTURE;

/* A picture as the engine reads and writes it. */
typedef struct _PRORES_SURFACE {
    PRORES_PLANES Planes;
    uint32_t LumaBytes;         /* of one row, without padding */
    uint32_t ChromaBytes;
    uint32_t Bytes;
} PRORES_SURFACE;

typedef struct _PRORES_DECODE {
    uint32_t Width;
    uint32_t Height;
    uint32_t Layout;
    PRORES_PLANES Planes;
    uint64_t Input;
    uint64_t Output;
    uint16_t Number;            /* never 0 */
} PRORES_DECODE;

typedef struct _PRORES_ENCODE {
    uint32_t Width;
    uint32_t Height;
    uint32_t Layout;
    uint32_t Profile;
    PRORES_PLANES Planes;
    uint64_t Input;
    uint64_t Output;
    uint32_t OutputBytes;
    uint8_t Primaries;
    uint8_t Transfer;
    uint8_t Matrix;
} PRORES_ENCODE;

/*
 * The start-up table: register settings that belong to the chip. They are not
 * part of this driver; it reads them from a file made on the user's own Mac
 * (tools/pack-tunables.py).
 */
#define PRORES_TABLE_ROWS       128u            /* most rows in one block */
#define PRORES_TABLE_MAX_BYTES  0x2000u

typedef enum _PRORES_BLOCK {    /* also the order in the file, counted from 1 */
    ProResBlockSystem,
    ProResBlockEngine,
    ProResBlockWrapper,
    ProResBlockControl,
    ProResBlocks
} PRORES_BLOCK;

typedef struct _PRORES_ROW {
    uint32_t Offset;
    uint32_t Mask;
    uint32_t Value;
} PRORES_ROW;

typedef struct _PRORES_TABLE {
    uint32_t Count[ProResBlocks];
    PRORES_ROW Row[ProResBlocks][PRORES_TABLE_ROWS];
} PRORES_TABLE;

/* Limit[i] is the size of block i's register window, or 0 if the chip omits block i. */
PRORES_RESULT ProResTableParse(const uint8_t *File, uint32_t Bytes, uint32_t ChipId,
                               const uint32_t Limit[ProResBlocks], PRORES_TABLE *Table);

/*
 * Checks a whole frame. The engine gets no length: it follows the sizes inside
 * the frame, so each of them is checked here, on memory nobody else can write.
 */
PRORES_RESULT ProResParse(const uint8_t *Frame, uint32_t Bytes, PRORES_PICTURE *Picture);

PRORES_RESULT ProResSurface(uint32_t Width, uint32_t Height, uint32_t Layout, PRORES_SURFACE *Surface);
PRORES_RESULT ProResPlanesFit(const PRORES_SURFACE *Surface, uint32_t Height, const PRORES_PLANES *Planes,
                              uint32_t Bytes);

PRORES_RESULT ProResDecodeJob(const PRORES_DECODE *Decode, uint8_t Job[PRORES_DECODE_BYTES]);
PRORES_RESULT ProResEncodeJob(const PRORES_ENCODE *Encode, uint8_t Job[PRORES_ENCODE_BYTES]);

/* What an encoded frame can need at most. */
uint32_t ProResEncodedBytes(uint32_t Width, uint32_t Height, uint32_t Layout);

/* The size of the frame the engine wrote, or 0 if there is none. */
uint32_t ProResFrameBytes(const uint8_t *Frame, uint32_t Capacity);

uint32_t ProResWeightWord(uint32_t Chroma, uint32_t Set, uint32_t Index);
uint32_t ProResDcWord(uint32_t Index);

#endif
