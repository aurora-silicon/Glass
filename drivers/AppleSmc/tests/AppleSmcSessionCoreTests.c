/* SPDX-License-Identifier: MIT */
#include "../AppleSmcSessionCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Fake ASC + SRAM backend for the SMC session core. The mailbox model is
 * the same one AppleRtkitRuntimeCoreTests uses; the SRAM model backs the
 * first 64 KiB of the aperture with a byte array so shared-memory traffic
 * can be checked byte-exactly.
 */

#define MESSAGE_CAPACITY 48u
#define SRAM_BASE UINT64_C(0x2A3E00000)
#define SRAM_SIZE UINT64_C(0x100000)
#define SRAM_MODEL_BYTES 0x10000u
#define SHMEM_ADDRESS (SRAM_BASE + UINT64_C(0x4000))

struct fake_smc {
    uint32_t cpu_control;
    struct ntasi_asc_message incoming[MESSAGE_CAPACITY];
    unsigned int incoming_count;
    unsigned int incoming_head;
    struct ntasi_asc_message outgoing[MESSAGE_CAPACITY];
    unsigned int outgoing_count;
    uint64_t pending_payload;
    uint8_t sram[SRAM_MODEL_BYTES];
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-smc-session: FAIL: %s\n", what);
        exit(1);
    }
}

static void enqueue(struct fake_smc *fake, uint8_t endpoint, uint64_t payload)
{
    check(fake->incoming_count < MESSAGE_CAPACITY, "incoming queue capacity");
    fake->incoming[fake->incoming_count++] = (struct ntasi_asc_message){
        .payload = payload,
        .endpoint = endpoint,
    };
}

static uint32_t fake_cpu_read32(void *opaque, uint32_t offset)
{
    struct fake_smc *fake = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "CPU read offset");
    return fake->cpu_control;
}

static void fake_cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fake_smc *fake = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "CPU-control write");
    fake->cpu_control = value;
}

static uint32_t fake_mailbox_read32(void *opaque, uint32_t offset)
{
    struct fake_smc *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_CONTROL)
        return 0;
    if (offset == NTASI_ASC_MBOX_I2A_CONTROL)
        return fake->incoming_head == fake->incoming_count
                   ? NTASI_ASC_MBOX_CONTROL_EMPTY
                   : 0;
    check(0, "32-bit MMIO offset");
    return 0;
}

static uint64_t fake_mailbox_read64(void *opaque, uint32_t offset)
{
    struct fake_smc *fake = opaque;
    struct ntasi_asc_message *message;

    check(fake->incoming_head < fake->incoming_count, "incoming message exists");
    message = &fake->incoming[fake->incoming_head];
    if (offset == NTASI_ASC_MBOX_I2A_RECV0)
        return message->payload;
    check(offset == NTASI_ASC_MBOX_I2A_RECV1, "receive endpoint offset");
    fake->incoming_head++;
    return message->endpoint;
}

static void fake_mailbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    struct fake_smc *fake = opaque;

    if (offset == NTASI_ASC_MBOX_A2I_SEND0) {
        fake->pending_payload = value;
        return;
    }
    check(offset == NTASI_ASC_MBOX_A2I_SEND1, "send endpoint offset");
    check(fake->outgoing_count < MESSAGE_CAPACITY, "outgoing queue capacity");
    fake->outgoing[fake->outgoing_count++] = (struct ntasi_asc_message){
        .payload = fake->pending_payload,
        .endpoint = (uint32_t)value,
    };
}

static void fake_barrier(void *opaque)
{
    (void)opaque;
}

static const struct ntasi_asc_ops g_asc_ops = {
    .cpu_read32 = fake_cpu_read32,
    .cpu_write32 = fake_cpu_write32,
    .mailbox_read32 = fake_mailbox_read32,
    .mailbox_read64 = fake_mailbox_read64,
    .mailbox_write64 = fake_mailbox_write64,
    .dma_read_barrier = fake_barrier,
    .dma_write_barrier = fake_barrier,
};

static size_t sram_index(uint64_t address, uint32_t offset)
{
    uint64_t linear = address + offset;

    check(linear >= SRAM_BASE, "SRAM access below aperture");
    check(linear - SRAM_BASE + 1 <= SRAM_MODEL_BYTES, "SRAM access in model");
    return (size_t)(linear - SRAM_BASE);
}

static void fake_shmem_write(void *opaque, uint64_t address, uint32_t offset,
                             const uint8_t *data, uint32_t length)
{
    struct fake_smc *fake = opaque;

    memcpy(&fake->sram[sram_index(address, offset)], data, length);
}

