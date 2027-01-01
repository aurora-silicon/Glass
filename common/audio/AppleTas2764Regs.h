/* SPDX-License-Identifier: MIT */
#ifndef NTASI_COMMON_AUDIO_TAS2764_REGS_H
#define NTASI_COMMON_AUDIO_TAS2764_REGS_H

/*
 * Shared TAS2764 / SN012776 amplifier register map, safety bounds, and
 * pure-C DVC clamping helpers used by both AppleMcaAudio and AppleAopAudio.
 *
 * No MMIO, no I2C transport, no WDK dependency.
 */

#include <stdint.h>

/* -- paged addressing --------------------------------------------------- */

#define NTASI_TAS2764_PAGE_SELECT_REG 0x00u /* register 0 of every page */
#define NTASI_TAS2764_BOOK_SELECT_REG 0x7Fu /* register 127 of page 0 */
#define NTASI_TAS2764_PAGE_SIZE       128u

/* -- page 0 registers --------------------------------------------------- */

#define NTASI_TAS2764_REG_PAGE         0x00u
#define NTASI_TAS2764_REG_SW_RST       0x01u
#define NTASI_TAS2764_REG_PWR_CTRL     0x02u
#define NTASI_TAS2764_REG_CHNL_0       0x03u
#define NTASI_TAS2764_REG_DC_BLK0      0x04u
#define NTASI_TAS2764_REG_DC_BLK1      0x05u
#define NTASI_TAS2764_REG_MISC_CFG1    0x06u
#define NTASI_TAS2764_REG_TDM_CFG0     0x08u
#define NTASI_TAS2764_REG_TDM_CFG1     0x09u
#define NTASI_TAS2764_REG_TDM_CFG2     0x0Au
#define NTASI_TAS2764_REG_TDM_CFG3     0x0Cu
#define NTASI_TAS2764_REG_TDM_CFG4     0x0Du
#define NTASI_TAS2764_REG_TDM_CFG5     0x0Eu
#define NTASI_TAS2764_REG_TDM_CFG6     0x0Fu
#define NTASI_TAS2764_REG_DVC          0x1Au
#define NTASI_TAS2764_REG_BOP_CFG0     0x1Du
#define NTASI_TAS2764_REG_INT_MASK0    0x3Bu
#define NTASI_TAS2764_REG_INT_MASK1    0x3Cu
#define NTASI_TAS2764_REG_INT_MASK4    0x3Du
#define NTASI_TAS2764_REG_INT_MASK2    0x40u
#define NTASI_TAS2764_REG_INT_MASK3    0x41u
#define NTASI_TAS2764_REG_INT_LTCH0    0x49u
#define NTASI_TAS2764_REG_INT_LTCH1    0x4Au
#define NTASI_TAS2764_REG_INT_LTCH1_0  0x4Bu
#define NTASI_TAS2764_REG_INT_LTCH2    0x4Fu
#define NTASI_TAS2764_REG_INT_LTCH3    0x50u
#define NTASI_TAS2764_REG_INT_LTCH4    0x51u
#define NTASI_TAS2764_REG_TEMP         0x56u
#define NTASI_TAS2764_REG_INT_CLK_CFG  0x5Cu
#define NTASI_TAS2764_REG_CLK_CFG      0x60u /* fixed BCLK/FS ratio code */

/* -- page 1 registers --------------------------------------------------- */

#define NTASI_TAS2764_REG_SDOUT_HIZ_1        0x3Du /* .. 0x45 == HIZ_9 */
#define NTASI_TAS2764_REG_SDOUT_HIZ_9        0x45u
#define NTASI_TAS2764_SDOUT_HIZ_9_FORCE_0_EN 0x80u

/* -- field definitions -------------------------------------------------- */

#define NTASI_TAS2764_RST                   0x01u /* SW_RST bit 0 */

#define NTASI_TAS2764_PWR_CTRL_MASK         0x07u
#define NTASI_TAS2764_PWR_CTRL_ACTIVE       0x00u
#define NTASI_TAS2764_PWR_CTRL_MUTE         0x01u
#define NTASI_TAS2764_PWR_CTRL_SHUTDOWN     0x02u
#define NTASI_TAS2764_PWR_CTRL_VSENSE_PD    0x08u /* bit 3: 1 == sense powered down */
#define NTASI_TAS2764_PWR_CTRL_ISENSE_PD    0x10u /* bit 4 */
#define NTASI_TAS2764_PWR_CTRL_BOP_SRC      0x80u /* bit 7 */

