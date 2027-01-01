/* SPDX-License-Identifier: MIT */
#ifndef AURORA_COMMON_APPLE_DART_COMMON_H
#define AURORA_COMMON_APPLE_DART_COMMON_H

/*
 * Shared portable Apple DART (IOMMU) core for Aurora Silicon drivers.
 *
 * Pure C11, zero WDK/WDF dependencies. Unifies register layouts, PARAMS1-4
 * decoding, ADT/DTB compatible classification, PTE/TTBR encoding and decoding,
 * TCR enable/bypass bitfields, IOVA level walks, and TLBI invalidation across:
 *   - dart,t8020 (M1 / T8103: 4 KiB or 16 KiB, 36-bit PA, 4 TTBRs, DART1 PTE)
 *   - dart,t6000 (M1 Pro/Max/Ultra: 16 KiB, 42-bit PA, 4 TTBRs, DART2 PTE)
 *   - dart,t8110 v1 (M2/M3: 16 KiB, 3/4-level, TLB_CMD 0x80 = 0x100|sid)
 *   - dart,t8110 v2.2+/v2.4 (M4/M5/N1: TLB_CMD bit-15 0x8100|sid, DIAG_LOCK
 *       0x210, BLOCK_ERROR 0x704, FLUSH_UNLOCK 0x400, EXCEPTION 0x4000+)
 *   - dart,gen3 / dart,t8152 (M6: 42-bit PA, fail-closed unless caller supplies
 *       a Gen3 TLBI/HVC hook — never pokes legacy +0x80 TLB_CMD)
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ==========================================================================
 * Common DART register offsets & PARAMS1-2 fields (T8020 / T6000 / T8110 / Gen3)
 * ========================================================================== */

#define APPLE_DART_REG_PARAMS1                  0x0000u
#define APPLE_DART_PARAMS1_PAGE_SHIFT_MASK      0x0f000000u
#define APPLE_DART_PARAMS1_PAGE_SHIFT_SHIFT     24u
#define APPLE_DART_PARAMS1_CLIENT_PARTITIONS    (UINT32_C(1) << 29)

#define APPLE_DART_REG_PARAMS2                  0x0004u
#define APPLE_DART_PARAMS2_BYPASS_SUPPORT       (UINT32_C(1) << 0)
#define APPLE_DART_PARAMS2_CTC                  (UINT32_C(1) << 4)

#define APPLE_DART_MIN_APERTURE_SIZE            0x4000u
#define APPLE_DART_V2_EXCEPTION_MIN_APERTURE    0x8000u
#define APPLE_DART_MAX_POLL_ATTEMPTS            65536u

/* ==========================================================================
 * T8020 / T6000 register layout (M1 / M1 Pro / M1 Max / M1 Ultra)
 * ========================================================================== */

#define APPLE_DART_T8020_REG_STREAM_COMMAND     0x0020u
#define APPLE_DART_T8020_CMD_BUSY               (UINT32_C(1) << 2)
#define APPLE_DART_T8020_CMD_INVALIDATE         (UINT32_C(1) << 20)

#define APPLE_DART_T8020_REG_STREAM_SELECT      0x0034u

#define APPLE_DART_T8020_REG_ERROR              0x0040u
#define APPLE_DART_T8020_ERROR_FLAG             (UINT32_C(1) << 31)
#define APPLE_DART_T8020_ERROR_STREAM_MASK      0x0f000000u
#define APPLE_DART_T8020_ERROR_STREAM_SHIFT     24u
#define APPLE_DART_T8020_ERROR_CODE_MASK        0x00000fffu

#define APPLE_DART_T8020_REG_ERROR_ADDR_LO      0x0050u
#define APPLE_DART_T8020_REG_ERROR_ADDR_HI      0x0054u

#define APPLE_DART_T8020_REG_CONFIG             0x0060u
#define APPLE_DART_T8020_CONFIG_LOCK            (UINT32_C(1) << 15)

#define APPLE_DART_T8020_REG_REMAP              0x0080u
#define APPLE_DART_T8020_REG_ENABLED_STREAMS    0x00fcu

#define APPLE_DART_T8020_REG_TCR_BASE           0x0100u
#define APPLE_DART_T8020_TCR_STRIDE             4u
#define APPLE_DART_T8020_TCR_TRANSLATE_ENABLE   (UINT32_C(1) << 7)
#define APPLE_DART_T8020_TCR_BYPASS_DART        (UINT32_C(1) << 8)
#define APPLE_DART_T8020_TCR_BYPASS_DAPF        (UINT32_C(1) << 12)
#define APPLE_DART_T8020_TCR_FULL_BYPASS        \
    (APPLE_DART_T8020_TCR_BYPASS_DART | APPLE_DART_T8020_TCR_BYPASS_DAPF)
