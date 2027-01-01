/* SPDX-License-Identifier: MIT */
/*
 * Host tests for AppleAopPlatformCore: ADT-keyed multi-SoC AOP dispatch and
 * fail-closed T8142/T8152 speaker-board safety verification.
 *
 * Runs under -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror and
 * ASan/UBSan. Written BEFORE implementation from the failure-mode matrix:
 *
 *   FM-1: T8142 binary aliasing (J815 / J704 / unknown forced into J813 4-amp)
 *   FM-2: T8152 binary aliasing (J873g / J833ct / unknown forced into J804 6-amp)
 *         and cross-SoC board-id 0x24 collision between J873g (0x8152) and J813 (0x8142)
 *   FM-3: Hardcoded ASC base-address dispatch missing multi-SoC M1-M6 routing,
 *         colliding on 0x390600000 (T8132 vs T8142), or failing to reject
 *         mismatched _CRS/ADT PAs or unrecognized silicon
 *   FM-4: Handoff metadata attempting to override an unverified board or
 *         mismatched amp count into enabling speakers
 */

#include "../AppleAopPlatformCore.h"
#include "../AppleAopT8142Core.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Minimal synthetic binary ADT builder ------------------------------ */

struct adt_builder {
    uint8_t  data[8192];
    uint32_t len;
};

static void put32(struct adt_builder *b, uint32_t v)
{
    assert(b->len + 4u <= sizeof(b->data));
    b->data[b->len + 0u] = (uint8_t)(v & 0xFFu);
    b->data[b->len + 1u] = (uint8_t)((v >> 8) & 0xFFu);
    b->data[b->len + 2u] = (uint8_t)((v >> 16) & 0xFFu);
    b->data[b->len + 3u] = (uint8_t)((v >> 24) & 0xFFu);
    b->len += 4u;
}

