/* SPDX-License-Identifier: MIT */
#include "aic_native.h"

#include "aic1_layout.h"
#include "aic2_layout.h"
#include "aic3_layout.h"

#include <limits.h>
#include <string.h>

static int range_is_valid(uint64_t base, uint64_t size, uint64_t address,
                          uint64_t access_size)
{
    uint64_t end;
    uint64_t access_end;

    if (size == 0 || access_size == 0 || base > UINT64_MAX - size ||
        address > UINT64_MAX - access_size)
        return NTASI_AIC_NATIVE_ERR_LAYOUT;
    end = base + size;
    access_end = address + access_size;
    return address >= base && access_end <= end ? NTASI_AIC_NATIVE_OK
                                                : NTASI_AIC_NATIVE_ERR_LAYOUT;
}

static int from_aic1(const struct ntasi_aic1_csrt_v1 *csrt,
                     struct ntasi_aic_native_firmware *firmware,
                     struct ntasi_aic_native_layout *layout)
{
    struct ntasi_aic1_layout source;

    if (ntasi_aic1_layout_from_csrt(csrt, &source) != NTASI_AIC1_OK)
        return NTASI_AIC_NATIVE_ERR_ABI;
    *firmware = (struct ntasi_aic_native_firmware){
        .generation = NTASI_AIC_GENERATION_1,
        .flags = csrt->flags,
        .chip_id = csrt->chip_id,
        .board_id = csrt->board_id,
        .controller_base = csrt->controller_base,
        .controller_size = csrt->controller_size,
        .event_base = csrt->event_base,
        .event_size = csrt->event_size,
        .cap0_offset = csrt->info_offset,
        .nr_irq = csrt->nr_irq,
        .max_irq = csrt->max_irq,
        .nr_die = 1,
        .max_die = 1,
        .main_cpu_count = csrt->main_cpu_count,
    };
    *layout = (struct ntasi_aic_native_layout){
        .generation = NTASI_AIC_GENERATION_1,
        .controller_base = source.controller_base,
        .controller_size = source.controller_size,
        .event_address = source.event_address,
        .global_config_address = source.global_config_address,
        .nr_irq = source.nr_irq,
        .max_irq = source.max_irq,
        .nr_die = 1,
        .max_die = 1,
        .main_cpu_count = source.main_cpu_count,
        .target_cpu_offset = source.target_cpu_offset,
        .sw_set_offset = source.sw_set_offset,
        .sw_clear_offset = source.sw_clear_offset,
        .mask_set_offset = source.mask_set_offset,
        .mask_clear_offset = source.mask_clear_offset,
        .hw_state_offset = source.hw_state_offset,
        .config_stride = source.bank_stride,
        .mask_set_stride = source.bank_stride,
        .mask_clear_stride = source.bank_stride,
        .hw_state_stride = source.bank_stride,
        .has_explicit_target = true,
    };
    return NTASI_AIC_NATIVE_OK;
}

static int from_aic2(const struct ntasi_aic2_csrt_v1 *csrt,
                     struct ntasi_aic_native_firmware *firmware,
                     struct ntasi_aic_native_layout *layout)
{
    struct ntasi_aic2_layout source;

