/* SPDX-License-Identifier: MIT */
#include "../AppleDartCore.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-dart: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_masks(void)
{
    check(NTASI_DART_GENMASK(35, 14) == 0xFFFFFC000ull, "GENMASK(35,14)");
    check(NTASI_DART_GENMASK(39, 10) == 0xFFFFFFFC00ull, "GENMASK(39,10)");
    check(NTASI_DART_GENMASK(51, 40) == 0xFFF0000000000ull, "GENMASK(51,40)");
    check(NTASI_DART_GENMASK(0, 0) == 0x1ull, "GENMASK(0,0)");

    check(ntasi_dart_field_shift(NTASI_DART_GENMASK(35, 14)) == 14, "shift t8020");
    check(ntasi_dart_field_shift(NTASI_DART_GENMASK(39, 10)) == 10, "shift t6000");

    check(ntasi_dart_params_t8020.offset_mask == 0xFFFFFC000ull, "t8020 mask (36-bit PA)");
    check(ntasi_dart_params_t6000.offset_mask == 0xFFFFFFFC00ull, "t6000 mask");
    check(ntasi_dart_params_t8020.pte_flags == 0xFFF0000000003ull, "t8020 flags");
    check(ntasi_dart_params_t6000.pte_flags == 0xFFF0000000001ull, "t6000 flags");
}

static void roundtrip(const struct ntasi_dart_params *p, uint64_t paddr, const char *tag)
{
    uint64_t pte = 0, back = 0;
    check(ntasi_dart_pte_encode(p, paddr, 0, &pte) == NTASI_DART_OK, tag);
    check(ntasi_dart_pte_is_valid(pte), "encoded pte valid");
    check(ntasi_dart_pte_decode(p, pte, &back) == NTASI_DART_OK, "decode ok");
    if (back != paddr) {
        printf("apple-dart: FAIL roundtrip %s: 0x%" PRIx64 " -> 0x%" PRIx64 "\n", tag, paddr, back);
        exit(1);
    }
}

static void test_roundtrip(void)
{
    const uint64_t addrs[] = {
        0x0000000000000ull, 0x0000000004000ull, 0x0000000008000ull,
        0x000012345C000ull, 0x0000FFFFFC000ull,
    };
    for (size_t i = 0; i < sizeof(addrs) / sizeof(addrs[0]); i++) {
        roundtrip(&ntasi_dart_params_t8020, addrs[i], "t8020 rt");
        roundtrip(&ntasi_dart_params_t6000, addrs[i], "t6000 rt");
        roundtrip(&ntasi_dart_params_t8110, addrs[i], "t8110 rt");
    }
}

static void test_generation_difference(void)
{
    /* The SAME physical page encodes to DIFFERENT raw offset bits per DART
     * generation: paddr 0x4000 (page 1) -> field 1<<14 on T8020, 1<<10 on T6000. */
    uint64_t pte8020 = 0, pte6000 = 0;
    check(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, 0x4000, 0, &pte8020) == NTASI_DART_OK,
          "enc t8020 page1");
    check(ntasi_dart_pte_encode(&ntasi_dart_params_t6000, 0x4000, 0, &pte6000) == NTASI_DART_OK,
          "enc t6000 page1");
    check((pte8020 & ntasi_dart_params_t8020.offset_mask) == 0x4000ull, "t8020 offset bits");
    check((pte6000 & ntasi_dart_params_t6000.offset_mask) == 0x400ull, "t6000 offset bits");
    /* ...but both decode back to the same physical address. */
    uint64_t a = 0, b = 0;
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t8020, pte8020, &a) == NTASI_DART_OK, "dec 8020");
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t6000, pte6000, &b) == NTASI_DART_OK, "dec 6000");
    check(a == 0x4000 && b == 0x4000, "both decode to 0x4000");
}

