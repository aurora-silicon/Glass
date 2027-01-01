/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC_NATIVE_H
#define NTASI_AIC_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aic1_csrt.h"
#include "aic2_csrt.h"
#include "aic3_csrt.h"

#define NTASI_AIC_EVENT_TYPE_HW  UINT32_C(1)
#define NTASI_AIC_EVENT_TYPE_IPI UINT32_C(4)
#define NTASI_AIC_IPI_REASON_OTHER UINT32_C(1)
#define NTASI_AIC_IPI_TRANSPORT_CARRIER UINT32_C(0x80000000)

#define NTASI_AIC_FIQ_GUEST_PHYS UINT32_C(2)
#define NTASI_AIC_FIQ_GUEST_VIRT UINT32_C(3)
#define NTASI_AIC_FIQ_CPU_PMU_E  UINT32_C(4)
#define NTASI_AIC_FIQ_CPU_PMU_P  UINT32_C(5)

#define NTASI_AIC_LINE_TIMER_PHYS UINT32_C(0xfffff001)
#define NTASI_AIC_LINE_TIMER_VIRT UINT32_C(0xfffff002)
#define NTASI_AIC_LINE_TIMER_SEC  UINT32_C(0xfffff003)
#define NTASI_AIC_LINE_TIMER_HYP  UINT32_C(0xfffff004)
#define NTASI_AIC_LINE_CPU_PMU_E  UINT32_C(0xfffff005)
#define NTASI_AIC_LINE_CPU_PMU    UINT32_C(0xfffff006)
#define NTASI_AIC_LINE_FAST_IPI   UINT32_C(0xfffff007)

enum ntasi_aic_generation {
    NTASI_AIC_GENERATION_1 = 1,
    NTASI_AIC_GENERATION_2 = 2,
    NTASI_AIC_GENERATION_3 = 3,
};

enum ntasi_aic_native_status {
    NTASI_AIC_NATIVE_OK = 0,
    NTASI_AIC_NATIVE_ERR_ARGUMENT = -1,
    NTASI_AIC_NATIVE_ERR_ABI = -2,
    NTASI_AIC_NATIVE_ERR_RANGE = -3,
    NTASI_AIC_NATIVE_ERR_LAYOUT = -4,
    NTASI_AIC_NATIVE_ERR_ACTIVE = -5,
    NTASI_AIC_NATIVE_ERR_EVENT = -6,
    NTASI_AIC_NATIVE_ERR_UNSUPPORTED = -7,
    NTASI_AIC_NATIVE_ERR_ALIAS = -8,
};

/*
 * Optional CSRT tail carrying published-GSIV <-> physical-AIC-line aliases.
 *
 * Windows' ARM64 PnP interrupt arbiter only accepts GSIVs inside the GIC
 * architectural SPI range (32..1019 on a GICv3-shaped MADT); on T6020 the
 * native AIC IRQ space runs to 1961, so any device whose physical AIC line is
 * >= 1020 cannot be published under its real number. Firmware may instead
 * publish a low, arbiter-legal "published_gsiv" for such a device and record
 * the true "physical_irq" here; the HAL translates between the two in both
 * directions so it always touches the physical line's hardware bank/target
 * registers while Windows only ever sees the published number.
 *
 * The tail is wire-encoded (see NTASI_AIC_NATIVE_ALIAS_TAIL_* below) as:
 *   uint32_t signature;    -- NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE
 *   uint16_t version;      -- NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION
 *   uint16_t reserved0;    -- must be produced as 0
 *   uint32_t alias_count;
 *   uint32_t reserved1;    -- must be produced as 0
 *   { uint32_t published_gsiv; uint32_t physical_irq; } * alias_count
 *
 * An absent tail (tail_length == 0) parses as zero aliases and every
 * translate call below becomes an identity mapping -- byte-for-byte the
 * pre-alias behavior. This is the only backward-compatible shape: firmware
 * that predates this feature never emits the tail at all.
 */
