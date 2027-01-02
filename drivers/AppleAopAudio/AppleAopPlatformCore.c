/* SPDX-License-Identifier: MIT */
/*
 * ADT-keyed multi-SoC AOP backend dispatcher and fail-closed speaker-board
 * resolver for AppleAopAudio. See AppleAopPlatformCore.h.
 */

#include "AppleAopPlatformCore.h"
#include "AppleAopT8142Core.h"
#include "../../common/adt/AppleAdtCore.h"

#include <string.h>

static bool aop_streq(const char *a, const char *b)
{
    if (a == NULL || b == NULL)
        return false;
    while (*a != '\0' && *b != '\0') {
        if (*a != *b)
            return false;
        a++;
        b++;
    }
    return *a == *b;
}

static bool aop_normalize_target_type(const uint8_t *val, uint32_t size,
                                      char out[NTASI_AOP_TARGET_TYPE_MAX])
{
    uint32_t n = 0u;
    uint32_t i;

    if (val == NULL || size == 0u || out == NULL)
        return false;

    memset(out, 0, NTASI_AOP_TARGET_TYPE_MAX);
    for (i = 0u; i < size && n + 1u < NTASI_AOP_TARGET_TYPE_MAX; i++) {
        uint8_t ch = val[i];
        if (ch == 0u)
            break;
        if (ch >= (uint8_t)'A' && ch <= (uint8_t)'Z')
            ch = (uint8_t)(ch - (uint8_t)'A' + (uint8_t)'a');
        if ((ch >= (uint8_t)'a' && ch <= (uint8_t)'z') ||
            (ch >= (uint8_t)'0' && ch <= (uint8_t)'9') ||
            ch == (uint8_t)'-' || ch == (uint8_t)'_') {
            out[n++] = (char)ch;
        }
    }
    if (n > 2u && out[n - 2u] == 'a' && out[n - 1u] == 'p')
        n -= 2u;
    out[n] = '\0';
    return n > 0u;
}

static bool aop_adt_root_valid(const uint8_t *buf, uint32_t size)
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

struct aop_adt_walk_ctx {
    struct ntasi_aop_adt_identity *id;
    APPLE_ADT_ARMIO_ROOT           root;
    bool                           has_aurora_spkr_id;
    bool                           aop_reg_valid;
    uint64_t                       aop_reg_bus;
    uint64_t                       aop_reg_size;
};

