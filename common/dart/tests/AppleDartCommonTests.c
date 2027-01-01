/* SPDX-License-Identifier: MIT */
/*
 * Contract & simulated-hardware tests for common/dart/AppleDartCommon.
 *
 * Covers failure modes FM-C1 through FM-C7:
 *  - FM-C1: Compatible classification (T8020, T6000, T8110, Gen3/T8152,
 *           conflict detection, unknown/substring rejection)
 *  - FM-C2: PARAMS1-4 decoding & probing across all generations, Gen3 version
 *           trap (>= 0x0300 rejected as T8110), 0xFFFFFFFF undecoded MMIO
 *  - FM-C3: PTE encode/decode for 4 KiB T8020, 16 KiB T8020, 16 KiB T6000,
 *           16 KiB T8110, 16 KiB Gen3 (range/alignment/flag fidelity)
 *  - FM-C4: TTBR encode/decode & IOVA level walks (4K 2L+4TTBR, 16K 2L+4TTBR,
 *           16K 3-level T8110, 16K 4-level T8110)
 *  - FM-C5: TLBI invalidation (T8020/T6000 0x34/0x20, T8110 v1 0x80=0x100|sid,
 *           T8110 v2.2/v2.4 0x80=0x8100|sid, v2.2/v2.4 EXCEPTION 0x4000 /
 *           BLOCK_ERROR 0x704 / DIAG_LOCK 0x210 / FLUSH_UNLOCK 0x400, Gen3
 *           HVC/aperture hook vs fail-closed NULL hook)
 *  - FM-C6: TCR enable/bypass/4-level bitfields & sibling-preserving stream
 *           enable/disable (RMW 0xfc on T8020/T6000 vs W1S/W1C 0xc00/0xc20)
 *  - FM-C7: apple_dart_client_write_is_permitted strict enforcement matrix
 */

#include "../AppleDartCommon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "common-dart: FAIL: %s\n", what);
        exit(1);
    }
}

/* ==========================================================================
 * Simulated multi-gen DART MMIO device
 * ========================================================================== */

#define SIM_MAX_REGS (0x8400u / 4u)
#define SIM_MAX_EVENTS 64u

struct sim_event {
    uint32_t offset;
    uint32_t value;
    int      is_write;
};

struct sim_dart {
    uint32_t regs[SIM_MAX_REGS];
    uint32_t aperture_len;
    uint32_t busy_polls_left;
    int      busy_forever;
    uint32_t t8020_busy_polls_left;
    int      t8020_busy_forever;
    int      sticky_exception;
    int      fail_read;
    int      fail_write;
    uint32_t barriers;
    uint32_t delays;
    uint32_t gen3_tlbi_calls;
    uint32_t gen3_last_sid;
    int      gen3_tlbi_rc;
    struct sim_event events[SIM_MAX_EVENTS];
    size_t   event_count;
};

static void sim_init(struct sim_dart *s, uint32_t aperture_len)
{
    memset(s, 0, sizeof(*s));
    s->aperture_len = aperture_len;
}

static void sim_record(struct sim_dart *s, uint32_t off, uint32_t val, int wr)
{
    if (s->event_count < SIM_MAX_EVENTS) {
        s->events[s->event_count].offset = off;
        s->events[s->event_count].value = val;
        s->events[s->event_count].is_write = wr;
        s->event_count++;
    }
}

static int sim_read32(void *ctx, uint32_t off, uint32_t *val)
{
    struct sim_dart *s = (struct sim_dart *)ctx;
    uint32_t v;

    if (s->fail_read || (off & 3u) != 0u || off + 4u > s->aperture_len ||
        off / 4u >= SIM_MAX_REGS)
        return -1;

    v = s->regs[off / 4u];
    if (off == APPLE_DART_T8110_REG_TLB_CMD) {
        if (s->busy_forever) {
            v |= APPLE_DART_T8110_TLB_BUSY;
        } else if (s->busy_polls_left > 0u) {
            s->busy_polls_left--;
            v |= APPLE_DART_T8110_TLB_BUSY;
        } else {
            v &= ~APPLE_DART_T8110_TLB_BUSY;
        }
        s->regs[off / 4u] = v;
    } else if (off == APPLE_DART_T8020_REG_STREAM_COMMAND) {
        if (s->t8020_busy_forever) {
            v |= APPLE_DART_T8020_CMD_BUSY;
        } else if (s->t8020_busy_polls_left > 0u) {
            s->t8020_busy_polls_left--;
            v |= APPLE_DART_T8020_CMD_BUSY;
        } else {
            v &= ~APPLE_DART_T8020_CMD_BUSY;
        }
        s->regs[off / 4u] = v;
    }

    sim_record(s, off, v, 0);
    *val = v;
    return 0;
}

