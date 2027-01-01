/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_DART_ACPI_DISCOVERY_CORE_H
#define NTASI_APPLE_DART_ACPI_DISCOVERY_CORE_H

/*
 * Portable half of the DRT0 (ACPI\NTAS0011) resource-discovery contract.
 *
 * WHY THIS MODULE EXISTS
 * ----------------------
 * Mu used to publish DRT0 with a _CRS carrying two QWordMemory consumer
 * descriptors: the fixed T8110 DART register aperture (0x594000000/+0x4000)
 * and the 64-KiB page-table carveout m1n1 allocates dynamically from the top
 * of DRAM (e.g. 0x103FFFF0000). The carveout descriptor cannot ever be
 * granted: MemoryInitPeiLib publishes that same range as an
 * EFI_RESOURCE_SYSTEM_MEMORY resource HOB *and* an EfiReservedMemoryType
 * allocation HOB, so Windows' root memory arbiter -- whose assignable range
 * list is the address space minus the firmware-reported system-memory ranges
 * -- sees a device asking to own loader-owned reserved DRAM and refuses. The
 * measured result was CM_PROB_NORMAL_CONFLICT, and a refused descriptor fails
 * the *whole* devnode: there is no partial grant and no fallback.
 *
 * Mu therefore stopped publishing a _CRS and now exposes the same two ranges
 * as integer methods (DRTB/DRTL for the aperture, RSVB/RSVS for the
 * reservation, plus DRTH/RSVH -- see below). This module is the portable,
 * host-tested decoder and validator for that channel: everything about it can
 * be exercised on the build host, so the only untestable part left in
 * AppleDart.c is the IOCTL round trip itself.
 *
 * THE 32-BIT TRUNCATION PROBLEM, AND WHY DRTH/RSVH EXIST
 * ------------------------------------------------------
 * Both of the values that matter are wider than 32 bits (0x5_94000000 and
 * 0x103_FFFF0000), and acpi.sys' IOCTL_ACPI_EVAL_METHOD reply format is not
 * obviously 64-bit clean: ACPI_METHOD_ARGUMENT's integer union member is
 * `ULONG Argument` in both the V1 and the V2 layouts, and the only ULONG64
 * fields anywhere in acpiioct.h are *input* arguments of the _EX variants.
 * The reply does carry an explicit DataLength, so an 8-byte integer is
 * representable -- but whether this ACPI build ever emits one could not be
 * verified offline, and guessing wrong costs a hardware boot.
 *
 * So the contract is truncation-proof by construction rather than by
 * assumption:
 *
 *   - the decoder accepts an integer (or buffer) argument of either 4 or 8
 *     bytes and reports which width it saw;
 *   - Mu publishes a companion "high half" method for each 64-bit value
 *     (DRTH = aperture base >> 32, RSVH = reservation base >> 32), each of
 *     which always fits in 32 bits, so it survives any truncation;
 *   - ntasi_dart_acpi_compose_u64() recombines them and says explicitly
 *     whether the primary method was already 64-bit clean or had to be
 *     repaired from the high half;
 *   - if the high-half method is absent (a firmware image predating this
 *     contract) and the primary came back truncated,
 *     ntasi_dart_acpi_is_truncation_of() lets the caller *name* that
 *     situation in its log instead of failing with a generic mismatch.
 *
 * The result is that one hardware boot answers the question either way: the
 * driver either works against the already-flashed firmware, or it prints
 * exactly which method was truncated and by how much.
 *
 * WHAT THIS MODULE DELIBERATELY DOES NOT DO
 * -----------------------------------------
 * It does not authenticate anything. ACPI -- whether _CRS or a method -- only
 * ever answers "where to look". The proof that the discovered carveout holds
 * a live, complete, uncorrupted m1n1 handoff is the ABI v2 descriptor's own
 * signature, geometry cross-checks and CRC32s
 * (AppleDartWirelessHandoffCore.h, docs/apple-bcm-wireless-dart-handoff-abi-
 * spec.md), which are unchanged by this file and still run against TRUE
 * physical addresses.
 */

#include <stddef.h>
#include <stdint.h>

/*
 * ACPI_EVAL_OUTPUT_BUFFER / ACPI_METHOD_ARGUMENT wire layout.
 *
 * These are not transcribed from documentation or from memory -- every value
 * below is compile-time asserted in AppleDart.c against the WDK's own
 * <acpiioct.h> (FIELD_OFFSET/sizeof), because this project has been bitten
 * more than once by a hand-written header that disagreed with the real one.
 * Keeping them here as plain integers is what makes the decoder host-testable
 * without a WDK.
 *
 * V1 and V2 differ in exactly one place: ACPI_METHOD_ARGUMENT's DataLength is
 * a USHORT in V1 (so Data begins at +4) and a ULONG in V2 (so Data begins at
 * +8, after alignment padding). The enclosing output buffer is identical.
 */
