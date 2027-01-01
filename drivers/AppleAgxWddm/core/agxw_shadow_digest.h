/* SPDX-License-Identifier: MIT */
#ifndef AGXW_SHADOW_DIGEST_H
#define AGXW_SHADOW_DIGEST_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define AGXW_SHADOW_DIGEST_PAGE_BYTES 16384u

/*
 * Fast 128-bit 4-lane cache-line digest for a 16 KiB shadow page.
 *
 * Used to detect whether a GPU submission that carried a conservative
 * primary_write_ranges entry covering a non-primary shadowed allocation
 * actually modified a given 16 KiB shadow backing page. Skipping copy-out
 * for unmodified pages avoids clobbering concurrent CPU writes in
 * persistently-mapped ring buffers and eliminates unnecessary copy-out
 * traffic on fragmented-RAM allocations.
 *
 * Unaligned pointers are handled via memcpy so the helper remains valid
 * under -mstrict-align, ASan/UBSan, and kernel /W4 /WX builds.
 */
static inline void agxw_shadow_page_digest_16k(
    const void *ptr,
    uint64_t out[2])
{
    static const uint64_t k0 = UINT64_C(0x9e3779b185ebca87);
    static const uint64_t k1 = UINT64_C(0xc2b2ae3d27d4eb4f);
    static const uint64_t k2 = UINT64_C(0x165667b19e3779f9);
    static const uint64_t k3 = UINT64_C(0x85ebca77c2b2ae63);
    uint64_t h0 = UINT64_C(0x243f6a8885a308d3);
    uint64_t h1 = UINT64_C(0x13198a2e03707344);
    uint64_t h2 = UINT64_C(0xa4093822299f31d0);
    uint64_t h3 = UINT64_C(0x082efa98ec4e6c89);
    size_t lines = AGXW_SHADOW_DIGEST_PAGE_BYTES >> 6;

    if (((uintptr_t)ptr & 7u) == 0u) {
        const uint64_t *p = (const uint64_t *)ptr;
        while (lines-- != 0u) {
            uint64_t w0 = p[0], w1 = p[1], w2 = p[2], w3 = p[3];
            uint64_t w4 = p[4], w5 = p[5], w6 = p[6], w7 = p[7];
            uint64_t v0 = w0 ^ w4;
            uint64_t v1 = w1 ^ w5;
            uint64_t v2 = w2 ^ w6;
            uint64_t v3 = w3 ^ w7;
            h0 = (h0 + w0 * k0) ^ (v1 * k1);
            h0 = (h0 << 27) | (h0 >> 37);
            h1 = (h1 + w1 * k1) ^ (v2 * k2);
            h1 = (h1 << 31) | (h1 >> 33);
            h2 = (h2 + w2 * k2) ^ (v3 * k3);
            h2 = (h2 << 29) | (h2 >> 35);
            h3 = (h3 + w3 * k3) ^ (v0 * k0);
            h3 = (h3 << 33) | (h3 >> 31);
            h0 += w4 * k2;
            h1 += w5 * k3;
            h2 += w6 * k0;
            h3 += w7 * k1;
            p += 8u;
        }
    } else {
        const unsigned char *b = (const unsigned char *)ptr;
        while (lines-- != 0u) {
            uint64_t w[8];
            memcpy(w, b, sizeof(w));
            uint64_t v0 = w[0] ^ w[4];
            uint64_t v1 = w[1] ^ w[5];
            uint64_t v2 = w[2] ^ w[6];
            uint64_t v3 = w[3] ^ w[7];
            h0 = (h0 + w[0] * k0) ^ (v1 * k1);
            h0 = (h0 << 27) | (h0 >> 37);
            h1 = (h1 + w[1] * k1) ^ (v2 * k2);
            h1 = (h1 << 31) | (h1 >> 33);
            h2 = (h2 + w[2] * k2) ^ (v3 * k3);
            h2 = (h2 << 29) | (h2 >> 35);
            h3 = (h3 + w[3] * k3) ^ (v0 * k0);
            h3 = (h3 << 33) | (h3 >> 31);
            h0 += w[4] * k2;
            h1 += w[5] * k3;
            h2 += w[6] * k0;
            h3 += w[7] * k1;
            b += 64u;
        }
    }

    h0 ^= h2;
    h1 ^= h3;
    h0 ^= h0 >> 30;
    h0 *= UINT64_C(0xbf58476d1ce4e5b9);
    h0 ^= h0 >> 27;
    h0 *= UINT64_C(0x94d049bb133111eb);
    h0 ^= h0 >> 31;
    h1 ^= h1 >> 30;
    h1 *= UINT64_C(0x94d049bb133111eb);
    h1 ^= h1 >> 27;
    h1 *= UINT64_C(0xbf58476d1ce4e5b9);
    h1 ^= h1 >> 31;
    out[0] = h0 ^ (h1 << 13) ^ (h1 >> 51);
    out[1] = h1 ^ (h0 << 17) ^ (h0 >> 47);
}

