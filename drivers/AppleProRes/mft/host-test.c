/* SPDX-License-Identifier: MIT */
/*
 * The parts of ProResMedia.c a Mac's clips cannot reach (P2, P7, P8, P9): cut and lying sample descriptions, buffers with
 * more rows or padding, and every small picture size against a slow second way to the same picture. Build with -fsanitize=address,undefined; exit code 0 is good.
 */

#include "ProResMedia.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_Random = 1u;

static uint32_t Random(void)
{
    g_Random = g_Random * 1664525u + 1013904223u;
    return g_Random >> 8;
}

static void Put(uint8_t *At, uint32_t Value)
{
    At[0] = (uint8_t)(Value >> 24);
    At[1] = (uint8_t)(Value >> 16);
    At[2] = (uint8_t)(Value >> 8);
    At[3] = (uint8_t)Value;
}

/* 1920x1080 "apch", BT.2020/PQ, and the field box */
static uint32_t Describe(uint8_t *Box, uint8_t Fields)
{
    memset(Box, 0, 160);
    memcpy(Box + 4, "stsd", 4);
    Put(Box + 12, 1);
    memcpy(Box + 20, "apch", 4);
    Put(Box + 48, 1920u << 16 | 1080u);
    Put(Box + 102, 18);
    memcpy(Box + 106, "colrnclc", 8);
    Box[115] = 9;
    Box[117] = 16;
    Box[119] = 9;
    Put(Box + 120, 10);
    memcpy(Box + 124, "fiel", 4);
    Box[128] = Fields;
    Put(Box + 130, 0);                      /* QuickTime's end of the list */
    Put(Box + 16, 134 - 16);
    Put(Box, 134);
    return 134;
}

/* A copy of just the right size, so that one byte too far is noticed. */
static int Parse(const uint8_t *Box, uint32_t Bytes, PRORES_MEDIA *m)
{
    uint8_t *Copy = malloc(Bytes != 0u ? Bytes : 1u);
    int Good;

    memcpy(Copy, Box, Bytes);
    Good = ProResMediaParse(Copy, Bytes, m);
    free(Copy);
    return Good;
}

static int Descriptions(void)
{
    uint8_t Box[160], Bad[160];
    PRORES_MEDIA m;
    uint32_t Bytes = Describe(Box, 1), i, n;

    if (!Parse(Box, Bytes, &m) || m.Width != 1920u || m.Height != 1080u || m.Interlaced != 0u || m.HasColour == 0u ||
        m.Primaries != 9u || m.Transfer != 16u || m.Matrix != 9u || m.FullRange != 0u) {
        return 1;
    }
    /* the same bytes, but the box says it holds no entry, or ends before the entry or in it */
    memcpy(Bad, Box, sizeof(Bad));
    Put(Bad + 12, 0);
    if (Parse(Bad, Bytes, &m) != 0) {
        return 4;
    }
    for (i = 0; i < Bytes; i++) {
        memcpy(Bad, Box, sizeof(Bad));
        Put(Bad, i);
        if (Parse(Bad, Bytes, &m) != 0) {
            return 5;
        }
    }
    if (!Parse(Box, Bytes + 20u, &m) || m.HasColour == 0u) {
        return 6;                           /* bytes behind the box do no harm */
    }
    /* "nclx" has a byte more: the range */
    memcpy(Bad, Box, sizeof(Bad));
    memmove(Bad + 121, Bad + 120, 14);
    Put(Bad + 102, 19);
    memcpy(Bad + 110, "nclx", 4);
    Put(Bad + 16, 135 - 16);
    Put(Bad, 135);
    for (i = 0; i < 2u; i++) {
        Bad[120] = i != 0u ? 0x80 : 0x7f;
        if (!Parse(Bad, 135, &m) || m.Matrix != 9u || m.FullRange != i) {
            return 7;
        }
    }
    Bytes = Describe(Box, 2);
    if (!Parse(Box, Bytes, &m) || m.Interlaced == 0u) {
        return 2;
    }
    for (i = 0; i < Bytes; i++) {
        if (Parse(Box, i, &m) != 0) {
            return 3;                       /* the entry says it is longer */
        }
    }
    for (n = 0; n < 300000u; n++) {
        memcpy(Bad, Box, sizeof(Bad));
        for (i = 0; i <= Random() % 4u; i++) {
            Bad[Random() % Bytes] = (uint8_t)Random();
        }
        Parse(Bad, Random() % 3u != 0u ? Bytes : Random() % Bytes, &m);
    }
    return 0;
}