static int sim_write32(void *ctx, uint32_t off, uint32_t val)
{
    struct sim_dart *s = (struct sim_dart *)ctx;

    if (s->fail_write || (off & 3u) != 0u || off + 4u > s->aperture_len ||
        off / 4u >= SIM_MAX_REGS)
        return -1;

    sim_record(s, off, val, 1);

    /* W1C exception bitmap words at 0x4000..0x401c */
    if (off >= APPLE_DART_T8110_REG_EXCEPTION_BASE &&
        off < APPLE_DART_T8110_REG_EXCEPTION_BASE +
                  APPLE_DART_T8110_MAX_EXCEPTION_WORDS * 4u) {
        if (!s->sticky_exception)
            s->regs[off / 4u] &= ~val;
        return 0;
    }

    s->regs[off / 4u] = val;
    if (off == APPLE_DART_T8110_REG_TLB_CMD &&
        val == APPLE_DART_T8110_TLB_CMD_FLUSH_UNLOCK) {
        s->regs[APPLE_DART_T8110_REG_DIAG_LOCK / 4u] &=
            ~APPLE_DART_T8110_DIAG_LOCK_ON_ERR;
    }
    return 0;
}

static int sim_barrier(void *ctx)
{
    struct sim_dart *s = (struct sim_dart *)ctx;
    s->barriers++;
    return 0;
}

static void sim_delay_us(void *ctx, uint32_t us)
{
    struct sim_dart *s = (struct sim_dart *)ctx;
    (void)us;
    s->delays++;
}

static int sim_gen3_tlbi(void *ctx, uint32_t sid)
{
    struct sim_dart *s = (struct sim_dart *)ctx;
    s->gen3_tlbi_calls++;
    s->gen3_last_sid = sid;
    return s->gen3_tlbi_rc;
}

static struct apple_dart_io sim_io(struct sim_dart *s, bool with_gen3_hook)
{
    struct apple_dart_io io;
    memset(&io, 0, sizeof(io));
    io.ctx = s;
    io.read32 = sim_read32;
    io.write32 = sim_write32;
    io.barrier = sim_barrier;
    io.delay_us = sim_delay_us;
    io.gen3_tlbi = with_gen3_hook ? sim_gen3_tlbi : NULL;
    return io;
}

/* ==========================================================================
 * FM-C1: Compatible classification
 * ========================================================================== */

static void test_compat_classification(void)
{
    static const uint8_t c_t8020[] = "dart,t8020\0";
    static const uint8_t c_t6000[] = "dart,t6000\0";
    static const uint8_t c_t8110[] = "apple,t6020-dart\0dart,t8110\0";
    static const uint8_t c_gen3[] = "dart,gen3\0";
    static const uint8_t c_t8152[] = "dart,t8152\0";
    static const uint8_t c_conflict[] = "dart,t8110\0dart,gen3\0";
    static const uint8_t c_conflict2[] = "dart,t8020\0dart,t6000\0";
    static const uint8_t c_substr[] = "dart,t8110-experimental\0";
    static const uint8_t c_unknown[] = "iommu-mapper\0";

    check(apple_dart_classify_compat_list(c_t8020, (uint32_t)sizeof(c_t8020)) ==
              APPLE_DART_GEN_T8020,
          "FM-C1: dart,t8020 classified");
    check(apple_dart_classify_compat_list(c_t6000, (uint32_t)sizeof(c_t6000)) ==
              APPLE_DART_GEN_T6000,
          "FM-C1: dart,t6000 classified");
    check(apple_dart_classify_compat_list(c_t8110, (uint32_t)sizeof(c_t8110)) ==
              APPLE_DART_GEN_T8110,
          "FM-C1: multi-token t8110 classified without false conflict");
    check(apple_dart_classify_compat_list(c_gen3, (uint32_t)sizeof(c_gen3)) ==
              APPLE_DART_GEN_GEN3,
          "FM-C1: dart,gen3 is GEN3, NEVER collapsed into T8110");
    check(apple_dart_classify_compat_list(c_t8152, (uint32_t)sizeof(c_t8152)) ==
              APPLE_DART_GEN_GEN3,
          "FM-C1: dart,t8152 classified as GEN3");
    check(apple_dart_classify_compat_list(c_conflict,
                                          (uint32_t)sizeof(c_conflict)) ==
              APPLE_DART_GEN_CONFLICT,
          "FM-C1: t8110+gen3 conflict detected");
    check(apple_dart_classify_compat_list(c_conflict2,
                                          (uint32_t)sizeof(c_conflict2)) ==
              APPLE_DART_GEN_CONFLICT,
          "FM-C1: t8020+t6000 conflict detected");
    check(apple_dart_classify_compat_list(c_substr, (uint32_t)sizeof(c_substr)) ==
              APPLE_DART_GEN_UNKNOWN,
          "FM-C1: substring does not falsely match dart,t8110");
    check(apple_dart_classify_compat_list(c_unknown,
                                          (uint32_t)sizeof(c_unknown)) ==
              APPLE_DART_GEN_UNKNOWN,
          "FM-C1: unrelated compat returns UNKNOWN");
    check(apple_dart_classify_compat_list(NULL, 0u) == APPLE_DART_GEN_UNKNOWN,
          "FM-C1: NULL compat returns UNKNOWN");
    check(strcmp(apple_dart_gen_name(APPLE_DART_GEN_GEN3), "dart,gen3") == 0,
          "FM-C1: gen name string");
}

/* ==========================================================================
 * FM-C2: PARAMS1-4 decode & hardware probe
 * ========================================================================== */