#define APPLE_DART_T8020_TCR_REMAP_ENABLE       (UINT32_C(1) << 24)

#define APPLE_DART_T8020_REG_TTBR_BASE          0x0200u
#define APPLE_DART_T8020_TTBR_STRIDE            16u
#define APPLE_DART_T8020_TTBR_COUNT             4u
#define APPLE_DART_T8020_TTBR_VALID             (UINT32_C(1) << 31)
#define APPLE_DART_T8020_TTBR_ADDR_MASK         0x7fffffffu
#define APPLE_DART_T8020_TTBR_SHIFT             12u

#define APPLE_DART_T8020_DEFAULT_SIDS           16u
#define APPLE_DART_T8020_MAX_SIDS               32u

/* ==========================================================================
 * T8110 (v1 / v2.2+ / v2.4) & Gen3 register layout
 * ========================================================================== */

#define APPLE_DART_T8110_REG_PARAMS3            0x0008u
#define APPLE_DART_T8110_PARAMS3_PA_WIDTH_MASK  0x3f000000u
#define APPLE_DART_T8110_PARAMS3_PA_WIDTH_SHIFT 24u
#define APPLE_DART_T8110_PARAMS3_VA_WIDTH_MASK  0x003f0000u
#define APPLE_DART_T8110_PARAMS3_VA_WIDTH_SHIFT 16u
#define APPLE_DART_T8110_PARAMS3_VER_MAJ_MASK   0x0000ff00u
#define APPLE_DART_T8110_PARAMS3_VER_MAJ_SHIFT  8u
#define APPLE_DART_T8110_PARAMS3_VER_MIN_MASK   0x000000ffu
#define APPLE_DART_T8110_PARAMS3_VERSION_MASK   0x0000ffffu

#define APPLE_DART_T8110_REG_PARAMS4            0x000cu
#define APPLE_DART_T8110_PARAMS4_CLIENTS_MASK   0x01ff0000u
#define APPLE_DART_T8110_PARAMS4_CLIENTS_SHIFT  16u
#define APPLE_DART_T8110_PARAMS4_SID_COUNT_MASK 0x000001ffu

#define APPLE_DART_T8110_REG_TLB_CMD            0x0080u
#define APPLE_DART_T8110_TLB_BUSY               (UINT32_C(1) << 31)
#define APPLE_DART_T8110_TLB_V2                 (UINT32_C(1) << 15)
#define APPLE_DART_T8110_TLB_RANGE              (UINT32_C(1) << 14)
#define APPLE_DART_T8110_TLB_STT                (UINT32_C(1) << 13)
#define APPLE_DART_T8110_TLB_OP_SHIFT           8u
#define APPLE_DART_T8110_TLB_OP_FLUSH_ALL       0u
#define APPLE_DART_T8110_TLB_OP_FLUSH_SID       1u
#define APPLE_DART_T8110_TLB_OP_FLUSH_UNLOCK    4u
#define APPLE_DART_T8110_TLB_CMD_FLUSH_SID      (APPLE_DART_T8110_TLB_OP_FLUSH_SID << APPLE_DART_T8110_TLB_OP_SHIFT)
#define APPLE_DART_T8110_TLB_CMD_FLUSH_UNLOCK   (APPLE_DART_T8110_TLB_OP_FLUSH_UNLOCK << APPLE_DART_T8110_TLB_OP_SHIFT)
#define APPLE_DART_T8110_TLB_STREAM_MASK        0x000000ffu

#define APPLE_DART_T8110_REG_TLB_START          0x0098u
#define APPLE_DART_T8110_REG_TLB_END            0x00a0u

#define APPLE_DART_T8110_REG_ERROR              0x0100u
#define APPLE_DART_T8110_ERROR_FLAG             (UINT32_C(1) << 31)
#define APPLE_DART_T8110_REG_ERROR_MASK         0x0104u
#define APPLE_DART_T8110_REG_ERROR_ADDR_LO      0x0170u
#define APPLE_DART_T8110_REG_ERROR_ADDR_HI      0x0174u
#define APPLE_DART_T8110_REG_ERROR_STREAMS      0x01c0u

