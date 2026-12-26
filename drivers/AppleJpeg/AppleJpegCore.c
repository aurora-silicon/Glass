/* SPDX-License-Identifier: MIT */
/* AppleJpegCore.c - register lists for the Apple JPEG engine. */

#include "AppleJpegCore.h"

#include <string.h>

/*
 * Registers set before every job, in the order the engine is set up with.
 * All are cleared except those SetupValue() names.
 */
static const uint16_t g_Setup[] = {
    0x000, 0x004, 0x028, 0x02c, 0x034, 0x038, 0x1d8, 0x03c, 0x040, 0x044, 0x048, 0x04c, 0x050, 0x054, 0x198,
    0x08c, 0x058, 0x05c, 0x060, 0x06c, 0x070, 0x074, 0x080, 0x084, 0x088, 0x1c8, 0x1cc, 0x090, 0x0a0, 0x094,
    0x0a4, 0x0b8, 0x0bc, 0x0b0, 0x0b4, 0x0c0, 0x0d0, 0x0c4, 0x0d4, 0x0e0, 0x0e4, 0x410, 0x414, 0x444, 0x420,
    0x424, 0x428, 0x418, 0x448, 0x42c, 0x430, 0x434, 0x41c, 0x44c, 0x438, 0x43c, 0x440, 0x13c, 0x400, 0x404,
    0x140, 0x144, 0x148, 0x14c, 0x154, 0x158, 0x16c, 0x170, 0x184, 0x188, 0x408, 0x40c, 0x18c, 0x190, 0x194,
    0x174, 0x178, 0x17c, 0x180, 0x238, 0x240, 0x248, 0x250, 0x24c, 0x254, 0x23c, 0x244, 0x260, 0x264, 0x268,
    0x26c, 0x270, 0x274, 0x278, 0x27c, 0x280, 0x288, 0x28c, 0x2a4, 0x2a8, 0x218, 0x220, 0x224, 0x21c, 0x228,
    0x230, 0x234, 0x22c, 0x1dc, 0x1e4, 0x1e8, 0x1ec, 0x1f0, 0x1f8, 0x1fc, 0x200, 0x204, 0x208, 0x20c, 0x210,
    0x1d0, 0x19c, 0x1c0, 0x020,
};

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

/* ITU-T T.81 tables K.1 and K.2, row by row, as the engine takes them. */
static const uint8_t g_QuantLuma[64] = {
    16, 11, 10, 16, 24, 40, 51, 61,
    12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56,
    14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77,
    24, 35, 55, 64, 81, 104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103, 99,
};
static const uint8_t g_QuantChroma[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
};

/* ------------------------------------------------------------- numbers */

/* Luma samples per colour sample, across and down. */
static uint32_t StepAcross(uint32_t Sampling)
{
    return Sampling == JpegSampling420 || Sampling == JpegSampling422 ? 2u : 1u;
}

static uint32_t StepDown(uint32_t Sampling)
{
    return Sampling == JpegSampling420 ? 2u : 1u;
}

static uint32_t Larger(uint32_t a, uint32_t b)
{
    return a > b ? a : b;
}

static uint32_t DivideUp(uint32_t Value, uint32_t By)
{
    return (Value + By - 1u) / By;
}

/* The engine's number for a sampling, in its coding and pixel units. */
static uint32_t SamplingCode(uint32_t Sampling)
{
    switch (Sampling) {
    case JpegSampling420: return 3u;
    case JpegSampling422: return 1u;
    case JpegSamplingGrey: return 4u;
    default: return 0u;
    }
}

static int PictureValid(const JPEG_PICTURE *Picture)
{
    return Picture->Width != 0u && Picture->Width <= 0xffffu && Picture->Height != 0u &&
           Picture->Height <= 0xffffu && Picture->Sampling <= JpegSamplingGrey;
}

/* The engine's own time limit for a job, in its clock. */
static uint32_t TimeLimit(const JPEG_PICTURE *Picture)
{
    uint64_t Ticks = 3ull * Picture->Width * Picture->Height;

    if (Ticks < 0x03000000ull) {
        return 0x03000000u;
    }
    return Ticks > 0x7ed6b400ull ? 0x7ed6b400u : (uint32_t)Ticks;
}

