/* SPDX-License-Identifier: MIT */
#include "aic3_layout.h"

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
        return NTASI_AIC3_ERR_LAYOUT;

    end = base + size;
    access_end = address + access_size;
    return address >= base && access_end <= end ? NTASI_AIC3_OK
                                                : NTASI_AIC3_ERR_LAYOUT;
}

int ntasi_aic3_layout_from_csrt(const struct ntasi_aic3_csrt_v1 *csrt,
                                struct ntasi_aic3_layout *layout)
{
    uint64_t words_bytes;
    uint64_t offset;
    uint64_t event_address;

    if (csrt == NULL || layout == NULL)
        return NTASI_AIC3_ERR_ARGUMENT;
    if (csrt->signature != NTASI_AIC3_CSRT_SIGNATURE ||
        csrt->length < sizeof(*csrt) ||
        csrt->abi_major != NTASI_AIC3_CSRT_ABI_MAJOR ||
        csrt->aic_version != 3 ||
        !(csrt->flags & NTASI_AIC3_CSRT_FLAG_VALUES_RESOLVED))
        return NTASI_AIC3_ERR_ABI;
    if (csrt->nr_irq == 0 || csrt->max_irq == 0 ||
        csrt->nr_irq > csrt->max_irq || csrt->nr_die == 0 ||
        csrt->max_die == 0 || csrt->nr_die > csrt->max_die ||
        csrt->nr_die > UINT32_MAX / csrt->max_irq ||
        (csrt->max_irq & 31u) != 0)
        return NTASI_AIC3_ERR_RANGE;

    words_bytes = ((uint64_t)csrt->max_irq >> 5) * sizeof(uint32_t);
    offset = (uint64_t)csrt->config_offset +
             (uint64_t)csrt->max_irq * sizeof(uint32_t);
    if (offset > UINT32_MAX)
        return NTASI_AIC3_ERR_LAYOUT;

    *layout = (struct ntasi_aic3_layout){0};
    layout->controller_base = csrt->controller_base;
    layout->controller_size = csrt->controller_size;
    layout->nr_irq = csrt->nr_irq;
    layout->max_irq = csrt->max_irq;
    layout->nr_die = csrt->nr_die;
    layout->max_die = csrt->max_die;
    layout->config_offset = csrt->config_offset;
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
    if (offset > UINT32_MAX || offset < csrt->config_offset)
        return NTASI_AIC3_ERR_LAYOUT;
    layout->computed_die_stride = (uint32_t)(offset - csrt->config_offset);

    layout->extintrcfg_stride = csrt->extintrcfg_stride != 0
                                    ? csrt->extintrcfg_stride
                                    : layout->computed_die_stride;
    layout->intmaskset_stride = csrt->intmaskset_stride != 0
                                    ? csrt->intmaskset_stride
                                    : layout->computed_die_stride;
    layout->intmaskclear_stride = csrt->intmaskclear_stride != 0
                                      ? csrt->intmaskclear_stride
                                      : layout->computed_die_stride;
    layout->hwstate_stride = csrt->hwstate_stride != 0
                                 ? csrt->hwstate_stride
                                 : layout->computed_die_stride;

    if (layout->extintrcfg_stride < layout->computed_die_stride ||
        layout->intmaskset_stride < layout->computed_die_stride ||
        layout->intmaskclear_stride < layout->computed_die_stride ||
        layout->hwstate_stride < layout->computed_die_stride)
        return NTASI_AIC3_ERR_LAYOUT;

    if (add_u64_overflows(csrt->event_base, csrt->event_offset))
        return NTASI_AIC3_ERR_LAYOUT;
    event_address = csrt->event_base + csrt->event_offset;
    if (range_is_valid(csrt->event_base, csrt->event_size, event_address,
                       sizeof(uint32_t)) != NTASI_AIC3_OK)
        return NTASI_AIC3_ERR_LAYOUT;
    layout->event_address = event_address;

    {
        uint64_t config_bytes = (uint64_t)layout->max_irq * sizeof(uint32_t);
        uint32_t die;

        for (die = 0; die < layout->nr_die; ++die) {
            uint64_t cfg_rel = (uint64_t)layout->config_offset +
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
                               config_bytes) != NTASI_AIC3_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + sw_set_rel,
                               words_bytes) != NTASI_AIC3_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + sw_clr_rel,
                               words_bytes) != NTASI_AIC3_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + mask_set_rel,
                               words_bytes) != NTASI_AIC3_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + mask_clr_rel,
                               words_bytes) != NTASI_AIC3_OK ||
                range_is_valid(layout->controller_base, layout->controller_size,
                               layout->controller_base + hw_state_rel,
                               words_bytes) != NTASI_AIC3_OK)
                return NTASI_AIC3_ERR_LAYOUT;
        }
    }

    return NTASI_AIC3_OK;
}

