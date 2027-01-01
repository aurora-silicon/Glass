/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_CS42L84_CORE_H
#define NTASI_APPLE_CS42L84_CORE_H

/*
 * Cirrus Logic CS42L84 headphone-jack codec: register contract, clocking, the
 * ADC (headset microphone) capture path, and tip/ring jack detection.
 *
 * Clean reimplementation of the register numbers, field positions, magic values
 * and documented behaviour of the GPL-2.0 Linux driver
 * sound/soc/codecs/cs42l84.{c,h} at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  No code is copied; see LICENSES.md.
 * The idiom follows AppleTas2764Core: a flat list of (register, value) writes a
 * caller pushes over I2C, with no transport, no MMIO and no WDK dependency.
 *
 * ==========================================================================
 *                       WHAT IS ON THIS PART, ON J414s
 * ==========================================================================
 * VERIFIED from the pinned live ADT capture (sha256 93d96b4a...), asserted by
 * tools/verify-j414s-av-adt.py --section audio:
 *
 *   i2c2 = 0x39b048000, 7-bit address 0x4b, "audio-control,cs42l84"
 *   /arm-io/mca2/mca2a/audio-codec-output  2 TX ch (mask 0x3), 0 RX
 *   /arm-io/mca2/mca2b/audio-codec-input   0 TX,  1 RX ch (mask 0x1), 32-bit
 *   mca2b carries `internal-bclk-loopback` and ADMAC RX channel 11
 *   reset line  = pinctrl_nub pin 8      (J414s override; J314 used nub 4)
 *   interrupt   = pinctrl_ap  pin 59, level-low
 *
 * THE HEADSET MICROPHONE IS MONO.  One receive channel on ASP TX CH1.  This
 * contradicts the "stereo jack" intuition and it is first-hand ADT evidence,
 * not inference.
 *
 * ==========================================================================
 *                         SEPARATE OUTPUT AUDIT
 * ==========================================================================
 * The capture and jack-detection auditor rejects DAC and ASP output
 * programming. The separate headphone auditor accepts only the fixed stereo
 * RX route and attenuated output used by J316s.
 *
 * ==========================================================================
 *                       ADDRESSING (easy to get wrong)
 * ==========================================================================
 * Unlike the TAS2764, this part is NOT paged: it has a flat 16-bit register
 * address space with 8-bit values.  An I2C write is three bytes
 * (addr_hi, addr_lo, value) and a register read is a two-byte address write
 * followed by a one-byte read.  Do not reuse the TAS2764 page-select idiom.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../../common/audio/AppleCs42l84Regs.h"

/* -- write-script representation ---------------------------------------- */

struct ntasi_cs42l84_write {
    uint16_t reg;
    uint8_t  mask;  /* 0xff for a plain write; otherwise read-modify-write */
    uint8_t  value;
};

#define NTASI_CS42L84_MAX_SCRIPT 40u

enum ntasi_cs42l84_status {
    NTASI_CS42L84_OK = 0,
    NTASI_CS42L84_ERR_ARGUMENT = -1,
    NTASI_CS42L84_ERR_CAPACITY = -2,
    NTASI_CS42L84_ERR_RATE = -3,
    NTASI_CS42L84_ERR_WIDTH = -4,
    NTASI_CS42L84_ERR_BCLK = -5,
    NTASI_CS42L84_ERR_SAFETY = -6, /* the script would open an output path */
};

/* -- identity ----------------------------------------------------------- */

/*
 * Cirrus packs the device id across three consecutive bytes with the low
 * nibble of the third byte discarded:
 *   id = (b0 << 12) | (b1 << 4) | (b2 >> 4)
 * A CS42L84 answers 0x42a84.
 */
uint32_t ntasi_cs42l84_decode_devid(const uint8_t bytes[3]);

/* -- clocking ----------------------------------------------------------- */

struct ntasi_cs42l84_pll_params {
    uint32_t bclk;         /* the bit clock MCA will drive */
    uint8_t  use_pll;      /* 0 == take MCLK straight from BCLK */
    uint8_t  bclk_prediv;  /* CCM_CTL3.REFCLK_DIV */
    uint8_t  div_int;      /* PLL_DIV_INT */
    uint32_t div_frac;     /* PLL_DIV_FRAC0..2, 24-bit */
    uint8_t  mode;         /* PLL_CTL1.MODE */
    uint8_t  divout;       /* PLL_DIVOUT */
    uint32_t mclk_int;     /* the resulting internal MCLK */
};