/* Pitch, all bytes, bytes without padding, our row and rows, and the luma rows expected */
static int Buffers(void)
{
    static const uint32_t Cases[][6] = {
        { 1920, 3110400, 3110400, 1920, 1080, 1080 },       /* tight */
        { 1920, 3145728, 3110400, 1920, 1080, 1080 },       /* padded to 64 KiB */
        { 640, 462848, 460800, 640, 480, 480 },             /* padded to a page */
        { 64, 4096, 384, 16, 16, 16 },                      /* wide rows and a page */
        { 2048, 3342336, 3133440, 1920, 1080, 1088 },       /* more rows than the picture */
        { 1920, 3133440, 0, 1920, 1080, 1088 },             /* the same, its tight size unknown */
        { 1984, 3214080, 3214080, 1920, 1080, 1080 },       /* a wider picture */
        { 3840, 6220800, 6220800, 3840, 1080, 1080 },       /* P010 */
        { 1920, 3110399, 3110400, 1920, 1080, 0 },          /* a byte short */
        { 1920, 3108480, 3108480, 1920, 1080, 0 },          /* a row short */
        { 1904, 3110400, 3110400, 1920, 1080, 0 },          /* rows too short */
        { 1984, 3216384, 3214080, 1920, 1080, 0 },          /* wider and padded: cannot be told */
        { 0, 0, 0, 0, 0, 0 },
        { 0x80000000u, 0xffffffffu, 0xffffffffu, 2, 2, 0 },
    };
    uint32_t i;

    for (i = 0; i < sizeof(Cases) / sizeof(Cases[0]); i++) {
        const uint32_t *c = Cases[i];

        if (ProResMediaRows(c[0], c[1], c[2], c[3], c[4]) != c[5]) {
            return 20 + (int)i;
        }
    }
    for (i = 0; i < 2000000u; i++) {
        const uint32_t Row = 1u + Random() % 5000u, Rows = 2u * (1u + Random() % 1200u), Pitch = Random() % 9000u;
        const uint32_t Length = Random() % 40000000u, Tight = Random() % 2u != 0u ? Random() % 40000000u : 0u;
        const uint32_t All = ProResMediaRows(Pitch, Length, Tight, Row, Rows);

        if (All != 0u && (All < Rows || (All & 1u) != 0u || Pitch < Row || (uint64_t)Pitch * (All + All / 2u) > Length)) {
            return 40;                      /* a picture put there would leave the buffer */
        }
    }
    /* a row length that 32 bits would have let through: 16x65535 in 128 KiB */
    if (ProResMediaBytes(43692, 65535) != 0x100020000ull || ProResMediaBytes(1920, 1080) != 3110400u ||
        ProResMediaBytes(6, 3) != 36u) {
        return 41;
    }
    return 0;
}

static uint32_t At(const uint8_t *Plane, uint32_t Stride, uint32_t Sample, uint32_t x, uint32_t y)
{
    const uint8_t *p = Plane + (size_t)y * Stride + (size_t)x * Sample;

    return Sample == 2u ? (uint32_t)(p[0] | p[1] << 8) : p[0];
}

static uint32_t Round(double Value, uint32_t Sample)
{
    const double Step = Sample == 2u ? 64.0 : 1.0, Top = Sample == 2u ? 1023.0 : 255.0;
    const double Whole = (double)(uint32_t)(Value / Step + 0.5);

    return (uint32_t)((Whole > Top ? Top : Whole) * Step);
}

