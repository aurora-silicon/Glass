/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayTransactionCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-display-transaction: FAIL: %s\n", what);
        exit(1);
    }
}

static struct asi_disp_transaction_request request(
    uint32_t token, uint32_t origin, int report)
{
    struct asi_disp_transaction_request value;

    memset(&value, 0, sizeof(value));
    value.surface_token = token + 0x1000u;
    value.device_address = ((uint64_t)token + 1u) << 14;
    value.stride = 12096u;
    value.width = 3024u;
    value.height = 1964u;
    value.host_token = token;
    value.origin = origin;
    value.report_completion = report ? 1u : 0u;
    return value;
}

static void test_single_owner_fifo(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_request one = request(1u, 6u, 1);
    struct asi_disp_transaction_request two = request(2u, 6u, 1);
    struct asi_disp_transaction_request three = request(3u, 5u, 0);
    struct asi_disp_transaction_request next;
    enum asi_disp_transaction_submit_result result;
    uint64_t aux_generation;
    bool has_next;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "init");
    check(asi_disp_transaction_submit(&core, &one, false, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_START,
          "first primary owns the command context");
    two.l10r = true;
    two.pq = true;
    check(asi_disp_transaction_submit(&core, &two, false, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_QUEUED,
          "second primary waits instead of overlapping");
    check(asi_disp_transaction_submit(&core, &three, false, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_QUEUED,
          "FIFO accepts another independent primary");
    check(asi_disp_transaction_queue_count(&core) == 2u,
          "two primaries are queued");

    check(asi_disp_transaction_finish(&core, 0u, true, true, &next,
                                      &aux_generation, &has_next) ==
              ASI_DISP_TRANSACTION_OK &&
              has_next && next.host_token == 2u,
          "first finish starts the FIFO head");
    check(next.l10r && next.pq, "queued HDR frame retains its own encoding");
    check(asi_disp_transaction_finish(&core, 0u, true, true, &next,
                                      &aux_generation, &has_next) ==
              ASI_DISP_TRANSACTION_OK &&
              has_next && next.host_token == 3u,
          "second finish preserves FIFO order");
    check(!next.l10r && !next.pq, "following BGRA frame does not inherit HDR");
    check(asi_disp_transaction_finish(&core, 0u, true, true, &next,
                                      &aux_generation, &has_next) ==
              ASI_DISP_TRANSACTION_OK &&
              !has_next && core.command_active == 0u,
          "last finish makes the command channel idle");
}

static void test_aux_coalescing(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_request primary = request(10u, 6u, 1);
    struct asi_disp_transaction_request cursor = request(11u, 3u, 0);
    struct asi_disp_transaction_request brightness = request(12u, 2u, 0);
    struct asi_disp_transaction_request next;
    enum asi_disp_transaction_submit_result result;
    uint64_t cursor_generation;
    uint64_t brightness_generation;
    uint64_t next_generation;
    bool has_next;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "aux init");
    check(asi_disp_transaction_submit(&core, &primary, false, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_START,
          "primary starts before auxiliary updates");
    cursor_generation = asi_disp_transaction_note_aux(&core, 3u);
    check(cursor_generation != 0u &&
              asi_disp_transaction_submit(&core, &cursor, true, &result) ==
                  ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_COALESCED,
          "cursor update coalesces behind active command");
    brightness_generation = asi_disp_transaction_note_aux(&core, 2u);
    check(brightness_generation > cursor_generation &&
              asi_disp_transaction_submit(&core, &brightness, true, &result) ==
                  ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_COALESCED,
          "newer brightness state replaces pending auxiliary generation");

    check(asi_disp_transaction_finish(&core, cursor_generation, true, true,
                                      &next, &next_generation, &has_next) ==
              ASI_DISP_TRANSACTION_OK &&
              has_next && next.host_token == 0u &&
              next.origin == 2u && next.use_current_surface != 0u &&
              next_generation == brightness_generation,
          "stale active snapshot schedules one latest-state auxiliary swap");
    check(asi_disp_transaction_finish(&core, brightness_generation, true, true,
                                      &next, &next_generation, &has_next) ==
              ASI_DISP_TRANSACTION_OK &&
              !has_next && core.pending_aux_generation == 0u,
          "accepted latest snapshot clears auxiliary dirtiness");
}

static void test_primary_absorbs_aux(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_request active = request(20u, 6u, 1);
    struct asi_disp_transaction_request queued = request(21u, 6u, 1);
    struct asi_disp_transaction_request aux = request(22u, 3u, 0);
    struct asi_disp_transaction_request next;
    enum asi_disp_transaction_submit_result result;
    uint64_t generation;
    uint64_t next_generation;
    bool has_next;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "absorb init");
    check(asi_disp_transaction_submit(&core, &active, false, &result) ==
              ASI_DISP_TRANSACTION_OK,
          "absorb active");
    check(asi_disp_transaction_submit(&core, &queued, false, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_QUEUED,
          "absorb queued primary");
    generation = asi_disp_transaction_note_aux(&core, 3u);
    check(asi_disp_transaction_submit(&core, &aux, true, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_COALESCED,
          "aux waits for queued primary");
    check(asi_disp_transaction_finish(&core, 0u, true, true, &next,
                                      &next_generation, &has_next) ==
              ASI_DISP_TRANSACTION_OK &&
              has_next && next.host_token == 21u &&
              next_generation == generation,
          "queued primary has priority and captures latest plane state");
    check(asi_disp_transaction_finish(&core, generation, true, true, &next,
                                      &next_generation, &has_next) ==
              ASI_DISP_TRANSACTION_OK &&
              !has_next,
          "accepted queued primary absorbs auxiliary update");
}

static void test_rejected_aux_generation_retirement(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_request cursor = request(30u, 3u, 0);
    struct asi_disp_transaction_request next;
    enum asi_disp_transaction_submit_result result;
    uint64_t rejected_generation;
    uint64_t newer_generation;
    uint64_t next_generation;
    bool has_next;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "reject exact init");
    rejected_generation = asi_disp_transaction_note_aux(&core, 3u);
    check(asi_disp_transaction_submit(&core, &cursor, true, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_START,
          "reject exact starts auxiliary command");
    check(asi_disp_transaction_finish(
              &core, rejected_generation, false, true, &next,
              &next_generation, &has_next) == ASI_DISP_TRANSACTION_OK &&
              !has_next && core.pending_aux_generation == 0u,
          "rejected exact generation is not retried forever");

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "reject stale init");
    rejected_generation = asi_disp_transaction_note_aux(&core, 3u);
    check(asi_disp_transaction_submit(&core, &cursor, true, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_START,
          "reject stale starts auxiliary command");
    newer_generation = asi_disp_transaction_note_aux(&core, 3u);
    check(asi_disp_transaction_submit(&core, &cursor, true, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_COALESCED,
          "newer auxiliary state coalesces behind rejected command");
    check(asi_disp_transaction_finish(
              &core, rejected_generation, false, true, &next,
              &next_generation, &has_next) == ASI_DISP_TRANSACTION_OK &&
              has_next && next_generation == newer_generation &&
              core.command_active != 0u,
          "rejection preserves and starts only the newer generation");
}

static void test_brightness_to_v3_command_and_d589_lifetimes_split(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_request brightness = request(12u, 2u, 0);
    struct asi_disp_transaction_request present = request(13u, 6u, 1);
    struct asi_disp_transaction_request next;
    struct asi_disp_transaction_token_owner owner;
    enum asi_disp_transaction_submit_result result;
    uint64_t next_generation;
    bool has_next;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "0.1.782 replay init");
    check(asi_disp_transaction_token_claim(
              &core, 12u, brightness.surface_token, 2u, false) ==
              ASI_DISP_TRANSACTION_OK &&
              asi_disp_transaction_submit(
                  &core, &brightness, true, &result) ==
                  ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_START,
          "brightness owns the one command chain");
    check(asi_disp_transaction_token_bind(&core, 12u, 26u) ==
              ASI_DISP_TRANSACTION_OK,
          "brightness retains D589 identity");
    check(asi_disp_transaction_token_claim(
              &core, 13u, present.surface_token, 6u, true) ==
              ASI_DISP_TRANSACTION_OK &&
              asi_disp_transaction_submit(
                  &core, &present, false, &result) ==
                  ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_QUEUED,
          "V3 waits instead of overwriting brightness");
    check(asi_disp_transaction_finish(
              &core, 0u, true, true, &next, &next_generation,
              &has_next) == ASI_DISP_TRANSACTION_OK &&
              has_next && next.host_token == 13u,
          "brightness A408 ACK releases command ownership to V3");
    check(asi_disp_transaction_token_count(&core) == 2u &&
              asi_disp_transaction_token_bind(&core, 13u, 27u) ==
                  ASI_DISP_TRANSACTION_OK,
          "both physical lifetimes coexist after command handoff");
    check(asi_disp_transaction_token_take(&core, 27u, &owner) ==
              ASI_DISP_TRANSACTION_OK && owner.host_token == 13u &&
              owner.report_completion != 0u,
          "V3 D589 resolves even when it arrives first");
    check(asi_disp_transaction_token_take(&core, 26u, &owner) ==
              ASI_DISP_TRANSACTION_OK && owner.host_token == 12u &&
              owner.report_completion == 0u,
              "brightness D589 stays internal and resolves independently");
}

static void test_fifo_wraparound(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_request value;
    struct asi_disp_transaction_request next;
    enum asi_disp_transaction_submit_result result;
    uint64_t aux_generation;
    uint32_t i;
    bool has_next;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "wrap init");
    value = request(1u, 6u, 1);
    check(asi_disp_transaction_submit(&core, &value, false, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              result == ASI_DISP_TRANSACTION_START,
          "wrap active owner");
    for (i = 0u; i < ASI_DISP_TRANSACTION_QUEUE_CAPACITY; i++) {
        value = request(2u + i, 6u, 1);
        check(asi_disp_transaction_submit(&core, &value, false, &result) ==
                  ASI_DISP_TRANSACTION_OK &&
                  result == ASI_DISP_TRANSACTION_QUEUED,
              "wrap initial FIFO fill");
    }

    for (i = 0u; i < 2u * ASI_DISP_TRANSACTION_QUEUE_CAPACITY; i++) {
        check(asi_disp_transaction_finish(
                  &core, 0u, true, true, &next, &aux_generation,
                  &has_next) == ASI_DISP_TRANSACTION_OK &&
                  has_next && next.host_token == 2u + i,
              "wrap dequeue preserves FIFO order");
        value = request(
            2u + ASI_DISP_TRANSACTION_QUEUE_CAPACITY + i, 6u, 1);
        check(asi_disp_transaction_submit(&core, &value, false, &result) ==
                  ASI_DISP_TRANSACTION_OK &&
                  result == ASI_DISP_TRANSACTION_QUEUED,
              "wrap refill reuses the released ring slot");
    }

    for (i = 0u; i < ASI_DISP_TRANSACTION_QUEUE_CAPACITY; i++) {
        check(asi_disp_transaction_finish(
                  &core, 0u, true, true, &next, &aux_generation,
                  &has_next) == ASI_DISP_TRANSACTION_OK &&
                  has_next &&
                  next.host_token ==
                      2u + 2u * ASI_DISP_TRANSACTION_QUEUE_CAPACITY + i,
              "wrap drain preserves replacement order");
    }
    check(asi_disp_transaction_finish(
              &core, 0u, true, true, &next, &aux_generation,
              &has_next) == ASI_DISP_TRANSACTION_OK &&
              !has_next && core.command_active == 0u,
          "wrap drain releases the final command owner");
}

static void test_queue_capacity(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_request value;
    enum asi_disp_transaction_submit_result result;
    uint32_t i;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "capacity init");
    value = request(100u, 6u, 1);
    check(asi_disp_transaction_submit(&core, &value, false, &result) ==
              ASI_DISP_TRANSACTION_OK,
          "capacity active");
    for (i = 0u; i < ASI_DISP_TRANSACTION_QUEUE_CAPACITY; i++) {
        value = request(101u + i, 6u, 1);
        check(asi_disp_transaction_submit(&core, &value, false, &result) ==
                  ASI_DISP_TRANSACTION_OK &&
                  result == ASI_DISP_TRANSACTION_QUEUED,
              "fill primary FIFO");
    }
    value = request(200u, 6u, 1);
    check(asi_disp_transaction_submit(&core, &value, false, &result) ==
              ASI_DISP_TRANSACTION_ERR_FULL,
          "full FIFO rejects without overwriting an owner");
}

static void test_close_preserves_bound_owners(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_request active = request(300u, 6u, 1);
    struct asi_disp_transaction_request queued = request(301u, 6u, 1);
    struct asi_disp_transaction_token_owner owner;
    enum asi_disp_transaction_submit_result result;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "close init");
    check(asi_disp_transaction_token_claim(
              &core, 300u, 0x30000u, 6u, true) ==
              ASI_DISP_TRANSACTION_OK &&
              asi_disp_transaction_token_bind(&core, 300u, 30u) ==
                  ASI_DISP_TRANSACTION_OK,
          "close bound owner");
    check(asi_disp_transaction_token_set_cursors(
              &core, 300u, 0xabc000u, 0xdef000u) ==
              ASI_DISP_TRANSACTION_OK,
          "bound owner pins previous and next cursor bytes");
    check(asi_disp_transaction_token_claim(
              &core, 301u, 0x30100u, 6u, true) ==
              ASI_DISP_TRANSACTION_OK,
          "close queued owner");
    check(asi_disp_transaction_submit(&core, &active, false, &result) ==
              ASI_DISP_TRANSACTION_OK &&
              asi_disp_transaction_submit(&core, &queued, false, &result) ==
                  ASI_DISP_TRANSACTION_OK,
          "close active and queued requests");

    asi_disp_transaction_close(&core);
    check(core.command_active == 0u &&
              asi_disp_transaction_queue_count(&core) == 0u,
          "close stops command admission");
    check(asi_disp_transaction_token_count(&core) == 2u &&
              asi_disp_transaction_cursor_claimed(&core, 0xabc000u) &&
              asi_disp_transaction_cursor_claimed(&core, 0xdef000u),
          "close retains exact firmware and cursor ownership");
    check(asi_disp_transaction_release_cursor_ownership(&core) == 1u &&
              asi_disp_transaction_token_count(&core) == 2u &&
              !asi_disp_transaction_cursor_claimed(&core, 0xabc000u) &&
              !asi_disp_transaction_cursor_claimed(&core, 0xdef000u) &&
              asi_disp_transaction_surface_claimed(&core, 0x30000u) &&
              asi_disp_transaction_surface_claimed(&core, 0x30100u),
          "panel-off releases only cursor images and preserves both surfaces");
    check(asi_disp_transaction_release_cursor_ownership(&core) == 0u,
          "repeated cursor retirement is idempotent");
    check(asi_disp_transaction_token_take_unbound(&core, &owner) ==
              ASI_DISP_TRANSACTION_OK && owner.host_token == 301u,
          "close drains never-issued owner separately");
    check(asi_disp_transaction_token_take_unbound(&core, &owner) ==
              ASI_DISP_TRANSACTION_ERR_NOT_FOUND &&
              asi_disp_transaction_token_count(&core) == 1u,
          "bound owner survives unbound drain");
    check(asi_disp_transaction_token_take(&core, 30u, &owner) ==
              ASI_DISP_TRANSACTION_OK && owner.host_token == 300u,
          "exact terminal event releases bound owner");
    check(!asi_disp_transaction_cursor_claimed(&core, 0xabc000u) &&
              !asi_disp_transaction_cursor_claimed(&core, 0xdef000u),
          "terminal event preserves retired cursor ownership");
    check(asi_disp_transaction_token_take_any(&core, &owner) ==
              ASI_DISP_TRANSACTION_ERR_NOT_FOUND,
          "take-any reports a fully drained barrier");
}

static void test_token_lifetime(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_token_owner owner;
    uint32_t i;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "token init");
    check(asi_disp_transaction_token_claim(
              &core, 12u, 0x12000u, 2u, false) ==
              ASI_DISP_TRANSACTION_OK,
          "claim auxiliary ownership before A407");
    check(asi_disp_transaction_token_claim(
              &core, 13u, 0x13000u, 6u, true) ==
              ASI_DISP_TRANSACTION_OK,
          "claim Windows ownership before A407");
    check(asi_disp_transaction_surface_claimed(&core, 0x12000u) &&
              asi_disp_transaction_surface_claimed(&core, 0x13000u),
          "queued and command-stage surfaces cannot retire");
    check(asi_disp_transaction_token_bind(&core, 12u, 26u) ==
              ASI_DISP_TRANSACTION_OK,
          "bind auxiliary firmware id into its claimed slot");
    check(asi_disp_transaction_token_bind(&core, 13u, 27u) ==
              ASI_DISP_TRANSACTION_OK,
          "bind Windows firmware id into its claimed slot");
    check(asi_disp_transaction_token_count(&core) == 2u,
          "two D589 lifetimes coexist after A408 ACK");
    check(asi_disp_transaction_token_take(&core, 27u, &owner) ==
              ASI_DISP_TRANSACTION_OK &&
              owner.host_token == 13u && owner.origin == 6u &&
              owner.report_completion != 0u &&
              owner.surface_token == 0x13000u,
          "out-of-order D589 resolves the exact Windows token");
    check(!asi_disp_transaction_surface_claimed(&core, 0x13000u),
          "terminal D589 releases its surface ownership claim");
    check(asi_disp_transaction_token_take(&core, 26u, &owner) ==
              ASI_DISP_TRANSACTION_OK &&
              owner.host_token == 12u && owner.origin == 2u &&
              owner.report_completion == 0u,
          "auxiliary D589 remains completion-silent");
    check(asi_disp_transaction_token_take(&core, 27u, &owner) ==
              ASI_DISP_TRANSACTION_ERR_NOT_FOUND,
          "duplicate terminal event cannot reuse consumed ownership");

    for (i = 0u; i < ASI_DISP_TRANSACTION_TOKEN_CAPACITY; i++) {
        check(asi_disp_transaction_token_claim(
                  &core, 200u + i, 0x20000u + i, 6u, true) ==
                  ASI_DISP_TRANSACTION_OK,
              "fill token table");
    }
    check(asi_disp_transaction_token_claim(
              &core, 999u, 0x99900u, 6u, true) ==
              ASI_DISP_TRANSACTION_ERR_FULL,
          "token table fails closed at exact capacity");
}

