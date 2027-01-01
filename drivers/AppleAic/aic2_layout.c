/* SPDX-License-Identifier: MIT */
/*
 * Derived from DJDeveloper's MIT AIC3 portable layout model, adapted to the
 * AIC2 register contract documented by Asahi Linux irq-apple-aic.c.
 */
#include "aic2_layout.h"

#include <limits.h>
#include <stddef.h>

static bool add_u64_overflows(uint64_t a, uint64_t b)
{
    return a > UINT64_MAX - b;
}

static int range_is_valid(uint64_t base, uint64_t size, uint64_t address,
                          uint64_t access_size)
{
    uint64_t end;
    uint64_t access_end;

    if (size == 0 || access_size == 0 || add_u64_overflows(base, size) ||
        add_u64_overflows(address, access_size))
        return NTASI_AIC2_ERR_LAYOUT;
    end = base + size;
    access_end = address + access_size;
    return address >= base && access_end <= end ? NTASI_AIC2_OK
                                                : NTASI_AIC2_ERR_LAYOUT;
}

int ntasi_aic2_layout_from_csrt(const struct ntasi_aic2_csrt_v1 *csrt,
                                struct ntasi_aic2_layout *layout)
{
    uint64_t words_bytes;
    uint64_t offset;

    if (csrt == NULL || layout == NULL)
        return NTASI_AIC2_ERR_ARGUMENT;
    if (csrt->signature != NTASI_AIC2_CSRT_SIGNATURE ||
        csrt->length != sizeof(*csrt) ||
        csrt->abi_major != NTASI_AIC2_CSRT_ABI_MAJOR ||
        csrt->aic_version != 2 ||
        !(csrt->flags & NTASI_AIC2_CSRT_FLAG_VALUES_RESOLVED))
        return NTASI_AIC2_ERR_ABI;
    if (csrt->nr_irq == 0 || csrt->max_irq == 0 ||
        csrt->nr_irq > csrt->max_irq || csrt->nr_die == 0 ||
        csrt->max_die == 0 || csrt->nr_die > csrt->max_die ||
        csrt->nr_die > UINT32_MAX / csrt->max_irq ||
        (csrt->max_irq & 31u) != 0 || csrt->main_cpu_count == 0)
        return NTASI_AIC2_ERR_RANGE;
    if (csrt->irq_config_offset != UINT32_C(0x2000) ||
        csrt->global_config_offset != UINT32_C(0x14) ||
        csrt->global_config_enable_mask != UINT32_C(1))
        return NTASI_AIC2_ERR_ABI;

    words_bytes = ((uint64_t)csrt->max_irq >> 5) * sizeof(uint32_t);
    offset = (uint64_t)csrt->irq_config_offset +
             (uint64_t)csrt->max_irq * sizeof(uint32_t);
    if (offset > UINT32_MAX)
        return NTASI_AIC2_ERR_LAYOUT;

    *layout = (struct ntasi_aic2_layout){0};
    layout->controller_base = csrt->controller_base;
    layout->controller_size = csrt->controller_size;
    layout->event_address = csrt->event_base + csrt->event_offset;
    layout->global_config_address =
        csrt->controller_base + csrt->global_config_offset;
    layout->nr_irq = csrt->nr_irq;
    layout->max_irq = csrt->max_irq;
    layout->nr_die = csrt->nr_die;
    layout->max_die = csrt->max_die;
    layout->main_cpu_count = csrt->main_cpu_count;
    layout->irq_config_offset = csrt->irq_config_offset;
    layout->global_config_enable_mask = csrt->global_config_enable_mask;

    layout->sw_set_offset = (uint32_t)offset;
    offset += words_bytes;
    layout->sw_clear_offset = (uint32_t)offset;
    offset += words_bytes;
    layout->mask_set_offset = (uint32_t)offset;
    offset += words_bytes;
    layout->mask_clear_offset = (uint32_t)offset;
    offset += words_bytes;
    layout->hw_state_offset = (uint32_t)offset;
    offset += words_bytes;
    if (offset > UINT32_MAX || offset < csrt->irq_config_offset)
        return NTASI_AIC2_ERR_LAYOUT;
    layout->computed_die_stride =
        (uint32_t)(offset - csrt->irq_config_offset);