    if (ntasi_aic2_layout_from_csrt(csrt, &source) != NTASI_AIC2_OK ||
        source.main_cpu_count > 64)
        return NTASI_AIC_NATIVE_ERR_ABI;
    *firmware = (struct ntasi_aic_native_firmware){
        .generation = NTASI_AIC_GENERATION_2,
        .flags = csrt->flags,
        .chip_id = csrt->chip_id,
        .board_id = csrt->board_id,
        .controller_base = csrt->controller_base,
        .controller_size = csrt->controller_size,
        .event_base = csrt->event_base,
        .event_size = csrt->event_size,
        .cap0_offset = csrt->cap0_offset,
        .maxnumirq_offset = csrt->maxnumirq_offset,
        .nr_irq = csrt->nr_irq,
        .max_irq = csrt->max_irq,
        .nr_die = csrt->nr_die,
        .max_die = csrt->max_die,
        .main_cpu_count = csrt->main_cpu_count,
    };
    *layout = (struct ntasi_aic_native_layout){
        .generation = NTASI_AIC_GENERATION_2,
        .controller_base = source.controller_base,
        .controller_size = source.controller_size,
        .event_address = source.event_address,
        .global_config_address = source.global_config_address,
        .global_config_enable_mask = source.global_config_enable_mask,
        .nr_irq = source.nr_irq,
        .max_irq = source.max_irq,
        .nr_die = source.nr_die,
        .max_die = source.max_die,
        .main_cpu_count = source.main_cpu_count,
        .config_offset = source.irq_config_offset,
        .sw_set_offset = source.sw_set_offset,
        .sw_clear_offset = source.sw_clear_offset,
        .mask_set_offset = source.mask_set_offset,
        .mask_clear_offset = source.mask_clear_offset,
        .hw_state_offset = source.hw_state_offset,
        .config_stride = source.extintrcfg_stride,
        .mask_set_stride = source.intmaskset_stride,
        .mask_clear_stride = source.intmaskclear_stride,
        .hw_state_stride = source.hwstate_stride,
        .has_global_config = true,
    };
    return NTASI_AIC_NATIVE_OK;
}

static int from_aic3(const struct ntasi_aic3_csrt_v1 *csrt,
                     struct ntasi_aic_native_firmware *firmware,
                     struct ntasi_aic_native_layout *layout)
{
    struct ntasi_aic3_layout source;
    uint32_t cpu_count = csrt->reserved[0];

    if (ntasi_aic3_layout_from_csrt(csrt, &source) != NTASI_AIC3_OK ||
        cpu_count == 0 || cpu_count > 64)
        return NTASI_AIC_NATIVE_ERR_ABI;
    *firmware = (struct ntasi_aic_native_firmware){
        .generation = NTASI_AIC_GENERATION_3,
        .flags = csrt->flags,
        .chip_id = csrt->chip_id,
        .board_id = csrt->board_id,
        .controller_base = csrt->controller_base,
        .controller_size = csrt->controller_size,
        .event_base = csrt->event_base,
        .event_size = csrt->event_size,
        .cap0_offset = csrt->cap0_offset,
        .maxnumirq_offset = csrt->maxnumirq_offset,
        .nr_irq = csrt->nr_irq,
        .max_irq = csrt->max_irq,
        .nr_die = csrt->nr_die,
        .max_die = csrt->max_die,
        .main_cpu_count = cpu_count,
    };
    *layout = (struct ntasi_aic_native_layout){
        .generation = NTASI_AIC_GENERATION_3,
        .controller_base = source.controller_base,
        .controller_size = source.controller_size,
        .event_address = source.event_address,
        .global_config_address = source.controller_base + UINT32_C(0x14),
        .global_config_enable_mask = UINT32_C(1),
        .nr_irq = source.nr_irq,
        .max_irq = source.max_irq,
        .nr_die = source.nr_die,
        .max_die = source.max_die,
        .main_cpu_count = cpu_count,
        .config_offset = source.config_offset,
        .sw_set_offset = source.sw_set_offset,
        .sw_clear_offset = source.sw_clear_offset,
        .mask_set_offset = source.mask_set_offset,
        .mask_clear_offset = source.mask_clear_offset,
        .hw_state_offset = source.hw_state_offset,
        .config_stride = source.extintrcfg_stride,
        .mask_set_stride = source.intmaskset_stride,
        .mask_clear_stride = source.intmaskclear_stride,
        .hw_state_stride = source.hwstate_stride,
        .has_global_config = true,
    };
    if (range_is_valid(layout->controller_base, layout->controller_size,
                       layout->global_config_address, sizeof(uint32_t)) !=
            NTASI_AIC_NATIVE_OK)
        return NTASI_AIC_NATIVE_ERR_LAYOUT;
    return NTASI_AIC_NATIVE_OK;
}

int ntasi_aic_native_from_payload(const void *payload, size_t payload_size,
                                  struct ntasi_aic_native_firmware *firmware,
                                  struct ntasi_aic_native_layout *layout)
{
    uint32_t signature;

