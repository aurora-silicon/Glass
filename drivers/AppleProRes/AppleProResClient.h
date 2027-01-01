/* SPDX-License-Identifier: MIT */
/* AppleProResClient.h - AppleProRes.sys for programs. Link AppleProResClient.c and AppleProResCore.c. */
#pragma once

#include <windows.h>
#include <winioctl.h>

#include "AppleProResCore.h"

typedef struct _PRORES_FORMAT {
    uint32_t Width;
    uint32_t Height;
    uint32_t Layout;
    uint32_t Profile;
    uint8_t Primaries;          /* colour codes of ITU-T H.273 */
    uint8_t Transfer;
    uint8_t Matrix;
} PRORES_FORMAT;

/* INVALID_HANDLE_VALUE when this PC has no such engine or no driver for it. */
HANDLE AppleProResOpen(void);
BOOL AppleProResInfo(HANDLE Device, PRORES_INFO *Info);

/*
 * Whole frames; every call waits for its end and any thread may make one.
 * FALSE: GetLastError() says why. ERROR_NOT_SUPPORTED means a valid frame that
 * needs another decoder (interlaced, or too small for the engine).
 */
BOOL AppleProResDecode(HANDLE Device, const void *Frame, uint32_t FrameBytes, uint32_t Layout,
                       const PRORES_PLANES *Planes, void *Picture, uint32_t PictureBytes, PRORES_REPLY *Reply);
BOOL AppleProResEncode(HANDLE Device, const PRORES_FORMAT *Format, const PRORES_PLANES *Planes, const void *Picture,
                       uint32_t PictureBytes, void *Frame, uint32_t FrameBytes, PRORES_REPLY *Reply);
