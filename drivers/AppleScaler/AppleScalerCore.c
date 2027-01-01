/* SPDX-License-Identifier: MIT */

#include "AppleScalerCore.h"

#include <string.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

#define ROW_ALIGNMENT   128u
#define LINE_PAGE_BYTES 0x4000u

/* Offsets of the blocks in a job's image. */
#define PIPE            0x0080u
#define SOURCE          0x0200u
#define TARGET          0x0380u
#define BEFORE          0x1e00u                 /* the scaler: upsampling, the matrix of a job that keeps the size */
#define SCALE_Y         0x9100u
#define SCALE_X         0x9480u
#define SCALE_ON        0x9564u
#define AFTER           0xa600u                 /* the scaler: the matrix of a job that changes the size */
#define OUTPUT          0xed80u                 /* downsampling and dither */

typedef struct _SCALER_BLOCK {
    uint32_t Id;
    uint32_t Offset;
    uint32_t Bytes;
} SCALER_BLOCK;

/* In the order of the list. */
static const SCALER_BLOCK g_Blocks[SCALER_BLOCKS] = {
    { 0, PIPE, 0x180 },     { 1, SOURCE, 0x180 },  { 3, BEFORE, 0x80 }, { 4, 0x1e80, 0x6380 }, { 5, 0x8200, 0x80 },
    { 8, 0x9080, 0x780 },   { 11, AFTER, 0x4780 }, { 12, OUTPUT, 0x280 }, { 13, 0xf000, 0x1200 }, { 14, TARGET, 0x180 },
};

typedef struct _SCALER_WORDS {
    uint32_t Offset;
    uint32_t Count;
    uint32_t Value;
} SCALER_WORDS;

/* What is the same in every job. */
static const SCALER_WORDS g_Fixed[] = {
    { 0x0284, 4, 0x7d35d }, { 0x0294, 4, 0x708 }, { 0x02a4, 4, 0x20 }, { 0x02d4, 1, 0x1 }, { 0x02e4, 1, 0xffffffff },
    { 0x030c, 1, 0x12345678 },
    { 0x038c, 1, 0x8000 }, { 0x03e4, 3, 0xac25d }, { 0x03f0, 3, 0xc0ac208 }, { 0x03fc, 3, 0x4000600 },
    { 0x0464, 12, 0x4048 }, { 0x0494, 1, 0x12402046 }, { 0x0498, 1, 0x2000 }, { 0x04e8, 1, 0x12345678 },
    { 0x1e24, 1, 0xc }, { 0x1e64, 1, 0x12345678 },
    { 0x8180, 1, 0x2804008 }, { 0x8184, 1, 0xa0a0a0a0 }, { 0x8188, 1, 0x2550000 }, { 0x818c, 1, 0x2550255 },
    { 0x8194, 1, 0x100008 }, { 0x8198, 1, 0x2550000 },
    { 0x8220, 1, 0xff },
    { 0xa600, 1, 0xe0000 }, { 0xa604, 1, 0xc }, { 0xa650, 3, 0x44000 }, { 0xa668, 1, 0x12345678 }, { 0xa66c, 1, 0xc },
    { 0xa6ac, 1, 0xc }, { 0xa6ec, 1, 0x3d0 }, { 0xa6f0, 1, 0x6186318 }, { 0xa6f4, 1, 0x18 }, { 0xa734, 1, 0xc30c00 },
    { 0xa738, 1, 0xffffffff }, { 0xa76c, 6, 0xffffffff }, { 0xa7cc, 1, 0x183c }, { 0xa7fc, 1, 0x1 }, { 0xa800, 1, 0xc },
    { 0xa840, 1, 0xc }, { 0xa880, 1, 0xc }, { 0xa97c, 1, 0x1 }, { 0xd480, 1, 0x40000000 },
    { 0xed84, 1, 0x1 }, { 0xeea0, 1, 0x12345678 }, { 0xef04, 31, 0xffff }, { 0xefc0, 2, 0xfff00000 },
    { 0xf080, 1, 0x18e0 },
};

/* Pairs of limits, lowest and highest, for three channels each: here they limit nothing. Value is not used. */
static const SCALER_WORDS g_Limits[] = {
    { 0xa73c, 2, 0 }, { 0xa784, 3, 0 }, { 0xa8c0, 6, 0 }, { 0xf0c4, 2, 0 },
};

