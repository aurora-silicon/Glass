/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleMcaCaptureCore.
 *
 * These tests exist to pin three things that are silent when wrong:
 *
 *   1. the sense stream is on cluster 0 UNIT A (ADMAC 1), not unit B.  Asahi
 *      compiles mca.c with USE_RXB_FOR_CAPTURE and would use unit B; the live
 *      ADT's own dma-channels records say A for cluster 0 and B for cluster 2,
 *      and using the wrong SERDES unit yields a stream of zeros with no error;
 *   2. every capture descriptor names an odd (DEV_TO_MEM) ADMAC channel, so no
 *      plan built here can drive the six amplifiers;
 *   3. the amplifier I/V sense slot map and the twelve-channel sense stream
 *      describe the same wiring, which is what makes it safe for the thermal
 *      model to index the interleaved frame by speakersafetyd's channel
 *      numbers.
 */

#include <stdio.h>
#include <string.h>

#include "../AppleMcaCaptureCore.h"
#include "../AppleTas2764Core.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                    \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            failures++;                                                                   \
        }                                                                                 \
    } while (0)

static const struct ntasi_mca_capture_write *find_offset(
    const struct ntasi_mca_capture_write *plan, size_t count, uint32_t offset)
{
    size_t i;

    for (i = 0; i < count; i++) {
        if (plan[i].offset == offset) {
            return &plan[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ topology -- */

static void test_the_two_streams_are_the_adt_streams(void)
{
    const struct ntasi_mca_capture_desc *sense =
        &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    const struct ntasi_mca_capture_desc *mic =
        &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_MIC];

    /* mca0a/audio-speaker: 12 RX channels, mask 0xfff, 16-bit, ADMAC 1. */
    check(sense->cluster == 0u);
    check(sense->unit_b == false);
    check(sense->admac_channel == 1u);
    check(sense->channels == 12u);
    check(sense->slot_mask == 0xFFFu);
    check(sense->sample_bits == 16u);
    check(sense->bclk_ratio == 256u);
    check(sense->internal_bclk_loopback);

    /* mca2b/audio-codec-input: 1 RX channel, mask 0x1, 32-bit, ADMAC 11. */
    check(mic->cluster == 2u);
    check(mic->unit_b == true);
    check(mic->admac_channel == 11u);
    check(mic->channels == 1u);
    check(mic->slot_mask == 0x1u);
    check(mic->sample_bits == 32u);
    check(mic->bclk_ratio == 64u);

    /* The unit choice decides the SERDES offset, and getting it wrong is
     * silent: RXA is 0x200 and RXB is 0x400. */
    check(ntasi_mca_capture_serdes_offset(sense) == NTASI_MCA_CLUSTER_RXA_OFF);
    check(ntasi_mca_capture_serdes_offset(mic) == NTASI_MCA_CLUSTER_RXB_OFF);
    check(NTASI_MCA_CLUSTER_RXA_OFF == 0x200u);
    check(NTASI_MCA_CLUSTER_RXB_OFF == 0x400u);

    /* Asahi's compile-time choice is deliberately not what the sense stream
     * uses; if somebody "simplifies" this to NTASI_MCA_CLUSTER_RX_OFF the
     * sense capture silently reads nothing. */
    check(NTASI_MCA_CLUSTER_RX_OFF == NTASI_MCA_CLUSTER_RXB_OFF);
    check(ntasi_mca_capture_serdes_offset(sense) != NTASI_MCA_CLUSTER_RX_OFF);
}

static void test_every_stream_is_capture_only(void)
{
    size_t i;

    for (i = 0; i < NTASI_MCA_CAPTURE_STREAM_COUNT; i++) {
        const struct ntasi_mca_capture_desc *d = &ntasi_mca_j414s_capture[i];

        check(ntasi_mca_capture_validate(d) == NTASI_MCA_CAPTURE_OK);
        /* Odd == DEV_TO_MEM.  An even channel here would be playback. */
        check((d->admac_channel % 2u) == 1u);
        check(ntasi_admac_chan_direction(d->admac_channel) == NTASI_ADMAC_DEV_TO_MEM);
        /* And the channel really is the one the cluster/unit implies. */
        check(ntasi_admac_mca_channel(d->cluster, d->unit_b, true) ==
              d->admac_channel);
    }
}

static void test_validate_rejects_a_transmit_or_broken_descriptor(void)
{
    struct ntasi_mca_capture_desc d = ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];

    check(ntasi_mca_capture_validate(&d) == NTASI_MCA_CAPTURE_OK);

    /* An even channel is refused even if everything else is consistent. */
    d.admac_channel = 0u;
    check(ntasi_mca_capture_validate(&d) == NTASI_MCA_CAPTURE_ERR_DIRECTION);

    /* A channel that does not match the cluster/unit is refused: that is the
     * shape of a copy-paste error between the two streams. */
    d = ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    d.admac_channel = 11u;
    check(ntasi_mca_capture_validate(&d) == NTASI_MCA_CAPTURE_ERR_DIRECTION);

    /* Mask popcount must equal the channel count: the ADT's own invariant. */
    d = ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    d.slot_mask = 0x7FFu;
    check(ntasi_mca_capture_validate(&d) == NTASI_MCA_CAPTURE_ERR_GEOMETRY);

    /* Slots must tile the frame exactly. */
    d = ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    d.bclk_ratio = 250u;
    check(ntasi_mca_capture_validate(&d) == NTASI_MCA_CAPTURE_ERR_GEOMETRY);

    /* A sample wider than its slot cannot be received. */
    d = ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    d.sample_bits = 32u;
    check(ntasi_mca_capture_validate(&d) == NTASI_MCA_CAPTURE_ERR_GEOMETRY);

    /* NCHANS is four bits wide, so a frame cannot hold more than 16 slots. */
    d = ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    d.slot_width = 8u;
    check(ntasi_mca_capture_validate(&d) == NTASI_MCA_CAPTURE_ERR_GEOMETRY);

    check(ntasi_mca_capture_validate(NULL) == NTASI_MCA_CAPTURE_ERR_ARGUMENT);
}

static void test_frame_geometry(void)
{
    const struct ntasi_mca_capture_desc *sense =
        &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    const struct ntasi_mca_capture_desc *mic =
        &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_MIC];

    /* 256 bit clocks of 16-bit slots is a sixteen-slot frame, of which the
     * first twelve carry six amplifiers' I and V. */
    check(ntasi_mca_capture_slots(sense) == 16u);
    check(ntasi_mca_capture_frame_bytes(sense) == 24u);
    /* speakersafetyd reads 4096-frame periods of 12 interleaved int16. */
    check(4096u * ntasi_mca_capture_frame_bytes(sense) == 98304u);

    /* 64 bit clocks of 32-bit slots is a two-slot frame; the mic is slot 0. */
    check(ntasi_mca_capture_slots(mic) == 2u);
    check(ntasi_mca_capture_frame_bytes(mic) == 4u);
}

/* --------------------------------------------------------------- plans -- */

static void test_serdes_plan(void)
{
    const struct ntasi_mca_capture_desc *sense =
        &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    struct ntasi_mca_capture_write plan[NTASI_MCA_CAPTURE_MAX_PLAN];
    const struct ntasi_mca_capture_write *w;
    size_t count = 0;
    uint32_t unit = NTASI_MCA_CLUSTER_RXA_OFF;

    check(ntasi_mca_capture_build_serdes_plan(sense, plan, NTASI_MCA_CAPTURE_MAX_PLAN,
                                              &count) == NTASI_MCA_CAPTURE_OK);
    check(count == 5u);

    /* CONF: 16 slots -> NCHANS 15, WIDTH 16-bit, SYNC_SEL cluster + 1, and the
     * RX flavour of the unexplained-but-mandatory bits. */
    w = find_offset(plan, count, unit + NTASI_MCA_REG_RX_SERDES_CONF);
    check(w != NULL);
    check((w->value & NTASI_MCA_SERDES_CONF_NCHANS_MASK) == 15u);
    check((w->value & NTASI_MCA_SERDES_CONF_WIDTH_MASK) ==
          NTASI_MCA_SERDES_CONF_WIDTH_16BIT);
    check(((w->value & NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK) >>
           NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT) == 1u);
    check((w->value & NTASI_MCA_SERDES_CONF_NO_DATA_FEEDBACK) != 0u);
    check((w->value & NTASI_MCA_SERDES_CONF_UNK1) != 0u);
    check((w->value & NTASI_MCA_SERDES_CONF_UNK2) != 0u);
    /* UNK3 is in the mask but cleared for RX -- the TX/RX asymmetry. */
    check((w->mask & NTASI_MCA_SERDES_CONF_UNK3) != 0u);
    check((w->value & NTASI_MCA_SERDES_CONF_UNK3) == 0u);

    /* I2S bit start. */
    w = find_offset(plan, count, unit + NTASI_MCA_REG_RX_SERDES_BITSTART);
    check(w != NULL && w->value == 1u);

    /* Slot masks are written inverted, and only the second word is cropped. */
    w = find_offset(plan, count, unit + NTASI_MCA_REG_RX_SERDES_SLOTMASK);
    check(w != NULL && w->value == 0xFFFFFFFFu);
    w = find_offset(plan, count, unit + NTASI_MCA_REG_RX_SERDES_SLOTMASK + 4u);
    check(w != NULL && w->value == ~0xFFFu);

    /* The port mask selects this cluster's own port. */
    w = find_offset(plan, count, unit + NTASI_MCA_REG_RX_SERDES_PORT);
    check(w != NULL && w->value == 0x1u);

    /*
     * Nothing in a configuration plan may enable a SERDES: that belongs to the
     * trigger sequence, and a plan that could enable one could be replayed to
     * start a link by accident.
     */
    check(find_offset(plan, count, unit + NTASI_MCA_REG_SERDES_STATUS) == NULL);
}

static void test_serdes_plan_for_the_microphone(void)
{
    const struct ntasi_mca_capture_desc *mic =
        &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_MIC];
    struct ntasi_mca_capture_write plan[NTASI_MCA_CAPTURE_MAX_PLAN];
    const struct ntasi_mca_capture_write *w;
    size_t count = 0;
    uint32_t unit = NTASI_MCA_CLUSTER_RXB_OFF;

    check(ntasi_mca_capture_build_serdes_plan(mic, plan, NTASI_MCA_CAPTURE_MAX_PLAN,
                                              &count) == NTASI_MCA_CAPTURE_OK);

    w = find_offset(plan, count, unit + NTASI_MCA_REG_RX_SERDES_CONF);
    check(w != NULL);
    check((w->value & NTASI_MCA_SERDES_CONF_NCHANS_MASK) == 1u); /* 2 slots - 1 */
    check((w->value & NTASI_MCA_SERDES_CONF_WIDTH_MASK) ==
          NTASI_MCA_SERDES_CONF_WIDTH_32BIT);
    check(((w->value & NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK) >>
           NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT) == 3u); /* cluster 2 + 1 */

    w = find_offset(plan, count, unit + NTASI_MCA_REG_RX_SERDES_SLOTMASK + 4u);
    check(w != NULL && w->value == ~0x1u);
    w = find_offset(plan, count, unit + NTASI_MCA_REG_RX_SERDES_PORT);
    check(w != NULL && w->value == 0x4u); /* 1 << 2 */
}

