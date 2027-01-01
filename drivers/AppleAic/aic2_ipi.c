/* SPDX-License-Identifier: MIT */
/* Ported from the MIT m1n1 model of Asahi's public fast-IPI contract. */
#include "aic2_ipi.h"

#include <stddef.h>

int ntasi_aic2_build_fast_ipi(uint64_t current_mpidr, uint64_t target_mpidr,
                              bool local_fast_ipi,
                              struct ntasi_aic2_ipi_request *request)
{
    uint64_t current_aff3;
    uint64_t target_aff3;
    uint64_t current_aff2;
    uint64_t target_aff2;
    uint64_t current_cluster;
    uint64_t target_cluster;
    uint64_t target_cpu;

    if (request == NULL)
        return -1;
    current_aff3 = (current_mpidr >> 32) & UINT64_C(0xff);
    target_aff3 = (target_mpidr >> 32) & UINT64_C(0xff);
    current_aff2 = (current_mpidr >> 16) & UINT64_C(0xff);
    target_aff2 = (target_mpidr >> 16) & UINT64_C(0xff);
    current_cluster = (current_mpidr >> 8) & UINT64_C(0xff);
    target_cluster = (target_mpidr >> 8) & UINT64_C(0xff);
    target_cpu = target_mpidr & UINT64_C(0xff);

    /*
     * Only use SYS_IMP_APL_IPI_RR_LOCAL_EL1 when Aff1 (cluster + die), Aff2
     * (core class), and Aff3 all match. SYS_IMP_APL_IPI_RR_GLOBAL_EL1 encodes
     * Aff0 in [7:0] and Aff1 in [23:16] (preserving Apple Ultra die bits in
     * Aff1[6:3]) with IPI_RR_TYPE[29:28] == 0 (IMMEDIATE); Aff2 is not part of
     * the hardware register layout (Linux irq-apple-aic.c, Aura hv_exc_sysreg.c).
     */
    if (local_fast_ipi && current_aff3 == target_aff3 &&
        current_aff2 == target_aff2 &&
        current_cluster == target_cluster) {
        request->reg = NTASI_AIC2_IPI_LOCAL;
        request->value = target_cpu;
    } else {
        request->reg = NTASI_AIC2_IPI_GLOBAL;
        request->value = target_cpu | (target_cluster << 16);
    }
    return 0;
}