static void fake_shmem_read(void *opaque, uint64_t address, uint32_t offset,
                            uint8_t *out, uint32_t length)
{
    struct fake_smc *fake = opaque;

    memcpy(out, &fake->sram[sram_index(address, offset)], length);
}

static const struct ntasi_smc_shmem_ops g_shmem_ops = {
    .write = fake_shmem_write,
    .read = fake_shmem_read,
};

static uint64_t typed(uint8_t type)
{
    return ntasi_rtkit_with_mgmt_type(0, type);
}

static uint64_t hello_message(void)
{
    return typed(NTASI_RTKIT_MGMT_HELLO) | NTASI_RTKIT_MIN_VERSION |
           (uint64_t)NTASI_RTKIT_MAX_VERSION << 16;
}

static uint64_t epmap_message(uint8_t base, uint32_t bitmap, bool done)
{
    uint64_t message = typed(NTASI_RTKIT_MGMT_EPMAP) | bitmap |
                       (uint64_t)base << NTASI_RTKIT_EPMAP_BASE_SHIFT;

    if (done)
        message |= NTASI_RTKIT_EPMAP_DONE;
    return message;
}

/* Standard-endpoint buffer request with an IOP-provided SRAM address:
 * type 1, size in 4K pages at bits[51:44], address at bits[43:0]. */
static uint64_t buffer_request(uint64_t pages, uint64_t address)
{
    return typed(1) | (pages << 44) | address;
}

static void prepare_successful_boot(struct fake_smc *fake, uint64_t shmem)
{
    uint32_t base0 = UINT32_C(1) << NTASI_RTKIT_EP_MGMT |
                     UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG |
                     UINT32_C(1) << NTASI_RTKIT_EP_SYSLOG |
                     UINT32_C(1) << NTASI_RTKIT_EP_IOREPORT |
                     UINT32_C(1) << NTASI_RTKIT_EP_OSLOG |
                     UINT32_C(1) << 0x0a;

    enqueue(fake, NTASI_RTKIT_EP_MGMT, hello_message());
    /* Multi-message EPMAP: system endpoints in word 0, the SMC application
     * endpoint 0x20 as base 1 / bit 0. */
    enqueue(fake, NTASI_RTKIT_EP_MGMT, epmap_message(0, base0, false));
    enqueue(fake, NTASI_RTKIT_EP_MGMT, epmap_message(1, UINT32_C(1), true));
    /* IOP-provided SRAM buffer grants: accepted without replies. */
    enqueue(fake, NTASI_RTKIT_EP_CRASHLOG,
            buffer_request(2, SRAM_BASE + 0x8000));
    enqueue(fake, NTASI_RTKIT_EP_SYSLOG,
            buffer_request(1, SRAM_BASE + 0xA000));
    enqueue(fake, NTASI_RTKIT_EP_MGMT, typed(7) | 0x20u);
    /* First endpoint-0x20 message after INITIALIZE: the shmem address. */
    enqueue(fake, NTASI_SMC_ENDPOINT, shmem);
}

static void init_session(struct fake_smc *fake,
                         struct ntasi_asc_transport *asc,
                         struct ntasi_smc_session *session,
                         uint32_t poll_limit)
{
    memset(fake, 0, sizeof(*fake));
    check(ntasi_asc_init(asc, &g_asc_ops, fake, 8) == 0, "ASC init");
    check(ntasi_smc_session_init(session, asc, &g_shmem_ops, fake, poll_limit,
                                 SRAM_BASE, SRAM_SIZE) == 0,
          "session init");
}