static void put64_at(uint8_t *dst, uint64_t v)
{
    uint32_t i;
    for (i = 0u; i < 8u; i++)
        dst[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
}

static void node_hdr(struct adt_builder *b, uint32_t n_props, uint32_t n_children)
{
    put32(b, n_props);
    put32(b, n_children);
}

static void prop_raw(struct adt_builder *b, const char *name,
                     const void *val, uint32_t val_len)
{
    uint32_t aligned = (val_len + 3u) & ~3u;
    size_t nlen = strlen(name);
    assert(nlen < 32u);
    assert(b->len + 36u + aligned <= sizeof(b->data));
    memset(b->data + b->len, 0, 32u);
    memcpy(b->data + b->len, name, nlen);
    b->len += 32u;
    put32(b, val_len);
    if (val_len > 0u)
        memcpy(b->data + b->len, val, val_len);
    if (aligned > val_len)
        memset(b->data + b->len + val_len, 0, aligned - val_len);
    b->len += aligned;
}

static void prop_str(struct adt_builder *b, const char *name, const char *s)
{
    prop_raw(b, name, s, (uint32_t)(strlen(s) + 1u));
}

static void prop_u32(struct adt_builder *b, const char *name, uint32_t v)
{
    uint8_t raw[4];
    raw[0] = (uint8_t)(v & 0xFFu);
    raw[1] = (uint8_t)((v >> 8) & 0xFFu);
    raw[2] = (uint8_t)((v >> 16) & 0xFFu);
    raw[3] = (uint8_t)((v >> 24) & 0xFFu);
    prop_raw(b, name, raw, 4u);
}

struct synth_adt_spec {
    const char *target_type;    /* NULL to omit */
    const char *serial;         /* NULL to omit */
    uint32_t    chip_id;        /* 0 to omit /chosen/chip-id */
    bool        has_board_id;
    uint32_t    board_id;
    const char *armio_compat;   /* e.g. "arm-io,t8142" */
    uint64_t    armio_parent;   /* ranges[0].parent_addr */
    const char *aop_compat;     /* e.g. "iop,ascwrap-v6" */
    uint64_t    aop_bus_addr;   /* /arm-io/aop reg[0].bus */
    bool        include_i2c1;
    bool        cs42l84_present;
    bool        include_i2c3;
    uint32_t    sn012776_count;
    uint32_t    spkr_cfg_bytes; /* 0 to omit speaker-config */
};

static void build_synth_adt(struct adt_builder *b, const struct synth_adt_spec *s)
{
    uint32_t root_props = 1u; /* name */
    uint32_t chosen_props = 1u;
    uint32_t armio_props = 1u;
    uint32_t armio_children = 0u;
    uint8_t ranges[24];
    uint8_t aop_reg[16];
    uint8_t spkr_cfg[32];
    uint32_t i;

    memset(b, 0, sizeof(*b));
    if (s->target_type != NULL)
        root_props++;
    if (s->serial != NULL)
        root_props++;

    if (s->chip_id != 0u)
        chosen_props++;
    if (s->has_board_id)
        chosen_props++;

    if (s->armio_compat != NULL)
        armio_props++;
    if (s->armio_parent != 0ULL)
        armio_props++;

    if (s->aop_compat != NULL || s->aop_bus_addr != 0ULL)
        armio_children++;
    if (s->include_i2c1)
        armio_children++;
    if (s->include_i2c3)
        armio_children++;

    /* /device-tree */
    node_hdr(b, root_props, 2u);
    prop_str(b, "name", "device-tree");
    if (s->target_type != NULL)
        prop_str(b, "target-type", s->target_type);
    if (s->serial != NULL)
        prop_str(b, "serial-number", s->serial);

    /* /chosen */
    node_hdr(b, chosen_props, 0u);
    prop_str(b, "name", "chosen");
    if (s->chip_id != 0u)
        prop_u32(b, "chip-id", s->chip_id);
    if (s->has_board_id)
        prop_u32(b, "board-id", s->board_id);

    /* /arm-io */
    node_hdr(b, armio_props, armio_children);
    prop_str(b, "name", "arm-io");
    if (s->armio_compat != NULL)
        prop_str(b, "compatible", s->armio_compat);
    if (s->armio_parent != 0ULL) {
        put64_at(ranges + 0u, 0ULL);
        put64_at(ranges + 8u, s->armio_parent);
        put64_at(ranges + 16u, UINT64_C(0x400000000));
        prop_raw(b, "ranges", ranges, sizeof(ranges));
    }

    /* /arm-io/aop */
    if (s->aop_compat != NULL || s->aop_bus_addr != 0ULL) {
        uint32_t aop_props = 1u;
        if (s->aop_compat != NULL)
            aop_props++;
        if (s->aop_bus_addr != 0ULL)
            aop_props++;
        node_hdr(b, aop_props, 0u);
        prop_str(b, "name", "aop");
        if (s->aop_compat != NULL)
            prop_str(b, "compatible", s->aop_compat);
        if (s->aop_bus_addr != 0ULL) {
            put64_at(aop_reg + 0u, s->aop_bus_addr);
            put64_at(aop_reg + 8u, 0x6C000ULL);
            prop_raw(b, "reg", aop_reg, sizeof(aop_reg));
        }
    }

    /* /arm-io/i2c1 */
    if (s->include_i2c1) {
        node_hdr(b, 1u, s->cs42l84_present ? 1u : 0u);
        prop_str(b, "name", "i2c1");
        if (s->cs42l84_present) {
            node_hdr(b, 2u, 0u);
            prop_str(b, "name", "audio-codec-output");
            prop_str(b, "compatible", "audio-control,cs42l84");
        }
    }

    /* /arm-io/i2c3 */
    if (s->include_i2c3) {
        node_hdr(b, 1u, s->sn012776_count);
        prop_str(b, "name", "i2c3");
        for (i = 0u; i < s->sn012776_count; i++) {
            char cname[32];
            uint32_t cprops = 2u;
            if (i == 0u && s->spkr_cfg_bytes > 0u)
                cprops++;
            node_hdr(b, cprops, 0u);
            if (i == 0u) {
                prop_str(b, "name", "audio-speaker");
            } else {
                snprintf(cname, sizeof(cname), "audio-speaker-%u", i);
                prop_str(b, "name", cname);
            }
            prop_str(b, "compatible", "audio-control,sn012776");
            if (i == 0u && s->spkr_cfg_bytes > 0u) {
                assert(s->spkr_cfg_bytes <= sizeof(spkr_cfg));
                memset(spkr_cfg, 0x11, s->spkr_cfg_bytes);
                prop_raw(b, "speaker-config", spkr_cfg, s->spkr_cfg_bytes);
            }
        }
    }
}

/* ---- FM-1 & FM-2: Verified J813 & J804 exact match --------------------- */

static void test_verified_j813_and_j804(void)
{
    struct adt_builder b;
    struct synth_adt_spec spec;
    struct ntasi_aop_adt_identity id;
    struct ntasi_aop_board_decision dec;
    struct ntasi_aop_dispatch_result disp;

    /* 1. Exact J813 live ADT (0x8142 + J813 + board-id 0x24 + 4 amps + cs42l84) */
    memset(&spec, 0, sizeof(spec));
    spec.target_type = "J813";
    spec.serial = "C02J813TEST01";
    spec.chip_id = NTASI_AOP_CHIP_T8142;
    spec.has_board_id = true;
    spec.board_id = NTASI_AOP_BOARD_ID_J813;
    spec.armio_compat = "arm-io,t8142";
    spec.armio_parent = UINT64_C(0x210000000);
    spec.aop_compat = "iop,ascwrap-v6";
    spec.aop_bus_addr = UINT64_C(0x180600000);
    spec.include_i2c1 = true;
    spec.cs42l84_present = true;
    spec.include_i2c3 = true;
    spec.sn012776_count = 4u;
    spec.spkr_cfg_bytes = 16u;

    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    assert(id.adt_valid && id.walk_complete);
    assert(id.chip_id == NTASI_AOP_CHIP_T8142);
    assert(id.board_id_valid && id.board_id == NTASI_AOP_BOARD_ID_J813);
    assert(id.target_type_valid && strcmp(id.target_type, "j813") == 0);
    assert(id.sgv2_board_valid && strcmp(id.sgv2_board, "j813") == 0);
    assert(id.unit_id_valid);
    assert(id.aop_ascwrap_ver == 6u);
    assert(id.aop_asc_pa == NTASI_AOP_LEGACY_T8142_ASC_PA);
    assert(id.cs42l84_present);
    assert(id.i2c3_seen && id.sn012776_count == 4u && id.spkr_config_amps == 4u);

    ntasi_aop_select_backend(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_T8152);
    assert(disp.t8152_platform == NTASI_AOP_PLAT_T8142);
    assert(disp.from_adt);

    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &dec);
    assert(dec.platform == NTASI_AOP_PLAT_T8142);
    assert(dec.board == NTASI_AOP_BOARD_J813);
    assert(dec.speaker_board_verified);
    assert(dec.expected_amp_count == NTASI_T8142_AMP_COUNT);
    assert(dec.fail_reason == NULL);

    /* Handoff cross-check for J813: exact match passes, J815/J704/J804 rejected! */
    assert(ntasi_aop_t8152_handoff_matches_board(&dec, J813_AUDIO_EXT_MAGIC,
                                                 J813_AUDIO_BOARD_ID, 4u));
    assert(!ntasi_aop_t8152_handoff_matches_board(&dec, J813_AUDIO_EXT_MAGIC,
                                                  J815_AUDIO_BOARD_ID, 6u));
    assert(!ntasi_aop_t8152_handoff_matches_board(&dec, J813_AUDIO_EXT_MAGIC,
                                                  J704_AUDIO_BOARD_ID, 6u));
    assert(!ntasi_aop_t8152_handoff_matches_board(&dec, J813_AUDIO_EXT_MAGIC,
                                                  J813_AUDIO_BOARD_ID, 6u));
    assert(!ntasi_aop_t8152_handoff_matches_board(&dec, 0u, 0u, 0u));

    /* J813 with "J813AP" suffix also normalizes cleanly */
    spec.target_type = "J813AP";
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    assert(strcmp(id.target_type, "j813") == 0);
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &dec);
    assert(dec.board == NTASI_AOP_BOARD_J813 && dec.speaker_board_verified);

    /* J813 with board-id 0x24 only (target-type omitted) still resolves on 0x8142 */
    spec.target_type = NULL;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &dec);
    assert(dec.board == NTASI_AOP_BOARD_J813 && dec.speaker_board_verified);

    /* 2. Exact J804 live ADT (0x8152 + J804 + board-id 0x22 + 6 amps + cs42l84) */
    memset(&spec, 0, sizeof(spec));
    spec.target_type = "J804";
    spec.serial = "C02J804TEST01";
    spec.chip_id = NTASI_AOP_CHIP_T8152;
    spec.has_board_id = true;
    spec.board_id = NTASI_AOP_BOARD_ID_J804;
    spec.armio_compat = "arm-io,t8152";
    spec.armio_parent = UINT64_C(0x200000000);
    spec.aop_compat = "iop,ascwrap-v8";
    spec.aop_bus_addr = UINT64_C(0x110600000);
    spec.include_i2c1 = true;
    spec.cs42l84_present = true;
    spec.include_i2c3 = true;
    spec.sn012776_count = 6u;
    spec.spkr_cfg_bytes = 24u;

    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    assert(id.chip_id == NTASI_AOP_CHIP_T8152);
    assert(id.target_type_valid && strcmp(id.target_type, "j804") == 0);
    assert(id.aop_ascwrap_ver == 8u);
    assert(id.aop_asc_pa == NTASI_AOP_LEGACY_T8152_ASC_PA);
    assert(id.sn012776_count == 6u && id.spkr_config_amps == 6u);

    ntasi_aop_select_backend(&id, NTASI_AOP_LEGACY_T8152_ASC_PA, NTASI_T8152_RES_COUNT, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_T8152);
    assert(disp.t8152_platform == NTASI_AOP_PLAT_T8152);
    assert(disp.from_adt);

    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8152_ASC_PA, NTASI_T8152_RES_COUNT, &dec);
    assert(dec.platform == NTASI_AOP_PLAT_T8152);
    assert(dec.board == NTASI_AOP_BOARD_J804);
    assert(dec.speaker_board_verified);
    assert(dec.expected_amp_count == NTASI_T8152_AMP_COUNT);
    assert(dec.fail_reason == NULL);

    /* Handoff cross-check for J804: ext_magic == 0 passes, J813 ext rejected! */
    assert(ntasi_aop_t8152_handoff_matches_board(&dec, 0u, 0u, 0u));
    assert(!ntasi_aop_t8152_handoff_matches_board(&dec, J813_AUDIO_EXT_MAGIC,
                                                  J813_AUDIO_BOARD_ID, 4u));
}