static int aop_adt_walk_cb(const char *const *path,
                           const uint32_t *path_len,
                           uint32_t depth,
                           const char *prop_name,
                           const uint8_t *prop_val,
                           uint32_t prop_size,
                           uint32_t prop_raw_size,
                           void *user_ctx)
{
    struct aop_adt_walk_ctx *ctx = (struct aop_adt_walk_ctx *)user_ctx;
    struct ntasi_aop_adt_identity *id = ctx->id;

    (void)prop_raw_size;

    if (depth == 0u) {
        if (!id->target_type_valid && AppleAdtStrEq(prop_name, 32u, "target-type")) {
            if (aop_normalize_target_type(prop_val, prop_size, id->target_type))
                id->target_type_valid = true;
            if (ntasi_sgv2_board_from_target_type(prop_val, prop_size, id->sgv2_board))
                id->sgv2_board_valid = true;
        } else if (!id->unit_id_valid && AppleAdtStrEq(prop_name, 32u, "serial-number")) {
            if (ntasi_sgv2_compute_unit_id(prop_val, prop_size, id->unit_id_sha256))
                id->unit_id_valid = true;
        }
        return 1;
    }

    if (depth == 1u) {
        (void)AppleAdtHandleArmIoRootProp(&ctx->root, path, path_len, depth,
                                          prop_name, prop_val, prop_size);
        if (AppleAdtStrEq(path[1], path_len[1], "chosen")) {
            if (AppleAdtStrEq(prop_name, 32u, "aurora,speaker-id") && prop_size == 4u) {
                id->speaker_id = ((uint32_t)prop_val[0] << 24) |
                                 ((uint32_t)prop_val[1] << 16) |
                                 ((uint32_t)prop_val[2] << 8) |
                                 (uint32_t)prop_val[3];
                id->speaker_id_valid = true;
                ctx->has_aurora_spkr_id = true;
            } else if (!ctx->has_aurora_spkr_id &&
                       AppleAdtStrEq(prop_name, 32u, "asahi,speaker-id") && prop_size == 4u) {
                id->speaker_id = ((uint32_t)prop_val[0] << 24) |
                                 ((uint32_t)prop_val[1] << 16) |
                                 ((uint32_t)prop_val[2] << 8) |
                                 (uint32_t)prop_val[3];
                id->speaker_id_valid = true;
            }
        }
        return 1;
    }

    if (!AppleAdtStrEq(path[1], path_len[1], "arm-io"))
        return 1;

    if (depth == 2u) {
        if (AppleAdtStrEq(path[2], path_len[2], "aop")) {
            if (AppleAdtStrEq(prop_name, 32u, "compatible")) {
                if (AppleAdtCompatListContains(prop_val, prop_size, "iop,ascwrap-v8"))
                    id->aop_ascwrap_ver = 8u;
                else if (AppleAdtCompatListContains(prop_val, prop_size, "iop,ascwrap-v6"))
                    id->aop_ascwrap_ver = 6u;
                else if (AppleAdtCompatListContains(prop_val, prop_size, "iop,ascwrap-v4"))
                    id->aop_ascwrap_ver = 4u;
            } else if (!ctx->aop_reg_valid &&
                       AppleAdtStrEq(prop_name, 32u, "reg") && prop_size >= 16u) {
                ctx->aop_reg_bus = AppleAdtRd64(prop_val + 0u);
                ctx->aop_reg_size = AppleAdtRd64(prop_val + 8u);
                ctx->aop_reg_valid = (ctx->aop_reg_size > 0ULL);
            }
        } else if (AppleAdtStrEq(path[2], path_len[2], "i2c1")) {
            id->i2c1_seen = true;
        } else if (AppleAdtStrEq(path[2], path_len[2], "i2c3")) {
            id->i2c3_seen = true;
        }
        return 1;
    }

    if (depth == 3u) {
        if (AppleAdtStrEq(path[2], path_len[2], "i2c1")) {
            id->i2c1_seen = true;
            if (AppleAdtStrEq(prop_name, 32u, "compatible")) {
                if (AppleAdtCompatListContains(prop_val, prop_size, "audio-control,cs42l84")) {
                    id->cs42l84_present = true;
                } else if (AppleAdtCompatListContains(prop_val, prop_size, "audio-control,sn012776") ||
                           AppleAdtCompatListContains(prop_val, prop_size, "audio-control,tas2764")) {
                    id->sn012776_count++;
                }
            }
        } else if (AppleAdtStrEq(path[2], path_len[2], "i2c2")) {
            if (AppleAdtStrEq(prop_name, 32u, "compatible") &&
                AppleAdtCompatListContains(prop_val, prop_size, "audio-control,cs42l84")) {
                id->cs42l84_present = true;
            }
        } else if (AppleAdtStrEq(path[2], path_len[2], "i2c3")) {
            id->i2c3_seen = true;
            if (AppleAdtStrEq(prop_name, 32u, "compatible")) {
                if (AppleAdtCompatListContains(prop_val, prop_size, "audio-control,sn012776") ||
                    AppleAdtCompatListContains(prop_val, prop_size, "audio-control,tas2764")) {
                    id->sn012776_count++;
                }
            } else if (AppleAdtStrEq(path[3], path_len[3], "audio-speaker") &&
                       AppleAdtStrEq(prop_name, 32u, "speaker-config") &&
                       prop_size >= 4u && (prop_size % 4u) == 0u) {
                id->spkr_config_amps = prop_size / 4u;
            }
        }
    }

    return 1;
}

bool ntasi_aop_adt_parse_identity(const uint8_t *adt_bytes,
                                  uint32_t adt_size,
                                  struct ntasi_aop_adt_identity *out)
{
    struct aop_adt_walk_ctx ctx;
    int walk_ok;

    if (out == NULL)
        return false;
    memset(out, 0, sizeof(*out));

    if (!aop_adt_root_valid(adt_bytes, adt_size))
        return false;

    memset(&ctx, 0, sizeof(ctx));
    ctx.id = out;
    walk_ok = AppleAdtWalkProps(adt_bytes, adt_size, aop_adt_walk_cb, &ctx);