static void test_params_decode_and_probe(void)
{
    struct apple_dart_hw_info info;
    struct sim_dart sim;
    struct apple_dart_io io;

    /* T8020 4 KiB (page_shift=12) */
    check(apple_dart_decode_params(APPLE_DART_GEN_T8020, 12u << 24, 1u,
                                   0xdeadbeefu, 0xdeadbeefu, &info) ==
              APPLE_DART_OK,
          "FM-C2: T8020 4 KiB decodes cleanly ignoring PARAMS3/4");
    check(info.page_shift == 12u && info.page_size == 4096u &&
              info.bits_per_level == 9u && info.entries_per_table == 512u &&
              info.pa_width == 36u && info.va_width == 32u &&
              info.ttbr_count == 4u && info.table_levels == 2u &&
              info.supports_bypass && !info.four_level,
          "FM-C2: T8020 4 KiB geometry exact");

    /* T8020 16 KiB (page_shift=14) */
    check(apple_dart_decode_params(APPLE_DART_GEN_T8020, 14u << 24, 0u, 0u, 0u,
                                   &info) == APPLE_DART_OK,
          "FM-C2: T8020 16 KiB decodes cleanly");
    check(info.page_shift == 14u && info.page_size == 16384u &&
              info.entries_per_table == 2048u && !info.supports_bypass,
          "FM-C2: T8020 16 KiB geometry exact");

    /* T6000 rejects 4 KiB, accepts 16 KiB */
    check(apple_dart_decode_params(APPLE_DART_GEN_T6000, 12u << 24, 1u, 0u, 0u,
                                   &info) == APPLE_DART_ERR_PARAMS,
          "FM-C2: T6000 rejects non-16 KiB granule");
    check(apple_dart_decode_params(APPLE_DART_GEN_T6000, 14u << 24, 1u, 0u, 0u,
                                   &info) == APPLE_DART_OK,
          "FM-C2: T6000 16 KiB decodes cleanly");
    check(info.pa_width == 42u && info.va_width == 32u &&
              info.ttbr_count == 4u && info.supports_bypass,
          "FM-C2: T6000 geometry exact");

    /* T8110 v1 (36-bit 3-level) */
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 14u << 24, 1u,
                                   (42u << 24) | (36u << 16) | 0x0100u, 256u,
                                   &info) == APPLE_DART_OK,
          "FM-C2: T8110 v1 36-bit decodes");
    check(info.version == 0x0100u && !info.four_level && info.table_levels == 2u &&
              !info.has_v2_tlbi && !info.has_block_error && info.sid_count == 256u,
          "FM-C2: T8110 v1 flags exact");

    /* T8110 v2.4 (physical N1 census: PARAMS3=0x2a2a0204, PARAMS4=0x11013) */
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 14u << 24, 0x11u,
                                   0x2a2a0204u, 0x00011013u, &info) ==
              APPLE_DART_OK,
          "FM-C2: T8110 v2.4 physical census decodes");
    check(info.version == 0x0204u && info.four_level && info.table_levels == 3u &&
              info.pa_width == 42u && info.va_width == 42u &&
              info.sid_count == 19u && info.has_v2_tlbi &&
              info.has_block_error && info.has_v24_irq && info.has_ctc_flush,
          "FM-C2: T8110 v2.4 flags exact");

    /* T8110 compat with Gen3 hardware PARAMS3 (>= 0x0300) MUST fail closed! */
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 14u << 24, 1u,
                                   (42u << 24) | (42u << 16) | 0x0300u, 64u,
                                   &info) == APPLE_DART_ERR_PARAMS,
          "FM-C2: Gen3 version 0x0300 rejected when probed as T8110");

    /* Gen3 compat with 0x0300 decodes cleanly as GEN3 */
    check(apple_dart_decode_params(APPLE_DART_GEN_GEN3, 14u << 24, 0u,
                                   (42u << 24) | (36u << 16) | 0x0300u, 64u,
                                   &info) == APPLE_DART_OK,
          "FM-C2: Gen3 0x0300 decodes cleanly");
    check(info.gen == APPLE_DART_GEN_GEN3 && !info.has_v2_tlbi &&
              info.sid_count == 64u,
          "FM-C2: Gen3 flags exact");

    /* All-ones undecoded MMIO rejected */
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 0xffffffffu,
                                   0xffffffffu, 0xffffffffu, 0xffffffffu,
                                   &info) == APPLE_DART_ERR_PARAMS,
          "FM-C2: 0xFFFFFFFF undecoded MMIO rejected");

    /* Probe via MMIO never reads PARAMS3/4 on T8020 */
    sim_init(&sim, APPLE_DART_MIN_APERTURE_SIZE);
    sim.regs[APPLE_DART_REG_PARAMS1 / 4u] = 12u << 24;
    sim.regs[APPLE_DART_REG_PARAMS2 / 4u] = 1u;
    io = sim_io(&sim, false);
    check(apple_dart_probe_hw(&io, APPLE_DART_GEN_T8020, sim.aperture_len,
                              &info) == APPLE_DART_OK,
          "FM-C2: MMIO probe succeeds for T8020");
    check(sim.event_count == 2u, "FM-C2: T8020 probe reads only PARAMS1 and PARAMS2");
}

/* ==========================================================================
 * FM-C3 & FM-C4: PTE, TTBR, and IOVA walk across all generations
 * ========================================================================== */

