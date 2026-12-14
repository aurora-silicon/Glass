/* SPDX-License-Identifier: MIT */
#include "../AppleDartT8110DomainCore.h"

#include <stdio.h>
#include <stdlib.h>

#define MOCK_REGISTER_WORDS 2048u
#define MOCK_EVENT_CAPACITY 128u
#define TEST_L1_PHYSICAL UINT64_C(0x123440000)
#define TEST_TTBR_ENCODED 0x00123441u

static const struct ntasi_dart_t8110_bus_master_gate all_bus_masters_clear = {
    1,
    1,
};

enum mock_event_kind {
    MOCK_READ = 1,
    MOCK_WRITE = 2,
    MOCK_BARRIER = 3,
};

struct mock_event {
    enum mock_event_kind kind;
    uint32_t offset;
    uint32_t value;
};

struct fixture {
    uint32_t registers[MOCK_REGISTER_WORDS];
    uint32_t read_counts[MOCK_REGISTER_WORDS];
    struct mock_event events[MOCK_EVENT_CAPACITY];
    size_t event_count;
    uint32_t mismatch_offset;
    uint32_t mismatch_read_number;
    uint32_t mismatch_value;
    uint32_t busy_reads_remaining;
    int busy_forever;
    int command_active;
    int stream_enabled;
    uint32_t stream_alias_read_attempts;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dart-t8110-domain: FAIL: %s\n", what);
        exit(1);
    }
}

static size_t register_index(uint32_t offset)
{
    check((offset & 3u) == 0u, "mock register offset aligned");
    check((size_t)(offset / 4u) < MOCK_REGISTER_WORDS,
          "mock register offset bounded");
    return (size_t)(offset / 4u);
}

static void record_event(struct fixture *fixture, enum mock_event_kind kind,
                         uint32_t offset, uint32_t value)
{
    check(fixture->event_count < MOCK_EVENT_CAPACITY,
          "mock event capacity");
    fixture->events[fixture->event_count].kind = kind;
    fixture->events[fixture->event_count].offset = offset;
    fixture->events[fixture->event_count].value = value;
    fixture->event_count++;
}

static int mock_read32(void *context, uint32_t offset, uint32_t *value)
{
    struct fixture *fixture = context;
    size_t index;
    uint32_t result;

    if (offset == NTASI_DART_T8110_STREAM_ENABLE_OFFSET ||
        offset == NTASI_DART_T8110_STREAM_DISABLE_OFFSET) {
        fixture->stream_alias_read_attempts++;
        return -1;
    }
    index = register_index(offset);
    result = fixture->registers[index];
    fixture->read_counts[index]++;
    if (offset == NTASI_DART_T8110_TLB_COMMAND_OFFSET &&
        fixture->command_active != 0) {
        if (fixture->busy_forever != 0 ||
            fixture->busy_reads_remaining != 0u) {
            result |= NTASI_DART_T8110_TLB_COMMAND_BUSY;
            if (fixture->busy_reads_remaining != 0u)
                fixture->busy_reads_remaining--;
        } else {
            result &= ~NTASI_DART_T8110_TLB_COMMAND_BUSY;
        }
    }
    if (offset == fixture->mismatch_offset &&
        fixture->read_counts[index] == fixture->mismatch_read_number)
        result = fixture->mismatch_value;
    record_event(fixture, MOCK_READ, offset, result);
    *value = result;
    return 0;
}

static int mock_write32(void *context, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = context;
    size_t index = register_index(offset);

    record_event(fixture, MOCK_WRITE, offset, value);
    if (offset == NTASI_DART_T8110_STREAM_ENABLE_OFFSET) {
        if ((value & NTASI_DART_T8110_STREAM_SID1_MASK) != 0u)
            fixture->stream_enabled = 1;
    } else if (offset == NTASI_DART_T8110_STREAM_DISABLE_OFFSET) {
        if ((value & NTASI_DART_T8110_STREAM_SID1_MASK) != 0u)
            fixture->stream_enabled = 0;
    } else {
        fixture->registers[index] = value;
    }
    if (offset == NTASI_DART_T8110_TLB_COMMAND_OFFSET)
        fixture->command_active = 1;
    return 0;
}