/*
 * Y'CbCr from R'G'B' and back, after BT.601, BT.709 and BT.2020: rows are what
 * comes out, columns what goes in, 4096 is 1.0. First for 16 to 235, then for
 * the full range.
 */
static const int16_t g_ToYuv[2][ScalerMatrices][9] = {
    { { 1052, 2065, 401, -607, -1192, 1799, 1799, -1506, -293 },
      { 748, 2516, 254, -412, -1387, 1799, 1799, -1634, -165 },
      { 924, 2385, 209, -502, -1297, 1799, 1799, -1654, -145 } },
    { { 1225, 2404, 467, -691, -1357, 2048, 2048, -1715, -333 },
      { 871, 2929, 296, -469, -1579, 2048, 2048, -1860, -188 },
      { 1076, 2777, 243, -572, -1476, 2048, 2048, -1883, -165 } },
};
static const int16_t g_ToRgb[2][ScalerMatrices][9] = {
    { { 4769, 0, 6537, 4769, -1605, -3330, 4769, 8263, 0 },
      { 4769, 0, 7343, 4769, -873, -2183, 4769, 8652, 0 },
      { 4769, 0, 6876, 4769, -767, -2664, 4769, 8773, 0 } },
    { { 4096, 0, 5743, 4096, -1410, -2925, 4096, 7258, 0 },
      { 4096, 0, 6450, 4096, -767, -1917, 4096, 7601, 0 },
      { 4096, 0, 6040, 4096, -674, -2340, 4096, 7706, 0 } },
};

/* What the two are apart, of 65536: black, and the middle of the colours as the engine has it. */
#define BLACK_OFFSET    0x1010
#define COLOUR_OFFSET   0x8020

typedef struct _SCALER_FILTER {
    uint32_t Ratio;             /* used up to this step; 0x80000 keeps the size */
    int16_t Half;
    int16_t Taps[144];
} SCALER_FILTER;

#include "AppleScalerFilters.h"

/* Keeps edges from ringing: when the picture gets smaller, and larger. */
static const uint32_t g_Edges[2][13] = {
    { 0xcd, 0x266, 0x39a, 0x4cd, 0x355e3a6, 0x400, 0xb33, 0x266, 0x733, 0x11c79b, 0x1aa98e, 0x666, 0x333 },
    { 0xcd, 0x266, 0x39a, 0x99a, 0xaaaaab, 0x400, 0xb33, 0x266, 0x733, 0x11c79b, 0x1aa98e, 0x666, 0x333 },
};

typedef struct _SCALER_LAYOUT {
    uint8_t Rgb;
    uint8_t HasColour;          /* a plane of CbCr pairs */
    uint8_t Sampling;
    uint8_t Code[2];            /* the planes in memory */
    uint8_t StepX;              /* pixels per CbCr pair */
    uint8_t StepY;
    uint8_t Bits;
    uint8_t PixelBytes;         /* of plane 0; a pair has twice as many */
} SCALER_LAYOUT;

static const SCALER_LAYOUT g_Layouts[ScalerFormats] = {
    /* ScalerBgra */ { 1, 0, 0, { 0x1e, 0 }, 1, 1, 8, 4 },
    /* ScalerNv12 */ { 0, 1, 3, { 1, 6 }, 2, 2, 8, 1 },
    /* ScalerNv16 */ { 0, 1, 1, { 1, 6 }, 2, 1, 8, 1 },
    /* ScalerNv24 */ { 0, 1, 0, { 1, 6 }, 1, 1, 8, 1 },
    /* ScalerP010 */ { 0, 1, 3, { 2, 0x12 }, 2, 2, 10, 2 },
    /* ScalerGrey */ { 0, 0, 0, { 1, 0 }, 1, 1, 8, 1 },
};

static void Put(uint32_t *Image, uint32_t Offset, uint32_t Value)
{
    Image[Offset / 4u] = Value;
}

static void PutAddress(uint32_t *Image, uint32_t Offset, uint64_t Address)
{
    Put(Image, Offset, (uint32_t)Address);
    Put(Image, Offset + 4u, (uint32_t)(Address >> 32));
}

/* ------------------------------------------------------------- pictures */

