/* SPDX-License-Identifier: MIT */
#include "../AppleNvmeHibernateCore.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Follow a boot policy through StorPort's live -> dump handoff to actual
 * block admission. The ESP must remain writable during a normal boot. */
static void check_hibernate_handoff(void)
{
    const char *args = "profile=modern;sart=3;hiber=1;hiber_ranges=1000-5999";
    struct ntasi_apple_nvme_scsi_policy live, argument, out;
    struct ntasi_apple_nvme_dump_context ctx;
    enum ntasi_apple_nvme_dump_fence_source source;
    bool opt_in;
    const uint8_t modes[] = { NTASI_APPLE_NVME_DUMP_MODE_HIBER,
                              NTASI_APPLE_NVME_DUMP_MODE_RESUME };
    const char *bad[] = {
        "hiber_ranges=", "hiber_ranges=2-1", "hiber_ranges=1-2,",
        "hiber_ranges=1-2,8-9", "hiber_ranges=1-2;hiber_ranges=3-4",
        "hiber_ranges=1-18446744073709551616",
        "write_ranges=1-2;hiber_ranges=1-9", "readonly=1;hiber_ranges=1-9"
    };

    assert(!ntasi_apple_nvme_dump_context_seal_ex(
        NULL, NULL, true, 3u, NTASI_APPLE_NVME_DUMP_HW_T603X, 0x8142u, args));
    assert(!ntasi_apple_nvme_dump_context_seal(NULL, NULL, true, args));

    assert(ntasi_apple_nvme_scsi_policy_init(&live, args, false) == 0);
    assert(ntasi_apple_nvme_dump_context_seal_ex(
        &ctx, &live, true, 3u /* ModernSart3 */,
        NTASI_APPLE_NVME_DUMP_HW_T603X, 0x8142u, args));
    assert(ntasi_apple_nvme_dump_context_valid(&ctx));
    assert(ctx.version == NTASI_APPLE_NVME_DUMP_CONTEXT_VERSION);
    assert(ctx.profile == 3u);
    assert(ctx.hw_layout_id == NTASI_APPLE_NVME_DUMP_HW_T603X);
    assert(ctx.chip_id == 0x8142u);
    assert(ctx.flags == (NTASI_APPLE_NVME_DUMP_CONTEXT_FLAG_HIBER |
                         NTASI_APPLE_NVME_DUMP_CONTEXT_FLAG_S4_ONLY));
    assert(ntasi_apple_nvme_scsi_policy_io_allowed(&live, true, 200, 1, 8000));
    assert(ntasi_apple_nvme_scsi_policy_io_allowed(&live, true, 6000, 1, 8000));
    assert(ntasi_apple_nvme_scsi_policy_init(&argument, NULL, false) == 0);
    assert(ntasi_apple_nvme_dump_policy_select(NTASI_APPLE_NVME_DUMP_MODE_CRASH,
        &argument, false, &ctx, &out, &source, &opt_in) == 0);
    assert(source == NTASI_APPLE_NVME_DUMP_FENCE_NONE && !opt_in);
    assert(ctx.profile == 3u && ctx.hw_layout_id == NTASI_APPLE_NVME_DUMP_HW_T603X &&
           ctx.chip_id == 0x8142u);
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        assert(ntasi_apple_nvme_dump_policy_select(modes[i], &argument, false,
            &ctx, &out, &source, &opt_in) == 0);
        assert(opt_in && source == NTASI_APPLE_NVME_DUMP_FENCE_CONTEXT);
        assert(!ntasi_apple_nvme_scsi_policy_io_allowed(&out, true, 200, 1, 8000));
        assert(ntasi_apple_nvme_scsi_policy_io_allowed(&out, true, 1000, 5000, 8000));
        assert(!ntasi_apple_nvme_scsi_policy_io_allowed(&out, true, 5999, 2, 8000));
        assert(!ntasi_apple_nvme_scsi_policy_io_allowed(&out, true, 6000, 1, 8000));
    }
    assert(ntasi_apple_nvme_scsi_policy_hiber_ranges(&argument, args));
    /* Matching dump-copy hiber_ranges confirms the sealed S4 fence. */
    assert(ntasi_apple_nvme_dump_policy_select(modes[0], &argument, true,
        &ctx, &out, &source, &opt_in) == 0);
    assert(opt_in && source == NTASI_APPLE_NVME_DUMP_FENCE_ARGUMENTS);
    assert(ntasi_apple_nvme_dump_policy_select(modes[0], &argument, false,
        NULL, &out, &source, &opt_in) == NTASI_APPLE_NVME_DUMP_POLICY_ERR_NOT_OPTED_IN);
    assert(ntasi_apple_nvme_dump_policy_select(modes[0], &argument, true,
        NULL, &out, &source, &opt_in) == 0);
    assert(!ntasi_apple_nvme_scsi_policy_io_allowed(&out, true, 999, 1, 8000));
    argument.write_ranges[0].first_lba = 1;
    assert(ntasi_apple_nvme_dump_policy_select(modes[0], &argument, true,
        &ctx, &out, &source, &opt_in) < 0);

    /* NULL live policy with hiber_ranges still marks context S4-only. */
    assert(ntasi_apple_nvme_dump_context_seal_ex(
        &ctx, NULL, true, 3u, NTASI_APPLE_NVME_DUMP_HW_T8152, 0x8152u, args));
    assert(ntasi_apple_nvme_dump_context_valid(&ctx));
    assert((ctx.flags & NTASI_APPLE_NVME_DUMP_CONTEXT_FLAG_S4_ONLY) != 0u);
    assert(ctx.policy.write_range_count == 1u &&
           ctx.policy.write_ranges[0].first_lba == 1000u &&
           ctx.policy.write_ranges[0].last_lba == 5999u);

    /* Invalid or conflicting hiber_ranges fail sealing; live fallback re-seals
     * with hiber_opt_in=false, arguments=NULL so v2 hardware metadata stays
     * published for crash dumps while HIBER/RESUME stays refused. */
    assert(ntasi_apple_nvme_scsi_policy_init(&argument, NULL, false) == 0);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        assert(ntasi_apple_nvme_scsi_policy_init(&live, bad[i], false) == 0);
        assert(!ntasi_apple_nvme_dump_context_seal_ex(
            &ctx, &live, true, 3u, NTASI_APPLE_NVME_DUMP_HW_T603X, 0x8142u, bad[i]));
        assert(!ntasi_apple_nvme_dump_context_valid(&ctx));
        assert(ntasi_apple_nvme_dump_context_seal_ex(
            &ctx, &live, false, 3u, NTASI_APPLE_NVME_DUMP_HW_T603X, 0x8142u, NULL));
        assert(ntasi_apple_nvme_dump_context_valid(&ctx));
        assert(ctx.version == NTASI_APPLE_NVME_DUMP_CONTEXT_VERSION);
        assert(ctx.profile == 3u &&
               ctx.hw_layout_id == NTASI_APPLE_NVME_DUMP_HW_T603X &&
               ctx.chip_id == 0x8142u);
        assert(ctx.flags == 0u);
        assert(ntasi_apple_nvme_dump_policy_select(NTASI_APPLE_NVME_DUMP_MODE_HIBER,
            &argument, false, &ctx, &out, &source, &opt_in) ==
            NTASI_APPLE_NVME_DUMP_POLICY_ERR_NOT_OPTED_IN);
        assert(ntasi_apple_nvme_dump_policy_select(NTASI_APPLE_NVME_DUMP_MODE_CRASH,
            &argument, false, &ctx, &out, &source, &opt_in) ==
            NTASI_APPLE_NVME_DUMP_POLICY_OK);
        assert(!opt_in && source == NTASI_APPLE_NVME_DUMP_FENCE_NONE);
    }
    /* When hiber_opt_in is false, malformed hiber_ranges tokens are ignored. */
    assert(ntasi_apple_nvme_scsi_policy_init(&live, "profile=modern;hiber_ranges=2-1", false) == 0);
    assert(ntasi_apple_nvme_dump_context_seal_ex(
        &ctx, &live, false, 2u, NTASI_APPLE_NVME_DUMP_HW_T8103, 0x8103u,
        "profile=modern;hiber_ranges=2-1"));
    assert(ntasi_apple_nvme_dump_context_valid(&ctx));
    assert(ctx.flags == 0u && ctx.policy.write_range_count == 0u);

    assert(ntasi_apple_nvme_scsi_policy_init(&live, "write_ranges=10-99", false) == 0);
    assert(ntasi_apple_nvme_dump_context_seal(&ctx, &live, true, "write_ranges=10-99"));
    assert((ctx.flags & NTASI_APPLE_NVME_DUMP_CONTEXT_FLAG_S4_ONLY) == 0u);
    assert(!ntasi_apple_nvme_scsi_policy_io_allowed(&live, true, 100, 1, 8000));
    assert(ctx.policy.write_range_count == 1 && ctx.policy.write_ranges[0].last_lba == 99);
}