static JPEG_RESULT FillSurface(uint32_t Stride, uint32_t Rows, uint32_t Sampling, JPEG_SURFACE *Surface)
{
    uint64_t Luma = (uint64_t)Stride * Rows;
    uint64_t ChromaStride = Sampling == JpegSamplingGrey ? 0u : 2ull * Stride / StepAcross(Sampling);
    uint64_t Bytes = Luma + ChromaStride * (Rows / StepDown(Sampling));

    if (Bytes > 0xffffffffull) {
        return JpegNotSupported;
    }
    Surface->LumaStride = Stride;
    Surface->ChromaStride = (uint32_t)ChromaStride;
    Surface->ChromaOffset = (uint32_t)Luma;
    Surface->Bytes = (uint32_t)Bytes;
    return JpegOk;
}

JPEG_RESULT JpegDecodeSurface(const JPEG_PICTURE *Picture, uint32_t OutputSampling, JPEG_SURFACE *Surface)
{
    if (!PictureValid(Picture) || OutputSampling > JpegSampling444) {
        return JpegBadArgument;
    }
    return FillSurface(DivideUp(Picture->Width, 16u) * 16u,
                       DivideUp(Picture->Height, 8u * StepDown(Picture->Sampling)) * 8u *
                           StepDown(Picture->Sampling),
                       OutputSampling, Surface);
}

JPEG_RESULT JpegEncodeSurface(const JPEG_PICTURE *Picture, JPEG_SURFACE *Surface)
{
    uint32_t McuRows;

    if (!PictureValid(Picture)) {
        return JpegBadArgument;
    }
    McuRows = 8u * StepDown(Picture->Sampling);
    return FillSurface(DivideUp(Picture->Width, 16u) * 16u, DivideUp(Picture->Height, McuRows) * McuRows,
                       Picture->Sampling, Surface);
}

void JpegVisibleRows(const JPEG_PICTURE *Picture, uint32_t Sampling, JPEG_ROWS *Rows)
{
    Rows->LumaBytes = Picture->Width;
    Rows->LumaRows = Picture->Height;
    if (Sampling == JpegSamplingGrey) {
        Rows->ChromaBytes = 0u;
        Rows->ChromaRows = 0u;
        return;
    }
    Rows->ChromaBytes = 2u * DivideUp(Picture->Width, StepAcross(Sampling));
    Rows->ChromaRows = DivideUp(Picture->Height, StepDown(Sampling));
}

/* The planes must lie in the buffer, each row in its stride, the colour behind the luma. */
JPEG_RESULT JpegPlanesFit(const JPEG_ROWS *Rows, const JPEG_PLANES *Planes, uint32_t Bytes)
{
    uint64_t End;

    if (Planes->LumaStride < Rows->LumaBytes || Rows->LumaRows == 0u) {
        return JpegBadArgument;
    }
    End = (uint64_t)Planes->LumaStride * (Rows->LumaRows - 1u) + Rows->LumaBytes;
    if (Rows->ChromaRows != 0u) {
        if (Planes->ChromaStride < Rows->ChromaBytes || Planes->ChromaOffset < End) {
            return JpegBadArgument;
        }
        End = Planes->ChromaOffset + (uint64_t)Planes->ChromaStride * (Rows->ChromaRows - 1u) + Rows->ChromaBytes;
    }
    return End <= Bytes ? JpegOk : JpegBufferTooSmall;
}

/* --------------------------------------------------------------- lists */

static void Put(JPEG_LIST *List, uint32_t Offset, uint32_t Value)
{
    if (List->Count == JPEG_MAX_WRITES) {
        List->Overflow = 1u;
        return;
    }
    List->Writes[List->Count].Offset = Offset;
    List->Writes[List->Count].Value = Value;
    List->Count++;
}

static uint32_t SetupValue(uint32_t Offset, uint32_t Encode)
{
    switch (Offset) {
    case 0x034: case 0x038:                             /* both directions on */
    case 0x05c: case 0x060: case 0x06c: case 0x070:     /* sizes: one, not none */
    case 0x074: case 0x080: case 0x084: case 0x088:
        return 1u;
    case 0x0b0: case 0x0e0: return 0xffffffffu;         /* buffer ends: no limit yet */
    case 0x0b4: case 0x0e4: return 0xfu;
    case 0x0b8: case 0x0bc: return 0x7fu;               /* requests in flight */
    case 0x280: return 0x1eaau;
    case 0x1d0: return 2u;
    case 0x19c: return Encode;                          /* input in tiles */
    case 0x020: return 0xffu;                           /* interrupts */
    default: return 0u;
    }
}