/* CHNL_0: analog output level, bits[5:1]; field 0 == +11.0 dBV, 0.5 dB/step */
#define NTASI_TAS2764_CHNL_0_GAIN_MASK      0x3Eu
#define NTASI_TAS2764_CHNL_0_GAIN_SHIFT     1u
#define NTASI_TAS2764_AMP_GAIN_CHIP_MAX     0x14u /* 20 -> +21.0 dBV */

/* TDM_CFG0 */
#define NTASI_TAS2764_TDM_CFG0_FRAME_START  0x01u
#define NTASI_TAS2764_TDM_CFG0_RATE_MASK    0x0Eu /* bits[3:1] */
#define NTASI_TAS2764_TDM_CFG0_44_1_48KHZ   0x08u
#define NTASI_TAS2764_TDM_CFG0_88_2_96KHZ   0x0Au
#define NTASI_TAS2764_TDM_CFG0_SMP_MASK     0x20u /* bit 5 */
#define NTASI_TAS2764_TDM_CFG0_SMP_48KHZ    0x00u
#define NTASI_TAS2764_TDM_CFG0_SMP_44_1KHZ  0x20u
#define NTASI_TAS2764_TDM_CFG0_FIXED_RATIO  0x40u /* bit 6 */

/* TDM_CFG1: bit0 RX edge, bits[5:1] rx start slot */
#define NTASI_TAS2764_TDM_CFG1_RX_MASK      0x01u
#define NTASI_TAS2764_TDM_CFG1_RX_RISING    0x00u
#define NTASI_TAS2764_TDM_CFG1_RX_FALLING   0x01u
#define NTASI_TAS2764_TDM_CFG1_51_MASK      0x3Eu
#define NTASI_TAS2764_TDM_CFG1_51_SHIFT     1u

/* TDM_CFG2 */
#define NTASI_TAS2764_TDM_CFG2_RXS_MASK     0x03u /* slot size */
#define NTASI_TAS2764_TDM_CFG2_RXS_16BITS   0x00u
#define NTASI_TAS2764_TDM_CFG2_RXS_24BITS   0x01u
#define NTASI_TAS2764_TDM_CFG2_RXS_32BITS   0x02u
#define NTASI_TAS2764_TDM_CFG2_RXW_MASK     0x0Cu /* word width */
#define NTASI_TAS2764_TDM_CFG2_RXW_16BITS   0x00u
#define NTASI_TAS2764_TDM_CFG2_RXW_24BITS   0x08u
#define NTASI_TAS2764_TDM_CFG2_RXW_32BITS   0x0Cu
#define NTASI_TAS2764_TDM_CFG2_SCFG_MASK    0x30u /* bits[5:4] ASI1 Sel */
#define NTASI_TAS2764_TDM_CFG2_SCFG_SHIFT   4u
#define NTASI_TAS2764_ASI1_SEL_LEFT         1u

/* TDM_CFG3: bits[3:0] left slot, bits[7:4] right slot */
#define NTASI_TAS2764_TDM_CFG3_LEFT_MASK    0x0Fu
#define NTASI_TAS2764_TDM_CFG3_RIGHT_SHIFT  4u

/* TDM_CFG4: bit0 TX edge, bits[3:1] TX offset, bit4 TX_KEEPEN */
#define NTASI_TAS2764_TDM_CFG4_TX_MASK      0x01u
#define NTASI_TAS2764_TDM_CFG4_TX_RISING    0x00u
#define NTASI_TAS2764_TDM_CFG4_TX_FALLING   0x01u
#define NTASI_TAS2764_TDM_CFG4_TX_OFFSET_1  0x02u
#define NTASI_TAS2764_TDM_CFG4_TX_KEEPEN    0x10u

/* TDM_CFG5/6: bit6 enable, bits[5:0] slot */
#define NTASI_TAS2764_TDM_CFG5_VSNS_ENABLE  0x40u
#define NTASI_TAS2764_TDM_CFG6_ISNS_ENABLE  0x40u
#define NTASI_TAS2764_SENSE_SLOT_MASK       0x3Fu