static void test_dma_adapter_selection(void)
{
    uint32_t offset = 0;
    uint32_t value = 0;

    /* Unit A -> adapter A, unit B -> adapter B.  Both are per-cluster windows
     * 0x8000 apart with B a further 0x4000 in. */
    check(ntasi_mca_capture_dma_adapter(&ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE],
                                        &offset, &value) == NTASI_MCA_CAPTURE_OK);
    check(offset == 0x0000u);
    /* pad == 32 - 16 == 16, channel count ceiled to 4. */
    check((value & NTASI_MCA_DMA_ADAPTER_NCHANS_MASK) == (4u << 20));
    check((value & NTASI_MCA_DMA_ADAPTER_RX_MSB_PAD_MASK) == (16u << 8));

    check(ntasi_mca_capture_dma_adapter(&ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_MIC],
                                        &offset, &value) == NTASI_MCA_CAPTURE_OK);
    check(offset == 2u * 0x8000u + 0x4000u);
    check((value & NTASI_MCA_DMA_ADAPTER_NCHANS_MASK) == (1u << 20));
    /* pad == 32 - 32 == 0 for the 32-bit microphone slot. */
    check((value & NTASI_MCA_DMA_ADAPTER_RX_MSB_PAD_MASK) == 0u);
}

static void test_admac_plan(void)
{
    struct ntasi_mca_capture_write plan[NTASI_MCA_CAPTURE_MAX_PLAN];
    const struct ntasi_mca_capture_write *w;
    size_t count = 0;

    check(ntasi_mca_capture_build_admac_plan(
              &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE],
              NTASI_ADMAC_T6020_AUDIO_IRQ_IDX, 0x08000000u, plan,
              NTASI_MCA_CAPTURE_MAX_PLAN, &count) == NTASI_MCA_CAPTURE_OK);
    check(count == 6u);

    /* 16-bit words, frames of four words (min(12, 4)). */
    w = find_offset(plan, count, ntasi_admac_reg_bus_width(1u));
    check(w != NULL);
    check((w->value & NTASI_ADMAC_BUS_WIDTH_WORD_SIZE_MASK) ==
          NTASI_ADMAC_BUS_WIDTH_16BIT);
    check((w->value & NTASI_ADMAC_BUS_WIDTH_FRAME_SIZE_MASK) ==
          NTASI_ADMAC_BUS_WIDTH_FRAME_4_WORDS);

    w = find_offset(plan, count, ntasi_admac_reg_chan_fifoctl(1u));
    check(w != NULL);
    check((w->value & NTASI_ADMAC_FIFOCTL_THRESHOLD_MASK) == (0x18u * 2u));
    check(((w->value & NTASI_ADMAC_FIFOCTL_LIMIT_MASK) >>
           NTASI_ADMAC_FIFOCTL_LIMIT_SHIFT) == (0x30u * 2u));

    w = find_offset(plan, count, ntasi_admac_reg_chan_sram_carveout(1u));
    check(w != NULL && w->value == 0x08000000u);

    /*
     * INTMASK is written to zero: this driver has no interrupt, because every
     * AIC line in the audio subsystem is above the GIC carrier's 1019 limit.
     * The latched status is cleared, though, so a stale bit is not inherited.
     */
    w = find_offset(plan, count,
                    ntasi_admac_reg_chan_intmask(1u, NTASI_ADMAC_T6020_AUDIO_IRQ_IDX));
    check(w != NULL && w->value == 0u);
    w = find_offset(plan, count,
                    ntasi_admac_reg_chan_intstatus(1u, NTASI_ADMAC_T6020_AUDIO_IRQ_IDX));
    check(w != NULL &&
          w->value == (NTASI_ADMAC_STATUS_DESC_DONE | NTASI_ADMAC_STATUS_ERR));

    /* The mic channel uses 32-bit words and a single-word frame. */
    check(ntasi_mca_capture_build_admac_plan(
              &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_MIC],
              NTASI_ADMAC_T6020_AUDIO_IRQ_IDX, 0u, plan, NTASI_MCA_CAPTURE_MAX_PLAN,
              &count) == NTASI_MCA_CAPTURE_OK);
    w = find_offset(plan, count, ntasi_admac_reg_bus_width(11u));
    check(w != NULL);
    check((w->value & NTASI_ADMAC_BUS_WIDTH_WORD_SIZE_MASK) ==
          NTASI_ADMAC_BUS_WIDTH_32BIT);
    check((w->value & NTASI_ADMAC_BUS_WIDTH_FRAME_SIZE_MASK) == 0u);

    /* An IRQ output index that does not exist is refused: using index 0 would
     * arm registers nothing reads. */
    check(ntasi_mca_capture_build_admac_plan(
              &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_MIC], 9u, 0u, plan,
              NTASI_MCA_CAPTURE_MAX_PLAN, &count) == NTASI_MCA_CAPTURE_ERR_ARGUMENT);
}