static void test_pte_ttbr_and_iova(void)
{
    struct apple_dart_hw_info t8020_4k, t8020_16k, t6000, t8110_3l, t8110_4l, gen3;
    struct apple_dart_iova_walk walk;
    uint64_t pte = 0, decoded = 0;
    uint32_t ttbr = 0;

    check(apple_dart_decode_params(APPLE_DART_GEN_T8020, 12u << 24, 1u, 0u, 0u,
                                   &t8020_4k) == APPLE_DART_OK, "setup t8020 4k");
    check(apple_dart_decode_params(APPLE_DART_GEN_T8020, 14u << 24, 1u, 0u, 0u,
                                   &t8020_16k) == APPLE_DART_OK, "setup t8020 16k");
    check(apple_dart_decode_params(APPLE_DART_GEN_T6000, 14u << 24, 1u, 0u, 0u,
                                   &t6000) == APPLE_DART_OK, "setup t6000");
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 14u << 24, 1u,
                                   (42u << 24) | (36u << 16) | 0x0100u, 256u,
                                   &t8110_3l) == APPLE_DART_OK, "setup t8110 3l");
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 14u << 24, 1u,
                                   (42u << 24) | (42u << 16) | 0x0204u, 256u,
                                   &t8110_4l) == APPLE_DART_OK, "setup t8110 4l");
    check(apple_dart_decode_params(APPLE_DART_GEN_GEN3, 14u << 24, 0u,
                                   (42u << 24) | (42u << 16) | 0x0300u, 64u,
                                   &gen3) == APPLE_DART_OK, "setup gen3");

    /* FM-C3: T8020 4 KiB preserves bits [13:12] and sets DISABLE_SP + SP_END */
    check(apple_dart_encode_leaf_pte(&t8020_4k, UINT64_C(0x812345000), 0u,
                                     &pte) == APPLE_DART_OK,
          "FM-C3: T8020 4 KiB PA 0x812345000 encodes");
    check(pte == (UINT64_C(0x812345000) | APPLE_DART_PTE_SP_END_FULL |
                  APPLE_DART_T8020_PTE_DISABLE_SP | APPLE_DART_PTE_VALID),
          "FM-C3: T8020 4 KiB PTE exact bits");
    check(apple_dart_decode_pte(&t8020_4k, pte, &decoded) == APPLE_DART_OK &&
              decoded == UINT64_C(0x812345000),
          "FM-C3: T8020 4 KiB roundtrip preserves bits [13:12]");
    check(apple_dart_encode_leaf_pte(&t8020_4k, UINT64_C(0x812345800), 0u,
                                     &pte) == APPLE_DART_ERR_ALIGN,
          "FM-C3: T8020 4 KiB rejects 2 KiB alignment");
    check(apple_dart_encode_leaf_pte(&t8020_4k, UINT64_C(1) << 36, 0u, &pte) ==
              APPLE_DART_ERR_RANGE,
          "FM-C3: T8020 rejects >= 36-bit PA");

    /* FM-C3: T8020 16 KiB rejects 4 KiB alignment */
    check(apple_dart_encode_leaf_pte(&t8020_16k, UINT64_C(0x812345000), 0u,
                                     &pte) == APPLE_DART_ERR_ALIGN,
          "FM-C3: T8020 16 KiB rejects 4 KiB PA");
    check(apple_dart_encode_leaf_pte(&t8020_16k, UINT64_C(0x812344000), 0u,
                                     &pte) == APPLE_DART_OK &&
              apple_dart_decode_pte(&t8020_16k, pte, &decoded) == APPLE_DART_OK &&
              decoded == UINT64_C(0x812344000),
          "FM-C3: T8020 16 KiB roundtrip");

    /* FM-C3: T6000 & T8110 & Gen3 42-bit DART2 PTE (pa >> 4), NO DISABLE_SP bit 1 */
    check(apple_dart_encode_leaf_pte(&t6000, UINT64_C(0x103ffff0000), 0u,
                                     &pte) == APPLE_DART_OK,
          "FM-C3: T6000 42-bit PA encodes");
    check((pte & APPLE_DART_DART2_PTE_NO_CACHE) == 0u,
          "FM-C3: T6000 leaf PTE does NOT set bit 1");
    check(pte == ((UINT64_C(0x103ffff0000) >> 4) | APPLE_DART_PTE_SP_END_FULL |
                  APPLE_DART_PTE_VALID),
          "FM-C3: T6000 leaf PTE exact value");
    check(apple_dart_decode_pte(&t6000, pte, &decoded) == APPLE_DART_OK &&
              decoded == UINT64_C(0x103ffff0000),
          "FM-C3: T6000 roundtrip");
    check(apple_dart_encode_leaf_pte(&t8110_4l, UINT64_C(0x3fffffc0000), 0u,
                                     &pte) == APPLE_DART_OK &&
              apple_dart_decode_pte(&t8110_4l, pte, &decoded) == APPLE_DART_OK &&
              decoded == UINT64_C(0x3fffffc0000),
          "FM-C3: T8110 max 42-bit PA roundtrip");
    check(apple_dart_encode_leaf_pte(&gen3, UINT64_C(1) << 42, 0u, &pte) ==
              APPLE_DART_ERR_RANGE,
          "FM-C3: Gen3 rejects >= 42-bit PA");
    check(apple_dart_decode_pte(&t8110_4l, 0u, &decoded) ==
              APPLE_DART_ERR_INVALID,
          "FM-C3: invalid PTE rejected on decode");

    /* Table PTE omits SP_END when include_sp_end==false, sets it when true */
    check(apple_dart_encode_table_pte(&t8110_4l, UINT64_C(0x103ffff4000), false,
                                      &pte) == APPLE_DART_OK &&
              (pte & APPLE_DART_PTE_SP_END_FULL) == 0u &&
              (pte & APPLE_DART_PTE_VALID) != 0u,
          "FM-C3: table PTE without SP_END");

    /* FM-C4: TTBR encode/decode */
    check(apple_dart_encode_ttbr(&t8020_4k, UINT64_C(0x812345000), &ttbr) ==
              APPLE_DART_OK &&
              ttbr == (APPLE_DART_T8020_TTBR_VALID | 0x00812345u) &&
              apple_dart_decode_ttbr(&t8020_4k, ttbr, &decoded) == APPLE_DART_OK &&
              decoded == UINT64_C(0x812345000),
          "FM-C4: T8020 4 KiB TTBR roundtrip");
    check(apple_dart_encode_ttbr(&t6000, UINT64_C(0x103ffff0000), &ttbr) ==
              APPLE_DART_OK &&
              apple_dart_decode_ttbr(&t6000, ttbr, &decoded) == APPLE_DART_OK &&
              decoded == UINT64_C(0x103ffff0000),
          "FM-C4: T6000 42-bit TTBR roundtrip");
    check(apple_dart_encode_ttbr(&t8110_3l, UINT64_C(0x123440000), &ttbr) ==
              APPLE_DART_OK &&
              ttbr == 0x00123441u &&
              apple_dart_decode_ttbr(&t8110_3l, ttbr, &decoded) == APPLE_DART_OK &&
              decoded == UINT64_C(0x123440000),
          "FM-C4: T8110 TTBR exact encoding and decode");
    check(apple_dart_decode_ttbr(&t8110_3l, 0u, &decoded) ==
              APPLE_DART_ERR_INVALID,
          "FM-C4: invalid TTBR rejected");

    /* FM-C4: IOVA walks */
    /* 4 KiB T8020: 0xC0201000 => ttbr=3 (bits[31:30]), l1=1 (bits[29:21]), l2=1 (bits[20:12]) */
    check(apple_dart_iova_indices(&t8020_4k, UINT64_C(0xc0201000), &walk) ==
              APPLE_DART_OK &&
              walk.table_levels == 2u && walk.ttbr_idx == 3u &&
              walk.l1_idx == 1u && walk.l2_idx == 1u,
          "FM-C4: T8020 4 KiB IOVA walk exact");
    check(apple_dart_iova_indices(&t8020_4k, UINT64_C(1) << 32, &walk) ==
              APPLE_DART_ERR_RANGE,
          "FM-C4: T8020 rejects >= 32-bit IOVA");

    /* 16 KiB T8110 3-level: 0x20004000 => l1=16, l2=1 */
    check(apple_dart_iova_indices(&t8110_3l, UINT64_C(0x20004000), &walk) ==
              APPLE_DART_OK &&
              walk.table_levels == 2u && walk.ttbr_idx == 0u &&
              walk.l1_idx == 16u && walk.l2_idx == 1u,
          "FM-C4: T8110 3-level IOVA walk exact");

    /* 16 KiB T8110 4-level: (5ULL<<36)|(17ULL<<25)|(3ULL<<14) */
    check(apple_dart_iova_indices(&t8110_4l,
                                  (UINT64_C(5) << 36) | (UINT64_C(17) << 25) |
                                      (UINT64_C(3) << 14),
                                  &walk) == APPLE_DART_OK &&
              walk.table_levels == 3u && walk.l0_idx == 5u &&
              walk.l1_idx == 17u && walk.l2_idx == 3u,
          "FM-C4: T8110 4-level IOVA walk exact");
}

