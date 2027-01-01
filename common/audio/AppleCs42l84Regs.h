/* SPDX-License-Identifier: MIT */
#ifndef NTASI_COMMON_AUDIO_CS42L84_REGS_H
#define NTASI_COMMON_AUDIO_CS42L84_REGS_H

/*
 * Shared Cirrus Logic CS42L84 jack-codec register map, bitfields, and pure-C
 * DAC volume safety helpers used by both AppleMcaAudio and AppleAopAudio.
 *
 * Flat 16-bit register address space with 8-bit values (NOT paged).
 * No MMIO, no I2C transport, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- identity ----------------------------------------------------------- */

#define NTASI_CS42L84_I2C_ADDRESS       0x4Bu /* 7-bit */
#define NTASI_CS42L84_CHIP_ID           0x42A84u

#define NTASI_CS42L84_REG_DEVID         0x0000u /* 3 bytes: 0x0000..0x0002 */
#define NTASI_CS42L84_REG_REVID         0x73FEu
#define NTASI_CS42L84_REG_FRZ_CTL       0x0006u
#define NTASI_CS42L84_FRZ_CTL_ENGAGE    0x01u

/* -- interrupt / status ------------------------------------------------- */

#define NTASI_CS42L84_REG_TSRS_PLUG_INT_STATUS 0x0400u
#define NTASI_CS42L84_REG_TSRS_PLUG_INT_MASK   0x0418u
#define NTASI_CS42L84_RS_PLUG_SHIFT            0u
#define NTASI_CS42L84_RS_PLUG                  0x01u
#define NTASI_CS42L84_RS_UNPLUG                0x02u
#define NTASI_CS42L84_TS_PLUG_SHIFT            2u
#define NTASI_CS42L84_TS_PLUG                  0x04u
#define NTASI_CS42L84_TS_UNPLUG                0x08u
#define NTASI_CS42L84_TSRS_PLUG_VAL_MASK       0x0Fu

#define NTASI_CS42L84_REG_PLL_LOCK_STATUS      0x040Eu
#define NTASI_CS42L84_PLL_LOCK_LOCKED          0x10u
#define NTASI_CS42L84_PLL_LOCK_ERROR           0x20u

/* Two-bit plug states, shared by tip and ring. */
#define NTASI_CS42L84_PLUG                     3u
#define NTASI_CS42L84_TRANS                    1u
#define NTASI_CS42L84_UNPLUG                   0u

/* -- clocking ----------------------------------------------------------- */

#define NTASI_CS42L84_REG_CCM_CTL1             0x0600u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_MASK   0x03u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_RCO    0u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_MCLK   1u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_BCLK   2u
#define NTASI_CS42L84_CCM_CTL1_MCLK_SRC_PLL    3u
#define NTASI_CS42L84_CCM_CTL1_MCLK_FREQ_MASK  0x0Cu
#define NTASI_CS42L84_CCM_CTL1_MCLK_FREQ_SHIFT 2u
#define NTASI_CS42L84_CCM_MCLK_F_12MHZ         0u
#define NTASI_CS42L84_CCM_MCLK_F_24MHZ         1u
#define NTASI_CS42L84_CCM_MCLK_F_12_288MHZ     2u
#define NTASI_CS42L84_CCM_MCLK_F_24_576MHZ     3u
#define NTASI_CS42L84_CCM_CTL1_RCO             0x00u

#define NTASI_CS42L84_REG_CCM_SAMP_RATE        0x0601u
#define NTASI_CS42L84_SAMP_RATE_48K            4u
#define NTASI_CS42L84_SAMP_RATE_96K            5u
#define NTASI_CS42L84_SAMP_RATE_192K           6u
#define NTASI_CS42L84_SAMP_RATE_44K1           12u
#define NTASI_CS42L84_SAMP_RATE_88K2           13u
#define NTASI_CS42L84_SAMP_RATE_176K4          14u

#define NTASI_CS42L84_REG_CCM_CTL3             0x0602u
#define NTASI_CS42L84_CCM_CTL3_REFCLK_DIV_MASK  0x06u
#define NTASI_CS42L84_CCM_CTL3_REFCLK_DIV_SHIFT 1u
#define NTASI_CS42L84_REG_CCM_CTL4             0x0603u
#define NTASI_CS42L84_CCM_CTL4_REFCLK_EN       0x01u