static void test_pre_wire_release(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_token_owner owner;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "pre-wire init");
    check(asi_disp_transaction_token_claim(
              &core, 40u, 0x40000u, 6u, true) ==
              ASI_DISP_TRANSACTION_OK,
          "claim queued present");
    check(asi_disp_transaction_token_release_host(&core, 40u, &owner) ==
              ASI_DISP_TRANSACTION_OK &&
              owner.dcp_id == 0u && owner.host_token == 40u,
          "A407 failure releases an unbound host-token claim");
    check(!asi_disp_transaction_surface_claimed(&core, 0x40000u),
          "failed pre-wire present no longer pins its surface");
}

static void test_invalid_transitions(void)
{
    struct asi_disp_transaction_core core;
    struct asi_disp_transaction_request next;
    uint64_t generation;
    bool has_next;

    check(asi_disp_transaction_init(&core) == ASI_DISP_TRANSACTION_OK,
          "invalid init");
    check(asi_disp_transaction_finish(&core, 0u, true, true, &next,
                                      &generation, &has_next) ==
              ASI_DISP_TRANSACTION_ERR_STATE,
          "idle command context cannot be finished twice");
    check(asi_disp_transaction_note_aux(&core, 0u) == 0u,
          "origin zero cannot create auxiliary work");
    check(asi_disp_transaction_token_claim(&core, 0u, 1u, 6u, true) ==
              ASI_DISP_TRANSACTION_ERR_ARGUMENT,
          "host token zero is not an ownership claim");
}

int main(void)
{
    test_single_owner_fifo();
    test_aux_coalescing();
    test_primary_absorbs_aux();
    test_rejected_aux_generation_retirement();
    test_brightness_to_v3_command_and_d589_lifetimes_split();
    test_fifo_wraparound();
    test_queue_capacity();
    test_close_preserves_bound_owners();
    test_token_lifetime();
    test_pre_wire_release();
    test_invalid_transitions();
    printf("apple-display-transaction: OK\n");
    return 0;
}
