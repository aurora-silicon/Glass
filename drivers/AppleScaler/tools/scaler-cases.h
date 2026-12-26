/* SPDX-License-Identifier: MIT */
/* scaler-cases.h - the jobs of scaler-test.c, the pictures they start from, and what must come out. */
#pragma once

#include <stdint.h>
#include <string.h>

#include "../AppleScalerCore.h"

#define MAX_CASES 512u

static SCALER_JOB g_Cases[MAX_CASES];
static uint32_t g_CaseCount;

static const char *const g_FormatNames[ScalerFormats] = { "BGRA", "NV12", "NV16", "NV24", "P010", "grey" };

/* A smooth picture with edges and noise, different for every plane. Ten-bit values leave the low bits at 0. */
static uint8_t Pattern(uint32_t Format, uint32_t Plane, uint32_t x, uint32_t y)
{
    uint32_t Noise = (x * 0x9e3779b1u) ^ (y * 0x85ebca77u) ^ (Plane + 1u) * 0xc2b2ae3du;
    uint32_t Value;

    Noise ^= Noise >> 15;
    Noise *= 0x2c1b3c6du;
    Noise ^= Noise >> 12;
    Value = x / 3u + y / 5u + ((x / 48u ^ y / 32u) & 1u) * 70u + (Noise & 15u);
    if (Format == ScalerP010 && (x & 1u) == 0u) {
        return (uint8_t)(Noise >> 8 & 0xc0u);
    }
    return (uint8_t)Value;
}

static void FillPlane(uint8_t *Pixels, uint32_t Stride, uint32_t Format, uint32_t Plane, uint32_t RowBytes,
                      uint32_t Rows)
{
    uint32_t x, y;

    for (y = 0; y < Rows; y++) {
        for (x = 0; x < RowBytes; x++) {
            Pixels[(size_t)y * Stride + x] = Pattern(Format, Plane, x, y);
        }
    }
}

/* FNV-1a over 8 bytes at a time; rows are multiples of 8, or end with a shorter one. */
static uint64_t SumPlane(uint64_t Sum, const uint8_t *Pixels, uint32_t Stride, uint32_t RowBytes, uint32_t Rows)
{
    uint32_t x, y;

    for (y = 0; y < Rows; y++) {
        for (x = 0; x < RowBytes; x += 8u) {
            uint64_t Part = 0;

            memcpy(&Part, Pixels + (size_t)y * Stride + x, RowBytes - x < 8u ? RowBytes - x : 8u);
            Sum = (Sum ^ Part) * 0x100000001b3ull;
            Sum ^= Sum >> 29;
        }
    }
    return Sum;
}

#define SUM_START 0xcbf29ce484222325ull

static void AddCase(uint32_t From, uint32_t Width, uint32_t Height, uint32_t To, uint32_t NewWidth, uint32_t NewHeight,
                    uint32_t Flags, uint32_t Turns, uint32_t Matrix)
{
    const SCALER_JOB Job = { { From, Width, Height }, { To, NewWidth, NewHeight }, Flags, Turns, Matrix };

    if (g_CaseCount < MAX_CASES && ScalerCheck(&Job) == ScalerOk) {
        g_Cases[g_CaseCount++] = Job;
    }
}

static void MakeCases(void)
{
    static const uint16_t Sizes[][4] = {
        { 64, 64, 64, 64 }, { 64, 64, 256, 256 }, { 256, 256, 64, 64 }, { 66, 70, 130, 98 }, { 322, 242, 640, 480 },
        { 640, 480, 322, 242 }, { 1280, 720, 1920, 1080 }, { 1920, 1080, 1280, 720 }, { 1920, 1080, 480, 270 },
        { 1920, 1080, 2880, 1864 }, { 2880, 1864, 1440, 932 }, { 3840, 2160, 1920, 1080 }, { 1920, 1080, 3840, 2160 },
        { 3840, 2160, 3840, 2160 }, { 4096, 2024, 1024, 506 }, { 2024, 4096, 1012, 2048 }, { 720, 1280, 2160, 3840 },
        { 640, 480, 640, 240 }, { 640, 480, 320, 480 }, { 640, 240, 320, 480 },
    };
    uint32_t From, To, i, Matrix, Flags, Turns;

    g_CaseCount = 0;
    for (From = 0; From < ScalerFormats; From++) {
        for (To = 0; To < ScalerFormats; To++) {
            AddCase(From, 640, 480, To, 640, 480, 0, 0, ScalerBt709);
            AddCase(From, 640, 480, To, 400, 302, 0, 0, ScalerBt709);
            AddCase(From, 640, 480, To, 1000, 750, 0, 0, ScalerBt709);
        }
    }
    for (Matrix = 0; Matrix < ScalerMatrices; Matrix++) {
        for (Flags = 0; Flags <= SCALER_FLAG_FULL_RANGE; Flags += SCALER_FLAG_FULL_RANGE) {
            AddCase(ScalerBgra, 640, 480, ScalerNv12, 640, 480, Flags, 0, Matrix);
            AddCase(ScalerBgra, 640, 480, ScalerNv12, 480, 360, Flags, 0, Matrix);
            AddCase(ScalerNv12, 640, 480, ScalerBgra, 640, 480, Flags, 0, Matrix);
            AddCase(ScalerP010, 640, 480, ScalerBgra, 480, 360, Flags, 0, Matrix);
        }
    }
    for (Turns = 0; Turns < 4u; Turns++) {
        for (Flags = 0; Flags < SCALER_FLAG_FULL_RANGE; Flags++) {
            const uint32_t Width = (Turns & 1u) != 0u ? 480 : 640, Height = 1120u - Width;

            AddCase(ScalerBgra, 640, 480, ScalerBgra, Width, Height, Flags, Turns, ScalerBt709);
            AddCase(ScalerNv12, 640, 480, ScalerNv12, Width, Height, Flags, Turns, ScalerBt709);
            AddCase(ScalerNv12, 640, 480, ScalerBgra, Width / 2u * 3u, Height / 2u * 3u, Flags, Turns, ScalerBt709);
            AddCase(ScalerBgra, 640, 480, ScalerP010, Width / 4u * 3u, Height / 4u * 3u, Flags, Turns, ScalerBt709);
        }
    }
    for (i = 0; i < sizeof(Sizes) / sizeof(Sizes[0]); i++) {
        AddCase(ScalerBgra, Sizes[i][0], Sizes[i][1], ScalerBgra, Sizes[i][2], Sizes[i][3], 0, 0, ScalerBt709);
        AddCase(ScalerNv12, Sizes[i][0], Sizes[i][1], ScalerBgra, Sizes[i][2], Sizes[i][3], 0, 0, ScalerBt709);
        AddCase(ScalerP010, Sizes[i][0], Sizes[i][1], ScalerNv12, Sizes[i][2], Sizes[i][3], 0, 0, ScalerBt709);
    }
}