static int mock_barrier(void *context)
{
    struct fixture *fixture = context;

    record_event(fixture, MOCK_BARRIER, 0u, 0u);
    return 0;
}

static void fixture_init(struct fixture *fixture)
{
    size_t index;

    for (index = 0u; index < MOCK_REGISTER_WORDS; index++) {
        fixture->registers[index] = 0u;
        fixture->read_counts[index] = 0u;
    }
    for (index = 0u; index < MOCK_EVENT_CAPACITY; index++) {
        fixture->events[index].kind = MOCK_READ;
        fixture->events[index].offset = 0u;
        fixture->events[index].value = 0u;
    }
    fixture->event_count = 0u;
    fixture->mismatch_offset = UINT32_MAX;
    fixture->mismatch_read_number = 0u;
    fixture->mismatch_value = 0u;
    fixture->busy_reads_remaining = 0u;
    fixture->busy_forever = 0;
    fixture->command_active = 0;
    fixture->stream_enabled = 0;
    fixture->stream_alias_read_attempts = 0u;

    fixture->registers[register_index(NTASI_DART_T8110_PARAMS1_OFFSET)] =
        NTASI_DART_T8110_PAGE_SHIFT <<
        NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_SHIFT;
    fixture->registers[register_index(NTASI_DART_T8110_PARAMS2_OFFSET)] =
        1u;
    fixture->registers[register_index(NTASI_DART_T8110_PARAMS3_OFFSET)] =
        42u << NTASI_DART_T8110_PARAMS3_PA_WIDTH_SHIFT;
    fixture->registers[register_index(NTASI_DART_T8110_PARAMS4_OFFSET)] =
        256u;
    fixture->registers[register_index(NTASI_DART_T8110_PROTECT_OFFSET)] =
        0u;
    fixture->registers[register_index(NTASI_DART_T8110_TCR_SID1_OFFSET)] =
        6u;
    fixture->registers[register_index(NTASI_DART_T8110_TTBR_SID1_OFFSET)] =
        0x00008001u;
    fixture->registers[register_index(
        NTASI_DART_T8110_TLB_COMMAND_OFFSET)] = 0u;
}

static struct ntasi_dart_t8110_io fixture_io(struct fixture *fixture)
{
    struct ntasi_dart_t8110_io io;

    io.context = fixture;
    io.read32 = mock_read32;
    io.write32 = mock_write32;
    io.barrier = mock_barrier;
    return io;
}

static size_t write_count(const struct fixture *fixture)
{
    size_t count = 0u;
    size_t index;

    for (index = 0u; index < fixture->event_count; index++) {
        if (fixture->events[index].kind == MOCK_WRITE)
            count++;
    }
    return count;
}

static void check_event(const struct fixture *fixture, size_t index,
                        enum mock_event_kind kind, uint32_t offset,
                        uint32_t value, const char *what)
{
    check(index < fixture->event_count, what);
    check(fixture->events[index].kind == kind &&
              fixture->events[index].offset == offset &&
              fixture->events[index].value == value,
          what);
}

static void check_write(const struct fixture *fixture, size_t ordinal,
                        uint32_t offset, uint32_t value, const char *what)
{
    size_t index;
    size_t seen = 0u;

    for (index = 0u; index < fixture->event_count; index++) {
        if (fixture->events[index].kind != MOCK_WRITE)
            continue;
        if (seen == ordinal) {
            check(fixture->events[index].offset == offset &&
                      fixture->events[index].value == value,
                  what);
            return;
        }
        seen++;
    }
    check(0, what);
}

