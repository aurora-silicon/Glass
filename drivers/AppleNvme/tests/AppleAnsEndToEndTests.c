/* SPDX-License-Identifier: MIT */
#include "../AppleNvmeBlockCore.h"
#include "../AppleNvmeControllerCore.h"
#include "../AppleNvmeSleepCore.h"
#include "../../AppleDart/AppleSartRuntimeCore.h"
#include "../../AppleRtkit/AppleAscCore.h"
#include "../../AppleRtkit/AppleRtkitRuntimeCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ANS_MMIO_SIZE UINT32_C(0x2a000)
#define ANS_MMIO_WORDS (ANS_MMIO_SIZE / sizeof(uint32_t))
#define SART_MMIO_WORDS 64u
#define MESSAGE_CAPACITY 128u
#define DISK_BLOCK_SIZE 4096u
#define DISK_BLOCKS 16u
#define SHARED_BUFFER_COUNT 4u
#define SHARED_BUFFER_SIZE 4096u
#define INHERITED_SART_ENTRY_COUNT 8u
#define ADMIN_COMMAND_BYTES (16u * NTASI_ANS_SQE_SIZE)
#define IO_COMMAND_BYTES (NTASI_ANS_QUEUE_SLOTS * 128u)

#define ADMIN_COMMAND_DMA UINT64_C(0x100000)
#define ADMIN_COMPLETION_DMA UINT64_C(0x104000)
#define ADMIN_TCB_DMA UINT64_C(0x108000)
#define IO_COMMAND_DMA UINT64_C(0x10c000)
#define IO_COMPLETION_DMA UINT64_C(0x110000)
#define IO_TCB_DMA UINT64_C(0x114000)
#define BLOCK_DMA UINT64_C(0x200000)
#define SHARED_DMA_BASE UINT64_C(0x400000)
#define FIRMWARE_DMA UINT64_C(0x900000)

struct fixture {
    const char *name;
    const struct ntasi_ans_hw *ans_hw;
    const struct ntasi_asc_hw *asc_hw;
    const struct ntasi_sart_params *sart_params;

    uint32_t ans_mmio[ANS_MMIO_WORDS];
    uint32_t sart_mmio[SART_MMIO_WORDS];
    uint16_t sart_deaf; /* slots that take no write (R17) */
    uint32_t cpu_control;
    uint64_t pending_payload;
    struct ntasi_asc_message incoming[MESSAGE_CAPACITY];
    size_t incoming_head;
    size_t incoming_count;

    struct ntasi_asc_transport asc;
    struct ntasi_rtkit_runtime rtkit;
    struct ntasi_sart_runtime sart;
    struct ntasi_ans_controller controller;
    struct ntasi_ans_block_device block;

    uint8_t admin_commands[ADMIN_COMMAND_BYTES];
    struct ntasi_ans_cqe admin_completions[NTASI_ANS_QUEUE_SLOTS];
    struct ntasi_ans_tcb admin_tcbs[NTASI_ANS_QUEUE_SLOTS];
    uint8_t io_commands[IO_COMMAND_BYTES];
    struct ntasi_ans_cqe io_completions[NTASI_ANS_QUEUE_SLOTS];
    struct ntasi_ans_tcb io_tcbs[NTASI_ANS_QUEUE_SLOTS];
    uint8_t block_dma[DISK_BLOCK_SIZE];
    uint8_t shared[SHARED_BUFFER_COUNT][SHARED_BUFFER_SIZE];
    uint8_t disk[DISK_BLOCKS][DISK_BLOCK_SIZE];

    unsigned int allocations;
    unsigned int releases;
    unsigned int flushes;
    unsigned int reads;
    unsigned int writes;
    unsigned int controller_services;
    unsigned int tcb_invalidations;
    unsigned int boots;
    unsigned int sleeps;
    int deferred_error;

    /* The SoC sleep (AppleNvmeSleepCore.h). */
    struct ntasi_ans_sleep sleep;
    uint32_t shn_delay;        /* CSTS reads before SHN = 3 completes */
    bool shn_stuck;            /* SHN = 3 never completes (P4) */
    bool cfs_on_shn;           /* SHN = 3 raises CFS (P3) */
    bool mailbox_stuck;        /* I2A never reads empty to the park (P8) */
    bool firmware_sart_at_run; /* the run bit needs the firmware's SART entries (R3) */
    uint32_t sart_before[SART_MMIO_WORDS]; /* as the sleep found it (R3, R6) */
    bool receive_off;          /* the mailbox's receive enable went with the power (R16) */
    bool warm;                 /* the firmware goes on with its old session at the run bit (R10) */
    bool warm_mute;            /* it says HELLO and never reports on (R14) */
    bool warm_chatty;          /* log messages arrive in the middle of the restart (R13, R15) */
    unsigned int warm_maps;    /* right answers to the two parts of its endpoint map (R10, R11) */
    unsigned int oslog_owed;   /* OSLog counters not echoed yet (R13) */
    unsigned int handshakes_down; /* RTKit shutdown handshakes asked for (R12) */
    uint64_t now;              /* the restart's clock, one microsecond per look */
    bool message_at_shst;      /* a syslog message arrives as SHST completes (P8) */
    bool cpu_stops_on_shn;     /* the firmware halts during the shutdown (P7) */
    unsigned int run_sets;
    unsigned int cc_writes;
    unsigned int sleep_services;
};

static struct fixture g_fixture;

static void check(bool condition, const char *what)
{
    if (!condition) {
        printf("apple-ans-e2e: FAIL: %s\n", what);
        exit(1);
    }
}

static uint64_t typed(uint8_t type)
{
    return ntasi_rtkit_with_mgmt_type(0, type);
}

static uint64_t power(uint8_t type, enum ntasi_rtkit_power_state state)
{
    return typed(type) | (uint64_t)state;
}

static void enqueue(struct fixture *fixture, uint8_t endpoint,
                    uint64_t payload)
{
    check(fixture->incoming_count < MESSAGE_CAPACITY,
          "RTKit incoming queue capacity");
    fixture->incoming[fixture->incoming_count++] =
        (struct ntasi_asc_message){.payload = payload, .endpoint = endpoint};
}

static uint32_t asc_cpu_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    /* CPU_STATUS follows CPU_CONTROL: the request, then the answer. */
    if (offset == NTASI_ASC_CPU_STATUS)
        return (fixture->cpu_control & NTASI_ASC_CPU_CONTROL_START) != 0
                   ? NTASI_ASC_CPU_STATUS_RUNNING
                   : NTASI_ASC_CPU_STATUS_STOPPED;
    check(offset == NTASI_ASC_CPU_CONTROL, "ASC CPU read offset");
    return fixture->cpu_control;
}

static void asc_cpu_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = opaque;

    check(offset == NTASI_ASC_CPU_CONTROL, "ASC CPU write offset");
    if ((value & NTASI_ASC_CPU_CONTROL_START) != 0 &&
        (fixture->cpu_control & NTASI_ASC_CPU_CONTROL_START) == 0) {
        fixture->run_sets++;
        if (fixture->firmware_sart_at_run)
            check(memcmp(fixture->sart_mmio, fixture->sart_before,
                         sizeof(fixture->sart_mmio)) == 0,
                  "R3, R6: every SART entry is back before the run bit");
        if (fixture->warm) {
            check(!fixture->receive_off, "R16: the mailbox takes messages before the run bit");
            fixture->ans_mmio[NTASI_ANS_REG_BOOT_STATUS / 4u] =
                NTASI_ANS_BOOT_STATUS_OK;
            enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                    typed(NTASI_RTKIT_MGMT_HELLO) | NTASI_RTKIT_MIN_VERSION |
                        (uint64_t)NTASI_RTKIT_MAX_VERSION << 16);
            fixture->boots++;
        }
    }
    fixture->cpu_control = value;
}

static uint32_t asc_mailbox_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    if (offset == fixture->asc_hw->a2i_control)
        return 0;
    if (offset == fixture->asc_hw->i2a_control)
        return fixture->incoming_head == fixture->incoming_count
                   ? NTASI_ASC_MBOX_CONTROL_EMPTY
                   : 0;
    check(false, "ASC mailbox control offset matches selected generation");
    return 0;
}

static uint64_t asc_mailbox_read64(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;
    struct ntasi_asc_message *message;

    check(fixture->incoming_head < fixture->incoming_count,
          "ASC receive has queued message");
    message = &fixture->incoming[fixture->incoming_head];
    if (offset == fixture->asc_hw->i2a_recv0)
        return message->payload;
    check(offset == fixture->asc_hw->i2a_recv1,
          "ASC receive endpoint offset matches selected generation");
    fixture->incoming_head++;
    return message->endpoint;
}

/* The map of the session from before the sleep, in its two parts (Linux: 0x51d, then 0x3). */
#define WARM_MAP_SYSTEM UINT32_C(0x51d)
#define WARM_MAP_APPLICATION UINT32_C(0x3)
#define OSLOG_COUNTER (UINT64_C(2) << 56)

