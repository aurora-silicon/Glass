/* SPDX-License-Identifier: MIT */
/* AppleScalerClient.h - AppleScaler.sys for programs. Link AppleScalerClient.c. */
#pragma once

#include <windows.h>
#include <winioctl.h>

#include "AppleScalerIoctl.h"

/* INVALID_HANDLE_VALUE when this PC has no such engine or no driver for it. */
HANDLE AppleScalerOpen(void);
BOOL AppleScalerInfo(HANDLE Device, SCALER_INFO *Info);

/*
 * One picture: new size, format, turn. Every call waits for its end and any
 * thread may make one. The engine stays on until the last handle is closed.
 * FALSE: GetLastError() says why. ERROR_NOT_SUPPORTED means a job this engine
 * cannot do (smaller than 64 or larger than 4096, more than 4 times larger or
 * smaller, an odd size).
 */
BOOL AppleScalerRun(HANDLE Device, const SCALER_PICTURE *Source, const SCALER_PICTURE *Target, uint32_t Flags,
                    uint32_t Turns, uint32_t Matrix, SCALER_REPLY *Reply);