static void check_rollback_tail(const struct fixture *fixture)
{
    size_t first;

    check(fixture->event_count >= 6u, "rollback trace has complete tail");
    first = fixture->event_count - 6u;
    check_event(fixture, first, MOCK_WRITE,
                NTASI_DART_T8110_STREAM_DISABLE_OFFSET,
                NTASI_DART_T8110_STREAM_SID1_MASK,
                "rollback tail disables write-only stream alias");
    check_event(fixture, first + 1u, MOCK_WRITE,
                NTASI_DART_T8110_TCR_SID1_OFFSET, 0u,
                "rollback tail disables TCR");
    check_event(fixture, first + 2u, MOCK_WRITE,
                NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u,
                "rollback tail clears TTBR");
    check_event(fixture, first + 3u, MOCK_BARRIER, 0u, 0u,
                "rollback tail barriers before validation");
    check_event(fixture, first + 4u, MOCK_READ,
                NTASI_DART_T8110_TCR_SID1_OFFSET, 0u,
                "rollback validates readable TCR only");
    check_event(fixture, first + 5u, MOCK_READ,
                NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u,
                "rollback validates readable TTBR only");
}

static void test_success_ordering_and_snapshot(void)
{
    struct fixture fixture;
    struct ntasi_dart_t8110_domain domain;
    struct ntasi_dart_t8110_io io;
    uint32_t encoded = 0u;

    fixture_init(&fixture);
    fixture.busy_reads_remaining = 1u;
    io = fixture_io(&fixture);
    check(ntasi_dart_t8110_domain_encode_ttbr(TEST_L1_PHYSICAL,
                                               &encoded) ==
              NTASI_DART_T8110_DOMAIN_OK &&
              encoded == TEST_TTBR_ENCODED,
          "TTBR exact field encoding");
    check(ntasi_dart_t8110_domain_install(
              &domain, &io, &all_bus_masters_clear, TEST_L1_PHYSICAL, 4u) ==
              NTASI_DART_T8110_DOMAIN_OK,
          "install succeeds");
    check(domain.installed != 0 && domain.rollback_attempted == 0 &&
              domain.poll_reads == 2u,
          "success state recorded");
    check(domain.initial.valid != 0 && domain.initial.params2 == 1u &&
              domain.initial.tcr_sid1 == 6u &&
              domain.initial.ttbr_sid1 == 0x00008001u,
          "firmware state preserved only as raw snapshot");
    check(fixture.stream_alias_read_attempts == 0u &&
              fixture.stream_enabled != 0,
          "set/clear stream aliases are write-only");

    check(fixture.event_count == 22u, "success trace event count");
    check_event(&fixture, 0u, MOCK_READ,
                NTASI_DART_T8110_PARAMS1_OFFSET,
                NTASI_DART_T8110_PAGE_SHIFT <<
                    NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_SHIFT,
                "read PARAMS1 first");
    check_event(&fixture, 7u, MOCK_READ,
                NTASI_DART_T8110_TLB_COMMAND_OFFSET, 0u,
                "finish snapshot before writes");
    check_event(&fixture, 8u, MOCK_WRITE,
                NTASI_DART_T8110_TCR_SID1_OFFSET, 0u,
                "disable TCR first");
    check_event(&fixture, 10u, MOCK_WRITE,
                NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u,
                "clear firmware TTBR second");
    check_event(&fixture, 12u, MOCK_WRITE,
                NTASI_DART_T8110_STREAM_ENABLE_OFFSET,
                NTASI_DART_T8110_STREAM_SID1_MASK,
                "enable SID1 stream third");
    check_event(&fixture, 13u, MOCK_BARRIER, 0u, 0u,
                "publish table barrier before TTBR");
    check_event(&fixture, 14u, MOCK_WRITE,
                NTASI_DART_T8110_TTBR_SID1_OFFSET, TEST_TTBR_ENCODED,
                "install caller TTBR after barrier");
    check_event(&fixture, 16u, MOCK_WRITE,
                NTASI_DART_T8110_TCR_SID1_OFFSET,
                NTASI_DART_T8110_TCR_TRANSLATE_ENABLE,
                "enable translation after TTBR");
    check_event(&fixture, 18u, MOCK_BARRIER, 0u, 0u,
                "translation barrier before flush");
    check_event(&fixture, 19u, MOCK_WRITE,
                NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1,
                "exact SID1 flush at offset 0x80");
    check_event(&fixture, 20u, MOCK_READ,
                NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1 |
                    NTASI_DART_T8110_TLB_COMMAND_BUSY,
                "poll busy at same offset");
    check_event(&fixture, 21u, MOCK_READ,
                NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1,
                "poll completion at same offset");
    check(write_count(&fixture) == 6u,
          "success performs only six ordered writes");
}