    if (payload == NULL || firmware == NULL || layout == NULL)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    if (payload_size != 144)
        return NTASI_AIC_NATIVE_ERR_ABI;
    memcpy(&signature, payload, sizeof(signature));
    switch (signature) {
    case NTASI_AIC1_CSRT_SIGNATURE:
        return from_aic1(payload, firmware, layout);
    case NTASI_AIC2_CSRT_SIGNATURE:
        return from_aic2(payload, firmware, layout);
    case NTASI_AIC3_CSRT_SIGNATURE:
        return from_aic3(payload, firmware, layout);
    default:
        return NTASI_AIC_NATIVE_ERR_ABI;
    }
}

int ntasi_aic_native_decode_irq(const struct ntasi_aic_native_layout *layout,
                                uint32_t flat_irq, uint32_t *die,
                                uint32_t *irq)
{
    uint32_t decoded_die;
    uint32_t decoded_irq;

    if (layout == NULL || die == NULL || irq == NULL || layout->max_irq == 0)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    decoded_die = flat_irq / layout->max_irq;
    decoded_irq = flat_irq % layout->max_irq;
    if (decoded_die >= layout->nr_die || decoded_irq >= layout->nr_irq)
        return NTASI_AIC_NATIVE_ERR_RANGE;
    *die = decoded_die;
    *irq = decoded_irq;
    return NTASI_AIC_NATIVE_OK;
}

int ntasi_aic_native_bank_address(const struct ntasi_aic_native_layout *layout,
                                  enum ntasi_aic_native_bank bank,
                                  uint32_t flat_irq, uint64_t *address,
                                  uint32_t *bit)
{
    uint32_t die;
    uint32_t irq;
    uint32_t offset;
    uint32_t stride;
    uint64_t relative;
    int status;

    if (layout == NULL || address == NULL || bit == NULL)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    status = ntasi_aic_native_decode_irq(layout, flat_irq, &die, &irq);
    if (status != NTASI_AIC_NATIVE_OK)
        return status;
    switch (bank) {
    case NTASI_AIC_NATIVE_SW_SET:
        offset = layout->sw_set_offset; stride = layout->mask_set_stride; break;
    case NTASI_AIC_NATIVE_SW_CLEAR:
        offset = layout->sw_clear_offset; stride = layout->mask_clear_stride; break;
    case NTASI_AIC_NATIVE_MASK_SET:
        offset = layout->mask_set_offset; stride = layout->mask_set_stride; break;
    case NTASI_AIC_NATIVE_MASK_CLEAR:
        offset = layout->mask_clear_offset; stride = layout->mask_clear_stride; break;
    case NTASI_AIC_NATIVE_HW_STATE:
        offset = layout->hw_state_offset; stride = layout->hw_state_stride; break;
    default: return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    }
    relative = (uint64_t)offset + (uint64_t)die * stride +
               ((uint64_t)irq >> 5) * sizeof(uint32_t);
    if (layout->controller_base > UINT64_MAX - relative)
        return NTASI_AIC_NATIVE_ERR_LAYOUT;
    *address = layout->controller_base + relative;
    *bit = UINT32_C(1) << (irq & 31u);
    return range_is_valid(layout->controller_base, layout->controller_size,
                          *address, sizeof(uint32_t));
}

int ntasi_aic_native_target_address(
    const struct ntasi_aic_native_layout *layout, uint32_t flat_irq,
    uint64_t *address)
{
    uint32_t die;
    uint32_t irq;
    uint64_t relative;
    int status;

    if (layout == NULL || address == NULL)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    if (!layout->has_explicit_target)
        return NTASI_AIC_NATIVE_ERR_UNSUPPORTED;
    status = ntasi_aic_native_decode_irq(layout, flat_irq, &die, &irq);
    if (status != NTASI_AIC_NATIVE_OK)
        return status;
    relative = (uint64_t)layout->target_cpu_offset +
               (uint64_t)die * layout->config_stride +
               (uint64_t)irq * sizeof(uint32_t);
    if (layout->controller_base > UINT64_MAX - relative)
        return NTASI_AIC_NATIVE_ERR_LAYOUT;
    *address = layout->controller_base + relative;
    return range_is_valid(layout->controller_base, layout->controller_size,
                          *address, sizeof(uint32_t));
}