/* ==========================================================================
 * FM-C5 & FM-C6: TLBI, v2.2/v2.4 fault unlock, Gen3 hook, TCR/stream ops
 * ========================================================================== */

static void test_tlbi_v2_unlock_and_streams(void)
{
    struct apple_dart_hw_info t6000, t8110_v1, t8110_v24, gen3;
    struct sim_dart sim;
    struct apple_dart_io io;
    struct apple_dart_v2_fault_info fault;
    uint32_t polls = 0u;

    check(apple_dart_decode_params(APPLE_DART_GEN_T6000, 14u << 24, 1u, 0u, 0u,
                                   &t6000) == APPLE_DART_OK, "t6000");
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 14u << 24, 1u,
                                   (42u << 24) | (36u << 16) | 0x0100u, 256u,
                                   &t8110_v1) == APPLE_DART_OK, "t8110 v1");
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 14u << 24, 1u,
                                   0x2a2a0204u, 19u, &t8110_v24) ==
              APPLE_DART_OK, "t8110 v2.4");
    check(apple_dart_decode_params(APPLE_DART_GEN_GEN3, 14u << 24, 0u,
                                   (42u << 24) | (42u << 16) | 0x0300u, 64u,
                                   &gen3) == APPLE_DART_OK, "gen3");

    /* FM-C6: TCR bitfields differ per generation */
    check(apple_dart_tcr_translate_bits(&t6000) == 0x80u &&
              apple_dart_tcr_bypass_bits(&t6000) == 0x1100u,
          "FM-C6: T6000 TCR translate=0x80 bypass=0x1100");
    check(apple_dart_tcr_translate_bits(&t8110_v1) == 0x01u &&
              apple_dart_tcr_bypass_bits(&t8110_v1) == 0x06u,
          "FM-C6: T8110 3-level TCR translate=0x01 bypass=0x06");
    check(apple_dart_tcr_translate_bits(&t8110_v24) == 0x09u,
          "FM-C6: T8110 4-level TCR translate=0x09");

    /* FM-C6: T6000 stream enable/disable preserves sibling streams (e.g. SID 2) */
    sim_init(&sim, APPLE_DART_MIN_APERTURE_SIZE);
    sim.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] = (1u << 2);
    io = sim_io(&sim, false);
    check(apple_dart_stream_enable(&t6000, &io, 0u) == APPLE_DART_OK &&
              sim.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] ==
                  ((1u << 2) | (1u << 0)),
          "FM-C6: T6000 stream_enable preserves SID 2");
    check(apple_dart_stream_disable(&t6000, &io, 0u) == APPLE_DART_OK &&
              sim.regs[APPLE_DART_T8020_REG_ENABLED_STREAMS / 4u] == (1u << 2),
          "FM-C6: T6000 stream_disable preserves SID 2");

    /* FM-C5: T6000 TLBI writes 0x34 and 0x20 and polls BUSY bit 2 */
    sim_init(&sim, APPLE_DART_MIN_APERTURE_SIZE);
    sim.t8020_busy_polls_left = 2u;
    io = sim_io(&sim, false);
    check(apple_dart_tlb_flush_sid(&t6000, &io, 1u, 16u, &polls) ==
              APPLE_DART_OK,
          "FM-C5: T6000 TLBI succeeds");
    check(sim.regs[APPLE_DART_T8020_REG_STREAM_SELECT / 4u] == (1u << 1) &&
              sim.regs[APPLE_DART_T8020_REG_STREAM_COMMAND / 4u] ==
                  APPLE_DART_T8020_CMD_INVALIDATE &&
              polls >= 3u,
          "FM-C5: T6000 TLBI wrote STREAM_SELECT/CMD and polled BUSY");

    /* FM-C5: T8110 v1 TLBI writes 0x0101 to 0x80 (NO bit 15) */
    sim_init(&sim, APPLE_DART_MIN_APERTURE_SIZE);
    sim.busy_polls_left = 1u;
    io = sim_io(&sim, false);
    check(apple_dart_tlb_flush_sid(&t8110_v1, &io, 1u, 16u, &polls) ==
              APPLE_DART_OK &&
              sim.regs[APPLE_DART_T8110_REG_TLB_CMD / 4u] == 0x0101u,
          "FM-C5: T8110 v1 emits 0x0101 on 0x80");

    /* FM-C5: T8110 v2.4 TLBI sets bit 15 (0x8101) */
    sim_init(&sim, 0x8400u);
    io = sim_io(&sim, false);
    check(apple_dart_tlb_flush_sid(&t8110_v24, &io, 1u, 16u, &polls) ==
              APPLE_DART_OK &&
              sim.regs[APPLE_DART_T8110_REG_TLB_CMD / 4u] == 0x8101u,
          "FM-C5: T8110 v2.4 emits 0x8101 (bit 15 V2) on 0x80");

    /* FM-C5: T8110 v2.4 fault ack + DIAG_LOCK -> FLUSH_UNLOCK (0x400, NO bit 15!) */
    sim_init(&sim, 0x8400u);
    sim.regs[APPLE_DART_T8110_REG_EXCEPTION_BASE / 4u] = (1u << 1);
    sim.regs[(APPLE_DART_T8110_REG_ERR_SID_BASE + 0x40u) / 4u] = 0x105u;
    sim.regs[(APPLE_DART_T8110_REG_ERR_SID_BASE + 0x48u) / 4u] = 0x20004000u;
    sim.regs[(APPLE_DART_T8110_REG_ERR_SID_BASE + 0x4cu) / 4u] = 0x0u;
    sim.regs[APPLE_DART_T8110_REG_DIAG_LOCK / 4u] =
        APPLE_DART_T8110_DIAG_LOCK_ON_ERR;
    io = sim_io(&sim, false);
    check(apple_dart_v2_clear_fault_and_unlock(&t8110_v24, &io, 1u,
                                               sim.aperture_len, 16u, &fault) ==
              APPLE_DART_OK,
          "FM-C5: v2.4 bound-SID fault ack + FLUSH_UNLOCK succeeds");
    check(fault.sid_fault_observed && fault.sid_fault_acked &&
              fault.unlock_issued && fault.sid_fault_addr == 0x20004000u &&
              sim.regs[APPLE_DART_T8110_REG_TLB_CMD / 4u] == 0x0400u &&
              sim.regs[APPLE_DART_T8110_REG_EXCEPTION_BASE / 4u] == 0u,
          "FM-C5: v2.4 W1C acked SID 1 and issued 0x400 unlock without bit 15");

    /* FM-C5: NULL out works cleanly without redundant exception reads */
    sim_init(&sim, 0x8400u);
    sim.regs[APPLE_DART_T8110_REG_EXCEPTION_BASE / 4u] = (1u << 1);
    sim.regs[APPLE_DART_T8110_REG_DIAG_LOCK / 4u] =
        APPLE_DART_T8110_DIAG_LOCK_ON_ERR;
    io = sim_io(&sim, false);
    check(apple_dart_v2_clear_fault_and_unlock(&t8110_v24, &io, 1u,
                                               sim.aperture_len, 16u, NULL) ==
              APPLE_DART_OK,
          "FM-C5: v2.4 clear_fault_and_unlock succeeds with out==NULL");
    check(sim.regs[APPLE_DART_T8110_REG_EXCEPTION_BASE / 4u] == 0u &&
              sim.regs[APPLE_DART_T8110_REG_TLB_CMD / 4u] ==
                  APPLE_DART_T8110_TLB_CMD_FLUSH_UNLOCK,
          "FM-C5: out==NULL still acks bound SID and issues FLUSH_UNLOCK");

    /* FM-C5: Foreign exception bit MUST fail closed with ZERO writes! */
    sim_init(&sim, 0x8400u);
    sim.regs[APPLE_DART_T8110_REG_EXCEPTION_BASE / 4u] = (1u << 2); /* foreign SID 2 */
    io = sim_io(&sim, false);
    check(apple_dart_v2_clear_fault_and_unlock(&t8110_v24, &io, 1u,
                                               sim.aperture_len, 16u, &fault) ==
              APPLE_DART_ERR_FAULT,
          "FM-C5: foreign exception bit rejected");
    {
        size_t i;
        for (i = 0u; i < sim.event_count; ++i)
            check(!sim.events[i].is_write,
                  "FM-C5: foreign exception rejection performs zero writes");
    }

    /* FM-C5: v2.3+ BLOCK_ERROR nonzero fails closed before unlock */
    sim_init(&sim, 0x8400u);
    sim.regs[APPLE_DART_T8110_REG_BLOCK_ERROR / 4u] = 0x10u;
    sim.regs[APPLE_DART_T8110_REG_DIAG_LOCK / 4u] =
        APPLE_DART_T8110_DIAG_LOCK_ON_ERR;
    io = sim_io(&sim, false);
    check(apple_dart_v2_clear_fault_and_unlock(&t8110_v24, &io, 1u,
                                               sim.aperture_len, 16u, &fault) ==
              APPLE_DART_ERR_FAULT &&
              !fault.unlock_issued,
          "FM-C5: v2.3+ block error refuses unlock");

    /* FM-C5: Gen3 without TLBI hook MUST fail closed without writing +0x80 */
    sim_init(&sim, 0x8000u);
    io = sim_io(&sim, false);
    check(apple_dart_tlb_flush_sid(&gen3, &io, 1u, 16u, &polls) ==
              APPLE_DART_ERR_UNSUPPORTED,
          "FM-C5: Gen3 without TLBI hook fails closed");
    check(sim.event_count == 0u,
          "FM-C5: Gen3 without TLBI hook touches zero legacy registers");

    /* FM-C5: Gen3 with TLBI/HVC hook calls hook after barrier */
    sim_init(&sim, 0x8000u);
    io = sim_io(&sim, true);
    check(apple_dart_tlb_flush_sid(&gen3, &io, 5u, 16u, &polls) ==
              APPLE_DART_OK &&
              sim.gen3_tlbi_calls == 1u && sim.gen3_last_sid == 5u &&
              sim.barriers == 1u && sim.event_count == 0u,
          "FM-C5: Gen3 dispatches through HVC/TLBI hook without legacy MMIO");
}