static void queue_boot_messages(struct fixture *fixture)
{
    if (fixture->warm) {
        if (fixture->warm_chatty)
            enqueue(fixture, NTASI_RTKIT_EP_SYSLOG, typed(5));
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                typed(NTASI_RTKIT_MGMT_EPMAP) | WARM_MAP_SYSTEM);
        if (fixture->warm_chatty)
            enqueue(fixture, NTASI_RTKIT_EP_SYSLOG, typed(5));
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                typed(NTASI_RTKIT_MGMT_EPMAP) | NTASI_RTKIT_EPMAP_DONE |
                    UINT64_C(1) << NTASI_RTKIT_EPMAP_BASE_SHIFT |
                    WARM_MAP_APPLICATION);
        return;
    }
    uint32_t endpoints = UINT32_C(1) << NTASI_RTKIT_EP_MGMT |
                         UINT32_C(1) << NTASI_RTKIT_EP_CRASHLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_SYSLOG |
                         UINT32_C(1) << NTASI_RTKIT_EP_DEBUG |
                         UINT32_C(1) << NTASI_RTKIT_EP_IOREPORT |
                         UINT32_C(1) << NTASI_RTKIT_EP_OSLOG |
                         UINT32_C(1) << 0x0a;

    enqueue(fixture, NTASI_RTKIT_EP_MGMT,
            typed(NTASI_RTKIT_MGMT_EPMAP) | endpoints |
                NTASI_RTKIT_EPMAP_DONE);
}

static void queue_system_buffers(struct fixture *fixture)
{
    uint64_t page_request = typed(1) | (UINT64_C(1) << 44);

    enqueue(fixture, NTASI_RTKIT_EP_CRASHLOG, page_request);
    enqueue(fixture, NTASI_RTKIT_EP_SYSLOG, page_request);
    enqueue(fixture, NTASI_RTKIT_EP_IOREPORT, page_request);
    enqueue(fixture, NTASI_RTKIT_EP_OSLOG,
            (UINT64_C(1) << 56) | ((uint64_t)SHARED_BUFFER_SIZE << 36));
    enqueue(fixture, NTASI_RTKIT_EP_MGMT,
            power(7, NTASI_RTKIT_POWER_ON));
}

/* R10, R11: only the right answer to both parts of the map lets the firmware report on. */
static void warm_map_answer(struct fixture *fixture, uint64_t payload)
{
    uint64_t first = typed(NTASI_RTKIT_MGMT_EPMAP) | WARM_MAP_SYSTEM | UINT64_C(2) |
                     UINT64_C(1);
    uint64_t last = typed(NTASI_RTKIT_MGMT_EPMAP) | NTASI_RTKIT_EPMAP_DONE |
                    UINT64_C(1) << NTASI_RTKIT_EPMAP_BASE_SHIFT | UINT64_C(1);

    if (payload == (fixture->warm_maps % 2u == 0 ? first : last))
        fixture->warm_maps++;
    if (payload != last || fixture->warm_maps % 2u != 0 || fixture->warm_mute)
        return;
    if (fixture->warm_chatty) {
        enqueue(fixture, NTASI_RTKIT_EP_OSLOG, OSLOG_COUNTER | 7u);
        fixture->oslog_owed++;
        enqueue(fixture, NTASI_RTKIT_EP_IOREPORT, typed(0x3f)); /* a type nobody knows */
    }
    enqueue(fixture, NTASI_RTKIT_EP_MGMT, power(7, NTASI_RTKIT_POWER_ON));
}

static void process_outgoing(struct fixture *fixture, uint8_t endpoint,
                             uint64_t payload)
{
    uint8_t type = ntasi_rtkit_mgmt_type(payload);
    enum ntasi_rtkit_power_state state =
        (enum ntasi_rtkit_power_state)(payload & UINT64_C(0xffff));

    if (endpoint == NTASI_RTKIT_EP_OSLOG && payload == (OSLOG_COUNTER | 7u) &&
        fixture->oslog_owed != 0)
        fixture->oslog_owed--;
    if (endpoint != NTASI_RTKIT_EP_MGMT)
        return;
    check(!(fixture->warm && type == 5),
          "R10: a restarted firmware is asked to start no endpoint");
    if (type == 6 && state == NTASI_RTKIT_POWER_INIT) {
        fixture->ans_mmio[NTASI_ANS_REG_BOOT_STATUS / 4u] =
            NTASI_ANS_BOOT_STATUS_OK;
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                typed(NTASI_RTKIT_MGMT_HELLO) |
                    NTASI_RTKIT_MIN_VERSION |
                    (uint64_t)NTASI_RTKIT_MAX_VERSION << 16);
        fixture->boots++;
    } else if (type == NTASI_RTKIT_MGMT_HELLO_ACK) {
        queue_boot_messages(fixture);
    } else if (type == NTASI_RTKIT_MGMT_EPMAP && fixture->warm) {
        warm_map_answer(fixture, payload);
    } else if (type == NTASI_RTKIT_MGMT_EPMAP) {
        queue_system_buffers(fixture);
    } else if (type == 0x0b && fixture->oslog_owed != 0) {
        /* R13: no AP power notice is taken with a counter outstanding. */
    } else if (type == 0x0b && state == NTASI_RTKIT_POWER_ON) {
        /* SET_AP_PWR_STATE ACK -- Linux waits for it, rtkit.c:838. */
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                power(0x0b, NTASI_RTKIT_POWER_ON));
    } else if (type == 0x0b && state == NTASI_RTKIT_POWER_QUIESCED) {
        fixture->handshakes_down++;
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                power(0x0b, NTASI_RTKIT_POWER_QUIESCED));
    } else if (type == 6 && state == NTASI_RTKIT_POWER_SLEEP) {
        enqueue(fixture, NTASI_RTKIT_EP_MGMT,
                power(7, NTASI_RTKIT_POWER_SLEEP));
        fixture->sleeps++;
    }
}

static void asc_mailbox_write64(void *opaque, uint32_t offset, uint64_t value)
{
    struct fixture *fixture = opaque;

    if (offset == fixture->asc_hw->a2i_send0) {
        fixture->pending_payload = value;
        return;
    }
    check(offset == fixture->asc_hw->a2i_send1,
          "ASC send endpoint offset matches selected generation");
    check(value < NTASI_RTKIT_EP_LIMIT, "ASC outgoing endpoint fits byte");
    process_outgoing(fixture, (uint8_t)value, fixture->pending_payload);
}

static void no_op_barrier(void *opaque)
{
    (void)opaque;
}

static void no_op_service(void *opaque)
{
    (void)opaque;
}

static const struct ntasi_asc_ops g_asc_ops = {
    .cpu_read32 = asc_cpu_read32,
    .cpu_write32 = asc_cpu_write32,
    .mailbox_read32 = asc_mailbox_read32,
    .mailbox_read64 = asc_mailbox_read64,
    .mailbox_write64 = asc_mailbox_write64,
    .dma_read_barrier = no_op_barrier,
    .dma_write_barrier = no_op_barrier,
    .service = no_op_service,
};

static uint32_t sart_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    check((offset & 3u) == 0 && offset / 4u < SART_MMIO_WORDS,
          "SART read is aligned and in range");
    return fixture->sart_mmio[offset / 4u];
}

static void sart_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = opaque;

    check((offset & 3u) == 0 && offset / 4u < SART_MMIO_WORDS,
          "SART write is aligned and in range");
    if ((fixture->sart_deaf >> (offset / 4u % NTASI_SART_MAX_ENTRIES) & 1u) == 0)
        fixture->sart_mmio[offset / 4u] = value;
}

static const struct ntasi_sart_runtime_ops g_sart_ops = {
    .read32 = sart_read32,
    .write32 = sart_write32,
    .write_barrier = no_op_barrier,
};

static unsigned int shared_index(uint8_t endpoint)
{
    if (endpoint == NTASI_RTKIT_EP_CRASHLOG)
        return 0;
    if (endpoint == NTASI_RTKIT_EP_SYSLOG)
        return 1;
    if (endpoint == NTASI_RTKIT_EP_IOREPORT)
        return 2;
    check(endpoint == NTASI_RTKIT_EP_OSLOG,
          "RTKit allocation belongs to a supported system endpoint");
    return 3;
}

static int rtkit_allocate(void *opaque, uint8_t endpoint, size_t size,
                          struct ntasi_rtkit_shared_buffer *buffer)
{
    struct fixture *fixture = opaque;
    unsigned int index = shared_index(endpoint);
    uint64_t address = SHARED_DMA_BASE +
                       (uint64_t)index * SHARED_BUFFER_SIZE;
    int status;

    check(size == SHARED_BUFFER_SIZE, "RTKit requests one shared page");
    status = ntasi_sart_runtime_add(&fixture->sart, address, size, NULL);
    if (status != NTASI_SART_RUNTIME_OK)
        return status;
    memset(fixture->shared[index], 0, sizeof(fixture->shared[index]));
    *buffer = (struct ntasi_rtkit_shared_buffer){
        .cpu_address = fixture->shared[index],
        .device_address = address,
        .size = sizeof(fixture->shared[index]),
    };
    fixture->allocations++;
    return 0;
}

static void rtkit_release(void *opaque, uint8_t endpoint,
                          struct ntasi_rtkit_shared_buffer *buffer)
{
    struct fixture *fixture = opaque;
    int status;

    (void)endpoint;
    status = ntasi_sart_runtime_remove(&fixture->sart,
                                       buffer->device_address, buffer->size);
    if (status != NTASI_SART_RUNTIME_OK)
        fixture->deferred_error = status;
    fixture->releases++;
}

static void rtkit_crashed(void *opaque,
                          const struct ntasi_rtkit_shared_buffer *buffer)
{
    struct fixture *fixture = opaque;

    (void)buffer;
    fixture->deferred_error = NTASI_RTKIT_RUNTIME_ERR_CRASHED;
}