int ntasi_aic_native_validate_capabilities(
    const struct ntasi_aic_native_firmware *firmware, uint32_t cap0,
    uint32_t maxnumirq)
{
    uint32_t nr_die;

    if (firmware == NULL)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    if ((cap0 & UINT32_C(0xffff)) != firmware->nr_irq)
        return NTASI_AIC_NATIVE_ERR_ABI;
    if (firmware->generation == NTASI_AIC_GENERATION_1)
        return NTASI_AIC_NATIVE_OK;
    nr_die = ((cap0 >> 24) & UINT32_C(0xf)) + 1;
    return nr_die == firmware->nr_die &&
           (maxnumirq & UINT32_C(0xffff)) == firmware->max_irq &&
           ((maxnumirq >> 24) & UINT32_C(0xf)) == firmware->max_die
        ? NTASI_AIC_NATIVE_OK : NTASI_AIC_NATIVE_ERR_ABI;
}

uint32_t ntasi_aic_native_enable_value(
    const struct ntasi_aic_native_layout *layout, uint32_t current_config)
{
    if (layout == NULL || !layout->has_global_config)
        return current_config;
    return current_config | layout->global_config_enable_mask;
}

int ntasi_aic_native_begin_event(
    const struct ntasi_aic_native_layout *layout, uint32_t raw_event,
    struct ntasi_aic_native_active_event *active,
    struct ntasi_aic_native_begin_result *result)
{
    uint32_t type;
    uint32_t die;
    uint32_t irq;

    if (layout == NULL || active == NULL || result == NULL)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    *result = (struct ntasi_aic_native_begin_result){
        .kind = NTASI_AIC_NATIVE_BEGIN_SPURIOUS,
    };
    if (raw_event == 0)
        return NTASI_AIC_NATIVE_OK;
    type = (raw_event >> 16) & UINT32_C(0xff);
    if (type == 0) {
        switch (raw_event) {
        case NTASI_AIC_FIQ_GUEST_PHYS:
            result->flat_irq = NTASI_AIC_LINE_TIMER_PHYS; break;
        case NTASI_AIC_FIQ_GUEST_VIRT:
            result->flat_irq = NTASI_AIC_LINE_TIMER_VIRT; break;
        case NTASI_AIC_FIQ_CPU_PMU_E:
            result->flat_irq = NTASI_AIC_LINE_CPU_PMU_E; break;
        case NTASI_AIC_FIQ_CPU_PMU_P:
            result->flat_irq = NTASI_AIC_LINE_CPU_PMU; break;
        default: return NTASI_AIC_NATIVE_ERR_EVENT;
        }
        /*
         * A type-0 value is a processor-local FIQ source, not an acknowledged
         * AIC hardware EVENT.  Windows owns its timer/PMU completion through
         * the architected source and does not use the AIC controller EOI to
         * unmask it.  In particular, it must not occupy the hardware active
         * slot: a local EOI can legitimately arrive while a peripheral token
         * is held, and retaining the local token would turn the next hardware
         * accept into a false active-state failure.
         */
        result->kind = NTASI_AIC_NATIVE_BEGIN_LINE;
        return NTASI_AIC_NATIVE_OK;
    }
    if (type == NTASI_AIC_EVENT_TYPE_IPI) {
        result->kind = NTASI_AIC_NATIVE_BEGIN_IPI;
        result->flat_irq = NTASI_AIC_LINE_FAST_IPI;
        result->ipi_reason = (uint16_t)raw_event;
        result->ipi_carrier =
            (raw_event & NTASI_AIC_IPI_TRANSPORT_CARRIER) != 0;
        return NTASI_AIC_NATIVE_OK;
    }
    die = raw_event >> 24;
    irq = (uint16_t)raw_event;
    if (type != NTASI_AIC_EVENT_TYPE_HW ||
        die >= layout->nr_die || irq >= layout->nr_irq)
        return NTASI_AIC_NATIVE_ERR_EVENT;
    {
        uint64_t flat_irq = (uint64_t)die * (uint64_t)layout->max_irq + irq;
        uint32_t decoded_die;
        uint32_t decoded_irq;

        if (flat_irq > UINT32_MAX ||
            ntasi_aic_native_decode_irq(layout, (uint32_t)flat_irq,
                                        &decoded_die, &decoded_irq) !=
                NTASI_AIC_NATIVE_OK ||
            decoded_die != die || decoded_irq != irq)
            return NTASI_AIC_NATIVE_ERR_EVENT;
        if (active->valid)
            return NTASI_AIC_NATIVE_ERR_ACTIVE;
        *active = (struct ntasi_aic_native_active_event){
            .raw_event = raw_event,
            .flat_irq = (uint32_t)flat_irq,
            .valid = true,
        };
    }
    result->kind = NTASI_AIC_NATIVE_BEGIN_LINE;
    result->flat_irq = active->flat_irq;
    return NTASI_AIC_NATIVE_OK;
}