/* DC_BLK0: playback HPF corner, bits[2:0] */
#define NTASI_TAS2764_DC_BLK0_HPF_MASK      0x07u
#define NTASI_TAS2764_HPF_DISABLED          0u
#define NTASI_TAS2764_HPF_2HZ               1u
#define NTASI_TAS2764_HPF_50HZ              2u
#define NTASI_TAS2764_HPF_100HZ             3u
#define NTASI_TAS2764_HPF_200HZ             4u
#define NTASI_TAS2764_HPF_400HZ             5u
#define NTASI_TAS2764_HPF_800HZ             6u

/* MISC_CFG1: bit5 OCE retry */
#define NTASI_TAS2764_MISC_CFG1_OCE_RETRY   0x20u

/* INT_CLK_CFG: bit2 clears the latched IRQ */
#define NTASI_TAS2764_INT_CLK_CFG_IRQZ_CLR  0x04u

/* -- SAFETY BOUNDS ------------------------------------------------------ */

/*
 * DVC (0x1a) is an attenuation: 0x00 == 0 dB (loudest), 0.5 dB per step,
 * 0xC9 (201) == chip maximum attenuation.
 */
#define NTASI_TAS2764_DVC_CHIP_MAX  0xC9u /* 201 */
#define NTASI_TAS2764_DVC_LOCKED    0xC8u /* 200, ~-100 dB: resting value */
#define NTASI_TAS2764_DVC_FLOOR     40u   /* 0x28, -20 dB: unprotected floor */
#define NTASI_TAS2764_DVC_STEP_CDB  50u   /* 0.5 dB/step */

/* CHNL_0 analog gain field ceiling (+18.5 dBV). */
#define NTASI_TAS2764_AMP_GAIN_MAX  15u

#define NTASI_TAS2764_DVC_FROM_HALF_DB(atten_half_db) ((uint8_t)(atten_half_db))

/*
 * Clamp a requested DVC register value into [max(dvc_floor, DVC_FLOOR),
 * DVC_CHIP_MAX].  Cannot return an unsafe value for any input.
 */
static inline uint8_t ntasi_tas2764_clamp_dvc_floor(unsigned int requested,
                                                    unsigned int dvc_floor)
{
    unsigned int floor = NTASI_TAS2764_DVC_FLOOR;

    if (dvc_floor > floor)
        floor = dvc_floor;
    if (floor > NTASI_TAS2764_DVC_CHIP_MAX)
        floor = NTASI_TAS2764_DVC_CHIP_MAX;
    if (requested > NTASI_TAS2764_DVC_CHIP_MAX)
        return (uint8_t)NTASI_TAS2764_DVC_CHIP_MAX;
    if (requested < floor)
        return (uint8_t)floor;
    return (uint8_t)requested;
}

/*
 * Convert a centi-dB ceiling (<= 0, 50 cdB/step) into a raw DVC register value
 * clamped to [max(dvc_floor, DVC_FLOOR), max(effective_floor, min(dvc_max,
 * DVC_CHIP_MAX))], rounding toward quieter attenuation and avoiding signed
 * overflow on INT32_MIN.
 */
static inline uint8_t ntasi_tas2764_dvc_for_ceiling_range(int32_t ceiling_cdb,
                                                          uint32_t dvc_floor,
                                                          uint32_t dvc_max)
{
    uint32_t min_dvc = (dvc_floor < NTASI_TAS2764_DVC_FLOOR)
                           ? NTASI_TAS2764_DVC_FLOOR
                           : dvc_floor;
    uint32_t cap = (dvc_max > NTASI_TAS2764_DVC_CHIP_MAX)
                       ? NTASI_TAS2764_DVC_CHIP_MAX
                       : dvc_max;
    uint64_t attenuation;
    uint64_t steps;

    if (min_dvc > NTASI_TAS2764_DVC_CHIP_MAX)
        min_dvc = NTASI_TAS2764_DVC_CHIP_MAX;
    if (cap < min_dvc)
        cap = min_dvc;
    if (ceiling_cdb >= 0)
        return (uint8_t)min_dvc;

    attenuation = (uint64_t)(-(int64_t)ceiling_cdb);
    steps = (attenuation + (NTASI_TAS2764_DVC_STEP_CDB - 1u)) /
            NTASI_TAS2764_DVC_STEP_CDB;
    if (steps < (uint64_t)min_dvc)
        steps = (uint64_t)min_dvc;
    if (steps > (uint64_t)cap)
        steps = (uint64_t)cap;
    return (uint8_t)steps;
}

#endif /* NTASI_COMMON_AUDIO_TAS2764_REGS_H */