#define NTASI_DART_ACPI_OUTPUT_SIGNATURE_OFFSET 0u
#define NTASI_DART_ACPI_OUTPUT_LENGTH_OFFSET 4u
#define NTASI_DART_ACPI_OUTPUT_COUNT_OFFSET 8u
#define NTASI_DART_ACPI_OUTPUT_ARGUMENT_OFFSET 12u

/* 'BoeA' and 'KoeA' as MSVC multi-character constants. */
#define NTASI_DART_ACPI_OUTPUT_SIGNATURE_V1 0x426f6541u
#define NTASI_DART_ACPI_OUTPUT_SIGNATURE_V2 0x4b6f6541u

#define NTASI_DART_ACPI_ARGUMENT_TYPE_OFFSET 0u
#define NTASI_DART_ACPI_ARGUMENT_V1_DATA_LENGTH_OFFSET 2u
#define NTASI_DART_ACPI_ARGUMENT_V1_DATA_OFFSET 4u
#define NTASI_DART_ACPI_ARGUMENT_V2_DATA_LENGTH_OFFSET 4u
#define NTASI_DART_ACPI_ARGUMENT_V2_DATA_OFFSET 8u

#define NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER 0u
#define NTASI_DART_ACPI_ARGUMENT_TYPE_BUFFER 2u

enum ntasi_dart_acpi_eval_version {
    NTASI_DART_ACPI_EVAL_V1 = 1,
    NTASI_DART_ACPI_EVAL_V2 = 2,
};

/*
 * The J414s reservation is carved from the top of DRAM, and Apple silicon
 * DRAM starts at 0x10000000000. Any reservation base below 4 GiB is therefore
 * not a real address on this machine -- it is a 64-bit value that lost its
 * high half somewhere. This floor is what turns a silent wrong-address
 * MmMapIoSpaceEx (which on a DRAM range would alias OS-owned memory with a
 * conflicting cache attribute) into a named, fail-closed rejection.
 */
#define NTASI_DART_ACPI_MIN_PHYSICAL_BASE UINT64_C(0x100000000)

/* The DART page granule; the reservation and aperture length must be aligned to it. */
#define NTASI_DART_ACPI_RESERVATION_ALIGNMENT UINT64_C(0x4000)

/* Upper bound on accepted DART register aperture length (1 MiB) so v2.2+/v2.4
 * extended exception apertures (>= 0x8000) and Gen3 apertures (0x20000) are
 * accepted while rejecting bogus ACPI lengths before MmMapIoSpaceEx. */
#define NTASI_DART_ACPI_MAX_DART_LENGTH UINT64_C(0x100000)

enum ntasi_dart_acpi_status {
    NTASI_DART_ACPI_OK = 0,
    NTASI_DART_ACPI_ERR_ARGUMENT = -120,
    NTASI_DART_ACPI_ERR_VERSION = -121,
    NTASI_DART_ACPI_ERR_SHORT_BUFFER = -122,
    NTASI_DART_ACPI_ERR_SIGNATURE = -123,
    NTASI_DART_ACPI_ERR_LENGTH = -124,
    NTASI_DART_ACPI_ERR_COUNT = -125,
    NTASI_DART_ACPI_ERR_ARGUMENT_TYPE = -126,
    NTASI_DART_ACPI_ERR_ARGUMENT_WIDTH = -127,
    NTASI_DART_ACPI_ERR_HIGH_HALF_MISMATCH = -128,
    NTASI_DART_ACPI_ERR_DART_BASE_ZERO = -129,
    NTASI_DART_ACPI_ERR_DART_BASE_MISMATCH = -130,
    NTASI_DART_ACPI_ERR_DART_LENGTH = -131,
    NTASI_DART_ACPI_ERR_RESERVATION_ZERO = -132,
    NTASI_DART_ACPI_ERR_RESERVATION_SIZE = -133,
    NTASI_DART_ACPI_ERR_RESERVATION_ALIGN = -134,
    NTASI_DART_ACPI_ERR_RESERVATION_TRUNCATED = -135,
    NTASI_DART_ACPI_ERR_RESERVATION_OVERFLOW = -136,
    NTASI_DART_ACPI_ERR_RESERVATION_OVERLAPS_DART = -137,
    NTASI_DART_ACPI_ERR_CRS_BASE_MISMATCH = -138,
    NTASI_DART_ACPI_ERR_CRS_LENGTH_MISMATCH = -139,
    NTASI_DART_ACPI_ERR_DART_BASE_ALIGN = -140,
    NTASI_DART_ACPI_ERR_DART_BASE_TRUNCATED = -141,
    NTASI_DART_ACPI_ERR_DART_BASE_OVERFLOW = -142,
    NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT = -143,
};

/* Human-readable, log-ready reason for every status above. */
const char *ntasi_dart_acpi_status_text(int status);