#define APPLE_DART_T8110_REG_PROTECT            0x0200u
#define APPLE_DART_T8110_REG_UNPROTECT          0x0204u
#define APPLE_DART_T8110_REG_PROTECT_LOCK       0x0208u
#define APPLE_DART_T8110_PROTECT_TTBR_TCR       (UINT32_C(1) << 0)

#define APPLE_DART_T8110_REG_DIAG_LOCK          0x0210u
#define APPLE_DART_T8110_DIAG_LOCK_ON_ERR       (UINT32_C(1) << 1)

#define APPLE_DART_T8110_REG_CTC_FLUSH          0x0600u
#define APPLE_DART_T8110_REG_BLOCK_ERROR        0x0704u
#define APPLE_DART_T8110_BLOCK_ERROR_MASK       0x00000777u

#define APPLE_DART_T8110_REG_ENABLE_STREAMS     0x0c00u
#define APPLE_DART_T8110_REG_DISABLE_STREAMS    0x0c20u

#define APPLE_DART_T8110_REG_TCR_BASE           0x1000u
#define APPLE_DART_T8110_TCR_STRIDE             4u
#define APPLE_DART_T8110_TCR_TRANSLATE_ENABLE   (UINT32_C(1) << 0)
#define APPLE_DART_T8110_TCR_BYPASS_DART        (UINT32_C(1) << 1)
#define APPLE_DART_T8110_TCR_BYPASS_DAPF        (UINT32_C(1) << 2)
#define APPLE_DART_T8110_TCR_FULL_BYPASS        \
    (APPLE_DART_T8110_TCR_BYPASS_DART | APPLE_DART_T8110_TCR_BYPASS_DAPF)
#define APPLE_DART_T8110_TCR_FOUR_LEVEL         (UINT32_C(1) << 3)
#define APPLE_DART_T8110_TCR_REMAP_ENABLE       (UINT32_C(1) << 7)
#define APPLE_DART_T8110_TCR_REMAP_MASK         0x00000f00u

#define APPLE_DART_T8110_REG_TTBR_BASE          0x1400u
#define APPLE_DART_T8110_TTBR_STRIDE            4u
#define APPLE_DART_T8110_TTBR_VALID             (UINT32_C(1) << 0)
#define APPLE_DART_T8110_TTBR_ADDR_MASK         0x3ffffffcu
#define APPLE_DART_T8110_TTBR_FIELD_SHIFT       2u
#define APPLE_DART_T8110_TTBR_PA_SHIFT          14u

#define APPLE_DART_T8110_MAX_SIDS               256u
#define APPLE_DART_T8110_MAX_EXCEPTION_WORDS    8u

/* DART v2.2+ / v2.4 extended exception aperture (>= 0x8000) */
#define APPLE_DART_T8110_REG_EXCEPTION_BASE     0x4000u
#define APPLE_DART_T8110_REG_V2_ERROR_MASK      0x4060u
#define APPLE_DART_T8110_REG_V24_ERR_IRQ_ENABLE 0x4200u
#define APPLE_DART_T8110_REG_V24_ERR_IRQ_STATUS 0x4204u
#define APPLE_DART_T8110_REG_V24_ERR_SID_BASE   0x4220u
#define APPLE_DART_T8110_REG_ERR_SID_BASE       0x8000u
#define APPLE_DART_T8110_ERR_SID_STRIDE         0x0040u
#define APPLE_DART_T8110_ERR_SID_STATUS_OFF     0x0000u
#define APPLE_DART_T8110_ERR_SID_ADDR_LO_OFF    0x0008u
#define APPLE_DART_T8110_ERR_SID_ADDR_HI_OFF    0x000cu

#define APPLE_DART_VERSION_V2_2                 0x0202u
#define APPLE_DART_VERSION_V2_3                 0x0203u
#define APPLE_DART_VERSION_V2_4                 0x0204u
#define APPLE_DART_VERSION_GEN3                 0x0300u

/* Gen3 (T8152 / M6) */
#define APPLE_DART_GEN3_REG_ROUTE               0x4604u
#define APPLE_DART_GEN3_TLBI_OP_SID             (UINT64_C(1) << 60)

/* ==========================================================================
 * PTE bitfields
 * ========================================================================== */

#define APPLE_DART_PTE_VALID                    UINT64_C(1)
#define APPLE_DART_PTE_SP_END_FULL              (UINT64_C(0xfff) << 40)