static void PutSetup(JPEG_LIST *List, uint32_t Encode)
{
    size_t i;

    Put(List, JPEG_PHASE, JPEG_PHASE_SETUP);
    Put(List, JPEG_RUN, 0u);
    for (i = 0; i < COUNT_OF(g_Setup); i++) {
        Put(List, g_Setup[i], SetupValue(g_Setup[i], Encode));
    }
    Put(List, JPEG_PHASE, JPEG_PHASE_OPEN);
}

void JpegListReset(JPEG_LIST *List)
{
    List->Count = 0u;
    List->Overflow = 0u;
    Put(List, JPEG_PHASE, JPEG_PHASE_RESET);
    PutSetup(List, 0u);
}

/*
 * Every DMA channel carries a number, and the numbers of the two engines that
 * share a DART must differ: eight per stream, counted from one.
 */
void JpegListStreams(JPEG_LIST *List, uint32_t Stream)
{
    const uint32_t First = 8u * Stream;

    List->Count = 0u;
    List->Overflow = 0u;
    Put(List, 0x098, First + 1u);
    Put(List, 0x0a8, First + 2u);
    Put(List, 0x0b8, 0x7fu);
    Put(List, 0x0bc, 0x7fu);
    Put(List, 0x0c8, First + 3u);
    Put(List, 0x0d8, First + 4u);
    Put(List, 0x294, 8u);
    Put(List, 0x298, First + 5u);
    Put(List, 0x29c, First + 6u);
    Put(List, 0x2b0, 8u);
    Put(List, 0x2b4, First + 7u);
    Put(List, 0x2b8, First + 8u);
}

typedef struct _JPEG_ADDRESSES {
    uint64_t In0, In1, InEnd, Out0, Out1, OutEnd;       /* ends are the last byte */
} JPEG_ADDRESSES;

/* The engine wants all low halves before the first high half. */
static void PutAddresses(JPEG_LIST *List, const JPEG_ADDRESSES *a)
{
    const uint64_t Value[6] = { a->In0, a->In1, a->InEnd, a->Out0, a->Out1, a->OutEnd };
    static const uint16_t Offset[6] = { 0x090, 0x0a0, 0x0b0, 0x0c0, 0x0d0, 0x0e0 };
    uint32_t i;

    for (i = 0; i < 6u; i++) {
        Put(List, Offset[i], (uint32_t)Value[i]);
    }
    for (i = 0; i < 6u; i++) {
        Put(List, Offset[i] + 4u, (uint32_t)(Value[i] >> 32));
    }
}