/* @running: the everyday start, with the CPU started long before this driver. */
static void test_boot_and_commands(bool running)
{
    struct fake_smc fake;
    struct ntasi_asc_transport asc;
    struct ntasi_smc_session session;
    unsigned int boot_messages;
    uint32_t key;
    uint32_t value;
    uint64_t expected;

    init_session(&fake, &asc, &session, 32);
    if (running)
        fake.cpu_control = NTASI_ASC_CPU_CONTROL_START;
    prepare_successful_boot(&fake, SHMEM_ADDRESS);

    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_OK,
          "session boot succeeds");
    check(!session.adopted, "a HELLO is a new session");
    check(session.booted && session.shmem_valid, "boot captures shmem");
    check(session.shmem_address == SHMEM_ADDRESS, "shmem address recorded");
    check(session.smc_endpoint_present, "endpoint 0x20 seen in EPMAP");
    check(session.crashlog_granted &&
              session.crashlog_address == SRAM_BASE + 0x8000,
          "crashlog grant recorded");
    check((fake.cpu_control & NTASI_ASC_CPU_CONTROL_START) != 0,
          "CPU START bit set");

    /*
     * Exact outgoing sequence. No buffer-request replies may appear: the
     * IOP provided both buffers itself (m1n1 rtkit.c:371-379).
     * 0: IOP INIT, 1: HELLO_ACK, 2: EPMAP ack (base 0), 3: EPMAP ack
     * (base 1, DONE), 4..9: start debug? -- only advertised endpoints are
     * started: crashlog, syslog, ioreport, oslog, tracekit -- then AP
     * power-on, start 0x20, INITIALIZE.
     */
    boot_messages = fake.outgoing_count;
    check(boot_messages == 12, "boot emits exactly twelve messages");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[0].payload) == 6 &&
              (fake.outgoing[0].payload & 0xffffu) == 0x220u,
          "boot begins with IOP INIT");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[1].payload) ==
              NTASI_RTKIT_MGMT_HELLO_ACK,
          "HELLO acknowledged");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[2].payload) ==
              NTASI_RTKIT_MGMT_EPMAP &&
              (fake.outgoing[2].payload & NTASI_RTKIT_EPMAP_DONE) == 0,
          "first EPMAP ack is not final");
    check(ntasi_rtkit_mgmt_type(fake.outgoing[3].payload) ==
              NTASI_RTKIT_MGMT_EPMAP &&
              (fake.outgoing[3].payload & NTASI_RTKIT_EPMAP_DONE) != 0,
          "second EPMAP ack is final");
    {
        static const uint8_t started[] = {
            NTASI_RTKIT_EP_CRASHLOG, NTASI_RTKIT_EP_SYSLOG,
            NTASI_RTKIT_EP_IOREPORT, NTASI_RTKIT_EP_OSLOG, 0x0a,
        };
        unsigned int index;

        for (index = 0; index < sizeof(started); ++index) {
            const struct ntasi_asc_message *m = &fake.outgoing[4 + index];

            check(m->endpoint == NTASI_RTKIT_EP_MGMT &&
                      ntasi_rtkit_mgmt_type(m->payload) == 5 &&
                      ((m->payload >> 32) & 0xffu) == started[index],
                  "system endpoint start order");
        }
    }
    check(ntasi_rtkit_mgmt_type(fake.outgoing[9].payload) == 0x0b &&
              (fake.outgoing[9].payload & 0xffffu) == 0x20u,
          "AP powered on");
    check(fake.outgoing[10].endpoint == NTASI_RTKIT_EP_MGMT &&
              ntasi_rtkit_mgmt_type(fake.outgoing[10].payload) == 5 &&
              ((fake.outgoing[10].payload >> 32) & 0xffu) ==
                  NTASI_SMC_ENDPOINT,
          "SMC endpoint started");
    check(fake.outgoing[11].endpoint == NTASI_SMC_ENDPOINT &&
              fake.outgoing[11].payload == UINT64_C(0x17),
          "INITIALIZE sent with id 0");

    /* -- write_u32: gP19 pulse assert, exact wire literal ----------------- */
    key = ntasi_smc_key_encode("gP19");
    check(key == 0x67503139u, "gP19 encodes to 0x67503139");
    /* Command id is 1 (INITIALIZE consumed id 0). Result: code 0, id 1. */
    enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 1, 0, 0));
    check(ntasi_smc_session_write_u32(&session, key, 0x01000001u) ==
              NTASI_SMC_SESSION_OK,
          "write_u32 succeeds");
    expected = ntasi_smc_msg_set_id(ntasi_smc_build_write_key(key, 4), 1);
    check(fake.outgoing[boot_messages].endpoint == NTASI_SMC_ENDPOINT &&
              fake.outgoing[boot_messages].payload == expected,
          "write_u32 wire message literal");
    check(expected == UINT64_C(0x6750313900041011),
          "write_u32(gP19, CMD_OUTPUT|1) full literal");
    check(fake.sram[0x4000] == 0x01 && fake.sram[0x4001] == 0x00 &&
              fake.sram[0x4002] == 0x00 && fake.sram[0x4003] == 0x01,
          "value bytes little-endian in shared memory");

    /* -- inline read (#KEY), id 2 ----------------------------------------- */
    enqueue(&fake, NTASI_SMC_ENDPOINT,
            ntasi_smc_build_result(0, 2, 4, 0x00000397u));
    check(ntasi_smc_session_read_u32(&session, ntasi_smc_key_encode("#KEY"),
                                     &value) == NTASI_SMC_SESSION_OK,
          "read_u32 succeeds");
    check(value == 0x397u, "inline read value little-endian");
    check(fake.outgoing[boot_messages + 1].payload ==
              ntasi_smc_msg_set_id(
                  ntasi_smc_build_read_key(ntasi_smc_key_encode("#KEY"), 4),
                  2),
          "read wire message literal");

    /* -- large read via shared memory, id 3 ------------------------------- */
    {
        static const uint8_t big[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0x12, 0x34};
        uint8_t out[6];

        memcpy(&fake.sram[0x4000], big, sizeof(big));
        enqueue(&fake, NTASI_SMC_ENDPOINT,
                ntasi_smc_build_result(0, 3, 6, 0));
        check(ntasi_smc_session_read(&session,
                                     ntasi_smc_key_encode("REV "), 6,
                                     out) == NTASI_SMC_SESSION_OK,
              "6-byte read succeeds");
        check(memcmp(out, big, sizeof(big)) == 0,
              "large read comes from shared memory");
    }

    /* -- get_key_by_index: result VALUE is byte-swapped, id 4 -------------- */
    enqueue(&fake, NTASI_SMC_ENDPOINT,
            ntasi_smc_build_result(0, 4, 0, 0x59454B23u));
    check(ntasi_smc_session_get_key_by_index(&session, 0, &value) ==
              NTASI_SMC_SESSION_OK,
          "get_key_by_index succeeds");
    check(value == ntasi_smc_key_encode("#KEY"),
          "key-by-index byte swap matches macsmc.c swab32");

    /* -- get_key_info: six bytes from shared memory, id 5 ------------------ */
    {
        struct ntasi_smc_key_info info;
        static const uint8_t raw[6] = {4, 'u', 'i', '3', '2', 0x80};

        memcpy(&fake.sram[0x4000], raw, sizeof(raw));
        enqueue(&fake, NTASI_SMC_ENDPOINT,
                ntasi_smc_build_result(0, 5, 6, 0));
        check(ntasi_smc_session_get_key_info(
                  &session, ntasi_smc_key_encode("#KEY"), &info) ==
                  NTASI_SMC_SESSION_OK,
              "get_key_info succeeds");
        check(info.size == 4 && info.flags == 0x80 &&
                  info.type_code == ntasi_smc_key_encode("ui32"),
              "key info parse");
    }

    /* -- a notification interleaved with a command ------------------------- */
    enqueue(&fake, NTASI_SMC_ENDPOINT,
            ntasi_smc_build_result(NTASI_SMC_NOTIFICATION, 0, 0, 0x7100u));
    enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 6, 0, 0));
    check(ntasi_smc_session_write_u32(&session, key, 0x01000000u) ==
              NTASI_SMC_SESSION_OK,
          "command completes across an interleaved notification");
    check(session.notification_count == 1 &&
              session.last_notification == 0x7100u,
          "notification counted and recorded");

    /* -- nonzero SMC result code ------------------------------------------ */
    enqueue(&fake, NTASI_SMC_ENDPOINT,
            ntasi_smc_build_result(0x84, 7, 0, 0));
    check(ntasi_smc_session_write_u32(&session, key, 0x01000000u) ==
              NTASI_SMC_SESSION_ERR_COMMAND,
          "nonzero result code fails the command");
    check(session.last_result_code == 0x84, "result code preserved");

    /* -- write_small: fan mode (ui8) and target (flt) shapes, ids 8/9 ----- */
    {
        static const uint8_t mode_forced = 0x01;
        /* 2000.0f RPM as IEEE-754 little-endian: 0x44FA0000. */
        static const uint8_t rpm_bytes[4] = {0x00, 0x00, 0xFA, 0x44};
        uint32_t md_key = ntasi_smc_key_encode("F0Md");
        uint32_t tg_key = ntasi_smc_key_encode("F0Tg");
        size_t before = fake.outgoing_count;

        enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 8, 0, 0));
        check(ntasi_smc_session_write_small(&session, md_key, &mode_forced,
                                            1) == NTASI_SMC_SESSION_OK,
              "write_small(F0Md, 1 byte) succeeds");
        check(fake.outgoing[before].endpoint == NTASI_SMC_ENDPOINT &&
                  fake.outgoing[before].payload ==
                      ntasi_smc_msg_set_id(
                          ntasi_smc_build_write_key(md_key, 1), 8),
              "write_small 1-byte wire message carries size 1");
        check(fake.sram[0x4000] == 0x01,
              "mode byte lands at shared-memory offset 0");

        enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 9, 0, 0));
        check(ntasi_smc_session_write_small(&session, tg_key, rpm_bytes, 4) ==
                  NTASI_SMC_SESSION_OK,
              "write_small(F0Tg, 4 bytes) succeeds");
        check(fake.outgoing[before + 1].payload ==
                  ntasi_smc_msg_set_id(
                      ntasi_smc_build_write_key(tg_key, 4), 9),
              "write_small 4-byte wire message carries size 4");
        check(fake.sram[0x4000] == 0x00 && fake.sram[0x4001] == 0x00 &&
                  fake.sram[0x4002] == 0xFA && fake.sram[0x4003] == 0x44,
              "float32 target bytes little-endian in shared memory");

        /* CHLS-shaped 2-byte (u16) write: the battery charge-limit path
         * writes 0x100 | percent little-endian; 0x0150 = force-discharge | 80,
         * id 10. */
        {
            static const uint8_t chls_bytes[2] = {0x50, 0x01};
            uint32_t chls_key = ntasi_smc_key_encode("CHLS");

            enqueue(&fake, NTASI_SMC_ENDPOINT,
                    ntasi_smc_build_result(0, 10, 0, 0));
            check(ntasi_smc_session_write_small(&session, chls_key, chls_bytes,
                                                2) == NTASI_SMC_SESSION_OK,
                  "write_small(CHLS, 2 bytes) succeeds");
            check(fake.outgoing[before + 2].payload ==
                      ntasi_smc_msg_set_id(
                          ntasi_smc_build_write_key(chls_key, 2), 10),
                  "write_small 2-byte wire message carries size 2");
            check(fake.sram[0x4000] == 0x50 && fake.sram[0x4001] == 0x01,
                  "u16 charge-limit bytes little-endian in shared memory");
        }

        check(ntasi_smc_session_write_small(&session, tg_key, rpm_bytes, 0) ==
                  NTASI_SMC_SESSION_ERR_ARGUMENT,
              "write_small refuses size 0");
        check(ntasi_smc_session_write_small(&session, tg_key, rpm_bytes, 5) ==
                  NTASI_SMC_SESSION_ERR_ARGUMENT,
              "write_small refuses size > 4");
    }

    /* -- the power mode record, ids 11/12/13 ------------------------------ */
    {
        const uint32_t mode_key = ntasi_smc_key_encode("zETM");
        uint8_t expected[121];
        size_t before = fake.outgoing_count;

        memset(expected, 0, sizeof(expected));
        expected[0] = 0x1d;
        expected[1] = 1;
        expected[2] = 7;
        expected[78] = 0x80;
        expected[79] = 0x3f;
        expected[120] = 0xee; /* not ours */
        memset(&fake.sram[0x4000], 0xee, sizeof(expected));
        enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 11, 0, 0));
        check(ntasi_smc_session_write_power_mode(&session, 7, true) ==
                  NTASI_SMC_SESSION_OK,
              "power mode: Low Power accepted");
        check(fake.outgoing[before].payload ==
                  ntasi_smc_msg_set_id(
                      ntasi_smc_build_write_key(mode_key, 120), 11),
              "power mode: one write of 120 bytes to zETM");
        check(memcmp(&fake.sram[0x4000], expected, sizeof(expected)) == 0,
              "power mode: Low Power is 1.0 at byte 76, nothing else set");

        expected[2] = 8;
        expected[78] = expected[79] = 0;
        enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 12, 0, 0));
        check(ntasi_smc_session_write_power_mode(&session, 8, false) ==
                      NTASI_SMC_SESSION_OK &&
                  memcmp(&fake.sram[0x4000], expected, sizeof(expected)) == 0,
              "power mode: Automatic has both floats at zero");

        enqueue(&fake, NTASI_SMC_ENDPOINT,
                ntasi_smc_build_result(0x84, 13, 0, 0));
        check(ntasi_smc_session_write_power_mode(&session, 9, true) ==
                  NTASI_SMC_SESSION_ERR_COMMAND,
              "power mode: a refusal is reported");
    }
}