    out->chip_id = AppleAdtRootChipId(&ctx.root);
    if (ctx.root.BoardIdValid != 0u) {
        out->board_id = ctx.root.BoardId;
        out->board_id_valid = true;
    }
    if (ctx.aop_reg_valid && ctx.root.RangeCount > 0u) {
        out->aop_asc_pa = AppleAdtTranslateArmIoAddr(
            ctx.root.Ranges, ctx.root.RangeCount,
            ctx.aop_reg_bus, ctx.aop_reg_size);
    }
    out->walk_complete = (walk_ok != 0);
    out->adt_valid = (out->chip_id != 0u || out->target_type_valid || out->board_id_valid);
    return out->adt_valid;
}

void ntasi_aop_select_backend(const struct ntasi_aop_adt_identity *adt,
                              uint64_t first_asc_pa,
                              uint32_t mem_count,
                              struct ntasi_aop_dispatch_result *out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));

    /* Primary path: live ADT chip-id + /arm-io/aop compatible & PA cross-check. */
    if (adt != NULL && adt->adt_valid && adt->chip_id != 0u) {
        uint32_t expect_ascwrap = 0u;
        enum ntasi_aop_backend backend = NTASI_AOP_BACKEND_UNSUPPORTED;
        enum ntasi_aop_t8152_platform plat = NTASI_AOP_PLAT_UNSUPPORTED;

        out->from_adt = true;
        out->chip_id = adt->chip_id;

        /* Cross-check _CRS[0] against live ADT translated /arm-io/aop reg[0]. */
        if (adt->aop_asc_pa != 0ULL && first_asc_pa != 0ULL &&
            adt->aop_asc_pa != first_asc_pa) {
            out->backend = NTASI_AOP_BACKEND_CONFLICT;
            return;
        }

        switch (adt->chip_id) {
        case NTASI_AOP_CHIP_T6000:
        case NTASI_AOP_CHIP_T6001:
        case NTASI_AOP_CHIP_T6002:
            if (mem_count == 4u || mem_count == 5u) {
                backend = NTASI_AOP_BACKEND_LEGACY_T6000;
                expect_ascwrap = 4u;
            }
            break;

        case NTASI_AOP_CHIP_T8112:
        case NTASI_AOP_CHIP_T6020:
        case NTASI_AOP_CHIP_T6021:
        case NTASI_AOP_CHIP_T6022:
            if (mem_count == 4u) {
                backend = NTASI_AOP_BACKEND_LEGACY_T8110;
                expect_ascwrap = 4u;
            }
            break;

        case NTASI_AOP_CHIP_T8122:
        case NTASI_AOP_CHIP_T6030:
        case NTASI_AOP_CHIP_T6031:
        case NTASI_AOP_CHIP_T6032:
        case NTASI_AOP_CHIP_T6034:
        case NTASI_AOP_CHIP_T8132:
        case NTASI_AOP_CHIP_T6040:
        case NTASI_AOP_CHIP_T6041:
            if (mem_count == 4u) {
                backend = NTASI_AOP_BACKEND_T6030;
                expect_ascwrap = 6u;
            }
            break;

        case NTASI_AOP_CHIP_T6050:
            if (mem_count >= NTASI_T6050_RES_COUNT) {
                backend = NTASI_AOP_BACKEND_T8152;
                plat = NTASI_AOP_PLAT_T6050;
                expect_ascwrap = 6u;
            }
            break;

        case NTASI_AOP_CHIP_T8142:
            if (mem_count >= NTASI_T8142_RES_COUNT) {
                backend = NTASI_AOP_BACKEND_T8152;
                plat = NTASI_AOP_PLAT_T8142;
                expect_ascwrap = 6u;
            }
            break;

        case NTASI_AOP_CHIP_T8152:
            if (mem_count >= NTASI_T8152_RES_COUNT) {
                backend = NTASI_AOP_BACKEND_T8152;
                plat = NTASI_AOP_PLAT_T8152;
                expect_ascwrap = 8u;
            }
            break;

        default:
            /* Unrecognized or unverified silicon fails closed. */
            backend = NTASI_AOP_BACKEND_UNSUPPORTED;
            break;
        }

        if (backend != NTASI_AOP_BACKEND_UNSUPPORTED &&
            expect_ascwrap != 0u &&
            adt->aop_ascwrap_ver != 0u &&
            adt->aop_ascwrap_ver != expect_ascwrap) {
            out->backend = NTASI_AOP_BACKEND_CONFLICT;
            out->t8152_platform = NTASI_AOP_PLAT_UNSUPPORTED;
            return;
        }

        out->backend = backend;
        out->t8152_platform = plat;
        return;
    }

    /*
     * Verified legacy fallback ONLY when live ADT is unavailable:
     * match known ACPI _CRS window counts and ASC physical bases.
     */
    if (first_asc_pa == NTASI_AOP_LEGACY_T8152_ASC_PA &&
        mem_count >= NTASI_T8152_RES_COUNT) {
        out->backend = NTASI_AOP_BACKEND_T8152;
        out->t8152_platform = NTASI_AOP_PLAT_T8152;
        return;
    }
    if (first_asc_pa == NTASI_AOP_LEGACY_T6050_ASC_PA &&
        mem_count >= NTASI_T6050_RES_COUNT) {
        out->backend = NTASI_AOP_BACKEND_T8152;
        out->t8152_platform = NTASI_AOP_PLAT_T6050;
        return;
    }
    if (first_asc_pa == NTASI_AOP_LEGACY_T8142_ASC_PA &&
        mem_count >= NTASI_T8142_RES_COUNT) {
        out->backend = NTASI_AOP_BACKEND_T8152;
        out->t8152_platform = NTASI_AOP_PLAT_T8142;
        return;
    }
    if ((first_asc_pa == NTASI_AOP_LEGACY_T6030_ASC_PA ||
         first_asc_pa == NTASI_AOP_LEGACY_T6031_ASC_PA ||
         first_asc_pa == NTASI_AOP_LEGACY_T604X_ASC_PA ||
         first_asc_pa == NTASI_AOP_LEGACY_T8132_ASC_PA) &&
        mem_count == 4u) {
        out->backend = NTASI_AOP_BACKEND_T6030;
        return;
    }
    if (first_asc_pa == NTASI_AOP_LEGACY_J316S_ASC_PA && mem_count == 5u) {
        out->backend = NTASI_AOP_BACKEND_LEGACY_T6000;
        return;
    }
    if (first_asc_pa == NTASI_AOP_LEGACY_J414S_ASC_PA && mem_count == 4u) {
        out->backend = NTASI_AOP_BACKEND_LEGACY_T8110;
        return;
    }

    out->backend = NTASI_AOP_BACKEND_UNSUPPORTED;
}

