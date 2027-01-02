/* SPDX-License-Identifier: MIT */

#include "agxw_submit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static unsigned failures;

static void check(int condition, const char *message)
{
    checks++;
    if (!condition) {
        failures++;
        fprintf(stderr, "FAIL: %s\n", message);
    }
}

static size_t build_compute(uint8_t *bytes, size_t capacity,
                            uint16_t render_barrier)
{
    struct ntasi_kmd_uapi_cmd_header header;
    struct ntasi_kmd_uapi_cmd_compute compute;
    size_t total = sizeof(header) + sizeof(compute);

    if (capacity < total)
        return 0u;
    memset(&header, 0, sizeof(header));
    memset(&compute, 0, sizeof(compute));
    header.cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
    header.size = (uint16_t)sizeof(compute);
    header.vdm_barrier = render_barrier;
    header.cdm_barrier = NTASI_KMD_UAPI_BARRIER_NONE;
    compute.cdm_ctrl_stream_base = UINT64_C(0x1500010000);
    compute.cdm_ctrl_stream_end = UINT64_C(0x1500014000);
    memcpy(bytes, &header, sizeof(header));
    memcpy(bytes + sizeof(header), &compute, sizeof(compute));
    return total;
}

struct fence_read_fixture {
    uint64_t addresses[2];
    uint64_t values[2];
    unsigned reads;
    int fail;
};

static int read_fence_value(void *context, uint64_t gpu_va, uint64_t *value)
{
    struct fence_read_fixture *fixture =
        (struct fence_read_fixture *)context;
    unsigned index;

    if (fixture == NULL || value == NULL || fixture->fail)
        return -1;
    for (index = 0u; index < 2u; index++) {
        if (fixture->addresses[index] == gpu_va) {
            fixture->reads++;
            *value = fixture->values[index];
            return 0;
        }
    }
    return -1;
}

static void test_fence_dependencies(void)
{
    struct {
        struct agxw_submit_private_v4 header;
        struct agxw_submit_fence_dependency dependencies[3];
    } packet;
    struct fence_read_fixture fixture;

    memset(&packet, 0, sizeof(packet));
    memset(&fixture, 0, sizeof(fixture));
    packet.header.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V4;
    packet.header.base.struct_size = (uint32_t)sizeof(packet.header);
    packet.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
    packet.header.fence_dependency_count = 3u;
    packet.dependencies[0].current_gpu_va = UINT64_C(0x1500100000);
    packet.dependencies[0].monitored_gpu_va = UINT64_C(0x1500100008);
    packet.dependencies[0].value = 7u;
    packet.dependencies[0].flags = AGXW_SUBMIT_FENCE_WAIT;
    packet.dependencies[1].current_gpu_va = UINT64_C(0x1500104000);
    packet.dependencies[1].monitored_gpu_va = UINT64_C(0x1500104008);
    packet.dependencies[1].value = 11u;
    packet.dependencies[1].flags = AGXW_SUBMIT_FENCE_WAIT;
    packet.dependencies[2].current_gpu_va = UINT64_C(0x1500108000);
    packet.dependencies[2].monitored_gpu_va = UINT64_C(0x1500108008);
    packet.dependencies[2].value = 13u;
    packet.dependencies[2].flags = AGXW_SUBMIT_FENCE_SIGNAL;
    fixture.addresses[0] = packet.dependencies[0].current_gpu_va;
    fixture.addresses[1] = packet.dependencies[1].current_gpu_va;
    fixture.values[0] = 7u;
    fixture.values[1] = 10u;

    check(agxw_submit_fence_waits_ready(
              &packet.header.base, (uint32_t)sizeof(packet),
              read_fence_value, &fixture) == AGXW_SUBMIT_FENCE_PENDING &&
              fixture.reads == 2u,
          "version 4 fence gate stops on the first unsatisfied wait");
    fixture.reads = 0u;
    fixture.values[1] = 11u;
    check(agxw_submit_fence_waits_ready(
              &packet.header.base, (uint32_t)sizeof(packet),
              read_fence_value, &fixture) == AGXW_SUBMIT_FENCE_READY &&
              fixture.reads == 2u,
          "version 4 fence gate ignores the signal suffix");
    fixture.fail = 1;
    check(agxw_submit_fence_waits_ready(
              &packet.header.base, (uint32_t)sizeof(packet),
              read_fence_value, &fixture) == AGXW_SUBMIT_FENCE_ERR_READ,
          "version 4 fence gate fails closed on a GPUVA read error");
    packet.header.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V3;
    packet.header.base.struct_size =
        (uint32_t)sizeof(struct agxw_submit_private_v3);
    ((struct agxw_submit_private_v3 *)&packet.header)->read_range_count = 0u;
    ((struct agxw_submit_private_v3 *)&packet.header)->reserved = 0u;
    check(agxw_submit_fence_waits_ready(
              &packet.header.base,
              (uint32_t)sizeof(struct agxw_submit_private_v3), NULL,
              NULL) == AGXW_SUBMIT_FENCE_READY,
          "version 3 packets are ready inside the ordered context gate");
}

