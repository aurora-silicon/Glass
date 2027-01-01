/* SPDX-License-Identifier: MIT */
#pragma once

#include <guiddef.h>

/* {8C1F6A52-3D0B-4E57-9F16-2A7C4B90D3E8} */
static const GUID CLSID_AuroraJpegWicDecoder = {
    0x8c1f6a52, 0x3d0b, 0x4e57, { 0x9f, 0x16, 0x2a, 0x7c, 0x4b, 0x90, 0xd3, 0xe8 }
};

/* Smaller pictures are decoded by Windows: getting the engine going takes longer than that. */
#define AURORA_JPEG_WIC_MIN_PIXELS  1000000u