JPEG_RESULT JpegListDecode(JPEG_LIST *List, const JPEG_DECODE *Job)
{
    const JPEG_PICTURE *Picture = &Job->Picture;
    const uint32_t Coded = Picture->Sampling;
    const uint32_t Out = Job->OutputSampling;
    uint32_t CodedAcross, CodedDown, OutAcross, OutDown;
    uint32_t McuWidth, McuHeight, Columns, Rows, LastWidth, LastHeight;
    JPEG_SURFACE Surface;
    JPEG_ADDRESSES Address;
    JPEG_RESULT Result = JpegDecodeSurface(Picture, Out, &Surface);

    if (Result != JpegOk) {
        return Result;
    }
    if (((Job->Input | Job->Output) & 31u) != 0u || Job->InputBytes < 4u ||
        Job->Input + Job->InputBytes < Job->Input || Job->Output + Job->OutputBytes < Job->Output) {
        return JpegBadArgument;
    }
    if (Job->OutputBytes < Surface.Bytes) {
        return JpegBufferTooSmall;
    }

    CodedAcross = StepAcross(Coded);
    CodedDown = StepDown(Coded);
    OutAcross = StepAcross(Out);
    OutDown = StepDown(Out);
    McuWidth = 8u * CodedAcross;
    McuHeight = 8u * CodedDown;
    Columns = DivideUp(Picture->Width, McuWidth);
    Rows = DivideUp(Picture->Height, McuHeight);
    LastWidth = Picture->Width - (Columns - 1u) * McuWidth;
    LastHeight = Picture->Height - (Rows - 1u) * McuHeight;

    List->Count = 0u;
    List->Overflow = 0u;
    PutSetup(List, 0u);

    Put(List, 0x034, 1u);
    Put(List, JPEG_DIRECTION, 0u);
    Put(List, 0x038, 0u);
    Put(List, 0x028, SamplingCode(Coded));
    Put(List, 0x258, Picture->Width);
    Put(List, 0x25c, Picture->Height);
    Put(List, 0x360, Picture->Width);
    Put(List, 0x364, Picture->Height);
    Put(List, 0x08c, SamplingCode(Out));
    Put(List, 0x188, Out == JpegSampling444 ? 0u : Out == JpegSampling422 ? 1u : 2u);
    Put(List, 0x058, 1u);                               /* there is a CbCr plane */
    Put(List, 0x1c0, TimeLimit(Picture));

    /* MCUs in the stream, and how much of the last ones is picture. */
    Put(List, 0x16c, Columns);
    Put(List, 0x170, Rows);
    Put(List, 0x174, LastWidth);
    Put(List, 0x178, LastHeight);
    Put(List, 0x17c, DivideUp(LastWidth, CodedAcross));
    Put(List, 0x180, DivideUp(LastHeight, CodedDown));
    Put(List, 0x184, 0u);                               /* full size */

    /* The same for the pixel side, in 8x8 blocks across and lines down. */
    Put(List, 0x060, Rows);
    Put(List, 0x05c, DivideUp(Picture->Width, 8u * Larger(CodedAcross, OutAcross)));
    Put(List, 0x06c, Larger(CodedAcross, OutAcross));
    Put(List, 0x070, 8u * CodedDown);
    Put(List, 0x080, 2u * Larger(CodedAcross, OutAcross) / OutAcross);
    Put(List, 0x084, 8u * CodedDown / OutDown);

    /* Colour planes that must shrink or grow; grey has none across. */
    Put(List, 0x03c, Coded != JpegSamplingGrey && CodedAcross < OutAcross ? 1u : 0u);
    Put(List, 0x044, CodedDown < OutDown ? 1u : 0u);
    Put(List, 0x04c, CodedAcross > OutAcross ? 1u : 0u);
    Put(List, 0x054, CodedDown > OutDown ? 1u : 0u);

    Address.In0 = Job->Input;
    Address.In1 = Job->Input;
    Address.InEnd = Job->Input + Job->InputBytes - 1u;
    Address.Out0 = Job->Output;
    Address.Out1 = Job->Output + Surface.ChromaOffset;
    Address.OutEnd = Job->Output + Job->OutputBytes - 1u;
    PutAddresses(List, &Address);
    Put(List, 0x074, Surface.LumaStride);
    Put(List, 0x088, Surface.ChromaStride);
    Put(List, JPEG_PREFETCH_IN, 0u);
    Put(List, JPEG_PREFETCH_OUT, 1u);
    Put(List, 0x1dc, 0u);

    Put(List, JPEG_PHASE, JPEG_PHASE_DECODE);
    Put(List, 0x1028, 0x400u);
    Put(List, 0x1000, 0xbfu);                           /* sampling from the stream */
    Put(List, JPEG_RUN, 1u);
    Put(List, JPEG_START, 1u);
    return List->Overflow != 0u ? JpegBadArgument : JpegOk;
}

static uint32_t Quantizer(uint32_t Base, uint32_t Quality)
{
    uint32_t Scale = Quality < 50u ? 5000u / Quality : 200u - 2u * Quality;
    uint32_t Value = (Base * Scale + 50u) / 100u;

    return Value < 1u ? 1u : Value > 255u ? 255u : Value;
}