static void test_preflight(void)
{
    uint8_t cmdbuf[512];
    uint8_t private_blob[sizeof(struct agxw_submit_private) +
                         sizeof(struct agxw_sync)];
    struct agxw_submit_private *private_data =
        (struct agxw_submit_private *)private_blob;
    struct agxw_submit_preflight *preflight =
        (struct agxw_submit_preflight *)calloc(1, sizeof(*preflight));
    size_t cmdbuf_size;

    check(preflight != NULL, "preflight storage allocates");
    if (preflight == NULL)
        return;
    memset(private_blob, 0, sizeof(private_blob));
    private_data->version = AGXW_SUBMIT_PRIVATE_VERSION_V2;
    private_data->struct_size = sizeof(*private_data);
    cmdbuf_size = build_compute(cmdbuf, sizeof(cmdbuf), 0u);

    check(agxw_submit_preflight_build(
              cmdbuf, cmdbuf_size, private_data, sizeof(private_blob),
              false, false, preflight) == AGXW_SUBMIT_OK,
          "compute command and WDDM private blob preflight");
    check(preflight->plan.hardware_command_count == 1u &&
              preflight->plan.command_count[2] == 1u,
          "new queue barrier zero is inert");
    check(agxw_submit_preflight_build(
              cmdbuf, cmdbuf_size, private_data, sizeof(private_blob),
              true, false, preflight) == AGXW_SUBMIT_OK &&
              preflight->plan.command_count[2] == 2u &&
              preflight->plan.commands[0].explicit_barrier_mask == 1u,
          "prior render event materializes barrier zero");

    private_data->out_sync_count = 1u;
    check(agxw_submit_preflight_build(
              cmdbuf, cmdbuf_size, private_data, sizeof(private_blob),
              false, false, preflight) == AGXW_SUBMIT_ERR_SYNC &&
              preflight->plan.hardware_command_count == 0u,
          "dxgkrnl output-sync handle is never treated as firmware id");
    private_data->out_sync_count = 0u;
    private_data->result_allocation = 17u;
    check(agxw_submit_preflight_build(
              cmdbuf, cmdbuf_size, private_data, sizeof(private_blob),
              false, false, preflight) == AGXW_SUBMIT_ERR_PRIVATE,
          "unresolved dxgkrnl result allocation is rejected");
    private_data->result_allocation = 0u;
    private_data->in_sync_count = 1u;
    check(agxw_submit_preflight_build(
              cmdbuf, cmdbuf_size, private_data, sizeof(private_blob),
              false, false, preflight) == AGXW_SUBMIT_ERR_PRIVATE,
          "unsupported input dependency fails before planning");
    private_data->in_sync_count = 0u;
    ((struct ntasi_kmd_uapi_cmd_header *)cmdbuf)->size = UINT16_MAX;
    check(agxw_submit_preflight_build(
              cmdbuf, cmdbuf_size, private_data, sizeof(private_blob),
              false, false, preflight) == AGXW_SUBMIT_ERR_PLAN,
          "malformed command stream fails closed");
    free(preflight);
}