static void test_trigger_plan_matches_the_documented_dance(void)
{
    const struct ntasi_mca_capture_desc *sense =
        &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE];
    struct ntasi_mca_capture_write plan[NTASI_MCA_CAPTURE_MAX_PLAN];
    struct ntasi_mca_capture_write one;
    size_t count = 0;
    size_t rst_after = 0;
    size_t settle_after = 0;
    uint32_t unit = NTASI_MCA_CLUSTER_RXA_OFF;
    uint32_t conf = unit + NTASI_MCA_REG_RX_SERDES_CONF;

    check(ntasi_mca_capture_build_trigger_plan(sense, plan, NTASI_MCA_CAPTURE_MAX_PLAN,
                                               &count, &rst_after, &settle_after) ==
          NTASI_MCA_CAPTURE_OK);
    check(count == NTASI_MCA_CAPTURE_TRIGGER_STEPS);

    /* SYNC_SEL 0, SYNC_SEL 7, assert RST, <delay>, SYNC_SEL 0, SYNC_SEL cl+1. */
    check(plan[0].offset == conf && plan[0].value == 0u);
    check(plan[1].offset == conf &&
          (plan[1].value >> NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT) == 7u);
    check(plan[2].offset == unit + NTASI_MCA_REG_SERDES_STATUS);
    check(plan[2].value == NTASI_MCA_SERDES_STATUS_RST);
    check((plan[2].mask & NTASI_MCA_SERDES_STATUS_EN) != 0u);
    check(rst_after == 3u);
    check(plan[3].offset == conf && plan[3].value == 0u);
    check(plan[4].offset == conf &&
          (plan[4].value >> NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT) == 1u);
    check(settle_after == 5u);

    /* The enable is a separate, single write, and it clears RST as it sets EN. */
    ntasi_mca_capture_serdes_enable(sense, &one);
    check(one.offset == unit + NTASI_MCA_REG_SERDES_STATUS);
    check(one.value == NTASI_MCA_SERDES_STATUS_EN);
    check((one.mask & NTASI_MCA_SERDES_STATUS_RST) != 0u);

    ntasi_mca_capture_serdes_disable(sense, &one);
    check(one.value == 0u);
    check(one.mask == NTASI_MCA_SERDES_STATUS_EN);
}

