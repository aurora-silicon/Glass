/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleMcaSocCore (P0-37: multi-SoC fail-closed resolver).
 */

#include "../AppleMcaSocCore.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define EXPECT_EQ_U64(actual, expected) do { \
    uint64_t _a = (uint64_t)(actual); \
    uint64_t _e = (uint64_t)(expected); \
    if (_a != _e) { \
        fprintf(stderr, "FAIL %s:%d: %s = 0x%llX (%llu), expected 0x%llX (%llu)\n", \
                __FILE__, __LINE__, #actual, \
                (unsigned long long)_a, (unsigned long long)_a, \
                (unsigned long long)_e, (unsigned long long)_e); \
        g_failures++; \
    } \
} while (0)

#define EXPECT_EQ_INT(actual, expected) do { \
    int _a = (int)(actual); \
    int _e = (int)(expected); \
    if (_a != _e) { \
        fprintf(stderr, "FAIL %s:%d: %s = %d, expected %d\n", \
                __FILE__, __LINE__, #actual, _a, _e); \
        g_failures++; \
    } \
} while (0)

static void test_verified_static_socs(void)
{
    struct ntasi_mca_soc_inputs in;
    struct ntasi_mca_soc_desc d;

    /* T8103 (J313) */
    memset(&in, 0, sizeof(in));
    in.adt_chip_id = NTASI_MCA_SOC_ID_T8103;
    in.acpi_mca_soc_id = NTASI_MCA_SOC_ID_T8103;
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_OK);
    EXPECT_TRUE(d.is_t8103 && !d.is_j316s && !d.is_t6030 && !d.is_t6031);
    EXPECT_EQ_INT(d.dart_kind, NTASI_MCA_DART_T8020);
    EXPECT_TRUE(d.dma_non_cached);
    EXPECT_EQ_U64(d.nco_ref_hz, NTASI_NCO_T8103_REF_HZ);
    EXPECT_EQ_U64(d.power_up_count, 6u);
    EXPECT_EQ_U64(ntasi_mca_soc_ps_for_cluster(&d, 3u), NTASI_MCA_SOC_T8103_PS_MCA3);
    EXPECT_TRUE(d.speaker_sdz_gpio_valid);
    EXPECT_EQ_U64(d.speaker_sdz_gpio, NTASI_MCA_SOC_T8103_GPIO_SPKR_RESET);
    EXPECT_TRUE(!d.jack_reset_nub_gpio_valid);

    /* T6000 J316s with validated 17-prop contract */
    memset(&in, 0, sizeof(in));
    in.acpi_audio_soc_id = NTASI_MCA_SOC_ID_T6000;
    in.adt_chip_id = NTASI_MCA_SOC_ID_T6000;
    in.j316s_contract_valid = true;
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_OK);
    EXPECT_TRUE(d.is_j316s && d.skip_power_down);
    EXPECT_EQ_INT(d.dart_kind, NTASI_MCA_DART_T6000_DUAL_BANK);
    EXPECT_EQ_U64(d.dart_bank_count, 2u);
    EXPECT_EQ_U64(d.dart_bank_stride, 0x4000u);
    EXPECT_EQ_U64(d.dma_max_physical, NTASI_MCA_SOC_T6000_DMA_MAX_PHYSICAL);
    EXPECT_EQ_U64(d.ps_i2c2, NTASI_MCA_SOC_J316S_PS_I2C2);
    EXPECT_EQ_U64(d.speaker_sdz_gpio, 178u);
    EXPECT_EQ_U64(d.jack_reset_nub_gpio, 4u);

    /* T6020 / T6021 / T6022 (J414s family) */
    memset(&in, 0, sizeof(in));
    in.acpi_audio_soc_id = NTASI_MCA_SOC_ID_T6020;
    in.adt_chip_id = NTASI_MCA_SOC_ID_T6021; /* same T602x die0 family */
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_OK);
    EXPECT_EQ_INT(d.dart_kind, NTASI_MCA_DART_T8110);
    EXPECT_EQ_U64(d.nco_ref_hz, NTASI_NCO_J414S_REF_HZ);
    EXPECT_EQ_U64(d.ps_i2c2, NTASI_MCA_SOC_T602X_PS_I2C2);
    EXPECT_EQ_U64(ntasi_mca_soc_ps_for_cluster(&d, 0u), NTASI_MCA_SOC_T602X_PS_MCA0);
    EXPECT_EQ_U64(d.speaker_sdz_gpio, 57u);
    EXPECT_EQ_U64(d.jack_reset_nub_gpio, 8u);

    /* T6030 (J514s) + stale 1068 MHz NCO guard */
    memset(&in, 0, sizeof(in));
    in.acpi_audio_soc_id = NTASI_MCA_SOC_ID_T6030;
    in.nco_ref_hz = NTASI_NCO_J414S_REF_HZ;
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_OK);
    EXPECT_TRUE(d.is_t6030);
    EXPECT_EQ_INT(d.dart_kind, NTASI_MCA_DART_T8110);
    EXPECT_EQ_U64(d.pmgr_window_base_offset, NTASI_MCA_SOC_T6030_PMGR_WINDOW_OFF);
    EXPECT_EQ_U64(d.nco_ref_hz, NTASI_MCA_SOC_T6030_NCO_REF_HZ);
    EXPECT_EQ_U64(d.speaker_sdz_gpio, 171u);
    EXPECT_EQ_U64(d.jack_reset_nub_gpio, 21u);

    /* T6031 / T6034 (J516c) + ACPI GPIO override */
    memset(&in, 0, sizeof(in));
    in.acpi_mca_soc_id = NTASI_MCA_SOC_ID_T6034;
    in.adt_chip_id = NTASI_MCA_SOC_ID_T6031;
    in.speaker_sdz_gpio_present = true;
    in.speaker_sdz_gpio = 99u;
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_OK);
    EXPECT_TRUE(d.is_t6031);
    EXPECT_EQ_INT(d.dart_kind, NTASI_MCA_DART_T8110);
    EXPECT_EQ_U64(d.pmgr_window_base_offset, NTASI_MCA_SOC_T6031_PMGR_WINDOW_OFF);
    EXPECT_EQ_U64(d.nco_ref_hz, NTASI_MCA_SOC_T6031_NCO_REF_HZ);
    EXPECT_EQ_U64(d.speaker_sdz_gpio, 99u);
    EXPECT_EQ_U64(d.jack_reset_nub_gpio, 58u);
}