#define NTASI_CS42L84_PLL_TABLE_LEN 7u
extern const struct ntasi_cs42l84_pll_params
    ntasi_cs42l84_pll_table[NTASI_CS42L84_PLL_TABLE_LEN];

/* Find the row for a bit clock, or NTASI_CS42L84_ERR_BCLK. */
int ntasi_cs42l84_pll_lookup(uint32_t bclk,
                             const struct ntasi_cs42l84_pll_params **out);

/* CCM_CTL1.MCLK_FREQ bucket for a row's internal MCLK. */
int ntasi_cs42l84_mclk_freq_bits(uint32_t mclk_int, uint8_t *out);

/* CCM_SAMP_RATE code for 44100/48000/88200/96000/176400/192000. */
int ntasi_cs42l84_samp_rate_code(uint32_t sample_rate, uint8_t *out);

/*
 * The FSYNC period registers.  fsync = bclk / sample_rate must be exact and
 * even; the value is split 7 bits (CTL2, shifted left by one) + 5 bits (CTL3).
 */
int ntasi_cs42l84_fsync_regs(uint32_t bclk, uint32_t sample_rate,
                             uint8_t *out_ctl2, uint8_t *out_ctl3);

/* -- the safety auditor ------------------------------------------------- */

/*
 * Refuse any script that would power, unmute or feed the headphone output.
 * Specifically: DAC_CTL1 with UNMUTE set, MSM_BLOCK_EN2 with the DAC bit set,
 * a non-zero ASP_RX_EN, a BUS_DAC_SRC that selects anything but blank, and any
 * write to DAC_CTL2 / the DAC channel volumes / HP volume other than the
 * zero-cross default this file's init emits.
 *
 * This is the same belt-and-braces idea as ntasi_tas2764_audit_script(): the
 * builders below cannot emit such a write, and the driver runs every script
 * through this anyway so a future edit cannot smuggle one past them.
 */
int ntasi_cs42l84_audit_script(const struct ntasi_cs42l84_write *writes,
                               size_t count);

/* Separate output auditor: accepts only the fixed stereo headphone RX route,
 * atomic FRZ_CTL-latched 0 dB unity-gain DAC volume, and DAC unmute. */
int ntasi_cs42l84_audit_headphone_script(const struct ntasi_cs42l84_write *writes,
                                         size_t count);

/* Full headphone playback start (framing + 0 dB DAC + ASP RX + PLL). */
int ntasi_cs42l84_build_headphone_start(struct ntasi_cs42l84_write *out,
                                        size_t capacity, size_t *out_count,
                                        size_t *out_split);

/* Incremental headphone enable when the 48 kHz / 3.072 MHz PLL is already active. */
int ntasi_cs42l84_build_headphone_enable(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count);

/* Silence and tear down the headphone DAC/ASP RX path (leaves ADC/PLL untouched). */
int ntasi_cs42l84_build_headphone_stop(struct ntasi_cs42l84_write *out,
                                       size_t capacity, size_t *out_count);

/* -- script builders ---------------------------------------------------- */

/*
 * Post-reset initialisation: park the clocking, put the ASP in I2S (not TDM)
 * mode, zero every channel's slot start, route SDOUT1 from the ADC, blank the
 * DAC sources, and set up tip/ring plug detection with the ring-sense
 * interrupts masked (they are only useful once a tip plug has been seen).
 *
 * Leaves the part with: no ADC, no DAC, no ASP, no BCLK, MCLK parked on the
 * internal RC oscillator.  Nothing is streaming and nothing is audible.
 */
int ntasi_cs42l84_build_init_script(struct ntasi_cs42l84_write *out,
                                    size_t capacity, size_t *out_count);