#define NTASI_CS42L84_REG_PLL_CTL1             0x0800u
#define NTASI_CS42L84_PLL_CTL1_EN              0x01u
#define NTASI_CS42L84_PLL_CTL1_MODE_MASK       0x06u
#define NTASI_CS42L84_PLL_CTL1_MODE_SHIFT      1u
#define NTASI_CS42L84_REG_PLL_DIV_FRAC0        0x0804u
#define NTASI_CS42L84_REG_PLL_DIV_FRAC1        0x0805u
#define NTASI_CS42L84_REG_PLL_DIV_FRAC2        0x0806u
#define NTASI_CS42L84_REG_PLL_DIV_INT          0x0807u
#define NTASI_CS42L84_REG_PLL_DIVOUT           0x0808u

/* -- tip/ring sense ----------------------------------------------------- */

#define NTASI_CS42L84_REG_RING_SENSE_CTL       0x1282u
#define NTASI_CS42L84_RING_SENSE_CTL_INV       0x80u
#define NTASI_CS42L84_RING_SENSE_CTL_UNK1      0x40u
#define NTASI_CS42L84_RING_SENSE_CTL_FALLTIME_MASK  0x38u
#define NTASI_CS42L84_RING_SENSE_CTL_FALLTIME_SHIFT 3u
#define NTASI_CS42L84_RING_SENSE_CTL_RISETIME_MASK  0x07u

#define NTASI_CS42L84_REG_TIP_SENSE_CTL        0x1283u
#define NTASI_CS42L84_TIP_SENSE_CTL_INV        0x80u
#define NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_MASK  0x38u
#define NTASI_CS42L84_TIP_SENSE_CTL_FALLTIME_SHIFT 3u
#define NTASI_CS42L84_TIP_SENSE_CTL_RISETIME_MASK  0x07u

#define NTASI_CS42L84_REG_TSRS_PLUG_STATUS     0x1288u

#define NTASI_CS42L84_REG_TIP_SENSE_CTL2       0x1473u
#define NTASI_CS42L84_TIP_SENSE_CTL2_MODE_MASK  0xC0u
#define NTASI_CS42L84_TIP_SENSE_CTL2_MODE_SHIFT 6u
#define NTASI_CS42L84_TIP_SENSE_MODE_DISABLED  0u
#define NTASI_CS42L84_TIP_SENSE_MODE_DIG_INPUT 1u
#define NTASI_CS42L84_TIP_SENSE_MODE_SHORT_DET 3u

#define NTASI_CS42L84_REG_MISC_DET_CTL         0x1474u
#define NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_MASK  0x18u
#define NTASI_CS42L84_MISC_DET_CTL_DETECT_MODE_SHIFT 3u
#define NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_MASK   0x06u
#define NTASI_CS42L84_MISC_DET_CTL_HSBIAS_CTL_SHIFT  1u
#define NTASI_CS42L84_MISC_DET_CTL_PDN_MIC_LVL_DET   0x01u
#define NTASI_CS42L84_HSBIAS_0V0               1u
#define NTASI_CS42L84_HSBIAS_2V7               3u

#define NTASI_CS42L84_REG_MIC_DET_CTL1         0x1475u
#define NTASI_CS42L84_MIC_DET_CTL1_HS_DET_LEVEL_MASK 0x3Fu
#define NTASI_CS42L84_HS_DET_LEVEL             0x2Cu

#define NTASI_CS42L84_REG_MIC_DET_CTL4         0x1477u
#define NTASI_CS42L84_MIC_DET_CTL4_LATCH_TO_VP 0x02u

#define NTASI_CS42L84_REG_HS_DET_STATUS2       0x147Du
#define NTASI_CS42L84_HS_DET_STATUS2_MASK      0x03u

#define NTASI_CS42L84_REG_MSM_BLOCK_EN1        0x1800u
#define NTASI_CS42L84_REG_MSM_BLOCK_EN2        0x1801u
#define NTASI_CS42L84_MSM_BLOCK_EN2_ASP        0x40u /* bit 6 */
#define NTASI_CS42L84_MSM_BLOCK_EN2_BUS        0x20u /* bit 5 */
#define NTASI_CS42L84_MSM_BLOCK_EN2_DAC        0x10u /* bit 4 */
#define NTASI_CS42L84_MSM_BLOCK_EN2_ADC        0x08u /* bit 3 */
#define NTASI_CS42L84_REG_MSM_BLOCK_EN3        0x1802u
#define NTASI_CS42L84_MSM_BLOCK_EN3_TR_SENSE   0x08u

#define NTASI_CS42L84_REG_HS_DET_CTL2          0x1811u
#define NTASI_CS42L84_HS_DET_CTL2_CTL_MASK     0xC0u
#define NTASI_CS42L84_HS_DET_CTL2_CTL_SHIFT    6u
#define NTASI_CS42L84_HS_DET_CTL2_SET_MASK     0x30u
#define NTASI_CS42L84_HS_DET_CTL2_SET_SHIFT    4u
#define NTASI_CS42L84_HS_DET_CTL2_REF          0x08u
#define NTASI_CS42L84_HS_DET_CTL2_AUTO_TIME_MASK 0x03u

