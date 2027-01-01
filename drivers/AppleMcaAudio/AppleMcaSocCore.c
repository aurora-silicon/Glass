/* SPDX-License-Identifier: MIT */
/*
 * Explicit per-SoC hardware descriptor table and fail-closed resolver for
 * AppleMcaAudio.  Host-testable pure-C seam (no WDK headers, no MMIO).
 */

#include "AppleMcaSocCore.h"
#include "../../common/adt/AppleAdtCore.h"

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
    } else if ((effective_soc == NTASI_MCA_SOC_ID_T6000 ||
                effective_soc == NTASI_MCA_SOC_ID_T6001) &&
               in->j316s_contract_valid) {
        fill_j316s(&desc);
        desc.soc_id = effective_soc;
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

/* ======================================================================== */
/*  Live ADT Shared GPIO / PMGR / Amp-Count Discovery                       */
/* ======================================================================== */

static bool mca_adt_root_valid(const uint8_t *buf, uint32_t size)
{
    uint32_t n_props, n_children, cursor, i;
    bool found_root_name = false;

    if (buf == NULL || size < 64u)
        return false;

    n_props = AppleAdtRd32(buf + 0u);
    n_children = AppleAdtRd32(buf + 4u);
    if (n_props == 0u || n_props > 512u || n_children > 512u)
        return false;

    cursor = 8u;
    for (i = 0u; i < n_props; i++) {
        const char *p_name;
        uint32_t p_size, p_aligned;

        if (size - cursor < 36u)
            return false;
        p_name = (const char *)(buf + cursor);
        p_size = AppleAdtRd32(buf + cursor + 32u) & 0x7FFFFFFFu;
        if (p_size > size - (cursor + 36u))
            return false;
        p_aligned = (p_size + 3u) & ~3u;
        if (p_aligned < p_size || p_aligned > size - (cursor + 36u))
            return false;
        if (AppleAdtStrEq(p_name, 32u, "name")) {
            found_root_name =
                (AppleAdtStrEq((const char *)(buf + cursor + 36u), p_size, "device-tree") != 0);
        }
        cursor += 36u + p_aligned;
    }
    return found_root_name;
}

struct mca_adt_bases_ctx {
    struct ntasi_mca_adt_shared_bases *out;
    APPLE_ADT_ARMIO_ROOT               root;
    APPLE_ADT_PMGR_BANKS               pmgr;
    bool                               ap_gpio_reg_valid;
    uint64_t                           ap_gpio_bus;
    uint64_t                           ap_gpio_size;
    bool                               nub_gpio_reg_valid;
    uint64_t                           nub_gpio_bus;
    uint64_t                           nub_gpio_size;
    const uint8_t                     *pmgr_ps_regs;
    uint32_t                           pmgr_ps_regs_size;
    const uint8_t                     *pmgr_devices;
    uint32_t                           pmgr_devices_size;
    uint32_t                           audio_gate_id;
    uint32_t                           audio_gate_prio; /* 3=admac-sio, 2=mca-switch, 1=sio */
};

static int mca_adt_bases_cb(const char *const *path,
                            const uint32_t *path_len,
                            uint32_t depth,
                            const char *prop_name,
                            const uint8_t *prop_val,
                            uint32_t prop_size,
                            uint32_t prop_raw_size,
                            void *user_ctx)
{
    struct mca_adt_bases_ctx *ctx = (struct mca_adt_bases_ctx *)user_ctx;
    struct ntasi_mca_adt_shared_bases *out = ctx->out;

    (void)prop_raw_size;

    if (depth == 0u)
        return 1;

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&ctx->root, path, path_len, depth,
                                          prop_name, prop_val, prop_size);
        return 1;
    }

    if (depth < 2u || !AppleAdtStrEq(path[1], path_len[1], "arm-io"))
        return 1;

    if (depth == 2u) {
        if ((AppleAdtStrEq(path[2], path_len[2], "gpio") ||
             AppleAdtStrEq(path[2], path_len[2], "gpio0")) &&
            !ctx->ap_gpio_reg_valid &&
            AppleAdtStrEq(prop_name, 32u, "reg") && prop_size >= 16u) {
            ctx->ap_gpio_bus = AppleAdtRd64(prop_val + 0u);
            ctx->ap_gpio_size = AppleAdtRd64(prop_val + 8u);
            ctx->ap_gpio_reg_valid = (ctx->ap_gpio_size >= 0x4000ULL);
        } else if ((AppleAdtStrEq(path[2], path_len[2], "nub-gpio") ||
                    AppleAdtStrEq(path[2], path_len[2], "nub-gpio0")) &&
                   !ctx->nub_gpio_reg_valid &&
                   AppleAdtStrEq(prop_name, 32u, "reg") && prop_size >= 16u) {
            ctx->nub_gpio_bus = AppleAdtRd64(prop_val + 0u);
            ctx->nub_gpio_size = AppleAdtRd64(prop_val + 8u);
            ctx->nub_gpio_reg_valid = (ctx->nub_gpio_size >= 0x4000ULL);
        } else if (AppleAdtStrEq(path[2], path_len[2], "pmgr")) {
            AppleAdtHandlePmgrProp(&ctx->pmgr, prop_name, prop_val, prop_size);
            if (AppleAdtStrEq(prop_name, 32u, "ps-regs") && prop_size >= 12u) {
                ctx->pmgr_ps_regs = prop_val;
                ctx->pmgr_ps_regs_size = prop_size;
            } else if (AppleAdtStrEq(prop_name, 32u, "devices") && prop_size >= 48u) {
                ctx->pmgr_devices = prop_val;
                ctx->pmgr_devices_size = prop_size;
            }
        } else if (AppleAdtStrEq(prop_name, 32u, "clock-gates") && prop_size >= 4u) {
            uint32_t prio = 0u;
            if (AppleAdtStrEq(path[2], path_len[2], "admac-sio"))
                prio = 3u;
            else if (AppleAdtStrEq(path[2], path_len[2], "mca-switch"))
                prio = 2u;
            else if (AppleAdtStrEq(path[2], path_len[2], "sio"))
                prio = 1u;
            if (prio > ctx->audio_gate_prio) {
                uint32_t g = AppleAdtRd32(prop_val);
                if (g > 0u && g <= 0xFFFFu) {
                    ctx->audio_gate_id = g;
                    ctx->audio_gate_prio = prio;
                }
            }
        } else if (AppleAdtStrEq(path[2], path_len[2], "i2c1") ||
                   AppleAdtStrEq(path[2], path_len[2], "i2c3")) {
            out->codec_bus_seen = true;
        }
        return 1;
    }

    if (depth == 3u &&
        (AppleAdtStrEq(path[2], path_len[2], "i2c1") ||
         AppleAdtStrEq(path[2], path_len[2], "i2c3"))) {
        out->codec_bus_seen = true;
        if (AppleAdtStrEq(prop_name, 32u, "compatible")) {
            if (AppleAdtCompatListContains(prop_val, prop_size, "audio-control,sn012776") ||
                AppleAdtCompatListContains(prop_val, prop_size, "audio-control,tas2764")) {
                out->sn012776_count++;
            } else if (AppleAdtCompatListContains(prop_val, prop_size, "audio-control,tas5770")) {
                out->tas5770_count++;
            }
        }
    }

    return 1;
}

