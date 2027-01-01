/* SPDX-License-Identifier: MIT */
#include "aic2_platform.h"

_Static_assert(NTASI_AIC2_T6020_MSI_COUNT == 32,
               "T6020 PCIe0 exposes exactly 32 MSI inputs");
_Static_assert(NTASI_AIC2_T6020_MSI_LAST < NTASI_AIC2_T6020_NR_IRQ,
               "T6020 MSI bank must fit inside the physical AIC line space");
_Static_assert(NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV >=
                   NTASI_AIC2_T6020_CARRIER_MIN &&
                   NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV <
                   NTASI_AIC2_T6020_CARRIER_MAX,
               "xHCI published GSIV must stay in the carrier low range");
_Static_assert(NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV >=
                   NTASI_AIC2_T6020_CARRIER_MIN &&
                   NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV <
                   NTASI_AIC2_T6020_CARRIER_MAX,
               "ANS published GSIV must stay in the carrier low range");
_Static_assert(NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV >=
                   NTASI_AIC2_T6020_CARRIER_MIN &&
                   NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV <
                   NTASI_AIC2_T6020_CARRIER_MAX,
               "right-side xHCI published GSIV must stay in the carrier low range");
_Static_assert(NTASI_AIC2_T6020_UART_PUBLISHED_GSIV >=
                   NTASI_AIC2_T6020_CARRIER_MIN &&
                   NTASI_AIC2_T6020_UART_PUBLISHED_GSIV <
                   NTASI_AIC2_T6020_CARRIER_MAX,
               "UART published GSIV must stay in the carrier low range");
_Static_assert(NTASI_AIC2_T6020_XHCI_PHYSICAL_IRQ <
                   NTASI_AIC2_T6020_NR_IRQ &&
                   NTASI_AIC2_T6020_ANS_PHYSICAL_IRQ <
                   NTASI_AIC2_T6020_NR_IRQ &&
                   NTASI_AIC2_T6020_XHCI_RIGHT_PHYSICAL_IRQ <
                   NTASI_AIC2_T6020_NR_IRQ &&
                   NTASI_AIC2_T6020_UART_PHYSICAL_IRQ <
                   NTASI_AIC2_T6020_NR_IRQ,
               "fixed device aliases must name real T6020 AIC lines");
_Static_assert(NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV !=
                   NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV &&
                   NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV !=
                   NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV &&
                   NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV !=
                   NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV &&
                   NTASI_AIC2_T6020_UART_PUBLISHED_GSIV !=
                   NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV &&
                   NTASI_AIC2_T6020_UART_PUBLISHED_GSIV !=
                   NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV &&
                   NTASI_AIC2_T6020_UART_PUBLISHED_GSIV !=
                   NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV &&
                   NTASI_AIC2_T6020_XHCI_PHYSICAL_IRQ !=
                   NTASI_AIC2_T6020_ANS_PHYSICAL_IRQ &&
                   NTASI_AIC2_T6020_XHCI_PHYSICAL_IRQ !=
                   NTASI_AIC2_T6020_XHCI_RIGHT_PHYSICAL_IRQ &&
                   NTASI_AIC2_T6020_ANS_PHYSICAL_IRQ !=
                   NTASI_AIC2_T6020_XHCI_RIGHT_PHYSICAL_IRQ &&
                   NTASI_AIC2_T6020_UART_PHYSICAL_IRQ !=
                   NTASI_AIC2_T6020_XHCI_PHYSICAL_IRQ &&
                   NTASI_AIC2_T6020_UART_PHYSICAL_IRQ !=
                   NTASI_AIC2_T6020_ANS_PHYSICAL_IRQ &&
                   NTASI_AIC2_T6020_UART_PHYSICAL_IRQ !=
                   NTASI_AIC2_T6020_XHCI_RIGHT_PHYSICAL_IRQ,
               "fixed device aliases must be one-to-one");