static void expect_preflight_failure(struct fixture *fixture,
                                     uint64_t l1_physical,
                                     int expected_status,
                                     const char *what)
{
    struct ntasi_dart_t8110_domain domain;
    struct ntasi_dart_t8110_io io = fixture_io(fixture);

    check(ntasi_dart_t8110_domain_install(
              &domain, &io, &all_bus_masters_clear, l1_physical, 3u) ==
              expected_status,
          what);
    check(write_count(fixture) == 0u,
          "preflight failure performs no write");
    check(fixture->stream_alias_read_attempts == 0u,
          "preflight never reads stream aliases");
}

static void expect_bus_master_gate_rejection(int wifi_clear,
                                             int bluetooth_clear,
                                             int expected_status,
                                             const char *what)
{
    struct fixture fixture;
    struct ntasi_dart_t8110_domain domain;
    struct ntasi_dart_t8110_io io;
    struct ntasi_dart_t8110_bus_master_gate gate;

    fixture_init(&fixture);
    io = fixture_io(&fixture);
    gate.wifi_bus_master_clear = wifi_clear;
    gate.bluetooth_bus_master_clear = bluetooth_clear;
    check(ntasi_dart_t8110_domain_install(
              &domain, &io, &gate, TEST_L1_PHYSICAL, 3u) == expected_status,
          what);
    check(fixture.event_count == 0u && write_count(&fixture) == 0u &&
              domain.initial.valid == 0,
          "bus-master gate rejects before any hardware access");
}

static void test_shared_bus_master_gate(void)
{
    struct fixture fixture;
    struct ntasi_dart_t8110_domain domain;
    struct ntasi_dart_t8110_io io;

    expect_bus_master_gate_rejection(
        0, 1, NTASI_DART_T8110_DOMAIN_ERR_BUS_MASTER_ACTIVE,
        "Wi-Fi bus master must be clear even when Bluetooth is clear");
    expect_bus_master_gate_rejection(
        1, 0, NTASI_DART_T8110_DOMAIN_ERR_BUS_MASTER_ACTIVE,
        "Bluetooth bus master must be clear even when Wi-Fi is clear");
    expect_bus_master_gate_rejection(
        0, 0, NTASI_DART_T8110_DOMAIN_ERR_BUS_MASTER_ACTIVE,
        "both active endpoints rejected");
    expect_bus_master_gate_rejection(
        2, 1, NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT,
        "non-boolean Wi-Fi gate rejected");
    expect_bus_master_gate_rejection(
        1, -1, NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT,
        "non-boolean Bluetooth gate rejected");

    fixture_init(&fixture);
    io = fixture_io(&fixture);
    check(ntasi_dart_t8110_domain_install(
              &domain, &io, NULL, TEST_L1_PHYSICAL, 3u) ==
              NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT &&
              fixture.event_count == 0u && write_count(&fixture) == 0u,
          "missing shared-endpoint gate rejected without hardware access");
}