static bool mca_resolve_pmgr_bank_from_gate(const struct mca_adt_bases_ctx *ctx,
                                            uint64_t *out_pa,
                                            uint64_t *out_size)
{
    uint32_t dev_count, ps_count, d;

    if (ctx->audio_gate_id == 0u ||
        ctx->pmgr_ps_regs == NULL || ctx->pmgr_ps_regs_size < 12u ||
        ctx->pmgr_devices == NULL || ctx->pmgr_devices_size < 48u ||
        ctx->pmgr.RegCount == 0u) {
        return false;
    }

    dev_count = ctx->pmgr_devices_size / 48u;
    ps_count = ctx->pmgr_ps_regs_size / 12u;
    for (d = 0u; d < dev_count; d++) {
        const uint8_t *e = ctx->pmgr_devices + (size_t)d * 48u;
        uint16_t id2 = (uint16_t)((uint32_t)e[26] | ((uint32_t)e[27] << 8));
        uint8_t flags = e[0];
        uint8_t psreg_idx = e[11];

        if (id2 != (uint16_t)ctx->audio_gate_id)
            continue;
        if ((flags & 0x10u) != 0u || (uint32_t)psreg_idx >= ps_count)
            return false;

        {
            const uint8_t *pe = ctx->pmgr_ps_regs + (size_t)psreg_idx * 12u;
            uint32_t reg_idx = AppleAdtRd32(pe + 0u);
            uint32_t off = AppleAdtRd32(pe + 4u);
            uint64_t bus, sz, pa;

            if (reg_idx >= ctx->pmgr.RegCount)
                return false;
            bus = ctx->pmgr.RegBus[reg_idx];
            sz = ctx->pmgr.RegSize[reg_idx];
            if (sz < 0x1000ULL || (uint64_t)off >= sz)
                return false;
            pa = AppleAdtTranslateArmIoAddr(ctx->root.Ranges, ctx->root.RangeCount, bus, sz);
            if (pa == 0ULL || ((pa + (uint64_t)off) & 0xFFFULL) != 0ULL)
                return false;
            *out_pa = pa + (uint64_t)off;
            *out_size = sz - (uint64_t)off;
            return true;
        }
    }
    return false;
}

