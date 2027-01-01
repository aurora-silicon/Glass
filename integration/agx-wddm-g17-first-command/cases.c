/* SPDX-License-Identifier: MIT
 * One case for each failure of FAILURE-MODES.md, driven through the driver's
 * own submit, job open and drain. The helper-page cases run in front of them,
 * on the same real open. */
#include "submit.h"
#define main helper_page_main
#include "../agx-wddm-g17-helper-page/cases.c"
#undef main

#define PAYLOAD 16u
static AGXW_PRIMARY_WRITE_SET set;

/* Two programs after a start or a cold restart: no job yet. */
static void fresh(const char *name)
{
    begin(name);
    memset(&x, 0, sizeof(x));
    set = (AGXW_PRIMARY_WRITE_SET){FALSE, FALSE, FALSE};
    vm(1u, 0u); vm(2u, 1u);
    cold();
    m.st.ReusableJob = &m.job;
}
/* One submit of `slot`: R render, C compute, lower case one the checks refuse. */
static NTSTATUS submit(ULONG slot, UINT fence, const char *cmds)
{
    uint8_t buffer[8u * (sizeof(struct ntasi_kmd_uapi_cmd_header) + PAYLOAD)] = {0};
    struct model_device device = {NULL};
    struct { uint32_t ContextId, Generation; struct model_device *Device; } context = {slot, 1u, &device};
    BOOLEAN poll_armed = FALSE, wake = FALSE;
    uint32_t n = 0u;
    NTSTATUS status;

    for (; *cmds != 0; cmds++) {
        struct ntasi_kmd_uapi_cmd_header h = {
            *cmds == 'R' || *cmds == 'r' ? NTASI_KMD_UAPI_CMD_RENDER : NTASI_KMD_UAPI_CMD_COMPUTE, PAYLOAD,
            NTASI_KMD_UAPI_BARRIER_NONE, NTASI_KMD_UAPI_BARRIER_NONE};
        memcpy(buffer + n, &h, sizeof(h));
        n += (uint32_t)sizeof(h);
        buffer[n] = *cmds >= 'a' ? MODEL_BAD : 0u;
        n += PAYLOAD;
    }
    status = AgxwG17RenderSubmitLocked(&m.adapter, (PAGXW_CONTEXT)(void *)&context, slot, buffer, n, NULL, 0u, fence,
                                       &poll_armed, &wake);
    CHECK(x.epochs == 0u && (NT_SUCCESS(status) != 0) == (poll_armed != 0));
    x.fail = FAIL_NONE;
    x.give = NULL;
    x.moves_in_open = FALSE;
    return status;
}
/* Every command in flight retires and the queue runs dry, as the driver's polls would have it. */
static void settle(void)
{
    for (unsigned n = 0u; n < 16u && (m.st.InflightSlot != 0u || m.st.PendingCount != 0u); n++) {
        if (m.st.InflightSlot != 0u)
            retire();
        poll(1u);
    }
}
/* The other program draws and dispatches as if nothing had happened, in its own commands. */
static BOOLEAN other_works(UINT fence)
{
    unsigned ran, replays, opens;

    settle();
    ran = m.nran; replays = m.replays; opens = m.opens;
    if (!NT_SUCCESS(submit(2u, fence, "R")) || m.nran != ran + 1u)
        return FALSE;
    retire();
    if (!NT_SUCCESS(submit(2u, fence + 1u, "C")) || m.nran != ran + 2u)
        return FALSE;
    retire();
    return m.st.Lost == 0 && m.loses == 0u && m.no_job == 0u && !m.st.Vm[2].JobBroken &&
           m.replays - replays == m.opens - opens; /* a replay is the command of its own open */
}
static BOOLEAN sets_ok(void) { return x.given == m.completed + m.cancelled + m.quarantined + m.retired_sets; }