JPEG_RESULT JpegListEncode(JPEG_LIST *List, const JPEG_ENCODE *Job)
{
    const JPEG_PICTURE *Picture = &Job->Picture;
    const uint32_t Sampling = Picture->Sampling;
    const uint32_t HasColour = Sampling != JpegSamplingGrey ? 1u : 0u;
    uint32_t Across, Down, Flags, Table, i;
    JPEG_SURFACE Surface;
    JPEG_ADDRESSES Address;
    JPEG_RESULT Result = JpegEncodeSurface(Picture, &Surface);

    if (Result != JpegOk) {
        return Result;
    }
    if (((Job->Input | Job->Output) & 31u) != 0u || Job->OutputBytes == 0u || Job->Quality < 1u ||
        Job->Quality > 100u || Job->RestartInterval > 0xffffu || Job->Input + Job->InputBytes < Job->Input ||
        Job->Output + Job->OutputBytes < Job->Output) {
        return JpegBadArgument;
    }
    if (Job->InputBytes < Surface.Bytes) {
        return JpegBufferTooSmall;
    }
    Across = StepAcross(Sampling);
    Down = StepDown(Sampling);
    Flags = Sampling == JpegSampling420 ? 2u : Sampling == JpegSampling422 ? 1u : HasColour ? 0u : 3u;

    List->Count = 0u;
    List->Overflow = 0u;
    PutSetup(List, 1u);

    Put(List, 0x038, 1u);
    Put(List, JPEG_DIRECTION, 1u);
    Put(List, 0x034, 0u);
    Put(List, 0x028, SamplingCode(Sampling));
    Put(List, 0x258, Picture->Width);
    Put(List, 0x25c, Picture->Height);
    Put(List, 0x08c, SamplingCode(Sampling));
    Put(List, 0x058, HasColour);
    Put(List, 0x1c0, TimeLimit(Picture));
    Put(List, 0x05c, DivideUp(Picture->Width, 8u * Across));
    Put(List, 0x060, DivideUp(Picture->Height, 8u * Down));
    Put(List, 0x06c, Across);
    Put(List, 0x070, 8u * Down);
    if (HasColour) {
        Put(List, 0x080, 2u);
        Put(List, 0x084, 8u);
    }
    Put(List, 0x334, 0x35u);
    Put(List, 0x13c, 4u);                               /* Y plane, CbCr plane */
    Put(List, 0x140, 0u);                               /* Y, Cb, Cr: place in their plane */
    Put(List, 0x144, 0u);
    Put(List, 0x148, 1u);

    Address.In0 = Job->Input;
    Address.In1 = HasColour ? Job->Input + Surface.ChromaOffset : Job->Input;
    Address.InEnd = (Job->Input + Surface.Bytes - 1u) | 7u;
    Address.Out0 = Job->Output;
    Address.Out1 = Job->Output;
    Address.OutEnd = Job->Output + Job->OutputBytes - 1u;
    PutAddresses(List, &Address);
    Put(List, 0x074, Surface.LumaStride);
    Put(List, 0x088, Surface.ChromaStride);
    Put(List, JPEG_PREFETCH_IN, 1u);
    Put(List, JPEG_PREFETCH_OUT, 0u);
    Put(List, 0x1dc, 0u);

    Put(List, JPEG_PHASE, JPEG_PHASE_ENCODE);
    Put(List, 0x1000, 0xb0u | Flags);
    Put(List, 0x101c, Picture->Width);
    Put(List, 0x1018, Picture->Height);
    Put(List, JPEG_RESTART, Job->RestartInterval);
    Put(List, 0x1024, 0u);
    for (Table = 0; Table < 2u; Table++) {
        const uint8_t *Base = Table == 0u ? g_QuantLuma : g_QuantChroma;

        for (i = 0; i < 64u; i += 2u) {
            Put(List, 0x1100u + 0x80u * Table + 2u * i,
                Quantizer(Base[i], Job->Quality) << 16 | Quantizer(Base[i + 1u], Job->Quality));
        }
    }
    Put(List, 0x1010, 0x550u);                          /* Huffman: Y table 0, colour 1 */
    Put(List, 0x100c, 0x14u);                           /* quantizers: the same */
    Put(List, JPEG_RUN, 1u);
    Put(List, JPEG_START, 1u);
    return List->Overflow != 0u ? JpegBadArgument : JpegOk;
}

/* ------------------------------------------------------------- headers */