/*
 * Decode one ACPI_EVAL_OUTPUT_BUFFER holding exactly one integer (or a 4/8
 * byte buffer, which acpi.sys is also permitted to return for an integer-
 * valued method) into `out_value`.
 *
 * `buffer`          the reply bytes as returned by IOCTL_ACPI_EVAL_METHOD.
 * `buffer_length`   the size of the caller's buffer.
 * `returned_length` bytes acpi.sys actually wrote (Information). Pass
 *                   `buffer_length` if the caller has no better figure; the
 *                   decoder cross-checks it against the reply's own Length.
 * `eval_version`    which IOCTL produced the reply, so the right
 *                   ACPI_METHOD_ARGUMENT layout is used.
 * `out_width_bytes` optional; receives 4 or 8, i.e. how wide the reply
 *                   actually was. A 4 here on a value that must exceed 32
 *                   bits is the truncation signature.
 */
int ntasi_dart_acpi_decode_integer(const uint8_t *buffer, size_t buffer_length,
                                   size_t returned_length, int eval_version,
                                   uint64_t *out_value,
                                   uint32_t *out_width_bytes);

/*
 * Result of recombining a (primary, high-half) method pair. `reconstructed`
 * records that the primary lost its high half and the companion method put it
 * back -- something the driver logs, because it is the difference between
 * "this ACPI build is 64-bit clean" and "this ACPI build truncates, and the
 * firmware's high-half methods are load-bearing".
 */
struct ntasi_dart_acpi_u64 {
    uint64_t value;
    int reconstructed;
};

/*
 * Recombine a 64-bit ACPI value from its primary method and its optional
 * high-half companion.
 *
 *   have_high == 0   -> the value is `primary` verbatim (no companion
 *                       published; the caller must then decide whether a
 *                       high half of zero is plausible for this value).
 *   primary >> 32 == high  -> the primary was 64-bit clean; used verbatim.
 *   primary >> 32 == 0 && high != 0 -> the primary was truncated; the value
 *                       is (high << 32) | (primary & 0xffffffff) and
 *                       `reconstructed` is set.
 *   anything else    -> the two methods disagree about the same address,
 *                       which is a firmware bug, not a truncation:
 *                       NTASI_DART_ACPI_ERR_HIGH_HALF_MISMATCH.
 */
int ntasi_dart_acpi_compose_u64(uint64_t primary, int have_high, uint64_t high,
                                struct ntasi_dart_acpi_u64 *out);

/*
 * True when `primary` is exactly what `expected` becomes if its high 32 bits
 * are dropped. Used only to produce a specific log line ("this ACPI build
 * truncated DRTB; flash a firmware carrying DRTH/RSVH") in place of a generic
 * mismatch; it is never used to accept a value.
 */
int ntasi_dart_acpi_is_truncation_of(uint64_t primary, uint64_t expected);

/* The two ranges DRT0 describes, after composition. */
struct ntasi_dart_acpi_plan {
    uint64_t dart_base;
    uint64_t dart_length;
    uint64_t reservation_base;
    uint64_t reservation_size;
};

/*
 * Validate a composed plan against the platform contract before a single byte
 * of it is handed to MmMapIoSpaceEx.
 *
 * When `expected_dart_base` is non-zero, the DART aperture is checked for exact
 * equality against that silicon constant. When `expected_dart_base == 0`
 * (wildcard mode for cross-Mac unification), the DART aperture is validated
 * against invariants that hold on every Apple Silicon SoC: non-zero, 16-KiB
 * aligned, above the 4-GiB truncation floor, length >= `min_dart_length`
 * (16-KiB aligned and <= NTASI_DART_ACPI_MAX_DART_LENGTH so >= 0x8000 v2.2+/
 * v2.4 exception apertures are accepted), and no 64-bit arithmetic overflow.
 * The reservation is always validated against those same invariants plus exact
 * `expected_reservation_size` and disjointness from the register aperture.
 */
int ntasi_dart_acpi_plan_validate(const struct ntasi_dart_acpi_plan *plan,
                                  uint64_t expected_dart_base,
                                  uint64_t min_dart_length,
                                  uint64_t expected_reservation_size);

/*
 * Validate a composed plan against both universal Apple Silicon invariants
 * and the live ADT's discovered /arm-io* / dart-* physical bases. Fails closed
 * with NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT when the live ADT list is
 * empty or does not contain plan->dart_base.
 */
int ntasi_dart_acpi_plan_validate_adt(const struct ntasi_dart_acpi_plan *plan,
                                      const uint64_t *adt_dart_bases,
                                      size_t adt_dart_count,
                                      uint64_t min_dart_length,
                                      uint64_t expected_reservation_size);

/*
 * Cross-check the method-derived aperture against a _CRS memory descriptor,
 * for the case where a future firmware publishes the register aperture (and
 * only the register aperture) as an arbitrable resource again. The methods
 * stay authoritative; a _CRS that disagrees with them is a firmware
 * contradiction and is refused rather than silently preferred.
 */
int ntasi_dart_acpi_plan_matches_crs(const struct ntasi_dart_acpi_plan *plan,
                                     uint64_t crs_base, uint64_t crs_length);

#endif