int ntasi_aic_native_complete_event(
    const struct ntasi_aic_native_layout *layout,
    struct ntasi_aic_native_active_event *active, uint32_t raw_event,
    bool line_enabled, struct ntasi_aic_native_eoi_operation *operation)
{
    int status;

    if (layout == NULL || active == NULL || operation == NULL)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    if (!active->valid || active->raw_event != raw_event)
        return NTASI_AIC_NATIVE_ERR_ACTIVE;
    *operation = (struct ntasi_aic_native_eoi_operation){0};
    if (((raw_event >> 16) & UINT32_C(0xff)) != NTASI_AIC_EVENT_TYPE_HW)
        return NTASI_AIC_NATIVE_ERR_ACTIVE;
    if (line_enabled) {
        status = ntasi_aic_native_bank_address(
            layout, NTASI_AIC_NATIVE_MASK_CLEAR, active->flat_irq,
            &operation->address, &operation->value);
        if (status != NTASI_AIC_NATIVE_OK)
            return NTASI_AIC_NATIVE_ERR_EVENT;
        operation->write_mask_clear = true;
    }
    *active = (struct ntasi_aic_native_active_event){0};
    return NTASI_AIC_NATIVE_OK;
}

int ntasi_aic_native_begin_ipi_event(
    struct ntasi_aic_native_active_event *active, uint32_t raw_event,
    uint32_t ipi_class)
{
    if (active == NULL ||
        ((raw_event >> 16) & UINT32_C(0xff)) != NTASI_AIC_EVENT_TYPE_IPI)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    if (active->valid)
        return NTASI_AIC_NATIVE_ERR_ACTIVE;
    if (ipi_class > UINT32_MAX - NTASI_AIC_LINE_FAST_IPI)
        return NTASI_AIC_NATIVE_ERR_RANGE;

    *active = (struct ntasi_aic_native_active_event){
        .raw_event = raw_event,
        .flat_irq = NTASI_AIC_LINE_FAST_IPI + ipi_class,
        .valid = true,
    };
    return NTASI_AIC_NATIVE_OK;
}

int ntasi_aic_native_active_ipi_class(
    const struct ntasi_aic_native_active_event *active, uint32_t raw_event,
    uint32_t *ipi_class)
{
    if (active == NULL || ipi_class == NULL)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    if (!active->valid || active->raw_event != raw_event ||
        ((raw_event >> 16) & UINT32_C(0xff)) != NTASI_AIC_EVENT_TYPE_IPI ||
        active->flat_irq < NTASI_AIC_LINE_FAST_IPI)
        return NTASI_AIC_NATIVE_ERR_ACTIVE;

    *ipi_class = active->flat_irq - NTASI_AIC_LINE_FAST_IPI;
    return NTASI_AIC_NATIVE_OK;
}

int ntasi_aic_native_complete_ipi_event(
    struct ntasi_aic_native_active_event *active, uint32_t raw_event)
{
    uint32_t ipi_class;

    if (ntasi_aic_native_active_ipi_class(active, raw_event, &ipi_class) !=
        NTASI_AIC_NATIVE_OK)
        return NTASI_AIC_NATIVE_ERR_ACTIVE;
    *active = (struct ntasi_aic_native_active_event){0};
    return NTASI_AIC_NATIVE_OK;
}

static uint32_t alias_tail_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint16_t alias_tail_get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}

int ntasi_aic_native_parse_alias_tail(
    const uint8_t *tail, size_t tail_length,
    struct ntasi_aic_native_alias_table *aliases)
{
    uint32_t signature;
    uint16_t version;
    uint32_t count;
    uint32_t i;