static void test_v6_preflight(void)
{
    struct {
        struct agxw_submit_private_v6 header;
        struct agxw_submit_read_range ranges[2];
    } packet = {0};
    uint8_t cmdbuf[512];
    size_t size = build_compute(cmdbuf, sizeof(cmdbuf), 0u);
    struct agxw_submit_preflight *preflight = calloc(1, sizeof(*preflight));
    struct agxw_submit_private *base = &packet.header.base;

    check(preflight != NULL, "v6 preflight storage allocates");
    if (preflight == NULL)
        return;
    base->version = AGXW_SUBMIT_PRIVATE_VERSION_V6;
    base->struct_size = sizeof(packet.header);
    base->flags = AGXW_SUBMIT_READ_SET_COMPLETE |
                  AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE |
                  AGXW_SUBMIT_HOST_WRITES_RELEASED |
                  AGXW_SUBMIT_SYNC_EXPLICIT_CPU_SHADOWS;
    packet.header.read_range_count = 1u;
    packet.header.primary_write_range_count = 1u;
    packet.ranges[0].gpu_va = UINT64_C(0x1500010000);
    packet.ranges[0].length = AGXW_PAGE_SIZE;
    packet.ranges[1].gpu_va = UINT64_C(0x1500000000);
    packet.ranges[1].length = 3u * AGXW_PAGE_SIZE;
    check(agxw_submit_fence_waits_ready(base, sizeof(packet), NULL, NULL) ==
              AGXW_SUBMIT_FENCE_READY &&
          agxw_submit_preflight_build(cmdbuf, size, base, sizeof(packet),
                                      true, false, preflight) == AGXW_SUBMIT_OK &&
          preflight->plan.hardware_command_count == 1u &&
          preflight->plan.commands[0].explicit_barrier_mask == 1u &&
          agxw_submit_private_derived_sync_mode(base) == AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
          "v6 overflow submit keeps its prior render barrier and publishes inputs");
    base->flags ^= AGXW_SUBMIT_PRIMARY_WRITE_SET_COMPLETE | AGXW_SUBMIT_WRITE_SET_COMPLETE;
    check(agxw_submit_fence_waits_ready(base, sizeof(packet), NULL, NULL) ==
              AGXW_SUBMIT_FENCE_ERR_PRIVATE &&
          agxw_submit_preflight_build(cmdbuf, size, base, sizeof(packet),
                                      true, false, preflight) == AGXW_SUBMIT_ERR_PRIVATE &&
          preflight->plan.hardware_command_count == 0u,
          "legacy attachment completeness cannot authorize a v6 primary write");
    free(preflight);
}

struct transaction_fixture {
    struct agxw_submit_preflight *preflight;
    struct ntasi_agx_submission_memory_plan *memory;
    struct ntasi_agx_submission_binding *global;
    struct ntasi_agx_submission_indexed_binding *vm;
    struct ntasi_agx_submission_binding_set *bindings;
    struct ntasi_agx_queue_store *queues;
    struct agxw_submit_transaction *transaction;
    struct ntasi_agx_submission_queue_resources resources;
    struct ntasi_agx_submission_user_timestamps
        timestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    uint32_t vm_count;
};

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static int binding_init(struct ntasi_agx_submission_binding *binding,
                        uint64_t dva, uint64_t size, uint64_t alignment,
                        uint16_t role, uint16_t command_index,
                        uint8_t memory_class, uint8_t lifetime)
{
    uint64_t cpu_alignment = alignment < 0x80u ? 0x80u : alignment;
    uint64_t reserved = align_up(size, cpu_alignment);
    void *cpu;

    if (reserved > SIZE_MAX || cpu_alignment > SIZE_MAX)
        return -1;
    cpu = aligned_alloc((size_t)cpu_alignment, (size_t)reserved);
    if (cpu == NULL)
        return -1;
    memset(binding, 0, sizeof(*binding));
    binding->dva = align_up(dva, alignment);
    binding->reserved_size = reserved;
    binding->size = size;
    binding->cpu_address = (uintptr_t)cpu;
    binding->role = role;
    binding->command_index = command_index;
    binding->memory_class = memory_class;
    binding->lifetime = lifetime;
    memset(cpu, 0, (size_t)reserved);
    return 0;
}

static void transaction_fixture_free(struct transaction_fixture *fixture)
{
    uint32_t i;

    if (fixture == NULL)
        return;
    if (fixture->memory != NULL && fixture->global != NULL) {
        for (i = 0; i < fixture->memory->global_count; i++)
            free((void *)fixture->global[i].cpu_address);
    }
    if (fixture->vm != NULL) {
        for (i = 0; i < fixture->vm_count; i++)
            free((void *)fixture->vm[i].binding.cpu_address);
    }
    free(fixture->preflight);
    free(fixture->memory);
    free(fixture->global);
    free(fixture->vm);
    free(fixture->bindings);
    free(fixture->queues);
    free(fixture->transaction);
    free(fixture);
}

