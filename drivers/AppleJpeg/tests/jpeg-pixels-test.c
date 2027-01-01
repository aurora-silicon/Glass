/* SPDX-License-Identifier: MIT */
/*
 * jpeg-pixels-test.c - host test of wic/JpegPixels.c.
 *
 * Colours are compared with a slow second way to the same numbers, and with
 * libjpeg itself when it is built with -DWITH_LIBJPEG -ljpeg.
 */

#include "../wic/JpegPixels.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_Failed;
static unsigned g_Checks;

#define CHECK(x) do { g_Checks++; if (!(x)) { g_Failed++; printf("line %d: %s\n", __LINE__, #x); } } while (0)

static uint32_t g_Random = 1u;

static uint8_t Random8(void)
{
    g_Random = g_Random * 1664525u + 1013904223u;
    return (uint8_t)(g_Random >> 24);
}

/* ---------------------------------------------------------------- file */

typedef struct _MAKE {
    uint32_t Width, Height, Factors, Restart;
    int Jfif, Progressive, Ids, NoTables;
} MAKE;

static size_t Make(const MAKE *m, uint8_t *o)
{
    static const uint8_t Jfif[] = { 0xff, 0xe0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };
    const uint8_t *Ids = (const uint8_t *)(m->Ids ? "RGB" : "\1\2\3");
    size_t n = 0, i;

    o[n++] = 0xff; o[n++] = 0xd8;
    if (m->Jfif) {
        memcpy(o + n, Jfif, sizeof(Jfif));
        n += sizeof(Jfif);
    }
    if (m->Restart != 0u) {
        const uint8_t Dri[] = { 0xff, 0xdd, 0, 4, (uint8_t)(m->Restart >> 8), (uint8_t)m->Restart };
        memcpy(o + n, Dri, sizeof(Dri));
        n += sizeof(Dri);
    }
    o[n++] = 0xff; o[n++] = m->Progressive ? 0xc2 : 0xc0; o[n++] = 0; o[n++] = 17; o[n++] = 8;
    o[n++] = (uint8_t)(m->Height >> 8); o[n++] = (uint8_t)m->Height;
    o[n++] = (uint8_t)(m->Width >> 8); o[n++] = (uint8_t)m->Width; o[n++] = 3;
    for (i = 0; i < 3; i++) {
        o[n++] = Ids[i]; o[n++] = i == 0 ? (uint8_t)m->Factors : 0x11; o[n++] = i != 0;
    }
    if (!m->NoTables) {
        o[n++] = 0xff; o[n++] = 0xc4; o[n++] = 0; o[n++] = 2;
    }
    o[n++] = 0xff; o[n++] = 0xda; o[n++] = 0; o[n++] = 12; o[n++] = 3;
    for (i = 0; i < 3; i++) {
        o[n++] = Ids[i]; o[n++] = i == 0 ? 0 : 0x11;
    }
    o[n++] = 0; o[n++] = 63; o[n++] = 0;
    return n;
}

/* Header, then the bytes of Scan. */
static int Whole(const MAKE *m, const char *Scan, size_t ScanBytes, size_t *Used, size_t *Header)
{
    uint8_t Stack[256], *Exact;
    JPEG_PICTURE Picture;
    size_t n = Make(m, Stack);
    int Result;

    *Header = n;
    Exact = malloc(n + ScanBytes);                      /* its end is what the checker watches */
    memcpy(Exact, Stack, n);
    memcpy(Exact + n, Scan, ScanBytes);
    Result = JpegFileIsWhole(Exact, n + ScanBytes, &Picture, Used);
    free(Exact);
    return Result;
}

