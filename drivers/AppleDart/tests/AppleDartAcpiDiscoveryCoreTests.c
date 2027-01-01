/* SPDX-License-Identifier: MIT */
#include "../AppleDartAcpiDiscoveryCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The J414s platform constants this core is fed by AppleDart.c. Duplicated
 * here (rather than including AppleDart.h, which pulls in <ntddk.h>) so the
 * test builds on the host; AppleDart.c static-asserts the real ones. */
#define TEST_DART_BASE UINT64_C(0x594000000)
#define TEST_DART_LENGTH UINT64_C(0x4000)
#define TEST_RESERVATION_SIZE UINT64_C(0x10000)
/* The reservation base measured on the 2026-07-30 boot. */
#define TEST_RESERVATION_BASE UINT64_C(0x103FFFF0000)

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dart-acpi-discovery: FAIL: %s\n", what);
        exit(1);
    }
}

static void write_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void write_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void write_u64le(uint8_t *p, uint64_t v)
{
    write_u32le(p, (uint32_t)(v & 0xffffffffu));
    write_u32le(p + 4, (uint32_t)(v >> 32));
}

/*
 * Build a reply exactly as acpi.sys would lay one out, for either IOCTL
 * version and either integer width. This is the single place the wire layout
 * is reproduced in the tests, so a decoder that "passes" by agreeing with a
 * copy of its own constants is not possible -- the offsets below are written
 * out literally.
 */
static size_t build_reply(uint8_t *buffer, int version, uint16_t type,
                          uint32_t width, uint64_t value)
{
    size_t argument = 12; /* FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) */
    size_t data = argument + (version == NTASI_DART_ACPI_EVAL_V1 ? 4u : 8u);
    size_t total = data + width;

    memset(buffer, 0, total + 8);
    write_u32le(buffer + 0,
                version == NTASI_DART_ACPI_EVAL_V1
                    ? NTASI_DART_ACPI_OUTPUT_SIGNATURE_V1
                    : NTASI_DART_ACPI_OUTPUT_SIGNATURE_V2);
    write_u32le(buffer + 4, (uint32_t)total);
    write_u32le(buffer + 8, 1u);
    write_u16le(buffer + argument + 0, type);
    if (version == NTASI_DART_ACPI_EVAL_V1)
        write_u16le(buffer + argument + 2, (uint16_t)width);
    else
        write_u32le(buffer + argument + 4, width);
    if (width == 4u)
        write_u32le(buffer + data, (uint32_t)(value & 0xffffffffu));
    else
        write_u64le(buffer + data, value);
    return total;
}

