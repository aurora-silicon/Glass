/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_TYPEC_LINK_LOSS_H
#define NTASI_APPLE_TYPEC_LINK_LOSS_H

/*
 * Did a port lose its USB3 or DisplayPort link setup behind the driver's back?
 *
 * No MMIO and no WDK here: the caller passes what it read. The question only
 * makes sense for a port the driver itself set up for USB3 or DisplayPort. In
 * USB2 and off mode the PHY core is powered down on purpose and reads the same
 * as a lost one, so asking there would set the port up again on every poll.
 */

#include <stdbool.h>
#include <stdint.h>

typedef struct ntasi_typec_link_regs {
    uint32_t misc;          /* ATCPHY_MISC */
    uint32_t power_stat;    /* ATCPHY_POWER_STAT */
    bool     on_usb3_pipe;  /* the driver switched the pipe handler to USB3 */
    uint32_t mux;           /* PIPE_MUX_CTRL */
    uint32_t mux_mask;      /* the profile's readback mask ... */
    uint32_t mux_usb3;      /* ... and what USB3 reads as under it */
} ntasi_typec_link_regs;

#define NTASI_TYPEC_LINK_MISC_RESET_N     (1u << 0)
#define NTASI_TYPEC_LINK_STAT_SLEEP_SMALL (1u << 0)

static inline bool ntasi_typec_link_lost(const ntasi_typec_link_regs *r)
{
    if ((r->misc & NTASI_TYPEC_LINK_MISC_RESET_N) == 0u ||
        (r->power_stat & NTASI_TYPEC_LINK_STAT_SLEEP_SMALL) == 0u) {
        return true;
    }
    return r->on_usb3_pipe && (r->mux & r->mux_mask) != r->mux_usb3;
}

#endif /* NTASI_APPLE_TYPEC_LINK_LOSS_H */