static void TestFile(void)
{
    MAKE m = { 32, 32, 0x22, 0, 1, 0, 0, 0 };            /* four MCUs */
    size_t Used = 0, h;

    CHECK(Whole(&m, "ab\xff\x00" "c\xff\xd9", 7, &Used, &h) && Used == h + 7);
    CHECK(Whole(&m, "ab\xff\xff\xff\xd9" "more", 10, &Used, &h) && Used == h + 6);
    CHECK(!Whole(&m, "abcdef", 6, &Used, &h));
    CHECK(!Whole(&m, "ab\xff\xff\x00" "c\xff\xd9", 8, &Used, &h));   /* fill byte before a data 0xff */
    CHECK(!Whole(&m, "abcde\xff", 6, &Used, &h));
    CHECK(!Whole(&m, "ab\xff\xda\0\0\xff\xd9", 8, &Used, &h));
    CHECK(!Whole(&m, "ab\xff\xd0" "c\xff\xd9", 7, &Used, &h));      /* restart marker nobody announced */
    m.Restart = 2;
    CHECK(Whole(&m, "ab\xff\xd0" "c\xff\xd9", 7, &Used, &h));
    CHECK(!Whole(&m, "ab\xff\xd1" "c\xff\xd9", 7, &Used, &h));
    CHECK(!Whole(&m, "abc\xff\xd9", 5, &Used, &h));
    CHECK(!Whole(&m, "a\xff\xd0" "b\xff\xd1" "c\xff\xd9", 9, &Used, &h));
    m.Restart = 4;
    CHECK(Whole(&m, "abc\xff\xd9", 5, &Used, &h));
    m.Restart = 1;
    m.Width = 160;                                      /* 20 MCUs: the numbers start again after 7 */
    {
        char Scan[64];
        int i;

        for (i = 0; i < 19; i++) {
            Scan[3 * i] = 'x'; Scan[3 * i + 1] = (char)0xff; Scan[3 * i + 2] = (char)(0xd0 + i % 8);
        }
        memcpy(Scan + 57, "x\xff\xd9", 3);
        CHECK(Whole(&m, Scan, 60, &Used, &h));
    }
    m.Restart = 0;
    m.Ids = 1;
    CHECK(Whole(&m, "a\xff\xd9", 3, &Used, &h));         /* JFIF is always Y'CbCr */
    m.Jfif = 0;
    CHECK(!Whole(&m, "a\xff\xd9", 3, &Used, &h));
    m.Ids = 0;
    CHECK(Whole(&m, "a\xff\xd9", 3, &Used, &h));
    m.Progressive = 1;
    CHECK(!Whole(&m, "a\xff\xd9", 3, &Used, &h));
    m.Progressive = 0;
    m.Factors = 0x41;
    CHECK(!Whole(&m, "a\xff\xd9", 3, &Used, &h));
}

/* What the plug-in says before it has seen the whole file. */
static void TestHeader(void)
{
    MAKE m = { 32, 32, 0x22, 0, 1, 0, 0, 0 };
    uint8_t File[256];
    JPEG_PICTURE Picture;
    size_t Used, h, n = Make(&m, File);

    File[n] = 'a';
    CHECK(JpegFileHeader(File, n + 1u, &Picture) == JpegOk && Picture.Width == 32u);
    CHECK(JpegFileHeader(File, n, &Picture) == JpegBadStream);          /* more of the file may help */
    m.Ids = 1;
    m.Jfif = 0;
    n = Make(&m, File);
    File[n] = 'a';
    CHECK(JpegFileHeader(File, n + 1u, &Picture) == JpegNotSupported);
    m.Ids = 0;
    m.NoTables = 1;                                     /* a camera frame: the driver refuses it */
    n = Make(&m, File);
    File[n] = 'a';
    CHECK(JpegFileHeader(File, n + 1u, &Picture) == JpegNotSupported);
    CHECK(!Whole(&m, "a\xff\xd9", 3, &Used, &h));
}

/* Any bytes at all: nothing is read behind the end. */
static void TestDamage(void)
{
    MAKE m = { 48, 32, 0x21, 1, 1, 0, 0, 0 };
    unsigned Round;

    for (Round = 0; Round < 200000u; Round++) {
        uint8_t Stack[300], *Exact;
        size_t n = Make(&m, Stack), Used = 0, i, Bytes;
        JPEG_PICTURE Picture;

        for (i = 0; i < 24; i++) {
            const uint8_t r = Random8();
            Stack[n++] = r < 90 ? 0xff : r < 140 ? (uint8_t)(0xd0 + (r & 15)) : r < 180 ? 0 : r;
        }
        for (i = Random8() % 4u; i != 0u; i--) {
            Stack[Random8() % n] = Random8();
        }
        Bytes = Random8() % 3u == 0u ? Random8() % n : n;
        Exact = malloc(Bytes + 1u);
        memcpy(Exact + 1, Stack, Bytes);
        if (JpegFileIsWhole(Exact + 1, Bytes, &Picture, &Used)) {
            CHECK(Used <= Bytes && Exact[Used] == 0xd9u && Exact[Used - 1u] == 0xffu);
        }
        free(Exact);
    }
}

/* -------------------------------------------------------------- pixels */

static int Clamp(int Value, int Low, int High)
{
    return Value < Low ? Low : Value > High ? High : Value;
}

static int Floor16(long long Value)
{
    return (int)(Value >= 0 ? Value / 65536 : -((65535 - Value) / 65536));
}