/*
 * Headset-type detection, phase 1: power HSBIAS to 2.7 V and the mic level
 * detector, then connect HSBIAS in the CTIA wiring and arm detect mode 3.
 * The caller must wait NTASI_CS42L84_HS_DETECT_SETTLE_US after the first
 * script and again after the second before reading HS_DET_STATUS2.
 */
int ntasi_cs42l84_build_hs_detect_phase1(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count);
int ntasi_cs42l84_build_hs_detect_phase2(struct ntasi_cs42l84_write *out,
                                         size_t capacity, size_t *out_count);

enum ntasi_cs42l84_hs_type {
    NTASI_CS42L84_HS_NONE = 0,       /* nothing plugged in */
    NTASI_CS42L84_HS_HEADPHONE = 1,  /* three-pole plug: no microphone */
    NTASI_CS42L84_HS_HEADSET = 2,    /* four-pole plug: microphone present */
};

/*
 * Decode HS_DET_STATUS2[1:0] after phase 2.  0b10 ("load") is a microphone;
 * 0b00 (open) and 0b11 (shorted) are a bare headphone.  Returns whether the
 * caller must also drop HSBIAS back to 0 V, which is exactly the open/shorted
 * case.
 */
enum ntasi_cs42l84_hs_type ntasi_cs42l84_hs_type_from_status(uint8_t status,
                                                             bool *out_drop_bias);

/* Undo the detection dance: HSBIAS to 0 V, detect mode 0, HSBIAS disconnected. */
int ntasi_cs42l84_build_hs_revert(struct ntasi_cs42l84_write *out,
                                  size_t capacity, size_t *out_count);

/* Tip and ring plug state out of TSRS_PLUG_STATUS. */
uint8_t ntasi_cs42l84_tip_state(uint8_t plug_status);
uint8_t ntasi_cs42l84_ring_state(uint8_t plug_status);

/* Value for TSRS_PLUG_INT_MASK: true masks the ring-sense interrupts. */
uint8_t ntasi_cs42l84_int_mask_value(bool mask_ring_sense);

struct ntasi_cs42l84_capture_params {
    uint32_t sample_rate;  /* 44100 / 48000 / 88200 / 96000 */
    uint32_t sample_width; /* bits per sample in the TDM slot: 16 / 24 / 32 */
    uint32_t bclk;         /* the bit clock MCA drives, e.g. 64 * rate */
    uint8_t  pga_gain;     /* 0..24, clamped */
    uint8_t  preamp_gain;  /* 0..2, clamped */
    bool     hpf_enable;   /* ADC high-pass, on by default */
};

/*
 * Everything needed to make the microphone stream, in one script:
 *   sample rate, ASP TX CH1 width and slot start, ADC gains and HPF,
 *   SDOUT1 <- ADC routing, ADC + BUS + ASP block enables, BCLK enable,
 *   ASP TX CH1 enable, and the PLL/CCM sequence for `bclk`.
 *
 * NOTE the ordering constraint the part documents and this builder honours:
 * REFCLK must be enabled and the PLL locked BEFORE MCLK_SRC is switched to it,
 * and the caller must poll PLL_LOCK_STATUS between the two halves.  The script
 * is therefore returned in two parts; see ntasi_cs42l84_capture_split_index().
 */
int ntasi_cs42l84_build_capture_start(const struct ntasi_cs42l84_capture_params *p,
                                      struct ntasi_cs42l84_write *out,
                                      size_t capacity, size_t *out_count,
                                      size_t *out_split);

/* Stop: disable ASP TX, the ADC and the blocks, park MCLK on the RCO, and
 * stop the PLL.  Safe to run at any time. */
int ntasi_cs42l84_build_capture_stop(struct ntasi_cs42l84_write *out,
                                     size_t capacity, size_t *out_count);

/* Incremental capture enable/disable when the 48 kHz / 3.072 MHz PLL is shared
 * with active headphone playback. */
int ntasi_cs42l84_build_capture_enable(const struct ntasi_cs42l84_capture_params *p,
                                       struct ntasi_cs42l84_write *out,
                                       size_t capacity, size_t *out_count);
int ntasi_cs42l84_build_capture_disable(struct ntasi_cs42l84_write *out,
                                        size_t capacity, size_t *out_count);

#endif /* NTASI_APPLE_CS42L84_CORE_H */