static struct transaction_fixture *transaction_fixture_new(void)
{
    struct transaction_fixture *fixture =
        (struct transaction_fixture *)calloc(1, sizeof(*fixture));
    struct ntasi_agx_submission_memory_options options;
    struct agxw_submit_private private_data;
    uint8_t cmdbuf[512];
    size_t cmdbuf_size;
    uint64_t global_dva = UINT64_C(0x100000000);
    uint64_t vm_dva = UINT64_C(0x200000000);
    uint32_t generation;
    uint32_t i;

    if (fixture == NULL)
        return NULL;
    fixture->preflight = (struct agxw_submit_preflight *)calloc(
        1, sizeof(*fixture->preflight));
    fixture->memory = (struct ntasi_agx_submission_memory_plan *)calloc(
        1, sizeof(*fixture->memory));
    fixture->global = (struct ntasi_agx_submission_binding *)calloc(
        NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS, sizeof(*fixture->global));
    fixture->vm = (struct ntasi_agx_submission_indexed_binding *)calloc(
        NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS, sizeof(*fixture->vm));
    fixture->bindings = (struct ntasi_agx_submission_binding_set *)calloc(
        1, sizeof(*fixture->bindings));
    fixture->queues = (struct ntasi_agx_queue_store *)calloc(
        1, sizeof(*fixture->queues));
    fixture->transaction = (struct agxw_submit_transaction *)calloc(
        1, sizeof(*fixture->transaction));
    if (fixture->preflight == NULL || fixture->memory == NULL ||
        fixture->global == NULL || fixture->vm == NULL ||
        fixture->bindings == NULL || fixture->queues == NULL ||
        fixture->transaction == NULL) {
        transaction_fixture_free(fixture);
        return NULL;
    }

    memset(&private_data, 0, sizeof(private_data));
    private_data.version = AGXW_SUBMIT_PRIVATE_VERSION_V2;
    private_data.struct_size = sizeof(private_data);
    cmdbuf_size = build_compute(cmdbuf, sizeof(cmdbuf), 0u);
    if (agxw_submit_preflight_build(
            cmdbuf, cmdbuf_size, &private_data, sizeof(private_data),
            false, false, fixture->preflight) != AGXW_SUBMIT_OK) {
        transaction_fixture_free(fixture);
        return NULL;
    }
    memset(&options, 0, sizeof(options));
    options.measured_clusters = 2u;
    if (ntasi_agx_submission_memory_plan_build(
            &fixture->preflight->plan, &options, fixture->memory) !=
        NTASI_AGX_SUBMISSION_MEMORY_OK) {
        transaction_fixture_free(fixture);
        return NULL;
    }
    for (i = 0; i < fixture->memory->global_count; i++) {
        const struct ntasi_agx_submission_global_spec *spec =
            &fixture->memory->global[i];

        if (binding_init(
                &fixture->global[i], global_dva, spec->size,
                spec->alignment, spec->role, spec->command_index,
                spec->heap_class, NTASI_AGX_MEMORY_LIFETIME_SUBMISSION) != 0) {
            transaction_fixture_free(fixture);
            return NULL;
        }
        global_dva = fixture->global[i].dva +
                     fixture->global[i].reserved_size + UINT64_C(0x10000);
    }
    for (i = 0; i < fixture->memory->vm_count; i++) {
        const struct ntasi_agx_submission_vm_spec *spec =
            &fixture->memory->vm[i];
        struct ntasi_agx_submission_indexed_binding *indexed;

        if (spec->lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION)
            continue;
        indexed = &fixture->vm[fixture->vm_count++];
        indexed->plan_index = (uint16_t)i;
        if (binding_init(
                &indexed->binding, vm_dva, spec->size, spec->alignment,
                spec->role, spec->command_index, spec->memory_class,
                spec->lifetime) != 0) {
            transaction_fixture_free(fixture);
            return NULL;
        }
        vm_dva = indexed->binding.dva + indexed->binding.reserved_size +
                 UINT64_C(0x10000);
    }
    if (ntasi_agx_submission_binding_set_build(
            fixture->memory, fixture->global,
            fixture->memory->global_count, fixture->vm, fixture->vm_count,
            NULL, fixture->bindings) != NTASI_AGX_SUBMISSION_BINDINGS_OK) {
        transaction_fixture_free(fixture);
        return NULL;
    }

