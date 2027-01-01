/* SPDX-License-Identifier: MIT */

/*
 * Host tests for the AppleSmcGpio REG_BINARY telemetry record.
 *
 * StartController returns STATUS_SUCCESS whether or not the SMC session
 * booted -- on purpose, so a dead transport cannot poison the trackpad's
 * resource binding -- which means session_boot_status and shmem_address exist
 * nowhere else.  A record a decoder cannot read is therefore the difference
 * between "the RTKit handshake never completed" and no information at all, so
 * the properties that make it decodable are pinned here rather than assumed:
 *
 *   1. The header compiles standalone -- no WDK, no <ntddk.h>.
 *   2. The struct has NO implicit padding anywhere, checked from
 *      offsetof/sizeof rather than from a transcribed offset table.
 *   3. A byte-level round trip at the offsets a decoder reads.
 *   4. The magic and success marker decode to their documented ASCII.
 *
 * tests/test_ntasi_driver_telemetry.py covers the other direction: that
 * AppleSmcGpioTelemetry.layout.json and the header's _Static_assert lines
 * agree field for field.
 */

#include "../AppleSmcGpioTelemetry.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct apple_smc_gpio_start_telemetry_v1 record_t;

struct field {
    const char *name;
    size_t offset;
    size_t size;
};