static const struct ntasi_rtkit_runtime_ops g_rtkit_ops = {
    .allocate_shared = rtkit_allocate,
    .release_shared = rtkit_release,
    .crashed = rtkit_crashed,
};

static uint8_t *dma_buffer(struct fixture *fixture, uint64_t address,
                           size_t size)
{
    if (address == BLOCK_DMA && size <= sizeof(fixture->block_dma))
        return fixture->block_dma;
    return NULL;
}

static void write_le64(uint8_t *bytes, uint64_t value)
{
    unsigned int index;

    for (index = 0; index < 8; ++index)
        bytes[index] = (uint8_t)(value >> (index * 8u));
}

static uint16_t execute_fake_command(struct fixture *fixture,
                                     const struct ntasi_ans_sqe *command,
                                     bool admin)
{
    uint64_t lba;
    uint32_t blocks;
    size_t bytes;
    uint8_t *buffer;

    if (admin) {
        if (command->opcode == NTASI_ANS_ADMIN_CMD_CREATE_CQ ||
            command->opcode == NTASI_ANS_ADMIN_CMD_CREATE_SQ ||
            command->opcode == NTASI_ANS_ADMIN_CMD_DELETE_CQ ||
            command->opcode == NTASI_ANS_ADMIN_CMD_DELETE_SQ)
            return 0;
        if (command->opcode != NTASI_ANS_ADMIN_CMD_IDENTIFY ||
            command->nsid != 1 ||
            command->cdw10 != NTASI_ANS_IDENTIFY_CNS_NAMESPACE)
            return 1;
        buffer = dma_buffer(fixture, command->prp1,
                            NTASI_ANS_IDENTIFY_DATA_SIZE);
        if (buffer == NULL)
            return 2;
        memset(buffer, 0, NTASI_ANS_IDENTIFY_DATA_SIZE);
        write_le64(buffer, DISK_BLOCKS);
        buffer[0x1a] = 0;
        buffer[0x82] = 12;
        return 0;
    }

    if (command->opcode == NTASI_ANS_CMD_FLUSH) {
        fixture->flushes++;
        return 0;
    }
    if (command->opcode != NTASI_ANS_CMD_READ &&
        command->opcode != NTASI_ANS_CMD_WRITE)
        return 1;
    lba = command->cdw10 | (uint64_t)command->cdw11 << 32;
    blocks = (command->cdw12 & UINT32_C(0xffff)) + 1u;
    if (blocks > DISK_BLOCKS || lba >= DISK_BLOCKS ||
        blocks > DISK_BLOCKS - lba)
        return 2;
    bytes = (size_t)blocks * DISK_BLOCK_SIZE;
    buffer = dma_buffer(fixture, command->prp1, bytes);
    if (buffer == NULL)
        return 3;
    if (command->opcode == NTASI_ANS_CMD_READ) {
        memcpy(buffer, fixture->disk[lba], bytes);
        fixture->reads++;
    } else {
        memcpy(fixture->disk[lba], buffer, bytes);
        fixture->writes++;
    }
    return 0;
}

static void complete_queue(struct fixture *fixture,
                           struct ntasi_ans_controller_queue *queue,
                           uint32_t slot)
{
    const struct ntasi_ans_sqe *command = (const struct ntasi_ans_sqe *)(
        (const uint8_t *)queue->memory.commands +
        (size_t)slot * queue->command_stride);
    struct ntasi_ans_cqe *completion =
        &queue->memory.completions[queue->completion.head];
    uint16_t code = execute_fake_command(fixture, command, queue->admin);

    *completion = (struct ntasi_ans_cqe){
        .tag = command->tag,
        .status = (uint16_t)((uint16_t)(code << 1) |
                            queue->completion.phase),
    };
}

static uint32_t ans_read32(void *opaque, uint32_t offset)
{
    struct fixture *fixture = opaque;

    check((offset & 3u) == 0 && offset < ANS_MMIO_SIZE,
          "ANS read is aligned and in range");
    if (offset == NTASI_ANS_REG_NVMMU_TCB_STAT)
        return 0;
    if (offset == NTASI_ANS_REG_CSTS && fixture->shn_delay != 0 &&
        (fixture->ans_mmio[NTASI_ANS_REG_CSTS / 4u] & NTASI_ANS_CSTS_SHST_MASK) ==
            NTASI_ANS_CSTS_SHST_BUSY << NTASI_ANS_CSTS_SHST_SHIFT &&
        --fixture->shn_delay == 0) {
        fixture->ans_mmio[NTASI_ANS_REG_CSTS / 4u] &= ~NTASI_ANS_CSTS_SHST_MASK;
        fixture->ans_mmio[NTASI_ANS_REG_CSTS / 4u] |=
            NTASI_ANS_CSTS_SHST_DONE << NTASI_ANS_CSTS_SHST_SHIFT;
        if (fixture->message_at_shst)
            enqueue(fixture, NTASI_RTKIT_EP_SYSLOG, typed(5));
    }
    return fixture->ans_mmio[offset / 4u];
}

static void ans_write32(void *opaque, uint32_t offset, uint32_t value)
{
    struct fixture *fixture = opaque;

    check((offset & 3u) == 0 && offset < ANS_MMIO_SIZE,
          "ANS write is aligned and in range");
    fixture->ans_mmio[offset / 4u] = value;
    if (offset == NTASI_ANS_REG_CC) {
        uint32_t *csts = &fixture->ans_mmio[NTASI_ANS_REG_CSTS / 4u];

        if ((value & NTASI_ANS_CC_EN) != 0)
            *csts |= NTASI_ANS_CSTS_RDY;
        else
            *csts &= ~NTASI_ANS_CSTS_RDY;
        fixture->cc_writes++;
        if ((value & NTASI_ANS_CC_SHN_MASK) ==
            (NTASI_ANS_CC_SHN_NORMAL << NTASI_ANS_CC_SHN_SHIFT)) {
            *csts &= ~NTASI_ANS_CSTS_SHST_MASK;
            *csts |= NTASI_ANS_CSTS_SHST_DONE <<
                     NTASI_ANS_CSTS_SHST_SHIFT;
        } else if ((value & NTASI_ANS_CC_SHN_MASK) == NTASI_ANS_CC_SHN_MASK) {
            /* The sleep's shutdown: busy, then done unless held back. */
            *csts &= ~NTASI_ANS_CSTS_SHST_MASK;
            *csts |= NTASI_ANS_CSTS_SHST_BUSY << NTASI_ANS_CSTS_SHST_SHIFT;
            if (fixture->cpu_stops_on_shn)
                fixture->cpu_control &= ~NTASI_ASC_CPU_CONTROL_START;
            if (fixture->cfs_on_shn)
                *csts |= NTASI_ANS_CSTS_CFS;
            else if (!fixture->shn_stuck && fixture->shn_delay == 0)
                *csts = (*csts & ~NTASI_ANS_CSTS_SHST_MASK) |
                        NTASI_ANS_CSTS_SHST_DONE << NTASI_ANS_CSTS_SHST_SHIFT;
        } else if ((value & NTASI_ANS_CC_SHN_MASK) == 0) {
            *csts &= ~NTASI_ANS_CSTS_SHST_MASK;
        }
    } else if (offset == NTASI_ANS_REG_NVMMU_TCB_INVAL) {
        fixture->tcb_invalidations++;
    } else if (offset == NTASI_ANS_REG_DB_LINEAR_ASQ) {
        complete_queue(fixture, &fixture->controller.admin, value);
    } else if (offset == NTASI_ANS_REG_DB_LINEAR_IOSQ) {
        complete_queue(fixture, &fixture->controller.io, value);
    } else if (offset == NTASI_ANS_REG_DB_ASQ) {
        uint32_t slot = value == 0 ? fixture->controller.admin.depth - 1u
                                   : value - 1u;
        complete_queue(fixture, &fixture->controller.admin, slot);
    } else if (offset == NTASI_ANS_REG_DB_IOSQ) {
        uint32_t slot = value == 0 ? fixture->controller.io.depth - 1u
                                   : value - 1u;
        complete_queue(fixture, &fixture->controller.io, slot);
    }
}

static void ans_service(void *opaque)
{
    struct fixture *fixture = opaque;
    int status;

    fixture->controller_services++;
    status = ntasi_rtkit_runtime_service(&fixture->rtkit, NULL);
    if (status < 0)
        fixture->deferred_error = status;
}

static const struct ntasi_ans_controller_ops g_ans_ops = {
    .read32 = ans_read32,
    .write32 = ans_write32,
    .dma_read_barrier = no_op_barrier,
    .dma_write_barrier = no_op_barrier,
    .service = ans_service,
};

static int block_execute(void *opaque, bool admin,
                         const struct ntasi_ans_sqe *command,
                         enum ntasi_ans_dma_direction direction,
                         uint64_t *result)
{
    struct fixture *fixture = opaque;
    struct ntasi_ans_controller_queue *queue =
        admin ? &fixture->controller.admin : &fixture->controller.io;

    return ntasi_ans_controller_execute(&fixture->controller, queue, command,
                                        direction, result);
}