/*
 * Single-pass 16 KiB copy + 128-bit digest matching agxw_shadow_page_digest_16k().
 *
 * Reading each source word once into registers, storing that exact word to dst,
 * and folding that exact word into the digest guarantees the recorded digest
 * matches the bytes actually written to dst even when src is live user-writable
 * memory and dst is WriteCombined (eliminating TOCTOU double-fetch races).
 */
static inline void agxw_shadow_copy_and_digest_16k(
    void *dst,
    const void *src,
    uint64_t out[2])
{
    static const uint64_t k0 = UINT64_C(0x9e3779b185ebca87);
    static const uint64_t k1 = UINT64_C(0xc2b2ae3d27d4eb4f);
    static const uint64_t k2 = UINT64_C(0x165667b19e3779f9);
    static const uint64_t k3 = UINT64_C(0x85ebca77c2b2ae63);
    uint64_t h0 = UINT64_C(0x243f6a8885a308d3);
    uint64_t h1 = UINT64_C(0x13198a2e03707344);
    uint64_t h2 = UINT64_C(0xa4093822299f31d0);
    uint64_t h3 = UINT64_C(0x082efa98ec4e6c89);
    size_t lines = AGXW_SHADOW_DIGEST_PAGE_BYTES >> 6;

    if ((((uintptr_t)dst | (uintptr_t)src) & 7u) == 0u) {
        uint64_t *d = (uint64_t *)dst;
        const volatile uint64_t *s = (const volatile uint64_t *)src;
        while (lines-- != 0u) {
            uint64_t w0 = s[0], w1 = s[1], w2 = s[2], w3 = s[3];
            uint64_t w4 = s[4], w5 = s[5], w6 = s[6], w7 = s[7];
            d[0] = w0; d[1] = w1; d[2] = w2; d[3] = w3;
            d[4] = w4; d[5] = w5; d[6] = w6; d[7] = w7;
            uint64_t v0 = w0 ^ w4;
            uint64_t v1 = w1 ^ w5;
            uint64_t v2 = w2 ^ w6;
            uint64_t v3 = w3 ^ w7;
            h0 = (h0 + w0 * k0) ^ (v1 * k1);
            h0 = (h0 << 27) | (h0 >> 37);
            h1 = (h1 + w1 * k1) ^ (v2 * k2);
            h1 = (h1 << 31) | (h1 >> 33);
            h2 = (h2 + w2 * k2) ^ (v3 * k3);
            h2 = (h2 << 29) | (h2 >> 35);
            h3 = (h3 + w3 * k3) ^ (v0 * k0);
            h3 = (h3 << 33) | (h3 >> 31);
            h0 += w4 * k2;
            h1 += w5 * k3;
            h2 += w6 * k0;
            h3 += w7 * k1;
            s += 8u;
            d += 8u;
        }
    } else {
        unsigned char *d = (unsigned char *)dst;
        const volatile unsigned char *s = (const volatile unsigned char *)src;
        while (lines-- != 0u) {
            uint64_t w[8];
            unsigned char tmp[64];
            size_t b;
            for (b = 0u; b < sizeof(tmp); b++)
                tmp[b] = s[b];
            memcpy(d, tmp, sizeof(tmp));
            memcpy(w, tmp, sizeof(w));
            uint64_t v0 = w[0] ^ w[4];
            uint64_t v1 = w[1] ^ w[5];
            uint64_t v2 = w[2] ^ w[6];
            uint64_t v3 = w[3] ^ w[7];
            h0 = (h0 + w[0] * k0) ^ (v1 * k1);
            h0 = (h0 << 27) | (h0 >> 37);
            h1 = (h1 + w[1] * k1) ^ (v2 * k2);
            h1 = (h1 << 31) | (h1 >> 33);
            h2 = (h2 + w[2] * k2) ^ (v3 * k3);
            h2 = (h2 << 29) | (h2 >> 35);
            h3 = (h3 + w[3] * k3) ^ (v0 * k0);
            h3 = (h3 << 33) | (h3 >> 31);
            h0 += w[4] * k2;
            h1 += w[5] * k3;
            h2 += w[6] * k0;
            h3 += w[7] * k1;
            s += 64u;
            d += 64u;
        }
    }

    h0 ^= h2;
    h1 ^= h3;
    h0 ^= h0 >> 30;
    h0 *= UINT64_C(0xbf58476d1ce4e5b9);
    h0 ^= h0 >> 27;
    h0 *= UINT64_C(0x94d049bb133111eb);
    h0 ^= h0 >> 31;
    h1 ^= h1 >> 30;
    h1 *= UINT64_C(0x94d049bb133111eb);
    h1 ^= h1 >> 27;
    h1 *= UINT64_C(0xbf58476d1ce4e5b9);
    h1 ^= h1 >> 31;
    out[0] = h0 ^ (h1 << 13) ^ (h1 >> 51);
    out[1] = h1 ^ (h0 << 17) ^ (h0 >> 47);
}

static inline int agxw_shadow_page_digest_equal(
    const uint64_t a[2],
    const uint64_t b[2])
{
    return a[0] == b[0] && a[1] == b[1];
}

#endif /* AGXW_SHADOW_DIGEST_H */