    layout->extintrcfg_stride = csrt->extintrcfg_stride;
    layout->intmaskset_stride = csrt->intmaskset_stride;
    layout->intmaskclear_stride = csrt->intmaskclear_stride;
    layout->hwstate_stride = csrt->hwstate_stride;
    if (layout->extintrcfg_stride < layout->computed_die_stride ||
        layout->intmaskset_stride < layout->computed_die_stride ||
        layout->intmaskclear_stride < layout->computed_die_stride ||
        layout->hwstate_stride < layout->computed_die_stride)
        return NTASI_AIC2_ERR_LAYOUT;

    if (add_u64_overflows(csrt->event_base, csrt->event_offset) ||
        add_u64_overflows(csrt->controller_base,
                          csrt->global_config_offset))
        return NTASI_AIC2_ERR_LAYOUT;
    if (range_is_valid(csrt->event_base, csrt->event_size,
                       layout->event_address, sizeof(uint32_t)) !=
            NTASI_AIC2_OK ||
        range_is_valid(layout->controller_base, layout->controller_size,
                       layout->global_config_address, sizeof(uint32_t)) !=
            NTASI_AIC2_OK)
        return NTASI_AIC2_ERR_LAYOUT;
    {
        uint64_t config_bytes = (uint64_t)layout->max_irq * sizeof(uint32_t);
        uint32_t die;

        for (die = 0; die < layout->nr_die; ++die) {
            uint64_t cfg_rel = (uint64_t)layout->irq_config_offset +
                               (uint64_t)die * layout->extintrcfg_stride;
            uint64_t sw_set_rel = (uint64_t)layout->sw_set_offset +
                                  (uint64_t)die * layout->intmaskset_stride;
            uint64_t sw_clr_rel = (uint64_t)layout->sw_clear_offset +
                                  (uint64_t)die * layout->intmaskclear_stride;
            uint64_t mask_set_rel = (uint64_t)layout->mask_set_offset +
                                    (uint64_t)die * layout->intmaskset_stride;
            uint64_t mask_clr_rel =
                (uint64_t)layout->mask_clear_offset +
                (uint64_t)die * layout->intmaskclear_stride;
            uint64_t hw_state_rel = (uint64_t)layout->hw_state_offset +
                                    (uint64_t)die * layout->hwstate_stride;

            if (add_u64_overflows(layout->controller_base, cfg_rel) ||
                add_u64_overflows(layout->controller_base, sw_set_rel) ||
                add_u64_overflows(layout->controller_base, sw_clr_rel) ||
                add_u64_overflows(layout->controller_base, mask_set_rel) ||
                add_u64_overflows(layout->controller_base, mask_clr_rel) ||
                add_u64_overflows(layout->controller_base, hw_state_rel) ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + cfg_rel,
                               config_bytes) != NTASI_AIC2_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + sw_set_rel,
                               words_bytes) != NTASI_AIC2_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + sw_clr_rel,
                               words_bytes) != NTASI_AIC2_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + mask_set_rel,
                               words_bytes) != NTASI_AIC2_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + mask_clr_rel,
                               words_bytes) != NTASI_AIC2_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + hw_state_rel,
                               words_bytes) != NTASI_AIC2_OK)
                return NTASI_AIC2_ERR_LAYOUT;
        }
    }
    return NTASI_AIC2_OK;
}

int ntasi_aic2_decode_irq(const struct ntasi_aic2_layout *layout,
                          uint32_t flat_irq, uint32_t *die, uint32_t *irq)
{
    uint32_t decoded_die;
    uint32_t decoded_irq;

    if (layout == NULL || die == NULL || irq == NULL || layout->max_irq == 0)
        return NTASI_AIC2_ERR_ARGUMENT;
    decoded_die = flat_irq / layout->max_irq;
    decoded_irq = flat_irq % layout->max_irq;
    if (decoded_die >= layout->nr_die || decoded_irq >= layout->nr_irq)
        return NTASI_AIC2_ERR_RANGE;
    *die = decoded_die;
    *irq = decoded_irq;
    return NTASI_AIC2_OK;
}