static bool aop_codec_count_compatible(const struct ntasi_aop_adt_identity *adt,
                                       uint32_t expected_amps)
{
    if (adt->sn012776_count > 0u && adt->sn012776_count != expected_amps)
        return false;
    if (adt->spkr_config_amps > 0u && adt->spkr_config_amps != expected_amps)
        return false;
    if (adt->i2c3_seen && adt->sn012776_count == 0u)
        return false;
    return true;
}

void ntasi_aop_t8152_resolve_board(const struct ntasi_aop_adt_identity *adt,
                                   uint64_t first_asc_pa,
                                   uint32_t mem_count,
                                   struct ntasi_aop_board_decision *out)
{
    struct ntasi_aop_dispatch_result disp;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->platform = NTASI_AOP_PLAT_UNSUPPORTED;
    out->board = NTASI_AOP_BOARD_UNVERIFIED;
    out->speaker_board_verified = false;
    out->expected_amp_count = 0u;

    ntasi_aop_select_backend(adt, first_asc_pa, mem_count, &disp);
    if (disp.backend != NTASI_AOP_BACKEND_T8152) {
        out->fail_reason = (disp.backend == NTASI_AOP_BACKEND_CONFLICT)
                               ? "ADT/ACPI conflict"
                               : "unsupported SoC or _CRS layout";
        return;
    }

    out->platform = disp.t8152_platform;

    if (adt == NULL || !adt->adt_valid || adt->chip_id == 0u) {
        out->fail_reason = "missing live ADT identity";
        return;
    }

