/* SPDX-License-Identifier: MIT */
#include "../AppleDpAdmacCore.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

struct fake_admac {
    uint32_t tx_start;
    uint32_t tx_stop;
    uint32_t ctl;
    uint32_t ch_config;
    uint32_t ch_burst;
    uint32_t ch_enable;
    uint32_t ch_carveout;
    uint32_t ch_fifoctl;
    uint32_t ch_intmask;
    uint32_t ch_intstatus;
    uint32_t desc_ring;
    uint32_t report_ring;
    uint32_t desc_words[64];
    uint32_t desc_word_count;
    uint32_t report_reads;
    uint32_t ssw_regs[16];
    uint32_t ced_regs[16];
};

static uint32_t fake_read(void *ctx, uint32_t off)
{
    struct fake_admac *f = (struct fake_admac *)ctx;
    if (off == DP_ADMAC_REG_CH_DESC_RING) return f->desc_ring;
    if (off == DP_ADMAC_REG_CH_REPORT_RING) return f->report_ring;
    if (off == DP_ADMAC_REG_CH_INTSTATUS(0)) return f->ch_intstatus;
    if (off == DP_ADMAC_REG_DISPLAY_REPORT_READ) { f->report_reads++; return 0x1234u; }
    return 0u;
}

static void fake_write(void *ctx, uint32_t off, uint32_t val)
{
    struct fake_admac *f = (struct fake_admac *)ctx;
    if (off == DP_ADMAC_REG_TX_START) f->tx_start = val;
    else if (off == DP_ADMAC_REG_TX_STOP) f->tx_stop = val;
    else if (off == DP_ADMAC_REG_CTL) f->ctl = val;
    else if (off == DP_ADMAC_REG_CH_CONFIG) f->ch_config = val;
    else if (off == DP_ADMAC_REG_CH_BURST) f->ch_burst = val;
    else if (off == DP_ADMAC_REG_CH_ENABLE) f->ch_enable = val;
    else if (off == DP_ADMAC_REG_CH_CARVEOUT) f->ch_carveout = val;
    else if (off == DP_ADMAC_REG_CH_FIFOCTL) f->ch_fifoctl = val;
    else if (off == DP_ADMAC_REG_CH_INTMASK(0)) f->ch_intmask = val;
    else if (off == DP_ADMAC_REG_CH_INTSTATUS(0)) f->ch_intstatus &= ~val;
    else if (off == DP_ADMAC_REG_DESC_WRITE && f->desc_word_count < 64u)
        f->desc_words[f->desc_word_count++] = val;
}

static uint32_t fake_ced_rd(void *ctx, uint32_t off) { return ((struct fake_admac *)ctx)->ced_regs[off >> 2]; }
static void fake_ced_wr(void *ctx, uint32_t off, uint32_t v) { ((struct fake_admac *)ctx)->ced_regs[off >> 2] = v; }
static uint32_t fake_ssw_rd(void *ctx, uint32_t off) { return ((struct fake_admac *)ctx)->ssw_regs[off >> 2]; }
static void fake_ssw_wr(void *ctx, uint32_t off, uint32_t v) { ((struct fake_admac *)ctx)->ssw_regs[off >> 2] = v; }

int main(void)
{
    struct fake_admac hw;
    struct dp_admac_state st;
    struct dp_admac_mmio_ops ops = { fake_read, fake_write };
    struct dp_admac_mmio_ops ced_ops = { fake_ced_rd, fake_ced_wr };
    struct dp_admac_mmio_ops ssw_ops = { fake_ssw_rd, fake_ssw_wr };
    AURORA_DPAU_PORT_TUNABLES tun;

    memset(&hw, 0, sizeof(hw));
    memset(&tun, 0, sizeof(tun));
    tun.CedCount = 1u;
    tun.Ced[0].Offset = 0x4u; tun.Ced[0].Mask = 0xffu; tun.Ced[0].Value = 0x5au;
    tun.SswCount = 1u;
    tun.Ssw[0].Offset = 0x4u; tun.Ssw[0].Mask = 0xf0u; tun.Ssw[0].Value = 0x30u;

    dp_admac_apply_control_tunables(&ced_ops, &hw, &ssw_ops, &hw, &tun);
    assert(hw.ced_regs[1] == 0x5au);
    assert(hw.ssw_regs[1] == 0x30u);
    assert(hw.ssw_regs[2] == ~UINT32_C(0)); /* ssw+0x8 = ~0U */

    dp_admac_init(&st, 0u);
    dp_admac_configure_tx0(&ops, &hw, 32u);
    assert(hw.ctl == DP_ADMAC_CTL_VAL);
    assert(hw.ch_carveout == DP_ADMAC_DISPLAY_CARVEOUT);
    assert(hw.ch_fifoctl == DP_ADMAC_DISPLAY_FIFOCTL);

    /* Start cyclic 16 KiB ring, 4 KiB periods */
    assert(dp_admac_start_cyclic(&ops, &hw, &st, 0x10000000ull, 16384u, 4096u) == 0);
    assert(st.running && st.submitted_periods == 4u && st.outstanding_periods == 4u);
    assert(hw.tx_start == 1u && hw.ch_enable == 3u);
    assert(hw.desc_words[3] == (DP_ADMAC_FLAG_DESC_REPORT | 1u));
    assert(hw.desc_words[7] == (DP_ADMAC_FLAG_DESC_REPORT | 2u));
    assert((hw.ch_intmask & DP_ADMAC_STATUS_RUNNING_ERR) == 0u);

    /* Simulate 2 completed period reports */
    hw.ch_intstatus = DP_ADMAC_STATUS_REPORT;
    hw.report_ring = (2u << 0) | (0u << 4);
    assert(dp_admac_handle_irq(&ops, &hw, &st) == 2u);
    assert(hw.report_reads == 4u);
    assert(st.reported && (hw.ch_intmask & DP_ADMAC_STATUS_RUNNING_ERR) != 0u);
    assert(st.completed_periods == 2u && dp_admac_current_pos(&st) == 8192u);
    assert(st.outstanding_periods == 4u); /* refilled 2 new descriptors */

    dp_admac_stop(&ops, &hw, &st);
    assert(!st.running && hw.tx_stop == 1u && hw.ch_intmask == 0u);

    printf("apple-dp-admac: all tests passed\n");
    return 0;
}
