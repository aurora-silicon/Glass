/* SPDX-License-Identifier: MIT */
/* ProResMedia.c - see ProResMedia.h. */

#include "ProResMedia.h"

#include <stddef.h>
#include <string.h>

static uint32_t Be16(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t Be32(const uint8_t *p)
{
    return Be16(p) << 16 | Be16(p + 2);
}

/* ------------------------------------------------- sample description */

#define STSD_HEADER     16u     /* size, "stsd", version and flags, number of entries */
#define ENTRY_HEADER    86u     /* a picture's entry before the boxes in it */

static int IsProRes(const uint8_t *Code)
{
    static const char Codes[6][5] = { "apco", "apcs", "apcn", "apch", "ap4h", "ap4x" };
    unsigned i;

    for (i = 0; i < 6u; i++) {
        if (memcmp(Code, Codes[i], 4) == 0) {
            return 1;
        }
    }
    return 0;
}

int ProResMediaParse(const uint8_t *Box, uint32_t Bytes, PRORES_MEDIA *Media)
{
    const uint8_t *Entry;
    uint32_t Left, At;

    memset(Media, 0, sizeof(*Media));
    if (Bytes < STSD_HEADER + ENTRY_HEADER) {
        return 0;
    }
    if (Be32(Box) < Bytes) {
        Bytes = Be32(Box);                              /* what follows the box is not part of it */
    }
    if (Bytes < STSD_HEADER + ENTRY_HEADER || memcmp(Box + 4, "stsd", 4) != 0 || Be32(Box + 12) == 0u) {
        return 0;
    }
    Entry = Box + STSD_HEADER;
    Left = Be32(Entry);
    if (Left < ENTRY_HEADER || Left > Bytes - STSD_HEADER || !IsProRes(Entry + 4)) {
        return 0;
    }
    Media->Width = Be16(Entry + 32);
    Media->Height = Be16(Entry + 34);
    for (At = ENTRY_HEADER; Left - At >= 8u;) {
        const uint8_t *Inner = Entry + At;
        const uint32_t Size = Be32(Inner);

        if (Size < 8u || Size > Left - At) {
            break;                                      /* QuickTime may end the list with a zero */
        }
        if (memcmp(Inner + 4, "colr", 4) == 0 && Size >= 18u &&
            (memcmp(Inner + 8, "nclc", 4) == 0 || memcmp(Inner + 8, "nclx", 4) == 0)) {
            Media->HasColour = 1u;
            Media->Primaries = (uint16_t)Be16(Inner + 12);
            Media->Transfer = (uint16_t)Be16(Inner + 14);
            Media->Matrix = (uint16_t)Be16(Inner + 16);
            Media->FullRange = Inner[11] == 'x' && Size >= 19u && (Inner[18] & 0x80u) != 0u;
        } else if (memcmp(Inner + 4, "fiel", 4) == 0 && Size >= 9u) {
            Media->Interlaced = Inner[8] > 1u;
        }
        At += Size;
    }
    return Media->Width != 0u && Media->Height != 0u;
}

/* ------------------------------------------------------------ pictures */

uint64_t ProResMediaBytes(uint32_t Stride, uint32_t Height)
{
    const uint64_t Rows = ((uint64_t)Height + 1u) & ~1ull;

    return Stride * (Rows + Rows / 2u);
}

/* Luma rows of a buffer without padding: two thirds of all its rows. 0: it is not made of whole ones. */
static uint32_t LumaRows(uint32_t Bytes, uint32_t Row)
{
    return Bytes % Row == 0u && Bytes / Row % 3u == 0u ? Bytes / Row / 3u * 2u : 0u;
}

uint32_t ProResMediaRows(uint32_t Pitch, uint32_t Length, uint32_t Tight, uint32_t Row, uint32_t Rows)
{
    uint32_t All;

    if (Row == 0u || Rows == 0u || Pitch < Row) {
        return 0;
    }
    All = LumaRows(Tight, Row);                         /* a buffer as wide as the picture */
    if (All < Rows || ProResMediaBytes(Pitch, All) > Length) {
        All = LumaRows(Length, Pitch);                  /* a wider one, without padding at its end */
    }
    return All >= Rows ? All : 0u;
}

/* 10 bits at the top of 16, rounded. */
static uint16_t Ten(uint32_t Value)
{
    Value += 0x20u;
    return (uint16_t)((Value > 0xffffu ? 0xffffu : Value) & 0xffc0u);
}

static void Luma16(uint16_t *restrict To, const uint16_t *restrict From, uint32_t Count)
{
    uint32_t i;

    for (i = 0; i < Count; i++) {
        To[i] = Ten(From[i]);
    }
}

static void Pair16(uint16_t *restrict To, const uint16_t *restrict A, const uint16_t *restrict B, uint32_t Count)
{
    uint32_t i;

    for (i = 0; i < Count; i++) {
        To[i] = Ten(((uint32_t)A[i] + B[i] + 1u) >> 1);
    }
}

static void Pair8(uint8_t *restrict To, const uint8_t *restrict A, const uint8_t *restrict B, uint32_t Count)
{
    uint32_t i;

    for (i = 0; i < Count; i++) {
        To[i] = (uint8_t)(((uint32_t)A[i] + B[i] + 1u) >> 1);
    }
}

/* 4:4:4: every second CbCr pair, weighted 1-2-1 with its neighbours, of both rows. */
#define NARROW(Name, Type, Finish)                                                                     \
    static void Name(Type *restrict To, const Type *restrict A, const Type *restrict B, uint32_t Width) \
    {                                                                                                  \
        uint32_t x, c;                                                                                 \
                                                                                                       \
        for (x = 0; x < Width; x += 2u) {                                                              \
            const uint32_t l = x != 0u ? x - 1u : 0u, r = x + 1u < Width ? x + 1u : x;                 \
                                                                                                       \
            for (c = 0; c < 2u; c++) {                                                                 \
                const uint32_t Sum = (uint32_t)A[2u * l + c] + 2u * A[2u * x + c] + A[2u * r + c] +    \
                                     B[2u * l + c] + 2u * B[2u * x + c] + B[2u * r + c];               \
                To[x + c] = Finish((Sum + 4u) >> 3);                                                   \
            }                                                                                          \
        }                                                                                              \
    }
#define EIGHT(Value) ((uint8_t)(Value))
NARROW(Narrow16, uint16_t, Ten)
NARROW(Narrow8, uint8_t, EIGHT)

void ProResMediaHalve(const PRORES_HALVE *j)
{
    const uint32_t Wide = (j->Width + 1u) & ~1u, Rows = (j->Height + 1u) & ~1u;
    uint32_t y;

    if (j->Width == 0u || j->Height == 0u) {
        return;
    }
    for (y = 0; y < Rows; y++) {
        const uint8_t *From = j->Luma + (size_t)(y < j->Height ? y : j->Height - 1u) * j->LumaStride;
        uint8_t *To = j->TargetLuma + (size_t)y * j->TargetStride;

        if (j->Sample == 2u) {
            Luma16((uint16_t *)(void *)To, (const uint16_t *)(const void *)From, j->Width);
        } else {
            memcpy(To, From, j->Width);
        }
        if (Wide != j->Width) {
            memcpy(To + (size_t)j->Width * j->Sample, To + (size_t)(j->Width - 1u) * j->Sample, j->Sample);
        }
    }
    for (y = 0; y < Rows; y += 2u) {
        const uint8_t *A = j->Chroma + (size_t)y * j->ChromaStride;
        const uint8_t *B = y + 1u < j->Height ? A + j->ChromaStride : A;
        uint8_t *To = j->TargetChroma + (size_t)(y / 2u) * j->TargetStride;

        if (j->Sample == 2u && j->Is444 != 0u) {
            Narrow16((uint16_t *)(void *)To, (const uint16_t *)(const void *)A, (const uint16_t *)(const void *)B,
                     j->Width);
        } else if (j->Sample == 2u) {
            Pair16((uint16_t *)(void *)To, (const uint16_t *)(const void *)A, (const uint16_t *)(const void *)B, Wide);
        } else if (j->Is444 != 0u) {
            Narrow8(To, A, B, j->Width);
        } else {
            Pair8(To, A, B, Wide);
        }
    }
}