#define NTASI_CS42L84_REG_HS_SWITCH_CTL        0x1812u
#define NTASI_CS42L84_HS_SWITCH_REF_HS3        0x80u
#define NTASI_CS42L84_HS_SWITCH_REF_HS4        0x40u
#define NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS3   0x20u
#define NTASI_CS42L84_HS_SWITCH_HSB_FILT_HS4   0x10u
#define NTASI_CS42L84_HS_SWITCH_HSB_HS3        0x08u
#define NTASI_CS42L84_HS_SWITCH_HSB_HS4        0x04u
#define NTASI_CS42L84_HS_SWITCH_GNDHS_HS3      0x02u
#define NTASI_CS42L84_HS_SWITCH_GNDHS_HS4      0x01u

#define NTASI_CS42L84_REG_HS_CLAMP_DISABLE     0x1813u

/* -- ADC (headset microphone) ------------------------------------------- */

#define NTASI_CS42L84_REG_ADC_CTL1             0x2000u
#define NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_SHIFT 6u
#define NTASI_CS42L84_ADC_CTL1_PREAMP_GAIN_MASK  0xC0u
#define NTASI_CS42L84_ADC_CTL1_PGA_GAIN_MASK     0x1Fu
#define NTASI_CS42L84_ADC_PGA_GAIN_MAX         24u
#define NTASI_CS42L84_ADC_PREAMP_GAIN_MAX      2u
#define NTASI_CS42L84_REG_ADC_CTL4             0x2003u
#define NTASI_CS42L84_ADC_CTL4_WNF_CF_SHIFT    4u
#define NTASI_CS42L84_ADC_CTL4_WNF_EN          0x08u
#define NTASI_CS42L84_ADC_CTL4_HPF_CF_SHIFT    1u
#define NTASI_CS42L84_ADC_CTL4_HPF_EN          0x01u

/* -- DAC / headphone output --------------------------------------------- */

#define NTASI_CS42L84_REG_DAC_CTL1             0x3000u
#define NTASI_CS42L84_DAC_CTL1_UNMUTE          0x01u
#define NTASI_CS42L84_REG_DAC_CTL2             0x3001u
#define NTASI_CS42L84_REG_DAC_A_VOL_LOW        0x3004u
#define NTASI_CS42L84_REG_DAC_A_VOL_HIGH       0x3005u
#define NTASI_CS42L84_REG_DAC_B_VOL_LOW        0x3006u
#define NTASI_CS42L84_REG_DAC_B_VOL_HIGH       0x3007u
#define NTASI_CS42L84_REG_HP_VOL_CTL           0x3020u
#define NTASI_CS42L84_HP_VOL_CTL_ZERO_CROSS    0x02u
#define NTASI_CS42L84_HP_VOL_CTL_SOFT          0x01u

#define NTASI_CS42L84_DAC_VOL_MAX_HALF_DB      0      /* 0.0 dB hard cap */
#define NTASI_CS42L84_DAC_VOL_MIN_HALF_DB      (-255)

/* -- routing bus -------------------------------------------------------- */

#define NTASI_CS42L84_REG_BUS_ASP_TX_SRC       0x4000u
#define NTASI_CS42L84_BUS_ASP_TX_SRC_CH1_SHIFT 0u
#define NTASI_CS42L84_REG_BUS_DAC_SRC          0x4001u
#define NTASI_CS42L84_SRC_BLANK                0x0u
#define NTASI_CS42L84_SRC_ADC                  0x7u
#define NTASI_CS42L84_SRC_ASP_RX_CH1           0xDu
#define NTASI_CS42L84_SRC_ASP_RX_CH2           0xEu
#define NTASI_CS42L84_BUS_DAC_SRC_STEREO \
    ((uint8_t)((NTASI_CS42L84_SRC_ASP_RX_CH2 << 4u) | NTASI_CS42L84_SRC_ASP_RX_CH1))

/* -- ASP (I2S/TDM serial port) ------------------------------------------ */