    if (aliases == NULL)
        return NTASI_AIC_NATIVE_ERR_ARGUMENT;
    *aliases = (struct ntasi_aic_native_alias_table){0};
    if (tail_length == 0) {
        /*
         * Absent tail: every pre-alias CSRT/firmware combination, and the
         * only shape that must stay byte-for-byte identical to today.
         */
        return NTASI_AIC_NATIVE_OK;
    }
    if (tail == NULL || tail_length < NTASI_AIC_NATIVE_ALIAS_TAIL_HEADER_SIZE)
        return NTASI_AIC_NATIVE_ERR_ALIAS;

    signature = alias_tail_get_u32(tail + 0);
    version = alias_tail_get_u16(tail + 4);
    count = alias_tail_get_u32(tail + 8);
    if (signature != NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE ||
        version != NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION)
        return NTASI_AIC_NATIVE_ERR_ALIAS;
    if (count > NTASI_AIC_NATIVE_ALIAS_MAX_COUNT)
        return NTASI_AIC_NATIVE_ERR_ALIAS;
    if (tail_length != (size_t)NTASI_AIC_NATIVE_ALIAS_TAIL_HEADER_SIZE +
                            (size_t)count * NTASI_AIC_NATIVE_ALIAS_ENTRY_SIZE)
        return NTASI_AIC_NATIVE_ERR_ALIAS;

    for (i = 0; i < count; ++i) {
        const uint8_t *entry = tail +
            NTASI_AIC_NATIVE_ALIAS_TAIL_HEADER_SIZE +
            (size_t)i * NTASI_AIC_NATIVE_ALIAS_ENTRY_SIZE;
        uint32_t published = alias_tail_get_u32(entry + 0);
        uint32_t physical = alias_tail_get_u32(entry + 4);
        uint32_t j;

        /*
         * Neither side may land in Apple's private processor-local sentinel
         * namespace (timers/PMU/Fast-IPI, 0xfffff001 and up): those are
         * never AIC flat IRQs and must never be aliased. Line 0 is
         * similarly never a real published/physical GSIV.
         */
        if (published == 0 || physical == 0 ||
            published >= NTASI_AIC_LINE_TIMER_PHYS ||
            physical >= NTASI_AIC_LINE_TIMER_PHYS)
            return NTASI_AIC_NATIVE_ERR_ALIAS;
        for (j = 0; j < i; ++j) {
            if (aliases->entries[j].published_gsiv == published ||
                aliases->entries[j].physical_irq == physical)
                return NTASI_AIC_NATIVE_ERR_ALIAS;
        }
        aliases->entries[i].published_gsiv = published;
        aliases->entries[i].physical_irq = physical;
    }
    aliases->count = count;
    return NTASI_AIC_NATIVE_OK;
}

uint32_t ntasi_aic_native_translate_published_to_physical(
    const struct ntasi_aic_native_layout *layout, uint32_t published_gsiv)
{
    uint32_t i;

    if (layout == NULL)
        return published_gsiv;
    for (i = 0; i < layout->aliases.count; ++i) {
        if (layout->aliases.entries[i].published_gsiv == published_gsiv)
            return layout->aliases.entries[i].physical_irq;
    }
    return published_gsiv;
}

uint32_t ntasi_aic_native_translate_physical_to_published(
    const struct ntasi_aic_native_layout *layout, uint32_t physical_irq)
{
    uint32_t i;

    if (layout == NULL)
        return physical_irq;
    for (i = 0; i < layout->aliases.count; ++i) {
        if (layout->aliases.entries[i].physical_irq == physical_irq)
            return layout->aliases.entries[i].published_gsiv;
    }
    return physical_irq;
}

bool ntasi_aic_native_active_event_matches_token(
    const struct ntasi_aic_native_layout *layout,
    const struct ntasi_aic_native_active_event *active, uint32_t token)
{
    if (layout == NULL || active == NULL || !active->valid)
        return false;
    return active->raw_event == token ||
           ntasi_aic_native_translate_physical_to_published(
               layout, active->flat_irq) == token;
}