static void test_decode(void)
{
    uint8_t reply[64];
    uint64_t value;
    uint32_t width;
    size_t length;
    int version;

    for (version = NTASI_DART_ACPI_EVAL_V1; version <= NTASI_DART_ACPI_EVAL_V2;
         version++) {
        /* A 32-bit integer, the shape acpi.sys is guaranteed to emit. */
        length = build_reply(reply, version, NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER,
                             4u, 0x94000000u);
        value = 0;
        width = 0;
        check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), length,
                                             version, &value, &width) ==
                  NTASI_DART_ACPI_OK,
              "32-bit integer reply decodes");
        check(value == 0x94000000u, "32-bit integer value");
        check(width == 4u, "32-bit integer width reported");

        /* A 64-bit integer, the shape it may emit. Both must work, because
         * which one this ACPI build produces is exactly what is unknown. */
        length = build_reply(reply, version, NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER,
                             8u, TEST_RESERVATION_BASE);
        value = 0;
        width = 0;
        check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), length,
                                             version, &value, &width) ==
                  NTASI_DART_ACPI_OK,
              "64-bit integer reply decodes");
        check(value == TEST_RESERVATION_BASE, "64-bit integer value");
        check(width == 8u, "64-bit integer width reported");

        /* A buffer-typed reply carrying the same bytes is also accepted. */
        length = build_reply(reply, version, NTASI_DART_ACPI_ARGUMENT_TYPE_BUFFER,
                             8u, TEST_RESERVATION_BASE);
        check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), length,
                                             version, &value, NULL) ==
                  NTASI_DART_ACPI_OK,
              "buffer-typed reply decodes");
        check(value == TEST_RESERVATION_BASE, "buffer-typed value");

        /* Wrong-version decode must not silently succeed: the signature
         * differs between V1 and V2, which is what catches a caller that
         * parses a V2 reply with the V1 layout (or vice versa). */
        length = build_reply(reply, version, NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER,
                             8u, TEST_RESERVATION_BASE);
        check(ntasi_dart_acpi_decode_integer(
                  reply, sizeof(reply), length,
                  version == NTASI_DART_ACPI_EVAL_V1 ? NTASI_DART_ACPI_EVAL_V2
                                                     : NTASI_DART_ACPI_EVAL_V1,
                  &value, NULL) == NTASI_DART_ACPI_ERR_SIGNATURE,
              "cross-version decode rejected by signature");

        /* Truncated transport: acpi.sys claims more than it returned. */
        length = build_reply(reply, version, NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER,
                             8u, TEST_RESERVATION_BASE);
        check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), length - 1,
                                             version, &value, NULL) ==
                  NTASI_DART_ACPI_ERR_LENGTH,
              "reply shorter than its own Length rejected");

        /* Nothing at all returned. */
        check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), 0, version,
                                             &value, NULL) ==
                  NTASI_DART_ACPI_ERR_SHORT_BUFFER,
              "empty reply rejected");

        /* Zero or several return values. A method that returns a package
         * where an integer was promised must never be read as an integer. */
        length = build_reply(reply, version, NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER,
                             4u, 1u);
        write_u32le(reply + 8, 0u);
        check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), length,
                                             version, &value, NULL) ==
                  NTASI_DART_ACPI_ERR_COUNT,
              "Count == 0 rejected");
        write_u32le(reply + 8, 2u);
        check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), length,
                                             version, &value, NULL) ==
                  NTASI_DART_ACPI_ERR_COUNT,
              "Count == 2 rejected");

        /* A string return (type 1) is neither an integer nor a buffer. */
        length = build_reply(reply, version, 1u, 4u, 1u);
        check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), length,
                                             version, &value, NULL) ==
                  NTASI_DART_ACPI_ERR_ARGUMENT_TYPE,
              "string-typed reply rejected");

        /* An implausible width must never be sign/zero extended into an
         * address. */
        length = build_reply(reply, version, NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER,
                             4u, 1u);
        if (version == NTASI_DART_ACPI_EVAL_V1)
            write_u16le(reply + 12 + 2, 3u);
        else
            write_u32le(reply + 12 + 4, 3u);
        check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), length,
                                             version, &value, NULL) ==
                  NTASI_DART_ACPI_ERR_ARGUMENT_WIDTH,
              "3-byte value rejected");
    }

    check(ntasi_dart_acpi_decode_integer(NULL, 16, 16,
                                         NTASI_DART_ACPI_EVAL_V2, &value,
                                         NULL) == NTASI_DART_ACPI_ERR_ARGUMENT,
          "null buffer rejected");
    length = build_reply(reply, NTASI_DART_ACPI_EVAL_V2,
                         NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER, 4u, 1u);
    check(ntasi_dart_acpi_decode_integer(reply, sizeof(reply), length, 7,
                                         &value, NULL) ==
              NTASI_DART_ACPI_ERR_VERSION,
          "unknown eval version rejected");
}

