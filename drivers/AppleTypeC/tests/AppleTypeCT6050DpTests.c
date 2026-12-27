/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>

#include "../AppleTypeCT6050Phy.h"

int
main(void)
{
    uint32_t uhbr = 99u;

    /* T6050 DP tunnel pixel clock source selection table */
    assert(AppleTypeCT6050DpClkSourceCode(1620u, &uhbr) == 10u && uhbr == 0u);
    assert(AppleTypeCT6050DpClkSourceCode(2700u, &uhbr) == 9u  && uhbr == 0u);
    assert(AppleTypeCT6050DpClkSourceCode(5400u, &uhbr) == 8u  && uhbr == 0u);
    assert(AppleTypeCT6050DpClkSourceCode(8100u, &uhbr) == 7u  && uhbr == 0u);
    assert(AppleTypeCT6050DpClkSourceCode(10000u, &uhbr) == 6u && uhbr == 1u);
    assert(AppleTypeCT6050DpClkSourceCode(20000u, &uhbr) == 5u && uhbr == 1u);
    assert(AppleTypeCT6050DpClkSourceCode(13500u, &uhbr) == 0u && uhbr == 0u);
    assert(AppleTypeCT6050DpClkSourceCode(0u, &uhbr) == 0u     && uhbr == 0u);

    /* Bank 39 DP switch/enable bit positions for k = 1..4 */
    assert(T6050_ATC_DP_EN_BIT(1u) == (1u << 1));
    assert(T6050_ATC_DP_EN_BIT(2u) == (1u << 8));
    assert(T6050_ATC_DP_EN_BIT(3u) == (1u << 15));
    assert(T6050_ATC_DP_EN_BIT(4u) == (1u << 22));

    assert(T6050_ATC_DP_SWITCH_PARK(1u) == 0x7u);
    assert(T6050_ATC_DP_SWITCH_VAL(1u, 0u) == 0x1u);
    assert(T6050_ATC_DP_SWITCH_VAL(1u, 1u) == (0x1u | (1u << 12)));
    assert(T6050_ATC_DP_SWITCH_VAL(2u, 1u) == ((2u << 3) | (1u << 13)));

    /* PMGR ATC{p}_COMMON_DP_{i} physical addresses */
    assert(T6050_PMGR_COMMON_DP_PA(0u, 0u) == 0x288300098ULL);
    assert(T6050_PMGR_COMMON_DP_PA(1u, 0u) == 0x2883000B8ULL);
    assert(T6050_PMGR_COMMON_DP_PA(1u, 3u) == 0x2883000D0ULL);
    assert(T6050_PMGR_COMMON_DP_PA(2u, 0u) == 0x2883000D8ULL);

    /* dp-clock-source page offsets (relative to 0x280000000) */
    assert(T6050_DP_CLK_SRC_OFF(0u, 0u) == 0x48u);
    assert(T6050_DP_CLK_SRC_OFF(1u, 0u) == 0x58u);
    assert(T6050_DP_CLK_SRC_OFF(2u, 0u) == 0x68u);
    assert(T6050_DP_CLK_SRC_OFF(2u, 3u) == 0x74u);

    /* T6050 DPXBAR offset inside Core (0x254000) */
    assert(T6050_ATC_DPXBAR_OFF == 0x24C000u);

    printf("AppleTypeCT6050DpTests: PASS\n");
    return 0;
}
