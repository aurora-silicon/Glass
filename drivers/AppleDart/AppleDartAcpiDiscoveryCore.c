/* SPDX-License-Identifier: MIT */

#include "AppleDartAcpiDiscoveryCore.h"

#include <string.h>

/*
 * Every multi-byte field of an ACPI_EVAL_OUTPUT_BUFFER is read with memcpy at
 * an explicit offset rather than by casting a struct over the reply. The
 * reply is a variable-length, UNALIGNED structure by acpiioct.h's own
 * declaration (PACPI_METHOD_ARGUMENT is `UNALIGNED *`), and this module must
 * also compile and run on the build host where the WDK's types do not exist.
 */
static uint16_t
read_u16(const uint8_t *bytes)
{
    uint16_t value = 0;

    memcpy(&value, bytes, sizeof(value));
    return value;
}

static uint32_t
read_u32(const uint8_t *bytes)
{
    uint32_t value = 0;

    memcpy(&value, bytes, sizeof(value));
    return value;
}

static uint64_t
read_u64(const uint8_t *bytes)
{
    uint64_t value = 0;

    memcpy(&value, bytes, sizeof(value));
    return value;
}

const char *
ntasi_dart_acpi_status_text(int status)
{
    switch (status) {
    case NTASI_DART_ACPI_OK:
        return "ok";
    case NTASI_DART_ACPI_ERR_ARGUMENT:
        return "bad decoder argument (null buffer or output pointer)";
    case NTASI_DART_ACPI_ERR_VERSION:
        return "unknown ACPI eval IOCTL version";
    case NTASI_DART_ACPI_ERR_SHORT_BUFFER:
        return "ACPI reply is shorter than one ACPI_EVAL_OUTPUT_BUFFER";
    case NTASI_DART_ACPI_ERR_SIGNATURE:
        return "ACPI reply signature is not the expected 'BoeA'/'KoeA'";
    case NTASI_DART_ACPI_ERR_LENGTH:
        return "ACPI reply Length disagrees with the bytes actually returned";
    case NTASI_DART_ACPI_ERR_COUNT:
        return "ACPI method did not return exactly one value";
    case NTASI_DART_ACPI_ERR_ARGUMENT_TYPE:
        return "ACPI method returned neither an integer nor a buffer";
    case NTASI_DART_ACPI_ERR_ARGUMENT_WIDTH:
        return "ACPI method returned a value that is neither 4 nor 8 bytes";
    case NTASI_DART_ACPI_ERR_HIGH_HALF_MISMATCH:
        return "the method and its high-half companion describe different "
               "addresses (firmware bug, not truncation)";
    case NTASI_DART_ACPI_ERR_DART_BASE_ZERO:
        return "DRTB returned zero: firmware published no DART aperture";
    case NTASI_DART_ACPI_ERR_DART_BASE_MISMATCH:
        return "DRTB does not equal the source-pinned J414s T8110 aperture "
               "0x594000000 (wrong board, or a 32-bit-truncated DRTB with no "
               "DRTH to repair it)";
    case NTASI_DART_ACPI_ERR_DART_BASE_ALIGN:
        return "DRTB is not aligned to the 16-KiB DART register granule";
    case NTASI_DART_ACPI_ERR_DART_BASE_TRUNCATED:
        return "DRTB is below 4 GiB, which is not a valid Apple Silicon PCIe "
               "DART aperture: ACPI truncated the 64-bit method result and no "
               "DRTH high-half method repaired it";
    case NTASI_DART_ACPI_ERR_DART_BASE_OVERFLOW:
        return "DRTB + DRTL overflows 64 bits";
    case NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT:
        return "DRTB does not match any /arm-io/dart-* physical aperture "
               "discovered in the running SoC's live ADT";
    case NTASI_DART_ACPI_ERR_DART_LENGTH:
        return "DRTL is below the minimum DART aperture length, misaligned, "
               "or exceeds the maximum supported aperture length";
    case NTASI_DART_ACPI_ERR_RESERVATION_ZERO:
        return "RSVB returned zero: PEI withheld the wireless reservation "
               "this boot (see the firmware's own \"WirelessDART\" log lines)";
    case NTASI_DART_ACPI_ERR_RESERVATION_SIZE:
        return "RSVS is not the ABI v2 reservation size 0x10000";
    case NTASI_DART_ACPI_ERR_RESERVATION_ALIGN:
        return "RSVB is not 16-KiB aligned";
    case NTASI_DART_ACPI_ERR_RESERVATION_TRUNCATED:
        return "RSVB is below 4 GiB, which is not a possible J414s DRAM "
               "address: this ACPI build truncated the 64-bit method result "
               "and no RSVH high-half method was available to repair it";
    case NTASI_DART_ACPI_ERR_RESERVATION_OVERFLOW:
        return "RSVB + RSVS overflows 64 bits";
    case NTASI_DART_ACPI_ERR_RESERVATION_OVERLAPS_DART:
        return "the reservation overlaps the DART register aperture";
    case NTASI_DART_ACPI_ERR_CRS_BASE_MISMATCH:
        return "the _CRS memory descriptor's base disagrees with DRTB";
    case NTASI_DART_ACPI_ERR_CRS_LENGTH_MISMATCH:
        return "the _CRS memory descriptor's length disagrees with DRTL";
    default:
        return "unrecognized status";
    }
}