static void seed_firmware_sart_entries(struct fixture *fixture)
{
    unsigned int entry;

    for (entry = 0; entry < INHERITED_SART_ENTRY_COUNT; ++entry) {
        struct ntasi_sart_entry_regs regs;

        check(ntasi_sart_entry_encode(
                  fixture->sart_params, entry,
                  fixture->sart_params->flags_allow,
                  FIRMWARE_DMA + (uint64_t)entry * UINT64_C(0x4000),
                  UINT64_C(0x4000), &regs) == NTASI_SART_OK,
              "firmware SART entry encodes");
        fixture->sart_mmio[regs.config.offset / 4u] = regs.config.value;
        fixture->sart_mmio[regs.paddr.offset / 4u] = regs.paddr.value;
        if (regs.num_writes == 3)
            fixture->sart_mmio[regs.size.offset / 4u] = regs.size.value;
    }
}

static void reset_protocol(struct fixture *fixture)
{
    fixture->incoming_head = 0;
    fixture->incoming_count = 0;
    fixture->pending_payload = 0;
    fixture->deferred_error = 0;
    memset(fixture->ans_mmio, 0, sizeof(fixture->ans_mmio));
    fixture->ans_mmio[NTASI_ANS_REG_BOOT_STATUS / 4u] =
        NTASI_ANS_BOOT_STATUS_OK;
}

static void queue_memory(struct fixture *fixture,
                         struct ntasi_ans_queue_memory *admin,
                         struct ntasi_ans_queue_memory *io)
{
    *admin = (struct ntasi_ans_queue_memory){
        .commands = fixture->admin_commands,
        .completions = fixture->admin_completions,
        .tcbs = fixture->admin_tcbs,
        .commands_dma = ADMIN_COMMAND_DMA,
        .completions_dma = ADMIN_COMPLETION_DMA,
        .tcbs_dma = ADMIN_TCB_DMA,
    };
    *io = (struct ntasi_ans_queue_memory){
        .commands = fixture->io_commands,
        .completions = fixture->io_completions,
        .tcbs = fixture->io_tcbs,
        .commands_dma = IO_COMMAND_DMA,
        .completions_dma = IO_COMPLETION_DMA,
        .tcbs_dma = IO_TCB_DMA,
    };
}

static void start_stack(struct fixture *fixture)
{
    struct ntasi_ans_queue_memory admin;
    struct ntasi_ans_queue_memory io;

    queue_memory(fixture, &admin, &io);
    reset_protocol(fixture);
    check(ntasi_sart_runtime_init(&fixture->sart, fixture->sart_params,
                                  &g_sart_ops, fixture) == 0,
          "SART runtime initializes");
    check(fixture->sart.protected_entries == UINT16_C(0x00ff),
          "all eight inherited Mu/iBoot SART mappings are protected");
    check(ntasi_asc_init_variant(&fixture->asc, &g_asc_ops, fixture->asc_hw,
                                 fixture, 32) == 0,
          "ASC transport initializes for selected mailbox generation");
    check(ntasi_rtkit_runtime_init(&fixture->rtkit, &fixture->asc,
                                   &g_rtkit_ops, fixture, 64) == 0,
          "RTKit runtime initializes");
    check(ntasi_rtkit_runtime_boot(&fixture->rtkit) == 0,
          "RTKit handshake and shared buffers complete");
    check(fixture->rtkit.ap_power_acked &&
              fixture->rtkit.ap_power == NTASI_RTKIT_POWER_ON,
          "the AP power-state ACK is observed, as Linux apple_rtkit_boot does");
    check(fixture->allocations == fixture->boots * SHARED_BUFFER_COUNT,
          "every boot maps all RTKit system buffers");
    check(ntasi_ans_controller_start_variant(
              &fixture->controller, &g_ans_ops, fixture->ans_hw, fixture,
              fixture->ans_hw->max_queue_depth, 64, &admin, &io) == 0,
          "ANS controller and I/O queues start");
    check(ntasi_ans_block_device_init(&fixture->block, block_execute, fixture,
                                      fixture->block_dma, BLOCK_DMA,
                                      sizeof(fixture->block_dma)) == 0,
          "firmware block device initializes");
    check(ntasi_ans_block_identify(&fixture->block, 1) == 0,
          "namespace Identify completes through emulated ANS");
    check(fixture->block.media.block_count == DISK_BLOCKS &&
              fixture->block.media.block_size == DISK_BLOCK_SIZE,
          "Identify publishes the emulated SSD geometry");
    check(fixture->deferred_error == 0,
          "controller polling observes no RTKit protocol failure");
}

static void stop_stack(struct fixture *fixture)
{
    check(ntasi_ans_controller_stop(&fixture->controller) == 0,
          "ANS deletes queues, shuts down, and disables");
    check(ntasi_rtkit_runtime_sleep(&fixture->rtkit) == 0,
          "RTKit quiesces AP and sleeps IOP");
    ntasi_rtkit_runtime_release_buffers(&fixture->rtkit);
    check(fixture->deferred_error == 0,
          "every RTKit buffer is removed from SART");
    ntasi_sart_runtime_clear_owned(&fixture->sart);
    check(fixture->sart.used_entries == 0,
          "shutdown leaves no driver-owned SART entries");
    check(fixture->sart_mmio[NTASI_SART_CONFIG_OFFSET(0) / 4u] != 0 &&
              fixture->sart_mmio[
                  NTASI_SART_CONFIG_OFFSET(INHERITED_SART_ENTRY_COUNT - 1u) /
                  4u] != 0,
          "shutdown preserves all inherited SART entries");
    check(!ntasi_asc_cpu_running(&fixture->asc),
          "shutdown stops the ANS coprocessor");
}

static void exercise_profile(const char *name,
                             const struct ntasi_ans_hw *ans_hw,
                             const struct ntasi_asc_hw *asc_hw,
                             const struct ntasi_sart_params *sart_params)
{
    struct fixture *fixture = &g_fixture;
    uint8_t written[2u * DISK_BLOCK_SIZE];
    uint8_t readback[2u * DISK_BLOCK_SIZE];
    size_t index;

    memset(fixture, 0, sizeof(*fixture));
    fixture->name = name;
    fixture->ans_hw = ans_hw;
    fixture->asc_hw = asc_hw;
    fixture->sart_params = sart_params;
    seed_firmware_sart_entries(fixture);
    for (index = 0; index < sizeof(written); ++index)
        written[index] = (uint8_t)(index ^ (index >> 8));

    start_stack(fixture);
    check(ntasi_ans_block_write(&fixture->block, 3, 2, written,
                                sizeof(written)) == 0,
          "two-block write reaches emulated SSD");
    memset(readback, 0, sizeof(readback));
    check(ntasi_ans_block_read(&fixture->block, 3, 2, readback,
                               sizeof(readback)) == 0,
          "two-block read returns from emulated SSD");
    check(memcmp(written, readback, sizeof(written)) == 0,
          "read data matches write data");
    check(ntasi_ans_block_flush(&fixture->block) == 0,
          "flush reaches emulated SSD");
    stop_stack(fixture);
    check(fixture->releases == SHARED_BUFFER_COUNT,
          "first shutdown releases all RTKit buffers");

    start_stack(fixture);
    memset(readback, 0, sizeof(readback));
    check(ntasi_ans_block_read(&fixture->block, 3, 2, readback,
                               sizeof(readback)) == 0,
          "read succeeds after complete controller restart");
    check(memcmp(written, readback, sizeof(written)) == 0,
          "emulated SSD data persists across power cycle");
    stop_stack(fixture);

    check(fixture->boots == 2 && fixture->sleeps == 2,
          "RTKit performs two full boot/sleep lifecycles");
    check(fixture->allocations == 2u * SHARED_BUFFER_COUNT &&
              fixture->releases == 2u * SHARED_BUFFER_COUNT,
          "SART-backed RTKit buffers balance across restarts");
    check(fixture->writes == 2 && fixture->reads == 4 &&
              fixture->flushes == 1,
          "expected block operations reached ANS backend");
    if (ans_hw->submission_mode == NTASI_ANS_SUBMISSION_LINEAR_NVMMU)
        check(fixture->tcb_invalidations != 0,
              "linear ANS profile exercises NVMMU TCB invalidation");
    else
        check(fixture->tcb_invalidations == 0,
              "T8015 profile never touches NVMMU registers");
    printf("apple-ans-e2e: %s boot/read/write/flush/restart passed\n", name);
}

/*
 * SARTv3 -- the generation this J414s/T6020 ("SARTv3" in the NTAS2003 device
 * description, ADT sart-version = 3, Asahi apple,t6020-sart -> apple,t6000-sart
 * -> sart_ops_v3) actually has -- pinned register by register against
 * drivers/soc/apple/sart.c.
 *
 * Zero armed entries at a stage-12 failure is a CONSEQUENCE, not the cause:
 * apple-nvme only ever adds SART regions from apple_nvme_sart_dma_setup(),
 * which RTKit calls from its shmem_setup op (apple.c:254-278), so a handshake
 * that dies at HELLO can never have armed one. That makes it all the more
 * important that the programming itself is provably right, because nothing
 * downstream will exercise it until the handshake works.
 *
 * The reference (sart.c:152-178, sart3_get_entry/sart3_set_entry/sart_ops_v3):
 *   APPLE_SART3_CONFIG(idx) = 0x00 + 4*idx   <- the RAW flags byte, no packing
 *   APPLE_SART3_PADDR(idx)  = 0x40 + 4*idx   <- paddr >> 12
 *   APPLE_SART3_SIZE(idx)   = 0x80 + 4*idx   <- size  >> 12
 *   flags_allow = 0xff, size_shift = paddr_shift = 12, size_max = GENMASK(29,0)
 * and the write order writel(paddr), writel(size), writel(flags).
 */
