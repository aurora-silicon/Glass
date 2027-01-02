/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_TYPEC_USB2_CORE_H
#define NTASI_APPLE_TYPEC_USB2_CORE_H

/*
 * Portable, WDK-free USB2PHY clock-state and host/quiesce signal helpers for
 * AppleTypeC.
 *
 * Unlike Linux (which holds DWC3_RESET_N asserted before cutting USB2PHY clocks),
 * Windows usbxhci.sys keeps DWC3 running across hotplug, idle, and UFP states.
 * Keeping USB2PHY clocked in RUN mode while quiescing only USB2PHY_SIG host
 * signaling and VBUS detect avoids 5 s Stop Endpoint timeouts and xHCI
 * PrepareHardware / HCRST Code 10 failures.
 */

#include <stdbool.h>
#include <stdint.h>

#define NTASI_USB2PHY_USBCTL_MODE_MASK  0x7u
#define NTASI_USB2PHY_USBCTL_RUN        2u

#define NTASI_USB2PHY_CTL_RESET         (1u << 0)
#define NTASI_USB2PHY_CTL_PORT_RESET    (1u << 1)
#define NTASI_USB2PHY_CTL_APB_RESET_N   (1u << 2)
#define NTASI_USB2PHY_CTL_SIDDQ         (1u << 3)

#define NTASI_USB2PHY_SIG_VBUS_MASK     0x0Fu
#define NTASI_USB2PHY_SIG_VBUS_EN_MASK  0x0Au
#define NTASI_USB2PHY_SIG_HOST_DEFAULT  (7u << 12)

#define NTASI_USB2PHY_MISCTUNE_CLKGATES ((1u << 29) | (1u << 30))

typedef struct ntasi_typec_usb2_regs {
    uint32_t usbctl;
    uint32_t ctl;
    uint32_t misctune;
} ntasi_typec_usb2_regs;

static inline bool ntasi_typec_usb2_is_clocked(const ntasi_typec_usb2_regs *r)
{
    if ((r->usbctl & NTASI_USB2PHY_USBCTL_MODE_MASK) != NTASI_USB2PHY_USBCTL_RUN) {
        return false;
    }
    if ((r->ctl & (NTASI_USB2PHY_CTL_RESET |
                   NTASI_USB2PHY_CTL_PORT_RESET |
                   NTASI_USB2PHY_CTL_SIDDQ)) != 0u) {
        return false;
    }
    if ((r->ctl & NTASI_USB2PHY_CTL_APB_RESET_N) == 0u) {
        return false;
    }
    return (r->misctune & NTASI_USB2PHY_MISCTUNE_CLKGATES) == 0u;
}

static inline uint32_t ntasi_typec_usb2_quiesce_vbus(uint32_t host_vbus_force)
{
    /* Preserve FORCE_EN bits (1, 3) managed by the SoC profile, clear FORCE_VAL bits (0, 2). */
    return host_vbus_force & NTASI_USB2PHY_SIG_VBUS_EN_MASK;
}

static inline void ntasi_typec_usb2_sig_target(
    uint32_t host_sig_mask,
    uint32_t host_vbus_force,
    bool enable_host,
    uint32_t *out_mask,
    uint32_t *out_val
    )
{
    uint32_t host_sig = (host_sig_mask != 0u) ? host_sig_mask : NTASI_USB2PHY_SIG_HOST_DEFAULT;
    uint32_t vbus_host = host_vbus_force & NTASI_USB2PHY_SIG_VBUS_MASK;

    *out_mask = host_sig | NTASI_USB2PHY_SIG_VBUS_MASK;
    *out_val  = enable_host
                    ? (host_sig | vbus_host)
                    : ntasi_typec_usb2_quiesce_vbus(vbus_host);
}

#endif /* NTASI_APPLE_TYPEC_USB2_CORE_H */