/* ---- FM-1 & FM-2: Unverified boards FAIL CLOSED for speakers ----------- */

static void test_unverified_boards_fail_closed_for_speakers(void)
{
    struct adt_builder b;
    struct synth_adt_spec spec;
    struct ntasi_aop_adt_identity id;
    struct ntasi_aop_board_decision dec;

    /* J815 (0x8142, 15" MBA, 6 amps, board-id 0x26): MUST NOT alias to J813! */
    memset(&spec, 0, sizeof(spec));
    spec.target_type = "J815";
    spec.chip_id = NTASI_AOP_CHIP_T8142;
    spec.has_board_id = true;
    spec.board_id = J815_AUDIO_BOARD_ID;
    spec.armio_compat = "arm-io,t8142";
    spec.armio_parent = UINT64_C(0x210000000);
    spec.aop_compat = "iop,ascwrap-v6";
    spec.aop_bus_addr = UINT64_C(0x180600000);
    spec.include_i2c1 = true;
    spec.cs42l84_present = true;
    spec.include_i2c3 = true;
    spec.sn012776_count = 6u;
    spec.spkr_cfg_bytes = 24u;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &dec);
    assert(dec.platform == NTASI_AOP_PLAT_T8142);
    assert(dec.board == NTASI_AOP_BOARD_UNVERIFIED);
    assert(!dec.speaker_board_verified);
    assert(dec.expected_amp_count == 0u);
    assert(dec.fail_reason != NULL);
    /* Handoff must NEVER override an unverified board */
    assert(!ntasi_aop_t8152_handoff_matches_board(&dec, J813_AUDIO_EXT_MAGIC,
                                                  J815_AUDIO_BOARD_ID, 6u));

    /* J704 (0x8142, 14" MBP, 6 amps, board-id 0x22): MUST NOT alias to J813! */
    spec.target_type = "J704";
    spec.board_id = J704_AUDIO_BOARD_ID;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &dec);
    assert(dec.platform == NTASI_AOP_PLAT_T8142);
    assert(dec.board == NTASI_AOP_BOARD_UNVERIFIED);
    assert(!dec.speaker_board_verified);
    assert(dec.expected_amp_count == 0u);

    /* J873g (0x8152, Mac mini desktop, 1 amp, board-id 0x24 == J813's board-id!):
     * MUST NOT alias to J804 6-amp OR J813 4-amp! */
    memset(&spec, 0, sizeof(spec));
    spec.target_type = "J873g";
    spec.chip_id = NTASI_AOP_CHIP_T8152;
    spec.has_board_id = true;
    spec.board_id = 0x24u; /* collides numerically with J813! */
    spec.armio_compat = "arm-io,t8152";
    spec.armio_parent = UINT64_C(0x200000000);
    spec.aop_compat = "iop,ascwrap-v8";
    spec.aop_bus_addr = UINT64_C(0x110600000);
    spec.include_i2c1 = true;
    spec.cs42l84_present = true;
    spec.include_i2c3 = true;
    spec.sn012776_count = 1u;
    spec.spkr_cfg_bytes = 4u;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8152_ASC_PA, NTASI_T8152_RES_COUNT, &dec);
    assert(dec.platform == NTASI_AOP_PLAT_T8152);
    assert(dec.board == NTASI_AOP_BOARD_UNVERIFIED);
    assert(!dec.speaker_board_verified);
    assert(dec.expected_amp_count == 0u);
    assert(!ntasi_aop_t8152_handoff_matches_board(&dec, 0u, 0u, 0u));

    /* J833ct (0x8152, 4 amps): MUST NOT alias to J804! */
    spec.target_type = "J833ct";
    spec.sn012776_count = 4u;
    spec.spkr_cfg_bytes = 16u;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8152_ASC_PA, NTASI_T8152_RES_COUNT, &dec);
    assert(dec.platform == NTASI_AOP_PLAT_T8152);
    assert(dec.board == NTASI_AOP_BOARD_UNVERIFIED);
    assert(!dec.speaker_board_verified);
    assert(dec.expected_amp_count == 0u);

    /* Unknown target-type on both T8142 and T8152 -> FAIL CLOSED */
    spec.target_type = "J999";
    spec.has_board_id = false;
    spec.include_i2c3 = false;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8152_ASC_PA, NTASI_T8152_RES_COUNT, &dec);
    assert(!dec.speaker_board_verified && dec.board == NTASI_AOP_BOARD_UNVERIFIED);

    /* Conflict: J813 target-type with J815 board-id 0x26 -> FAIL CLOSED */
    memset(&spec, 0, sizeof(spec));
    spec.target_type = "J813";
    spec.chip_id = NTASI_AOP_CHIP_T8142;
    spec.has_board_id = true;
    spec.board_id = J815_AUDIO_BOARD_ID;
    spec.include_i2c3 = true;
    spec.sn012776_count = 4u;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &dec);
    assert(!dec.speaker_board_verified && dec.board == NTASI_AOP_BOARD_UNVERIFIED);

    /* Conflict: J813 target-type + 0x24 board-id BUT 6 amps on i2c3 -> FAIL CLOSED */
    spec.board_id = NTASI_AOP_BOARD_ID_J813;
    spec.sn012776_count = 6u;
    spec.spkr_cfg_bytes = 24u;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &dec);
    assert(!dec.speaker_board_verified && dec.board == NTASI_AOP_BOARD_UNVERIFIED);

    /* Conflict: J813 with empty i2c3 (0 amps on a speakerless chassis) -> FAIL CLOSED */
    spec.sn012776_count = 0u;
    spec.spkr_cfg_bytes = 0u;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &dec);
    assert(!dec.speaker_board_verified && dec.board == NTASI_AOP_BOARD_UNVERIFIED);

    /* Conflict: J804 target-type with 1 amp on i2c3 -> FAIL CLOSED */
    memset(&spec, 0, sizeof(spec));
    spec.target_type = "J804";
    spec.chip_id = NTASI_AOP_CHIP_T8152;
    spec.has_board_id = true;
    spec.board_id = NTASI_AOP_BOARD_ID_J804;
    spec.include_i2c3 = true;
    spec.sn012776_count = 1u;
    spec.spkr_cfg_bytes = 4u;
    build_synth_adt(&b, &spec);
    assert(ntasi_aop_adt_parse_identity(b.data, b.len, &id));
    ntasi_aop_t8152_resolve_board(&id, NTASI_AOP_LEGACY_T8152_ASC_PA, NTASI_T8152_RES_COUNT, &dec);
    assert(!dec.speaker_board_verified && dec.board == NTASI_AOP_BOARD_UNVERIFIED);

    /* Missing live ADT identity (NULL or zeroed) on both T8142 and T8152 -> FAIL CLOSED */
    ntasi_aop_t8152_resolve_board(NULL, NTASI_AOP_LEGACY_T8142_ASC_PA, NTASI_T8142_RES_COUNT, &dec);
    assert(dec.platform == NTASI_AOP_PLAT_T8142);
    assert(dec.board == NTASI_AOP_BOARD_UNVERIFIED);
    assert(!dec.speaker_board_verified);
    assert(dec.expected_amp_count == 0u);

    ntasi_aop_t8152_resolve_board(NULL, NTASI_AOP_LEGACY_T8152_ASC_PA, NTASI_T8152_RES_COUNT, &dec);
    assert(dec.platform == NTASI_AOP_PLAT_T8152);
    assert(dec.board == NTASI_AOP_BOARD_UNVERIFIED);
    assert(!dec.speaker_board_verified);
    assert(dec.expected_amp_count == 0u);

    /* Unknown ASC PA + missing ADT -> platform UNSUPPORTED! */
    ntasi_aop_t8152_resolve_board(NULL, UINT64_C(0x400000000), NTASI_T8152_RES_COUNT, &dec);
    assert(dec.platform == NTASI_AOP_PLAT_UNSUPPORTED);
    assert(!dec.speaker_board_verified);
}