static void test_sartv3_matches_the_linux_register_contract(void)
{
    struct ntasi_sart_entry_regs regs;
    uint8_t flags = 0;
    uint64_t paddr = 0;
    uint64_t size = 0;
    struct ntasi_sart_entry_values values;
    unsigned int index;

    for (index = 0; index < NTASI_SART_MAX_ENTRIES; ++index) {
        check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, index, 0xff,
                                      UINT64_C(0x103d0169000),
                                      UINT64_C(0x4000),
                                      &regs) == NTASI_SART_OK,
              "SARTv3 encodes a 16 KiB grant at a 41-bit physical address");
        /* sart.c:53-60: CONFIG 0x00+4i, PADDR 0x40+4i, SIZE 0x80+4i. */
        check(regs.config.offset == 0x00u + 4u * index, "v3 CONFIG offset");
        check(regs.paddr.offset == 0x40u + 4u * index, "v3 PADDR offset");
        check(regs.size.offset == 0x80u + 4u * index, "v3 SIZE offset");
        check(regs.num_writes == 3, "v3 programs three registers");
        /* sart.c:163-169: raw flags byte, paddr>>12, size>>12. */
        check(regs.config.value == 0xffu,
              "v3 CONFIG carries the raw APPLE_SART3_FLAGS_ALLOW byte, not a "
              "packed field (contrast sart2_set_entry's FIELD_PREP)");
        check(regs.paddr.value == (uint32_t)(UINT64_C(0x103d0169000) >> 12),
              "v3 PADDR is paddr >> APPLE_SART3_PADDR_SHIFT");
        check(regs.size.value == (uint32_t)(UINT64_C(0x4000) >> 12),
              "v3 SIZE is size >> APPLE_SART3_SIZE_SHIFT");
    }

    /* sart.c:152-161: the decode is the exact inverse, including flags. */
    values.config = 0xff;
    values.paddr = (uint32_t)(UINT64_C(0x103d0169000) >> 12);
    values.size = 4;
    check(ntasi_sart_entry_decode(&ntasi_sart_params_v3, &values, &flags,
                                  &paddr, &size) == NTASI_SART_OK,
          "v3 decodes hardware read-back");
    check(flags == 0xff && paddr == UINT64_C(0x103d0169000) &&
              size == UINT64_C(0x4000),
          "v3 decode inverts v3 encode exactly");

    /*
     * A zero CONFIG is what apple_sart_probe() tests to decide an entry is
     * unused (sart.c:204-205, `if (!flags) continue;`). Our runtime uses the
     * same rule for protected_entries, so the two must agree that flags == 0
     * is the only "not armed" encoding.
     */
    values.config = 0;
    check(ntasi_sart_entry_decode(&ntasi_sart_params_v3, &values, &flags,
                                  &paddr, &size) == NTASI_SART_OK && flags == 0,
          "a cleared v3 CONFIG decodes as flags == 0, matching "
          "apple_sart_probe's unused-entry test");

    /* Grants must be page-granular; sart_set_entry rejects the rest. */
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, 0, 0xff,
                                  UINT64_C(0x1000), UINT64_C(0x800),
                                  &regs) == NTASI_SART_ERR_ALIGN,
          "a sub-page size is refused, as sart_set_entry does (sart.c:251-254)");
    /*
     * APPLE_SART3_FLAGS_ALLOW is 0xff (sart.c:62), i.e. the whole byte, so no
     * 8-bit value can be out of range on v3 -- which is itself the property
     * worth pinning, because SARTv0's is 0xf (sart.c:38) and getting the two
     * mixed up is how an entry ends up armed with flags hardware rejects.
     */
    check(ntasi_sart_params_v3.flags_allow == 0xffu,
          "v3 accepts the full flags byte, per APPLE_SART3_FLAGS_ALLOW");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xff, 0,
                                  UINT64_C(0x1000),
                                  &regs) == NTASI_SART_ERR_FLAGS,
          "the same flags byte is refused on v0, whose FLAGS_ALLOW is 0xf");
    puts("apple-ans-e2e: SARTv3 register contract matches Linux sart.c");
}

/*
 * The SoC sleep (AppleNvmeSleepCore.h): AppleNvme parks the controller for Aura's sleep and
 * comes back from whatever Aura left. "Aura" below is its hv_s2r_ans.c: the last check reads
 * the words check_aura_accepts() reads; the last stop idles the firmware and clears the run bit;
 * the SoC sleep may then take ANS's power, which zeroes its registers and SART.
 */
static bool sleep_cpu_running(void *opaque)
{
    struct fixture *fixture = opaque;

    return ntasi_asc_cpu_running(&fixture->asc);
}

static bool sleep_mailbox_empty(void *opaque)
{
    struct fixture *fixture = opaque;

    return !fixture->mailbox_stuck &&
           fixture->incoming_head == fixture->incoming_count;
}

static void sleep_service(void *opaque)
{
    struct fixture *fixture = opaque;
    int status;

    fixture->sleep_services++;
    status = ntasi_rtkit_runtime_service(&fixture->rtkit, NULL);
    if (status < 0)
        fixture->deferred_error = status;
}

static void sleep_receive_enable(void *opaque)
{
    ((struct fixture *)opaque)->receive_off = false;
}

static const struct ntasi_ans_sleep_ops g_sleep_ops = {
    .cpu_running = sleep_cpu_running,
    .mailbox_empty = sleep_mailbox_empty,
    .service = sleep_service,
    .receive_enable = sleep_receive_enable,
};

#define SLEEP_POLLS 64u

/* Aura's last check (hv_s2r_ans.c, aura a699667f), word for word: P5, P7, P8. */
static void check_aura_accepts(struct fixture *fixture)
{
    uint32_t cc = fixture->ans_mmio[NTASI_ANS_REG_CC / 4u];
    uint32_t csts = fixture->ans_mmio[NTASI_ANS_REG_CSTS / 4u];

    check((cc & NTASI_ANS_CC_EN) != 0, "P5: CC.EN kept");
    check((cc & NTASI_ANS_CC_SHN_MASK) == NTASI_ANS_CC_SHN_MASK,
          "P5: CC.SHN = 3, both bits");
    check((csts & NTASI_ANS_CSTS_CFS) == 0, "P3: no fatal status");
    check((csts & NTASI_ANS_CSTS_SHST_MASK) ==
              NTASI_ANS_CSTS_SHST_DONE << NTASI_ANS_CSTS_SHST_SHIFT,
          "P5: CSTS.SHST complete");
    check((fixture->cpu_control & NTASI_ASC_CPU_CONTROL_START) != 0,
          "P7: the firmware still runs");
    check(fixture->incoming_head == fixture->incoming_count,
          "P8: nothing waits in the mailbox");
}

/* Aura's last stop and the SoC sleep. The firmware restarts from its session, not cold. */
static void aura_sleeps(struct fixture *fixture, bool power_lost)
{
    memcpy(fixture->sart_before, fixture->sart_mmio, sizeof(fixture->sart_before));
    fixture->warm = true;
    fixture->cpu_control &= ~NTASI_ASC_CPU_CONTROL_START;
    fixture->incoming_head = 0;
    fixture->incoming_count = 0;
    if (power_lost) {
        memset(fixture->ans_mmio, 0, sizeof(fixture->ans_mmio));
        memset(fixture->sart_mmio, 0, sizeof(fixture->sart_mmio));
        fixture->receive_off = true;
    }
}

static int park(struct fixture *fixture)
{
    return ntasi_ans_sleep_park(&fixture->sleep, &fixture->controller,
                                &fixture->sart, &g_sleep_ops, fixture,
                                SLEEP_POLLS);
}

static uint64_t restart_now(void *opaque)
{
    struct fixture *fixture = opaque;

    return ++fixture->now;
}

#define RESTART_US 100000u

/* The driver's way back, as AppleNvme runs each path. */
static void come_back(struct fixture *fixture,
                      enum ntasi_ans_sleep_path expected)
{
    struct ntasi_ans_queue_memory admin;
    struct ntasi_ans_queue_memory io;
    enum ntasi_ans_sleep_path path = NTASI_ANS_SLEEP_PATH_NONE;

    check(ntasi_ans_sleep_return(&fixture->sleep, &fixture->sart,
                                 &g_sleep_ops, fixture, &path) == 0,
          "the return starts");
    check(path == expected, "the return takes the expected path");
    check(!fixture->sleep.parked, "the return ends the park");
    if (path == NTASI_ANS_SLEEP_PATH_RTKIT)
        check(ntasi_ans_sleep_restart(&fixture->sleep, &fixture->rtkit,
                                      restart_now, fixture,
                                      fixture->now + RESTART_US) == 0,
              "R10: the firmware reports on after its warm restart, with no PMGR reset");
    queue_memory(fixture, &admin, &io);
    check(ntasi_ans_controller_start_variant(
              &fixture->controller, &g_ans_ops, fixture->ans_hw, fixture,
              fixture->ans_hw->max_queue_depth, 64, &admin, &io) == 0,
          "the controller starts again");
    check(fixture->deferred_error == 0, "no RTKit or SART error on the way back");
}