int
ntasi_dart_acpi_decode_integer(const uint8_t *buffer, size_t buffer_length,
                               size_t returned_length, int eval_version,
                               uint64_t *out_value, uint32_t *out_width_bytes)
{
    size_t data_offset;
    size_t length_offset;
    size_t argument_offset;
    size_t available;
    uint32_t reply_length;
    uint32_t reply_count;
    uint32_t data_length;
    uint32_t expected_signature;
    uint16_t argument_type;

    if (buffer == NULL || out_value == NULL)
        return NTASI_DART_ACPI_ERR_ARGUMENT;

    switch (eval_version) {
    case NTASI_DART_ACPI_EVAL_V1:
        expected_signature = NTASI_DART_ACPI_OUTPUT_SIGNATURE_V1;
        length_offset = NTASI_DART_ACPI_ARGUMENT_V1_DATA_LENGTH_OFFSET;
        data_offset = NTASI_DART_ACPI_ARGUMENT_V1_DATA_OFFSET;
        break;
    case NTASI_DART_ACPI_EVAL_V2:
        expected_signature = NTASI_DART_ACPI_OUTPUT_SIGNATURE_V2;
        length_offset = NTASI_DART_ACPI_ARGUMENT_V2_DATA_LENGTH_OFFSET;
        data_offset = NTASI_DART_ACPI_ARGUMENT_V2_DATA_OFFSET;
        break;
    default:
        return NTASI_DART_ACPI_ERR_VERSION;
    }

    /*
     * Trust the smaller of "what the caller gave us" and "what acpi.sys says
     * it wrote". Neither alone is safe: a caller that passes its whole buffer
     * would let a short reply be read past its end, and a reply that claims
     * more than the buffer holds is exactly the malformed case to reject.
     */
    available = returned_length < buffer_length ? returned_length
                                                : buffer_length;
    if (available < NTASI_DART_ACPI_OUTPUT_ARGUMENT_OFFSET)
        return NTASI_DART_ACPI_ERR_SHORT_BUFFER;

    if (read_u32(buffer + NTASI_DART_ACPI_OUTPUT_SIGNATURE_OFFSET) !=
        expected_signature)
        return NTASI_DART_ACPI_ERR_SIGNATURE;

    reply_length = read_u32(buffer + NTASI_DART_ACPI_OUTPUT_LENGTH_OFFSET);
    if (reply_length < NTASI_DART_ACPI_OUTPUT_ARGUMENT_OFFSET ||
        (size_t)reply_length > available)
        return NTASI_DART_ACPI_ERR_LENGTH;

    reply_count = read_u32(buffer + NTASI_DART_ACPI_OUTPUT_COUNT_OFFSET);
    if (reply_count != 1u)
        return NTASI_DART_ACPI_ERR_COUNT;

    argument_offset = NTASI_DART_ACPI_OUTPUT_ARGUMENT_OFFSET;
    if (argument_offset + data_offset > (size_t)reply_length)
        return NTASI_DART_ACPI_ERR_LENGTH;

    argument_type = read_u16(buffer + argument_offset +
                             NTASI_DART_ACPI_ARGUMENT_TYPE_OFFSET);
    if (argument_type != NTASI_DART_ACPI_ARGUMENT_TYPE_INTEGER &&
        argument_type != NTASI_DART_ACPI_ARGUMENT_TYPE_BUFFER)
        return NTASI_DART_ACPI_ERR_ARGUMENT_TYPE;

    if (eval_version == NTASI_DART_ACPI_EVAL_V1)
        data_length = read_u16(buffer + argument_offset + length_offset);
    else
        data_length = read_u32(buffer + argument_offset + length_offset);

    if (data_length != 4u && data_length != 8u)
        return NTASI_DART_ACPI_ERR_ARGUMENT_WIDTH;
    if (argument_offset + data_offset + data_length > (size_t)reply_length)
        return NTASI_DART_ACPI_ERR_LENGTH;

    if (data_length == 4u)
        *out_value = (uint64_t)read_u32(buffer + argument_offset +
                                        data_offset);
    else
        *out_value = read_u64(buffer + argument_offset + data_offset);

    if (out_width_bytes != NULL)
        *out_width_bytes = data_length;
    return NTASI_DART_ACPI_OK;
}

int
ntasi_dart_acpi_compose_u64(uint64_t primary, int have_high, uint64_t high,
                            struct ntasi_dart_acpi_u64 *out)
{
    if (out == NULL)
        return NTASI_DART_ACPI_ERR_ARGUMENT;

    out->value = primary;
    out->reconstructed = 0;

    if (!have_high)
        return NTASI_DART_ACPI_OK;

    /*
     * A high half wider than 32 bits is nonsense from a method whose whole
     * job is to carry bits 63:32, and it must not be silently shifted out.
     */
    if ((high >> 32) != 0u)
        return NTASI_DART_ACPI_ERR_HIGH_HALF_MISMATCH;