int ntasi_aic2_bank_address(const struct ntasi_aic2_layout *layout,
                            enum ntasi_aic2_bank bank, uint32_t flat_irq,
                            uint64_t *address, uint32_t *bit)
{
    uint32_t die;
    uint32_t irq;
    uint32_t bank_offset;
    uint32_t stride;
    uint64_t relative;
    int status;

    if (layout == NULL || address == NULL || bit == NULL)
        return NTASI_AIC2_ERR_ARGUMENT;
    status = ntasi_aic2_decode_irq(layout, flat_irq, &die, &irq);
    if (status != NTASI_AIC2_OK)
        return status;
    switch (bank) {
    case NTASI_AIC2_SW_SET:
        bank_offset = layout->sw_set_offset;
        stride = layout->intmaskset_stride;
        break;
    case NTASI_AIC2_SW_CLEAR:
        bank_offset = layout->sw_clear_offset;
        stride = layout->intmaskclear_stride;
        break;
    case NTASI_AIC2_MASK_SET:
        bank_offset = layout->mask_set_offset;
        stride = layout->intmaskset_stride;
        break;
    case NTASI_AIC2_MASK_CLEAR:
        bank_offset = layout->mask_clear_offset;
        stride = layout->intmaskclear_stride;
        break;
    case NTASI_AIC2_HW_STATE:
        bank_offset = layout->hw_state_offset;
        stride = layout->hwstate_stride;
        break;
    default:
        return NTASI_AIC2_ERR_ARGUMENT;
    }
    relative = (uint64_t)bank_offset + (uint64_t)die * stride +
               ((uint64_t)irq >> 5) * sizeof(uint32_t);
    if (add_u64_overflows(layout->controller_base, relative))
        return NTASI_AIC2_ERR_LAYOUT;
    *address = layout->controller_base + relative;
    *bit = UINT32_C(1) << (irq & 31u);
    return range_is_valid(layout->controller_base, layout->controller_size,
                          *address, sizeof(uint32_t));
}

int ntasi_aic2_config_address(const struct ntasi_aic2_layout *layout,
                              uint32_t flat_irq, uint64_t *address)
{
    uint32_t die;
    uint32_t irq;
    uint64_t relative;
    int status;

    if (layout == NULL || address == NULL)
        return NTASI_AIC2_ERR_ARGUMENT;
    status = ntasi_aic2_decode_irq(layout, flat_irq, &die, &irq);
    if (status != NTASI_AIC2_OK)
        return status;
    relative = (uint64_t)layout->irq_config_offset +
               (uint64_t)die * layout->extintrcfg_stride +
               (uint64_t)irq * sizeof(uint32_t);
    if (add_u64_overflows(layout->controller_base, relative))
        return NTASI_AIC2_ERR_LAYOUT;
    *address = layout->controller_base + relative;
    return range_is_valid(layout->controller_base, layout->controller_size,
                          *address, sizeof(uint32_t));
}

struct ntasi_aic2_event ntasi_aic2_decode_event(uint32_t raw_event)
{
    return (struct ntasi_aic2_event){
        .die = (uint8_t)(raw_event >> NTASI_AIC2_EVENT_DIE_SHIFT),
        .type = (uint8_t)(raw_event >> NTASI_AIC2_EVENT_TYPE_SHIFT),
        .irq = (uint16_t)raw_event,
    };
}

int ntasi_aic2_validate_capabilities(const struct ntasi_aic2_csrt_v1 *csrt,
                                     uint32_t cap0,
                                     uint32_t maxnumirq)
{
    uint32_t nr_irq;
    uint32_t nr_die;
    uint32_t max_irq;
    uint32_t max_die;

    if (csrt == NULL)
        return NTASI_AIC2_ERR_ARGUMENT;
    nr_irq = cap0 & UINT32_C(0xffff);
    nr_die = ((cap0 >> 24) & UINT32_C(0xf)) + 1;
    max_irq = maxnumirq & UINT32_C(0xffff);
    max_die = (maxnumirq >> 24) & UINT32_C(0xf);
    return nr_irq == csrt->nr_irq && nr_die == csrt->nr_die &&
                   max_irq == csrt->max_irq && max_die == csrt->max_die
               ? NTASI_AIC2_OK
               : NTASI_AIC2_ERR_ABI;
}

uint32_t ntasi_aic2_enable_value(const struct ntasi_aic2_layout *layout,
                                 uint32_t current_config)
{
    if (layout == NULL)
        return current_config;
    return current_config | layout->global_config_enable_mask;
}
