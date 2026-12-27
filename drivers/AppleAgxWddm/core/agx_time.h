/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_TIME_H
#define NTASI_AGX_TIME_H

#include <stdint.h>

/* Linux Asahi 030248d:
 *   hw/t602x.rs HWCONFIG_T6020 inherits base_clock_hz = 24,000,000;
 *   file.rs GET_TIME converts CNTPCT_EL0 with
 *     gcd(frequency_hz, NSEC_PER_SEC), then (raw * num) / den.
 * gcd(24,000,000, 1,000,000,000) = 8,000,000, so the exact reduced scale is
 * 125/3 nanoseconds per counter tick. */
#define NTASI_AGX_T6020_COUNTER_HZ UINT32_C(24000000)
#define NTASI_AGX_NSEC_PER_SEC UINT32_C(1000000000)
#define NTASI_AGX_T6020_TIME_GCD UINT32_C(8000000)
#define NTASI_AGX_T6020_TIME_NUMERATOR UINT32_C(125)
#define NTASI_AGX_T6020_TIME_DENOMINATOR UINT32_C(3)

enum ntasi_agx_time_status {
    NTASI_AGX_TIME_OK = 0,
    NTASI_AGX_TIME_ERR_ARGUMENT = -1,
    NTASI_AGX_TIME_ERR_OVERFLOW = -2,
};

/* Compute floor(raw_counter * 125 / 3) without overflowing an intermediate.
 * On every failure, gpu_timestamp_ns is left unchanged. Reading CNTPCT_EL0 is
 * deliberately owned by the future platform adapter, not this portable core. */
int ntasi_agx_t6020_ticks_to_ns(uint64_t raw_counter,
                                uint64_t *gpu_timestamp_ns);

#endif /* NTASI_AGX_TIME_H */