#define NTASI_AIC_NATIVE_ALIAS_MAX_COUNT 64u
#define NTASI_AIC_NATIVE_ALIAS_TAIL_HEADER_SIZE 16u
#define NTASI_AIC_NATIVE_ALIAS_ENTRY_SIZE 8u
#define NTASI_AIC_NATIVE_ALIAS_TAIL_MAX_SIZE                                 \
    (NTASI_AIC_NATIVE_ALIAS_TAIL_HEADER_SIZE +                               \
     NTASI_AIC_NATIVE_ALIAS_MAX_COUNT * NTASI_AIC_NATIVE_ALIAS_ENTRY_SIZE)
#define NTASI_AIC_NATIVE_ALIAS_TAIL_SIGNATURE UINT32_C(0x32494c41) /* "ALI2" */
#define NTASI_AIC_NATIVE_ALIAS_TAIL_VERSION UINT16_C(1)

struct ntasi_aic_native_alias {
    uint32_t published_gsiv;
    uint32_t physical_irq;
};

struct ntasi_aic_native_alias_table {
    struct ntasi_aic_native_alias entries[NTASI_AIC_NATIVE_ALIAS_MAX_COUNT];
    uint32_t count;
};

enum ntasi_aic_native_bank {
    NTASI_AIC_NATIVE_SW_SET,
    NTASI_AIC_NATIVE_SW_CLEAR,
    NTASI_AIC_NATIVE_MASK_SET,
    NTASI_AIC_NATIVE_MASK_CLEAR,
    NTASI_AIC_NATIVE_HW_STATE,
};

struct ntasi_aic_native_firmware {
    enum ntasi_aic_generation generation;
    uint32_t flags;
    uint32_t chip_id;
    uint32_t board_id;
    uint64_t controller_base;
    uint64_t controller_size;
    uint64_t event_base;
    uint64_t event_size;
    uint32_t cap0_offset;
    uint32_t maxnumirq_offset;
    uint32_t nr_irq;
    uint32_t max_irq;
    uint32_t nr_die;
    uint32_t max_die;
    uint32_t main_cpu_count;
};

struct ntasi_aic_native_layout {
    enum ntasi_aic_generation generation;
    uint64_t controller_base;
    uint64_t controller_size;
    uint64_t event_address;
    uint64_t global_config_address;
    uint32_t global_config_enable_mask;
    uint32_t nr_irq;
    uint32_t max_irq;
    uint32_t nr_die;
    uint32_t max_die;
    uint32_t main_cpu_count;
    uint32_t config_offset;
    uint32_t target_cpu_offset;
    uint32_t sw_set_offset;
    uint32_t sw_clear_offset;
    uint32_t mask_set_offset;
    uint32_t mask_clear_offset;
    uint32_t hw_state_offset;
    uint32_t config_stride;
    uint32_t mask_set_stride;
    uint32_t mask_clear_stride;
    uint32_t hw_state_stride;
    bool has_global_config;
    bool has_explicit_target;
    /*
     * Zero-initialized (count == 0) by every from_aicN() path that does not
     * explicitly populate it, so any generation/firmware without an alias
     * tail keeps its historical, untranslated identity behavior.
     */
    struct ntasi_aic_native_alias_table aliases;
};

enum ntasi_aic_native_begin_kind {
    NTASI_AIC_NATIVE_BEGIN_SPURIOUS = 0,
    NTASI_AIC_NATIVE_BEGIN_LINE,
    NTASI_AIC_NATIVE_BEGIN_IPI,
};

struct ntasi_aic_native_active_event {
    uint32_t raw_event;
    uint32_t flat_irq;
    bool valid;
};

struct ntasi_aic_native_begin_result {
    enum ntasi_aic_native_begin_kind kind;
    uint32_t flat_irq;
    uint16_t ipi_reason;
    bool ipi_carrier;
};

struct ntasi_aic_native_eoi_operation {
    bool write_mask_clear;
    uint64_t address;
    uint32_t value;
};

int ntasi_aic_native_from_payload(const void *payload, size_t payload_size,
                                  struct ntasi_aic_native_firmware *firmware,
                                  struct ntasi_aic_native_layout *layout);