/* One colour sample at a pixel, from the definition. */
static int Colour(const JPEG_PIXELS *p, int Row, int Column, int Which)
{
    const int Wide = p->Picture.Sampling != JpegSampling444, Tall = p->Picture.Sampling == JpegSampling420;
    const int Columns = Wide ? (int)(p->Picture.Width + 1u) / 2 : (int)p->Picture.Width;
    const int Rows = Tall ? (int)(p->Picture.Height + 1u) / 2 : (int)p->Picture.Height;
    int x = Column, y = Row, x2, y2, Right = Column & 1;
#define AT(r, c) p->Chroma[(size_t)p->ChromaStride * (size_t)Clamp(r, 0, Rows - 1) + 2u * (size_t)Clamp(c, 0, Columns - 1) + (size_t)Which]

    if (!Wide) {
        return AT(y, x);
    }
    x = Column / 2;
    x2 = Right ? x + 1 : x - 1;
    if (!Tall) {
        return (3 * AT(y, x) + AT(y, x2) + (Right ? 2 : 1)) / 4;
    }
    y = Row / 2;
    y2 = Row & 1 ? y + 1 : y - 1;
    return (9 * AT(y, x) + 3 * AT(y2, x) + 3 * AT(y, x2) + AT(y2, x2) + (Right ? 7 : 8)) / 16;
#undef AT
}

static int SamePixel(const JPEG_PIXELS *p, uint32_t Row, uint32_t Column, const uint8_t *Bgr)
{
    const int y = p->Luma[(size_t)p->LumaStride * Row + Column];
    const int b = Colour(p, (int)Row, (int)Column, 0) - 128, r = Colour(p, (int)Row, (int)Column, 1) - 128;

    return Bgr[0] == Clamp(y + Floor16(116130LL * b + 32768), 0, 255) &&
           Bgr[1] == Clamp(y + Floor16(-22554LL * b - 46802LL * r + 32768), 0, 255) &&
           Bgr[2] == Clamp(y + Floor16(91881LL * r + 32768), 0, 255);
}

static void TestPicture(uint32_t Width, uint32_t Height, uint32_t Sampling)
{
    const JPEG_PICTURE Picture = { Width, Height, Sampling };
    JPEG_ROWS Rows;
    JPEG_PIXELS p;
    uint8_t *Luma, *Chroma, *Out;
    size_t LumaBytes, ChromaBytes, i;
    uint32_t Row, Try;

    JpegVisibleRows(&Picture, Sampling, &Rows);
    p.Picture = Picture;
    p.LumaStride = Rows.LumaBytes + Random8() % 5u;
    p.ChromaStride = Rows.ChromaBytes + Random8() % 5u;
    LumaBytes = (size_t)p.LumaStride * (Rows.LumaRows - 1u) + Rows.LumaBytes;
    ChromaBytes = (size_t)p.ChromaStride * (Rows.ChromaRows - 1u) + Rows.ChromaBytes;
    Luma = malloc(LumaBytes);
    Chroma = malloc(ChromaBytes);
    for (i = 0; i < LumaBytes; i++) Luma[i] = Random8();
    for (i = 0; i < ChromaBytes; i++) Chroma[i] = Random8();
    p.Luma = Luma;
    p.Chroma = Chroma;
    for (Row = 0; Row < Height; Row++) {
        for (Try = 0; Try < 3u; Try++) {
            const uint32_t First = Try == 0u ? 0u : (Random8() * 256u + Random8()) % Width;
            const uint32_t Count = Try == 0u ? Width : 1u + (Random8() * 256u + Random8()) % (Width - First);
            int Same = 1;

            Out = malloc(3u * (size_t)Count);
            JpegRowToBgr(&p, Row, First, Count, Out);
            for (i = 0; i < Count; i++) {
                Same &= SamePixel(&p, Row, First + (uint32_t)i, Out + 3u * i);
            }
            CHECK(Same);
            free(Out);
        }
    }
    free(Luma);
    free(Chroma);
}

#ifdef WITH_LIBJPEG
#include <jpeglib.h>

