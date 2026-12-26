/* SPDX-License-Identifier: MIT */
/* AppleJpegClient.c - see AppleJpegClient.h. */

#include "AppleJpegClient.h"

#include <stdlib.h>
#include <string.h>

/* ITU-T T.81 tables K.3 to K.6: codes per length, then what they stand for. */
static const uint8_t g_DcLength[2][16] = {
    { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 },
};
static const uint8_t g_AcLength[2][16] = {
    { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125 },
    { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119 },
};
/* The codes up to 15 bits long; 16-bit codes follow in rising order, see AcValues(). */
static const uint8_t g_AcShort[2][43] = {
    { 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61,
      0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52,
      0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82 },
    { 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61,
      0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33,
      0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1 },
};
static const uint8_t g_AcShorts[2] = { 37, 43 };

/* The 162 AC values of a table: the short ones, then every other run/size pair in order. */
static void AcValues(uint32_t Table, uint8_t Values[162])
{
    uint8_t Seen[256] = { 0 };
    uint32_t n, i, Run, Size;

    for (n = 0; n < g_AcShorts[Table]; n++) {
        Values[n] = g_AcShort[Table][n];
        Seen[Values[n]] = 1u;
    }
    for (Run = 0; Run < 16u; Run++) {
        for (Size = 1; Size <= 10u; Size++) {
            i = Run << 4 | Size;
            if (!Seen[i] && n < 162u) {
                Values[n++] = (uint8_t)i;
            }
        }
    }
}

static void PutTables(uint8_t *p)
{
    uint32_t Table, i;

    *p++ = 0xffu;
    *p++ = 0xc4u;
    *p++ = (uint8_t)((JPEG_TABLES_BYTES - 2u) >> 8);
    *p++ = (uint8_t)(JPEG_TABLES_BYTES - 2u);
    for (Table = 0; Table < 2u; Table++) {
        *p++ = (uint8_t)Table;                          /* DC */
        memcpy(p, g_DcLength[Table], 16);
        p += 16;
        for (i = 0; i < 12u; i++) {
            *p++ = (uint8_t)i;
        }
        *p++ = (uint8_t)(0x10u | Table);                /* AC */
        memcpy(p, g_AcLength[Table], 16);
        p += 16;
        AcValues(Table, p);
        p += 162;
    }
}

size_t AppleJpegAddTables(const uint8_t *Jpeg, size_t Bytes, uint8_t *Out, size_t OutBytes)
{
    JPEG_PICTURE Picture;
    uint32_t HasHuffman;
    size_t At = 2;

    if (OutBytes < JPEG_TABLES_BYTES || OutBytes - JPEG_TABLES_BYTES < Bytes ||
        JpegParse(Jpeg, Bytes, &Picture, &HasHuffman) != JpegOk) {
        return 0;
    }
    /* The parser went the same way, so every segment is there and complete. */
    for (;;) {
        size_t Marker = At;

        while (Jpeg[Marker] == 0xffu) {
            Marker++;
        }
        if (Jpeg[Marker] == 0xdau) {
            break;
        }
        At = Marker + 1u + ((size_t)Jpeg[Marker + 1u] << 8 | Jpeg[Marker + 2u]);
    }
    memcpy(Out, Jpeg, At);
    PutTables(Out + At);
    memcpy(Out + At + JPEG_TABLES_BYTES, Jpeg + At, Bytes - At);
    return Bytes + JPEG_TABLES_BYTES;
}

HANDLE AppleJpegOpen(void)
{
    return CreateFileW(APPLE_JPEG_USER_PATH_W, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
                       NULL);
}

BOOL AppleJpegInfo(HANDLE Device, JPEG_INFO *Info)
{
    DWORD Bytes = 0;

    return DeviceIoControl(Device, IOCTL_JPEG_INFO, NULL, 0, Info, sizeof(*Info), &Bytes, NULL) &&
           Bytes == sizeof(*Info);
}

static BOOL Send(HANDLE Device, DWORD Code, JPEG_REQUEST *Request, JPEG_REPLY *Reply)
{
    JPEG_REPLY Unused;
    DWORD Bytes = 0;

    Request->Abi = APPLE_JPEG_ABI;
    return DeviceIoControl(Device, Code, Request, sizeof(*Request), Reply != NULL ? Reply : &Unused, sizeof(*Reply),
                           &Bytes, NULL);
}

BOOL AppleJpegDecode(HANDLE Device, const void *Jpeg, uint32_t JpegBytes, uint32_t Sampling,
                     const JPEG_PLANES *Planes, void *Picture, uint32_t PictureBytes, JPEG_REPLY *Reply)
{
    JPEG_REQUEST Request;
    JPEG_PICTURE Format;
    uint32_t HasHuffman = 0;
    uint8_t *Whole = NULL;
    BOOL Done;

    switch (JpegParse((const uint8_t *)Jpeg, JpegBytes, &Format, &HasHuffman)) {
    case JpegOk:
        break;
    case JpegNotSupported:
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    default:
        SetLastError(ERROR_INVALID_DATA);
        return FALSE;
    }
    memset(&Request, 0, sizeof(Request));
    Request.Sampling = Sampling;
    Request.Source = (uint64_t)(ULONG_PTR)Jpeg;
    Request.SourceBytes = JpegBytes;
    Request.Target = (uint64_t)(ULONG_PTR)Picture;
    Request.TargetBytes = PictureBytes;
    Request.Width = Format.Width;
    Request.Height = Format.Height;
    Request.Planes = *Planes;
    if (!HasHuffman) {
        if (JpegBytes > 0xffffffffu - JPEG_TABLES_BYTES ||
            (Whole = (uint8_t *)malloc((size_t)JpegBytes + JPEG_TABLES_BYTES)) == NULL) {
            SetLastError(ERROR_OUTOFMEMORY);
            return FALSE;
        }
        Request.Source = (uint64_t)(ULONG_PTR)Whole;
        Request.SourceBytes = (uint32_t)AppleJpegAddTables((const uint8_t *)Jpeg, JpegBytes, Whole,
                                                           (size_t)JpegBytes + JPEG_TABLES_BYTES);
    }
    Done = Send(Device, IOCTL_JPEG_DECODE, &Request, Reply);
    if (Whole != NULL) {
        DWORD Error = GetLastError();

        free(Whole);
        SetLastError(Error);
    }
    return Done;
}

BOOL AppleJpegEncode(HANDLE Device, const JPEG_PICTURE *Format, const JPEG_PLANES *Planes, const void *Picture,
                     uint32_t PictureBytes, uint32_t Quality, uint32_t RestartInterval, void *Jpeg,
                     uint32_t JpegBytes, JPEG_REPLY *Reply)
{
    JPEG_REQUEST Request;

    memset(&Request, 0, sizeof(Request));
    Request.Sampling = Format->Sampling;
    Request.Source = (uint64_t)(ULONG_PTR)Picture;
    Request.SourceBytes = PictureBytes;
    Request.Target = (uint64_t)(ULONG_PTR)Jpeg;
    Request.TargetBytes = JpegBytes;
    Request.Width = Format->Width;
    Request.Height = Format->Height;
    Request.Planes = *Planes;
    Request.Quality = Quality;
    Request.RestartInterval = RestartInterval;
    return Send(Device, IOCTL_JPEG_ENCODE, &Request, Reply);
}