static void test_compose(void)
{
    struct ntasi_dart_acpi_u64 composed;

    /* No companion method: the primary is used verbatim. */
    check(ntasi_dart_acpi_compose_u64(TEST_RESERVATION_BASE, 0, 0,
                                      &composed) == NTASI_DART_ACPI_OK,
          "compose without a high half succeeds");
    check(composed.value == TEST_RESERVATION_BASE, "verbatim value");
    check(composed.reconstructed == 0, "verbatim is not a reconstruction");

    /* A 64-bit-clean ACPI build: primary already carries the high half, and
     * the companion agrees. Nothing is reconstructed. */
    check(ntasi_dart_acpi_compose_u64(TEST_RESERVATION_BASE, 1,
                                      TEST_RESERVATION_BASE >> 32,
                                      &composed) == NTASI_DART_ACPI_OK,
          "compose with an agreeing high half succeeds");
    check(composed.value == TEST_RESERVATION_BASE, "agreeing value");
    check(composed.reconstructed == 0,
          "an already-64-bit primary is not reported as reconstructed");

    /* A truncating ACPI build: the primary lost bits 63:32 and the companion
     * puts them back. This is the case the whole DRTH/RSVH contract exists
     * for. */
    check(ntasi_dart_acpi_compose_u64(TEST_RESERVATION_BASE & 0xffffffffu, 1,
                                      TEST_RESERVATION_BASE >> 32,
                                      &composed) == NTASI_DART_ACPI_OK,
          "compose repairs a truncated primary");
    check(composed.value == TEST_RESERVATION_BASE, "repaired value");
    check(composed.reconstructed == 1, "repair is reported");

    /* Two methods that disagree about a real high half is a firmware bug and
     * must not be papered over as a truncation. */
    check(ntasi_dart_acpi_compose_u64(TEST_RESERVATION_BASE, 1, 0x99u,
                                      &composed) ==
              NTASI_DART_ACPI_ERR_HIGH_HALF_MISMATCH,
          "disagreeing high half rejected");
    /* A high half that does not fit in 32 bits would silently lose bits. */
    check(ntasi_dart_acpi_compose_u64(0u, 1, UINT64_C(0x1) << 32, &composed) ==
              NTASI_DART_ACPI_ERR_HIGH_HALF_MISMATCH,
          "oversized high half rejected");
    /* A zero high half alongside a zero primary is legal (and then rejected
     * later by plan validation as RESERVATION_ZERO, with a better message). */
    check(ntasi_dart_acpi_compose_u64(0u, 1, 0u, &composed) ==
              NTASI_DART_ACPI_OK,
          "zero/zero composes");
    check(composed.value == 0u, "zero/zero value");
    check(ntasi_dart_acpi_compose_u64(0u, 0, 0u, NULL) ==
              NTASI_DART_ACPI_ERR_ARGUMENT,
          "null output rejected");

    /* Truncation recognition against a known-good constant, used only for
     * logging. */
    check(ntasi_dart_acpi_is_truncation_of(TEST_DART_BASE & 0xffffffffu,
                                           TEST_DART_BASE) == 1,
          "low half of the aperture recognized as a truncation");
    check(ntasi_dart_acpi_is_truncation_of(TEST_DART_BASE, TEST_DART_BASE) == 0,
          "an intact value is not a truncation");
    check(ntasi_dart_acpi_is_truncation_of(0x12345678u, TEST_DART_BASE) == 0,
          "an unrelated value is not a truncation");
    check(ntasi_dart_acpi_is_truncation_of(0x4000u, 0x4000u) == 0,
          "a value that fits in 32 bits can never be truncated");
}