int ntasi_aic3_decode_irq(const struct ntasi_aic3_layout *layout,
                          uint32_t flat_irq, uint32_t *die, uint32_t *irq)
{
    uint32_t decoded_die;
    uint32_t decoded_irq;

    if (layout == NULL || die == NULL || irq == NULL || layout->max_irq == 0)
        return NTASI_AIC3_ERR_ARGUMENT;

    decoded_die = flat_irq / layout->max_irq;
    decoded_irq = flat_irq % layout->max_irq;
    if (decoded_die >= layout->nr_die || decoded_irq >= layout->nr_irq)
        return NTASI_AIC3_ERR_RANGE;

    *die = decoded_die;
    *irq = decoded_irq;
    return NTASI_AIC3_OK;
}

int ntasi_aic3_bank_address(const struct ntasi_aic3_layout *layout,
                            enum ntasi_aic3_bank bank, uint32_t flat_irq,
                            uint64_t *address, uint32_t *bit)
{
    uint32_t die;
    uint32_t irq;
    uint32_t bank_offset;
    uint32_t stride;
    uint64_t relative;
    int status;

    if (layout == NULL || address == NULL || bit == NULL)
        return NTASI_AIC3_ERR_ARGUMENT;
    status = ntasi_aic3_decode_irq(layout, flat_irq, &die, &irq);
    if (status != NTASI_AIC3_OK)
        return status;

    switch (bank) {
    case NTASI_AIC3_SW_SET:
        bank_offset = layout->sw_set_offset;
        stride = layout->intmaskset_stride;
        break;
    case NTASI_AIC3_SW_CLEAR:
        bank_offset = layout->sw_clear_offset;
        stride = layout->intmaskclear_stride;
        break;
    case NTASI_AIC3_MASK_SET:
        bank_offset = layout->mask_set_offset;
        stride = layout->intmaskset_stride;
        break;
    case NTASI_AIC3_MASK_CLEAR:
        bank_offset = layout->mask_clear_offset;
        stride = layout->intmaskclear_stride;
        break;
    case NTASI_AIC3_HW_STATE:
        bank_offset = layout->hw_state_offset;
        stride = layout->hwstate_stride;
        break;
    default:
        return NTASI_AIC3_ERR_ARGUMENT;
    }

    relative = (uint64_t)bank_offset + (uint64_t)die * stride +
               ((uint64_t)irq >> 5) * sizeof(uint32_t);
    if (add_u64_overflows(layout->controller_base, relative))
        return NTASI_AIC3_ERR_LAYOUT;
    *address = layout->controller_base + relative;
    *bit = UINT32_C(1) << (irq & 31u);
    return range_is_valid(layout->controller_base, layout->controller_size,
                          *address, sizeof(uint32_t));
}

int ntasi_aic3_config_address(const struct ntasi_aic3_layout *layout,
                              uint32_t flat_irq, uint64_t *address)
{
    uint32_t die;
    uint32_t irq;
    uint64_t relative;
    int status;

    if (layout == NULL || address == NULL)
        return NTASI_AIC3_ERR_ARGUMENT;
    status = ntasi_aic3_decode_irq(layout, flat_irq, &die, &irq);
    if (status != NTASI_AIC3_OK)
        return status;

    relative = (uint64_t)layout->config_offset +
               (uint64_t)die * layout->extintrcfg_stride +
               (uint64_t)irq * sizeof(uint32_t);
    if (add_u64_overflows(layout->controller_base, relative))
        return NTASI_AIC3_ERR_LAYOUT;
    *address = layout->controller_base + relative;
    return range_is_valid(layout->controller_base, layout->controller_size,
                          *address, sizeof(uint32_t));
}

struct ntasi_aic3_event ntasi_aic3_decode_event(uint32_t raw_event)
{
    return (struct ntasi_aic3_event){
        .die = (uint8_t)(raw_event >> NTASI_AIC3_EVENT_DIE_SHIFT),
        .type = (uint8_t)(raw_event >> NTASI_AIC3_EVENT_TYPE_SHIFT),
        .irq = (uint16_t)raw_event,
    };
}
