/* SPDX-License-Identifier: MIT */
#include "../AppleTypeCLinkLoss.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-typec-link-loss: FAIL: %s\n", what);
        exit(1);
    }
}

/* The two readback layouts the profiles use: {mask, USB3, dummy}. */
static const uint32_t kMux[2][3] = {
    { 0x73u, 0x10u, 0x42u },
    { 0x3fu, 0x08u, 0x22u },
};

static ntasi_typec_link_regs live(unsigned int layout)
{
    ntasi_typec_link_regs r = { 0 };

    r.misc = 0x5u; /* out of reset, lanes swapped */
    r.power_stat = 0x3u;
    r.on_usb3_pipe = true;
    r.mux_mask = kMux[layout][0];
    r.mux_usb3 = kMux[layout][1];
    r.mux = r.mux_usb3;
    return r;
}

int main(void)
{
    for (unsigned int i = 0; i < 2u; i++) {
        ntasi_typec_link_regs r = live(i);

        check(!ntasi_typec_link_lost(&r), "a working USB3 link is left alone");
        r.mux |= ~r.mux_mask;
        check(!ntasi_typec_link_lost(&r), "bits outside the readback mask do not count");

        r = live(i);
        r.misc = 0x4u;
        check(ntasi_typec_link_lost(&r), "a PHY back in reset is a lost link");

        r = live(i);
        r.power_stat = 0x2u;
        check(ntasi_typec_link_lost(&r), "a PHY core without power is a lost link");

        r = live(i);
        r.mux = kMux[i][2];
        check(ntasi_typec_link_lost(&r), "a pipe handler parked on the dummy PHY is a lost link");
        r.mux = 0u;
        check(ntasi_typec_link_lost(&r), "a pipe handler at its reset value is a lost link");

        /* DisplayPort only: the pipe handler stays on the dummy PHY by design. */
        r = live(i);
        r.on_usb3_pipe = false;
        r.mux = kMux[i][2];
        check(!ntasi_typec_link_lost(&r), "a DisplayPort link does not need the USB3 pipe");
        r.misc = 0u;
        check(ntasi_typec_link_lost(&r), "a DisplayPort link needs the PHY");
    }
    printf("apple-typec-link-loss: passed\n");
    return 0;
}