static void test_plan(void)
{
    struct ntasi_dart_acpi_plan plan;

    plan.dart_base = TEST_DART_BASE;
    plan.dart_length = TEST_DART_LENGTH;
    plan.reservation_base = TEST_RESERVATION_BASE;
    plan.reservation_size = TEST_RESERVATION_SIZE;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_OK,
          "the measured 2026-07-30 plan validates");

    /* A different, equally legal reservation base validates too: the
     * reservation must never be checked against a constant. */
    plan.reservation_base = UINT64_C(0x10022004000);
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_OK,
          "a different dynamically-allocated reservation also validates");
    plan.reservation_base = TEST_RESERVATION_BASE;

    plan.dart_base = 0;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_BASE_ZERO,
          "a zero DRTB is named, not treated as a generic mismatch");

    /* The exact failure a truncating ACPI build produces with no DRTH. */
    plan.dart_base = TEST_DART_BASE & 0xffffffffu;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_BASE_MISMATCH,
          "a truncated DRTB is rejected");
    plan.dart_base = TEST_DART_BASE;

    plan.dart_length = 0x1000u;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_LENGTH,
          "a wrong DRTL is rejected");
    plan.dart_length = TEST_DART_LENGTH;

    plan.reservation_base = 0;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_ZERO,
          "a zero RSVB means PEI withheld the reservation, and says so");

    /* Below the 4-GiB floor: the truncation the driver must never map. */
    plan.reservation_base = TEST_RESERVATION_BASE & 0xffffffffu;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_TRUNCATED,
          "a 32-bit-truncated RSVB is refused before it can be mapped");
    /* ...and the floor is checked after alignment, so a truncated-but-aligned
     * value still reports truncation rather than a misleading align error. */
    check((TEST_RESERVATION_BASE & 0xffffffffu) %
              NTASI_DART_ACPI_RESERVATION_ALIGNMENT ==
          0u,
          "the measured truncation is itself 16-KiB aligned (so the floor, "
          "not the alignment check, is what must catch it)");

    plan.reservation_base = TEST_RESERVATION_BASE + 0x1000u;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_ALIGN,
          "a 4-KiB-aligned RSVB is rejected: the DART granule is 16 KiB");
    plan.reservation_base = TEST_RESERVATION_BASE;

    plan.reservation_size = 0x8000u;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_SIZE,
          "a wrong RSVS is rejected");
    plan.reservation_size = TEST_RESERVATION_SIZE;

    /* Arithmetic that would wrap must be caught before any mapping. */
    plan.reservation_base = UINT64_MAX - 0x3fffu;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_OVERFLOW,
          "a reservation that wraps 64 bits is rejected");

    /*
     * A reservation that lands on the register aperture would have the driver
     * map the same physical page twice with two incompatible meanings. The
     * aperture is itself above the 4-GiB floor and 16-KiB aligned, so nothing
     * earlier in the chain masks this case -- the overlap check is what
     * catches it.
     */
    plan.reservation_base = TEST_DART_BASE;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_OVERLAPS_DART,
          "a reservation on top of the register aperture is rejected");
    /* Partial overlap from below, i.e. the reservation's tail reaching into
     * the aperture, is caught too -- not just the exactly-equal base. */
    plan.reservation_base = TEST_DART_BASE - 0x4000u;
    check(ntasi_dart_acpi_plan_validate(&plan, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_OVERLAPS_DART,
          "a reservation whose tail reaches the aperture is rejected");
    plan.reservation_base = TEST_RESERVATION_BASE;

    check(ntasi_dart_acpi_plan_validate(NULL, TEST_DART_BASE,
                                        TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_ARGUMENT,
          "null plan rejected");

    /*
     * Wildcard mode (expected_dart_base == 0): cross-Mac unification for M1/M2/
     * M3/M4 machines whose PCIe DART aperture is not J414s's 0x594000000.
     * Must enforce >= 4 GiB floor, 16-KiB alignment, non-overflow, exact
     * dart_length (0x4000), and disjointness from the carveout.
     */
    plan.dart_base = UINT64_C(0x694000000);
    plan.dart_length = TEST_DART_LENGTH;
    plan.reservation_base = TEST_RESERVATION_BASE;
    plan.reservation_size = TEST_RESERVATION_SIZE;
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_OK,
          "wildcard accepts a valid non-J414s 16-KiB-aligned >=4GiB DART base");

    /* Original J414s aperture also validates under wildcard. */
    plan.dart_base = TEST_DART_BASE;
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_OK,
          "wildcard accepts J414s DART base");

    /* Zero base is still rejected as ZERO. */
    plan.dart_base = 0u;
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_BASE_ZERO,
          "wildcard rejects zero DRTB");

    /* Truncated 32-bit DRTB (< 4 GiB) is rejected as TRUNCATED even though it
     * is 16-KiB aligned. */
    plan.dart_base = TEST_DART_BASE & 0xffffffffu;
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_BASE_TRUNCATED,
          "wildcard rejects 32-bit-truncated DRTB below 4 GiB");

    /* Misaligned (4-KiB) DART base rejected. */
    plan.dart_base = UINT64_C(0x694001000);
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_BASE_ALIGN,
          "wildcard rejects 4-KiB-aligned DRTB");

    /* Overflow on dart_base + dart_length rejected. */
    plan.dart_base = UINT64_MAX - 0x3fffu;
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_BASE_OVERFLOW,
          "wildcard rejects DRTB + DRTL 64-bit wrap");

    /* Below minimum aperture length rejected, larger >= 0x4000 16-KiB-aligned
     * apertures (e.g. 0x8000 / 0x10000 for DART v2.2+/v2.4 exception regs)
     * accepted, and misaligned / oversized lengths rejected. */
    plan.dart_base = UINT64_C(0x694000000);
    plan.dart_length = 0x2000u;
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_LENGTH,
          "wildcard rejects dart_length below minimum 0x4000");
    plan.dart_length = 0x5000u;
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_LENGTH,
          "wildcard rejects non-16-KiB-aligned dart_length");
    plan.dart_length = 0x8000u;
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_OK,
          "wildcard accepts v2.2+/v2.4 0x8000 exception aperture");
    plan.dart_length = 0x20000u;
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_OK,
          "wildcard accepts 0x20000 aperture");
    plan.dart_length = UINT64_C(0x200000);
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_DART_LENGTH,
          "wildcard rejects excessively large dart_length");
    /* Overlap check must use the real wider dart_length (0x8000). */
    plan.dart_length = 0x8000u;
    plan.reservation_base = UINT64_C(0x694004000);
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_OVERLAPS_DART,
          "wildcard catches reservation overlapping extended 0x8000 aperture");
    plan.reservation_base = TEST_RESERVATION_BASE;
    plan.dart_length = TEST_DART_LENGTH;

    /* Overlap between arbitrary wildcard DART aperture and carveout rejected. */
    plan.reservation_base = UINT64_C(0x694000000);
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_OVERLAPS_DART,
          "wildcard rejects carveout overlapping DART aperture");
    plan.reservation_base = UINT64_C(0x693ff4000);
    check(ntasi_dart_acpi_plan_validate(&plan, 0u, TEST_DART_LENGTH,
                                        TEST_RESERVATION_SIZE) ==
              NTASI_DART_ACPI_ERR_RESERVATION_OVERLAPS_DART,
          "wildcard rejects carveout tail overlapping DART aperture");

    /* Live-ADT base membership validation: accepts any SoC DART PA in ADT,
     * rejects bogus aligned >=4GiB PAs and empty ADT sets. */
    {
        static const uint64_t t6031_darts[2] = {
            UINT64_C(0x694000000),
            UINT64_C(0x695000000),
        };
        plan.dart_base = UINT64_C(0x694000000);
        plan.dart_length = TEST_DART_LENGTH;
        plan.reservation_base = TEST_RESERVATION_BASE;
        plan.reservation_size = TEST_RESERVATION_SIZE;
        check(ntasi_dart_acpi_plan_validate_adt(&plan, t6031_darts, 2u,
                                                TEST_DART_LENGTH,
                                                TEST_RESERVATION_SIZE) ==
                  NTASI_DART_ACPI_OK,
              "ADT validator accepts non-J414s DART PA present in ADT");
        plan.dart_base = UINT64_C(0x700000000);
        check(ntasi_dart_acpi_plan_validate_adt(&plan, t6031_darts, 2u,
                                                TEST_DART_LENGTH,
                                                TEST_RESERVATION_SIZE) ==
                  NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT,
              "ADT validator rejects bogus aligned PA absent from ADT");
        plan.dart_base = UINT64_C(0x694000000);
        check(ntasi_dart_acpi_plan_validate_adt(&plan, NULL, 0u,
                                                TEST_DART_LENGTH,
                                                TEST_RESERVATION_SIZE) ==
                  NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT,
              "ADT validator fails closed on empty ADT inventory");
    }
}

