/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_PLATFORM_CORE_H
#define NTASI_APPLE_AOP_PLATFORM_CORE_H

/*
 * ADT-keyed multi-SoC AOP backend dispatcher and fail-closed speaker-board
 * resolver for AppleAopAudio (host-testable pure-C11 seam: zero WDK headers,
 * zero MMIO, zero floating point).
 *
 * Solves two classes of multi-SoC hazards:
 *   1. Binary J804/J813 speaker-amp aliasing on T8142/T8152:
 *      Board and amplifier-table selection is keyed on live ADT identity
 *      (chip-id + root target-type / /chosen/board-id + /arm-io/i2c3 codec
 *      presence). Only hardware-verified J813 (0x8142 + J813 / board-id 0x24,
 *      4x SN012776) and J804 (0x8152 + J804 / board-id 0x22, 6x SN012776)
 *      unlock speaker amp bring-up. Unverified boards (e.g. J815, J704,
 *      J873g, J833ct), conflicting metadata, or missing live ADT identity
 *      FAIL CLOSED for speaker amplifiers while preserving safe non-speaker
 *      subsystems (internal mics, headphone jack, sensor broker).
 *   2. Hardcoded physical ASC base-address dispatch:
 *      Backend routing prefers live ADT chip-id + /arm-io/aop compatible and
 *      translated ASC base (cross-checked against _CRS[0]), keeping legacy
 *      _CRS PA matching strictly as verified fallback when live ADT is
 *      unavailable and failing closed on unrecognized silicon.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../AppleMcaAudio/AppleMcaSgv2Core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Normalized target-type buffer length (fits "j833ct" and future codenames). */
#define NTASI_AOP_TARGET_TYPE_MAX         16u

/* Verified chip IDs across M1-M6 families. */
#define NTASI_AOP_CHIP_T6000              0x6000u
#define NTASI_AOP_CHIP_T6001              0x6001u
#define NTASI_AOP_CHIP_T6002              0x6002u
#define NTASI_AOP_CHIP_T8112              0x8112u
#define NTASI_AOP_CHIP_T6020              0x6020u
#define NTASI_AOP_CHIP_T6021              0x6021u
#define NTASI_AOP_CHIP_T6022              0x6022u
#define NTASI_AOP_CHIP_T8122              0x8122u
#define NTASI_AOP_CHIP_T6030              0x6030u
#define NTASI_AOP_CHIP_T6031              0x6031u
#define NTASI_AOP_CHIP_T6032              0x6032u
#define NTASI_AOP_CHIP_T6034              0x6034u
#define NTASI_AOP_CHIP_T8132              0x8132u
#define NTASI_AOP_CHIP_T6040              0x6040u
#define NTASI_AOP_CHIP_T6041              0x6041u
#define NTASI_AOP_CHIP_T6050              0x6050u
#define NTASI_AOP_CHIP_T8142              0x8142u
#define NTASI_AOP_CHIP_T8152              0x8152u

/* Verified /chosen/board-id values for speaker-verified AOP audio boards. */
#define NTASI_AOP_BOARD_ID_J714S          0x08u
#define NTASI_AOP_BOARD_ID_J804           0x22u
#define NTASI_AOP_BOARD_ID_J813           0x24u

/* Legacy _CRS ASC physical bases (fallback ONLY when live ADT is absent). */
#define NTASI_AOP_LEGACY_J316S_ASC_PA     UINT64_C(0x293400000)
#define NTASI_AOP_LEGACY_J414S_ASC_PA     UINT64_C(0x2A6400000)
#define NTASI_AOP_LEGACY_T6030_ASC_PA     UINT64_C(0x374400000)
#define NTASI_AOP_LEGACY_T6031_ASC_PA     UINT64_C(0x2A8400000)
#define NTASI_AOP_LEGACY_T604X_ASC_PA     UINT64_C(0x510600000)
#define NTASI_AOP_LEGACY_T6050_ASC_PA     UINT64_C(0x290600000)
#define NTASI_AOP_LEGACY_T8132_ASC_PA     UINT64_C(0x390600000)
#define NTASI_AOP_LEGACY_T8142_ASC_PA     UINT64_C(0x390600000)
#define NTASI_AOP_LEGACY_T8152_ASC_PA     UINT64_C(0x310600000)

enum ntasi_aop_backend {
    NTASI_AOP_BACKEND_UNSUPPORTED  = 0,
    NTASI_AOP_BACKEND_CONFLICT     = 1,
    NTASI_AOP_BACKEND_LEGACY_T6000 = 2, /* ascwrap-v4 + dart,t6000 bypass */
    NTASI_AOP_BACKEND_LEGACY_T8110 = 3, /* ascwrap-v4 + dart,t8110 bypass */
    NTASI_AOP_BACKEND_T6030        = 4, /* ascwrap-v6 + unlocked 4-level dart,t8110 */
    NTASI_AOP_BACKEND_T8152        = 5, /* locked DART Aura handoff (T8142/T8152) */
};

