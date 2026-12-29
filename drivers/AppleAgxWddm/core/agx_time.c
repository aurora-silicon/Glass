/* SPDX-License-Identifier: MIT */

#include "agx_time.h"

#include <limits.h>
#include <stddef.h>

_Static_assert(NTASI_AGX_T6020_COUNTER_HZ / NTASI_AGX_T6020_TIME_GCD ==
                   NTASI_AGX_T6020_TIME_DENOMINATOR,
               "T6020 reduced time denominator");
_Static_assert(NTASI_AGX_NSEC_PER_SEC / NTASI_AGX_T6020_TIME_GCD ==
                   NTASI_AGX_T6020_TIME_NUMERATOR,
               "T6020 reduced time numerator");

int ntasi_agx_t6020_ticks_to_ns(uint64_t raw_counter,
                                uint64_t *gpu_timestamp_ns)
{
    uint64_t quotient;
    uint64_t remainder;
    uint64_t whole;
    uint64_t fractional;
    uint64_t next;

    if (gpu_timestamp_ns == NULL)
        return NTASI_AGX_TIME_ERR_ARGUMENT;

    /* raw = 3q + r, therefore:
     * floor(raw * 125 / 3) = q * 125 + floor(r * 125 / 3).
     * This preserves Asahi's floor semantics without a raw*125 overflow. */
    quotient = raw_counter / NTASI_AGX_T6020_TIME_DENOMINATOR;
    remainder = raw_counter % NTASI_AGX_T6020_TIME_DENOMINATOR;
    if (quotient > UINT64_MAX / NTASI_AGX_T6020_TIME_NUMERATOR)
        return NTASI_AGX_TIME_ERR_OVERFLOW;
    whole = quotient * NTASI_AGX_T6020_TIME_NUMERATOR;
    fractional =
        (remainder * NTASI_AGX_T6020_TIME_NUMERATOR) /
        NTASI_AGX_T6020_TIME_DENOMINATOR;
    if (whole > UINT64_MAX - fractional)
        return NTASI_AGX_TIME_ERR_OVERFLOW;
    next = whole + fractional;
    *gpu_timestamp_ns = next;
    return NTASI_AGX_TIME_OK;
}