static void test_crs_cross_check(void)
{
    struct ntasi_dart_acpi_plan plan;

    plan.dart_base = TEST_DART_BASE;
    plan.dart_length = TEST_DART_LENGTH;
    plan.reservation_base = TEST_RESERVATION_BASE;
    plan.reservation_size = TEST_RESERVATION_SIZE;

    /*
     * Forward compatibility with a firmware that restores an aperture-only
     * _CRS. The methods stay authoritative; _CRS is only allowed to agree.
     */
    check(ntasi_dart_acpi_plan_matches_crs(&plan, TEST_DART_BASE,
                                           TEST_DART_LENGTH) ==
              NTASI_DART_ACPI_OK,
          "an aperture _CRS that agrees with DRTB/DRTL is accepted");
    check(ntasi_dart_acpi_plan_matches_crs(&plan, TEST_RESERVATION_BASE,
                                           TEST_DART_LENGTH) ==
              NTASI_DART_ACPI_ERR_CRS_BASE_MISMATCH,
          "a _CRS descriptor that is not the aperture is refused");
    check(ntasi_dart_acpi_plan_matches_crs(&plan, TEST_DART_BASE, 0x10000u) ==
              NTASI_DART_ACPI_ERR_CRS_LENGTH_MISMATCH,
          "a _CRS aperture of the wrong length is refused");
    check(ntasi_dart_acpi_plan_matches_crs(NULL, 0, 0) ==
              NTASI_DART_ACPI_ERR_ARGUMENT,
          "null plan rejected");
}