static void test_plans_refuse_a_short_buffer(void)
{
    struct ntasi_mca_capture_write plan[2];
    size_t count = 0;
    size_t a = 0;
    size_t b = 0;

    check(ntasi_mca_capture_build_serdes_plan(
              &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE], plan, 2u, &count) ==
          NTASI_MCA_CAPTURE_ERR_CAPACITY);
    check(ntasi_mca_capture_build_admac_plan(
              &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE], 1u, 0u, plan, 2u,
              &count) == NTASI_MCA_CAPTURE_ERR_CAPACITY);
    check(ntasi_mca_capture_build_trigger_plan(
              &ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_SENSE], plan, 2u, &count, &a,
              &b) == NTASI_MCA_CAPTURE_ERR_CAPACITY);
}

/* --------------------------------------------------------- sense slots -- */

static void test_amp_sense_slots_tile_the_twelve_channel_stream(void)
{
    uint8_t imon[NTASI_TAS2764_J414S_AMP_COUNT];
    uint8_t vmon[NTASI_TAS2764_J414S_AMP_COUNT];
    unsigned int i;

    for (i = 0; i < NTASI_TAS2764_J414S_AMP_COUNT; i++) {
        imon[i] = ntasi_tas2764_j414s_amps[i].imon_slot;
        vmon[i] = ntasi_tas2764_j414s_amps[i].vmon_slot;
    }

    /*
     * Six amplifiers, twelve sense channels, no collisions and no gaps.  If
     * this fails, the thermal model would be reading some other speaker's
     * current, which is worse than reading nothing.
     */
    check(ntasi_mca_capture_check_sense_slots(imon, vmon,
                                              NTASI_TAS2764_J414S_AMP_COUNT, 12u) ==
          NTASI_MCA_CAPTURE_OK);

    /* And the slot map really is speakersafetyd's channel map times two (in TDM-slot order). */
    check(imon[0] / 2u == 0u && vmon[0] / 2u == 1u); /* Left Woofer 1  (slot 0) */
    check(imon[1] / 2u == 2u && vmon[1] / 2u == 3u); /* Right Woofer 1 (slot 1) */
    check(imon[2] / 2u == 4u && vmon[2] / 2u == 5u); /* Left Tweeter   (slot 2) */
    check(imon[3] / 2u == 6u && vmon[3] / 2u == 7u); /* Right Tweeter  (slot 3) */
    check(imon[4] / 2u == 8u && vmon[4] / 2u == 9u); /* Left Woofer 2  (slot 4) */
    check(imon[5] / 2u == 10u && vmon[5] / 2u == 11u); /* Right Woofer 2 (slot 5) */

    /* The count and the stream width must agree. */
    check(ntasi_mca_capture_check_sense_slots(imon, vmon,
                                              NTASI_TAS2764_J414S_AMP_COUNT, 10u) ==
          NTASI_MCA_CAPTURE_ERR_GEOMETRY);

    /* A collision is a hard error. */
    imon[1] = imon[0];
    check(ntasi_mca_capture_check_sense_slots(imon, vmon,
                                              NTASI_TAS2764_J414S_AMP_COUNT, 12u) ==
          NTASI_MCA_CAPTURE_ERR_GEOMETRY);

    /* So is an odd slot: speakersafetyd's slot/2 identity would not hold. */
    for (i = 0; i < NTASI_TAS2764_J414S_AMP_COUNT; i++) {
        imon[i] = ntasi_tas2764_j414s_amps[i].imon_slot;
    }
    imon[0] = 1u;
    check(ntasi_mca_capture_check_sense_slots(imon, vmon,
                                              NTASI_TAS2764_J414S_AMP_COUNT, 12u) ==
          NTASI_MCA_CAPTURE_ERR_GEOMETRY);

    check(ntasi_mca_capture_check_sense_slots(NULL, vmon, 6u, 12u) ==
          NTASI_MCA_CAPTURE_ERR_ARGUMENT);
}

int main(void)
{
    test_the_two_streams_are_the_adt_streams();
    test_every_stream_is_capture_only();
    test_validate_rejects_a_transmit_or_broken_descriptor();
    test_frame_geometry();
    test_serdes_plan();
    test_serdes_plan_for_the_microphone();
    test_dma_adapter_selection();
    test_admac_plan();
    test_trigger_plan_matches_the_documented_dance();
    test_plans_refuse_a_short_buffer();
    test_amp_sense_slots_tile_the_twelve_channel_stream();

    if (failures != 0) {
        printf("AppleMcaCaptureCore: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleMcaCaptureCore: all tests passed\n");
    return 0;
}