/* DART1 (T8020) leaf PTE flags & 36-bit PA masks */
#define APPLE_DART_T8020_PTE_DISABLE_SP         (UINT64_C(1) << 1)
#define APPLE_DART_T8020_PTE_NO_WRITE           (UINT64_C(1) << 7)
#define APPLE_DART_T8020_PTE_NO_READ            (UINT64_C(1) << 8)
#define APPLE_DART_T8020_PTE_PA_MASK_4K         UINT64_C(0x0000000ffffff000)
#define APPLE_DART_T8020_PTE_PA_MASK_16K        UINT64_C(0x0000000fffffc000)

/* DART2 (T6000 / T8110 / Gen3) leaf PTE flags & 42-bit PA mask (pa >> 4) */
#define APPLE_DART_DART2_PTE_NO_CACHE           (UINT64_C(1) << 1)
#define APPLE_DART_DART2_PTE_NO_WRITE           (UINT64_C(1) << 2)
#define APPLE_DART_DART2_PTE_NO_READ            (UINT64_C(1) << 3)
#define APPLE_DART_DART2_PTE_PA_MASK            UINT64_C(0x0000003ffffffc00)
#define APPLE_DART_DART2_PTE_PA_SHIFT           4u

/* ==========================================================================
 * Types
 * ========================================================================== */

enum apple_dart_gen {
    APPLE_DART_GEN_UNKNOWN  = 0,
    APPLE_DART_GEN_T8020    = 1,
    APPLE_DART_GEN_T6000    = 2,
    APPLE_DART_GEN_T8110    = 3,
    APPLE_DART_GEN_GEN3     = 4,
    APPLE_DART_GEN_CONFLICT = 5,
};

enum apple_dart_status {
    APPLE_DART_OK                =  0,
    APPLE_DART_ERR_ARGUMENT      = -1,
    APPLE_DART_ERR_IO            = -2,
    APPLE_DART_ERR_PARAMS        = -3,
    APPLE_DART_ERR_UNSUPPORTED   = -4,
    APPLE_DART_ERR_ALIGN         = -5,
    APPLE_DART_ERR_RANGE         = -6,
    APPLE_DART_ERR_INVALID       = -7,
    APPLE_DART_ERR_PROTECTED     = -8,
    APPLE_DART_ERR_BUSY          = -9,
    APPLE_DART_ERR_TIMEOUT       = -10,
    APPLE_DART_ERR_FAULT         = -11,
    APPLE_DART_ERR_NOT_PERMITTED = -12,
};

struct apple_dart_hw_info {
    enum apple_dart_gen gen;
    uint32_t params1;
    uint32_t params2;
    uint32_t params3;
    uint32_t params4;
    uint32_t version;
    uint32_t page_shift;
    uint32_t page_size;
    uint32_t bits_per_level;
    uint32_t entries_per_table;
    uint32_t pa_width;
    uint32_t va_width;
    uint32_t sid_count;
    uint32_t ttbr_count;
    uint32_t table_levels; /* 2 = L1->L2, 3 = L0->L1->L2 */
    bool     supports_bypass;
    bool     four_level;
    bool     has_v2_tlbi;
    bool     has_block_error;
    bool     has_v24_irq;
    bool     has_ctc_flush;
};

struct apple_dart_iova_walk {
    uint32_t ttbr_idx;
    uint32_t l0_idx;
    uint32_t l1_idx;
    uint32_t l2_idx;
    uint32_t table_levels; /* 2 or 3 */
};

struct apple_dart_v2_fault_info {
    uint32_t exception_words;
    uint32_t exception_bitmap[APPLE_DART_T8110_MAX_EXCEPTION_WORDS];
    uint32_t sid_status;
    uint64_t sid_fault_addr;
    uint32_t block_error;
    uint32_t diag_lock;
    bool     sid_fault_observed;
    bool     sid_fault_acked;
    bool     unlock_issued;
};

typedef int  (*apple_dart_read32_fn)(void *ctx, uint32_t offset, uint32_t *val);
typedef int  (*apple_dart_write32_fn)(void *ctx, uint32_t offset, uint32_t val);
typedef int  (*apple_dart_barrier_fn)(void *ctx);
typedef void (*apple_dart_delay_us_fn)(void *ctx, uint32_t us);
typedef int  (*apple_dart_gen3_tlbi_fn)(void *ctx, uint32_t sid);

struct apple_dart_io {
    void *ctx;
    apple_dart_read32_fn    read32;
    apple_dart_write32_fn   write32;
    apple_dart_barrier_fn   barrier;
    apple_dart_delay_us_fn  delay_us;  /* optional */
    apple_dart_gen3_tlbi_fn gen3_tlbi; /* optional; Gen3 fails closed if NULL */
};