SCALER_RESULT ScalerSurface(const SCALER_SIDE *Side, SCALER_SURFACE *Surface)
{
    const SCALER_LAYOUT *Layout;
    uint32_t i;

    memset(Surface, 0, sizeof(*Surface));
    if (Side->Format >= ScalerFormats) {
        return ScalerBadArgument;
    }
    if (((Side->Width | Side->Height) & 1u) != 0u || Side->Width < SCALER_MIN_SIDE ||
        Side->Height < SCALER_MIN_SIDE || Side->Width > SCALER_MAX_SIDE || Side->Height > SCALER_MAX_SIDE ||
        Side->Width * Side->Height > SCALER_MAX_PIXELS) {
        return ScalerNotSupported;
    }
    Layout = &g_Layouts[Side->Format];
    Surface->Planes = Layout->HasColour ? 2u : 1u;
    Surface->RowBytes[0] = Side->Width * Layout->PixelBytes;
    Surface->Rows[0] = Side->Height;
    if (Layout->HasColour) {
        Surface->RowBytes[1] = Side->Width / Layout->StepX * 2u * Layout->PixelBytes;
        Surface->Rows[1] = Side->Height / Layout->StepY;
    }
    for (i = 0; i < Surface->Planes; i++) {
        Surface->Stride[i] = (Surface->RowBytes[i] + ROW_ALIGNMENT - 1u) & ~(ROW_ALIGNMENT - 1u);
        Surface->Offset[i] = Surface->Bytes;
        Surface->Bytes += Surface->Stride[i] * Surface->Rows[i];
    }
    return ScalerOk;
}

/* The source as the engine works on it: its reader turns the picture first. */
static void Turned(const SCALER_JOB *Job, uint32_t *Width, uint32_t *Height)
{
    const uint32_t Quarter = Job->Turns & 1u;

    *Width = Quarter ? Job->Source.Height : Job->Source.Width;
    *Height = Quarter ? Job->Source.Width : Job->Source.Height;
}

/*
 * Two mirrors are half a turn, and half a turn with one mirror is the other
 * mirror: of the ways to say the same, the engine gets one.
 */
static uint32_t Orientation(const SCALER_JOB *Job)
{
    uint32_t Turns = Job->Turns, Mirrors = Job->Flags & (SCALER_FLAG_MIRROR_X | SCALER_FLAG_MIRROR_Y);

    if (Mirrors == (SCALER_FLAG_MIRROR_X | SCALER_FLAG_MIRROR_Y)) {
        Turns = (Turns + 2u) & 3u;
        Mirrors = 0u;
    }
    if (Turns == 2u && Mirrors != 0u) {
        Turns = 0u;
        Mirrors ^= SCALER_FLAG_MIRROR_X | SCALER_FLAG_MIRROR_Y;
    }
    return Turns | Mirrors << 2;
}

SCALER_RESULT ScalerCheck(const SCALER_JOB *Job)
{
    const SCALER_LAYOUT *From, *To;
    SCALER_SURFACE Surface;
    SCALER_RESULT Result;
    uint32_t Width, Height;

    if (Job->Turns > 3u || (Job->Flags & ~SCALER_FLAGS) != 0u || Job->Matrix >= ScalerMatrices) {
        return ScalerBadArgument;
    }
    Result = ScalerSurface(&Job->Source, &Surface);
    if (Result == ScalerOk) {
        Result = ScalerSurface(&Job->Target, &Surface);
    }
    if (Result != ScalerOk) {
        return Result;
    }
    From = &g_Layouts[Job->Source.Format];
    To = &g_Layouts[Job->Target.Format];
    if ((Job->Source.Format == ScalerGrey) != (Job->Target.Format == ScalerGrey)) {
        return ScalerNotSupported;
    }
    /* Half the colours in one direction only: a quarter turn would change which. */
    if ((Job->Turns & 1u) != 0u && (Job->Source.Format == ScalerNv16 || Job->Target.Format == ScalerNv16)) {
        return ScalerNotSupported;
    }
    Turned(Job, &Width, &Height);
    if (Width > SCALER_MAX_RATIO * Job->Target.Width || Job->Target.Width > SCALER_MAX_RATIO * Width ||
        Height > SCALER_MAX_RATIO * Job->Target.Height || Job->Target.Height > SCALER_MAX_RATIO * Height) {
        return ScalerNotSupported;
    }
    /* Not tried: new colours at the same size, mirrored or upside down. */
    if (From->Rgb != To->Rgb && Width == Job->Target.Width && Height == Job->Target.Height &&
        (Job->Turns & 1u) == 0u && Orientation(Job) != 0u) {
        return ScalerNotSupported;
    }
    return ScalerOk;
}

