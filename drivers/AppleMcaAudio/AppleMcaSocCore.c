/* SPDX-License-Identifier: MIT */
/*
 * Explicit per-SoC hardware descriptor table and fail-closed resolver for
 * AppleMcaAudio.  Host-testable pure-C seam (no WDK headers, no MMIO).
 */

#include "AppleMcaSocCore.h"

#include <string.h>

bool ntasi_mca_soc_requires_t6000_dart(uint32_t soc_id)
{
    return soc_id == NTASI_MCA_SOC_ID_T6000 ||
           soc_id == NTASI_MCA_SOC_ID_T6001 ||
           soc_id == NTASI_MCA_SOC_ID_T6002;
}

static bool soc_same_family(uint32_t a, uint32_t b)
{
    if (a == b)
        return true;
    if ((a == NTASI_MCA_SOC_ID_T6020 || a == NTASI_MCA_SOC_ID_T6021 ||
         a == NTASI_MCA_SOC_ID_T6022) &&
        (b == NTASI_MCA_SOC_ID_T6020 || b == NTASI_MCA_SOC_ID_T6021 ||
         b == NTASI_MCA_SOC_ID_T6022)) {
        return true;
    }
    if ((a == NTASI_MCA_SOC_ID_T6031 || a == NTASI_MCA_SOC_ID_T6034) &&
        (b == NTASI_MCA_SOC_ID_T6031 || b == NTASI_MCA_SOC_ID_T6034)) {
        return true;
    }
    return false;
}

static void fill_t8103(struct ntasi_mca_soc_desc *d)
{
    d->soc_id = NTASI_MCA_SOC_ID_T8103;
    d->is_t8103 = true;
    d->pmgr_skip_below_base = false;
    d->pmgr_window_base_offset = 0u;

    d->power_up_chain[0] = NTASI_MCA_SOC_T8103_PS_SIO_BUSIF;
    d->power_up_chain[1] = NTASI_MCA_SOC_T8103_PS_SIO;
    d->power_up_chain[2] = NTASI_MCA_SOC_T8103_PS_AUDIO_P;
    d->power_up_chain[3] = NTASI_MCA_SOC_T8103_PS_SIO_ADMA;
    d->power_up_chain[4] = NTASI_MCA_SOC_T8103_PS_I2C1;
    d->power_up_chain[5] = NTASI_MCA_SOC_T8103_PS_I2C3;
    d->power_up_count = 6u;

    d->power_down_chain[0] = NTASI_MCA_SOC_T8103_PS_I2C3;
    d->power_down_chain[1] = NTASI_MCA_SOC_T8103_PS_I2C1;
    d->power_down_chain[2] = NTASI_MCA_SOC_T8103_PS_SIO_ADMA;
    d->power_down_count = 3u;

    d->ps_mca[0] = NTASI_MCA_SOC_T8103_PS_MCA0;
    d->ps_mca[1] = NTASI_MCA_SOC_T8103_PS_MCA1;
    d->ps_mca[2] = NTASI_MCA_SOC_T8103_PS_MCA2;
    d->ps_mca[3] = NTASI_MCA_SOC_T8103_PS_MCA3;
    d->ps_mca_count = 4u;
    d->ps_i2c2 = NTASI_MCA_SOC_T8103_PS_I2C2;

    d->nco_ref_hz = NTASI_NCO_T8103_REF_HZ;
    d->dart_kind = NTASI_MCA_DART_T8020;
    d->dart_bank_count = 1u;
    d->dart_bank_stride = 0u;
    d->dma_max_physical = NTASI_MCA_SOC_DMA_MAX_PHYSICAL;
    d->dma_non_cached = true;

    d->speaker_sdz_gpio_valid = true;
    d->speaker_sdz_gpio = NTASI_MCA_SOC_T8103_GPIO_SPKR_RESET;
    /* J313 (T8103) uses a different jack codec path; no CS42L84 NUB reset pin. */
    d->jack_reset_nub_gpio_valid = false;
}