static void f1(void)
{
    static const char *const cmds[] = {"Rr", "Rc", "Cr", "Cc"};

    for (unsigned i = 0u; i < 4u; i++) {
        fresh("F1 later command refused");
        (void)submit(1u, 1u, cmds[i]);
        CHECK(other_works(2u));
    }
}
static void f2(void)
{
    static const char *const cmds[] = {"R", "C"};

    for (unsigned c = 0u; c < 2u; c++) {
        for (enum model_fail f = FAIL_EPOCH; f < FAIL_COUNT; f++) {
            fresh("F2 memory refused");
            x.fail = f; x.give = &set;
            CHECK(!NT_SUCCESS(submit(1u, 1u, cmds[c])) && m.opens == 0u && m.st.SharedJob == NULL && m.nran == 0u);
            CHECK(!m.st.Vm[1].JobBroken && other_works(2u) && sets_ok());
        }
        for (unsigned standard = 0u; standard < 2u; standard++) {
            fresh("F2 target moved");
            set.moved = TRUE; set.standard = standard != 0u; x.give = &set;
            CHECK(!NT_SUCCESS(submit(1u, 1u, cmds[c])) && m.opens == 0u && m.nran == 0u && m.cancelled == 1u);
            CHECK(other_works(2u));
        }
    }
}
static void f3(void)
{
    fresh("F3 first render refused");
    CHECK(!NT_SUCCESS(submit(1u, 1u, "r")) && m.st.SharedJob == NULL && m.st.Vm[1].JobBroken && m.nran == 0u);
    CHECK(m.loses == 0u && other_works(2u) && m.opens == 2u);
    fresh("F3 first compute refused");
    CHECK(!NT_SUCCESS(submit(1u, 1u, "c")) && m.st.SharedJob == NULL && m.nran == 0u);
    CHECK(m.loses == 0u && other_works(2u) && m.opens == 2u);
}
static void f4(void)
{
    fresh("F4 render, in the submit");
    m.objects_hole = 1u; x.give = &set;
    CHECK(!NT_SUCCESS(submit(1u, 1u, "R")) && m.loses == 1u && m.st.Lost != 0 && m.nran == 0u && sets_ok());
    CHECK(!NT_SUCCESS(submit(2u, 2u, "R")) && m.nran == 0u);

    fresh("F4 render, in the drain");
    cold(); queue(1u, 1u, TRUE, NULL); m.objects_hole = 1u; poll(1u);
    CHECK(m.opens == 1u && m.loses == 1u && m.st.Lost != 0 && m.nran == 0u && m.st.PendingCount == 0u);
    CHECK(m.st.Fences.count == 1u && m.st.Fences.entries[m.st.Fences.head].state == AGXW_VM_G17_FENCE_FAULTED);

    fresh("F4 compute");
    m.objects_hole = 1u;
    CHECK(!NT_SUCCESS(submit(1u, 1u, "C")) && m.loses == 0u && m.nran == 0u && m.st.Vm[1].JobBroken);
    m.objects_hole = 0u;
    CHECK(other_works(2u) && m.opens == 1u);
}
static void f5(void)
{
    fresh("F5 in the submit");
    m.refuse_nth = 1u;
    CHECK(!NT_SUCCESS(submit(1u, 1u, "C")) && m.opens == 1u && m.nran == 0u);
    CHECK(other_works(2u) && m.opens == 1u && m.replays == 0u);

    fresh("F5 in the drain");
    queue(1u, 1u, TRUE, NULL); m.queue[0].Header.cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
    queue(2u, 2u, TRUE, NULL); m.refuse_nth = 1u; poll(1u);
    CHECK(m.opens == 1u && m.loses == 0u && m.nran == 1u && m.ran[0] == 2u && m.replays == 0u && m.st.Vm[1].JobBroken);
    retire(); CHECK(TOLD(1u, 2u) && other_works(3u));
}
static void f6(void)
{
    fresh("F6 in the submit");
    m.refuse_nth = 1u; x.give = &set;
    CHECK(!NT_SUCCESS(submit(1u, 1u, "R")) && m.loses == 1u && m.st.Lost != 0 && sets_ok());
    CHECK(!NT_SUCCESS(submit(2u, 2u, "R")) && m.nran == 0u);

    fresh("F6 target moved in the open");
    set.standard = TRUE; x.give = &set; x.moves_in_open = TRUE;
    CHECK(!NT_SUCCESS(submit(1u, 1u, "RR")) && m.opens == 1u && m.loses == 1u && m.nran == 0u && sets_ok());

    fresh("F6 in the drain");
    queue(1u, 1u, TRUE, NULL); queue(2u, 2u, TRUE, NULL); m.refuse_nth = 1u; poll(1u);
    CHECK(m.opens == 1u && m.loses == 1u && m.st.Lost != 0 && m.nran == 0u && m.st.PendingCount == 0u);
}
static void f7(void)
{
    static const char *const cmds[] = {"R", "C"};

    for (unsigned c = 0u; c < 2u; c++) {
        fresh("F7 open loses the GPU");
        m.open_lost = 1u; x.give = &set;
        CHECK(!NT_SUCCESS(submit(1u, 1u, cmds[c])) && m.loses == 1u && m.nran == 0u);
        CHECK(m.quarantined == 1u && m.cancelled == 0u && m.st.Fences.count == 0u);
    }
}
static void f8(void)
{
    for (unsigned standard = 0u; standard < 2u; standard++) {
        fresh("F8 refused in the queue");
        set.standard = standard != 0u; x.give = &set;
        CHECK(NT_SUCCESS(submit(1u, 1u, "RCrR")) && m.nran == 1u && m.replays == 1u && m.st.PendingCount == 3u && TOLD());
        CHECK(NT_SUCCESS(submit(2u, 2u, "R")));
        settle();
        CHECK(m.st.Vm[1].JobBroken && !m.st.Vm[2].JobBroken && m.loses == 0u && TOLD(1u, 2u) && sets_ok());
        CHECK(m.nran == 3u && m.ran[2] == 2u && !NT_SUCCESS(submit(1u, 3u, "R")) && other_works(4u));
    }
    fresh("F8 a later submit, refused behind its own command");
    CHECK(NT_SUCCESS(submit(1u, 1u, "R"))); settle(); (void)TOLD(1u);
    x.give = &set; m.refuse_nth = 2u;
    CHECK(NT_SUCCESS(submit(1u, 2u, "RRR")) && m.nran == 2u && m.st.Vm[1].JobBroken && m.st.PendingCount == 0u && TOLD());
    retire(); CHECK(TOLD(2u) && sets_ok() && m.retired_sets == 1u && other_works(3u));
}
static void f9(void)
{
    fresh("F9 render");
    CHECK(submit(1u, 1u, "R") == STATUS_SUCCESS && m.opens == 1u && m.replays == 1u && m.nran == 1u && m.no_job == 0u);
    retire();
    CHECK(submit(1u, 2u, "RR") == STATUS_SUCCESS && m.opens == 1u && m.replays == 1u && m.nran == 3u);
    retire(); CHECK(TOLD(1u, 2u) && other_works(3u) && m.opens == 1u);
    fresh("F9 compute");
    CHECK(submit(1u, 1u, "CR") == STATUS_SUCCESS && m.opens == 1u && m.replays == 0u && m.nran == 1u);
    settle(); CHECK(m.nran == 2u && TOLD(1u) && other_works(2u) && m.opens == 1u);
    fresh("F9 several commands, standard primary");
    set.standard = TRUE; x.give = &set;
    CHECK(submit(1u, 1u, "RCR") == STATUS_SUCCESS && m.opens == 1u && m.replays == 1u && set.published);
    settle();
    CHECK(m.nran == 3u && TOLD(1u) && sets_ok() && other_works(2u));
    fresh("F9 held for the helper page");
    (void)submit(1u, 1u, "R"); retire(); cold(); take_page(0u);
    CHECK(submit(1u, 2u, "Rr") == STATUS_SUCCESS && m.opens == 1u && m.st.SharedJob == NULL && m.st.PendingCount == 2u);
    give_page(0u); poll(1u); settle();
    CHECK(m.opens == 2u && m.replays == 2u && m.nran == 2u && m.halts == 0u && m.st.Vm[1].JobBroken && m.loses == 0u);
    CHECK(other_works(3u));
    fresh("F9 one job per program");
    m.st.SharedContext = 0u;
    CHECK(submit(1u, 1u, "R") == STATUS_SUCCESS && submit(2u, 2u, "R") == STATUS_SUCCESS);
    CHECK(m.opens == 2u && m.replays == 2u && m.nran == 2u && m.st.Vm[1].Job != m.st.Vm[2].Job);
}
static void f10(void)
{
    fresh("F10 cancelled once");
    set.standard = TRUE; x.give = &set;
    CHECK(!NT_SUCCESS(submit(1u, 1u, "rR")) && m.cancelled == 1u && sets_ok());
    fresh("F10 finished for the command that ran");
    x.give = &set; m.refuse_nth = 2u;
    CHECK(NT_SUCCESS(submit(1u, 1u, "RR")) && m.cancelled + m.quarantined + m.completed == 0u);
    settle(); CHECK(m.st.Vm[1].JobBroken && m.loses == 0u && sets_ok());
    fresh("F10 carried by its own command");
    x.give = &set;
    CHECK(submit(1u, 1u, "R") == STATUS_SUCCESS);
    retire(); CHECK(m.retired_sets == 1u && sets_ok());
}
/* A compute-first job whose compute ran; then slot's render, its first, is refused after its graphics part was built. */
static void f11(void)
{
    for (unsigned hole = 0u; hole < 2u; hole++) {
        for (ULONG slot = 1u; slot < 3u; slot++) { /* by the program that opened the job, and by the next one */
            fresh("F11 in the submit");
            CHECK(NT_SUCCESS(submit(1u, 1u, "C"))); settle();
            m.objects_hole = hole; m.refuse_nth = !hole; x.give = &set;
            CHECK(!NT_SUCCESS(submit(slot, 2u, "R")) && m.nran == 1u && m.loses == 1u && m.st.Lost != 0 && sets_ok());
            CHECK(m.opens == 1u && m.st.SharedJobOwner == slot && !NT_SUCCESS(submit(3u - slot, 3u, "R")));

            fresh("F11 in the drain");
            CHECK(NT_SUCCESS(submit(1u, 1u, "C")));
            x.give = &set;
            CHECK(NT_SUCCESS(submit(slot, 2u, "R")) && m.st.PendingCount == 1u);
            CHECK(NT_SUCCESS(submit(3u - slot, 3u, "R")) && m.st.PendingCount == 2u);
            m.objects_hole = hole; m.refuse_nth = !hole;
            settle();
            CHECK(m.nran == 1u && m.loses == 1u && m.st.Lost != 0 && m.st.PendingCount == 0u && sets_ok());
            CHECK(m.opens == 1u && m.st.SharedJobOwner == slot);
        }
    }
    fresh("F11 later command of the first submit");
    m.refuse_nth = 2u; x.give = &set;
    CHECK(NT_SUCCESS(submit(1u, 1u, "CR")) && m.nran == 1u); settle();
    CHECK(m.nran == 1u && m.loses == 1u && m.st.PendingCount == 0u && sets_ok());

    fresh("F11 refused before anything was built");
    CHECK(NT_SUCCESS(submit(1u, 1u, "Cr"))); settle();
    CHECK(m.nran == 1u && m.st.Vm[1].JobBroken && m.job.graphics_ready == 0u && m.loses == 0u && other_works(2u));

    fresh("F11 the first render still runs");
    CHECK(NT_SUCCESS(submit(1u, 1u, "C"))); settle();
    CHECK(NT_SUCCESS(submit(1u, 2u, "R")) && m.st.InflightSlot == 1u && m.job.graphics_ready && !m.job.succeeded);
    m.refuse_nth = 1u;
    CHECK(!NT_SUCCESS(submit(1u, 3u, "C")) && m.loses == 0u && other_works(4u));

    fresh("F11 not settled yet");
    CHECK(NT_SUCCESS(submit(1u, 1u, "C"))); settle();
    m.refuse_nth = 1u; m.unsettled = 1u;
    CHECK(!NT_SUCCESS(submit(1u, 2u, "C")) && m.loses == 0u);
    m.unsettled = 0u;
    CHECK(other_works(3u));

    /* The other firmware: a refusal right after a compute, with its counters settled or not yet. */
    for (unsigned lag = 0u; lag < 2u; lag++) {
        for (unsigned i = 0u; i < 2u; i++) {
            fresh(lag ? "F11 other chips, own command, not settled" : "F11 other chips, own command");
            m.boot.v27 = 1;
            CHECK(NT_SUCCESS(submit(1u, 1u, "C"))); settle();
            CHECK(m.job.graphics_ready && !m.job.succeeded);
            m.unsettled = lag; m.refuse_nth = 1u;
            CHECK(!NT_SUCCESS(submit(1u, 2u, i ? "R" : "C")) && m.loses == 0u);
            m.unsettled = 0u;
            CHECK(other_works(3u));
        }
        fresh(lag ? "F11 other chips, queued hand-off, not settled" : "F11 other chips, queued hand-off");
        m.boot.v27 = 1;
        CHECK(NT_SUCCESS(submit(1u, 1u, "C")));
        CHECK(NT_SUCCESS(submit(2u, 2u, "C")) && m.st.PendingCount == 1u);
        m.unsettled = lag;
        retire(); poll(1u);
        CHECK(m.loses == 0u && m.job.graphics_ready && !m.job.succeeded && m.nran == 2u - lag);
    }

    fresh("F11 one job per program");
    m.st.SharedContext = 0u; m.refuse_nth = 1u;
    CHECK(!NT_SUCCESS(submit(1u, 1u, "R")) && m.loses == 0u && NT_SUCCESS(submit(2u, 2u, "R")) && m.nran == 1u);
}

int main(void)
{
    (void)helper_page_main();
    f1(); f2(); f3(); f4(); f5(); f6(); f7(); f8(); f9(); f10(); f11();
    printf("%u checks, %u failed\n", checks, failed);
    return failed != 0u;
}
