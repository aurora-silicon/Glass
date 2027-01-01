/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC2_IPI_H
#define NTASI_AIC2_IPI_H

#include <stdbool.h>
#include <stdint.h>

#define NTASI_AIC2_FAST_IPI_PENDING UINT64_C(1)

enum ntasi_aic2_ipi_register {
    NTASI_AIC2_IPI_LOCAL,
    NTASI_AIC2_IPI_GLOBAL,
};

struct ntasi_aic2_ipi_request {
    enum ntasi_aic2_ipi_register reg;
    uint64_t value;
};

/*
 * Build the value for SYS_IMP_APL_IPI_RR_LOCAL_EL1 or
 * SYS_IMP_APL_IPI_RR_GLOBAL_EL1.
 *
 * On Apple Silicon (M1-M6, including dual-die Ultra), MPIDR Aff0 [7:0] is the
 * CPU within cluster, Aff1 [15:8] encodes both cluster [2:0] and die [6:3]
 * (bit 3 on M1-M3 Ultra, bit 4 on M5 Ultra), and Aff2 [23:16] is core class
 * (0=E, 1=P, 4=M). SYS_IMP_APL_IPI_RR_GLOBAL_EL1 carries only Aff0 in [7:0],
 * Aff1 in [23:16], and IPI_RR_TYPE in [29:28] (0=IMMEDIATE; Aff2 is never
 * encoded in the register). SYS_IMP_APL_IPI_RR_LOCAL_EL1 requires matching
 * Aff1 AND Aff2 (matching Aura's EL2 MPIDR[23:0] lookup) so targets with
 * differing Aff2 never misroute through the local register.
 */
int ntasi_aic2_build_fast_ipi(uint64_t current_mpidr, uint64_t target_mpidr,
                              bool local_fast_ipi,
                              struct ntasi_aic2_ipi_request *request);

#endif