    switch (out->platform) {
    case NTASI_AOP_PLAT_T6050: {
        bool target_j714s = adt->target_type_valid && aop_streq(adt->target_type, "j714s");
        bool board_j714s = adt->board_id_valid && (adt->board_id == NTASI_AOP_BOARD_ID_J714S);

        if (adt->target_type_valid && !target_j714s) {
            out->fail_reason = "unverified T6050 target-type";
            return;
        }
        if (adt->board_id_valid && !board_j714s) {
            out->fail_reason = "unverified or conflicting T6050 board-id";
            return;
        }
        if (!target_j714s && !board_j714s) {
            out->fail_reason = "missing J714s target-type/board-id";
            return;
        }
        if (!aop_codec_count_compatible(adt, NTASI_T8142_J815_AMP_COUNT)) {
            out->fail_reason = "ADT speaker amp count disagrees with J714s (6)";
            return;
        }

        out->board = NTASI_AOP_BOARD_J714S;
        out->speaker_board_verified = true;
        out->expected_amp_count = NTASI_T8142_J815_AMP_COUNT;
        out->fail_reason = NULL;
        return;
    }

    case NTASI_AOP_PLAT_T8142: {
        bool target_j813 = adt->target_type_valid && aop_streq(adt->target_type, "j813");
        bool board_j813 = adt->board_id_valid && (adt->board_id == NTASI_AOP_BOARD_ID_J813);

        if (adt->target_type_valid && !target_j813) {
            out->fail_reason = "unverified T8142 target-type";
            return;
        }
        if (adt->board_id_valid && !board_j813) {
            out->fail_reason = "unverified or conflicting T8142 board-id";
            return;
        }
        if (!target_j813 && !board_j813) {
            out->fail_reason = "missing J813 target-type/board-id";
            return;
        }
        if (!aop_codec_count_compatible(adt, NTASI_T8142_AMP_COUNT)) {
            out->fail_reason = "ADT speaker amp count disagrees with J813 (4)";
            return;
        }

        out->board = NTASI_AOP_BOARD_J813;
        out->speaker_board_verified = true;
        out->expected_amp_count = NTASI_T8142_AMP_COUNT;
        out->fail_reason = NULL;
        return;
    }

    case NTASI_AOP_PLAT_T8152: {
        bool target_j804 = adt->target_type_valid && aop_streq(adt->target_type, "j804");
        bool board_j804_conflict =
            adt->board_id_valid && (adt->board_id != NTASI_AOP_BOARD_ID_J804);

        if (!target_j804) {
            out->fail_reason = adt->target_type_valid
                                   ? "unverified T8152 target-type"
                                   : "missing J804 target-type";
            return;
        }
        if (board_j804_conflict) {
            out->fail_reason = "conflicting T8152 board-id";
            return;
        }
        if (!aop_codec_count_compatible(adt, NTASI_T8152_AMP_COUNT)) {
            out->fail_reason = "ADT speaker amp count disagrees with J804 (6)";
            return;
        }

        out->board = NTASI_AOP_BOARD_J804;
        out->speaker_board_verified = true;
        out->expected_amp_count = NTASI_T8152_AMP_COUNT;
        out->fail_reason = NULL;
        return;
    }

    default:
        out->fail_reason = "unsupported platform";
        return;
    }
}

bool ntasi_aop_t8152_handoff_matches_board(const struct ntasi_aop_board_decision *dec,
                                           uint32_t ext_magic,
                                           uint32_t ext_board_id,
                                           uint32_t ext_amp_count)
{
    if (dec == NULL || !dec->speaker_board_verified)
        return false;

    switch (dec->board) {
    case NTASI_AOP_BOARD_J714S:
        return ext_magic == J813_AUDIO_EXT_MAGIC &&
               ext_board_id == J714S_AUDIO_BOARD_ID &&
               ext_amp_count == NTASI_T8142_J815_AMP_COUNT;

    case NTASI_AOP_BOARD_J813:
        return ext_magic == J813_AUDIO_EXT_MAGIC &&
               ext_board_id == J813_AUDIO_BOARD_ID &&
               ext_amp_count == NTASI_T8142_AMP_COUNT;

    case NTASI_AOP_BOARD_J804:
        return ext_magic == 0u;

    default:
        return false;
    }
}