static int Pictures(void)
{
    uint32_t w, h, k, x, y, c, i;

    for (w = 1; w <= 35u; w++) {
        for (h = 1; h <= 7u; h++) {
            for (k = 0; k < 4u; k++) {
                const uint32_t Sample = 1u + (k & 1u), Is444 = k >> 1;
                const uint32_t Wide = (w + 1u) & ~1u, Rows = (h + 1u) & ~1u;
                const uint32_t Ls = (w + 3u) * Sample, Cs = ((Is444 != 0u ? 2u * w : Wide) + 2u) * Sample;
                const uint32_t Ts = (Wide + 5u) * Sample, All = Ts * (Rows + Rows / 2u);
                uint8_t *Luma = malloc((size_t)Ls * h), *Chroma = malloc((size_t)Cs * h), *To = malloc(All);
                PRORES_HALVE j = { Luma, Chroma, Ls, Cs, To, To + (size_t)Ts * Rows, Ts, w, h, Sample, Is444 };

                for (i = 0; i < Ls * h; i++) {
                    Luma[i] = Random() % 5u != 0u ? (uint8_t)Random() : 0xffu;
                }
                for (i = 0; i < Cs * h; i++) {
                    Chroma[i] = Random() % 5u != 0u ? (uint8_t)Random() : 0xffu;
                }
                memset(To, 0x5a, All);
                ProResMediaHalve(&j);
                for (y = 0; y < Rows; y++) {
                    for (x = 0; x < Wide; x++) {
                        const uint32_t Want = At(Luma, Ls, Sample, x < w ? x : w - 1u, y < h ? y : h - 1u);

                        if (At(To, Ts, Sample, x, y) != Round(Want, Sample)) {
                            return 10;
                        }
                    }
                }
                for (y = 0; y < Rows / 2u; y++) {
                    for (x = 0; x < Wide / 2u; x++) {
                        for (c = 0; c < 2u; c++) {
                            double Sum = 0;

                            for (i = 0; i < 2u; i++) {
                                const uint32_t Row = 2u * y + i < h ? 2u * y + i : h - 1u, Mid = 2u * x;

                                if (Is444 != 0u) {
                                    Sum += At(Chroma, Cs, Sample, 2u * (Mid != 0u ? Mid - 1u : 0u) + c, Row) / 8.0;
                                    Sum += At(Chroma, Cs, Sample, 2u * Mid + c, Row) / 4.0;
                                    Sum += At(Chroma, Cs, Sample, 2u * (Mid + 1u < w ? Mid + 1u : Mid) + c, Row) / 8.0;
                                } else {
                                    Sum += At(Chroma, Cs, Sample, Mid + c, Row) / 2.0;
                                }
                            }
                            /* The shipped way rounds to 16 bits first: at a tie of the last bit it may end one step up. */
                            const uint32_t Got = At(To + (size_t)Ts * Rows, Ts, Sample, 2u * x + c, y);

                            if (Got != Round(Sum, Sample) && Got != Round(Sum + 0.5, Sample)) {
                                return 11;
                            }
                        }
                    }
                }
                for (y = 0; y < Rows + Rows / 2u; y++) {
                    for (x = Wide * Sample; x < Ts; x++) {
                        if (To[y * Ts + x] != 0x5au) {
                            return 12;      /* wrote behind the row */
                        }
                    }
                }
                free(Luma);
                free(Chroma);
                free(To);
            }
        }
    }
    return 0;
}

int main(void)
{
    const int First = Descriptions(), Second = Pictures(), Third = Buffers();

    printf("sample descriptions: %s (%d)\npictures: %s (%d)\nbuffers: %s (%d)\n", First == 0 ? "PASS" : "FAIL", First,
           Second == 0 ? "PASS" : "FAIL", Second, Third == 0 ? "PASS" : "FAIL", Third);
    return First != 0 || Second != 0 || Third != 0;
}
