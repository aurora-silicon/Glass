/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_SOC_CORE_H
#define NTASI_APPLE_MCA_SOC_CORE_H

/*
 * Explicit per-SoC hardware descriptor table and fail-closed resolver for
 * AppleMcaAudio (host-testable pure-C seam: zero WDK headers, zero MMIO).
 *
 * Replaces the former silent J414s/T6020 `else` fallbacks across PMGR, DART,
 * NCO, and GPIO paths. Every SoC must resolve either to a verified static
 * hardware descriptor or to a complete explicit ACPI _DSD hardware descriptor;
 * any SoC lacking validated descriptors fails closed with
 * NTASI_MCA_SOC_ERR_UNSUPPORTED (STATUS_NOT_SUPPORTED) before any MMIO write.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleNcoCore.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NTASI_MCA_SOC_ID_T8103              0x8103u
#define NTASI_MCA_SOC_ID_T8112              0x8112u
#define NTASI_MCA_SOC_ID_T8122              0x8122u
#define NTASI_MCA_SOC_ID_T8132              0x8132u
#define NTASI_MCA_SOC_ID_T6000              0x6000u
#define NTASI_MCA_SOC_ID_T6001              0x6001u
#define NTASI_MCA_SOC_ID_T6002              0x6002u
#define NTASI_MCA_SOC_ID_T6020              0x6020u
#define NTASI_MCA_SOC_ID_T6021              0x6021u
#define NTASI_MCA_SOC_ID_T6022              0x6022u
#define NTASI_MCA_SOC_ID_T6030              0x6030u
#define NTASI_MCA_SOC_ID_T6031              0x6031u
#define NTASI_MCA_SOC_ID_T6032              0x6032u
#define NTASI_MCA_SOC_ID_T6034              0x6034u
#define NTASI_MCA_SOC_ID_T6040              0x6040u
#define NTASI_MCA_SOC_ID_T6041              0x6041u

#define NTASI_MCA_SOC_MAX_POWER_CHAIN       8u
#define NTASI_MCA_SOC_MAX_CLUSTERS          4u
#define NTASI_MCA_SOC_MAX_T6000_DART_BANKS  2u

/* Verified per-SoC PMGR / GPIO / NCO / DMA constants (shared with AppleMcaAudio.h). */
#define NTASI_MCA_SOC_DMA_MAX_PHYSICAL       UINT64_C(0x3FFFFFFFFFF)
#define NTASI_MCA_SOC_T6000_DMA_MAX_PHYSICAL UINT64_C(0x7FFFFFFFFFF)

#define NTASI_MCA_SOC_J316S_PS_SIO           0x180u
#define NTASI_MCA_SOC_J316S_PS_SIO_CPU       0x188u
#define NTASI_MCA_SOC_J316S_PS_SPI_P         0x1E8u
#define NTASI_MCA_SOC_J316S_PS_UART_P        0x230u
#define NTASI_MCA_SOC_J316S_PS_I2C2          0x1B8u
#define NTASI_MCA_SOC_J316S_PS_AUDIO_P       0x278u
#define NTASI_MCA_SOC_J316S_PS_SIO_ADMA      0x280u
#define NTASI_MCA_SOC_J316S_PS_MCA0          0x288u
#define NTASI_MCA_SOC_J316S_GPIO_SPEAKER_SDZ 178u
#define NTASI_MCA_SOC_J316S_GPIO_JACK_RESET  4u
#define NTASI_MCA_SOC_J316S_DART_BANKS       2u
#define NTASI_MCA_SOC_J316S_DART_STRIDE      0x4000u

#define NTASI_MCA_SOC_T602X_PS_SIO           0x1C0u
#define NTASI_MCA_SOC_T602X_PS_I2C1          0x208u
#define NTASI_MCA_SOC_T602X_PS_I2C2          0x210u
#define NTASI_MCA_SOC_T602X_PS_I2C3          0x218u
#define NTASI_MCA_SOC_T602X_PS_AUDIO_P       0x270u
#define NTASI_MCA_SOC_T602X_PS_SIO_ADMA      0x278u
#define NTASI_MCA_SOC_T602X_PS_MCA0          0x398u
#define NTASI_MCA_SOC_T602X_PS_MCA1          0x3A0u
#define NTASI_MCA_SOC_T602X_PS_MCA2          0x3A8u
#define NTASI_MCA_SOC_T602X_GPIO_SPEAKER_SDZ 57u
#define NTASI_MCA_SOC_T602X_GPIO_JACK_RESET  8u