    ntasi_agx_queue_store_init(fixture->queues);
    if (ntasi_agx_queue_create(
            fixture->queues, 7u, NTASI_AGX_G14X_WQ_ENTRY_COUNT,
            &generation) != NTASI_AGX_QUEUE_OK || generation == 0u) {
        transaction_fixture_free(fixture);
        return NULL;
    }
    fixture->resources.queue_id = 7u;
    fixture->resources.firmware_queue_id = 0x1234u;
    fixture->resources.vm_slot = 6u;
    fixture->resources.counter_base = 100u;
    fixture->resources.notifier_dva = UINT64_C(0x500000000);
    fixture->resources.queue_info_dva[2] = UINT64_C(0x500010000);
    fixture->resources.stats_dva[2] = UINT64_C(0x500020000);
    fixture->resources.usc_exec_base = UINT64_C(0x500030000);
    fixture->resources.tvb_block_count = 1u;
    fixture->resources.events.driver_stamps_dva = UINT64_C(0x500040000);
    fixture->resources.events.firmware_stamps_dva = UINT64_C(0x500050000);
    for (i = 0; i < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; i++)
        fixture->scene_slot[i] = UINT32_MAX;
    return fixture;
}

static int transaction_prepare(struct transaction_fixture *fixture)
{
    return agxw_submit_transaction_prepare(
        fixture->queues, 7u, &fixture->preflight->plan, fixture->memory,
        fixture->bindings, &fixture->resources, fixture->timestamps,
        fixture->scene_slot, fixture->transaction);
}

static void test_transaction_lifecycle(void)
{
    struct transaction_fixture *fixture = transaction_fixture_new();

    check(fixture != NULL, "compute transaction fixture allocates");
    if (fixture == NULL)
        return;
    check(agxw_submit_transaction_reserve(
              fixture->queues, 7u,
              fixture->preflight->plan.command_count,
              fixture->preflight->plan.event_count,
              fixture->transaction) == AGXW_SUBMIT_TRANSACTION_OK &&
              fixture->transaction->state ==
                  AGXW_SUBMIT_TRANSACTION_RESERVED &&
              fixture->transaction->reservation.token != 0u,
          "queue reservation can precede render scene/TPC ownership");
    check(agxw_submit_transaction_abort(
              fixture->queues, fixture->transaction, false) ==
              AGXW_SUBMIT_TRANSACTION_OK &&
              fixture->transaction->state == AGXW_SUBMIT_TRANSACTION_EMPTY,
          "reserved transaction aborts before materialization");
    check(transaction_prepare(fixture) == AGXW_SUBMIT_TRANSACTION_OK &&
              fixture->transaction->state ==
                  AGXW_SUBMIT_TRANSACTION_PREPARED &&
              fixture->transaction->reservation.pipe_mask ==
                  NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT &&
              fixture->transaction->shadow.count[2] == 1u,
          "compute reserve, materialize, and shadow compose");
    check(agxw_submit_transaction_arm(
              fixture->queues, fixture->transaction, UINT64_C(0x123),
              false, true) == AGXW_SUBMIT_TRANSACTION_ERR_DURABILITY &&
              fixture->transaction->state ==
                  AGXW_SUBMIT_TRANSACTION_PREPARED,
          "arm requires durable backing");
    check(agxw_submit_transaction_arm(
              fixture->queues, fixture->transaction, UINT64_C(0x123),
              true, false) == AGXW_SUBMIT_TRANSACTION_ERR_DURABILITY &&
              fixture->transaction->state ==
                  AGXW_SUBMIT_TRANSACTION_PREPARED,
          "arm requires scheduler fence ownership");
    check(agxw_submit_transaction_abort(
              fixture->queues, fixture->transaction, false) ==
              AGXW_SUBMIT_TRANSACTION_OK &&
              fixture->transaction->state == AGXW_SUBMIT_TRANSACTION_EMPTY,
          "prepared reservation aborts cleanly");

    check(transaction_prepare(fixture) == AGXW_SUBMIT_TRANSACTION_OK &&
              agxw_submit_transaction_arm(
                  fixture->queues, fixture->transaction, UINT64_C(0x456),
                  true, true) == AGXW_SUBMIT_TRANSACTION_OK &&
              fixture->transaction->state ==
                  AGXW_SUBMIT_TRANSACTION_ARMED &&
              fixture->transaction->submission_fence_id == UINT64_C(0x456),
          "durable backing and fence owner permit arm");
    check(agxw_submit_transaction_abort(
              fixture->queues, fixture->transaction, true) ==
              AGXW_SUBMIT_TRANSACTION_ERR_DURABILITY &&
              fixture->transaction->state == AGXW_SUBMIT_TRANSACTION_ARMED,
          "visible transaction cannot be rolled back");
    check(agxw_submit_transaction_abort(
              fixture->queues, fixture->transaction, false) ==
              AGXW_SUBMIT_TRANSACTION_OK &&
              fixture->transaction->state == AGXW_SUBMIT_TRANSACTION_EMPTY,
          "previsible arm reverses then aborts");

    check(transaction_prepare(fixture) == AGXW_SUBMIT_TRANSACTION_OK &&
              agxw_submit_transaction_arm(
                  fixture->queues, fixture->transaction, UINT64_C(0x789),
                  true, true) == AGXW_SUBMIT_TRANSACTION_OK,
          "third transaction arms for publication gate");
    check(agxw_submit_transaction_publish(
              fixture->queues, fixture->transaction, true, true, false) ==
              AGXW_SUBMIT_TRANSACTION_ERR_DURABILITY &&
              fixture->transaction->state == AGXW_SUBMIT_TRANSACTION_ARMED,
          "publication requires completion interrupt route");
    check(agxw_submit_transaction_publish(
              fixture->queues, fixture->transaction, true, true, true) ==
              AGXW_SUBMIT_TRANSACTION_OK &&
              fixture->transaction->state ==
                  AGXW_SUBMIT_TRANSACTION_PUBLISHED,
          "fully durable transaction crosses irrevocable publish boundary");
    check(agxw_submit_transaction_abort(
              fixture->queues, fixture->transaction, false) ==
              AGXW_SUBMIT_TRANSACTION_ERR_STATE,
          "published transaction is never abortable");
    transaction_fixture_free(fixture);
}