static void test_status_text(void)
{
    static const int codes[] = {
        NTASI_DART_ACPI_OK,
        NTASI_DART_ACPI_ERR_ARGUMENT,
        NTASI_DART_ACPI_ERR_VERSION,
        NTASI_DART_ACPI_ERR_SHORT_BUFFER,
        NTASI_DART_ACPI_ERR_SIGNATURE,
        NTASI_DART_ACPI_ERR_LENGTH,
        NTASI_DART_ACPI_ERR_COUNT,
        NTASI_DART_ACPI_ERR_ARGUMENT_TYPE,
        NTASI_DART_ACPI_ERR_ARGUMENT_WIDTH,
        NTASI_DART_ACPI_ERR_HIGH_HALF_MISMATCH,
        NTASI_DART_ACPI_ERR_DART_BASE_ZERO,
        NTASI_DART_ACPI_ERR_DART_BASE_MISMATCH,
        NTASI_DART_ACPI_ERR_DART_BASE_ALIGN,
        NTASI_DART_ACPI_ERR_DART_BASE_TRUNCATED,
        NTASI_DART_ACPI_ERR_DART_BASE_OVERFLOW,
        NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT,
        NTASI_DART_ACPI_ERR_DART_LENGTH,
        NTASI_DART_ACPI_ERR_RESERVATION_ZERO,
        NTASI_DART_ACPI_ERR_RESERVATION_SIZE,
        NTASI_DART_ACPI_ERR_RESERVATION_ALIGN,
        NTASI_DART_ACPI_ERR_RESERVATION_TRUNCATED,
        NTASI_DART_ACPI_ERR_RESERVATION_OVERFLOW,
        NTASI_DART_ACPI_ERR_RESERVATION_OVERLAPS_DART,
        NTASI_DART_ACPI_ERR_CRS_BASE_MISMATCH,
        NTASI_DART_ACPI_ERR_CRS_LENGTH_MISMATCH,
    };
    size_t i;

    /* Requirement 3 of this change: no failure may reach the log as a bare
     * STATUS_DEVICE_CONFIGURATION_ERROR, so every status must have its own
     * sentence. */
    for (i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        const char *text = ntasi_dart_acpi_status_text(codes[i]);

        check(text != NULL, "status text is never null");
        check(strcmp(text, "unrecognized status") != 0,
              "every defined status has its own message");
        if (codes[i] != NTASI_DART_ACPI_OK)
            check(strlen(text) > 16,
                  "every failure explains itself, rather than naming a token");
    }
    check(strcmp(ntasi_dart_acpi_status_text(1234), "unrecognized status") == 0,
          "an undefined status falls back safely");
}

int main(void)
{
    test_decode();
    test_compose();
    test_plan();
    test_crs_cross_check();
    test_status_text();
    printf("apple-dart-acpi-discovery: method-based DRT0 discovery contract "
           "passed\n");
    return 0;
}
