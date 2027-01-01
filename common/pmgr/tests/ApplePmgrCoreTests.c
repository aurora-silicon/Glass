/* SPDX-License-Identifier: MIT */
#include "../ApplePmgrCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-pmgr: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_fields(void)
{
    check(APPLE_PMGR_PS_TARGET_MASK == 0x0000000fu, "PS_TARGET mask");
    check(APPLE_PMGR_PS_ACTUAL_MASK == 0x000000f0u, "PS_ACTUAL mask");
    check(APPLE_PMGR_WAS_PWRGATED == 0x00000100u, "WAS_PWRGATED");
    check(APPLE_PMGR_WAS_CLKGATED == 0x00000200u, "WAS_CLKGATED");
    check(APPLE_PMGR_AUTO_ENABLE == 0x10000000u, "AUTO_ENABLE");
    check(APPLE_PMGR_RESET == 0x80000000u, "RESET");
    check(APPLE_PMGR_PS_ACTIVE == 0xf && APPLE_PMGR_PS_CLKGATE == 0x4 &&
              APPLE_PMGR_PS_PWRGATE == 0x0,
          "PS mode constants");
}

static void test_extract(void)
{
    check(apple_pmgr_ps_target(0x000000ff) == 0xf, "target ff");
    check(apple_pmgr_ps_actual(0x000000ff) == 0xf, "actual ff");
    check(apple_pmgr_ps_target(0x00000045) == 0x5, "target 45");
    check(apple_pmgr_ps_actual(0x00000045) == 0x4, "actual 45");
    check(apple_pmgr_ps_target(0x000000f0) == 0x0, "target f0");
    check(apple_pmgr_ps_actual(0x000000f0) == 0xf, "actual f0");
}

static void test_set_mode_value(void)
{
    /* Active device -> request power gate: target field goes to 0, actual is
     * left for the hardware to update. */
    check(apple_pmgr_set_mode_value(0x000000ff, APPLE_PMGR_PS_PWRGATE) == 0x000000f0,
          "active -> pwrgate write value");
    /* Gated device -> request active. */
    check(apple_pmgr_set_mode_value(0x00000000, APPLE_PMGR_PS_ACTIVE) == 0x0000000f,
          "pwrgate -> active write value");
    /* Unrelated high bits (e.g. RESET) and the actual field are preserved; the
     * old target nibble is replaced. */
    check(apple_pmgr_set_mode_value(0x80000045, APPLE_PMGR_PS_ACTIVE) == 0x8000004f,
          "preserve reset + actual, replace target");
    /* AUTO_ENABLE and both WAS_* status bits are always cleared by the write. */
    check(apple_pmgr_set_mode_value(0x100003ff, APPLE_PMGR_PS_PWRGATE) == 0x000000f0,
          "clear auto/was bits on write");
}

static void test_mode_reached(void)
{
    check(apple_pmgr_mode_reached(0x000000ff, APPLE_PMGR_PS_ACTIVE), "active settled");
    check(!apple_pmgr_mode_reached(0x000000f0, APPLE_PMGR_PS_PWRGATE),
          "still settling to pwrgate");
    check(apple_pmgr_mode_reached(0x00000000, APPLE_PMGR_PS_PWRGATE), "pwrgate settled");
    check(apple_pmgr_mode_reached(0x0000004f, APPLE_PMGR_PS_CLKGATE), "clkgate settled");
}

static void test_status(void)
{
    check(apple_pmgr_was_clkgated(APPLE_PMGR_WAS_CLKGATED), "was_clkgated set");
    check(apple_pmgr_was_pwrgated(APPLE_PMGR_WAS_PWRGATED), "was_pwrgated set");
    check(apple_pmgr_dev_disabled(APPLE_PMGR_DEV_DISABLE), "dev_disable set");
    check(apple_pmgr_parent_off(APPLE_PMGR_PARENT_OFF), "parent_off set");
    check(!apple_pmgr_was_clkgated(0) && !apple_pmgr_was_pwrgated(0) &&
              !apple_pmgr_dev_disabled(0) && !apple_pmgr_parent_off(0),
          "status bits clear");
}

int main(void)
{
    test_fields();
    test_extract();
    test_set_mode_value();
    test_mode_reached();
    test_status();
    printf("apple-pmgr: power-state register contract passed\n");
    return 0;
}