static void test_fail_closed_paths(void)
{
    struct fake_smc fake;
    struct ntasi_asc_transport asc;
    struct ntasi_smc_session session;
    uint32_t value;

    /* Shmem address outside the SRAM aperture: boot must fail. */
    init_session(&fake, &asc, &session, 32);
    prepare_successful_boot(&fake, UINT64_C(0x800000000));
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_ERR_BUFFER,
          "out-of-window shmem address rejected");
    check(!session.booted && !session.shmem_valid,
          "rejected shmem leaves session unbooted");
    check(ntasi_smc_session_write_u32(&session, 1, 1) ==
                  NTASI_SMC_SESSION_ERR_NOT_BOOTED &&
              ntasi_smc_session_write_power_mode(&session, 1, true) ==
                  NTASI_SMC_SESSION_ERR_NOT_BOOTED,
          "write refused without boot");

    /* Zero-address buffer request: the IOP must provide SRAM buffers
     * (m1n1 rtkit.c:372-375; macsmc.c:312-315). */
    init_session(&fake, &asc, &session, 32);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello_message());
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            epmap_message(0, UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG, false));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, epmap_message(1, UINT32_C(1), true));
    enqueue(&fake, NTASI_RTKIT_EP_CRASHLOG, buffer_request(2, 0));
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_ERR_BUFFER,
          "zero-address buffer request rejected");

    /* Out-of-window buffer request. */
    init_session(&fake, &asc, &session, 32);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello_message());
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            epmap_message(0, UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG, false));
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, epmap_message(1, UINT32_C(1), true));
    enqueue(&fake, NTASI_RTKIT_EP_CRASHLOG,
            buffer_request(2, SRAM_BASE + SRAM_SIZE - 0x1000));
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_ERR_BUFFER,
          "buffer overrunning the aperture rejected");

    /* EPMAP without endpoint 0x20: nothing to talk to; fail closed. */
    init_session(&fake, &asc, &session, 32);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT, hello_message());
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            epmap_message(0, UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG, true));
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_ERR_PROTOCOL,
          "EPMAP without endpoint 0x20 rejected");

    /* Version window that does not overlap [11, 12]. */
    init_session(&fake, &asc, &session, 32);
    enqueue(&fake, NTASI_RTKIT_EP_MGMT,
            typed(NTASI_RTKIT_MGMT_HELLO) | UINT64_C(20) |
                (UINT64_C(21) << 16));
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_ERR_VERSION,
          "non-overlapping RTKit version rejected");

    /* Silent coprocessor: bounded timeout, not a hang. */
    init_session(&fake, &asc, &session, 4);
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_ERR_TIMEOUT,
          "missing HELLO times out");

    /* Crashlog re-grant marks the session crashed and poisons commands. */
    init_session(&fake, &asc, &session, 32);
    prepare_successful_boot(&fake, SHMEM_ADDRESS);
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_OK,
          "crash test boot");
    enqueue(&fake, NTASI_RTKIT_EP_CRASHLOG,
            buffer_request(2, SRAM_BASE + 0x8000));
    check(ntasi_smc_session_service(&session) ==
              NTASI_SMC_SESSION_ERR_CRASHED,
          "crashlog re-grant reports a crash");
    check(session.crashed, "session marked crashed");
    check(ntasi_smc_session_read_u32(&session,
                                     ntasi_smc_key_encode("#KEY"),
                                     &value) ==
              NTASI_SMC_SESSION_ERR_CRASHED,
          "commands refused after a crash");

    /* A completion for an id that was never issued is a protocol error. */
    init_session(&fake, &asc, &session, 32);
    prepare_successful_boot(&fake, SHMEM_ADDRESS);
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_OK,
          "stray-id test boot");
    enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 9, 0, 0));
    check(ntasi_smc_session_service(&session) ==
              NTASI_SMC_SESSION_ERR_PROTOCOL,
          "completion for an unissued id rejected");

    /* Command timeout: no reply ever arrives; late reply for that id is
     * accepted once, while a duplicate or unissued id remains a protocol error. */
    init_session(&fake, &asc, &session, 8);
    prepare_successful_boot(&fake, SHMEM_ADDRESS);
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_OK,
          "timeout test boot");
    check(!ntasi_smc_session_answer_owed(&session),
          "no answer owed immediately after boot");
    check(ntasi_smc_session_write_u32(&session, 1, 1) ==
              NTASI_SMC_SESSION_ERR_TIMEOUT,
          "unanswered command times out");
    check(ntasi_smc_session_answer_owed(&session),
          "timed-out id recorded in timed_out_ids");
    /* Stray unissued id (9) must still fail with ERR_PROTOCOL. */
    enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 9, 0, 0));
    check(ntasi_smc_session_service(&session) ==
              NTASI_SMC_SESSION_ERR_PROTOCOL,
          "unissued id still rejected while another id is timed out");
    /* Late reply for the timed-out id (1) is tolerated once and clears bit. */
    enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 1, 0, 0));
    check(ntasi_smc_session_service(&session) == NTASI_SMC_SESSION_OK,
          "late reply for timed-out id accepted");
    check(!ntasi_smc_session_answer_owed(&session),
          "late reply clears timed_out_ids");
    /* A second reply for id 1 is no longer owed and must be rejected. */
    enqueue(&fake, NTASI_SMC_ENDPOINT, ntasi_smc_build_result(0, 1, 0, 0));
    check(ntasi_smc_session_service(&session) ==
              NTASI_SMC_SESSION_ERR_PROTOCOL,
          "duplicate late reply rejected");

    /* OSLOG_LOG (type 2) on NTASI_RTKIT_EP_OSLOG must be echoed verbatim so
     * firmware does not stall AP power transitions; other OSLOG chatter is
     * tolerated silently without echo. */
    {
        uint64_t oslog_msg = (UINT64_C(2) << 56) | UINT64_C(0x123456);
        uint64_t oslog_other = (UINT64_C(3) << 56) | UINT64_C(0x78);
        unsigned int out_before = fake.outgoing_count;

        enqueue(&fake, NTASI_RTKIT_EP_OSLOG, oslog_msg);
        check(ntasi_smc_session_service(&session) == NTASI_SMC_SESSION_OK,
              "OSLOG_LOG handled");
        check(fake.outgoing_count == out_before + 1u &&
                  fake.outgoing[out_before].endpoint == NTASI_RTKIT_EP_OSLOG &&
                  fake.outgoing[out_before].payload == oslog_msg,
              "OSLOG_LOG echoed verbatim on NTASI_RTKIT_EP_OSLOG");

        enqueue(&fake, NTASI_RTKIT_EP_OSLOG, oslog_other);
        check(ntasi_smc_session_service(&session) == NTASI_SMC_SESSION_OK,
              "non-log OSLOG message tolerated");
        check(fake.outgoing_count == out_before + 1u,
              "non-log OSLOG message emits no echo");
    }

    /* Argument validation. */
    init_session(&fake, &asc, &session, 8);
    check(ntasi_smc_session_read(&session, 1, 0, (uint8_t *)&value) ==
              NTASI_SMC_SESSION_ERR_ARGUMENT,
          "zero-length read rejected");
    check(ntasi_smc_session_init(&session, &asc, &g_shmem_ops, &fake, 8,
                                 SRAM_BASE, 0x800) ==
              NTASI_SMC_SESSION_ERR_ARGUMENT,
          "aperture smaller than the shmem window rejected");
}

