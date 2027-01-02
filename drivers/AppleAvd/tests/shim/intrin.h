/* SPDX-License-Identifier: MIT */
/* Host test shim for <intrin.h> when compiling AppleAvd.c on macOS/Linux. */
#ifndef AVD_SHIM_INTRIN_H_
#define AVD_SHIM_INTRIN_H_

#define _ARM64_BARRIER_SY 0xf
static inline void __dsb(unsigned int opt) { (void)opt; __sync_synchronize(); }

#endif