static void fill_j316s(struct ntasi_mca_soc_desc *d)
{
    d->soc_id = NTASI_MCA_SOC_ID_T6000;
    d->is_j316s = true;
    d->pmgr_skip_below_base = true;
    d->skip_power_down = true;
    d->pmgr_window_base_offset = 0u;

    d->power_up_chain[0] = NTASI_MCA_SOC_J316S_PS_SIO;
    d->power_up_chain[1] = NTASI_MCA_SOC_J316S_PS_AUDIO_P;
    d->power_up_chain[2] = NTASI_MCA_SOC_J316S_PS_SIO_ADMA;
    d->power_up_chain[3] = NTASI_MCA_SOC_J316S_PS_SPI_P;
    d->power_up_chain[4] = NTASI_MCA_SOC_J316S_PS_UART_P;
    d->power_up_chain[5] = NTASI_MCA_SOC_J316S_PS_SIO_CPU;
    d->power_up_count = 6u;
    d->power_down_count = 0u;

    d->ps_mca[0] = NTASI_MCA_SOC_J316S_PS_MCA0;
    d->ps_mca[1] = NTASI_MCA_SOC_J316S_PS_MCA0 + 8u;
    d->ps_mca[2] = NTASI_MCA_SOC_J316S_PS_MCA0 + 16u;
    d->ps_mca_count = 3u;
    d->ps_i2c2 = NTASI_MCA_SOC_J316S_PS_I2C2;

    d->nco_ref_hz = NTASI_NCO_J414S_REF_HZ;
    d->dart_kind = NTASI_MCA_DART_T6000_DUAL_BANK;
    d->dart_bank_count = NTASI_MCA_SOC_J316S_DART_BANKS;
    d->dart_bank_stride = NTASI_MCA_SOC_J316S_DART_STRIDE;
    d->dma_max_physical = NTASI_MCA_SOC_T6000_DMA_MAX_PHYSICAL;
    d->dma_non_cached = false;

    d->speaker_sdz_gpio_valid = true;
    d->speaker_sdz_gpio = NTASI_MCA_SOC_J316S_GPIO_SPEAKER_SDZ;
    d->jack_reset_nub_gpio_valid = true;
    d->jack_reset_nub_gpio = NTASI_MCA_SOC_J316S_GPIO_JACK_RESET;
}

static void fill_t602x(struct ntasi_mca_soc_desc *d, uint32_t soc_id)
{
    d->soc_id = soc_id;
    d->pmgr_skip_below_base = true;
    d->pmgr_window_base_offset = 0u;

    d->power_up_chain[0] = NTASI_MCA_SOC_T602X_PS_SIO;
    d->power_up_chain[1] = NTASI_MCA_SOC_T602X_PS_AUDIO_P;
    d->power_up_chain[2] = NTASI_MCA_SOC_T602X_PS_SIO_ADMA;
    d->power_up_chain[3] = NTASI_MCA_SOC_T602X_PS_I2C1;
    d->power_up_chain[4] = NTASI_MCA_SOC_T602X_PS_I2C3;
    d->power_up_count = 5u;

    d->power_down_chain[0] = NTASI_MCA_SOC_T602X_PS_I2C3;
    d->power_down_chain[1] = NTASI_MCA_SOC_T602X_PS_I2C1;
    d->power_down_chain[2] = NTASI_MCA_SOC_T602X_PS_SIO_ADMA;
    d->power_down_count = 3u;

    d->ps_mca[0] = NTASI_MCA_SOC_T602X_PS_MCA0;
    d->ps_mca[1] = NTASI_MCA_SOC_T602X_PS_MCA1;
    d->ps_mca[2] = NTASI_MCA_SOC_T602X_PS_MCA2;
    d->ps_mca_count = 3u;
    d->ps_i2c2 = NTASI_MCA_SOC_T602X_PS_I2C2;

    d->nco_ref_hz = NTASI_NCO_J414S_REF_HZ;
    d->dart_kind = NTASI_MCA_DART_T8110;
    d->dart_bank_count = 1u;
    d->dart_bank_stride = 0u;
    d->dma_max_physical = NTASI_MCA_SOC_DMA_MAX_PHYSICAL;
    d->dma_non_cached = false;

    d->speaker_sdz_gpio_valid = true;
    d->speaker_sdz_gpio = NTASI_MCA_SOC_T602X_GPIO_SPEAKER_SDZ;
    d->jack_reset_nub_gpio_valid = true;
    d->jack_reset_nub_gpio = NTASI_MCA_SOC_T602X_GPIO_JACK_RESET;
}