static void test_nine_unverified_socs_fail_closed(void)
{
    /* All 9 previously accepted SoCs that silently fell back to J414s/T6020
     * MUST fail closed with NTASI_MCA_SOC_ERR_UNSUPPORTED when lacking explicit
     * _DSD hardware descriptors! */
    const uint32_t unverified[] = {
        NTASI_MCA_SOC_ID_T6000, /* non-J316s T6000 */
        NTASI_MCA_SOC_ID_T6001,
        NTASI_MCA_SOC_ID_T6002,
        NTASI_MCA_SOC_ID_T8112,
        NTASI_MCA_SOC_ID_T8122,
        NTASI_MCA_SOC_ID_T6032,
        NTASI_MCA_SOC_ID_T8132,
        NTASI_MCA_SOC_ID_T6040,
        NTASI_MCA_SOC_ID_T6041,
        0x9999u,                /* unknown future SoC */
        0u,                     /* missing SoC ID */
    };
    size_t i;

    for (i = 0u; i < sizeof(unverified) / sizeof(unverified[0]); i++) {
        struct ntasi_mca_soc_inputs in;
        struct ntasi_mca_soc_desc d;

        memset(&in, 0, sizeof(in));
        in.acpi_audio_soc_id = unverified[i];
        in.cluster_count = 6u; /* must NOT silently guess T8103 on T8112/missing */
        EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_ERR_UNSUPPORTED);
        EXPECT_EQ_INT(d.dart_kind, NTASI_MCA_DART_NONE);
        EXPECT_EQ_U64(d.power_up_count, 0u);
        EXPECT_EQ_U64(d.nco_ref_hz, 0u);
        EXPECT_EQ_U64(ntasi_mca_soc_ps_for_cluster(&d, 0u), 0u);

        /* Same via live ADT chip-id */
        memset(&in, 0, sizeof(in));
        in.adt_chip_id = unverified[i];
        EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_ERR_UNSUPPORTED);
    }
}

