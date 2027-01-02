/* SPDX-License-Identifier: MIT */
#include "../AppleTypeCUsb2Core.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-typec-usb2: FAIL: %s\n", what);
        exit(1);
    }
}

static ntasi_typec_usb2_regs running_phy(void)
{
    ntasi_typec_usb2_regs r = { 0 };
    r.usbctl   = 0x100u | NTASI_USB2PHY_USBCTL_RUN;
    r.ctl      = NTASI_USB2PHY_CTL_APB_RESET_N;
    r.misctune = 0u;
    return r;
}

static void test_clocked_detection(void)
{
    ntasi_typec_usb2_regs r = running_phy();
    check(ntasi_typec_usb2_is_clocked(&r), "running USB2PHY is clocked");

    r = running_phy();
    r.usbctl = 4u; /* ISOLATION */
    check(!ntasi_typec_usb2_is_clocked(&r), "isolated USB2PHY is not clocked");

    r = running_phy();
    r.ctl |= NTASI_USB2PHY_CTL_SIDDQ;
    check(!ntasi_typec_usb2_is_clocked(&r), "SIDDQ USB2PHY is not clocked");

    r = running_phy();
    r.ctl |= NTASI_USB2PHY_CTL_RESET;
    check(!ntasi_typec_usb2_is_clocked(&r), "RESET USB2PHY is not clocked");

    r = running_phy();
    r.ctl |= NTASI_USB2PHY_CTL_PORT_RESET;
    check(!ntasi_typec_usb2_is_clocked(&r), "PORT_RESET USB2PHY is not clocked");

    r = running_phy();
    r.ctl &= ~NTASI_USB2PHY_CTL_APB_RESET_N;
    check(!ntasi_typec_usb2_is_clocked(&r), "APB reset asserted is not clocked");

    r = running_phy();
    r.misctune = (1u << 29);
    check(!ntasi_typec_usb2_is_clocked(&r), "APBCLK gated is not clocked");

    r = running_phy();
    r.misctune = (1u << 30);
    check(!ntasi_typec_usb2_is_clocked(&r), "REFCLK gated is not clocked");
}

static void test_sig_targets(void)
{
    uint32_t mask = 0u, val = 0u;

    /* T6030: default host sig (0x7000), VBUSDET-only force (0x03) */
    ntasi_typec_usb2_sig_target(0u, 0x03u, true, &mask, &val);
    check(mask == 0x700Fu, "T6030 host mask");
    check(val == 0x7003u, "T6030 host val");

    ntasi_typec_usb2_sig_target(0u, 0x03u, false, &mask, &val);
    check(mask == 0x700Fu, "T6030 quiesce mask");
    check(val == 0x0002u, "T6030 quiesce val forces VBUSDET low and clears hostSig");

    /* T6031 / T8142: default host sig (0x7000), full VBUS force (0x0F) */
    ntasi_typec_usb2_sig_target(0u, 0x0Fu, true, &mask, &val);
    check(mask == 0x700Fu, "T8142 host mask");
    check(val == 0x700Fu, "T8142 host val");

    ntasi_typec_usb2_sig_target(0u, 0x0Fu, false, &mask, &val);
    check(mask == 0x700Fu, "T8142 quiesce mask");
    check(val == 0x000Au, "T8142 quiesce val forces both VBUS lines low and clears hostSig");

    /* T8132: relocated host sig (0x70), full VBUS force (0x0F) */
    ntasi_typec_usb2_sig_target(7u << 4, 0x0Fu, true, &mask, &val);
    check(mask == 0x007Fu, "T8132 host mask");
    check(val == 0x007Fu, "T8132 host val");

    ntasi_typec_usb2_sig_target(7u << 4, 0x0Fu, false, &mask, &val);
    check(mask == 0x007Fu, "T8132 quiesce mask");
    check(val == 0x000Au, "T8132 quiesce val clears relocated hostSig");
}

int main(void)
{
    test_clocked_detection();
    test_sig_targets();
    printf("apple-typec-usb2: passed\n");
    return 0;
}