static void fill_t6030(struct ntasi_mca_soc_desc *d)
{
    d->soc_id = NTASI_MCA_SOC_ID_T6030;
    d->is_t6030 = true;
    d->pmgr_skip_below_base = true;
    d->pmgr_window_base_offset = NTASI_MCA_SOC_T6030_PMGR_WINDOW_OFF;

    d->power_up_chain[0] = NTASI_MCA_SOC_T6030_PS_SIO;
    d->power_up_chain[1] = NTASI_MCA_SOC_T6030_PS_AUDIO_P;
    d->power_up_chain[2] = NTASI_MCA_SOC_T6030_PS_SIO_ADMA;
    d->power_up_chain[3] = NTASI_MCA_SOC_T6030_PS_I2C1;
    d->power_up_chain[4] = NTASI_MCA_SOC_T6030_PS_I2C3;
    d->power_up_count = 5u;

    d->power_down_chain[0] = NTASI_MCA_SOC_T6030_PS_I2C3;
    d->power_down_chain[1] = NTASI_MCA_SOC_T6030_PS_I2C1;
    d->power_down_chain[2] = NTASI_MCA_SOC_T6030_PS_SIO_ADMA;
    d->power_down_count = 3u;

    d->ps_mca[0] = NTASI_MCA_SOC_T6030_PS_MCA0;
    d->ps_mca[1] = NTASI_MCA_SOC_T6030_PS_MCA1;
    d->ps_mca[2] = NTASI_MCA_SOC_T6030_PS_MCA2;
    d->ps_mca_count = 3u;
    d->ps_i2c2 = NTASI_MCA_SOC_T6030_PS_I2C2;

    d->nco_ref_hz = NTASI_MCA_SOC_T6030_NCO_REF_HZ;
    d->dart_kind = NTASI_MCA_DART_T8110;
    d->dart_bank_count = 1u;
    d->dart_bank_stride = 0u;
    d->dma_max_physical = NTASI_MCA_SOC_DMA_MAX_PHYSICAL;
    d->dma_non_cached = false;

    d->speaker_sdz_gpio_valid = true;
    d->speaker_sdz_gpio = NTASI_MCA_SOC_T6030_GPIO_SPEAKER_SDZ;
    d->jack_reset_nub_gpio_valid = true;
    d->jack_reset_nub_gpio = NTASI_MCA_SOC_T6030_GPIO_JACK_RESET;
}

static void fill_t6031(struct ntasi_mca_soc_desc *d, uint32_t soc_id)
{
    d->soc_id = soc_id;
    d->is_t6031 = true;
    d->pmgr_skip_below_base = true;
    d->pmgr_window_base_offset = NTASI_MCA_SOC_T6031_PMGR_WINDOW_OFF;

    d->power_up_chain[0] = NTASI_MCA_SOC_T6031_PS_SIO;
    d->power_up_chain[1] = NTASI_MCA_SOC_T6031_PS_AUDIO_P;
    d->power_up_chain[2] = NTASI_MCA_SOC_T6031_PS_SIO_ADMA;
    d->power_up_chain[3] = NTASI_MCA_SOC_T6031_PS_I2C1;
    d->power_up_chain[4] = NTASI_MCA_SOC_T6031_PS_I2C3;
    d->power_up_count = 5u;

    d->power_down_chain[0] = NTASI_MCA_SOC_T6031_PS_I2C3;
    d->power_down_chain[1] = NTASI_MCA_SOC_T6031_PS_I2C1;
    d->power_down_chain[2] = NTASI_MCA_SOC_T6031_PS_SIO_ADMA;
    d->power_down_count = 3u;

    d->ps_mca[0] = NTASI_MCA_SOC_T6031_PS_MCA0;
    d->ps_mca[1] = NTASI_MCA_SOC_T6031_PS_MCA1;
    d->ps_mca[2] = NTASI_MCA_SOC_T6031_PS_MCA2;
    d->ps_mca_count = 3u;
    d->ps_i2c2 = NTASI_MCA_SOC_T6031_PS_I2C2;

    d->nco_ref_hz = NTASI_MCA_SOC_T6031_NCO_REF_HZ;
    d->dart_kind = NTASI_MCA_DART_T8110;
    d->dart_bank_count = 1u;
    d->dart_bank_stride = 0u;
    d->dma_max_physical = NTASI_MCA_SOC_DMA_MAX_PHYSICAL;
    d->dma_non_cached = false;

    d->speaker_sdz_gpio_valid = true;
    d->speaker_sdz_gpio = NTASI_MCA_SOC_T6031_GPIO_SPEAKER_SDZ;
    d->jack_reset_nub_gpio_valid = true;
    d->jack_reset_nub_gpio = NTASI_MCA_SOC_T6031_GPIO_JACK_RESET;
}

static int resolve_from_explicit_dsd(uint32_t soc_id,
                                     const struct ntasi_mca_soc_inputs *in,
                                     struct ntasi_mca_soc_desc *d)
{
    uint32_t i;
    uint32_t mca_count = 0u;