static void sleep_fixture(struct fixture *fixture, const uint8_t *written,
                          size_t size)
{
    memset(fixture, 0, sizeof(*fixture));
    fixture->name = "T8142 (ANS t8103 + ASC v4 + SARTv3)";
    fixture->ans_hw = &ntasi_ans_hw_t8103;
    fixture->asc_hw = &ntasi_asc_hw_v4;
    fixture->sart_params = &ntasi_sart_params_v3;
    seed_firmware_sart_entries(fixture);
    start_stack(fixture);
    check(ntasi_ans_block_write(&fixture->block, 3, 2, written, size) == 0,
          "data written before the sleep");
    /* P1: the caller flushes before it parks. */
    check(ntasi_ans_block_flush(&fixture->block) == 0,
          "flush before the park");
}

static void read_back(struct fixture *fixture, const uint8_t *written,
                      size_t size, const char *what)
{
    uint8_t readback[2u * DISK_BLOCK_SIZE];

    memset(readback, 0, sizeof(readback));
    check(ntasi_ans_block_read(&fixture->block, 3, 2, readback, size) == 0, what);
    check(memcmp(readback, written, size) == 0, what);
}

static void test_sleep_refused_before_aura_stop(const uint8_t *written,
                                                size_t size)
{
    struct fixture *fixture = &g_fixture;
    unsigned int boots, allocations, cc_writes, run_sets;

    sleep_fixture(fixture, written, size);
    /* P6: a firmware message arrives while the shutdown is still busy. */
    enqueue(fixture, NTASI_RTKIT_EP_SYSLOG, typed(5));
    fixture->shn_delay = 4;
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    check(fixture->sleep.parked && fixture->sleep.polls >= 4,
          "P6: the park waited for SHST");
    check(fixture->sleep_services >= fixture->sleep.polls,
          "P6: RTKit answered on every poll");
    check_aura_accepts(fixture);
    check(fixture->sart.used_entries != 0 &&
              fixture->sleep.sart.mask ==
                  (fixture->sart.protected_entries | fixture->sart.used_entries),
          "R6: the firmware's SART entries and the driver's are saved");
    check(!fixture->controller.io_queues_created,
          "P4: the I/O queues are gone with the shutdown");

    /* P9: a second park writes nothing. */
    cc_writes = fixture->cc_writes;
    check(park(fixture) == NTASI_ANS_SLEEP_OK && fixture->cc_writes == cc_writes,
          "P9: a second park writes nothing");

    /* R2: Aura refused before its stop: the run bit is still set. */
    boots = fixture->boots;
    allocations = fixture->allocations;
    run_sets = fixture->run_sets;
    come_back(fixture, NTASI_ANS_SLEEP_PATH_CONTROLLER);
    check(fixture->boots == boots && fixture->allocations == allocations &&
              fixture->run_sets == run_sets && fixture->sleep.replay.written == 0,
          "R2: RTKit and SART untouched; the controller start reset it");
    read_back(fixture, written, size, "data reads back after a refused sleep");
    stop_stack(fixture);
}

static void test_sleep_power_lost(const uint8_t *written, size_t size)
{
    struct fixture *fixture = &g_fixture;
    struct ntasi_rtkit_shared_buffer syslog;
    unsigned int cycle, run_sets;
    uint16_t owned;

    sleep_fixture(fixture, written, size);
    run_sets = fixture->run_sets;
    owned = fixture->sart.used_entries;
    syslog = fixture->rtkit.syslog;
    fixture->firmware_sart_at_run = true;
    for (cycle = 0; cycle < 3; ++cycle) {
        /* R13, R15: the last restart has log messages in every gap. */
        fixture->warm_chatty = cycle == 2;
        check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
        check_aura_accepts(fixture);
        aura_sleeps(fixture, true);
        come_back(fixture, NTASI_ANS_SLEEP_PATH_RTKIT);
        check(fixture->sleep.replay.written ==
                  INHERITED_SART_ENTRY_COUNT + SHARED_BUFFER_COUNT,
              "R3, R6: every SART entry went back in, the driver's too");
        check(fixture->run_sets == run_sets + cycle + 1u, "R3: the run bit set once per sleep");
        check(fixture->warm_maps == 2u * (cycle + 1u),
              "R10, R11: both parts of the map answered right");
        check(fixture->sart.protected_entries == UINT16_C(0x00ff) &&
                  fixture->sart.used_entries == owned,
              "R6: no slot leaks or changes its owner across sleeps");
        check(fixture->allocations == SHARED_BUFFER_COUNT && fixture->releases == 0 &&
                  fixture->rtkit.syslog.device_address == syslog.device_address &&
                  fixture->rtkit.syslog.cpu_address == syslog.cpu_address,
              "R10: the firmware keeps its buffers");
        check(fixture->oslog_owed == 0 && fixture->rtkit.ap_power_acked,
              "R13: the log counter is echoed and the AP power notice taken");
        check(fixture->rtkit.booted, "R12: a booted session stays booted");
        read_back(fixture, written, size, "data reads back after a SoC sleep");
    }
    check(fixture->boots == 4, "one RTKit start per sleep");
    stop_stack(fixture);
}

static void test_sleep_power_kept(const uint8_t *written, size_t size)
{
    struct fixture *fixture = &g_fixture;
    uint16_t owned, extra;

    sleep_fixture(fixture, written, size);
    owned = fixture->sart.used_entries;
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    aura_sleeps(fixture, false);
    come_back(fixture, NTASI_ANS_SLEEP_PATH_RTKIT);
    check(fixture->sleep.replay.changed == 0 && fixture->sleep.replay.refused == 0 &&
              memcmp(fixture->sart_mmio, fixture->sart_before,
                     sizeof(fixture->sart_mmio)) == 0,
          "R5: a SART that kept its power ends with the same entries");
    check(fixture->sart.protected_entries == UINT16_C(0x00ff) &&
              fixture->sart.used_entries == owned,
          "R6: the driver's grants stand and stay its own");
    read_back(fixture, written, size, "data reads back after a kept-power stop");

    /* R7: a grant made after the park belongs to no buffer of the parked session. */
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    check(ntasi_sart_runtime_add(&fixture->sart, UINT64_C(0x7700000),
                                 UINT64_C(0x4000), NULL) == 0,
          "a late grant is armed");
    extra = (uint16_t)(fixture->sart.used_entries & ~owned);
    check(extra != 0, "the late grant has its own slot");
    aura_sleeps(fixture, false);
    come_back(fixture, NTASI_ANS_SLEEP_PATH_RTKIT);
    check(fixture->sart.used_entries == owned, "R7: the late grant is revoked");
    for (unsigned int entry = 0; entry < NTASI_SART_MAX_ENTRIES; ++entry)
        if ((extra >> entry & 1u) != 0)
            check(fixture->sart_mmio[NTASI_SART_CONFIG_OFFSET(entry) / 4u] == 0,
                  "R7: its slot is closed in the hardware");
    stop_stack(fixture);
}

/*
 * J815: the UEFI driver booted the firmware and Windows adopted it, so there are eleven protected
 * SART entries, no grant and no started endpoint of the driver's, and booted is false.
 */
static void adopt_stack(struct fixture *fixture)
{
    struct ntasi_ans_queue_memory admin;
    struct ntasi_ans_queue_memory io;

    memset(fixture, 0, sizeof(*fixture));
    fixture->name = "T8142, adopted";
    fixture->ans_hw = &ntasi_ans_hw_t8103;
    fixture->asc_hw = &ntasi_asc_hw_v4;
    fixture->sart_params = &ntasi_sart_params_v3;
    seed_firmware_sart_entries(fixture);
    queue_memory(fixture, &admin, &io);
    reset_protocol(fixture);
    fixture->cpu_control = NTASI_ASC_CPU_CONTROL_START;
    check(ntasi_sart_runtime_init(&fixture->sart, fixture->sart_params, &g_sart_ops,
                                  fixture) == 0 &&
              ntasi_asc_init_variant(&fixture->asc, &g_asc_ops, fixture->asc_hw,
                                     fixture, 32) == 0 &&
              ntasi_rtkit_runtime_init(&fixture->rtkit, &fixture->asc, &g_rtkit_ops,
                                       fixture, 64) == 0 &&
              ntasi_ans_controller_start_variant(
                  &fixture->controller, &g_ans_ops, fixture->ans_hw, fixture,
                  fixture->ans_hw->max_queue_depth, 64, &admin, &io) == 0 &&
              ntasi_ans_block_device_init(&fixture->block, block_execute, fixture,
                                          fixture->block_dma, BLOCK_DMA,
                                          sizeof(fixture->block_dma)) == 0 &&
              ntasi_ans_block_identify(&fixture->block, 1) == 0,
          "an adopted firmware serves the disk without an RTKit boot");
}

static void test_sleep_adopted(const uint8_t *written, size_t size)
{
    struct fixture *fixture = &g_fixture;
    unsigned int cycle;

    adopt_stack(fixture);
    check(ntasi_ans_block_write(&fixture->block, 3, 2, written, size) == 0 &&
              ntasi_ans_block_flush(&fixture->block) == 0,
          "data written before the sleep");
    fixture->firmware_sart_at_run = true;
    fixture->warm_chatty = true;
    for (cycle = 0; cycle < 3; ++cycle) {
        check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
        check_aura_accepts(fixture);
        aura_sleeps(fixture, true);
        come_back(fixture, NTASI_ANS_SLEEP_PATH_RTKIT);
        check(fixture->warm_maps == 2u * (cycle + 1u),
              "R11: endpoint 0x20 answered though the driver never started it");
        check(fixture->allocations == 0 && fixture->sart.used_entries == 0 &&
                  fixture->sleep.replay.written == INHERITED_SART_ENTRY_COUNT,
              "R10: an adopted session needs no buffer of the driver's");
        check(fixture->oslog_owed == 0, "R13: the log counter is echoed");
        check(!fixture->rtkit.booted && fixture->handshakes_down == 0,
              "R12: an adopted session stays adopted: a full stop runs no handshake");
        read_back(fixture, written, size, "data reads back after an adopted sleep");
    }
}