/* A noisy picture through libjpeg, once as planes for us and once as its own BGR. */
static void TestLibjpeg(uint32_t Width, uint32_t Height, uint32_t Sampling, uint32_t Restart)
{
    struct jpeg_compress_struct c;
    struct jpeg_decompress_struct d;
    struct jpeg_error_mgr Error;
    unsigned char *File = NULL;
    unsigned long Bytes = 0;
    uint8_t *Source = malloc(3u * (size_t)Width), *Planes[3], *Chroma, *Row1, *Row2;
    const uint32_t Across = Sampling == JpegSampling444 ? 1u : 2u, Down = Sampling == JpegSampling420 ? 2u : 1u;
    const uint32_t Stride = (Width + 31u) & ~15u, Lines = (Height + 31u) & ~15u;
    JPEG_PICTURE Picture;
    JPEG_PIXELS p;
    size_t Used = 0, i;
    uint32_t y, x;
    int Same = 1;

    c.err = jpeg_std_error(&Error);
    jpeg_create_compress(&c);
    jpeg_mem_dest(&c, &File, &Bytes);
    c.image_width = Width; c.image_height = Height; c.input_components = 3; c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, 90, TRUE);
    c.comp_info[0].h_samp_factor = (int)Across; c.comp_info[0].v_samp_factor = (int)Down;
    c.restart_interval = Restart;
    jpeg_start_compress(&c, TRUE);
    for (y = 0; y < Height; y++) {
        for (x = 0; x < 3u * Width; x++) Source[x] = (uint8_t)((x * (1u + x % 3u) + y * 3u + Random8() / 4u) & 255u);
        jpeg_write_scanlines(&c, &Source, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);

    CHECK(JpegFileIsWhole(File, Bytes, &Picture, &Used) && Used == Bytes);
    CHECK(Picture.Width == Width && Picture.Height == Height && Picture.Sampling == Sampling);
    CHECK(!JpegFileIsWhole(File, Bytes - 1u, &Picture, &Used));
    CHECK(!JpegFileIsWhole(File, Bytes / 2u, &Picture, &Used));

    d.err = jpeg_std_error(&Error);
    jpeg_create_decompress(&d);
    jpeg_mem_src(&d, File, Bytes);
    jpeg_read_header(&d, TRUE);
    d.raw_data_out = TRUE;
    jpeg_start_decompress(&d);
    for (i = 0; i < 3; i++) Planes[i] = malloc((size_t)Stride * Lines);
    while (d.output_scanline < d.output_height) {
        JSAMPROW r[3][16];
        JSAMPARRAY a[3] = { r[0], r[1], r[2] };

        for (i = 0; i < 16; i++) {
            r[0][i] = Planes[0] + (size_t)Stride * (d.output_scanline + i);
            r[1][i] = Planes[1] + (size_t)Stride * (d.output_scanline / Down + i);
            r[2][i] = Planes[2] + (size_t)Stride * (d.output_scanline / Down + i);
        }
        jpeg_read_raw_data(&d, a, 8u * Down);
    }
    jpeg_finish_decompress(&d);
    Chroma = malloc(2u * (size_t)Stride * Lines);
    for (i = 0; i < (size_t)Stride * Lines; i++) {
        Chroma[2u * i] = Planes[1][i];
        Chroma[2u * i + 1u] = Planes[2][i];
    }
    p.Picture = Picture;
    p.Luma = Planes[0]; p.LumaStride = Stride; p.Chroma = Chroma; p.ChromaStride = 2u * Stride;

    jpeg_mem_src(&d, File, Bytes);
    jpeg_read_header(&d, TRUE);
    d.out_color_space = JCS_EXT_BGR;
    jpeg_start_decompress(&d);
    Row1 = malloc(3u * (size_t)Width);
    Row2 = malloc(3u * (size_t)Width);
    for (y = 0; y < Height; y++) {
        jpeg_read_scanlines(&d, &Row1, 1);
        JpegRowToBgr(&p, y, 0, Width, Row2);
        Same &= memcmp(Row1, Row2, 3u * (size_t)Width) == 0;
    }
    CHECK(Same);
    jpeg_finish_decompress(&d);
    jpeg_destroy_decompress(&d);
    for (i = 0; i < 3; i++) free(Planes[i]);
    free(Chroma); free(Row1); free(Row2); free(Source); free(File);
}
#endif

int main(void)
{
    static const uint32_t Edge[] = { 511, 512, 513, 1023, 1025, 1537 };
    uint32_t w, h, s;

    TestFile();
    TestHeader();
    TestDamage();
    for (s = JpegSampling420; s <= JpegSampling444; s++) {
        for (w = 1; w < 40u; w++) {
            for (h = 1; h < 8u; h++) {
                TestPicture(w, h, s);
            }
        }
        for (w = 0; w < sizeof(Edge) / sizeof(Edge[0]); w++) {
            TestPicture(Edge[w], 5, s);
        }
#ifdef WITH_LIBJPEG
        for (w = 5; w < 60u; w += 3u) {
            TestLibjpeg(w, 70u - w, s, w % 4u);
        }
        TestLibjpeg(1921, 1081, s, 0);
        TestLibjpeg(1920, 1080, s, 7);
#endif
    }
    printf("jpeg-pixels-test: %u checks, %d failed\n", g_Checks, g_Failed);
    return g_Failed != 0;
}