struct ntasi_aic2_csrt_v1 ntasi_aic2_t6000_j316s_fixture(void)
{
    return (struct ntasi_aic2_csrt_v1){
        .signature = NTASI_AIC2_CSRT_SIGNATURE,
        .length = sizeof(struct ntasi_aic2_csrt_v1),
        .abi_major = NTASI_AIC2_CSRT_ABI_MAJOR,
        .abi_minor = NTASI_AIC2_CSRT_ABI_MINOR,
        .aic_version = 2,
        .flags = NTASI_AIC2_CSRT_FLAG_VALUES_RESOLVED |
                 NTASI_AIC2_CSRT_FLAG_FAST_IPI |
                 NTASI_AIC2_CSRT_FLAG_LOCAL_FAST_IPI,
        .chip_id = UINT32_C(0x6000),
        /*
         * ADT identifies this machine as the string "J316s"; it does not
         * establish a numeric board-id encoding for this ABI. Keep zero
         * instead of inventing one.
         */
        .board_id = 0,
        .controller_base = UINT64_C(0x28e100000),
        .controller_size = UINT64_C(0x50000),
        .event_base = UINT64_C(0x28e100000),
        .event_size = UINT64_C(0x50000),
        .event_offset = UINT32_C(0xc000),
        .cap0_offset = UINT32_C(0x4),
        .maxnumirq_offset = UINT32_C(0xc),
        .irq_config_offset = UINT32_C(0x2000),
        .global_config_offset = UINT32_C(0x14),
        .global_config_enable_mask = UINT32_C(1),
        .nr_irq = 1806,
        .max_irq = 4096,
        .nr_die = 1,
        .max_die = 8,
        .extintrcfg_stride = UINT32_C(0x4a00),
        .intmaskset_stride = UINT32_C(0x4a00),
        .intmaskclear_stride = UINT32_C(0x4a00),
        .hwstate_stride = UINT32_C(0x4a00),
        .main_cpu_count = 10,
    };
}

struct ntasi_aic2_csrt_v1 ntasi_aic2_t6002_m1_ultra_fixture(void)
{
    struct ntasi_aic2_csrt_v1 fixture =
        ntasi_aic2_t6000_j316s_fixture();

    fixture.chip_id = UINT32_C(0x6002);
    fixture.nr_die = 2;
    /* M1 Ultra (J375d): 2 dies x (2E + 8P) = 20 cores. */
    fixture.main_cpu_count = 20;
    return fixture;
}

struct ntasi_aic2_csrt_v1 ntasi_aic2_t6020_m2_pro_fixture(void)
{
    struct ntasi_aic2_csrt_v1 fixture =
        ntasi_aic2_t6000_j316s_fixture();

    fixture.chip_id = UINT32_C(0x6020);
    /*
     * Linux's T6020 device tree describes the AIC2 core and EVENT page as
     * separate, adjacent apertures. Keep them separate in the firmware ABI so
     * this profile exercises the mapping contract used on real M2 Pro rather
     * than relying on the wider bring-up mapping captured on j316s.
     */
    fixture.controller_size = UINT64_C(0xc000);
    fixture.event_base = UINT64_C(0x28e10c000);
    fixture.event_size = UINT64_C(0x1000);
    fixture.event_offset = 0;
    /*
     * Live T6020 CAP0 is 0x000807a9: the low 16 bits advertise 1961 IRQs.
     * Keep the J316s value separate because Windows validates this field
     * against the controller before registering the HAL extension.
     */
    fixture.nr_irq = 1961;
    /* Full/unbinned M2 Pro topology: 4 efficiency + 8 performance cores. */
    fixture.main_cpu_count = 12;
    return fixture;
}

struct ntasi_aic2_csrt_v1 ntasi_aic2_t6022_m2_ultra_fixture(void)
{
    struct ntasi_aic2_csrt_v1 fixture =
        ntasi_aic2_t6020_m2_pro_fixture();

    fixture.chip_id = UINT32_C(0x6022);
    fixture.nr_die = 2;
    /* M2 Ultra (J475d / J180d): 2 dies x (4E + 8P) = 24 cores. */
    fixture.main_cpu_count = 24;
    return fixture;
}

size_t ntasi_aic2_t6020_m2_pro_aliases(
    struct ntasi_aic2_csrt_alias_entry_v1 *out, size_t max_count)
{
    size_t i;

    if (out == NULL || max_count < NTASI_AIC2_T6020_FIXED_ALIAS_COUNT)
        return 0;
    out[0].published_gsiv = NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV;
    out[0].physical_irq = NTASI_AIC2_T6020_XHCI_PHYSICAL_IRQ;
    out[1].published_gsiv = NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV;
    out[1].physical_irq = NTASI_AIC2_T6020_ANS_PHYSICAL_IRQ;
    out[2].published_gsiv = NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV;
    out[2].physical_irq = NTASI_AIC2_T6020_XHCI_RIGHT_PHYSICAL_IRQ;
    out[3].published_gsiv = NTASI_AIC2_T6020_UART_PUBLISHED_GSIV;
    out[3].physical_irq = NTASI_AIC2_T6020_UART_PHYSICAL_IRQ;
    for (i = 0; i < NTASI_AIC2_T6020_FIXED_ALIAS_COUNT; ++i) {
        if (!ntasi_aic2_t6020_alias_is_disjoint_from_msi(
                out[i].published_gsiv, out[i].physical_irq))
            return 0;
    }
    /*
     * Set-level validation, not just per-entry.  A duplicate published GSIV
     * here would hand two devices the same interrupt -- and one of the three
     * entries is the boot USB controller, so the failure mode is an unbootable
     * machine.  Refuse to emit rather than emit something ambiguous.
     */
    if (!ntasi_aic2_t6020_aliases_are_wellformed(
            out, NTASI_AIC2_T6020_FIXED_ALIAS_COUNT))
        return 0;
    return NTASI_AIC2_T6020_FIXED_ALIAS_COUNT;
}