static void test_sleep_no_return(const uint8_t *written, size_t size)
{
    struct fixture *fixture = &g_fixture;
    enum ntasi_ans_sleep_path path = NTASI_ANS_SLEEP_PATH_NONE;
    uint64_t begin;

    sleep_fixture(fixture, written, size);
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    aura_sleeps(fixture, true);
    fixture->warm_mute = true;
    check(ntasi_ans_sleep_return(&fixture->sleep, &fixture->sart, &g_sleep_ops, fixture,
                                 &path) == 0 && path == NTASI_ANS_SLEEP_PATH_RTKIT,
          "the return starts");
    fixture->rtkit.poll_limit = UINT32_MAX; /* so the clock ends the wait, not the count */
    begin = fixture->now;
    check(ntasi_ans_sleep_restart(&fixture->sleep, &fixture->rtkit, restart_now, fixture,
                                  begin + RESTART_US) == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT,
          "R14: a firmware that never reports on is a timeout");
    check(fixture->now - begin <= RESTART_US + 8u, "R14: the wait ends at the deadline");
    check(fixture->sleep.restart_status == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT &&
              fixture->sleep.restart_step == NTASI_RTKIT_BOOT_STEP_WAIT_IOP_POWER &&
              !fixture->rtkit.booted,
          "R14: the status and the step are kept");
    check(ntasi_ans_sleep_restart(NULL, &fixture->rtkit, restart_now, fixture, 1) ==
                  NTASI_RTKIT_RUNTIME_ERR_ARGUMENT &&
              ntasi_ans_sleep_restart(&fixture->sleep, NULL, restart_now, fixture, 1) ==
                  NTASI_RTKIT_RUNTIME_ERR_ARGUMENT &&
              ntasi_ans_sleep_restart(&fixture->sleep, &fixture->rtkit, NULL, NULL, 1) ==
                  NTASI_RTKIT_RUNTIME_ERR_ARGUMENT,
          "R14: no restart without a clock to end it");
}

static void sart_slot(struct fixture *fixture, unsigned int entry, uint32_t config,
                      uint32_t paddr, uint32_t size)
{
    fixture->sart_mmio[NTASI_SART_CONFIG_OFFSET(entry) / 4u] = config;
    fixture->sart_mmio[NTASI_SART_PADDR_OFFSET(entry) / 4u] = paddr;
    fixture->sart_mmio[NTASI_SART_SIZE_OFFSET(entry) / 4u] = size;
}

static void test_sleep_sart_leftovers(const uint8_t *written, size_t size)
{
    struct fixture *fixture = &g_fixture;
    const struct ntasi_sart_replay *replay = &fixture->sleep.replay;
    const uint16_t all = UINT16_C(0x00ff) | (uint16_t)(((1u << SHARED_BUFFER_COUNT) - 1u) << 8);
    uint16_t owned;

    sleep_fixture(fixture, written, size);
    owned = fixture->sart.used_entries;
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    aura_sleeps(fixture, true);
    /* What a lost power may leave: another range, flags alone, a range alone. */
    sart_slot(fixture, 5, 0xff, 0x7700, 0x4);
    sart_slot(fixture, 2, 0x0f, 0, 0);
    sart_slot(fixture, 7, 0, 0x7700, 0x4);
    fixture->firmware_sart_at_run = true;
    come_back(fixture, NTASI_ANS_SLEEP_PATH_RTKIT);
    check(replay->changed == all && replay->armed == ((1u << 5) | (1u << 2)) &&
              replay->refused == 0 && replay->slot == 0 &&
              replay->found.config == 0,
          "R4: the return says what the slots held");
    check(fixture->sart.protected_entries == UINT16_C(0x00ff) &&
              fixture->sart.used_entries == owned,
          "R4: a leftover changes no owner");
    read_back(fixture, written, size, "data reads back after a sleep with leftovers");

    /* Bits above the flags are not the entry's: neither a change nor written back. */
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    aura_sleeps(fixture, false);
    fixture->firmware_sart_at_run = false;
    fixture->sart_mmio[NTASI_SART_CONFIG_OFFSET(3) / 4u] |= UINT32_C(0x100);
    come_back(fixture, NTASI_ANS_SLEEP_PATH_RTKIT);
    check(replay->changed == 0 && replay->refused == 0,
          "R4: a status bit in the config word is no other entry");

    /*
     * After SoC power loss, SARTv3 resets idle slots to non-zero hardware
     * defaults (e.g. cfg=0x000000c0, paddr=0, size=0). Replay must clear every
     * non-protected slot outside saved->mask so a later ntasi_sart_runtime_init()
     * (such as S4 hibernation dump-stack init) still finds free slots.
     */
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    aura_sleeps(fixture, true);
    for (unsigned int slot = 0; slot < NTASI_SART_MAX_ENTRIES; ++slot)
        sart_slot(fixture, slot, 0x000000c0u, 0, 0);
    come_back(fixture, NTASI_ANS_SLEEP_PATH_RTKIT);
    check(fixture->sart_mmio[NTASI_SART_CONFIG_OFFSET(NTASI_SART_MAX_ENTRIES - 1u) / 4u] == 0 &&
              fixture->sart.used_entries == owned,
          "R4: idle slot reset defaults are cleared on replay");
    {
        struct ntasi_sart_runtime dump_sart;
        unsigned int dump_entry = NTASI_SART_MAX_ENTRIES;

        check(ntasi_sart_runtime_init(&dump_sart, fixture->sart.params,
                                      &fixture->sart.ops, fixture->sart.opaque) ==
                  NTASI_SART_RUNTIME_OK,
              "S4 dump SART init succeeds after deep-sleep replay");
        check(dump_sart.protected_entries == all,
              "S4 dump SART sees only saved entries as protected");
        check(ntasi_sart_runtime_add(&dump_sart, UINT64_C(0x900000000),
                                     UINT64_C(0x100000), &dump_entry) ==
                  NTASI_SART_RUNTIME_OK &&
                  dump_entry < NTASI_SART_MAX_ENTRIES,
              "S4 dump SART admits DumpRegion after deep-sleep replay");
        ntasi_sart_runtime_clear_owned(&dump_sart);
    }
    stop_stack(fixture);
}

static void test_sleep_sart_refused(const uint8_t *written, size_t size)
{
    struct fixture *fixture = &g_fixture;
    const struct ntasi_sart_replay *replay = &fixture->sleep.replay;

    sleep_fixture(fixture, written, size);
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    aura_sleeps(fixture, true);
    sart_slot(fixture, 3, 0xf0, 0x1234, 0x10);
    fixture->sart_deaf = 1u << 3;
    come_back(fixture, NTASI_ANS_SLEEP_PATH_RTKIT);
    check(replay->refused == (1u << 3) && replay->slot == 3 &&
              replay->found.config == 0xf0 && replay->found.paddr == 0x1234 &&
              replay->found.size == 0x10,
          "R17: the slot that did not take its entry is named with what it reads");
    check(replay->written == INHERITED_SART_ENTRY_COUNT + SHARED_BUFFER_COUNT,
          "R17: the other entries go in and the firmware is started");
    read_back(fixture, written, size, "data reads back with a deaf slot");
}

