/* SPDX-License-Identifier: MIT */
#ifndef AGXKMD_T6020_PARAMS_H
#define AGXKMD_T6020_PARAMS_H

#include <stdbool.h>
#include <stdint.h>

#include "../../core/kmd_uapi.h"

enum agxkmd_t6020_identity_result {
    AGXKMD_T6020_ID_OK = 0,
    AGXKMD_T6020_ID_ERR_ARGUMENT = -1,
    AGXKMD_T6020_ID_ERR_VERSION = -2,
    AGXKMD_T6020_ID_ERR_TOPOLOGY = -3,
    AGXKMD_T6020_ID_ERR_CORE_MASK = -4,
    AGXKMD_T6020_ID_ERR_FREQUENCY = -5,
};

/* Which of the two identities GET_PARAMS actually published. */
enum agxkmd_t6020_params_source {
    AGXKMD_T6020_PARAMS_PROVISIONAL = 0,
    AGXKMD_T6020_PARAMS_MEASURED = 1,
};

struct agxkmd_t6020_id_registers {
    uint32_t id_version;
    uint32_t id_counts_1;
    uint32_t id_counts_2;
    uint32_t core_masks_g14x[3];
};

struct agxkmd_t6020_identity {
    uint32_t gpu_revision;
    uint32_t num_clusters;
    uint32_t num_cores;
    uint32_t num_gps;
    uint32_t total_active_cores;
    uint64_t core_masks[2];
};

/*
 * Fill only the architecture-level T6020/G14X values that are invariant in
 * the pinned Asahi G14X/V13_5 contract. Per-device fused, binned, and runtime
 * fields deliberately remain zero.
 *
 * This is the LAST-RESORT response, used only when nothing has been measured
 * off live SGX identity registers. It is not a description of the part: a
 * consumer that builds a device model from it gets zero clusters, zero cores
 * and zero frequency. See agxkmd_t6020_params_publish().
 */

/* Decode current Linux Asahi's G14X ID_VERSION/COUNTS/core-mask contract.
 * This accepts only the T6020 shape used by this driver: hardware generation
 * code 6, S variant, one die, one or two clusters, at most ten logical cores
 * per cluster, and no leftover packed mask bits. */

/* Build the UAPI response only from decoded live identity plus an ADT-derived
 * maximum frequency. No fused/runtime field is left at a provisional zero. */
int agxkmd_t6020_params_measured(
    const struct agxkmd_t6020_id_registers *registers,
    uint32_t max_frequency_khz, bool soft_faults,
    struct ntasi_kmd_uapi_params_global *out);

/* T6000/G13S (M1 Pro/Max). G13 reports a different ID_VERSION generation
 * code (4, not G14X's 6) and keeps its two 32-bit core-mask words at
 * 0xd01500/0xd01514 instead of G14X's packed 0xe01500 array. Cluster count
 * comes from ID_CLUSTERS[19:12], not ID_COUNTS_1. Sources: drm/asahi
 * regs.rs get_gpu_id() G13 branch and hw/t600x.rs max_num_cores=8. */
struct agxkmd_t6000_id_registers {
    uint32_t id_version;
    uint32_t id_counts_1;
    uint32_t id_counts_2;
    uint32_t id_clusters;
    uint32_t core_masks[2];
};

struct agxkmd_t6000_identity {
    uint32_t gpu_revision;
    uint32_t num_clusters;
    uint32_t num_cores;
    uint32_t num_gps;
    uint32_t total_active_cores;
    uint64_t core_masks[2];
};

int agxkmd_t6000_params_measured(
    const struct agxkmd_t6000_id_registers *registers,
    uint32_t max_frequency_khz, bool soft_faults,
    struct ntasi_kmd_uapi_params_global *out);

#endif /* AGXKMD_T6020_PARAMS_H */