/* ----------------------------------------------------------------- jobs */

static void BuildSide(uint32_t *Image, const SCALER_SIDE *Side, const SCALER_SURFACE *Surface, uint32_t IsTarget)
{
    const SCALER_LAYOUT *Layout = &g_Layouts[Side->Format];
    const uint32_t Block = IsTarget ? TARGET : SOURCE, Mark = IsTarget ? 0x8000u : 0u;
    const uint32_t Widths = IsTarget ? 0x88u : 0xb4u, Heights = IsTarget ? 0x94u : 0xc4u;
    uint32_t i;

    for (i = 0; i < 2u; i++) {
        Put(Image, Block + 0x4u + 4u * i, Mark | Layout->Code[i]);
        Put(Image, Block + (IsTarget ? 0x40u : 0x58u) + 4u * i, Surface->Stride[i]);
    }
    Put(Image, Block + (IsTarget ? 0x5cu : 0x7cu), Side->Width);
    Put(Image, Block + (IsTarget ? 0x60u : 0x80u), Side->Height);
    for (i = 0; i < 3u; i++) {
        Put(Image, Block + Widths + 4u * i, i == 1u ? Side->Width / Layout->StepX : Side->Width);
        Put(Image, Block + Heights + 4u * i, i == 1u ? Side->Height / Layout->StepY : Side->Height);
    }
    Put(Image, Block + (IsTarget ? 0x58u : 0x78u), Layout->Rgb ? 0x03020100u : 0x03000102u);
}

static uint32_t Twice(int16_t Value)
{
    return (uint32_t)(uint16_t)Value << 16 | (uint16_t)Value;
}

/* One direction of the scaler. Steps are in units of 1 / 2^22; the vertical ones are rounded to 2^20. */
static void BuildAxis(uint32_t *Image, uint32_t Block, uint32_t From, uint32_t To, uint32_t IsYuv)
{
    const uint32_t Vertical = Block == SCALE_Y ? 1u : 0u, Shift = Vertical ? 2u : 0u;
    const uint32_t Step = (uint32_t)(((uint64_t)From << (22u - Shift)) / To) << Shift;
    const uint32_t Back = (uint32_t)(((uint64_t)To << (22u - Shift)) / From) << Shift;
    uint32_t i, Bin = 0u;

    Put(Image, Block, IsYuv ? 2u : 0u);
    if (Step < 1u << 22) {                              /* starts between the pixels before the first */
        const int32_t Start = -(int32_t)(((1u << 22) - Step + 1u) / 2u);
        const int32_t ColourStart = -(int32_t)(((uint32_t)-Start + 1u) / 2u);

        Put(Image, Block + 0x4u, (uint32_t)Start & 0xffffffu);
        Put(Image, Block + 0x8u, (uint32_t)(IsYuv ? ColourStart : Start) & 0xffffffu);
    }
    for (i = 0; i < 2u; i++) {
        Put(Image, Block + 0xcu + 4u * i, Step);
        Put(Image, Block + 0x14u + 4u * i, Back);
    }
    if (From != To) {
        for (i = 0; i < 2u * COUNT(g_Edges[0]); i++) {
            Put(Image, Block + 0x1cu + 4u * i, g_Edges[Step < 1u << 22][i / 2u]);
        }
    }
    Put(Image, Block + (Vertical ? 0xfcu : 0xe0u), 0x12345678u);
    if (From == To && IsYuv) {
        return;                                         /* no filter */
    }
    while (Bin < COUNT(g_Filters) - 1u && g_Filters[Bin].Ratio < Step >> 3) {
        Bin++;
    }
    for (i = 0; i < COUNT(g_Filters[Bin].Taps); i++) {
        Put(Image, Block + 0x100u + 4u * i, Twice(g_Filters[Bin].Taps[i]));
    }
    Put(Image, Block + 0x340u, Twice(g_Filters[Bin].Half));
}