int main(void)
{
    struct ntasi_apple_nvme_scsi_policy arg_pol, live_pol, out_pol;
    struct ntasi_apple_nvme_dump_context ctx;
    enum ntasi_apple_nvme_dump_fence_source src = NTASI_APPLE_NVME_DUMP_FENCE_NONE;
    bool opt_in = false;

    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_NONE) == NTASI_APPLE_NVME_DUMP_CLASS_LIVE);
    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_CRASH) == NTASI_APPLE_NVME_DUMP_CLASS_IO);
    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_HIBER) == NTASI_APPLE_NVME_DUMP_CLASS_IO);
    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_RESUME) == NTASI_APPLE_NVME_DUMP_CLASS_IO);
    assert(ntasi_apple_nvme_dump_classify(NTASI_APPLE_NVME_DUMP_MODE_MARK_MEMORY) == NTASI_APPLE_NVME_DUMP_CLASS_MARK_MEMORY);
    assert(ntasi_apple_nvme_dump_classify(99u) == NTASI_APPLE_NVME_DUMP_CLASS_UNSUPPORTED);

    assert(ntasi_apple_nvme_hiber_opt_in("hiber=1"));
    assert(ntasi_apple_nvme_hiber_opt_in("profile=t8142;hiber=1;write_ranges=100+200"));
    assert(!ntasi_apple_nvme_hiber_opt_in("hiber=0"));
    assert(!ntasi_apple_nvme_hiber_opt_in("myhiber=1"));

    check_hibernate_handoff();

    /* Sealed dump context round-trip + corruption detection */
    memset(&live_pol, 0, sizeof(live_pol));
    live_pol.write_range_count = 1u;
    live_pol.write_ranges[0].first_lba = 1000u;
    live_pol.write_ranges[0].last_lba = 5999u;
    assert(ntasi_apple_nvme_dump_context_seal(&ctx, &live_pol, true, NULL));
    assert(ntasi_apple_nvme_dump_context_valid(&ctx));
    ctx.policy.write_ranges[0].first_lba ^= 1u;
    assert(!ntasi_apple_nvme_dump_context_valid(&ctx));
    ctx.policy.write_ranges[0].first_lba ^= 1u;
    assert(ntasi_apple_nvme_dump_context_valid(&ctx));

    /* Extended seal persists profile/hw_layout_id/chip_id even without hiber opt-in,
     * while still refusing HIBER/RESUME when hiber_opt_in is false. */
    struct ntasi_apple_nvme_dump_context crash_ctx;
    assert(ntasi_apple_nvme_dump_context_seal_ex(
        &crash_ctx, &live_pol, false, 2u /* ModernSart2 */,
        NTASI_APPLE_NVME_DUMP_HW_T603X, 0x8103u, NULL));
    assert(ntasi_apple_nvme_dump_context_valid(&crash_ctx));
    assert(crash_ctx.profile == 2u);
    assert(crash_ctx.hw_layout_id == NTASI_APPLE_NVME_DUMP_HW_T603X);
    assert(crash_ctx.chip_id == 0x8103u);
    crash_ctx.profile ^= 1u;
    assert(!ntasi_apple_nvme_dump_context_valid(&crash_ctx));
    crash_ctx.profile ^= 1u;
    assert(ntasi_apple_nvme_dump_context_valid(&crash_ctx));

    /* Out-of-range profile or hw_layout_id is rejected even if checksum were valid */
    struct ntasi_apple_nvme_dump_context bad_ctx;
    assert(ntasi_apple_nvme_dump_context_seal_ex(
        &bad_ctx, &live_pol, false, NTASI_APPLE_NVME_DUMP_PROFILE_MAX + 1u,
        NTASI_APPLE_NVME_DUMP_HW_T603X, 0x8103u, NULL));
    assert(!ntasi_apple_nvme_dump_context_valid(&bad_ctx));
    assert(ntasi_apple_nvme_dump_context_seal_ex(
        &bad_ctx, &live_pol, false, 2u,
        NTASI_APPLE_NVME_DUMP_HW_MAX + 1u, 0x8103u, NULL));
    assert(!ntasi_apple_nvme_dump_context_valid(&bad_ctx));

    /* HIBER mode refuses without opt-in and refuses without write fence */
    memset(&arg_pol, 0, sizeof(arg_pol));
    assert(ntasi_apple_nvme_dump_policy_select(
               NTASI_APPLE_NVME_DUMP_MODE_HIBER, &arg_pol, false, &crash_ctx,
               &out_pol, &src, &opt_in) == NTASI_APPLE_NVME_DUMP_POLICY_ERR_NOT_OPTED_IN);
    assert(ntasi_apple_nvme_dump_policy_select(
               NTASI_APPLE_NVME_DUMP_MODE_HIBER, &arg_pol, false, NULL,
               &out_pol, &src, &opt_in) == NTASI_APPLE_NVME_DUMP_POLICY_ERR_NOT_OPTED_IN);
    assert(ntasi_apple_nvme_dump_policy_select(
               NTASI_APPLE_NVME_DUMP_MODE_HIBER, &arg_pol, true, NULL,
               &out_pol, &src, &opt_in) == NTASI_APPLE_NVME_DUMP_POLICY_ERR_NO_FENCE);

    /* HIBER mode succeeds with sealed context carrying opt-in + write_ranges */
    assert(ntasi_apple_nvme_dump_policy_select(
               NTASI_APPLE_NVME_DUMP_MODE_HIBER, &arg_pol, false, &ctx,
               &out_pol, &src, &opt_in) == NTASI_APPLE_NVME_DUMP_POLICY_OK);
    assert(opt_in && src == NTASI_APPLE_NVME_DUMP_FENCE_CONTEXT &&
           out_pol.write_range_count == 1u);

    /* Power-action preservation policy (hibernate / standby / runtime D3 vs S5) */
    assert(ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_HIBERNATE));
    assert(ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_SLEEP));
    assert(ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_NONE));
    assert(!ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_SHUTDOWN));
    assert(!ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_SHUTDOWN_RESET));
    assert(!ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_SHUTDOWN_OFF));
    assert(!ntasi_apple_nvme_power_action_preserves_coprocessor(
        NTASI_APPLE_NVME_POWER_ACTION_WARM_EJECT));

    /* Power-down / power-up decision table */
    assert(ntasi_apple_nvme_power_down_action(true, true, false, true) ==
           NTASI_APPLE_NVME_POWER_DOWN_HIBERNATE_QUIESCE);
    assert(ntasi_apple_nvme_power_down_action(false, true, false, true) ==
           NTASI_APPLE_NVME_POWER_DOWN_STOP);
    assert(ntasi_apple_nvme_power_down_action(true, false, false, true) ==
           NTASI_APPLE_NVME_POWER_DOWN_STOP);
    assert(ntasi_apple_nvme_power_up_action(true, true, true, true) ==
           NTASI_APPLE_NVME_POWER_UP_RESTART_IN_PLACE);
    assert(ntasi_apple_nvme_power_up_action(true, true, true, false) ==
           NTASI_APPLE_NVME_POWER_UP_FULL_START);

    printf("apple-nvme-hibernate: all tests passed\n");
    return 0;
}
