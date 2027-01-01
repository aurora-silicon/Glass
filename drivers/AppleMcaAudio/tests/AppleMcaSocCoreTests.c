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

/* ---- Synthetic binary ADT builder for MCA GPIO/PMGR/amp tests ---------- */

struct mca_test_adt {
    uint8_t  data[8192];
    uint32_t len;
};

static void mca_adt_put32(struct mca_test_adt *b, uint32_t v)
{
    b->data[b->len + 0u] = (uint8_t)(v & 0xFFu);
    b->data[b->len + 1u] = (uint8_t)((v >> 8) & 0xFFu);
    b->data[b->len + 2u] = (uint8_t)((v >> 16) & 0xFFu);
    b->data[b->len + 3u] = (uint8_t)((v >> 24) & 0xFFu);
    b->len += 4u;
}

static void mca_adt_put32_at(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void mca_adt_put64_at(uint8_t *dst, uint64_t v)
{
    uint32_t i;
    for (i = 0u; i < 8u; i++)
        dst[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
}

static void mca_adt_node(struct mca_test_adt *b, uint32_t n_props, uint32_t n_children)
{
    mca_adt_put32(b, n_props);
    mca_adt_put32(b, n_children);
}

static void mca_adt_prop(struct mca_test_adt *b, const char *name,
                         const void *val, uint32_t val_len)
{
    uint32_t aligned = (val_len + 3u) & ~3u;
    size_t nlen = strlen(name);
    memset(b->data + b->len, 0, 32u);
    memcpy(b->data + b->len, name, nlen);
    b->len += 32u;
    mca_adt_put32(b, val_len);
    if (val_len > 0u)
        memcpy(b->data + b->len, val, val_len);
    if (aligned > val_len)
        memset(b->data + b->len + val_len, 0, aligned - val_len);
    b->len += aligned;
}

static void mca_adt_str(struct mca_test_adt *b, const char *name, const char *s)
{
    mca_adt_prop(b, name, s, (uint32_t)(strlen(s) + 1u));
}

static void mca_adt_u32(struct mca_test_adt *b, const char *name, uint32_t v)
{
    uint8_t raw[4];
    mca_adt_put32_at(raw, v);
    mca_adt_prop(b, name, raw, 4u);
}

struct mca_adt_spec {
    uint32_t    chip_id;
    const char *armio_compat;
    uint64_t    armio_parent;
    const char *ap_gpio_node;  /* "gpio0" or "gpio" or NULL */
    uint64_t    ap_gpio_bus;
    const char *nub_gpio_node; /* "nub-gpio0" or "nub-gpio" or NULL */
    uint64_t    nub_gpio_bus;
    bool        include_pmgr;
    bool        include_ps_regs;
    uint64_t    pmgr_bus[3];
    uint32_t    pmgr_bank_count;
    bool        include_i2c1;
    uint32_t    i2c1_amps;
    bool        include_i2c3;
    uint32_t    i2c3_amps;
    bool        amps_are_tas5770;
};

static void build_mca_adt(struct mca_test_adt *b, const struct mca_adt_spec *s)
{
    uint32_t armio_children = 0u;
    uint8_t ranges[24];
    uint8_t reg_pair[16];
    uint8_t pmgr_regs[48];
    uint32_t i;

    memset(b, 0, sizeof(*b));
    if (s->ap_gpio_node != NULL) armio_children++;
    if (s->nub_gpio_node != NULL) armio_children++;
    if (s->include_pmgr) armio_children++;
    if (s->include_ps_regs) armio_children++; /* admac-sio node */
    if (s->include_i2c1) armio_children++;
    if (s->include_i2c3) armio_children++;

    /* /device-tree */
    mca_adt_node(b, 1u, 2u);
    mca_adt_str(b, "name", "device-tree");

    /* /chosen */
    mca_adt_node(b, s->chip_id != 0u ? 2u : 1u, 0u);
    mca_adt_str(b, "name", "chosen");
    if (s->chip_id != 0u)
        mca_adt_u32(b, "chip-id", s->chip_id);

    /* /arm-io */
    mca_adt_node(b, 3u, armio_children);
    mca_adt_str(b, "name", "arm-io");
    mca_adt_str(b, "compatible", s->armio_compat ? s->armio_compat : "arm-io,t6000");
    mca_adt_put64_at(ranges + 0u, 0ULL);
    mca_adt_put64_at(ranges + 8u, s->armio_parent);
    mca_adt_put64_at(ranges + 16u, UINT64_C(0x400000000));
    mca_adt_prop(b, "ranges", ranges, sizeof(ranges));

    if (s->ap_gpio_node != NULL) {
        mca_adt_node(b, 2u, 0u);
        mca_adt_str(b, "name", s->ap_gpio_node);
        mca_adt_put64_at(reg_pair + 0u, s->ap_gpio_bus);
        mca_adt_put64_at(reg_pair + 8u, 0x4000ULL);
        mca_adt_prop(b, "reg", reg_pair, sizeof(reg_pair));
    }

    if (s->nub_gpio_node != NULL) {
        mca_adt_node(b, 2u, 0u);
        mca_adt_str(b, "name", s->nub_gpio_node);
        mca_adt_put64_at(reg_pair + 0u, s->nub_gpio_bus);
        mca_adt_put64_at(reg_pair + 8u, 0x4000ULL);
        mca_adt_prop(b, "reg", reg_pair, sizeof(reg_pair));
    }

    if (s->include_pmgr) {
        uint32_t pprops = s->include_ps_regs ? 4u : 2u;
        mca_adt_node(b, pprops, 0u);
        mca_adt_str(b, "name", "pmgr");
        for (i = 0u; i < s->pmgr_bank_count && i < 3u; i++) {
            mca_adt_put64_at(pmgr_regs + (size_t)i * 16u + 0u, s->pmgr_bus[i]);
            mca_adt_put64_at(pmgr_regs + (size_t)i * 16u + 8u, 0x80000ULL);
        }
        mca_adt_prop(b, "reg", pmgr_regs, s->pmgr_bank_count * 16u);
        if (s->include_ps_regs) {
            /* ps-regs entry 0 -> reg[2], offset 0x0 (pmgr_east); device id2=483 -> psreg 0, addrOff=0x50 (0x280) */
            uint8_t ps_regs[12];
            uint8_t dev[48];
            memset(ps_regs, 0, sizeof(ps_regs));
            mca_adt_put32_at(ps_regs + 0u, s->pmgr_bank_count > 2u ? 2u : 0u);
            mca_adt_put32_at(ps_regs + 4u, 0u);
            mca_adt_put32_at(ps_regs + 8u, 0u);
            mca_adt_prop(b, "ps-regs", ps_regs, sizeof(ps_regs));

            memset(dev, 0, sizeof(dev));
            dev[0] = 0u; /* non-virtual */
            dev[10] = 0x50u; /* offset 0x280 = 0x50 * 8 */
            dev[11] = 0u;    /* psregIdx 0 */
            dev[26] = (uint8_t)(483u & 0xFFu);
            dev[27] = (uint8_t)((483u >> 8) & 0xFFu);
            mca_adt_prop(b, "devices", dev, sizeof(dev));
        }
    }

    if (s->include_ps_regs) {
        mca_adt_node(b, 2u, 0u);
        mca_adt_str(b, "name", "admac-sio");
        mca_adt_u32(b, "clock-gates", 483u);
    }

    if (s->include_i2c1) {
        mca_adt_node(b, 1u, s->i2c1_amps);
        mca_adt_str(b, "name", "i2c1");
        for (i = 0u; i < s->i2c1_amps; i++) {
            char nm[24];
            snprintf(nm, sizeof(nm), "audio-speaker-l-%u", i);
            mca_adt_node(b, 2u, 0u);
            mca_adt_str(b, "name", nm);
            mca_adt_str(b, "compatible",
                        s->amps_are_tas5770 ? "audio-control,tas5770"
                                            : "audio-control,sn012776");
        }
    }

    if (s->include_i2c3) {
        mca_adt_node(b, 1u, s->i2c3_amps);
        mca_adt_str(b, "name", "i2c3");
        for (i = 0u; i < s->i2c3_amps; i++) {
            char nm[24];
            snprintf(nm, sizeof(nm), "audio-speaker-r-%u", i);
            mca_adt_node(b, 2u, 0u);
            mca_adt_str(b, "name", nm);
            mca_adt_str(b, "compatible",
                        s->amps_are_tas5770 ? "audio-control,tas5770"
                                            : "audio-control,sn012776");
        }
    }
}

static void test_adt_shared_gpio_pmgr_lookup(void)
{
    struct mca_test_adt adt_buf;
    struct mca_adt_spec spec;
    struct ntasi_mca_adt_shared_bases parsed;
    struct ntasi_mca_shared_bases_inputs in;
    struct ntasi_mca_shared_bases out;

    /* 1. Live J316s (T6000) ADT with /arm-io/gpio0, /arm-io/nub-gpio0,
     *    /arm-io/pmgr ps-regs + admac-sio clock-gates -> resolves exact PAs from ADT! */
    memset(&spec, 0, sizeof(spec));
    spec.chip_id = NTASI_MCA_SOC_ID_T6000;
    spec.armio_compat = "arm-io,t6000";
    spec.armio_parent = UINT64_C(0x200000000);
    spec.ap_gpio_node = "gpio0";
    spec.ap_gpio_bus = UINT64_C(0x19B028000);
    spec.nub_gpio_node = "nub-gpio0";
    spec.nub_gpio_bus = UINT64_C(0x921F0000);
    spec.include_pmgr = true;
    spec.include_ps_regs = true;
    spec.pmgr_bank_count = 3u;
    spec.pmgr_bus[0] = UINT64_C(0x8E080000);
    spec.pmgr_bus[1] = UINT64_C(0x92280000);
    spec.pmgr_bus[2] = UINT64_C(0x8E580000);

    build_mca_adt(&adt_buf, &spec);
    EXPECT_TRUE(ntasi_mca_adt_parse_shared_bases(adt_buf.data, adt_buf.len, &parsed));
    EXPECT_TRUE(parsed.adt_valid && parsed.walk_complete);
    EXPECT_EQ_U64(parsed.chip_id, NTASI_MCA_SOC_ID_T6000);
    EXPECT_TRUE(parsed.ap_gpio_valid);
    EXPECT_EQ_U64(parsed.ap_gpio_base, NTASI_MCA_SOC_J316S_AP_GPIO_BASE);
    EXPECT_TRUE(parsed.nub_gpio_valid);
    EXPECT_EQ_U64(parsed.nub_gpio_base, NTASI_MCA_SOC_J316S_NUB_GPIO_BASE);
    EXPECT_TRUE(parsed.pmgr_valid && parsed.pmgr_from_ps_regs);
    EXPECT_EQ_U64(parsed.pmgr_base, NTASI_MCA_SOC_J316S_PMGR_BASE);

    memset(&in, 0, sizeof(in));
    in.adt = &parsed;
    in.acpi_soc_id = NTASI_MCA_SOC_ID_T6000;
    in.j316s_contract_valid = true;
    in.dsd_bases_present = true;
    in.dsd_ap_gpio_base = NTASI_MCA_SOC_J316S_AP_GPIO_BASE;
    in.dsd_nub_gpio_base = NTASI_MCA_SOC_J316S_NUB_GPIO_BASE;
    in.dsd_pmgr_base = NTASI_MCA_SOC_J316S_PMGR_BASE;
    in.dsd_pmgr_length = NTASI_MCA_SOC_J316S_PMGR_LENGTH;
    EXPECT_EQ_INT(ntasi_mca_resolve_j316s_shared_bases(&in, &out), NTASI_MCA_SOC_OK);
    EXPECT_TRUE(out.from_adt);
    EXPECT_EQ_U64(out.ap_gpio_base, NTASI_MCA_SOC_J316S_AP_GPIO_BASE);
    EXPECT_EQ_U64(out.nub_gpio_base, NTASI_MCA_SOC_J316S_NUB_GPIO_BASE);
    EXPECT_EQ_U64(out.pmgr_base, NTASI_MCA_SOC_J316S_PMGR_BASE);

    /* 2. Relocated live ADT bases on T6001 with /arm-io/gpio + /arm-io/nub-gpio
     *    (proves ADT lookup is truly dynamic, not hardcoded to J316s literals!). */
    memset(&spec, 0, sizeof(spec));
    spec.chip_id = NTASI_MCA_SOC_ID_T6001;
    spec.armio_compat = "arm-io,t6001";
    spec.armio_parent = UINT64_C(0x200000000);
    spec.ap_gpio_node = "gpio";
    spec.ap_gpio_bus = UINT64_C(0x19C028000);
    spec.nub_gpio_node = "nub-gpio";
    spec.nub_gpio_bus = UINT64_C(0x931F0000);
    spec.include_pmgr = true;
    spec.include_ps_regs = false;
    spec.pmgr_bank_count = 3u;
    spec.pmgr_bus[0] = UINT64_C(0x8E080000);
    spec.pmgr_bus[1] = UINT64_C(0x92280000);
    spec.pmgr_bus[2] = UINT64_C(0x8F580000);

    build_mca_adt(&adt_buf, &spec);
    EXPECT_TRUE(ntasi_mca_adt_parse_shared_bases(adt_buf.data, adt_buf.len, &parsed));
    EXPECT_EQ_U64(parsed.ap_gpio_base, UINT64_C(0x39C028000));
    EXPECT_EQ_U64(parsed.nub_gpio_base, UINT64_C(0x2931F0000));
    EXPECT_EQ_U64(parsed.pmgr_base, UINT64_C(0x28F580000));

    memset(&in, 0, sizeof(in));
    in.adt = &parsed;
    in.acpi_soc_id = NTASI_MCA_SOC_ID_T6001;
    in.j316s_contract_valid = true;
    in.dsd_bases_present = true;
    in.dsd_ap_gpio_base = UINT64_C(0x39C028000);
    in.dsd_nub_gpio_base = UINT64_C(0x2931F0000);
    in.dsd_pmgr_base = UINT64_C(0x28F580000);
    in.dsd_pmgr_length = 0x1000u;
    EXPECT_EQ_INT(ntasi_mca_resolve_j316s_shared_bases(&in, &out), NTASI_MCA_SOC_OK);
    EXPECT_TRUE(out.from_adt);
    EXPECT_EQ_U64(out.ap_gpio_base, UINT64_C(0x39C028000));
    EXPECT_EQ_U64(out.nub_gpio_base, UINT64_C(0x2931F0000));
    EXPECT_EQ_U64(out.pmgr_base, UINT64_C(0x28F580000));

    /* 3. _DSD base disagreeing with live ADT MUST fail closed with CONFLICT! */
    in.dsd_pmgr_base = NTASI_MCA_SOC_J316S_PMGR_BASE;
    EXPECT_EQ_INT(ntasi_mca_resolve_j316s_shared_bases(&in, &out), NTASI_MCA_SOC_ERR_CONFLICT);
    EXPECT_EQ_U64(out.pmgr_base, 0ULL);

    /* 4. Missing live ADT fallback succeeds ONLY for verified J316s/T6001 contract! */
    memset(&in, 0, sizeof(in));
    in.adt = NULL;
    in.acpi_soc_id = NTASI_MCA_SOC_ID_T6000;
    in.j316s_contract_valid = true;
    in.dsd_bases_present = true;
    in.dsd_ap_gpio_base = NTASI_MCA_SOC_J316S_AP_GPIO_BASE;
    in.dsd_nub_gpio_base = NTASI_MCA_SOC_J316S_NUB_GPIO_BASE;
    in.dsd_pmgr_base = NTASI_MCA_SOC_J316S_PMGR_BASE;
    in.dsd_pmgr_length = NTASI_MCA_SOC_J316S_PMGR_LENGTH;
    EXPECT_EQ_INT(ntasi_mca_resolve_j316s_shared_bases(&in, &out), NTASI_MCA_SOC_OK);
    EXPECT_TRUE(!out.from_adt);
    EXPECT_EQ_U64(out.ap_gpio_base, NTASI_MCA_SOC_J316S_AP_GPIO_BASE);
    EXPECT_EQ_U64(out.nub_gpio_base, NTASI_MCA_SOC_J316S_NUB_GPIO_BASE);
    EXPECT_EQ_U64(out.pmgr_base, NTASI_MCA_SOC_J316S_PMGR_BASE);

    /* Same verified fallback on T6001 */
    in.acpi_soc_id = NTASI_MCA_SOC_ID_T6001;
    EXPECT_EQ_INT(ntasi_mca_resolve_j316s_shared_bases(&in, &out), NTASI_MCA_SOC_OK);
    EXPECT_TRUE(!out.from_adt);

    /* 5. Unverified SoC or missing contract without live ADT MUST FAIL CLOSED! */
    in.acpi_soc_id = NTASI_MCA_SOC_ID_T6020;
    EXPECT_EQ_INT(ntasi_mca_resolve_j316s_shared_bases(&in, &out), NTASI_MCA_SOC_ERR_UNSUPPORTED);
    EXPECT_EQ_U64(out.ap_gpio_base, 0ULL);

    in.acpi_soc_id = NTASI_MCA_SOC_ID_T6000;
    in.j316s_contract_valid = false;
    EXPECT_EQ_INT(ntasi_mca_resolve_j316s_shared_bases(&in, &out), NTASI_MCA_SOC_ERR_UNSUPPORTED);

    /* Non-T6000/T6001 live ADT MUST NEVER fall back to J316s hardcoded PAs! */
    memset(&parsed, 0, sizeof(parsed));
    parsed.adt_valid = true;
    parsed.chip_id = NTASI_MCA_SOC_ID_T6030;
    in.adt = &parsed;
    in.j316s_contract_valid = true;
    EXPECT_EQ_INT(ntasi_mca_resolve_j316s_shared_bases(&in, &out), NTASI_MCA_SOC_ERR_CONFLICT);
}

static void test_board_amp_count_adt_crosscheck(void)
{
    struct mca_test_adt adt_buf;
    struct mca_adt_spec spec;
    struct ntasi_mca_adt_shared_bases parsed;

    /* 6-amp board (J414s: 3 on i2c1 + 3 on i2c3) */
    memset(&spec, 0, sizeof(spec));
    spec.chip_id = NTASI_MCA_SOC_ID_T6020;
    spec.armio_compat = "arm-io,t6020";
    spec.armio_parent = UINT64_C(0x200000000);
    spec.include_i2c1 = true;
    spec.i2c1_amps = 3u;
    spec.include_i2c3 = true;
    spec.i2c3_amps = 3u;
    build_mca_adt(&adt_buf, &spec);
    EXPECT_TRUE(ntasi_mca_adt_parse_shared_bases(adt_buf.data, adt_buf.len, &parsed));
    EXPECT_EQ_U64(parsed.sn012776_count, 6u);
    EXPECT_TRUE(ntasi_mca_verify_board_amp_count(&parsed, false, 6u));
    EXPECT_TRUE(!ntasi_mca_verify_board_amp_count(&parsed, false, 4u));
    EXPECT_TRUE(!ntasi_mca_verify_board_amp_count(&parsed, false, 1u));
    EXPECT_TRUE(!ntasi_mca_verify_board_amp_count(&parsed, false, 0u));

    /* 4-amp board (J413/J713) */
    spec.i2c1_amps = 2u;
    spec.i2c3_amps = 2u;
    build_mca_adt(&adt_buf, &spec);
    EXPECT_TRUE(ntasi_mca_adt_parse_shared_bases(adt_buf.data, adt_buf.len, &parsed));
    EXPECT_EQ_U64(parsed.sn012776_count, 4u);
    EXPECT_TRUE(ntasi_mca_verify_board_amp_count(&parsed, false, 4u));
    EXPECT_TRUE(!ntasi_mca_verify_board_amp_count(&parsed, false, 6u));

    /* 1-amp desktop board (J773g) */
    spec.include_i2c1 = false;
    spec.i2c1_amps = 0u;
    spec.i2c3_amps = 1u;
    build_mca_adt(&adt_buf, &spec);
    EXPECT_TRUE(ntasi_mca_adt_parse_shared_bases(adt_buf.data, adt_buf.len, &parsed));
    EXPECT_EQ_U64(parsed.sn012776_count, 1u);
    EXPECT_TRUE(ntasi_mca_verify_board_amp_count(&parsed, false, 1u));
    EXPECT_TRUE(!ntasi_mca_verify_board_amp_count(&parsed, false, 6u));

    /* T8103 2-amp TAS5770L board (J313) */
    spec.chip_id = NTASI_MCA_SOC_ID_T8103;
    spec.armio_compat = "arm-io,t8103";
    spec.include_i2c1 = true;
    spec.i2c1_amps = 1u;
    spec.include_i2c3 = true;
    spec.i2c3_amps = 1u;
    spec.amps_are_tas5770 = true;
    build_mca_adt(&adt_buf, &spec);
    EXPECT_TRUE(ntasi_mca_adt_parse_shared_bases(adt_buf.data, adt_buf.len, &parsed));
    EXPECT_EQ_U64(parsed.tas5770_count, 2u);
    EXPECT_TRUE(ntasi_mca_verify_board_amp_count(&parsed, true, 2u));
    EXPECT_TRUE(!ntasi_mca_verify_board_amp_count(&parsed, true, 4u));

    /* Empty codec bus on speakerless chassis -> fail closed */
    spec.i2c1_amps = 0u;
    spec.i2c3_amps = 0u;
    build_mca_adt(&adt_buf, &spec);
    EXPECT_TRUE(ntasi_mca_adt_parse_shared_bases(adt_buf.data, adt_buf.len, &parsed));
    EXPECT_TRUE(!ntasi_mca_verify_board_amp_count(&parsed, false, 6u));
    EXPECT_TRUE(!ntasi_mca_verify_board_amp_count(&parsed, true, 2u));
}

int main(void)
{
    test_verified_static_socs();
    test_nine_unverified_socs_fail_closed();
    test_t600x_never_uses_t8110_dart_and_explicit_dsd();
    test_acpi_adt_conflict_rejected();
    test_adt_shared_gpio_pmgr_lookup();
    test_board_amp_count_adt_crosscheck();

    if (g_failures != 0) {
        fprintf(stderr, "AppleMcaSocCoreTests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("apple-mca-soc: per-SoC descriptor table and fail-closed checks passed\n");
    return 0;
}