/* ---- FM-3: Multi-SoC ADT-first backend dispatch & legacy fallback ------ */

static void test_multisoc_adt_first_dispatch(void)
{
    static const struct {
        uint32_t chip_id;
        uint32_t ascwrap_ver;
        uint64_t asc_pa;
        uint32_t mem_count;
        enum ntasi_aop_backend expect_backend;
        enum ntasi_aop_t8152_platform expect_plat;
    } cases[] = {
        /* Legacy T600x (M1 Pro/Max/Ultra) */
        { NTASI_AOP_CHIP_T6000, 4u, NTASI_AOP_LEGACY_J316S_ASC_PA, 5u,
          NTASI_AOP_BACKEND_LEGACY_T6000, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6001, 4u, UINT64_C(0x293400000), 5u,
          NTASI_AOP_BACKEND_LEGACY_T6000, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6002, 4u, UINT64_C(0x293400000), 4u,
          NTASI_AOP_BACKEND_LEGACY_T6000, NTASI_AOP_PLAT_UNSUPPORTED },
        /* Legacy T8110 (M2 / M2 Pro/Max/Ultra) */
        { NTASI_AOP_CHIP_T8112, 4u, UINT64_C(0x24A400000), 4u,
          NTASI_AOP_BACKEND_LEGACY_T8110, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6020, 4u, NTASI_AOP_LEGACY_J414S_ASC_PA, 4u,
          NTASI_AOP_BACKEND_LEGACY_T8110, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6021, 4u, UINT64_C(0x2A6400000), 4u,
          NTASI_AOP_BACKEND_LEGACY_T8110, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6022, 4u, UINT64_C(0x2A6400000), 4u,
          NTASI_AOP_BACKEND_LEGACY_T8110, NTASI_AOP_PLAT_UNSUPPORTED },
        /* T6030 unlocked 4-level DART family (M3 / M3 Pro/Max/Ultra / M4 / M4 Pro/Max) */
        { NTASI_AOP_CHIP_T8122, 6u, UINT64_C(0x2F4400000), 4u,
          NTASI_AOP_BACKEND_T6030, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6030, 6u, NTASI_AOP_LEGACY_T6030_ASC_PA, 4u,
          NTASI_AOP_BACKEND_T6030, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6031, 6u, NTASI_AOP_LEGACY_T6031_ASC_PA, 4u,
          NTASI_AOP_BACKEND_T6030, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6032, 6u, UINT64_C(0x2A8400000), 4u,
          NTASI_AOP_BACKEND_T6030, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6034, 6u, NTASI_AOP_LEGACY_T6031_ASC_PA, 4u,
          NTASI_AOP_BACKEND_T6030, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T8132, 6u, NTASI_AOP_LEGACY_T8132_ASC_PA, 4u,
          NTASI_AOP_BACKEND_T6030, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6040, 6u, NTASI_AOP_LEGACY_T604X_ASC_PA, 4u,
          NTASI_AOP_BACKEND_T6030, NTASI_AOP_PLAT_UNSUPPORTED },
        { NTASI_AOP_CHIP_T6041, 6u, NTASI_AOP_LEGACY_T604X_ASC_PA, 4u,
          NTASI_AOP_BACKEND_T6030, NTASI_AOP_PLAT_UNSUPPORTED },
        /* T8142 (M5) & T8152 (M6) locked-DART Aura handoff family */
        { NTASI_AOP_CHIP_T8142, 6u, NTASI_AOP_LEGACY_T8142_ASC_PA, 13u,
          NTASI_AOP_BACKEND_T8152, NTASI_AOP_PLAT_T8142 },
        { NTASI_AOP_CHIP_T8152, 8u, NTASI_AOP_LEGACY_T8152_ASC_PA, 12u,
          NTASI_AOP_BACKEND_T8152, NTASI_AOP_PLAT_T8152 },
    };
    static const uint32_t unsupported_chips[] = {
        0x8103u, /* M1: dart,t8020 4 KiB page not supported by legacy T8110/T6000 path */
        0x6050u, /* M5 Pro: unverified */
        0x6051u, /* M5 Max: unverified */
        0x6052u, /* M5 Ultra: unverified */
        0x9999u, /* unknown silicon */
    };
    size_t i;
    struct ntasi_aop_adt_identity id;
    struct ntasi_aop_dispatch_result disp;

    for (i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&id, 0, sizeof(id));
        id.adt_valid = true;
        id.chip_id = cases[i].chip_id;
        id.aop_ascwrap_ver = cases[i].ascwrap_ver;
        id.aop_asc_pa = cases[i].asc_pa;

        ntasi_aop_select_backend(&id, cases[i].asc_pa, cases[i].mem_count, &disp);
        assert(disp.backend == cases[i].expect_backend);
        assert(disp.t8152_platform == cases[i].expect_plat);
        assert(disp.from_adt);
        assert(disp.chip_id == cases[i].chip_id);

        /* Mismatched _CRS[0] PA vs live ADT /arm-io/aop PA MUST fail closed as CONFLICT! */
        ntasi_aop_select_backend(&id, cases[i].asc_pa + 0x10000ULL, cases[i].mem_count, &disp);
        assert(disp.backend == NTASI_AOP_BACKEND_CONFLICT);
    }

    /* T8132 (0x8132) with 13 windows or T8142 (0x8142) with 4 windows -> UNSUPPORTED/CONFLICT */
    memset(&id, 0, sizeof(id));
    id.adt_valid = true;
    id.chip_id = NTASI_AOP_CHIP_T8132;
    id.aop_ascwrap_ver = 6u;
    id.aop_asc_pa = NTASI_AOP_LEGACY_T8132_ASC_PA;
    ntasi_aop_select_backend(&id, NTASI_AOP_LEGACY_T8132_ASC_PA, 13u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_UNSUPPORTED);

    id.chip_id = NTASI_AOP_CHIP_T8142;
    ntasi_aop_select_backend(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, 4u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_UNSUPPORTED);

    /* ascwrap-v* compatible mismatch (e.g. T8152 claiming ascwrap-v4) -> CONFLICT */
    memset(&id, 0, sizeof(id));
    id.adt_valid = true;
    id.chip_id = NTASI_AOP_CHIP_T8152;
    id.aop_ascwrap_ver = 4u;
    id.aop_asc_pa = NTASI_AOP_LEGACY_T8152_ASC_PA;
    ntasi_aop_select_backend(&id, NTASI_AOP_LEGACY_T8152_ASC_PA, 12u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_CONFLICT);

    /* Unrecognized / unverified SoCs MUST fail closed */
    for (i = 0u; i < sizeof(unsupported_chips) / sizeof(unsupported_chips[0]); i++) {
        memset(&id, 0, sizeof(id));
        id.adt_valid = true;
        id.chip_id = unsupported_chips[i];
        ntasi_aop_select_backend(&id, NTASI_AOP_LEGACY_J414S_ASC_PA, 4u, &disp);
        assert(disp.backend == NTASI_AOP_BACKEND_UNSUPPORTED);
        ntasi_aop_select_backend(&id, NTASI_AOP_LEGACY_T8142_ASC_PA, 13u, &disp);
        assert(disp.backend == NTASI_AOP_BACKEND_UNSUPPORTED);
    }

    /* Legacy no-ADT _CRS fallbacks still work for verified shapes and fail closed otherwise */
    ntasi_aop_select_backend(NULL, NTASI_AOP_LEGACY_J316S_ASC_PA, 5u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_LEGACY_T6000 && !disp.from_adt);

    ntasi_aop_select_backend(NULL, NTASI_AOP_LEGACY_J414S_ASC_PA, 4u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_LEGACY_T8110 && !disp.from_adt);

    ntasi_aop_select_backend(NULL, NTASI_AOP_LEGACY_T6030_ASC_PA, 4u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_T6030 && !disp.from_adt);

    ntasi_aop_select_backend(NULL, NTASI_AOP_LEGACY_T6031_ASC_PA, 4u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_T6030 && !disp.from_adt);

    ntasi_aop_select_backend(NULL, NTASI_AOP_LEGACY_T604X_ASC_PA, 4u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_T6030 && !disp.from_adt);

    ntasi_aop_select_backend(NULL, NTASI_AOP_LEGACY_T8132_ASC_PA, 4u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_T6030 && !disp.from_adt);

    ntasi_aop_select_backend(NULL, NTASI_AOP_LEGACY_T8142_ASC_PA, 13u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_T8152 &&
           disp.t8152_platform == NTASI_AOP_PLAT_T8142 && !disp.from_adt);

    ntasi_aop_select_backend(NULL, NTASI_AOP_LEGACY_T8152_ASC_PA, 12u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_T8152 &&
           disp.t8152_platform == NTASI_AOP_PLAT_T8152 && !disp.from_adt);

    /* Unrecognized _CRS PA with no ADT -> FAIL CLOSED */
    ntasi_aop_select_backend(NULL, UINT64_C(0x2F4400000), 4u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_UNSUPPORTED);
    ntasi_aop_select_backend(NULL, UINT64_C(0x0), 4u, &disp);
    assert(disp.backend == NTASI_AOP_BACKEND_UNSUPPORTED);
}

static void test_corrupt_adt_rejected(void)
{
    struct ntasi_aop_adt_identity id;
    const uint8_t garbage[64] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu };

    assert(!ntasi_aop_adt_parse_identity(NULL, 0u, &id));
    assert(!ntasi_aop_adt_parse_identity(garbage, sizeof(garbage), &id));
    assert(!id.adt_valid);
    assert(id.chip_id == 0u);
    assert(!id.target_type_valid);
}

int main(void)
{
    test_corrupt_adt_rejected();
    test_verified_j813_and_j804();
    test_unverified_boards_fail_closed_for_speakers();
    test_multisoc_adt_first_dispatch();
    printf("apple-aop-platform: all tests passed\n");
    return 0;
}