static void test_preflight_rejections_do_not_write(void)
{
    struct fixture fixture;

    fixture_init(&fixture);
    fixture.registers[register_index(NTASI_DART_T8110_PARAMS1_OFFSET)] =
        12u << NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_SHIFT;
    expect_preflight_failure(&fixture, TEST_L1_PHYSICAL,
                             NTASI_DART_T8110_DOMAIN_ERR_PARAMS,
                             "non-16KiB capability rejected");

    fixture_init(&fixture);
    fixture.registers[register_index(NTASI_DART_T8110_PARAMS4_OFFSET)] = 1u;
    expect_preflight_failure(&fixture, TEST_L1_PHYSICAL,
                             NTASI_DART_T8110_DOMAIN_ERR_PARAMS,
                             "missing SID1 rejected");

    fixture_init(&fixture);
    fixture.stream_enabled = 1;
    fixture.registers[register_index(NTASI_DART_T8110_PROTECT_OFFSET)] =
        NTASI_DART_T8110_PROTECT_TCR_TTBR;
    expect_preflight_failure(&fixture, TEST_L1_PHYSICAL,
                             NTASI_DART_T8110_DOMAIN_ERR_PROTECTED,
                             "protected TCR and TTBR rejected");
    check(fixture.stream_enabled != 0,
          "preflight failure preserves unknown stream state");

    fixture_init(&fixture);
    expect_preflight_failure(&fixture, TEST_L1_PHYSICAL + 1u,
                             NTASI_DART_T8110_DOMAIN_ERR_ALIGN,
                             "unaligned L1 rejected");

    fixture_init(&fixture);
    expect_preflight_failure(&fixture, UINT64_C(1) << 42,
                             NTASI_DART_T8110_DOMAIN_ERR_RANGE,
                             "unrepresentable L1 rejected");

    fixture_init(&fixture);
    fixture.registers[register_index(
        NTASI_DART_T8110_TLB_COMMAND_OFFSET)] =
        NTASI_DART_T8110_TLB_COMMAND_BUSY;
    expect_preflight_failure(&fixture, TEST_L1_PHYSICAL,
                             NTASI_DART_T8110_DOMAIN_ERR_BUSY,
                             "initial busy command rejected");
}

static void test_readback_mismatch_rolls_back(void)
{
    struct fixture fixture;
    struct ntasi_dart_t8110_domain domain;
    struct ntasi_dart_t8110_io io;

    fixture_init(&fixture);
    fixture.mismatch_offset = NTASI_DART_T8110_TTBR_SID1_OFFSET;
    fixture.mismatch_read_number = 3u;
    fixture.mismatch_value = TEST_TTBR_ENCODED ^ 4u;
    io = fixture_io(&fixture);
    check(ntasi_dart_t8110_domain_install(
              &domain, &io, &all_bus_masters_clear, TEST_L1_PHYSICAL, 3u) ==
              NTASI_DART_T8110_DOMAIN_ERR_READBACK,
          "TTBR readback mismatch reported");
    check(domain.installed == 0 && domain.rollback_attempted != 0 &&
              domain.rollback_succeeded != 0 &&
              domain.failure_status ==
                  NTASI_DART_T8110_DOMAIN_ERR_READBACK,
          "readback failure remains fail closed");
    check(fixture.stream_alias_read_attempts == 0u &&
              fixture.stream_enabled == 0,
          "readback failure leaves stream disabled without alias reads");
    check(write_count(&fixture) == 7u,
          "readback failure adds three rollback writes");
    check_write(&fixture, 4u, NTASI_DART_T8110_STREAM_DISABLE_OFFSET,
                NTASI_DART_T8110_STREAM_SID1_MASK,
                "rollback disables stream first");
    check_write(&fixture, 5u, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u,
                "rollback disables TCR second");
    check_write(&fixture, 6u, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u,
                "rollback clears TTBR third");
    check_rollback_tail(&fixture);
}

