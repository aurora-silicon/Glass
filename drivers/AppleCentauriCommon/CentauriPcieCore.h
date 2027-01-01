/* SPDX-License-Identifier: MIT */
#ifndef CEN_PCIE_CORE_H
#define CEN_PCIE_CORE_H
#include <stdint.h>
#include <stddef.h>
enum cen_pcie_space { CEN_ECAM, CEN_PORT, CEN_PHY, CEN_PAD };
struct cen_pcie_io {
    void *context;
    int (*read)(void *, enum cen_pcie_space, unsigned, uint32_t, unsigned, uint32_t *);
    int (*write)(void *, enum cen_pcie_space, unsigned, uint32_t, unsigned, uint32_t);
    void (*delay_us)(void *, unsigned);
    /* Optional monotonic microseconds. When present, waits are bounded in
     * wall time; otherwise each 100 us poll counts as 100 us. */
    uint64_t (*now_us)(void *);
    /* Optional EL2 re-link (Aura N1 guest relink v1): 0 relinked, 1 not
     * offered by this hypervisor, <0 failed. info = {caps status, caps value,
     * relink status, relink detail}. */
    int (*relink)(void *, uint32_t info[4]);
};
/* Indicators the measured J813 Linux port cycle waits for but does not
 * require. A set bit means it did not settle in time; never a failure. */
#define CEN_ADV_PME_ACK      (1u << 0)
#define CEN_ADV_L2           (1u << 1)
#define CEN_ADV_PORT_IDLE    (1u << 2)
#define CEN_ADV_PORT_DRAIN   (1u << 3)
#define CEN_ADV_LTSSM_DOWN   (1u << 4)
#define CEN_ADV_LINK_DOWN    (1u << 5)
#define CEN_ADV_PIPE_IDLE    (1u << 6)
#define CEN_ADV_PIPE_LANES   (1u << 7)
#define CEN_ADV_RUN_CLEAR    (1u << 8)
#define CEN_ADV_PIPE_RELEASE (1u << 9)
/* The port did not take the interrupt routing; that function polls. */
#define CEN_ADV_NO_IRQ       (1u << 10)
/* The link's power saving did not read back as off before the reset. */
#define CEN_ADV_LINK_POWER   (1u << 11)
/* The port takes writes to this bus address as interrupts instead of passing
 * them on to memory. It lies above every DMA window handed to the radios. */
#define CEN_MSI_ADDRESS      0xfffff000u
/* cen_pcie.link_power: what the link may do while it is idle. */
#define CEN_LINK_L1          1u
#define CEN_LINK_L1_1        2u
#define CEN_LINK_L1_2        4u
#define CEN_LINK_CLOCK       8u /* the endpoint may stop the reference clock */
struct cen_pcie {
    struct cen_pcie_io io;
    uint32_t bridge[6], bars[3][2], pad;
    uint16_t pcie[3], msi[3], pm[3];
    uint32_t bar_size[3];
    unsigned lanes, ready, failed, clamped, link_up;
    /* Optional board reset on initial acquisition of a clamped controller.
     * Never applied during the firmware's own stage-4 PCIe cycle. */
    int (*reset_held)(void *context);
    /* MSI as Linux programs it: data 0xa5a0 + 0x100 * function; one vector
     * before the port cycle (centauri_pci.c), Multiple Message Enable 5 (32
     * vectors) for every function after it (centauri_ipc.c). msi_flags keeps
     * each function's control word read back after programming. */
    unsigned msi_multi;
    uint16_t msi_flags[3];
    /* Diagnostics only, never decisions: last step entered, last value a
     * wait read, and advisory indicators unsettled in the latest drain. */
    uint32_t step, last, advisory;
    /* Root/port state read when init found the endpoint unreachable (see
     * snapshot() for the order); recovery 0 none, 1 attempted, 2 recovered. */
    uint32_t snap[16];
    unsigned snapped, recovery;
    /* relinked: 0 not tried, 1 not offered, 2 failed, 3 relinked by EL2. */
    uint32_t relink_info[4];
    unsigned relinked;
    /* Nonzero on T8152 (J804): selects T8152 port+0x130 tunable (0x208) and
     * T8152 Apple root port ID range. Zero preserves J813 (T8142) verbatim. */
    unsigned t8152;
    /* Nonzero on T6050/T6051 (J714s): preserves port+0x3000 RID2SID entries
     * across cen_pcie_cycle() while keeping the standard port+0x130 tunable. */
    unsigned t6050;
    /* Set by the owner before init: the function whose vectors all raise the
     * port's first interrupt, 0 for none. irq_on: the port took that routing
     * the last time the function was prepared (BUS.md I1-I5). */
    unsigned irq,irq_on;
    /* Link power saving (BUS.md L1-L7). link_power: CEN_LINK_ bits in force, 0
     * off. link_caps: link capabilities, then L1 substate capabilities, each
     * endpoint then root. link_ltr: latency reporting switched on, bit 0 in
     * function 0 for the whole endpoint, bit 3 in the root port. link_exp and link_l1ss (endpoint, root)
     * locate the registers. */
    uint32_t link_power,link_ltr,link_caps[4];
    uint16_t link_exp[4],link_l1ss[2];
};
/* Function 3 means the root bridge. Caller exclusively owns the controller. */
/* prepare: msi_address is where the function's MSI writes go when they are not
 * routed to an interrupt. */
int cen_pcie_init(struct cen_pcie *, const struct cen_pcie_io *);
int cen_pcie_cycle(struct cen_pcie *);
int cen_pcie_prepare(struct cen_pcie *, unsigned function, uint64_t msi_address);
int cen_pcie_quiet(struct cen_pcie *, int function);
/* Power saving on an idle link, on or off: 0 done, 1 this link does not offer
 * it (left off), <0 failed (switched off again). Off at every start and before
 * every reset; the owner switches it on once the firmware runs. */
int cen_pcie_link_power(struct cen_pcie *, int on);
/* 0 when the endpoint is in the cold handoff state (see CentauriPcieCore.c). */
int cen_pcie_cold(struct cen_pcie *);
#endif