int ntasi_aic_native_decode_irq(const struct ntasi_aic_native_layout *layout,
                                uint32_t flat_irq, uint32_t *die,
                                uint32_t *irq);
int ntasi_aic_native_bank_address(const struct ntasi_aic_native_layout *layout,
                                  enum ntasi_aic_native_bank bank,
                                  uint32_t flat_irq, uint64_t *address,
                                  uint32_t *bit);
int ntasi_aic_native_target_address(
    const struct ntasi_aic_native_layout *layout, uint32_t flat_irq,
    uint64_t *address);
int ntasi_aic_native_validate_capabilities(
    const struct ntasi_aic_native_firmware *firmware, uint32_t cap0,
    uint32_t maxnumirq);
uint32_t ntasi_aic_native_enable_value(
    const struct ntasi_aic_native_layout *layout, uint32_t current_config);
int ntasi_aic_native_begin_event(
    const struct ntasi_aic_native_layout *layout, uint32_t raw_event,
    struct ntasi_aic_native_active_event *active,
    struct ntasi_aic_native_begin_result *result);
int ntasi_aic_native_complete_event(
    const struct ntasi_aic_native_layout *layout,
    struct ntasi_aic_native_active_event *active, uint32_t raw_event,
    bool line_enabled, struct ntasi_aic_native_eoi_operation *operation);

/*
 * Fast IPIs do not have an AIC hardware mask/EOI operation, but they still
 * need an active lifetime.  Keeping that lifetime in the same per-CPU active
 * slot as hardware EVENTs is what makes a replayed transport EVENT idempotent:
 * the retry returns the class already accepted by Windows instead of consuming
 * a newer PendingIpiMask bit.  No struct layout extension is needed -- an IPI
 * active record is identified by raw_event's event type and carries its class
 * as NTASI_AIC_LINE_FAST_IPI + class in flat_irq.
 */
int ntasi_aic_native_begin_ipi_event(
    struct ntasi_aic_native_active_event *active, uint32_t raw_event,
    uint32_t ipi_class);
int ntasi_aic_native_active_ipi_class(
    const struct ntasi_aic_native_active_event *active, uint32_t raw_event,
    uint32_t *ipi_class);
int ntasi_aic_native_complete_ipi_event(
    struct ntasi_aic_native_active_event *active, uint32_t raw_event);

/*
 * Decode an optional alias tail (see the format comment above) into
 * *aliases. tail_length == 0 always succeeds with an empty table, matching
 * firmware that predates this feature. A non-zero tail that fails signature,
 * version, count-bound, exact-size, sentinel-range, or duplicate-key
 * validation is rejected with NTASI_AIC_NATIVE_ERR_ALIAS; callers must treat
 * that as a hard failure of the whole CSRT rather than silently degrading,
 * consistent with every other AIC2 CSRT consistency check.
 */
int ntasi_aic_native_parse_alias_tail(
    const uint8_t *tail, size_t tail_length,
    struct ntasi_aic_native_alias_table *aliases);

/*
 * Translate a Windows-published GSIV to the physical AIC line the HAL must
 * actually program, or a physical AIC line back to the GSIV Windows expects
 * to see. Both are identity (return the input unchanged) when no matching
 * alias exists -- including every processor-local sentinel/Fast-IPI line,
 * since ntasi_aic_native_parse_alias_tail() never admits an alias entry in
 * that namespace.
 */
uint32_t ntasi_aic_native_translate_published_to_physical(
    const struct ntasi_aic_native_layout *layout, uint32_t published_gsiv);
uint32_t ntasi_aic_native_translate_physical_to_published(
    const struct ntasi_aic_native_layout *layout, uint32_t physical_irq);

/*
 * Windows returns the published GSIV to EndOfInterrupt, while older AIC HAL
 * code expected the raw EVENT word.  Match either representation against the
 * active record so aliased high lines are never left auto-masked forever.
 */
bool ntasi_aic_native_active_event_matches_token(
    const struct ntasi_aic_native_layout *layout,
    const struct ntasi_aic_native_active_event *active, uint32_t token);

#endif