static void test_sleep_refusals(const uint8_t *written, size_t size)
{
    struct fixture *fixture = &g_fixture;
    struct ntasi_ans_controller idle;
    struct ntasi_ans_sleep sleep;
    enum ntasi_ans_sleep_path path = NTASI_ANS_SLEEP_PATH_NONE;
    unsigned int cc_writes;
    uint32_t cc;

    /* P2 */
    memset(&idle, 0, sizeof(idle));
    memset(&sleep, 0, sizeof(sleep));
    sleep_fixture(fixture, written, size);
    cc_writes = fixture->cc_writes;
    check(ntasi_ans_sleep_park(&sleep, &idle, &fixture->sart, &g_sleep_ops,
                               fixture, SLEEP_POLLS) ==
              NTASI_ANS_SLEEP_ERR_NOT_ENABLED &&
              !sleep.parked && fixture->cc_writes == cc_writes,
          "P2: a controller that never started is not parked");

    /* P7: the firmware is not running: refused before any write. */
    fixture->cpu_control &= ~NTASI_ASC_CPU_CONTROL_START;
    check(park(fixture) == NTASI_ANS_SLEEP_ERR_NOT_RUNNING &&
              !fixture->sleep.parked && fixture->cc_writes == cc_writes,
          "P7: a stopped firmware is not parked");
    fixture->cpu_control |= NTASI_ASC_CPU_CONTROL_START;

    /* R1 */
    check(ntasi_ans_sleep_return(&fixture->sleep, &fixture->sart, &g_sleep_ops,
                                 fixture, &path) ==
              NTASI_ANS_SLEEP_ERR_NOT_PARKED &&
              path == NTASI_ANS_SLEEP_PATH_NONE,
          "R1: no return without a park");

    /* P8 */
    fixture->mailbox_stuck = true;
    check(park(fixture) == NTASI_ANS_SLEEP_ERR_BUSY && !fixture->sleep.parked,
          "P8: a message left in the mailbox refuses the park");
    fixture->mailbox_stuck = false;
    /* A refused park ends in the full stop, which must still work (P4). */
    stop_stack(fixture);

    /* P4 */
    sleep_fixture(fixture, written, size);
    fixture->shn_stuck = true;
    check(park(fixture) == NTASI_ANS_SLEEP_ERR_TIMEOUT && !fixture->sleep.parked,
          "P4: a shutdown that never completes refuses the park");
    check(fixture->sleep.polls == SLEEP_POLLS, "P4: the poll budget bounds the wait");
    check(!fixture->controller.io_queues_created,
          "P4: no admin command goes to the shut-down controller");
    fixture->shn_stuck = false;
    stop_stack(fixture);

    /* P3 */
    sleep_fixture(fixture, written, size);
    fixture->cfs_on_shn = true;
    check(park(fixture) == NTASI_ANS_SLEEP_ERR_FATAL && !fixture->sleep.parked,
          "P3: a fatal status refuses the park");
    fixture->cfs_on_shn = false;

    /* P8: a message arriving as the shutdown completes is answered before the vote. */
    sleep_fixture(fixture, written, size);
    fixture->message_at_shst = true;
    fixture->shn_delay = 2;
    check(park(fixture) == NTASI_ANS_SLEEP_OK,
          "P8: the park answers a late message and succeeds");
    check_aura_accepts(fixture);
    fixture->message_at_shst = false;
    stop_stack(fixture);

    /* P7: the firmware halts during the shutdown. */
    sleep_fixture(fixture, written, size);
    fixture->cpu_stops_on_shn = true;
    check(park(fixture) == NTASI_ANS_SLEEP_ERR_NOT_RUNNING &&
              !fixture->sleep.parked,
          "P7: a firmware that stopped during the shutdown is not parked");
    fixture->cpu_stops_on_shn = false;

    /* P5: every other CC bit is kept. */
    sleep_fixture(fixture, written, size);
    cc = fixture->ans_mmio[NTASI_ANS_REG_CC / 4u];
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    check(fixture->ans_mmio[NTASI_ANS_REG_CC / 4u] ==
              ((cc & ~NTASI_ANS_CC_SHN_MASK) | NTASI_ANS_CC_SHN_MASK),
          "P5: only SHN changed in CC");

    /* R8 */
    ntasi_ans_sleep_forget(&fixture->sleep);
    check(!fixture->sleep.parked &&
              ntasi_ans_sleep_return(&fixture->sleep, &fixture->sart,
                                     &g_sleep_ops, fixture, &path) ==
                  NTASI_ANS_SLEEP_ERR_NOT_PARKED,
          "R8: a forgotten park has no return");
    stop_stack(fixture);
}

static void restart_controller(struct fixture *fixture)
{
    struct ntasi_ans_queue_memory admin;
    struct ntasi_ans_queue_memory io;

    queue_memory(fixture, &admin, &io);
    check(ntasi_ans_controller_start_variant(
              &fixture->controller, &g_ans_ops, fixture->ans_hw, fixture,
              fixture->ans_hw->max_queue_depth, 64, &admin, &io) == 0,
          "P10: the controller starts again in place");
}

/* StorPort's order for a runtime power-down: the power request, the adapter stop, the D0. */
static void test_sleep_adapter_stop(const uint8_t *written, size_t size)
{
    struct fixture *fixture = &g_fixture;
    unsigned int boots, cc_writes, cycle;

    sleep_fixture(fixture, written, size);
    boots = fixture->boots;
    check(!ntasi_ans_sleep_take_stop(&fixture->sleep),
          "R9: a stop without a runtime power-down is a real one");
    for (cycle = 0; cycle < 3; ++cycle) {
        check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
        ntasi_ans_sleep_expect_stop(&fixture->sleep, true);
        cc_writes = fixture->cc_writes;
        check(ntasi_ans_sleep_take_stop(&fixture->sleep) &&
                  fixture->sleep.parked && fixture->cc_writes == cc_writes,
              "R9: the stop of the power-down keeps the park and writes nothing");
        check_aura_accepts(fixture);
        come_back(fixture, NTASI_ANS_SLEEP_PATH_CONTROLLER);
        check(fixture->boots == boots,
              "R9: an idle period costs no firmware start");
        read_back(fixture, written, size, "data reads back after an idle period");
    }

    /* The next stop is a real one: the caller drops the park and stops in full (R8). */
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    ntasi_ans_sleep_expect_stop(&fixture->sleep, true);
    check(ntasi_ans_sleep_take_stop(&fixture->sleep) &&
              !ntasi_ans_sleep_take_stop(&fixture->sleep),
          "R9: one stop per power-down");

    /* What ends the expectation when the stop never came. */
    ntasi_ans_sleep_expect_stop(&fixture->sleep, true);
    come_back(fixture, NTASI_ANS_SLEEP_PATH_CONTROLLER);
    check(!ntasi_ans_sleep_take_stop(&fixture->sleep),
          "R9: a return ends the expectation");
    check(park(fixture) == NTASI_ANS_SLEEP_OK, "the park succeeds");
    ntasi_ans_sleep_expect_stop(&fixture->sleep, true);
    ntasi_ans_sleep_expect_stop(&fixture->sleep, false);
    check(!ntasi_ans_sleep_take_stop(&fixture->sleep),
          "R9: another power request ends the expectation");
    ntasi_ans_sleep_expect_stop(&fixture->sleep, true);
    ntasi_ans_sleep_forget(&fixture->sleep);
    check(!ntasi_ans_sleep_take_stop(&fixture->sleep),
          "R9: a dropped park ends the expectation");
    stop_stack(fixture);
}

static void test_sleep_late_refusal(const uint8_t *written, size_t size)
{
    struct fixture *fixture = &g_fixture;
    unsigned int boots;

    /* Refused before the shutdown: nothing was written, the queues stand. */
    sleep_fixture(fixture, written, size);
    boots = fixture->boots;
    fixture->cpu_control &= ~NTASI_ASC_CPU_CONTROL_START;
    check(park(fixture) == NTASI_ANS_SLEEP_ERR_NOT_RUNNING &&
              !ntasi_ans_sleep_needs_restart(&fixture->sleep, &fixture->controller),
          "P10: an early refusal leaves the controller as it was");
    fixture->cpu_control |= NTASI_ASC_CPU_CONTROL_START;
    read_back(fixture, written, size, "data reads back after an early refusal");

    /* Refused after it: no queues until the controller starts again. */
    fixture->mailbox_stuck = true;
    check(park(fixture) == NTASI_ANS_SLEEP_ERR_BUSY &&
              ntasi_ans_sleep_needs_restart(&fixture->sleep, &fixture->controller),
          "P10: a late refusal asks for a controller start");
    fixture->mailbox_stuck = false;
    restart_controller(fixture);
    check(!ntasi_ans_sleep_needs_restart(&fixture->sleep, &fixture->controller) &&
              fixture->boots == boots,
          "P10: the restart needs no firmware start");
    read_back(fixture, written, size, "data reads back after a late refusal");

    /* A park that stands needs nothing. */
    check(park(fixture) == NTASI_ANS_SLEEP_OK &&
              !ntasi_ans_sleep_needs_restart(&fixture->sleep, &fixture->controller),
          "P10: a park is not a refusal");
    come_back(fixture, NTASI_ANS_SLEEP_PATH_CONTROLLER);
    stop_stack(fixture);
}

static void test_soc_sleep(void)
{
    uint8_t written[2u * DISK_BLOCK_SIZE];
    size_t index;

    for (index = 0; index < sizeof(written); ++index)
        written[index] = (uint8_t)(index * 7u ^ (index >> 8));
    test_sleep_refused_before_aura_stop(written, sizeof(written));
    test_sleep_power_lost(written, sizeof(written));
    test_sleep_power_kept(written, sizeof(written));
    test_sleep_adopted(written, sizeof(written));
    test_sleep_no_return(written, sizeof(written));
    test_sleep_sart_leftovers(written, sizeof(written));
    test_sleep_sart_refused(written, sizeof(written));
    test_sleep_refusals(written, sizeof(written));
    test_sleep_adapter_stop(written, sizeof(written));
    test_sleep_late_refusal(written, sizeof(written));
    puts("apple-ans-e2e: SoC sleep park and return passed");
}

int main(void)
{
    test_sartv3_matches_the_linux_register_contract();
    exercise_profile("T8015 + ASC legacy + SARTv0", &ntasi_ans_hw_t8015,
                     &ntasi_asc_hw_t8015, &ntasi_sart_params_v0);
    exercise_profile("T8103+ + ASC v4 + SARTv2", &ntasi_ans_hw_t8103,
                     &ntasi_asc_hw_v4, &ntasi_sart_params_v2);
    exercise_profile("T6000+ + ASC v4 + SARTv3", &ntasi_ans_hw_t8103,
                     &ntasi_asc_hw_v4, &ntasi_sart_params_v3);
    test_soc_sleep();
    puts("apple-ans-e2e: all supported ANS/SART generations passed");
    return 0;
}