#define NTASI_CS42L84_REG_ASP_CTL              0x5000u
#define NTASI_CS42L84_ASP_CTL_BCLK_EN          0x02u /* bit 1 */
#define NTASI_CS42L84_ASP_CTL_TDM_MODE         0x04u
#define NTASI_CS42L84_REG_ASP_FSYNC_CTL2       0x5010u
#define NTASI_CS42L84_ASP_FSYNC_CTL2_PERIOD_LO_MASK  0xFEu
#define NTASI_CS42L84_ASP_FSYNC_CTL2_PERIOD_LO_SHIFT 1u
#define NTASI_CS42L84_REG_ASP_FSYNC_CTL3       0x5011u
#define NTASI_CS42L84_ASP_FSYNC_CTL3_PERIOD_HI_MASK  0x1Fu
#define NTASI_CS42L84_REG_ASP_DATA_CTL         0x5018u

#define NTASI_CS42L84_REG_ASP_RX_EN            0x5020u
#define NTASI_CS42L84_ASP_RX_STEREO            0x03u
#define NTASI_CS42L84_REG_ASP_TX_EN            0x5024u
#define NTASI_CS42L84_ASP_TX_EN_CH1            0x01u

#define NTASI_CS42L84_REG_ASP_RX_CH1_CTL1      0x5028u
#define NTASI_CS42L84_REG_ASP_RX_CH1_CTL2      0x5029u
#define NTASI_CS42L84_REG_ASP_RX_CH1_WIDTH     0x502Au
#define NTASI_CS42L84_REG_ASP_RX_CH2_CTL1      0x502Cu
#define NTASI_CS42L84_REG_ASP_RX_CH2_CTL2      0x502Du
#define NTASI_CS42L84_REG_ASP_RX_CH2_WIDTH     0x502Eu

#define NTASI_CS42L84_ASP_CHx_CTL1_EDGE            0x01u
#define NTASI_CS42L84_ASP_CHx_CTL1_SLOT_START_MASK 0xFEu
#define NTASI_CS42L84_ASP_CHx_CTL2_SLOT_START_MASK 0x07u

#define NTASI_CS42L84_REG_ASP_TX_CH1_CTL1      0x5068u
#define NTASI_CS42L84_REG_ASP_TX_CH1_CTL2      0x5069u
#define NTASI_CS42L84_REG_ASP_TX_CH1_WIDTH     0x506Au
#define NTASI_CS42L84_REG_ASP_TX_CH2_CTL1      0x506Cu
#define NTASI_CS42L84_REG_ASP_TX_CH2_CTL2      0x506Du
#define NTASI_CS42L84_REG_ASP_TX_CH2_WIDTH     0x506Eu

/* -- debounce presets and documented delays ----------------------------- */

#define NTASI_CS42L84_DEBOUNCE_125MS           1u
#define NTASI_CS42L84_DEBOUNCE_500MS           3u

#define NTASI_CS42L84_BOOT_TIME_US             3000u
#define NTASI_CS42L84_CLOCK_SWITCH_DELAY_US    150u
#define NTASI_CS42L84_PLL_LOCK_POLL_US         250u
#define NTASI_CS42L84_PLL_LOCK_TIMEOUT_US      1250u
#define NTASI_CS42L84_HS_DETECT_SETTLE_US      50000u

/* -- pure-C shared DAC volume safety helpers ---------------------------- */

/*
 * Encode a signed 0.5 dB DAC volume into the CS42L84's 9-bit two's-complement
 * register pair (VOL_LOW, VOL_HIGH), strictly capped at <= 0.0 dB so positive
 * digital boost can never be emitted.
 */
static inline void ntasi_cs42l84_encode_dac_vol_half_db(int32_t half_db,
                                                        uint8_t *out_lsb,
                                                        uint8_t *out_msb)
{
    uint32_t code;

    if (half_db > NTASI_CS42L84_DAC_VOL_MAX_HALF_DB)
        half_db = NTASI_CS42L84_DAC_VOL_MAX_HALF_DB;
    if (half_db < NTASI_CS42L84_DAC_VOL_MIN_HALF_DB)
        half_db = NTASI_CS42L84_DAC_VOL_MIN_HALF_DB;

    code = (uint32_t)half_db & 0x1FFu;
    if (out_lsb != NULL)
        *out_lsb = (uint8_t)(code & 0xFFu);
    if (out_msb != NULL)
        *out_msb = (uint8_t)((code >> 8) & 0x01u);
}

/*
 * True iff a (lsb, msb) 9-bit two's-complement DAC volume pair represents a
 * positive gain (> 0.0 dB): sign bit (msb & 1) is 0 and lsb != 0.
 */
static inline bool ntasi_cs42l84_dac_vol_is_positive(uint8_t lsb, uint8_t msb)
{
    return (msb & 0x01u) == 0u && lsb != 0u;
}

#endif /* NTASI_COMMON_AUDIO_CS42L84_REGS_H */
