/* SPDX-License-Identifier: MIT */
/* AppleJpegClient.h - AppleJpeg.sys for programs. Link AppleJpegClient.c and AppleJpegCore.c. */
#pragma once

#include <windows.h>
#include <winioctl.h>

#include "AppleJpegCore.h"

/* INVALID_HANDLE_VALUE when this PC has no such engine or no driver for it. */
HANDLE AppleJpegOpen(void);
BOOL AppleJpegInfo(HANDLE Device, JPEG_INFO *Info);

/*
 * Whole pictures; every call waits for its end and any thread may make one.
 * FALSE: GetLastError() says why. ERROR_NOT_SUPPORTED means a valid JPEG that
 * needs another decoder (progressive, CMYK, odd sampling).
 */
BOOL AppleJpegDecode(HANDLE Device, const void *Jpeg, uint32_t JpegBytes, uint32_t Sampling,
                     const JPEG_PLANES *Planes, void *Picture, uint32_t PictureBytes, JPEG_REPLY *Reply);
BOOL AppleJpegEncode(HANDLE Device, const JPEG_PICTURE *Format, const JPEG_PLANES *Planes, const void *Picture,
                     uint32_t PictureBytes, uint32_t Quality, uint32_t RestartInterval, void *Jpeg,
                     uint32_t JpegBytes, JPEG_REPLY *Reply);

/*
 * Cameras leave out the Huffman tables everybody knows, the engine wants them.
 * Copies a JPEG and adds them; Out needs JPEG_TABLES_BYTES more than the JPEG.
 * Returns the new size, or 0 if this is no baseline JPEG.
 */
#define JPEG_TABLES_BYTES 420u
size_t AppleJpegAddTables(const uint8_t *Jpeg, size_t Bytes, uint8_t *Out, size_t OutBytes);
