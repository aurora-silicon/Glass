/* SPDX-License-Identifier: MIT */

#include "AppleProResCore.h"

#include <string.h>

/* -------------------------------------------------------------- bytes */

static uint32_t Be16(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t Be32(const uint8_t *p)
{
    return Be16(p) << 16 | Be16(p + 2);
}

static uint32_t Le32(const uint8_t *p)
{
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

static void Put16(uint8_t *p, uint32_t Value)
{
    p[0] = (uint8_t)Value;
    p[1] = (uint8_t)(Value >> 8);
}

static void Put32(uint8_t *p, uint32_t Value)
{
    Put16(p, Value);
    Put16(p + 2, Value >> 16);
}

static void Put64(uint8_t *p, uint64_t Value)
{
    Put32(p, (uint32_t)Value);
    Put32(p + 4, (uint32_t)(Value >> 32));
}

static void PutBe16(uint8_t *p, uint32_t Value)
{
    p[0] = (uint8_t)(Value >> 8);
    p[1] = (uint8_t)Value;
}

/* ------------------------------------------------------ start-up table */

PRORES_RESULT ProResTableParse(const uint8_t *File, uint32_t Bytes, uint32_t ChipId,
                               const uint32_t Limit[ProResBlocks], PRORES_TABLE *Table)
{
    uint32_t At = 16u, ExpectedBlocks = 0u, Block, i, j;

    memset(Table, 0, sizeof(*Table));
    for (Block = 0u; Block < ProResBlocks; Block++) {
        if (Limit[Block] != 0u) {
            ExpectedBlocks++;
        }
    }
    if (ExpectedBlocks == 0u || Bytes < At || memcmp(File, "APRI", 4) != 0 || Le32(File + 4) != 1u ||
        Le32(File + 8) != ChipId || Le32(File + 12) != ExpectedBlocks) {
        return ProResBadStream;
    }
    for (Block = 0u; Block < ProResBlocks; Block++) {
        PRORES_ROW *Row = Table->Row[Block];
        uint32_t Count;

        if (Limit[Block] == 0u) {
            continue;
        }
        if (Bytes - At < 8u || Le32(File + At) != Block + 1u) {
            return ProResBadStream;
        }
        Count = Le32(File + At + 4u);
        At += 8u;
        if (Count == 0u || Count > PRORES_TABLE_ROWS || Bytes - At < Count * 12u) {
            return ProResBadStream;
        }
        for (i = 0u; i < Count; i++, At += 12u) {
            Row[i].Offset = Le32(File + At);
            Row[i].Mask = Le32(File + At + 4u);
            Row[i].Value = Le32(File + At + 8u);
            if ((Row[i].Offset & 3u) != 0u || Row[i].Offset >= Limit[Block] || Row[i].Mask == 0u ||
                (Row[i].Value & ~Row[i].Mask) != 0u) {
                return ProResBadStream;
            }
            for (j = 0u; j < i; j++) {
                if (Row[j].Offset == Row[i].Offset) {
                    return ProResBadStream;
                }
            }
        }
        Table->Count[Block] = Count;
    }
    return At == Bytes ? ProResOk : ProResBadStream;
}

/* ------------------------------------------------------------- frames */

#define MAX_SLICES 0x40000u

/* A row of macroblocks is cut into slices of 1 << Shift, and what is left into powers of two. */
static uint32_t SliceCount(uint32_t Width, uint32_t Height, uint32_t Shift)
{
    const uint32_t Blocks = (Width + 15u) / 16u;
    uint32_t PerRow = Blocks >> Shift, Bit;

    for (Bit = 0; Bit < Shift; Bit++) {
        PerRow += Blocks >> Bit & 1u;
    }
    return PerRow * ((Height + 15u) / 16u);
}

/* Every slice and the parts it names must lie inside the picture. */
static PRORES_RESULT CheckSlices(const uint8_t *Sizes, uint32_t Slices, uint32_t Bytes, uint32_t Parts)
{
    const uint8_t *Slice = Sizes + 2u * Slices;
    uint32_t Left = Bytes - 2u * Slices, i, Part;

    for (i = 0; i < Slices; i++) {
        const uint32_t Size = Be16(Sizes + 2u * i);
        uint32_t Need;

        if (Size > Left || Size < 2u + 2u * Parts) {
            return ProResBadStream;
        }
        Need = Slice[0] >> 3;                           /* the slice's own header */
        if (Need < 2u + 2u * Parts) {
            return ProResBadStream;
        }
        for (Part = 1u; Part <= Parts; Part++) {
            Need += Be16(Slice + 2u * Part);            /* the last part gets the rest */
        }
        if (Need > Size) {
            return ProResBadStream;
        }
        Slice += Size;
        Left -= Size;
    }
    return ProResOk;
}

PRORES_RESULT ProResParse(const uint8_t *Frame, uint32_t Bytes, PRORES_PICTURE *Picture)
{
    const uint8_t *Header = Frame + 8, *Body;
    uint32_t HeaderBytes, Chroma, Alpha, Interlace, Shift, Slices, Coded, Skip;

    memset(Picture, 0, sizeof(*Picture));
    if (Bytes < 28u || Be32(Frame) != Bytes || memcmp(Frame + 4, "icpf", 4) != 0) {
        return ProResBadStream;
    }
    HeaderBytes = Be16(Header);
    if (HeaderBytes > Bytes - 8u || HeaderBytes < 20u + 64u * ((Header[19] & 1u) + (Header[19] >> 1 & 1u))) {
        return ProResBadStream;
    }
    if (Be16(Header + 2) > 1u) {
        return ProResNotSupported;                      /* a later version of the format */
    }
    Picture->Width = Be16(Header + 8);
    Picture->Height = Be16(Header + 10);
    Picture->Primaries = Header[14];
    Picture->Transfer = Header[15];
    Picture->Matrix = Header[16];
    Chroma = Header[12] >> 6;
    Interlace = Header[12] >> 2 & 3u;
    Alpha = Header[17] & 0xfu;
    if (Chroma < 2u || Alpha > 2u || (Alpha != 0u && Chroma != 3u) || Interlace == 3u) {
        return ProResBadStream;
    }
    Picture->Is444 = Chroma == 3u;
    Picture->HasAlpha = Alpha != 0u;
    if (Interlace != 0u || Picture->Width < PRORES_MIN_SIDE || Picture->Height < PRORES_MIN_SIDE ||
        Picture->Width * Picture->Height > PRORES_MAX_PIXELS || (Chroma == 2u && (Picture->Width & 1u) != 0u)) {
        return ProResNotSupported;
    }

    /* One picture, to the end of the frame. */
    Body = Header + HeaderBytes;
    Bytes -= 8u + HeaderBytes;
    if (Bytes < 8u || Be32(Body + 1) != Bytes) {
        return ProResBadStream;
    }
    Skip = Body[0] >> 3;
    Coded = Be16(Body + 5);
    Shift = Body[7] >> 4;
    if (Skip < 8u || Skip > Bytes || Shift > 3u || (Body[7] & 0xfu) != 0u) {
        return ProResBadStream;
    }
    Slices = SliceCount(Picture->Width, Picture->Height, Shift);
    if (Coded != 0u && Coded != Slices) {               /* the engine's own frames have 0 here */
        return ProResBadStream;
    }
    if (Slices < 9u || Slices > MAX_SLICES) {
        return ProResNotSupported;                      /* too few for the engine */
    }
    if (2u * Slices > Bytes - Skip) {
        return ProResBadStream;
    }
    return CheckSlices(Body + Skip, Slices, Bytes - Skip, Alpha != 0u ? 3u : 2u);
}

uint32_t ProResFrameBytes(const uint8_t *Frame, uint32_t Capacity)
{
    if (Capacity < 8u + 0x94u || memcmp(Frame + 4, "icpf", 4) != 0 || Be32(Frame) < 8u + 0x94u ||
        Be32(Frame) > Capacity) {
        return 0u;
    }
    return Be32(Frame);
}

/* ----------------------------------------------------------- pictures */

PRORES_RESULT ProResSurface(uint32_t Width, uint32_t Height, uint32_t Layout, PRORES_SURFACE *Surface)
{
    uint64_t Rows, Bytes;

    memset(Surface, 0, sizeof(*Surface));
    if (Layout >= ProResLayouts || Width > PRORES_MAX_SIDE || Height > PRORES_MAX_SIDE) {
        return ProResBadArgument;
    }
    if (Width < PRORES_MIN_SIDE || Height < PRORES_MIN_SIDE || Width * Height > PRORES_MAX_PIXELS ||
        ((Layout & PRORES_LAYOUT_444) == 0u && (Width & 1u) != 0u)) {
        return ProResNotSupported;
    }
    Surface->LumaBytes = Width << (Layout & PRORES_LAYOUT_16_BIT);
    Surface->ChromaBytes = Surface->LumaBytes << ((Layout & PRORES_LAYOUT_444) != 0u);
    Surface->Planes.LumaStride = (Surface->LumaBytes + 63u) & ~63u;
    Surface->Planes.ChromaStride = Surface->Planes.LumaStride << ((Layout & PRORES_LAYOUT_444) != 0u);
    Rows = (Height + 15u) & ~15u;                       /* whole macroblocks, should the engine write them */
    Bytes = (uint64_t)(Surface->Planes.LumaStride + Surface->Planes.ChromaStride) * Rows;
    if (Bytes > 0xffffffffull) {
        return ProResNotSupported;
    }
    Surface->Planes.ChromaOffset = (uint32_t)(Surface->Planes.LumaStride * Rows);
    Surface->Bytes = (uint32_t)Bytes;
    return ProResOk;
}

PRORES_RESULT ProResPlanesFit(const PRORES_SURFACE *Surface, uint32_t Height, const PRORES_PLANES *Planes,
                              uint32_t Bytes)
{
    if (Planes->LumaStride < Surface->LumaBytes || Planes->ChromaStride < Surface->ChromaBytes) {
        return ProResBadArgument;
    }
    if ((uint64_t)Planes->LumaStride * (Height - 1u) + Surface->LumaBytes > Planes->ChromaOffset) {
        return ProResBadArgument;
    }
    if (Planes->ChromaOffset + (uint64_t)Planes->ChromaStride * (Height - 1u) + Surface->ChromaBytes > Bytes) {
        return ProResBufferTooSmall;
    }
    return ProResOk;
}

/* --------------------------------------------------------------- jobs */

/* The part both kinds of job share. */
static PRORES_RESULT JobPicture(uint8_t *Job, uint32_t Width, uint32_t Height, uint32_t Layout,
                                const PRORES_PLANES *Planes, uint64_t Picture)
{
    PRORES_SURFACE Surface;
    PRORES_RESULT Result = ProResSurface(Width, Height, Layout, &Surface);

    if (Result != ProResOk) {
        return Result;
    }
    if (Planes->LumaStride < Surface.LumaBytes || Planes->ChromaStride < Surface.ChromaBytes ||
        ((Planes->LumaStride | Planes->ChromaStride | Planes->ChromaOffset | Picture) & 63u) != 0u ||
        Planes->LumaStride > 0xffffu * 64u || Planes->ChromaStride > 0xffffu * 64u || Picture == 0ull) {
        return ProResBadArgument;
    }
    Put16(Job + 0x01c, Width);
    Put16(Job + 0x01e, Height);
    Put16(Job + 0x020, Planes->LumaStride / 64u);
    Put16(Job + 0x022, Planes->ChromaStride / 64u);
    Put64(Job + 0x028, Picture);
    Put64(Job + 0x038, Picture + Planes->ChromaOffset);
    return ProResOk;
}

static uint32_t JobLayout(uint32_t Layout)
{
    return ((Layout & PRORES_LAYOUT_444) != 0u ? 0xcu : 0x8u) | ((Layout & PRORES_LAYOUT_16_BIT) != 0u ? 0x3u : 0x0u);
}

PRORES_RESULT ProResDecodeJob(const PRORES_DECODE *Decode, uint8_t Job[PRORES_DECODE_BYTES])
{
    PRORES_RESULT Result;

    memset(Job, 0, PRORES_DECODE_BYTES);
    if (Decode->Number == 0u || Decode->Input == 0ull) {
        return ProResBadArgument;
    }
    Result = JobPicture(Job, Decode->Width, Decode->Height, Decode->Layout, &Decode->Planes, Decode->Output);
    if (Result != ProResOk) {
        return Result;
    }
    Put32(Job + 0x000, (uint32_t)Decode->Number << 16 | 0x1200u | JobLayout(Decode->Layout));
    Put64(Job + 0x008, Decode->Input);
    Put16(Job + 0x014, Decode->Width);
    Put16(Job + 0x016, Decode->Height);
    Put32(Job + 0x090, 3u);
    return ProResOk;
}

/* How large a frame should get, relative to 422 HQ, and the quantiser the engine starts with. */
static const struct {
    uint8_t Times, Over, Quantiser, Weights;
} g_Profile[ProResProfiles] = {
    [ProResProxy] = { 13, 63, 8, 4 },
    [ProResLt] = { 13, 28, 3, 3 },
    [ProResStandard] = { 2, 3, 2, 2 },
    [ProResHq] = { 1, 1, 1, 1 },
    [ProRes4444] = { 3, 2, 1, 1 },
    [ProRes4444Xq] = { 9, 4, 1, 0 },
};

/* 422 HQ: frame sizes in KB for the usual picture sizes, half a byte per pixel above them. */
static uint64_t HqBytes(uint32_t Pixels)
{
    static const struct {
        uint32_t Pixels, Kilobytes;
    } Step[] = {
        { 720u * 486u, 288u },   { 720u * 576u, 336u },   { 960u * 720u, 432u },    { 1280u * 720u, 504u },
        { 1440u * 1080u, 864u }, { 1920u * 1080u, 1008u }, { 2048u * 1152u + 1u, 1152u },
    };
    uint32_t i;

    for (i = 0; i < sizeof(Step) / sizeof(Step[0]); i++) {
        if (Pixels <= Step[i].Pixels) {
            return Step[i].Kilobytes * 1024ull;
        }
    }
    return Pixels / 2u;
}

/* What is left of Bytes for one macroblock after the headers, in eighths of a byte. */
static uint32_t PerBlock(uint64_t Bytes, uint32_t Slices, uint32_t Blocks)
{
    const uint64_t Headers = 164u + 8ull * Slices;
    const uint64_t Each = Bytes > Headers ? 8u * ((Bytes - Headers) / Blocks) : 0u;

    return (uint32_t)(Each < 0x3fffu ? Each : 0x3fffu);
}

PRORES_RESULT ProResEncodeJob(const PRORES_ENCODE *Encode, uint8_t Job[PRORES_ENCODE_BYTES])
{
    const uint32_t Is444 = (Encode->Layout & PRORES_LAYOUT_444) != 0u;
    uint32_t Slices, Blocks, i;
    uint64_t Most, Target;
    PRORES_RESULT Result;

    memset(Job, 0, PRORES_ENCODE_BYTES);
    if (Encode->Profile >= ProResProfiles || Is444 != (Encode->Profile >= ProRes4444) || Encode->Output == 0ull ||
        Encode->OutputBytes < PRORES_ENCODE_MIN) {
        return ProResBadArgument;
    }
    Result = JobPicture(Job, Encode->Width, Encode->Height, Encode->Layout, &Encode->Planes, Encode->Input);
    if (Result != ProResOk) {
        return Result;
    }
    Slices = SliceCount(Encode->Width, Encode->Height, 3u);
    if (Slices > 0xffffu) {
        return ProResNotSupported;
    }
    Blocks = (Encode->Width + 15u) / 16u * ((Encode->Height + 15u) / 16u);

    Put32(Job + 0x000, 0x3630u | JobLayout(Encode->Layout));
    Put64(Job + 0x008, Encode->Output);
    Put32(Job + 0x010, Encode->OutputBytes);
    Put16(Job + 0x018, Encode->Width);
    Put16(Job + 0x01a, Encode->Height);
    PutBe16(Job + 0x078, Slices);
    Job[0x07a] = 3u << 4;                               /* slices of eight macroblocks */
    Job[0x07b] = g_Profile[Encode->Profile].Quantiser;

    /* The frame header, as it goes into the frame. */
    PutBe16(Job + 0x07c, 0x94u);
    Job[0x07f] = (uint8_t)Is444;
    memcpy(Job + 0x080, "aurr", 4);
    PutBe16(Job + 0x084, Encode->Width);
    PutBe16(Job + 0x086, Encode->Height);
    Job[0x088] = Is444 ? 0xc0u : 0x80u;
    Job[0x08a] = Encode->Primaries;
    Job[0x08b] = Encode->Transfer;
    Job[0x08c] = Encode->Matrix;
    Job[0x08f] = 3u;                                    /* with both weight matrices */

    /* Rate control: whole 4 KB, an eighth of headroom between target and most. */
    Most = HqBytes(Encode->Width * Encode->Height) * g_Profile[Encode->Profile].Times / g_Profile[Encode->Profile].Over;
    Most = Most < 0x1000u ? 0x1000u : Most & ~0xfffull;
    Target = Most * 8u / 9u;
    Put16(Job + 0x110, PerBlock(Target, Slices, Blocks));
    Put16(Job + 0x112, PerBlock(Target * 9u / 8u, Slices, Blocks));
    Put64(Job + 0x114, 0x8000402015100c0cull);
    Put32(Job + 0x11c, 0x2c8080u);
    Put32(Job + 0x120, 0x880080u);
    Put32(Job + 0x124, 0x4e00c5u);
    Put32(Job + 0x128, 0x9000d0u);
    Put32(Job + 0x12c, 0x200122u);
    for (i = 0; i < 16u; i++) {
        Put32(Job + 0x130 + 4u * i, 0x400200u);
    }
    Put32(Job + 0x170, (uint32_t)g_Profile[Encode->Profile].Weights << 4 | 3u);
    return ProResOk;
}

uint32_t ProResEncodedBytes(uint32_t Width, uint32_t Height, uint32_t Layout)
{
    const uint64_t Pixels = (uint64_t)((Width + 15u) & ~15u) * ((Height + 15u) & ~15u);
    const uint64_t Bytes = Pixels * ((Layout & PRORES_LAYOUT_444) != 0u ? 4u : 3u) + 0x10000u;

    return (uint32_t)(Bytes < 0x10000000ull ? Bytes : 0x10000000ull);
}

/* ------------------------------------------------------------- weights */

/* 0: the engine drops this coefficient. Order: 4444 XQ, HQ, standard, LT, proxy. */
static const uint8_t g_Weights[PRORES_WEIGHT_SETS][64] = {
    {
        2,  2,  2,  2,  2,  2,  2,  2,
        2,  2,  2,  2,  2,  2,  2,  2,
        2,  2,  2,  2,  2,  2,  2,  2,
        2,  2,  2,  2,  2,  2,  2,  3,
        2,  2,  2,  2,  2,  2,  3,  3,
        2,  2,  2,  2,  2,  3,  3,  3,
        2,  2,  2,  2,  3,  3,  3,  4,
        2,  2,  2,  2,  3,  3,  4,  4,
    },
    {
        4,  4,  4,  4,  4,  4,  4,  4,
        4,  4,  4,  4,  4,  4,  4,  4,
        4,  4,  4,  4,  4,  4,  4,  4,
        4,  4,  4,  4,  4,  4,  4,  5,
        4,  4,  4,  4,  4,  4,  5,  5,
        4,  4,  4,  4,  4,  5,  5,  6,
        4,  4,  4,  4,  5,  5,  6,  7,
        4,  4,  4,  4,  5,  6,  7,  7,
    },
    {
        4,  4,  5,  5,  6,  7,  7,  9,
        4,  4,  5,  6,  7,  7,  9,  9,
        5,  5,  6,  7,  7,  9,  9, 10,
        5,  5,  6,  7,  7,  9,  9, 10,
        5,  6,  7,  7,  8,  9, 10, 12,
        6,  7,  7,  8,  9, 10, 12, 15,
        6,  7,  7,  9, 10, 11, 14, 17,
        7,  7,  9, 10, 11, 14, 17, 21,
    },
    {
        4,  5,  6,  7,  9, 11, 13, 15,
        5,  5,  7,  8, 11, 13, 15, 17,
        6,  7,  9, 11, 13, 15, 15, 17,
        7,  7,  9, 11, 13, 15, 17, 19,
        7,  9, 11, 13, 14, 16, 19, 23,
        9, 11, 13, 14, 16, 19, 23, 29,
        9, 11, 13, 15, 17, 21, 28, 35,
       11, 13, 16, 17, 21, 28, 35, 41,
    },
    {
        4,  7,  9, 11, 13, 14, 63,  0,
        7,  7, 11, 12, 14, 63,  0,  0,
        9, 11, 13, 14, 63,  0,  0,  0,
       11, 11, 13, 14,  0,  0,  0,  0,
       11, 13, 14,  0,  0,  0,  0,  0,
       13, 14,  0,  0,  0,  0,  0,  0,
       13,  0,  0,  0,  0,  0,  0,  0,
        0,  0,  0,  0,  0,  0,  0,  0,
    },
};

static uint32_t WeightField(uint32_t Weight)
{
    return Weight != 0u ? 0x800u | Weight : 0xfffu;
}

uint32_t ProResWeightWord(uint32_t Chroma, uint32_t Set, uint32_t Index)
{
    /* 4444 XQ halves the weights of HQ for luma only. */
    const uint8_t *Weights = g_Weights[Chroma != 0u && Set == 0u ? 1u : Set];

    return WeightField(Weights[2u * Index + 1u]) << 12 | WeightField(Weights[2u * Index]);
}

/* The quantiser steps of ProRes: 1 to 64, then every fourth up to 256; twice the step and a rounding term. */
uint32_t ProResDcWord(uint32_t Index)
{
    const uint32_t Twice = 2u * (Index < 64u ? Index + 1u : 4u * Index - 188u);

    return (Twice & 0x1ffu) << 9 | ((Twice - (Index < 64u ? 1u : 4u)) & 0x1ffu);
}