/* -- the firmware's log: the SMC's request to cool down (H1..H6) ------------ */

#define LOG_BUFFER (SRAM_BASE + 0xA000) /* prepare_successful_boot() grants one page here */
#define LOG_TEXT 0x80u
#define LOG_ENTRY (NTASI_SMC_SYSLOG_HEADER_SIZE + LOG_TEXT)

static uint64_t syslog_init(uint32_t entries, uint32_t text_size)
{
    return typed(8) | (uint64_t)text_size << 24 | entries;
}

static void put_line(struct fake_smc *fake, uint32_t index, const char *where, const char *text)
{
    uint8_t *entry = &fake->sram[0xA000 + index * LOG_ENTRY];

    memset(entry, 0, LOG_ENTRY);
    memcpy(entry + 8, where, strlen(where));
    memcpy(entry + NTASI_SMC_SYSLOG_HEADER_SIZE, text, strlen(text));
}

/* One log message: serviced, and always acknowledged with its own words (H5). */
static bool log_asks(struct fake_smc *fake, struct ntasi_smc_session *session, uint32_t index)
{
    fake->incoming_count = 0;
    fake->incoming_head = 0;
    fake->outgoing_count = 0;
    enqueue(fake, NTASI_RTKIT_EP_SYSLOG, typed(5) | index);
    check(ntasi_smc_session_service(session) == NTASI_SMC_SESSION_OK, "log line serviced");
    check(fake->outgoing_count == 1 && fake->outgoing[0].endpoint == NTASI_RTKIT_EP_SYSLOG &&
              fake->outgoing[0].payload == (typed(5) | index),
          "H5 log line acknowledged");
    return ntasi_smc_session_take_cooldown_request(session);
}