/* After the scaler the offsets have 26 bits, with 8 more behind the point; before it 17. */
static void BuildMatrix(uint32_t *Image, const SCALER_JOB *Job, uint32_t ToYuv, uint32_t IsBefore)
{
    const uint32_t Full = (Job->Flags & SCALER_FLAG_FULL_RANGE) != 0u ? 1u : 0u;
    const int16_t *Matrix = ToYuv ? g_ToYuv[Full][Job->Matrix] : g_ToRgb[Full][Job->Matrix];
    const uint32_t Block = IsBefore ? BEFORE + 0x34u : AFTER + 0x14u;
    uint32_t i;

    for (i = 0; i < 9u; i++) {
        Put(Image, Block + 4u * i, (uint16_t)Matrix[i]);
    }
    for (i = 0; i < 3u; i++) {
        const int32_t Offset = i != 0u ? COLOUR_OFFSET : (Full ? 0 : BLACK_OFFSET);
        const uint32_t Value = (uint32_t)(ToYuv ? Offset : -Offset);

        Put(Image, Block + 4u * i + (ToYuv ? 0x24u : 0u) - (ToYuv ? 0u : 0xcu),
            IsBefore ? Value & 0x1ffffu : (Value << 8) & 0x3ffffffu);
    }
}

/* Sizes of a component: the colours of a picture without R, G and B are marked. */
static uint32_t Component(const SCALER_LAYOUT *Layout, uint32_t i)
{
    if (Layout->Rgb || i == 0u) {
        return Layout->Bits;
    }
    return 0x20u | (i < 3u ? Layout->Bits : 0u);
}

/* Which halves of the scaler a direction needs. */
static uint32_t Parts(uint32_t From, uint32_t To)
{
    return From == To ? 0u : (To > From ? 0x7u : 0x1fu);
}

SCALER_RESULT ScalerBuild(const SCALER_JOB *Job, uint32_t *Image, uint32_t *LineBytes)
{
    const SCALER_LAYOUT *From, *To;
    SCALER_SURFACE Source, Target;
    const SCALER_RESULT Result = ScalerCheck(Job);
    uint32_t Width, Height, Pixels, NewColours, IsBefore, Upsampling, Wide, Pages, MorePages, i, j;

    *LineBytes = 0u;
    if (Result != ScalerOk) {
        return Result;
    }
    (void)ScalerSurface(&Job->Source, &Source);
    (void)ScalerSurface(&Job->Target, &Target);
    From = &g_Layouts[Job->Source.Format];
    To = &g_Layouts[Job->Target.Format];
    Turned(Job, &Width, &Height);
    NewColours = From->Rgb != To->Rgb ? 1u : 0u;
    /* At the same size the matrix sits before the scaler, unless the picture is turned: that comes out wrong. */
    IsBefore = NewColours && Width == Job->Target.Width && Height == Job->Target.Height && (Job->Turns & 1u) == 0u;
    Upsampling = From->StepX > 1u || From->StepY > 1u ? 1u : 0u;
    Pixels = Width * Height;
    if (Pixels < Job->Target.Width * Job->Target.Height) {
        Pixels = Job->Target.Width * Job->Target.Height;
    }

    memset(Image, 0, SCALER_IMAGE_BYTES);
    for (i = 0; i < COUNT(g_Fixed); i++) {
        for (j = 0; j < g_Fixed[i].Count; j++) {
            Put(Image, g_Fixed[i].Offset + 4u * j, g_Fixed[i].Value);
        }
    }
    for (i = 0; i < COUNT(g_Limits); i++) {
        for (j = 0; j < 6u * g_Limits[i].Count; j++) {
            Put(Image, g_Limits[i].Offset + 4u * j, j / 3u % 2u == 0u ? 0x80000001u : 0x7fffffffu);
        }
    }

    Put(Image, PIPE + 0xcu, 0xffffu | (NewColours && !From->Rgb ? 0x80000000u : 0u));
    /* How long the engine may take. */
    Put(Image, PIPE + 0x18u, 40000000u * (Pixels > 1920u * 1080u ? 2u : 1u) + Pixels * 8u / 15u);
    Put(Image, PIPE + 0x64u,
        0x38d800u | From->Rgb | (uint32_t)From->Sampling << 1 | Orientation(Job) << 3 | (uint32_t)To->Rgb << 7 |
            (uint32_t)To->Sampling << 8 | Upsampling << 13 | IsBefore << 16);
    Put(Image, PIPE + 0x68u, Parts(Width, Job->Target.Width) << 11 | Parts(Height, Job->Target.Height) << 6);
    Put(Image, PIPE + 0x6cu, 0xc0000u | (To->StepX > 1u ? 0x10000u : 0u) | (To->StepY > 1u ? 0x20000u : 0u) |
                                 (NewColours && !IsBefore ? 3u : 0u));
    Put(Image, PIPE + 0x70u, (Job->Target.Height - 1u) << 16 | (Job->Target.Width - 1u));
    for (i = 0; i < 4u; i++) {
        Put(Image, PIPE + 0x78u + 4u * i, Component(To, i) << 16 | (IsBefore ? 0x30u : Component(From, i)));
    }

    BuildSide(Image, &Job->Source, &Source, 0u);
    BuildSide(Image, &Job->Target, &Target, 1u);
    BuildAxis(Image, SCALE_Y, Height, Job->Target.Height, !From->Rgb);
    BuildAxis(Image, SCALE_X, Width, Job->Target.Width, !From->Rgb);
    Put(Image, SCALE_ON, 1u);
    for (i = 0; Upsampling && i < 4u; i++) {
        Put(Image, BEFORE + (i < 2u ? 0x8u : 0x10u) + 4u * i, 0x800u);
    }
    if (NewColours) {
        BuildMatrix(Image, Job, To->Rgb ? 0u : 1u, IsBefore);
    }
    Put(Image, OUTPUT + 0xcu, To->StepX > 1u ? 0x1000u : 0u);
    Put(Image, OUTPUT + 0x1cu, To->StepY > 1u ? 0x1000u : 0u);
    if (From->Bits > To->Bits) {                        /* a 2 by 2 pattern instead of steps */
        static const uint8_t Pattern[4] = { 0, 2, 3, 1 };

        Put(Image, OUTPUT + 0x180u, 0x02020200u);
        for (i = 0; i < 16u; i++) {
            Put(Image, OUTPUT + 0x200u + 4u * i, Pattern[(i / 4u % 2u) * 2u + i % 2u]);
        }
    }

    /* More than it needs does no harm. */
    Wide = From->Bits > 8u || To->Bits > 8u ? 2u : 1u;
    Pages = ((320u * Height + 64u * Job->Target.Height) * Wide + LINE_PAGE_BYTES - 1u) / LINE_PAGE_BYTES + 2u;
    if (Pages < 48u * Wide) {
        Pages = 48u * Wide;
    }
    MorePages = 4u * Wide;
    Put(Image, PIPE + 0xecu, MorePages << 16 | Pages);
    *LineBytes = (Pages + MorePages) * LINE_PAGE_BYTES;
    return ScalerOk;
}