enum ntasi_aop_t8152_platform {
    NTASI_AOP_PLAT_UNSUPPORTED = 0,
    NTASI_AOP_PLAT_T8152       = 1, /* counted-FIFO mbox, 12 _CRS windows, paged ADMAC */
    NTASI_AOP_PLAT_T8142       = 2, /* ASC v4 mbox, 13 _CRS windows, evolved ADMAC */
    NTASI_AOP_PLAT_T6050       = 3, /* ASC v4 mbox, 14 _CRS windows, evolved ADMAC + 3-bus I2C */
};

/*
 * Board identity reported by telemetry (Report->Board).
 * Numeric values 0 (J804) and 1 (J813) preserve wire ABI compatibility.
 */
enum ntasi_aop_t8152_board {
    NTASI_AOP_BOARD_J804       = 0,
    NTASI_AOP_BOARD_J813       = 1,
    NTASI_AOP_BOARD_UNVERIFIED = 2,
    NTASI_AOP_BOARD_J714S      = 3,
};

struct ntasi_aop_adt_identity {
    bool     adt_valid;
    bool     walk_complete;
    uint32_t chip_id;
    uint32_t board_id;
    bool     board_id_valid;
    char     target_type[NTASI_AOP_TARGET_TYPE_MAX];
    bool     target_type_valid;
    char     sgv2_board[NTASI_SGV2_BOARD_MAX];
    bool     sgv2_board_valid;
    uint8_t  unit_id_sha256[NTASI_SGV2_UNIT_ID_BYTES];
    bool     unit_id_valid;
    uint32_t speaker_id;
    bool     speaker_id_valid;
    uint32_t aop_ascwrap_ver; /* 0 = unknown, 4 = v4, 6 = v6, 8 = v8 */
    uint64_t aop_asc_pa;      /* translated /arm-io/aop reg[0], 0 if absent */
    bool     i2c1_seen;
    bool     cs42l84_present;
    bool     i2c3_seen;
    uint32_t sn012776_count;  /* /arm-io/i2c3 child sn012776/tas2764 node count */
    uint32_t spkr_config_amps;/* /arm-io/i2c3/audio-speaker speaker-config / 4 */
};

struct ntasi_aop_dispatch_result {
    enum ntasi_aop_backend        backend;
    enum ntasi_aop_t8152_platform t8152_platform;
    bool                          from_adt;
    uint32_t                      chip_id;
};

struct ntasi_aop_board_decision {
    enum ntasi_aop_t8152_platform platform;
    enum ntasi_aop_t8152_board    board;
    bool                          speaker_board_verified;
    uint32_t                      expected_amp_count;
    const char                   *fail_reason;
};

/*
 * Parse live ADT bytes into a normalized identity + audio codec inventory.
 * Returns true iff the buffer starts with a valid ADT root and yields at least
 * one identity property (chip_id, target_type, or board_id).
 */
bool ntasi_aop_adt_parse_identity(const uint8_t *adt_bytes,
                                  uint32_t adt_size,
                                  struct ntasi_aop_adt_identity *out);

/*
 * Select the AppleAopAudio driver backend using live ADT FIRST (chip_id,
 * /arm-io/aop compatible, and translated ASC PA cross-checked against
 * first_asc_pa), falling back to verified legacy _CRS shapes ONLY when live
 * ADT is unavailable (adt == NULL || adt->chip_id == 0).
 */
void ntasi_aop_select_backend(const struct ntasi_aop_adt_identity *adt,
                              uint64_t first_asc_pa,
                              uint32_t mem_count,
                              struct ntasi_aop_dispatch_result *out);

/*
 * Resolve the T8142/T8152 platform profile and fail-closed speaker-board
 * verification decision from live ADT identity + _CRS shape.
 *
 * Speaker amp bring-up is verified ONLY on:
 *   - J813: chip 0x8142 + target-type "j813" (or absent target-type with
 *           board-id 0x24) + no board-id conflict + 4 amps when i2c3 seen.
 *   - J804: chip 0x8152 + target-type "j804" + no board-id conflict (0x22)
 *           + 6 amps when i2c3 seen.
 *
 * All other boards (J815, J704, J873g, J833ct, unknown target-type, missing
 * live ADT, or conflicting codec/board metadata) yield:
 *   board = NTASI_AOP_BOARD_UNVERIFIED, speaker_board_verified = false,
 *   expected_amp_count = 0.
 */
void ntasi_aop_t8152_resolve_board(const struct ntasi_aop_adt_identity *adt,
                                   uint64_t first_asc_pa,
                                   uint32_t mem_count,
                                   struct ntasi_aop_board_decision *out);

/*
 * Cross-check the Aura handoff extension header against the resolved board
 * decision. Returns true iff the handoff metadata agrees with the verified
 * speaker board; returns false for any unverified board or any mismatch so
 * handoff bytes can never unlock speaker amps on an unverified chassis.
 */
bool ntasi_aop_t8152_handoff_matches_board(const struct ntasi_aop_board_decision *dec,
                                           uint32_t ext_magic,
                                           uint32_t ext_board_id,
                                           uint32_t ext_amp_count);

#ifdef __cplusplus
}
#endif

#endif /* NTASI_APPLE_AOP_PLATFORM_CORE_H */