static void test_transaction_failure_atomicity(void)
{
    struct transaction_fixture *fixture = transaction_fixture_new();
    uint64_t usc_exec_base;

    check(fixture != NULL, "failure transaction fixture allocates");
    if (fixture == NULL)
        return;
    usc_exec_base = fixture->resources.usc_exec_base;
    fixture->resources.usc_exec_base = 0u;
    check(transaction_prepare(fixture) ==
              AGXW_SUBMIT_TRANSACTION_ERR_MATERIALIZE &&
              fixture->transaction->state == AGXW_SUBMIT_TRANSACTION_EMPTY,
          "materialize rejection aborts queue reservation");
    fixture->resources.usc_exec_base = usc_exec_base;
    check(transaction_prepare(fixture) == AGXW_SUBMIT_TRANSACTION_OK,
          "queue is immediately reusable after failed materialization");
    check(agxw_submit_transaction_abort(
              fixture->queues, fixture->transaction, false) ==
              AGXW_SUBMIT_TRANSACTION_OK,
          "reused transaction aborts cleanly");
    transaction_fixture_free(fixture);
}

/* FAILURE-MODES-user-present-path.md P1, P4, P9: which packets the
 * user-present handler takes. A taken packet is retired and its DDI result is
 * success; a packet it does not take goes on to the scheduler-packet handler
 * (Paging, ContextSwitch) or the render path, exactly as before. */