static void test_t600x_never_uses_t8110_dart_and_explicit_dsd(void)
{
    struct ntasi_mca_soc_inputs in;
    struct ntasi_mca_soc_desc d;
    const uint32_t t600x[] = {
        NTASI_MCA_SOC_ID_T6000,
        NTASI_MCA_SOC_ID_T6001,
        NTASI_MCA_SOC_ID_T6002,
    };
    size_t i;

    /* T6000/T6001/T6002 with T8110 DART in _DSD MUST be rejected as CONFLICT! */
    for (i = 0u; i < sizeof(t600x) / sizeof(t600x[0]); i++) {
        memset(&in, 0, sizeof(in));
        in.adt_chip_id = t600x[i];
        in.dsd_ps_sio = 0x180u;
        in.dsd_ps_audio_p = 0x278u;
        in.dsd_ps_sio_adma = 0x280u;
        in.dsd_ps_i2c1 = 0x1B0u;
        in.dsd_ps_i2c3 = 0x1C0u;
        in.dsd_ps_mca[0] = 0x288u;
        in.nco_ref_hz = 1068000000u;
        in.dsd_dart_kind = NTASI_MCA_DART_T8110;
        EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_ERR_CONFLICT);

        /* Overflowing bank stride must be rejected safely. */
        in.dsd_dart_kind = NTASI_MCA_DART_T6000_DUAL_BANK;
        in.dsd_dart_bank_count = 2u;
        in.dsd_dart_bank_stride = 0xFFFFF000u;
        EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_ERR_UNSUPPORTED);

        /* Complete explicit _DSD with T6000 dual-bank DART succeeds cleanly! */
        in.dsd_dart_bank_stride = 0x4000u;
        in.dsd_ps_i2c2 = 0x1B8u;
        in.speaker_sdz_gpio_present = true;
        in.speaker_sdz_gpio = 178u;
        in.jack_reset_nub_gpio_present = true;
        in.jack_reset_nub_gpio = 4u;
        EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_OK);
        EXPECT_TRUE(d.from_explicit_dsd);
        EXPECT_EQ_INT(d.dart_kind, NTASI_MCA_DART_T6000_DUAL_BANK);
        EXPECT_EQ_U64(d.dma_max_physical, NTASI_MCA_SOC_T6000_DMA_MAX_PHYSICAL);
        EXPECT_EQ_U64(d.dart_bank_count, 2u);
        EXPECT_EQ_U64(d.dart_bank_stride, 0x4000u);
    }

    /* Explicit _DSD for T8112: partial descriptor set MUST fail closed! */
    memset(&in, 0, sizeof(in));
    in.adt_chip_id = NTASI_MCA_SOC_ID_T8112;
    in.dsd_ps_sio = 0x1C0u;
    in.dsd_ps_audio_p = 0x240u;
    /* Missing ps_sio_adma, i2c1, i2c3, ps_mca0, nco_ref_hz, dart_kind */
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_ERR_UNSUPPORTED);

    /* Complete explicit _DSD for T8112 without GPIOs: succeeds for core PMGR/DART,
     * leaves speaker_sdz_gpio_valid and jack_reset_nub_gpio_valid FALSE (no AP 57 / NUB 8!). */
    in.dsd_ps_sio_adma = 0x248u;
    in.dsd_ps_i2c1 = 0x1F8u;
    in.dsd_ps_i2c3 = 0x208u;
    in.dsd_ps_mca[0] = 0x2F8u;
    in.dsd_ps_mca[1] = 0x300u;
    in.nco_ref_hz = 900000000u;
    in.dsd_dart_kind = NTASI_MCA_DART_T8110;
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_OK);
    EXPECT_TRUE(d.from_explicit_dsd);
    EXPECT_EQ_INT(d.dart_kind, NTASI_MCA_DART_T8110);
    EXPECT_EQ_U64(d.nco_ref_hz, 900000000u);
    EXPECT_EQ_U64(ntasi_mca_soc_ps_for_cluster(&d, 0u), 0x2F8u);
    EXPECT_EQ_U64(ntasi_mca_soc_ps_for_cluster(&d, 1u), 0x300u);
    EXPECT_EQ_U64(ntasi_mca_soc_ps_for_cluster(&d, 2u), 0u);
    EXPECT_TRUE(!d.speaker_sdz_gpio_valid);
    EXPECT_TRUE(!d.jack_reset_nub_gpio_valid);
    EXPECT_EQ_U64(d.ps_i2c2, 0u);
}

static void test_acpi_adt_conflict_rejected(void)
{
    struct ntasi_mca_soc_inputs in;
    struct ntasi_mca_soc_desc d;

    /* ACPI says T6020, live ADT says T6030 -> CONFLICT */
    memset(&in, 0, sizeof(in));
    in.acpi_audio_soc_id = NTASI_MCA_SOC_ID_T6020;
    in.adt_chip_id = NTASI_MCA_SOC_ID_T6030;
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_ERR_CONFLICT);

    /* ntasp,audio-soc-id says T6020, ntasp,mca-soc says T8103 -> CONFLICT */
    memset(&in, 0, sizeof(in));
    in.acpi_audio_soc_id = NTASI_MCA_SOC_ID_T6020;
    in.acpi_mca_soc_id = NTASI_MCA_SOC_ID_T8103;
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, &d), NTASI_MCA_SOC_ERR_CONFLICT);

    /* NULL arguments rejected */
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(NULL, &d), NTASI_MCA_SOC_ERR_ARGUMENT);
    EXPECT_EQ_INT(ntasi_mca_soc_resolve(&in, NULL), NTASI_MCA_SOC_ERR_ARGUMENT);
}

int main(void)
{
    test_verified_static_socs();
    test_nine_unverified_socs_fail_closed();
    test_t600x_never_uses_t8110_dart_and_explicit_dsd();
    test_acpi_adt_conflict_rejected();

    if (g_failures != 0) {
        fprintf(stderr, "AppleMcaSocCoreTests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("apple-mca-soc: per-SoC descriptor table and fail-closed checks passed\n");
    return 0;
}
