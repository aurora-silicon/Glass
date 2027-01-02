/* SPDX-License-Identifier: MIT */
/* Host test shim for AppleAdtWin.h when compiling AppleAvd.c in host E2E tests. */
#ifndef AVD_SHIM_APPLE_ADT_WIN_H_
#define AVD_SHIM_APPLE_ADT_WIN_H_

#include <stdint.h>
#include "AppleAdtCore.h"

typedef struct _APPLE_ADT_WIN_MAP {
    const uint8_t *Bytes;
    uint32_t Size;
    uint32_t ChipId;
} APPLE_ADT_WIN_MAP;

uint32_t AppleAdtWinDetectChipId(void);
BOOLEAN AppleAdtWinMapForChip(uint32_t ChipId, APPLE_ADT_WIN_MAP *OutMap);
void AppleAdtWinUnmap(APPLE_ADT_WIN_MAP *Map);

#endif