size_t ntasi_aic2_t6020_m2_pro_media_aliases(
    struct ntasi_aic2_csrt_alias_entry_v1 *out, size_t max_count)
{
    size_t base;

    if (out == NULL || max_count < NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT)
        return 0;

    /*
     * Reuse the fixed set verbatim rather than restating it.  The boot USB
     * controller's translation must be identical in both profiles, and the
     * cheapest way to guarantee that is to not keep a second copy of it.
     */
    base = ntasi_aic2_t6020_m2_pro_aliases(out, max_count);
    if (base != NTASI_AIC2_T6020_FIXED_ALIAS_COUNT)
        return 0;

    out[base + 0].published_gsiv = NTASI_AIC2_T6020_MCA_ADMAC_PUBLISHED_GSIV;
    out[base + 0].physical_irq = NTASI_AIC2_T6020_MCA_ADMAC_PHYSICAL_IRQ;
    out[base + 1].published_gsiv = NTASI_AIC2_T6020_MCA_CL0_PUBLISHED_GSIV;
    out[base + 1].physical_irq = NTASI_AIC2_T6020_MCA_CL0_PHYSICAL_IRQ;
    out[base + 2].published_gsiv = NTASI_AIC2_T6020_MCA_CL2_PUBLISHED_GSIV;
    out[base + 2].physical_irq = NTASI_AIC2_T6020_MCA_CL2_PHYSICAL_IRQ;
    out[base + 3].published_gsiv = NTASI_AIC2_T6020_MCA_I2C2_PUBLISHED_GSIV;
    out[base + 3].physical_irq = NTASI_AIC2_T6020_MCA_I2C2_PHYSICAL_IRQ;
    out[base + 4].published_gsiv = NTASI_AIC2_T6020_SIO_DART_PUBLISHED_GSIV;
    out[base + 4].physical_irq = NTASI_AIC2_T6020_SIO_DART_PHYSICAL_IRQ;

    /*
     * The same set-level validation the fixed set gets.  A duplicate here
     * would hand an audio device the boot disk's interrupt.
     */
    if (!ntasi_aic2_t6020_aliases_are_wellformed(
            out, NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT))
        return 0;
    return NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT;
}

size_t ntasi_aic2_t6020_m2_pro_gpu_aliases(
    struct ntasi_aic2_csrt_alias_entry_v1 *out, size_t max_count)
{
    size_t base;

    if (out == NULL || max_count < NTASI_AIC2_T6020_GPU_ALIAS_COUNT)
        return 0;

    base = ntasi_aic2_t6020_m2_pro_aliases(out, max_count);
    if (base != NTASI_AIC2_T6020_FIXED_ALIAS_COUNT)
        return 0;

    out[base].published_gsiv = NTASI_AIC2_T6020_AGX_MAILBOX_PUBLISHED_GSIV;
    out[base].physical_irq = NTASI_AIC2_T6020_AGX_MAILBOX_PHYSICAL_IRQ;

    if (!ntasi_aic2_t6020_aliases_are_wellformed(
            out, NTASI_AIC2_T6020_GPU_ALIAS_COUNT))
        return 0;
    return NTASI_AIC2_T6020_GPU_ALIAS_COUNT;
}

size_t ntasi_aic2_t6020_m2_pro_media_gpu_aliases(
    struct ntasi_aic2_csrt_alias_entry_v1 *out, size_t max_count)
{
    size_t base;

    if (out == NULL || max_count < NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT)
        return 0;

    /*
     * Media first, verbatim, so this table is a strict superset of the media
     * one exactly as the media table is a strict superset of the fixed four.
     * The boot USB controller's 37 -> 1274 stays first in all four variants.
     */
    base = ntasi_aic2_t6020_m2_pro_media_aliases(out, max_count);
    if (base != NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT)
        return 0;

    out[base].published_gsiv = NTASI_AIC2_T6020_AGX_MAILBOX_PUBLISHED_GSIV;
    out[base].physical_irq = NTASI_AIC2_T6020_AGX_MAILBOX_PHYSICAL_IRQ;

    /*
     * THIS is what replaced CSRT.aslc's #error.  The two feature sets used to
     * be refused at compile time because both claimed published GSIV 40; the
     * AGX mailbox moved to 46 so they are disjoint, and this call is the check
     * that a future edit cannot silently undo.  A collision returns 0 and the
     * emitter refuses to write a table rather than emitting one in which a
     * single published number means two physical lines.
     */
    if (!ntasi_aic2_t6020_aliases_are_wellformed(
            out, NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT))
        return 0;
    return NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT;
}
