/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayGpuInterface.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct test_guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

_Static_assert(sizeof(void *) == 8, "the J414s ABI is ARM64-only");
_Static_assert(sizeof(struct apple_display_scanout_caps) == 64,
               "v1 capability ABI drift");
_Static_assert(offsetof(struct apple_display_scanout_caps, scanout_physical) == 24,
               "v1 physical-address offset drift");
_Static_assert(sizeof(struct apple_display_scanout_caps_v2) == 56,
               "v2 capability ABI drift");
_Static_assert(offsetof(struct apple_display_scanout_caps_v2, dva_window_base) == 40,
               "v2 DVA offset drift");
_Static_assert(sizeof(struct apple_display_gpu_interface_v1) == 16,
               "portable v1 function-table drift");
_Static_assert(sizeof(struct apple_display_gpu_interface_v2) == 40,
               "portable v2 function-table drift");
_Static_assert(sizeof(struct apple_display_scanout_caps_v3) == 72,
               "v3 capability ABI drift");
_Static_assert(sizeof(struct apple_display_present_completion) == 32,
               "v3 completion ABI drift");
_Static_assert(sizeof(struct apple_display_gpu_interface_v3) == 56,
               "portable v3 function-table drift");

static int guid_equal(const struct test_guid *left,
                      const struct test_guid *right)
{
    size_t index;

    if (left->data1 != right->data1 || left->data2 != right->data2 ||
        left->data3 != right->data3) {
        return 0;
    }
    for (index = 0; index < sizeof(left->data4); ++index) {
        if (left->data4[index] != right->data4[index]) {
            return 0;
        }
    }
    return 1;
}

int main(void)
{
    const struct test_guid v1 =
        APPLE_DISPLAY_GPU_INTERFACE_V1_GUID_INITIALIZER;
    const struct test_guid v2 =
        APPLE_DISPLAY_GPU_INTERFACE_V2_GUID_INITIALIZER;
    const struct test_guid expected_v1 = {
        0xb5e8a7c4, 0x3d41, 0x4a08,
        {0x9c, 0x56, 0x7e, 0x01, 0x44, 0x14, 0xd1, 0x5f},
    };
    const struct test_guid expected_v2 = {
        0x72f0f898, 0xe20d, 0x495d,
        {0x8a, 0x4f, 0x6a, 0x5c, 0x9f, 0x5b, 0x16, 0x51},
    };
    const struct test_guid v3 =
        APPLE_DISPLAY_GPU_INTERFACE_V3_GUID_INITIALIZER;
    const struct test_guid expected_v3 = {
        0xc1d7a25b, 0x9f34, 0x4e6a,
        {0xb0, 0xd2, 0x3a, 0x8e, 0x5c, 0x74, 0x19, 0xf6},
    };

    if (!guid_equal(&v1, &expected_v1) || !guid_equal(&v2, &expected_v2) ||
        !guid_equal(&v3, &expected_v3) ||
        APPLE_DISPLAY_GPU_INTERFACE_VERSION_1 != 1u ||
        APPLE_DISPLAY_GPU_INTERFACE_VERSION_2 != 2u ||
        APPLE_DISPLAY_GPU_INTERFACE_VERSION_3 != 3u ||
        APPLE_DISPLAY_FMT_BGRA8888 != 1) {
        fputs("AppleDisplay GPU interface identity drift\n", stderr);
        return 1;
    }

    /* Each version must have a DISTINCT GUID. Reusing one would let a caller
     * negotiate v2 and be handed a v3 vtable whose PresentScanout takes an
     * extra out-parameter -- a stack corruption, not a version mismatch. */
    if (guid_equal(&v1, &v2) || guid_equal(&v2, &v3) || guid_equal(&v1, &v3)) {
        fputs("AppleDisplay GPU interface GUIDs collide\n", stderr);
        return 1;
    }

    /* v3 semantic pins the render side depends on. */
    if (APPLE_DISPLAY_COMPLETION_NONE != 0 ||
        APPLE_DISPLAY_COMPLETION_DCPEP_D589 != 1 ||
        APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER != 0 ||
        APPLE_DISPLAY_RETIREMENT_COMPLETION_GENERATION != 1 ||
        APPLE_DISPLAY_RETIREMENT_EXACT_SWAP != 1 ||
        APPLE_DISPLAY_PRESENT_COMPLETED != 0 ||
        APPLE_DISPLAY_PRESENT_ABANDONED != 1 ||
        APPLE_DISPLAY_ABANDON_ABORTED != 0 ||
        APPLE_DISPLAY_ABANDON_REJECTED != 1 ||
        APPLE_DISPLAY_ABANDON_DISPLAY_LOST != 2 ||
        APPLE_DISPLAY_ABANDON_DEADLINE != 3) {
        fputs("AppleDisplay GPU interface v3 enum drift\n", stderr);
        return 1;
    }
    /* The safe defaults must stay zero: a caller that zeroes the caps struct
     * and gets a short/failed reply must read "no completion, quiesce
     * retirement, no vsync" rather than something optimistic. */
    {
        struct apple_display_scanout_caps_v3 caps;
        memset(&caps, 0, sizeof(caps));
        if (caps.completion_source != APPLE_DISPLAY_COMPLETION_NONE ||
            caps.retirement_model !=
                APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER ||
            caps.supports_vsync != 0) {
            fputs("AppleDisplay v3 zeroed caps are not fail-safe\n", stderr);
            return 1;
        }
    }
    puts("AppleDisplay GPU interface ABI: PASS");
    return 0;
}