static void test_timeout_rolls_back_after_exact_bound(void)
{
    struct fixture fixture;
    struct ntasi_dart_t8110_domain domain;
    struct ntasi_dart_t8110_io io;
    fixture_init(&fixture);
    fixture.stream_enabled = 1;
    fixture.busy_forever = 1;
    io = fixture_io(&fixture);
    check(ntasi_dart_t8110_domain_install(
              &domain, &io, &all_bus_masters_clear, TEST_L1_PHYSICAL, 3u) ==
              NTASI_DART_T8110_DOMAIN_ERR_TIMEOUT,
          "bounded busy timeout reported");
    check(domain.poll_reads == 3u && domain.installed == 0 &&
              domain.rollback_attempted != 0 &&
              domain.rollback_succeeded != 0,
          "timeout polls exactly the caller bound and rolls back");
    check(write_count(&fixture) == 9u,
          "timeout performs install and rollback writes");
    check_write(&fixture, 5u, NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1,
                "timeout path still emits exact 0x101 flush");
    check_write(&fixture, 6u, NTASI_DART_T8110_STREAM_DISABLE_OFFSET,
                NTASI_DART_T8110_STREAM_SID1_MASK,
                "timeout rollback disables stream");
    check_write(&fixture, 7u, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u,
                "timeout rollback disables TCR");
    check_write(&fixture, 8u, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u,
                "timeout rollback clears TTBR");
    check_rollback_tail(&fixture);
    check(fixture.stream_alias_read_attempts == 0u &&
              fixture.stream_enabled == 0 &&
              fixture.registers[register_index(
                  NTASI_DART_T8110_TCR_SID1_OFFSET)] == 0u &&
              fixture.registers[register_index(
                  NTASI_DART_T8110_TTBR_SID1_OFFSET)] == 0u,
          "timeout leaves domain disabled");
}

static void test_inherited_domain_validation_is_read_only(void)
{
    struct fixture fixture;
    struct ntasi_dart_t8110_domain_snapshot snapshot;
    struct ntasi_dart_t8110_io io;

    fixture_init(&fixture);
    fixture.registers[register_index(NTASI_DART_T8110_TCR_SID1_OFFSET)] =
        NTASI_DART_T8110_TCR_TRANSLATE_ENABLE;
    fixture.registers[register_index(NTASI_DART_T8110_TTBR_SID1_OFFSET)] =
        TEST_TTBR_ENCODED;
    io = fixture_io(&fixture);
    io.write32 = NULL;
    io.barrier = NULL;
    check(ntasi_dart_t8110_domain_validate_inherited(
              &snapshot, &io, TEST_L1_PHYSICAL) ==
              NTASI_DART_T8110_DOMAIN_OK,
          "exact inherited domain accepted");
    check(snapshot.valid != 0 &&
              snapshot.tcr_sid1 ==
                  NTASI_DART_T8110_TCR_TRANSLATE_ENABLE &&
              snapshot.ttbr_sid1 == TEST_TTBR_ENCODED &&
              write_count(&fixture) == 0u,
          "inherited validation performs reads only");

    fixture_init(&fixture);
    fixture.registers[register_index(NTASI_DART_T8110_TCR_SID1_OFFSET)] =
        NTASI_DART_T8110_TCR_TRANSLATE_ENABLE;
    fixture.registers[register_index(NTASI_DART_T8110_TTBR_SID1_OFFSET)] =
        TEST_TTBR_ENCODED ^ 4u;
    io = fixture_io(&fixture);
    check(ntasi_dart_t8110_domain_validate_inherited(
              &snapshot, &io, TEST_L1_PHYSICAL) ==
              NTASI_DART_T8110_DOMAIN_ERR_READBACK &&
              write_count(&fixture) == 0u,
          "wrong inherited TTBR fails without writes");

    fixture_init(&fixture);
    fixture.registers[register_index(NTASI_DART_T8110_TCR_SID1_OFFSET)] = 0u;
    fixture.registers[register_index(NTASI_DART_T8110_TTBR_SID1_OFFSET)] =
        TEST_TTBR_ENCODED;
    io = fixture_io(&fixture);
    check(ntasi_dart_t8110_domain_validate_inherited(
              &snapshot, &io, TEST_L1_PHYSICAL) ==
              NTASI_DART_T8110_DOMAIN_ERR_READBACK,
          "disabled inherited translation rejected");
}

