/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * The memory speed floor: how the drivers of units that work on memory by themselves (GPU, ANE) tell
 * AppleCpuFreqPep when they do, so that it alone holds the DRAM and fabric speed floor. The same
 * reports tell its power budgets (Low Power Mode, a weak charger) who is at work, and the answer to
 * GpuPowerCapMw is how much the GPU may take.
 *
 *  - AppleCpuFreqPep creates \Callback\AppleMemoryFloor and registers on it. It starts with the boot
 *    drivers and never unloads, so the interface stays valid once a driver has it.
 *  - A driver opens the object, notifies (APPLE_MEMORY_FLOOR_HELLO, &pointer), and gets the pointer
 *    filled in, or left NULL when nobody is there. It uses only a Version it knows, and of a newer
 *    field only what Size covers.
 *  - Attach, at PASSIVE_LEVEL. true: the floor is up from now on and follows Report; the driver must
 *    not touch the voter registers. false: the driver holds the floor as it did before. It reports
 *    either way.
 *  - Report(true) before work is given to the unit, Report(false) when its last work has ended, in
 *    this order for each unit (the driver's own lock). At or below DISPATCH_LEVEL. A driver that
 *    starts, resets or stops its unit reports false.
 *  - GpuPowerCapMw: the GPU's highest power now, in mW; 0: no limit. Asking is a promise to follow the
 *    answer, so a driver asks only where it can, before it gives the GPU work and while the GPU runs.
 *    At or below DISPATCH_LEVEL.
 */

#include <stdbool.h>
#include <stdint.h>

#define APPLE_MEMORY_FLOOR_CALLBACK_NAME L"\\Callback\\AppleMemoryFloor"
#define APPLE_MEMORY_FLOOR_HELLO         ((void *)(uintptr_t)0x4d464c52u) /* "MFLR" */
#define APPLE_MEMORY_FLOOR_VERSION       1u

typedef enum _APPLE_MEMORY_FLOOR_UNIT {
    AppleMemoryFloorGpu = 0,
    AppleMemoryFloorAne = 1,
    AppleMemoryFloorUnits = 2,
} APPLE_MEMORY_FLOOR_UNIT;

typedef struct _APPLE_MEMORY_FLOOR_INTERFACE {
    uint32_t Version;
    uint32_t Size;
    bool (*Attach)(APPLE_MEMORY_FLOOR_UNIT Unit);
    void (*Report)(APPLE_MEMORY_FLOOR_UNIT Unit, bool Working);
    uint32_t (*GpuPowerCapMw)(void);    /* added later: look at Size */
} APPLE_MEMORY_FLOOR_INTERFACE;