#define NTASI_MCA_SOC_T6030_PS_SIO           0x1B8u
#define NTASI_MCA_SOC_T6030_PS_I2C1          0x1F8u
#define NTASI_MCA_SOC_T6030_PS_I2C2          0x200u
#define NTASI_MCA_SOC_T6030_PS_I2C3          0x208u
#define NTASI_MCA_SOC_T6030_PS_AUDIO_P       0x248u
#define NTASI_MCA_SOC_T6030_PS_SIO_ADMA      0x2D8u
#define NTASI_MCA_SOC_T6030_PS_MCA0          0x308u
#define NTASI_MCA_SOC_T6030_PS_MCA1          0x388u
#define NTASI_MCA_SOC_T6030_PS_MCA2          0x390u
#define NTASI_MCA_SOC_T6030_PMGR_WINDOW_OFF  0x1F8u
#define NTASI_MCA_SOC_T6030_NCO_REF_HZ       900000000u
#define NTASI_MCA_SOC_T6030_GPIO_SPEAKER_SDZ 171u
#define NTASI_MCA_SOC_T6030_GPIO_JACK_RESET  21u

#define NTASI_MCA_SOC_T6031_PS_SIO           0x1F8u
#define NTASI_MCA_SOC_T6031_PS_I2C1          0x238u
#define NTASI_MCA_SOC_T6031_PS_I2C2          0x240u
#define NTASI_MCA_SOC_T6031_PS_I2C3          0x248u
#define NTASI_MCA_SOC_T6031_PS_AUDIO_P       0x288u
#define NTASI_MCA_SOC_T6031_PS_SIO_ADMA      0x320u
#define NTASI_MCA_SOC_T6031_PS_MCA0          0x4E8u
#define NTASI_MCA_SOC_T6031_PS_MCA1          0x4F0u
#define NTASI_MCA_SOC_T6031_PS_MCA2          0x4F8u
#define NTASI_MCA_SOC_T6031_PMGR_WINDOW_OFF  0x238u
#define NTASI_MCA_SOC_T6031_NCO_REF_HZ       900000000u
#define NTASI_MCA_SOC_T6031_GPIO_SPEAKER_SDZ 28u
#define NTASI_MCA_SOC_T6031_GPIO_JACK_RESET  58u

#define NTASI_MCA_SOC_T8103_PS_SIO_BUSIF     0x01C0u
#define NTASI_MCA_SOC_T8103_PS_SIO           0x01C8u
#define NTASI_MCA_SOC_T8103_PS_I2C1          0x01F8u
#define NTASI_MCA_SOC_T8103_PS_I2C2          0x0200u
#define NTASI_MCA_SOC_T8103_PS_I2C3          0x0208u
#define NTASI_MCA_SOC_T8103_PS_AUDIO_P       0x0228u
#define NTASI_MCA_SOC_T8103_PS_SIO_ADMA      0x0230u
#define NTASI_MCA_SOC_T8103_PS_MCA0          0x02B8u
#define NTASI_MCA_SOC_T8103_PS_MCA1          0x02C0u
#define NTASI_MCA_SOC_T8103_PS_MCA2          0x02C8u
#define NTASI_MCA_SOC_T8103_PS_MCA3          0x02D0u
#define NTASI_MCA_SOC_T8103_GPIO_SPKR_RESET  181u

enum ntasi_mca_dart_kind {
    NTASI_MCA_DART_NONE            = 0,
    NTASI_MCA_DART_T8020           = 1, /* T8103 */
    NTASI_MCA_DART_T6000_DUAL_BANK = 2, /* T6000 / T6001 / T6002 */
    NTASI_MCA_DART_T8110           = 3, /* T602x / T603x */
};

enum ntasi_mca_soc_status {
    NTASI_MCA_SOC_OK              =  0,
    NTASI_MCA_SOC_ERR_ARGUMENT    = -1,
    NTASI_MCA_SOC_ERR_UNSUPPORTED = -2, /* fail closed -> STATUS_NOT_SUPPORTED */
    NTASI_MCA_SOC_ERR_CONFLICT    = -3, /* ACPI/ADT mismatch or invalid DART kind */
};