    /* T6000 / T6001 / T6002 must NEVER be pointed at T8110/T8020 DART regs. */
    if (ntasi_mca_soc_requires_t6000_dart(soc_id) &&
        in->dsd_dart_kind != 0u &&
        in->dsd_dart_kind != (uint32_t)NTASI_MCA_DART_T6000_DUAL_BANK) {
        return NTASI_MCA_SOC_ERR_CONFLICT;
    }

    /* All core PMGR domains, cluster 0 PMGR, NCO ref clock, and DART kind must
     * be explicitly supplied; reject any partial _DSD descriptor set. */
    if (in->dsd_ps_sio == 0u || in->dsd_ps_audio_p == 0u ||
        in->dsd_ps_sio_adma == 0u || in->dsd_ps_i2c1 == 0u ||
        in->dsd_ps_i2c3 == 0u || in->dsd_ps_mca[0] == 0u ||
        in->nco_ref_hz == 0u) {
        return NTASI_MCA_SOC_ERR_UNSUPPORTED;
    }

    if (in->dsd_dart_kind != (uint32_t)NTASI_MCA_DART_T8020 &&
        in->dsd_dart_kind != (uint32_t)NTASI_MCA_DART_T6000_DUAL_BANK &&
        in->dsd_dart_kind != (uint32_t)NTASI_MCA_DART_T8110) {
        return NTASI_MCA_SOC_ERR_UNSUPPORTED;
    }

    if (in->dsd_dart_kind == (uint32_t)NTASI_MCA_DART_T6000_DUAL_BANK) {
        const size_t min_bank_tail = 0x4000u;
        size_t bank_count = (size_t)in->dsd_dart_bank_count;
        size_t stride = (size_t)in->dsd_dart_bank_stride;

        if (bank_count == 0u ||
            bank_count > NTASI_MCA_SOC_MAX_T6000_DART_BANKS ||
            stride < 0x4000u ||
            (stride & 0xFFFu) != 0u ||
            (bank_count - 1u) > ((size_t)UINT32_MAX - min_bank_tail) / stride) {
            return NTASI_MCA_SOC_ERR_UNSUPPORTED;
        }
    }

    d->soc_id = soc_id;
    d->from_explicit_dsd = true;
    d->pmgr_skip_below_base = true;
    d->pmgr_window_base_offset = in->pmgr_window_base_present ? in->pmgr_window_base : 0u;

    d->power_up_chain[0] = in->dsd_ps_sio;
    d->power_up_chain[1] = in->dsd_ps_audio_p;
    d->power_up_chain[2] = in->dsd_ps_sio_adma;
    d->power_up_chain[3] = in->dsd_ps_i2c1;
    d->power_up_chain[4] = in->dsd_ps_i2c3;
    d->power_up_count = 5u;

    d->power_down_chain[0] = in->dsd_ps_i2c3;
    d->power_down_chain[1] = in->dsd_ps_i2c1;
    d->power_down_chain[2] = in->dsd_ps_sio_adma;
    d->power_down_count = 3u;

    for (i = 0u; i < NTASI_MCA_SOC_MAX_CLUSTERS; i++) {
        d->ps_mca[i] = in->dsd_ps_mca[i];
        if (in->dsd_ps_mca[i] != 0u)
            mca_count = i + 1u;
    }
    d->ps_mca_count = mca_count;
    d->ps_i2c2 = in->dsd_ps_i2c2;
    d->nco_ref_hz = in->nco_ref_hz;

    d->dart_kind = (enum ntasi_mca_dart_kind)in->dsd_dart_kind;
    if (d->dart_kind == NTASI_MCA_DART_T6000_DUAL_BANK) {
        d->dart_bank_count = in->dsd_dart_bank_count;
        d->dart_bank_stride = in->dsd_dart_bank_stride;
        d->dma_max_physical = NTASI_MCA_SOC_T6000_DMA_MAX_PHYSICAL;
        d->dma_non_cached = false;
    } else if (d->dart_kind == NTASI_MCA_DART_T8020) {
        d->dart_bank_count = 1u;
        d->dart_bank_stride = 0u;
        d->dma_max_physical = NTASI_MCA_SOC_DMA_MAX_PHYSICAL;
        d->dma_non_cached = true;
    } else {
        d->dart_bank_count = 1u;
        d->dart_bank_stride = 0u;
        d->dma_max_physical = NTASI_MCA_SOC_DMA_MAX_PHYSICAL;
        d->dma_non_cached = false;
    }