#define FIELD(_name) \
    { #_name, offsetof(record_t, _name), sizeof(((record_t *)0)->_name) }

static const struct field fields[] = {
    FIELD(shmem_address),
    FIELD(asc_physical),
    FIELD(sram_physical),
    FIELD(connected_mask),
    FIELD(signature),
    FIELD(version),
    FIELD(size),
    FIELD(stage),
    FIELD(flags),
    FIELD(success_marker),
    FIELD(terminal_status),
    FIELD(prepare_status),
    FIELD(session_boot_status),
    FIELD(last_retry_status),
    FIELD(last_connect_status),
    FIELD(last_write_status),
    FIELD(last_diag_status),
    FIELD(asc_length),
    FIELD(sram_length),
    FIELD(interrupt_resource_count),
    FIELD(iop_power),
    FIELD(ap_power),
    FIELD(system_endpoints),
    FIELD(notification_count),
    FIELD(last_result_code),
    FIELD(boot_attempts),
    FIELD(boot_successes),
    FIELD(key_reads_attempted),
    FIELD(key_reads_succeeded),
    FIELD(pin_writes),
    FIELD(first_key_read),
    FIELD(first_key_bytes),
    FIELD(diag_preprocess_served),
    FIELD(reserved1),
};

static void test_no_implicit_padding(void)
{
    size_t expected = 0;
    size_t index;

    for (index = 0; index < sizeof(fields) / sizeof(fields[0]); index++) {
        if (fields[index].offset != expected) {
            fprintf(stderr,
                    "field %s is at %zu, expected %zu: implicit padding a "
                    "decoder would have to guess at\n",
                    fields[index].name, fields[index].offset, expected);
            assert(fields[index].offset == expected);
        }
        expected += fields[index].size;
    }
    assert(expected == sizeof(record_t));
    assert(sizeof(record_t) == 152u);
    assert(sizeof(record_t) % 8u == 0u);
}

static uint64_t read_le(const unsigned char *bytes, size_t offset, size_t size)
{
    uint64_t value = 0;
    size_t index;

    for (index = 0; index < size; index++)
        value |= (uint64_t)bytes[offset + index] << (8u * index);
    return value;
}

static void test_byte_level_round_trip(void)
{
    record_t record;
    unsigned char image[sizeof(record_t)];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_SMC_GPIO_TELEMETRY_SIGNATURE;
    record.version = APPLE_SMC_GPIO_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    /* The _CRS windows SMCG.asl pins. */
    record.asc_physical = UINT64_C(0x00000002A2400000);
    record.sram_physical = UINT64_C(0x00000002A3E00000);
    record.asc_length = 0xC000u;
    record.sram_length = 0x100000u;
    /* The handshake never completed: the state every boot so far has been in. */
    record.shmem_address = 0;
    record.session_boot_status = (int32_t)0xC00000B5; /* STATUS_IO_TIMEOUT */
    record.stage = (uint32_t)APPLE_SMC_GPIO_STAGE_START_ATTEMPTED;
    record.success_marker = 0;

    memcpy(image, &record, sizeof(image));

    assert(read_le(image, offsetof(record_t, signature), 4) ==
           APPLE_SMC_GPIO_TELEMETRY_SIGNATURE);
    assert(read_le(image, offsetof(record_t, asc_physical), 8) ==
           UINT64_C(0x00000002A2400000));
    assert(read_le(image, offsetof(record_t, sram_physical), 8) ==
           UINT64_C(0x00000002A3E00000));
    assert(read_le(image, offsetof(record_t, session_boot_status), 4) ==
           UINT64_C(0xC00000B5));
    assert(read_le(image, offsetof(record_t, stage), 4) ==
           (uint64_t)APPLE_SMC_GPIO_STAGE_START_ATTEMPTED);
    /* Both zeroes are the evidence, so both must be plainly readable. */
    assert(read_le(image, offsetof(record_t, shmem_address), 8) == 0u);
    assert(read_le(image, offsetof(record_t, success_marker), 4) == 0u);
    assert(read_le(image, offsetof(record_t, key_reads_succeeded), 4) == 0u);

    /* And the other direction: a key that WAS read is legible as four ASCII
     * characters plus its first four payload bytes. */
    memcpy(record.first_key_read, "B0FC", 4);
    record.first_key_bytes = 0x00001234u;
    record.key_reads_succeeded = 1u;
    record.flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_KEY_READ_OBSERVED;
    memcpy(image, &record, sizeof(image));
    assert(memcmp(image + offsetof(record_t, first_key_read), "B0FC", 4) == 0);
    assert(read_le(image, offsetof(record_t, first_key_bytes), 4) == 0x1234u);
    assert((read_le(image, offsetof(record_t, flags), 4) &
            APPLE_SMC_GPIO_TELEMETRY_FLAG_KEY_READ_OBSERVED) != 0u);

    /*
     * The preprocess evidence pair: registration is a flag, delivery is a
     * counter.  The counter claimed the reserved0 padding slot at offset
     * 144, so a build without the preprocess is byte-identical to the old
     * guaranteed-zero padding there -- both statements must stay legible
     * and the flag value itself is ABI.
     */
    assert(APPLE_SMC_GPIO_TELEMETRY_FLAG_DIAG_PREPROCESS == 0x800u);
    assert(offsetof(record_t, diag_preprocess_served) == 144u);
    record.flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_DIAG_PREPROCESS;
    /* The start went on with the session of the driver before (no HELLO). */
    assert(APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_ADOPTED == 0x1000u);
    record.diag_preprocess_served = 22u; /* one battery poll pass */
    memcpy(image, &record, sizeof(image));
    assert((read_le(image, offsetof(record_t, flags), 4) &
            APPLE_SMC_GPIO_TELEMETRY_FLAG_DIAG_PREPROCESS) != 0u);
    assert(read_le(image, offsetof(record_t, diag_preprocess_served), 4) ==
           22u);
}

static void test_constants_decode_to_their_documented_ascii(void)
{
    uint32_t signature = APPLE_SMC_GPIO_TELEMETRY_SIGNATURE;
    uint32_t marker = APPLE_SMC_GPIO_TELEMETRY_SUCCESS_MARKER;
    char text[5];

    text[0] = (char)(signature & 0xFFu);
    text[1] = (char)((signature >> 8) & 0xFFu);
    text[2] = (char)((signature >> 16) & 0xFFu);
    text[3] = (char)((signature >> 24) & 0xFFu);
    text[4] = '\0';
    assert(strcmp(text, "ASGT") == 0);

    text[0] = (char)(marker & 0xFFu);
    text[1] = (char)((marker >> 8) & 0xFFu);
    text[2] = (char)((marker >> 16) & 0xFFu);
    text[3] = (char)((marker >> 24) & 0xFFu);
    assert(strcmp(text, "SHMP") == 0);
}

static void test_stage_enum_is_monotonic(void)
{
    assert(APPLE_SMC_GPIO_STAGE_NONE < APPLE_SMC_GPIO_STAGE_DEVICE_ADD);
    assert(APPLE_SMC_GPIO_STAGE_DEVICE_ADD <
           APPLE_SMC_GPIO_STAGE_RESOURCES_MAPPED);
    assert(APPLE_SMC_GPIO_STAGE_RESOURCES_MAPPED <
           APPLE_SMC_GPIO_STAGE_START_ATTEMPTED);
    assert(APPLE_SMC_GPIO_STAGE_START_ATTEMPTED <
           APPLE_SMC_GPIO_STAGE_SESSION_UP);
    assert(APPLE_SMC_GPIO_STAGE_SESSION_UP <
           APPLE_SMC_GPIO_STAGE_PINS_CONNECTED);
    assert(APPLE_SMC_GPIO_STAGE_PINS_CONNECTED <
           APPLE_SMC_GPIO_STAGE_KEY_READ);
    assert(APPLE_SMC_GPIO_STAGE_KEY_READ < APPLE_SMC_GPIO_STAGE_PIN_WRITTEN);
    assert(APPLE_SMC_GPIO_STAGE_PIN_WRITTEN < APPLE_SMC_GPIO_STAGE_COMPLETE);
}

int main(void)
{
    test_no_implicit_padding();
    test_byte_level_round_trip();
    test_constants_decode_to_their_documented_ascii();
    test_stage_enum_is_monotonic();
    printf("AppleSmcGpioTelemetryTests: PASS\n");
    return 0;
}