static void test_rejects(void)
{
    uint64_t pte = 0, paddr = 0;

    /* Non-16-KiB-aligned physical addresses are rejected, not truncated. */
    check(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, 0x1000, 0, &pte) == NTASI_DART_ERR_ALIGN,
          "reject 4K-aligned");
    check(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, 0x2000, 0, &pte) == NTASI_DART_ERR_ALIGN,
          "reject 8K-aligned");

    /* An address that overflows the generation's offset field is rejected. The
     * T8020 field is 36-bit (GENMASK(35,14)), so 2^36 fits T6000 but not T8020. */
    check(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, 1ull << 36, 0, &pte) ==
              NTASI_DART_ERR_RANGE,
          "t8020 rejects 2^36");
    check(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, 1ull << 40, 0, &pte) ==
              NTASI_DART_ERR_RANGE,
          "t8020 rejects 2^40");
    check(ntasi_dart_pte_encode(&ntasi_dart_params_t6000, 1ull << 36, 0, &pte) == NTASI_DART_OK,
          "t6000 accepts 2^36");
    check(ntasi_dart_pte_encode(&ntasi_dart_params_t6000, 1ull << 40, 0, &pte) == NTASI_DART_OK,
          "t6000 accepts 2^40");

    /* Decoding a PTE with the valid bit clear fails. */
    check(ntasi_dart_pte_decode(&ntasi_dart_params_t8020, 0x4000 /* no VALID */, &paddr) ==
              NTASI_DART_ERR_INVALID,
          "decode invalid pte");
    check(!ntasi_dart_pte_is_valid(0x4000), "is_valid clear");
    check(ntasi_dart_pte_is_valid(0x4001), "is_valid set");

    /* Argument guards. */
    check(ntasi_dart_pte_encode(NULL, 0x4000, 0, &pte) == NTASI_DART_ERR_ARGUMENT, "null params");
    check(ntasi_dart_pte_encode(&ntasi_dart_params_t8020, 0x4000, 0, NULL) ==
              NTASI_DART_ERR_ARGUMENT,
          "null out");
}

/*
 * Chip -> DART generation mapping for T600x (M1 Pro/Max/Ultra), sourced
 * authoritatively. `ntasi_dart_params_t6000` is already named after m1n1's
 * `dart_t6000` (repos/m1n1/src/dart.c:164-178), which despite the "t6000"
 * name is the SHARED params struct m1n1's `dart_init()` switch
 * (dart.c:206-216) selects for `DART_T6000` -- and `DART_T6000` in turn is
 * what m1n1 selects for every T6000/T6001/T6002 DART instance, not just
 * T6000 specifically: `dapf.c:109-113` matches ADT compatible string
 * "dart,t6000" (as opposed to "dart,t8020"/"dart,t8110") to select it, and
 * the Asahi Linux device tree confirms T6000/T6001/T6002 ALL instantiate
 * their DARTs with compatible = "apple,t6000-dart" verbatim (mirroring the
 * ADT's "dart,t6000" convention) -- e.g.
 * arch/arm64/boot/dts/apple/t600x-dieX.dtsi:28-29 (`compatible =
 * "apple,t6000-dart";`), included identically by t6000.dtsi/t6001.dtsi/
 * t6002.dtsi. So this seam's EXISTING `ntasi_dart_params_t6000` already
 * fully covers M1 Pro/Max/Ultra -- no new params struct needed, only this
 * pinned mapping, so a future edit cannot silently point T600x at the wrong
 * struct (e.g. `ntasi_dart_params_t8110`, whose offset_mask is numerically
 * identical and would compile/pass test_roundtrip() without ever revealing
 * the mismatch).
 */
static void test_t600x_chip_generation_mapping(void)
{
    /* T600x shares its DART offset_mask/pte_flags with T8110 numerically
     * (both GENMASK(39,10)) -- the POINT of this test is that T600x must be
     * addressed via ntasi_dart_params_t6000 (the struct m1n1 itself selects
     * for it), not that the encoded bits happen to differ from T8110's. */
    check(ntasi_dart_params_t6000.offset_mask == ntasi_dart_params_t8110.offset_mask,
          "t600x (t6000 struct) and t8110 share the 39:10 offset field shape");
    check(ntasi_dart_params_t6000.pte_flags == ntasi_dart_params_t8110.pte_flags,
          "t600x (t6000 struct) and t8110 share pte_flags");

    /* A representative T600x ANS/NVMe DART leaf PTE (see
     * t600x-nvme.dtsi:22-40's `apple,t6000-dart` IOMMU instance), round-tripped
     * through the SAME encode/decode contract as every other generation. */
    roundtrip(&ntasi_dart_params_t6000, 0x180004000ull, "t600x (M1 Pro/Max/Ultra) NVMe DMA page");
    roundtrip(&ntasi_dart_params_t6000, 0x0000FFFFFC000ull, "t600x large paddr");
}

int main(void)
{
    test_masks();
    test_roundtrip();
    test_generation_difference();
    test_rejects();
    test_t600x_chip_generation_mapping();
    printf("apple-dart: PTE encode/decode contract passed\n");
    return 0;
}