bool ntasi_mca_adt_parse_shared_bases(const uint8_t *adt_bytes,
                                      uint32_t adt_size,
                                      struct ntasi_mca_adt_shared_bases *out)
{
    struct mca_adt_bases_ctx ctx;
    int walk_ok;

    if (out == NULL)
        return false;
    memset(out, 0, sizeof(*out));

    if (!mca_adt_root_valid(adt_bytes, adt_size))
        return false;

    memset(&ctx, 0, sizeof(ctx));
    ctx.out = out;
    walk_ok = AppleAdtWalkProps(adt_bytes, adt_size, mca_adt_bases_cb, &ctx);

    out->chip_id = AppleAdtRootChipId(&ctx.root);
    out->walk_complete = (walk_ok != 0);

    if (ctx.ap_gpio_reg_valid && ctx.root.RangeCount > 0u) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(
            ctx.root.Ranges, ctx.root.RangeCount, ctx.ap_gpio_bus, ctx.ap_gpio_size);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->ap_gpio_base = pa;
            out->ap_gpio_size = ctx.ap_gpio_size;
            out->ap_gpio_valid = true;
        }
    }

    if (ctx.nub_gpio_reg_valid && ctx.root.RangeCount > 0u) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(
            ctx.root.Ranges, ctx.root.RangeCount, ctx.nub_gpio_bus, ctx.nub_gpio_size);
        if (pa != 0ULL && (pa & 0x3FFFULL) == 0ULL) {
            out->nub_gpio_base = pa;
            out->nub_gpio_size = ctx.nub_gpio_size;
            out->nub_gpio_valid = true;
        }
    }

    if (ctx.root.RangeCount > 0u) {
        uint64_t pmgr_pa = 0ULL;
        uint64_t pmgr_sz = 0ULL;
        if (mca_resolve_pmgr_bank_from_gate(&ctx, &pmgr_pa, &pmgr_sz)) {
            out->pmgr_base = pmgr_pa;
            out->pmgr_size = pmgr_sz;
            out->pmgr_valid = true;
            out->pmgr_from_ps_regs = true;
        } else if (ctx.pmgr.RegCount > 0u) {
            uint64_t bank_pas[APPLE_ADT_PMGR_MAX_REG_BANKS];
            uint64_t bank_szs[APPLE_ADT_PMGR_MAX_REG_BANKS];
            uint32_t bank_count = AppleAdtTranslatePmgrBanks(
                &ctx.pmgr, ctx.root.Ranges, ctx.root.RangeCount,
                bank_pas, bank_szs, APPLE_ADT_PMGR_MAX_REG_BANKS);
            uint32_t pick = 0u;
            bool have_pick = false;

            if (ntasi_mca_soc_requires_t6000_dart(out->chip_id) ||
                out->chip_id == NTASI_MCA_SOC_ID_T6020 ||
                out->chip_id == NTASI_MCA_SOC_ID_T6021 ||
                out->chip_id == NTASI_MCA_SOC_ID_T6022 ||
                out->chip_id == NTASI_MCA_SOC_ID_T6030 ||
                out->chip_id == NTASI_MCA_SOC_ID_T6031 ||
                out->chip_id == NTASI_MCA_SOC_ID_T6034) {
                if (bank_count > 2u) {
                    pick = 2u; /* pmgr_east bank */
                    have_pick = true;
                } else if (bank_count == 1u) {
                    pick = 0u;
                    have_pick = true;
                }
            } else if (bank_count >= 1u) {
                pick = 0u;
                have_pick = true;
            }

            if (have_pick) {
                out->pmgr_base = bank_pas[pick];
                out->pmgr_size = bank_szs[pick];
                out->pmgr_valid = true;
            }
        }
    }

    out->adt_valid = (out->chip_id != 0u || out->ap_gpio_valid ||
                      out->nub_gpio_valid || out->pmgr_valid || out->codec_bus_seen);
    return out->adt_valid;
}

static bool mca_is_j316s_compatible_soc(uint32_t soc_id)
{
    return soc_id == NTASI_MCA_SOC_ID_T6000 || soc_id == NTASI_MCA_SOC_ID_T6001;
}