/* ==========================================================================
 * Inline ADT/DTB compatible string classification
 *
 * Kept inline so lightweight header-only ADT walkers (e.g. AppleDartAdtDiscovery.h)
 * can classify compatible strings identically without requiring extra link inputs.
 * ========================================================================== */

static inline bool
apple_dart_token_eq(const char *token, size_t len, const char *lit)
{
    size_t i = 0u;

    if (token == NULL || lit == NULL)
        return false;
    while (i < len && lit[i] != '\0') {
        if (token[i] != lit[i])
            return false;
        ++i;
    }
    return (i == len && lit[i] == '\0');
}

static inline enum apple_dart_gen
apple_dart_classify_compat_token(const char *token, size_t len)
{
    if (token == NULL || len == 0u)
        return APPLE_DART_GEN_UNKNOWN;

    if (apple_dart_token_eq(token, len, "dart,t8020") ||
        apple_dart_token_eq(token, len, "apple,t8103-dart"))
        return APPLE_DART_GEN_T8020;

    if (apple_dart_token_eq(token, len, "dart,t6000") ||
        apple_dart_token_eq(token, len, "apple,t6000-dart"))
        return APPLE_DART_GEN_T6000;

    if (apple_dart_token_eq(token, len, "dart,t8110") ||
        apple_dart_token_eq(token, len, "apple,t8110-dart") ||
        apple_dart_token_eq(token, len, "apple,t6020-dart") ||
        apple_dart_token_eq(token, len, "apple,t8132-dart"))
        return APPLE_DART_GEN_T8110;

    if (apple_dart_token_eq(token, len, "dart,gen3") ||
        apple_dart_token_eq(token, len, "dart,t8152") ||
        apple_dart_token_eq(token, len, "apple,t8152-dart"))
        return APPLE_DART_GEN_GEN3;

    return APPLE_DART_GEN_UNKNOWN;
}

static inline enum apple_dart_gen
apple_dart_classify_compat_list(const uint8_t *prop, uint32_t prop_size)
{
    enum apple_dart_gen found = APPLE_DART_GEN_UNKNOWN;
    uint32_t pos = 0u;

    if (prop == NULL || prop_size == 0u)
        return APPLE_DART_GEN_UNKNOWN;

    while (pos < prop_size) {
        uint32_t end = pos;
        enum apple_dart_gen tok;

        while (end < prop_size && prop[end] != 0u)
            ++end;
        if (end > pos) {
            tok = apple_dart_classify_compat_token(
                (const char *)(prop + pos), (size_t)(end - pos));
            if (tok != APPLE_DART_GEN_UNKNOWN) {
                if (found == APPLE_DART_GEN_UNKNOWN) {
                    found = tok;
                } else if (found != tok) {
                    return APPLE_DART_GEN_CONFLICT;
                }
            }
        }
        if (end >= prop_size)
            break;
        pos = end + 1u;
    }

    return found;
}

/* ==========================================================================
 * Out-of-line portable C11 API (common/dart/AppleDartCommon.c)
 * ========================================================================== */

const char *apple_dart_gen_name(enum apple_dart_gen gen);

/* Decode PARAMS1-4 given the ADT/DTB generation. Rejects invalid granules,
 * widths, stream counts, all-ones reads, and conflicting/unknown generations.
 * If compat_gen is T8110 but PARAMS3 reports version >= 0x0300, rejects as
 * APPLE_DART_ERR_PARAMS (caller must not drive Gen3 as T8110). */
int apple_dart_decode_params(enum apple_dart_gen compat_gen,
                             uint32_t params1,
                             uint32_t params2,
                             uint32_t params3,
                             uint32_t params4,
                             struct apple_dart_hw_info *out);

/* Read PARAMS1-2 (T8020/T6000) or PARAMS1-4 (T8110/Gen3) via io->read32 and
 * decode them. Never reads past aperture_len. */
int apple_dart_probe_hw(const struct apple_dart_io *io,
                        enum apple_dart_gen compat_gen,
                        uint32_t aperture_len,
                        struct apple_dart_hw_info *out);

/* Register offsets and TCR/TLBI values per generation. */
uint32_t apple_dart_tcr_offset(enum apple_dart_gen gen, uint32_t sid);
uint32_t apple_dart_ttbr_offset(enum apple_dart_gen gen, uint32_t sid,
                                uint32_t ttbr_idx);