/* ==========================================================================
 * FM-C7: Client write permission predicate across all generations
 * ========================================================================== */

static void test_client_write_permissions(void)
{
    struct apple_dart_hw_info t8020, t6000, t8110_v1, t8110_v24, gen3;

    check(apple_dart_decode_params(APPLE_DART_GEN_T8020, 14u << 24, 1u, 0u, 0u,
                                   &t8020) == APPLE_DART_OK, "t8020");
    check(apple_dart_decode_params(APPLE_DART_GEN_T6000, 14u << 24, 1u, 0u, 0u,
                                   &t6000) == APPLE_DART_OK, "t6000");
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 14u << 24, 1u,
                                   (42u << 24) | (36u << 16) | 0x0100u, 256u,
                                   &t8110_v1) == APPLE_DART_OK, "t8110 v1");
    check(apple_dart_decode_params(APPLE_DART_GEN_T8110, 14u << 24, 1u,
                                   0x2a2a0204u, 64u, &t8110_v24) ==
              APPLE_DART_OK, "t8110 v2.4");
    check(apple_dart_decode_params(APPLE_DART_GEN_GEN3, 14u << 24, 0u,
                                   (42u << 24) | (42u << 16) | 0x0300u, 64u,
                                   &gen3) == APPLE_DART_OK, "gen3");

    /* T8020/T6000: permits 0x34 (1<<sid) & 0x20 (INVALIDATE) ONLY */
    check(apple_dart_client_write_is_permitted(&t8020, 1u, 0x4000u, 0x34u, 2u),
          "FM-C7: T8020 permits STREAM_SELECT for bound SID 1");
    check(apple_dart_client_write_is_permitted(&t6000, 1u, 0x4000u, 0x20u,
                                               APPLE_DART_T8020_CMD_INVALIDATE),
          "FM-C7: T6000 permits STREAM_COMMAND INVALIDATE");
    check(!apple_dart_client_write_is_permitted(&t8020, 1u, 0x4000u, 0x34u, 1u),
          "FM-C7: T8020 rejects STREAM_SELECT for foreign SID 0");
    check(!apple_dart_client_write_is_permitted(&t8020, 1u, 0x4000u, 0x80u, 0x101u),
          "FM-C7: T8020 rejects T8110 0x80 write");
    check(!apple_dart_client_write_is_permitted(&t6000, 1u, 0x4000u, 0x104u, 0x80u),
          "FM-C7: T6000 rejects TCR write");

    /* T8110 v1: permits 0x80 == 0x100|sid ONLY */
    check(apple_dart_client_write_is_permitted(&t8110_v1, 1u, 0x4000u, 0x80u,
                                               0x101u),
          "FM-C7: T8110 v1 permits 0x80=0x101 for SID 1");
    check(apple_dart_client_write_is_permitted(&t8110_v1, 3u, 0x4000u, 0x80u,
                                               0x103u),
          "FM-C7: T8110 v1 permits 0x80=0x103 for bound SID 3");
    check(!apple_dart_client_write_is_permitted(&t8110_v1, 1u, 0x4000u, 0x80u,
                                                0x102u),
          "FM-C7: T8110 v1 rejects foreign SID 2");
    check(!apple_dart_client_write_is_permitted(&t8110_v1, 1u, 0x4000u, 0x80u,
                                                0x8101u),
          "FM-C7: T8110 v1 rejects v2 bit-15 flush");
    check(!apple_dart_client_write_is_permitted(&t8110_v1, 1u, 0x4000u, 0x80u,
                                                0x400u),
          "FM-C7: T8110 v1 rejects v2 FLUSH_UNLOCK");

    /* T8110 v2.4: permits 0x80=0x8100|sid, 0x80=0x400, 0x4000 W1C bound SID */
    check(apple_dart_client_write_is_permitted(&t8110_v24, 1u, 0x8000u, 0x80u,
                                               0x8101u),
          "FM-C7: T8110 v2.4 permits 0x80=0x8101 (bit-15) for SID 1");
    check(apple_dart_client_write_is_permitted(&t8110_v24, 1u, 0x8000u, 0x80u,
                                               0x400u),
          "FM-C7: T8110 v2.4 permits 0x80=0x400 (FLUSH_UNLOCK)");
    check(!apple_dart_client_write_is_permitted(&t8110_v24, 1u, 0x8000u, 0x210u,
                                                0u),
          "FM-C7: T8110 v2.4 rejects direct DIAG_LOCK=0 write (unlock uses 0x400 on 0x80)");
    check(!apple_dart_client_write_is_permitted(&t8110_v24, 1u, 0x8000u, 0x210u,
                                                2u),
          "FM-C7: T8110 v2.4 rejects setting DIAG_LOCK bits");
    check(apple_dart_client_write_is_permitted(&t8110_v24, 1u, 0x8000u, 0x4000u,
                                               2u),
          "FM-C7: T8110 v2.4 permits W1C exception ack for bound SID 1");
    check(!apple_dart_client_write_is_permitted(&t8110_v24, 1u, 0x4000u,
                                                0x4000u, 2u),
          "FM-C7: T8110 v2.4 rejects 0x4000 write past 0x4000 aperture");
    check(!apple_dart_client_write_is_permitted(&t8110_v24, 1u, 0x8000u,
                                                0x4000u, 1u),
          "FM-C7: T8110 v2.4 rejects W1C exception ack for foreign SID 0");
    check(!apple_dart_client_write_is_permitted(&t8110_v24, 1u, 0x8000u, 0x80u,
                                                0x101u),
          "FM-C7: T8110 v2.4 rejects v1 flush without bit 15");
    check(!apple_dart_client_write_is_permitted(&t8110_v24, 1u, 0x8000u,
                                                0x1004u, 1u),
          "FM-C7: T8110 v2.4 rejects TCR write");

    /* Gen3: NEVER permits legacy MMIO writes */
    check(!apple_dart_client_write_is_permitted(&gen3, 1u, 0x8000u, 0x80u,
                                                0x8101u),
          "FM-C7: Gen3 rejects legacy 0x80 write");
    check(!apple_dart_client_write_is_permitted(&gen3, 1u, 0x8000u, 0x80u,
                                                0x101u),
          "FM-C7: Gen3 rejects v1 0x80 write");
}

int main(void)
{
    test_compat_classification();
    test_params_decode_and_probe();
    test_pte_ttbr_and_iova();
    test_tlbi_v2_unlock_and_streams();
    test_client_write_permissions();
    printf("common-dart: multi-gen DART core contract passed\n");
    return 0;
}