struct ntasi_mca_soc_inputs {
    uint32_t acpi_audio_soc_id;     /* ntasp,audio-soc-id (0 if absent) */
    uint32_t acpi_mca_soc_id;       /* ntasp,mca-soc (0 if absent) */
    uint32_t adt_chip_id;           /* live ADT chip-id (0 if absent) */
    uint32_t cluster_count;         /* from _CRS MCA cluster aperture */
    bool     j316s_contract_valid;  /* all 17 J316s _DSD props verified */

    /* Optional per-board overrides */
    bool     pmgr_window_base_present;
    uint32_t pmgr_window_base;
    uint64_t nco_ref_hz;            /* ntasp,nco-ref-hz (0 if absent) */
    bool     speaker_sdz_gpio_present;
    uint32_t speaker_sdz_gpio;
    bool     jack_reset_nub_gpio_present;
    uint32_t jack_reset_nub_gpio;

    /* Explicit full hardware descriptor properties from ACPI _DSD */
    uint32_t dsd_dart_kind;         /* ntasp,mca-dart-kind (enum ntasi_mca_dart_kind) */
    uint32_t dsd_dart_bank_count;   /* ntasp,mca-dart-bank-count */
    uint32_t dsd_dart_bank_stride;  /* ntasp,mca-dart-bank-stride */
    uint32_t dsd_ps_sio;            /* ntasp,mca-ps-sio */
    uint32_t dsd_ps_audio_p;        /* ntasp,mca-ps-audio-p */
    uint32_t dsd_ps_sio_adma;       /* ntasp,mca-ps-sio-adma */
    uint32_t dsd_ps_i2c1;           /* ntasp,mca-ps-i2c1 */
    uint32_t dsd_ps_i2c2;           /* ntasp,mca-ps-i2c2 (optional; 0 disables jack) */
    uint32_t dsd_ps_i2c3;           /* ntasp,mca-ps-i2c3 */
    uint32_t dsd_ps_mca[NTASI_MCA_SOC_MAX_CLUSTERS]; /* ntasp,mca-ps-mca0..3 */
};

struct ntasi_mca_soc_desc {
    uint32_t soc_id;
    bool     is_t8103;
    bool     is_j316s;
    bool     is_t6030;
    bool     is_t6031;
    bool     from_explicit_dsd;
    bool     pmgr_skip_below_base;
    bool     skip_power_down;
    uint32_t pmgr_window_base_offset;
    uint32_t power_up_chain[NTASI_MCA_SOC_MAX_POWER_CHAIN];
    uint32_t power_up_count;
    uint32_t power_down_chain[NTASI_MCA_SOC_MAX_POWER_CHAIN];
    uint32_t power_down_count;
    uint32_t ps_mca[NTASI_MCA_SOC_MAX_CLUSTERS];
    uint32_t ps_mca_count;
    uint32_t ps_i2c2;
    uint64_t nco_ref_hz;
    enum ntasi_mca_dart_kind dart_kind;
    uint32_t dart_bank_count;
    uint32_t dart_bank_stride;
    uint64_t dma_max_physical;
    bool     dma_non_cached;
    bool     speaker_sdz_gpio_valid;
    uint32_t speaker_sdz_gpio;
    bool     jack_reset_nub_gpio_valid;
    uint32_t jack_reset_nub_gpio;
};

/*
 * Resolve a validated per-SoC descriptor from ACPI _DSD + live ADT inputs.
 * Returns NTASI_MCA_SOC_OK with *out populated, or fails closed with
 * NTASI_MCA_SOC_ERR_UNSUPPORTED / NTASI_MCA_SOC_ERR_CONFLICT (*out zeroed).
 */
int ntasi_mca_soc_resolve(const struct ntasi_mca_soc_inputs *in,
                          struct ntasi_mca_soc_desc *out);

/* Returns the PMGR offset for MCA cluster `cluster`, or 0 if unsupported. */
uint32_t ntasi_mca_soc_ps_for_cluster(const struct ntasi_mca_soc_desc *desc,
                                      uint32_t cluster);

/* True iff `soc_id` is a T6000/T6001/T6002 die that uses T6000 dual-bank DART. */
bool ntasi_mca_soc_requires_t6000_dart(uint32_t soc_id);

#ifdef __cplusplus
}
#endif

#endif /* NTASI_APPLE_MCA_SOC_CORE_H */