/*
 * dart,t6000 contract with Aura's handoff (windows_standalone_wifi.c and
 * upstream windows_pcie_t6000.py), written with the raw offsets they use so a
 * header drift is caught: TCR SID1 0x104 = BIT(7), TTBR0 SID1 0x210 =
 * BIT(31) | l1 >> 12, STREAM_COMMAND 0x20 idle. Failure modes covered: a
 * locked CONFIG dropping the handoff writes (TCR/TTBR read 0), a stale TTBR,
 * an in-flight invalidate, a non-16K DART, and an L1 past the 42-bit PA.
 */
static void t6000_registers(struct fixture *fixture, uint64_t l1)
{
    fixture_init(fixture);
    fixture->registers[0x000u / 4u] = 14u << 24;
    fixture->registers[0x104u / 4u] = 1u << 7;
    fixture->registers[0x210u / 4u] = (1u << 31) | (uint32_t)(l1 >> 12);
    fixture->registers[0x020u / 4u] = 0u;
}

static void test_t6000_inherited_domain(void)
{
    struct fixture fixture;
    struct ntasi_dart_t8110_domain_snapshot snapshot;
    struct ntasi_dart_t8110_io io;
    const uint64_t l1 = UINT64_C(0x3dbb70000); /* J314s replay: top + 0x10000 */

    t6000_registers(&fixture, l1);
    io = fixture_io(&fixture);
    io.write32 = NULL;
    io.barrier = NULL;
    check(ntasi_dart_t6000_domain_validate_inherited(&snapshot, &io, l1) ==
              NTASI_DART_T8110_DOMAIN_OK && snapshot.valid &&
              write_count(&fixture) == 0u,
          "t6000 handoff registers accepted read-only");

    t6000_registers(&fixture, l1);
    fixture.registers[0x104u / 4u] = 0u;
    fixture.registers[0x210u / 4u] = 0u;
    io = fixture_io(&fixture);
    check(ntasi_dart_t6000_domain_validate_inherited(&snapshot, &io, l1) ==
              NTASI_DART_T8110_DOMAIN_ERR_READBACK,
          "t6000 dropped handoff writes rejected");

    t6000_registers(&fixture, l1 + 0x4000u);
    io = fixture_io(&fixture);
    check(ntasi_dart_t6000_domain_validate_inherited(&snapshot, &io, l1) ==
              NTASI_DART_T8110_DOMAIN_ERR_READBACK,
          "t6000 stale TTBR rejected");

    t6000_registers(&fixture, l1);
    fixture.registers[0x020u / 4u] = 1u << 2;
    io = fixture_io(&fixture);
    check(ntasi_dart_t6000_domain_validate_inherited(&snapshot, &io, l1) ==
              NTASI_DART_T8110_DOMAIN_ERR_BUSY,
          "t6000 busy stream command rejected");

    t6000_registers(&fixture, l1);
    fixture.registers[0] = 12u << 24;
    io = fixture_io(&fixture);
    check(ntasi_dart_t6000_domain_validate_inherited(&snapshot, &io, l1) ==
              NTASI_DART_T8110_DOMAIN_ERR_PARAMS,
          "t6000 non-16K DART rejected");

    io = fixture_io(&fixture);
    check(ntasi_dart_t6000_domain_validate_inherited(
              &snapshot, &io, UINT64_C(1) << 42) ==
              NTASI_DART_T8110_DOMAIN_ERR_RANGE &&
              ntasi_dart_t6000_domain_validate_inherited(
                  &snapshot, &io, l1 + 0x1000u) ==
              NTASI_DART_T8110_DOMAIN_ERR_ALIGN,
          "t6000 L1 range and alignment rejected");
}

int main(void)
{
    test_success_ordering_and_snapshot();
    test_shared_bus_master_gate();
    test_preflight_rejections_do_not_write();
    test_readback_mismatch_rolls_back();
    test_timeout_rolls_back_after_exact_bound();
    test_inherited_domain_validation_is_read_only();
    test_t6000_inherited_domain();
    printf("apple-dart-t8110-domain: bounded programming passed\n");
    return 0;
}