    if (in->speaker_sdz_gpio_present) {
        d->speaker_sdz_gpio_valid = true;
        d->speaker_sdz_gpio = in->speaker_sdz_gpio;
    }
    if (in->jack_reset_nub_gpio_present) {
        d->jack_reset_nub_gpio_valid = true;
        d->jack_reset_nub_gpio = in->jack_reset_nub_gpio;
    }
    return NTASI_MCA_SOC_OK;
}

int ntasi_mca_soc_resolve(const struct ntasi_mca_soc_inputs *in,
                          struct ntasi_mca_soc_desc *out)
{
    uint32_t acpi_soc;
    uint32_t effective_soc;
    struct ntasi_mca_soc_desc desc;

    if (in == NULL || out == NULL)
        return NTASI_MCA_SOC_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));
    memset(&desc, 0, sizeof(desc));

    /* Reconcile ntasp,audio-soc-id vs ntasp,mca-soc. */
    if (in->acpi_audio_soc_id != 0u && in->acpi_mca_soc_id != 0u &&
        !soc_same_family(in->acpi_audio_soc_id, in->acpi_mca_soc_id)) {
        return NTASI_MCA_SOC_ERR_CONFLICT;
    }
    acpi_soc = (in->acpi_audio_soc_id != 0u) ? in->acpi_audio_soc_id
                                             : in->acpi_mca_soc_id;

    /* Reconcile ACPI SoC ID vs live ADT chip-id. */
    if (acpi_soc != 0u && in->adt_chip_id != 0u &&
        !soc_same_family(acpi_soc, in->adt_chip_id)) {
        return NTASI_MCA_SOC_ERR_CONFLICT;
    }

    effective_soc = (in->adt_chip_id != 0u) ? in->adt_chip_id : acpi_soc;
    if (effective_soc == 0u) {
        /* Never guess a SoC or fall back to J414s when both ADT and ACPI are
         * silent (e.g. T8103 and T8112 both expose 6 MCA clusters). */
        return NTASI_MCA_SOC_ERR_UNSUPPORTED;
    }

    if (effective_soc == NTASI_MCA_SOC_ID_T8103) {
        fill_t8103(&desc);
    } else if (effective_soc == NTASI_MCA_SOC_ID_T6000 && in->j316s_contract_valid) {
        fill_j316s(&desc);
    } else if (effective_soc == NTASI_MCA_SOC_ID_T6020 ||
               effective_soc == NTASI_MCA_SOC_ID_T6021 ||
               effective_soc == NTASI_MCA_SOC_ID_T6022) {
        fill_t602x(&desc, effective_soc);
    } else if (effective_soc == NTASI_MCA_SOC_ID_T6030) {
        fill_t6030(&desc);
    } else if (effective_soc == NTASI_MCA_SOC_ID_T6031 ||
               effective_soc == NTASI_MCA_SOC_ID_T6034) {
        fill_t6031(&desc, effective_soc);
    } else {
        int rc = resolve_from_explicit_dsd(effective_soc, in, &desc);
        if (rc != NTASI_MCA_SOC_OK)
            return rc;
        *out = desc;
        return NTASI_MCA_SOC_OK;
    }

    /* Apply optional per-board _DSD overrides for verified static SoCs. */
    if (!desc.is_t8103 && !desc.is_j316s) {
        if (in->pmgr_window_base_present)
            desc.pmgr_window_base_offset = in->pmgr_window_base;
        if (in->nco_ref_hz != 0u) {
            /* Guard against older J514s/J516c SSDTs carrying the J414s 1068 MHz
             * value; T6030/T6031 NCO reference clock is 900 MHz. */
            if (!((desc.is_t6030 || desc.is_t6031) &&
                  in->nco_ref_hz == NTASI_NCO_J414S_REF_HZ)) {
                desc.nco_ref_hz = in->nco_ref_hz;
            }
        }
        if (in->speaker_sdz_gpio_present) {
            desc.speaker_sdz_gpio_valid = true;
            desc.speaker_sdz_gpio = in->speaker_sdz_gpio;
        }
        if (in->jack_reset_nub_gpio_present) {
            desc.jack_reset_nub_gpio_valid = true;
            desc.jack_reset_nub_gpio = in->jack_reset_nub_gpio;
        }
    }

    *out = desc;
    return NTASI_MCA_SOC_OK;
}

uint32_t ntasi_mca_soc_ps_for_cluster(const struct ntasi_mca_soc_desc *desc,
                                      uint32_t cluster)
{
    if (desc == NULL || cluster >= desc->ps_mca_count ||
        cluster >= NTASI_MCA_SOC_MAX_CLUSTERS) {
        return 0u;
    }
    return desc->ps_mca[cluster];
}