uint32_t apple_dart_error_offset(enum apple_dart_gen gen);
uint32_t apple_dart_lock_offset(enum apple_dart_gen gen,
                                uint32_t *lock_bit_out);
uint32_t apple_dart_tcr_translate_bits(const struct apple_dart_hw_info *info);
uint32_t apple_dart_tcr_bypass_bits(const struct apple_dart_hw_info *info);
uint32_t apple_dart_tlb_flush_sid_cmd(const struct apple_dart_hw_info *info,
                                      uint32_t sid);

/* PTE and TTBR encode/decode. Always fail closed on alignment or range errors. */
int apple_dart_encode_leaf_pte(const struct apple_dart_hw_info *info,
                               uint64_t pa,
                               uint64_t extra_flags,
                               uint64_t *pte_out);
int apple_dart_encode_table_pte(const struct apple_dart_hw_info *info,
                                uint64_t table_pa,
                                bool include_sp_end,
                                uint64_t *pte_out);
int apple_dart_decode_pte(const struct apple_dart_hw_info *info,
                          uint64_t pte,
                          uint64_t *pa_out);
int apple_dart_encode_ttbr(const struct apple_dart_hw_info *info,
                           uint64_t root_pa,
                           uint32_t *ttbr_out);
int apple_dart_decode_ttbr(const struct apple_dart_hw_info *info,
                           uint32_t ttbr,
                           uint64_t *root_pa_out);

/* Split an IOVA into table indices for 4 KiB T8020, 16 KiB T8020/T6000,
 * 3-level T8110, or 4-level T8110/Gen3. */
int apple_dart_iova_indices(const struct apple_dart_hw_info *info,
                            uint64_t iova,
                            struct apple_dart_iova_walk *out);

/* Read hardware lock state (CONFIG.LOCK on T8020/T6000, PROTECT.TTBR_TCR on
 * T8110/Gen3). */
int apple_dart_is_locked(const struct apple_dart_hw_info *info,
                         const struct apple_dart_io *io,
                         bool *locked_out);

/* Per-stream enable/disable. Preserves sibling streams on T8020/T6000 via
 * RMW on ENABLED_STREAMS (0xfc), and uses W1S/W1C aliases on T8110. */
int apple_dart_stream_enable(const struct apple_dart_hw_info *info,
                             const struct apple_dart_io *io,
                             uint32_t sid);
int apple_dart_stream_disable(const struct apple_dart_hw_info *info,
                              const struct apple_dart_io *io,
                              uint32_t sid);

/* Bounded TLB invalidation for a single stream.
 * - T8020/T6000: STREAM_SELECT (0x34) + STREAM_COMMAND (0x20), poll BUSY bit 2.
 * - T8110 v1: TLB_CMD (0x80) = 0x100|sid, pre/post poll BUSY bit 31.
 * - T8110 v2.2+/v2.4: TLB_CMD (0x80) = 0x8100|sid (bit 15 V2), pre/post poll.
 * - Gen3: invokes io->gen3_tlbi(io->ctx, sid); fails closed with
 *   APPLE_DART_ERR_UNSUPPORTED if io->gen3_tlbi == NULL (never touches 0x80). */
int apple_dart_tlb_flush_sid(const struct apple_dart_hw_info *info,
                             const struct apple_dart_io *io,
                             uint32_t sid,
                             uint32_t poll_attempts,
                             uint32_t *poll_reads_out);

/* T8110 v2.2+/v2.4 fault-state check, bound-SID W1C ack, v2.3+ block-error
 * check, and conditional DIAG_LOCK (0x210) -> FLUSH_UNLOCK (0x400 on 0x80).
 * Rejects any foreign pending exception bit without writing. */
int apple_dart_v2_clear_fault_and_unlock(const struct apple_dart_hw_info *info,
                                         const struct apple_dart_io *io,
                                         uint32_t sid,
                                         uint32_t aperture_len,
                                         uint32_t poll_attempts,
                                         struct apple_dart_v2_fault_info *out);

/* Write-enforcement predicate for AppleDart client providers: permits ONLY
 * generation-appropriate TLBI, unlock, or bound-SID W1C exception-ack writes,
 * and rejects TCR/TTBR/PROTECT/STREAM_ENABLE/foreign-SID/Gen3 writes. */
bool apple_dart_client_write_is_permitted(const struct apple_dart_hw_info *info,
                                          uint32_t bound_sid,
                                          uint32_t aperture_len,
                                          uint32_t offset,
                                          uint32_t value);

#endif /* AURORA_COMMON_APPLE_DART_COMMON_H */