    if ((primary >> 32) == high)
        return NTASI_DART_ACPI_OK;

    if ((primary >> 32) == 0u && high != 0u) {
        out->value = (high << 32) | (primary & UINT64_C(0xffffffff));
        out->reconstructed = 1;
        return NTASI_DART_ACPI_OK;
    }

    return NTASI_DART_ACPI_ERR_HIGH_HALF_MISMATCH;
}

int
ntasi_dart_acpi_is_truncation_of(uint64_t primary, uint64_t expected)
{
    if ((expected >> 32) == 0u)
        return 0;
    if ((primary >> 32) != 0u)
        return 0;
    return (primary & UINT64_C(0xffffffff)) ==
           (expected & UINT64_C(0xffffffff));
}

int
ntasi_dart_acpi_plan_validate(const struct ntasi_dart_acpi_plan *plan,
                              uint64_t expected_dart_base,
                              uint64_t min_dart_length,
                              uint64_t expected_reservation_size)
{
    uint64_t reservation_end;
    uint64_t dart_end;

    if (plan == NULL)
        return NTASI_DART_ACPI_ERR_ARGUMENT;

    if (plan->dart_base == 0u)
        return NTASI_DART_ACPI_ERR_DART_BASE_ZERO;
    if (expected_dart_base != 0u) {
        if (plan->dart_base != expected_dart_base)
            return NTASI_DART_ACPI_ERR_DART_BASE_MISMATCH;
    } else {
        if ((plan->dart_base % NTASI_DART_ACPI_RESERVATION_ALIGNMENT) != 0u)
            return NTASI_DART_ACPI_ERR_DART_BASE_ALIGN;
        if (plan->dart_base < NTASI_DART_ACPI_MIN_PHYSICAL_BASE)
            return NTASI_DART_ACPI_ERR_DART_BASE_TRUNCATED;
    }
    if (min_dart_length == 0u || plan->dart_length < min_dart_length ||
        (plan->dart_length % NTASI_DART_ACPI_RESERVATION_ALIGNMENT) != 0u ||
        plan->dart_length > NTASI_DART_ACPI_MAX_DART_LENGTH)
        return NTASI_DART_ACPI_ERR_DART_LENGTH;
    if (plan->dart_base > UINT64_MAX - plan->dart_length)
        return NTASI_DART_ACPI_ERR_DART_BASE_OVERFLOW;

    if (plan->reservation_base == 0u)
        return NTASI_DART_ACPI_ERR_RESERVATION_ZERO;
    if (plan->reservation_size != expected_reservation_size)
        return NTASI_DART_ACPI_ERR_RESERVATION_SIZE;
    if ((plan->reservation_base % NTASI_DART_ACPI_RESERVATION_ALIGNMENT) != 0u)
        return NTASI_DART_ACPI_ERR_RESERVATION_ALIGN;
    if (plan->reservation_base < NTASI_DART_ACPI_MIN_PHYSICAL_BASE)
        return NTASI_DART_ACPI_ERR_RESERVATION_TRUNCATED;

    if (plan->reservation_base >
        UINT64_MAX - plan->reservation_size)
        return NTASI_DART_ACPI_ERR_RESERVATION_OVERFLOW;

    reservation_end = plan->reservation_base + plan->reservation_size;
    dart_end = plan->dart_base + plan->dart_length;
    if (plan->reservation_base < dart_end && plan->dart_base < reservation_end)
        return NTASI_DART_ACPI_ERR_RESERVATION_OVERLAPS_DART;

    return NTASI_DART_ACPI_OK;
}

int
ntasi_dart_acpi_plan_validate_adt(const struct ntasi_dart_acpi_plan *plan,
                                  const uint64_t *adt_dart_bases,
                                  size_t adt_dart_count,
                                  uint64_t min_dart_length,
                                  uint64_t expected_reservation_size)
{
    int base_status = ntasi_dart_acpi_plan_validate(
        plan, UINT64_C(0), min_dart_length, expected_reservation_size);
    size_t i;

    if (base_status != NTASI_DART_ACPI_OK)
        return base_status;
    if (adt_dart_bases == NULL || adt_dart_count == 0u)
        return NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT;

    for (i = 0; i < adt_dart_count; i++) {
        if (adt_dart_bases[i] == plan->dart_base)
            return NTASI_DART_ACPI_OK;
    }
    return NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT;
}

int
ntasi_dart_acpi_plan_matches_crs(const struct ntasi_dart_acpi_plan *plan,
                                 uint64_t crs_base, uint64_t crs_length)
{
    if (plan == NULL)
        return NTASI_DART_ACPI_ERR_ARGUMENT;
    if (plan->dart_base != crs_base)
        return NTASI_DART_ACPI_ERR_CRS_BASE_MISMATCH;
    if (plan->dart_length != crs_length)
        return NTASI_DART_ACPI_ERR_CRS_LENGTH_MISMATCH;
    return NTASI_DART_ACPI_OK;
}