static void test_user_present_classify(void)
{
    const uint32_t present = AGXW_SUBMIT_FLAG_PRESENT;
    const uint32_t flip = AGXW_SUBMIT_FLAG_FLIP;
    unsigned mismatches = 0u;

    check(agxw_submit_user_present_classify(present | flip, 0, 0u) ==
              AGXW_USER_PRESENT_EMPTY,
          "user present: Present|Flip with no DMA is taken");
    check(agxw_submit_user_present_classify(present, 0, 0u) ==
              AGXW_USER_PRESENT_EMPTY,
          "user present: Present alone is taken");
    check(agxw_submit_user_present_classify(flip, 0, 0u) ==
              AGXW_USER_PRESENT_EMPTY,
          "user present: Flip without Present (the MPO shape) is taken");
    check(agxw_submit_user_present_classify(AGXW_SUBMIT_FLAG_FLIP_WITH_NO_WAIT, 0, 0u) ==
              AGXW_USER_PRESENT_EMPTY,
          "user present: FlipWithNoWait is taken");
    check(agxw_submit_user_present_classify(AGXW_SUBMIT_FLAG_REDIRECTED_PRESENT, 0, 0u) ==
              AGXW_USER_PRESENT_EMPTY,
          "user present: RedirectedPresent is taken");
    check(agxw_submit_user_present_classify(present | AGXW_SUBMIT_FLAG_RESUBMISSION, 0, 0u) ==
              AGXW_USER_PRESENT_EMPTY,
          "user present: Present|Resubmission is taken");
    check(agxw_submit_user_present_classify(present | AGXW_SUBMIT_FLAG_NULL_RENDERING, 0, 0u) ==
              AGXW_USER_PRESENT_EMPTY,
          "user present: Present|NullRendering is taken");
    check(agxw_submit_user_present_classify(present | UINT32_C(0x80000000), 0, 0u) ==
              AGXW_USER_PRESENT_EMPTY,
          "user present: an unknown high bit beside Present does not change it");
    check(agxw_submit_user_present_classify(present | flip, 0, 4096u) ==
              AGXW_USER_PRESENT_DMA,
          "user present: DMA bytes: taken, nothing executed");
    check(agxw_submit_user_present_classify(AGXW_SUBMIT_FLAG_PAGING | present, 0, 0u) ==
              AGXW_USER_PRESENT_NOT_OURS,
          "user present: Paging|Present stays the scheduler handler's");
    check(agxw_submit_user_present_classify(AGXW_SUBMIT_FLAG_CONTEXT_SWITCH | present, 0, 0u) ==
              AGXW_USER_PRESENT_NOT_OURS,
          "user present: ContextSwitch|Present stays the scheduler handler's");
    check(agxw_submit_user_present_classify(0u, 0, 4096u) == AGXW_USER_PRESENT_NOT_OURS,
          "user present: a render packet (no flags) is not taken");
    check(agxw_submit_user_present_classify(AGXW_SUBMIT_FLAG_NULL_RENDERING |
                                                AGXW_SUBMIT_FLAG_RESUBMISSION, 0, 0u) ==
              AGXW_USER_PRESENT_NOT_OURS,
          "user present: NullRendering|Resubmission without a present bit is not taken");
    check(agxw_submit_user_present_classify(present | flip, 1, 0u) ==
              AGXW_USER_PRESENT_NOT_OURS,
          "user present: a valid GDI context's present is the CDD handler's");
    /* Every combination of the nine WDK bits, on both context kinds, with and
     * without DMA bytes. */
    for (uint32_t flags = 0u; flags < UINT32_C(0x200); flags++) {
        for (int cdd = 0; cdd <= 1; cdd++) {
            for (uint64_t dma = 0u; dma <= 4096u; dma += 4096u) {
                int presentish = (flags & (AGXW_SUBMIT_FLAG_PRESENT |
                                           AGXW_SUBMIT_FLAG_REDIRECTED_PRESENT |
                                           AGXW_SUBMIT_FLAG_FLIP |
                                           AGXW_SUBMIT_FLAG_FLIP_WITH_NO_WAIT)) != 0u;
                int scheduler = (flags & (AGXW_SUBMIT_FLAG_PAGING |
                                          AGXW_SUBMIT_FLAG_CONTEXT_SWITCH)) != 0u;
                uint32_t want = (!presentish || scheduler || cdd)
                                    ? AGXW_USER_PRESENT_NOT_OURS
                                    : (dma != 0u ? AGXW_USER_PRESENT_DMA
                                                 : AGXW_USER_PRESENT_EMPTY);
                if (agxw_submit_user_present_classify(flags, cdd, dma) != want)
                    mismatches++;
            }
        }
    }
    check(mismatches == 0u,
          "user present: all 2048 flag, context and DMA combinations classify as ruled");
}

int main(void)
{
    test_fence_dependencies();
    test_preflight();
    test_v6_preflight();
    test_transaction_lifecycle();
    test_transaction_failure_atomicity();
    test_user_present_classify();
    printf("AgxwSubmitTests: %u checks, %u failures\n", checks, failures);
    return failures == 0u ? 0 : 1;
}