static void log_init(struct fake_smc *fake, struct ntasi_smc_session *session, uint32_t entries,
                     uint32_t text_size)
{
    fake->incoming_count = 0;
    fake->incoming_head = 0;
    enqueue(fake, NTASI_RTKIT_EP_SYSLOG, syslog_init(entries, text_size));
    check(ntasi_smc_session_service(session) == NTASI_SMC_SESSION_OK, "log INIT accepted");
}

static void test_cooldown_request(void)
{
    static const char asks[] = "SMC Thermal pressure initiated Sleep";
    struct fake_smc fake;
    struct ntasi_asc_transport asc;
    struct ntasi_smc_session session;
    uint32_t index;

    check(!ntasi_smc_session_take_cooldown_request(NULL), "no session, no request");

    init_session(&fake, &asc, &session, 32);
    prepare_successful_boot(&fake, SHMEM_ADDRESS);
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_OK, "boot for the log");
    check(session.syslog_address == LOG_BUFFER && session.syslog_size == 0x1000u,
          "log buffer kept");
    put_line(&fake, 0, "ermalPressureCC.cpp:102", asks);

    /* H1: no INIT yet, so the size of an entry is not known */
    check(!log_asks(&fake, &session, 0), "H1 no INIT");

    log_init(&fake, &session, 8, LOG_TEXT);
    check(log_asks(&fake, &session, 0), "the thermal line asks");
    check(!ntasi_smc_session_take_cooldown_request(&session), "taken once");
    put_line(&fake, 7, "systemctl.cpp:128", "systemctl: sleep OS (1)");
    check(log_asks(&fake, &session, 7), "the sleep line asks, in the last entry");

    /* other lines, and the words in the header only */
    put_line(&fake, 1, "power.cpp:42", "charger connected");
    check(!log_asks(&fake, &session, 1), "another line does not ask");
    put_line(&fake, 1, "systemctl.cpp:128", "systemctl: sleep OS (0)");
    check(!log_asks(&fake, &session, 1), "another sleep line does not ask");
    put_line(&fake, 1, "x", "");
    check(!log_asks(&fake, &session, 1), "an empty line does not ask");
    put_line(&fake, 1, "x", "Thermal pressure initiated Slee");
    check(!log_asks(&fake, &session, 1), "a cut line does not ask");

    /* H2: an index the INIT or the buffer does not have */
    check(!log_asks(&fake, &session, 8), "H2 past the entries");
    log_init(&fake, &session, 0xff, LOG_TEXT);
    for (index = 0x1000u / LOG_ENTRY; index <= 0xffu; index++)
        check(!log_asks(&fake, &session, index), "H2 past the buffer");
    check(log_asks(&fake, &session, 0), "H2 the first entry still asks");

    /* H3: no end, neither inside what is read nor inside a shorter entry */
    memset(&fake.sram[0xA000], 'a', LOG_ENTRY * 2u);
    check(!log_asks(&fake, &session, 0), "H3 a text without an end");
    memcpy(&fake.sram[0xA000 + NTASI_SMC_SYSLOG_HEADER_SIZE + NTASI_SMC_SYSLOG_TEXT_MAX -
                      (sizeof(asks) - 1u)],
           asks, sizeof(asks) - 1u);
    check(log_asks(&fake, &session, 0), "H3 the words at the very end of what is read");
    put_line(&fake, 0, "x", "Thermal pressure initiated Sleep");
    log_init(&fake, &session, 8, 31); /* one letter short */
    check(!log_asks(&fake, &session, 0), "H3 never read past a short text");
    log_init(&fake, &session, 8, 32);
    check(log_asks(&fake, &session, 0), "H3 a text that fills its entry");

    /* H4: sizes of zero switch the reading off */
    log_init(&fake, &session, 0, LOG_TEXT);
    check(!log_asks(&fake, &session, 0), "H4 no entries");
    log_init(&fake, &session, 8, 0);
    check(!log_asks(&fake, &session, 0), "H4 no text");

    /* H6: two requests before anyone looks are one */
    log_init(&fake, &session, 8, LOG_TEXT);
    fake.incoming_count = 0;
    fake.incoming_head = 0;
    enqueue(&fake, NTASI_RTKIT_EP_SYSLOG, typed(5));
    enqueue(&fake, NTASI_RTKIT_EP_SYSLOG, typed(5));
    check(ntasi_smc_session_service(&session) == NTASI_SMC_SESSION_OK &&
              ntasi_smc_session_service(&session) == NTASI_SMC_SESSION_OK,
          "H6 two lines serviced");
    check(ntasi_smc_session_take_cooldown_request(&session) &&
              !ntasi_smc_session_take_cooldown_request(&session),
          "H6 two lines, one request");

    /* a request that arrives while a command waits for its answer */
    fake.incoming_count = 0;
    fake.incoming_head = 0;
    enqueue(&fake, NTASI_RTKIT_EP_SYSLOG, typed(5));
    enqueue(&fake, NTASI_SMC_ENDPOINT,
            ntasi_smc_build_result(0, (uint8_t)session.msgid, 4, 1u));
    check(ntasi_smc_session_read_u32(&session, ntasi_smc_key_encode("#KEY"), &index) ==
              NTASI_SMC_SESSION_OK,
          "key read with a log line before its answer");
    check(ntasi_smc_session_take_cooldown_request(&session), "the key read brought the request");

    /* H1, H4: a new boot forgets the old log and an untaken request */
    session.cooldown_requested = true;
    fake.incoming_count = 0;
    fake.incoming_head = 0;
    fake.outgoing_count = 0;
    prepare_successful_boot(&fake, SHMEM_ADDRESS);
    check(ntasi_smc_session_boot(&session) == NTASI_SMC_SESSION_OK, "second boot");
    check(!ntasi_smc_session_take_cooldown_request(&session) && session.syslog_entries == 0,
          "a boot starts without a request");
    check(!log_asks(&fake, &session, 0), "H1 no INIT since the boot");
}

int main(void)
{
    test_boot_and_commands(false);
    test_boot_and_commands(true);
    test_fail_closed_paths();
    test_cooldown_request();
    printf("AppleSmcSessionCore: boot/SRAM/command contract passed\n");
    return 0;
}