int ntasi_mca_resolve_j316s_shared_bases(const struct ntasi_mca_shared_bases_inputs *in,
                                         struct ntasi_mca_shared_bases *out)
{
    uint32_t pmgr_len;

    if (in == NULL || out == NULL)
        return NTASI_MCA_SOC_ERR_ARGUMENT;
    memset(out, 0, sizeof(*out));

    if (!in->j316s_contract_valid)
        return NTASI_MCA_SOC_ERR_UNSUPPORTED;

    pmgr_len = (in->dsd_pmgr_length != 0u) ? in->dsd_pmgr_length
                                           : NTASI_MCA_SOC_J316S_PMGR_LENGTH;
    if (pmgr_len < 0x1000u || pmgr_len > 0x80000u)
        return NTASI_MCA_SOC_ERR_UNSUPPORTED;

    /* Live ADT path FIRST: never rely on hardcoded J316s PAs when live ADT is available. */
    if (in->adt != NULL && in->adt->adt_valid && in->adt->chip_id != 0u) {
        if (!mca_is_j316s_compatible_soc(in->adt->chip_id))
            return NTASI_MCA_SOC_ERR_CONFLICT;
        if (in->acpi_soc_id != 0u && !mca_is_j316s_compatible_soc(in->acpi_soc_id))
            return NTASI_MCA_SOC_ERR_CONFLICT;

        if (!in->adt->ap_gpio_valid || !in->adt->nub_gpio_valid || !in->adt->pmgr_valid)
            return NTASI_MCA_SOC_ERR_UNSUPPORTED;

        /* Cross-check _DSD shared base addresses against live ADT when provided. */
        if (in->dsd_bases_present &&
            (in->dsd_ap_gpio_base != in->adt->ap_gpio_base ||
             in->dsd_nub_gpio_base != in->adt->nub_gpio_base ||
             in->dsd_pmgr_base != in->adt->pmgr_base)) {
            return NTASI_MCA_SOC_ERR_CONFLICT;
        }

        out->ap_gpio_base = in->adt->ap_gpio_base;
        out->nub_gpio_base = in->adt->nub_gpio_base;
        out->pmgr_base = in->adt->pmgr_base;
        out->pmgr_length = pmgr_len;
        out->from_adt = true;
        return NTASI_MCA_SOC_OK;
    }

    /*
     * Fallback ONLY when live ADT is unavailable AND the device is verified as
     * J316s (T6000) or T6001 with matching _DSD shared-base descriptors.
     */
    if (!mca_is_j316s_compatible_soc(in->acpi_soc_id) || !in->dsd_bases_present)
        return NTASI_MCA_SOC_ERR_UNSUPPORTED;

    if (in->dsd_ap_gpio_base != NTASI_MCA_SOC_J316S_AP_GPIO_BASE ||
        in->dsd_nub_gpio_base != NTASI_MCA_SOC_J316S_NUB_GPIO_BASE ||
        in->dsd_pmgr_base != NTASI_MCA_SOC_J316S_PMGR_BASE ||
        pmgr_len != NTASI_MCA_SOC_J316S_PMGR_LENGTH) {
        return NTASI_MCA_SOC_ERR_CONFLICT;
    }

    out->ap_gpio_base = NTASI_MCA_SOC_J316S_AP_GPIO_BASE;
    out->nub_gpio_base = NTASI_MCA_SOC_J316S_NUB_GPIO_BASE;
    out->pmgr_base = NTASI_MCA_SOC_J316S_PMGR_BASE;
    out->pmgr_length = NTASI_MCA_SOC_J316S_PMGR_LENGTH;
    out->from_adt = false;
    return NTASI_MCA_SOC_OK;
}

bool ntasi_mca_verify_board_amp_count(const struct ntasi_mca_adt_shared_bases *adt,
                                      bool is_t8103,
                                      uint32_t board_amp_count)
{
    if (board_amp_count == 0u || board_amp_count > NTASI_MCA_SOC_MAX_AMPS)
        return false;

    if (adt == NULL || !adt->adt_valid)
        return true;

    if (is_t8103) {
        if (adt->tas5770_count > 0u)
            return adt->tas5770_count == board_amp_count;
        if (adt->walk_complete && adt->codec_bus_seen)
            return false;
        return true;
    }

    if (adt->sn012776_count > 0u)
        return adt->sn012776_count == board_amp_count;
    if (adt->walk_complete && adt->codec_bus_seen)
        return false;
    return true;
}