void ScalerPlace(uint32_t *Image, const SCALER_PLACES *Places)
{
    const uint32_t Pages = Image[(PIPE + 0xecu) / 4u] & 0xffffu;
    uint32_t i;

    PutAddress(Image, PIPE + 0x50u, Places->Lines);
    PutAddress(Image, PIPE + 0x58u, Places->Lines + Pages * LINE_PAGE_BYTES);
    for (i = 0; i < 2u; i++) {
        PutAddress(Image, SOURCE + 0x18u + 8u * i, Places->Source[i]);
        PutAddress(Image, TARGET + 0x10u + 8u * i, Places->Target[i]);
    }
    Put(Image, PIPE + 0x60u, Places->Number << 8 | 2u);
}

void ScalerRecord(uint32_t Record[SCALER_RECORD_WORDS], uint32_t ImageOffset, uint32_t Number)
{
    uint32_t i;

    Record[0] = 0xfdbefdbeu;
    Record[1] = Number << 8 | 2u;                       /* the same as in the image */
    Record[2] = 0x72000000u;                            /* tiles are its business */
    Record[3] = 2u * SCALER_BLOCKS << 16;
    for (i = 0; i < SCALER_BLOCKS; i++) {
        Record[4u + 2u * i] = (ImageOffset + g_Blocks[i].Offset) >> 7 << 8 | g_Blocks[i].Id;
        Record[5u + 2u * i] = g_Blocks[i].Bytes / 32u << 20 | 0x200u;
    }
}

uint32_t ScalerAdvance(uint32_t Pointer, uint32_t Words, uint32_t RingWords)
{
    uint32_t Index = (Pointer & 0x7fffffffu) + Words;

    if (Index >= RingWords) {
        Index -= RingWords;
        Pointer ^= 0x80000000u;
    }
    return (Pointer & 0x80000000u) | Index;
}