static uint32_t Word(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

/* One SOF0 segment, without its length word. */
static JPEG_RESULT ParseFrame(const uint8_t *p, uint32_t Bytes, JPEG_PICTURE *Picture, uint32_t *Components,
                              uint8_t Ids[3])
{
    uint32_t n, i, j;

    if (Bytes < 6u || Bytes != 6u + 3u * p[5]) {
        return JpegBadStream;
    }
    n = p[5];
    if (p[0] != 8u || (n != 1u && n != 3u)) {
        return JpegNotSupported;
    }
    Picture->Height = Word(p + 1);
    Picture->Width = Word(p + 3);
    if (Picture->Width == 0u || Picture->Height == 0u) {
        return JpegNotSupported;                        /* height in a DNL segment */
    }
    for (i = 0; i < n; i++) {
        const uint8_t *c = p + 6u + 3u * i;

        Ids[i] = c[0];
        for (j = 0; j < i; j++) {
            if (Ids[j] == Ids[i]) {
                return JpegBadStream;
            }
        }
        if ((c[1] >> 4) < 1u || (c[1] >> 4) > 4u || (c[1] & 15u) < 1u || (c[1] & 15u) > 4u || c[2] > 3u) {
            return JpegBadStream;
        }
    }
    *Components = n;
    if (n == 1u) {
        Picture->Sampling = JpegSamplingGrey;           /* one component is never interleaved */
        return JpegOk;
    }
    if (p[10] != 0x11u || p[13] != 0x11u) {
        return JpegNotSupported;
    }
    switch (p[7]) {
    case 0x22: Picture->Sampling = JpegSampling420; return JpegOk;
    case 0x21: Picture->Sampling = JpegSampling422; return JpegOk;
    case 0x11: Picture->Sampling = JpegSampling444; return JpegOk;
    default: return JpegNotSupported;
    }
}

/* One SOS segment: every component, whole blocks, tables 0 and 1. */
static JPEG_RESULT ParseScan(const uint8_t *p, uint32_t Bytes, uint32_t Components, const uint8_t Ids[3])
{
    uint32_t i;

    if (Bytes < 1u || Bytes != 4u + 2u * p[0]) {
        return JpegBadStream;
    }
    if (p[0] != Components) {
        return JpegNotSupported;
    }
    for (i = 0; i < Components; i++) {
        if (p[1u + 2u * i] != Ids[i] || (p[2u + 2u * i] & 0xeeu) != 0u) {
            return JpegNotSupported;
        }
    }
    p += 1u + 2u * Components;
    return p[0] == 0u && p[1] == 63u && p[2] == 0u ? JpegOk : JpegNotSupported;
}

JPEG_RESULT JpegParse(const uint8_t *Data, size_t Bytes, JPEG_PICTURE *Picture, uint32_t *HasHuffman)
{
    size_t At = 2;
    uint32_t Components = 0u, Rgb = 0u, Length, Marker;
    uint8_t Ids[3] = { 0, 0, 0 };
    JPEG_RESULT Result;

    *HasHuffman = 0u;
    if (Bytes < 4u || Data[0] != 0xffu || Data[1] != 0xd8u) {
        return JpegBadStream;
    }
    for (;;) {
        if (At >= Bytes || Data[At] != 0xffu) {
            return JpegBadStream;
        }
        while (At < Bytes && Data[At] == 0xffu) {
            At++;                                       /* fill bytes */
        }
        if (Bytes - At < 3u) {
            return JpegBadStream;
        }
        Marker = Data[At++];
        Length = Word(Data + At);
        if (Marker < 0xc0u || Marker == 0xd8u || Marker == 0xd9u || (Marker >= 0xd0u && Marker <= 0xd7u) ||
            Length < 2u || Length > Bytes - At) {
            return JpegBadStream;
        }
        if (Marker == 0xc0u) {
            if (Components != 0u) {
                return JpegBadStream;
            }
            Result = ParseFrame(Data + At + 2u, Length - 2u, Picture, &Components, Ids);
            if (Result != JpegOk) {
                return Result;
            }
        } else if (Marker == 0xc4u) {
            *HasHuffman = 1u;
        } else if (Marker == 0xddu && Length != 4u) {
            return JpegBadStream;                       /* the engine reads the restart interval itself */
        } else if (Marker >= 0xc1u && Marker <= 0xcfu) {
            return JpegNotSupported;                    /* extended, progressive, lossless, arithmetic */
        } else if (Marker == 0xeeu && Length >= 14u && Data[At + 2u] == 'A' && Data[At + 3u] == 'd' &&
                   Data[At + 4u] == 'o' && Data[At + 5u] == 'b' && Data[At + 6u] == 'e') {
            Rgb = Data[At + 13u] == 0u ? 1u : 0u;
        } else if (Marker == 0xdau) {
            if (Components == 0u) {
                return JpegBadStream;
            }
            if (Components == 3u && Rgb != 0u) {
                return JpegNotSupported;
            }
            Result = ParseScan(Data + At + 2u, Length - 2u, Components, Ids);
            if (Result == JpegOk && Bytes - At <= Length) {
                Result = JpegBadStream;                 /* no picture data */
            }
            return Result;
        }
        At += Length;
    }
}
