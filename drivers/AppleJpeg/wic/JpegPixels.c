/* SPDX-License-Identifier: MIT */
/* JpegPixels.c - file check and colour conversion for the JPEG plug-in. */

#include "JpegPixels.h"

#include <string.h>

#define BLOCK   512u    /* pixels converted at a time; even */

static uint32_t Word(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

/* ---------------------------------------------------------------- file */

/* JpegParse() has been over the headers, so every segment is complete. */
static size_t ScanStart(const uint8_t *Data, uint32_t *Restart, int *Rgb)
{
    size_t At = 2;
    int Jfif = 0;

    *Restart = 0u;
    *Rgb = 0;
    for (;;) {
        uint32_t Marker;

        while (Data[At] == 0xffu) {
            At++;
        }
        Marker = Data[At++];
        if (Marker == 0xe0u && Word(Data + At) >= 7u && memcmp(Data + At + 2u, "JFIF", 5) == 0) {
            Jfif = 1;
        } else if (Marker == 0xddu) {
            *Restart = Word(Data + At + 2u);
        } else if (Marker == 0xc0u && Data[At + 7u] == 3u) {
            /* Without a JFIF header, parts named R, G and B are what they say. */
            *Rgb = !Jfif && Data[At + 8u] == 'R' && Data[At + 11u] == 'G' && Data[At + 14u] == 'B';
        }
        At += Word(Data + At);
        if (Marker == 0xdau) {
            return At;
        }
    }
}

/* *Restart and *At as from ScanStart, valid for JpegOk. */
static JPEG_RESULT Header(const uint8_t *Data, size_t Bytes, JPEG_PICTURE *Picture, uint32_t *Restart, size_t *At)
{
    uint32_t HasHuffman;
    int Rgb;
    const JPEG_RESULT Result = JpegParse(Data, Bytes, Picture, &HasHuffman);

    if (Result != JpegOk) {
        return Result;
    }
    *At = ScanStart(Data, Restart, &Rgb);
    return HasHuffman != 0u && !Rgb ? JpegOk : JpegNotSupported;
}

JPEG_RESULT JpegFileHeader(const uint8_t *Data, size_t Bytes, JPEG_PICTURE *Picture)
{
    uint32_t Restart;
    size_t At;

    return Header(Data, Bytes, Picture, &Restart, &At);
}

int JpegFileIsWhole(const uint8_t *Data, size_t Bytes, JPEG_PICTURE *Picture, size_t *Used)
{
    uint32_t Restart, Across, Down, Seen = 0u;
    uint64_t Mcus;
    size_t At;

    if (Header(Data, Bytes, Picture, &Restart, &At) != JpegOk) {
        return 0;
    }
    for (;;) {
        const uint8_t *Next = memchr(Data + At, 0xff, Bytes - At);

        if (Next == NULL) {
            return 0;
        }
        At = (size_t)(Next - Data);
        while (At < Bytes && Data[At] == 0xffu) {
            At++;
        }
        if (At == Bytes || (Data[At] == 0u && At - (size_t)(Next - Data) != 1u)) {
            return 0;                                   /* fill bytes come before a marker only */
        }
        if (Data[At] >= 0xd0u && Data[At] <= 0xd7u) {
            if (Restart == 0u || Data[At] != 0xd0u + (Seen & 7u)) {
                return 0;
            }
            Seen++;
        } else if (Data[At] == 0xd9u) {
            break;
        } else if (Data[At] != 0u) {
            return 0;                                   /* a second scan, or damage */
        }
        At++;
    }
    *Used = At + 1u;
    Across = Picture->Sampling == JpegSampling420 || Picture->Sampling == JpegSampling422 ? 16u : 8u;
    Down = Picture->Sampling == JpegSampling420 ? 16u : 8u;
    Mcus = (uint64_t)((Picture->Width + Across - 1u) / Across) * ((Picture->Height + Down - 1u) / Down);
    return Restart == 0u || Seen == (Mcus - 1u) / Restart;
}

/* -------------------------------------------------------------- pixels */

static uint8_t Limit(int32_t Value)
{
    return (uint8_t)(Value < 0 ? 0 : Value > 255 ? 255 : Value);
}

static void ToBgr(const uint8_t *restrict Luma, const uint8_t *restrict Cb, const uint8_t *restrict Cr,
                  uint32_t Count, uint8_t *restrict Bgr)
{
    uint32_t i;

    for (i = 0; i < Count; i++) {
        const int32_t y = Luma[i], b = Cb[i] - 128, r = Cr[i] - 128;

        Bgr[3u * i] = Limit(y + ((116130 * b + 32768) >> 16));
        Bgr[3u * i + 1u] = Limit(y + ((-22554 * b - 46802 * r + 32768) >> 16));
        Bgr[3u * i + 2u] = Limit(y + ((91881 * r + 32768) >> 16));
    }
}

/* Adds up the nearer and the farther row: 3:1, or the one row there is as 1:0. */
static void Mix(const uint8_t *restrict Near, const uint8_t *restrict Far, uint32_t Columns, uint32_t Near3,
                uint16_t *restrict Cb, uint16_t *restrict Cr)
{
    const uint16_t a = Near3 ? 3u : 1u, b = Near3 ? 1u : 0u;
    uint32_t i;

    for (i = 0; i < Columns; i++) {
        Cb[i] = (uint16_t)(a * Near[2u * i] + b * Far[2u * i]);
        Cr[i] = (uint16_t)(a * Near[2u * i + 1u] + b * Far[2u * i + 1u]);
    }
}

/* Mixed[0] is the column left of the first one. Two pixels come out of each. */
static void Widen(const uint16_t *restrict Mixed, uint32_t Columns, uint32_t Left, uint32_t Right, uint32_t Shift,
                  uint8_t *restrict Out)
{
    uint32_t i;

    for (i = 0; i < Columns; i++) {
        const uint32_t Here = 3u * Mixed[i + 1u];

        Out[2u * i] = (uint8_t)((Here + Mixed[i] + Left) >> Shift);
        Out[2u * i + 1u] = (uint8_t)((Here + Mixed[i + 2u] + Right) >> Shift);
    }
}

static void Block(const JPEG_PIXELS *p, uint32_t Row, uint32_t First, uint32_t Count, uint8_t *Bgr)
{
    const uint8_t *Luma = p->Luma + (size_t)p->LumaStride * Row + First;
    const uint32_t Tall = p->Picture.Sampling == JpegSampling420 ? 1u : 0u;
    uint16_t MixedCb[BLOCK / 2u + 3u], MixedCr[BLOCK / 2u + 3u];
    uint8_t Cb[BLOCK + 2u], Cr[BLOCK + 2u];
    uint32_t Near, Far, Column, Columns, Last, From, To;
    const uint8_t *NearRow, *FarRow;

    if (p->Picture.Sampling == JpegSampling444) {
        NearRow = p->Chroma + (size_t)p->ChromaStride * Row + 2u * (size_t)First;
        for (Column = 0; Column < Count; Column++) {
            Cb[Column] = NearRow[2u * Column];
            Cr[Column] = NearRow[2u * Column + 1u];
        }
        ToBgr(Luma, Cb, Cr, Count, Bgr);
        return;
    }

    Near = Tall ? Row / 2u : Row;
    Far = Near;
    if (Tall && (Row & 1u) == 0u && Near != 0u) {
        Far = Near - 1u;
    } else if (Tall && (Row & 1u) != 0u && Near + 1u < (p->Picture.Height + 1u) / 2u) {
        Far = Near + 1u;
    }
    NearRow = p->Chroma + (size_t)p->ChromaStride * Near;
    FarRow = p->Chroma + (size_t)p->ChromaStride * Far;

    /* One column more on each side; at an edge the last one counts twice. */
    Column = First / 2u;
    Columns = (First + Count - 1u) / 2u - Column + 1u;
    Last = (p->Picture.Width - 1u) / 2u;
    From = Column == 0u ? 1u : 0u;
    To = Column + Columns > Last ? Columns + 1u : Columns + 2u;
    Mix(NearRow + 2u * ((size_t)Column + From - 1u), FarRow + 2u * ((size_t)Column + From - 1u), To - From, Tall,
        MixedCb + From, MixedCr + From);
    if (From != 0u) {
        MixedCb[0] = MixedCb[1];
        MixedCr[0] = MixedCr[1];
    }
    if (To == Columns + 1u) {
        MixedCb[To] = MixedCb[To - 1u];
        MixedCr[To] = MixedCr[To - 1u];
    }
    Widen(MixedCb, Columns, Tall ? 8u : 1u, Tall ? 7u : 2u, Tall ? 4u : 2u, Cb);
    Widen(MixedCr, Columns, Tall ? 8u : 1u, Tall ? 7u : 2u, Tall ? 4u : 2u, Cr);
    ToBgr(Luma, Cb + (First & 1u), Cr + (First & 1u), Count, Bgr);
}

void JpegRowToBgr(const JPEG_PIXELS *Pixels, uint32_t Row, uint32_t First, uint32_t Count, uint8_t *Bgr)
{
    while (Count != 0u) {
        const uint32_t Now = Count < BLOCK ? Count : BLOCK;

        Block(Pixels, Row, First, Now, Bgr);
        First += Now;
        Count -= Now;
        Bgr += 3u * (size_t)Now;
    }
}
