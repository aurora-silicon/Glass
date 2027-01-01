/* SPDX-License-Identifier: MIT
 *
 * Host test of the CreateDevice gate's decision and its shared admit tail
 * (umd/compat/tritonFdGate.c). One block per row of
 * umd/compat/FAILURE-MODES-test-admission.md; rows 8 (second half), 12
 * (second half), 15 and 16 are checks on the Win32 source text, done by
 * umd/tests/run-fdgate-tests.sh. Written before the code.
 */
#define _POSIX_C_SOURCE 200112L /* setenv, unsetenv */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tritonFdGate.h"

#define ON AGXW_AGREE_SWITCH_ON
#define REG_SZ_ 1u
#define REG_BINARY_ 3u
#define REG_DWORD_ 4u
#define REG_QWORD_ 11u
#define ERROR_FILE_NOT_FOUND_ 2L
#define ERROR_MORE_DATA_ 234L
#define ERROR_UNSUPPORTED_TYPE_ 1630L

static unsigned g_checks, g_failed;

static void
check(int cond, int row, const char *what)
{
    g_checks++;
    if (!cond) {
        g_failed++;
        printf("FAIL row %d: %s\n", row, what);
    }
}

/* A UTF-16 image path from a u"" literal (any embedded NUL kept). */
struct img {
    const uint16_t *p;
    size_t n;
};
#define IMG(s) ((struct img){(const uint16_t *)(u"" s), sizeof(u"" s) / 2u - 1u})

static const struct triton_fd_dword ABSENT = {0, 0u};
static const struct triton_fd_dword SET_ON = {1, ON};

static enum triton_fd_verdict
decide(int key_open, struct triton_fd_dword umd, struct triton_fd_dword test,
       struct img image)
{
    struct triton_fd_gate_in in;

    memset(&in, 0, sizeof(in));
    in.key_open = key_open;
    in.umd = umd;
    in.test = test;
    in.image = image.p;
    in.image_len = image.n;
    return tritonFdGateDecide(&in);
}

static struct triton_fd_dword
dw(uint32_t value)
{
    struct triton_fd_dword d = {1, value};
    return d;
}

static void
row1_absent(void)
{
    struct triton_fd_dword stale = {0, ON}; /* value field set, read failed */

    check(decide(1, ABSENT, ABSENT, IMG("C:\\t\\aurora-offscreen-test.exe")) ==
              TRITON_FD_REFUSE, 1, "test switch absent refuses");
    check(decide(1, ABSENT, stale, IMG("C:\\t\\aurora-offscreen-test.exe")) ==
              TRITON_FD_REFUSE, 1, "absent value with a stale magic refuses");
    check(!tritonFdDwordRead(ERROR_FILE_NOT_FOUND_, REG_DWORD_, 4u, ON).present,
          1, "ERROR_FILE_NOT_FOUND is not present");
    check(decide(1, ABSENT, tritonFdDwordRead(ERROR_FILE_NOT_FOUND_, 0u, 0u, 0u),
                 IMG("C:\\t\\aurora-offscreen-test.exe")) == TRITON_FD_REFUSE,
          1, "a failed read refuses");
}

static void
row2_type(void)
{
    struct triton_fd_dword d;

    check(!tritonFdDwordRead(ERROR_UNSUPPORTED_TYPE_, REG_SZ_, 10u, ON).present,
          2, "REG_SZ (unsupported type status) is not present");
    check(!tritonFdDwordRead(0L, REG_SZ_, 4u, ON).present, 2,
          "REG_SZ of 4 bytes with success status is not present");
    check(!tritonFdDwordRead(0L, REG_BINARY_, 4u, ON).present, 2,
          "REG_BINARY of 4 bytes is not present");
    check(!tritonFdDwordRead(0L, REG_QWORD_, 8u, ON).present, 2,
          "REG_QWORD is not present");
    check(!tritonFdDwordRead(ERROR_MORE_DATA_, REG_QWORD_, 8u, ON).present, 2,
          "REG_QWORD with ERROR_MORE_DATA is not present");
    check(!tritonFdDwordRead(0L, REG_DWORD_, 2u, ON).present, 2,
          "a DWORD read of 2 bytes is not present");
    check(!tritonFdDwordRead(0L, REG_DWORD_, 8u, ON).present, 2,
          "a DWORD read of 8 bytes is not present");
    d = tritonFdDwordRead(0L, REG_DWORD_, 4u, ON);
    check(d.present && d.value == ON, 2, "REG_DWORD of 4 bytes is present");
    check(decide(1, ABSENT, tritonFdDwordRead(0L, REG_BINARY_, 4u, ON),
                 IMG("C:\\t\\aurora-offscreen-test.exe")) == TRITON_FD_REFUSE,
          2, "a REG_BINARY test switch refuses");
}

static void
row3_values(void)
{
    static const uint32_t bad[] = {0u, 1u, 0x4631334Bu, 0xFFFFFFFFu,
                                   0x4A333146u, 0x4631334Au ^ 0x80000000u};
    size_t i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        check(decide(1, ABSENT, dw(bad[i]),
                     IMG("C:\\t\\aurora-offscreen-test.exe")) == TRITON_FD_REFUSE,
              3, "a test switch value other than 'J13F' refuses");
    check(decide(1, ABSENT, dw(0x4631334Au),
                 IMG("C:\\t\\aurora-offscreen-test.exe")) == TRITON_FD_ADMIT_TEST,
          3, "exactly 0x4631334A admits the test");
}

static void
row4_other_names(void)
{
    const struct img names[] = {
        IMG("C:\\Windows\\System32\\dwm.exe"),
        IMG("C:\\Windows\\System32\\notepad.exe"),
        IMG("C:\\t\\aurora-offscreen-test.exe.bak"),
        IMG("C:\\t\\aurora-offscreen-test"),
        IMG("C:\\t\\"),
        IMG("aurora-offscreen-test.ex"),
    };
    size_t i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        check(decide(1, ABSENT, SET_ON, names[i]) == TRITON_FD_REFUSE, 4,
              "another image name with only the test switch refuses");
}

static void
row5_case(void)
{
    const struct img same[] = {
        IMG("C:\\t\\AURORA-OFFSCREEN-TEST.EXE"),
        IMG("C:\\t\\Aurora-Offscreen-Test.exe"),
        IMG("aurora-offscreen-test.exe"),
    };
    const struct img lookalike[] = {
        IMG("C:\\t\\aurora-off\u017Fcreen-test.exe"), /* long s */
        IMG("C:\\t\\\uFF41urora-offscreen-test.exe"), /* fullwidth a */
        IMG("C:\\t\\aurora-offscreen-test.\uFF45xe"), /* fullwidth e */
        IMG("C:\\t\\aurora\u2010offscreen-test.exe"), /* hyphen U+2010 */
    };
    size_t i;

    for (i = 0; i < sizeof(same) / sizeof(same[0]); i++)
        check(decide(1, ABSENT, SET_ON, same[i]) == TRITON_FD_ADMIT_TEST, 5,
              "the name in another ASCII case admits the test");
    for (i = 0; i < sizeof(lookalike) / sizeof(lookalike[0]); i++)
        check(decide(1, ABSENT, SET_ON, lookalike[i]) == TRITON_FD_REFUSE, 5,
              "a non-ASCII look-alike refuses");
    check(tritonFdBaseNameIs(IMG("C:\\x\\DWM.EXE").p, IMG("C:\\x\\DWM.EXE").n,
                             "dwm.exe"), 5, "DWM.EXE matches dwm.exe");
}

static void
row6_affix(void)
{
    const struct img names[] = {
        IMG("C:\\t\\xaurora-offscreen-test.exe"),
        IMG("C:\\t\\aurora-offscreen-test.exe:stream"),
        IMG("C:\\t\\aurora-offscreen-test.exe\0more"),
        IMG("C:\\t\\aurora-offscreen-test.exe "),
        IMG("C:\\t\\ aurora-offscreen-test.exe"),
    };
    size_t i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        check(decide(1, SET_ON, SET_ON, names[i]) == TRITON_FD_REFUSE, 6,
              "the name as a prefix, suffix or before a NUL refuses");
    check(!tritonFdBaseNameIs(IMG("C:\\t\\xdwm.exe").p, IMG("C:\\t\\xdwm.exe").n,
                              "dwm.exe"), 6, "xdwm.exe is not dwm.exe");
    check(!tritonFdBaseNameIs(IMG("dwm.exe").p, IMG("dwm.exe").n, ""), 6,
          "an empty name never matches");
    check(!tritonFdBaseNameIs(IMG("").p, IMG("").n, "dwm.exe"), 6,
          "an empty path never matches");
}

static void
row7_directory(void)
{
    check(decide(1, SET_ON, SET_ON,
                 IMG("C:\\aurora-offscreen-test.exe\\other.exe")) ==
              TRITON_FD_REFUSE, 7, "the name in a folder component refuses");
    check(decide(1, SET_ON, SET_ON,
                 IMG("C:\\aurora-offscreen-test.exe/other.exe")) ==
              TRITON_FD_REFUSE, 7, "a slash also ends a folder component");
    check(decide(1, SET_ON, SET_ON, IMG("C:\\dwm.exe\\other.exe")) ==
              TRITON_FD_REFUSE, 7, "dwm.exe as a folder component refuses");
    check(decide(1, ABSENT, SET_ON,
                 IMG("C:\\anything\\deeper\\aurora-offscreen-test.exe")) ==
              TRITON_FD_ADMIT_TEST, 7, "the base name under any folder admits");
    check(decide(1, ABSENT, SET_ON, IMG("C:/x/aurora-offscreen-test.exe")) ==
              TRITON_FD_ADMIT_TEST, 7, "the base name after a slash admits");
}

static void
row8_environment(void)
{
    const struct img names[] = {
        IMG("C:\\t\\tool.exe"),
        IMG("C:\\Windows\\System32\\notepad.exe"),
        IMG("C:\\t\\aurora-offscreen-test.exe"),
        IMG("C:\\Windows\\System32\\dwm.exe"),
    };
    size_t i;

    /* The decision must not read it: set it in this process, as a stray
     * process would have it. */
    check(setenv("HONEYKRISP_RT_DEVICE", "1", 1) == 0, 8, "setenv");
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        check(decide(1, ABSENT, ABSENT, names[i]) == TRITON_FD_REFUSE, 8,
              "HONEYKRISP_RT_DEVICE=1 with both switches off refuses");
    check(decide(1, SET_ON, SET_ON, IMG("C:\\t\\tool.exe")) == TRITON_FD_REFUSE,
          8, "HONEYKRISP_RT_DEVICE=1, both switches on, another name refuses");
    check(decide(0, ABSENT, ABSENT, IMG("C:\\t\\tool.exe")) == TRITON_FD_REFUSE,
          8, "HONEYKRISP_RT_DEVICE=1 and no driver key refuses");
    (void)unsetenv("HONEYKRISP_RT_DEVICE");
}

static void
row9_dwm(void)
{
    const struct img dwm = IMG("C:\\Windows\\System32\\dwm.exe");

    check(decide(1, SET_ON, ABSENT, dwm) == TRITON_FD_ADMIT_DWM, 9,
          "dwm.exe with AgxwFirstDrawUmd on is ADMIT_DWM (then the latch)");
    check(decide(1, SET_ON, ABSENT, IMG("C:\\Windows\\System32\\DWM.EXE")) ==
              TRITON_FD_ADMIT_DWM, 9, "DWM.EXE is ADMIT_DWM");
    check(decide(1, ABSENT, ABSENT, dwm) == TRITON_FD_REFUSE, 9,
          "dwm.exe with AgxwFirstDrawUmd absent refuses");
    check(decide(1, tritonFdDwordRead(0L, REG_SZ_, 4u, ON), ABSENT, dwm) ==
              TRITON_FD_REFUSE, 9, "dwm.exe with a REG_SZ switch refuses");
    check(decide(1, dw(1u), ABSENT, dwm) == TRITON_FD_REFUSE, 9,
          "dwm.exe with AgxwFirstDrawUmd = 1 refuses");
    check(decide(1, dw(0x4A333146u), ABSENT, dwm) == TRITON_FD_REFUSE, 9,
          "dwm.exe with the byte-swapped magic refuses");
    check(decide(1, ABSENT, SET_ON, dwm) == TRITON_FD_REFUSE, 9,
          "dwm.exe with only AgxwFirstDrawTest on refuses");
}

static void
row10_image(void)
{
    struct triton_fd_gate_in in;
    static const uint16_t one[] = {'x'};

    check(decide(1, SET_ON, SET_ON, (struct img){NULL, 0u}) == TRITON_FD_REFUSE,
          10, "no image path refuses");
    check(decide(1, SET_ON, SET_ON, (struct img){one, 0u}) == TRITON_FD_REFUSE,
          10, "a zero-length image path refuses");
    check(decide(1, SET_ON, SET_ON, (struct img){NULL, 25u}) == TRITON_FD_REFUSE,
          10, "a NULL image with a length refuses");
    check(tritonFdGateDecide(NULL) == TRITON_FD_REFUSE, 10, "NULL input refuses");
    memset(&in, 0, sizeof(in));
    check(tritonFdGateDecide(&in) == TRITON_FD_REFUSE, 10, "zeroed input refuses");
}

static void
row11_key(void)
{
    check(decide(0, SET_ON, SET_ON, IMG("C:\\t\\aurora-offscreen-test.exe")) ==
              TRITON_FD_REFUSE, 11, "no driver key refuses the test");
    check(decide(0, SET_ON, SET_ON, IMG("C:\\Windows\\System32\\dwm.exe")) ==
              TRITON_FD_REFUSE, 11, "no driver key refuses dwm.exe");
}

static void
row12_both(void)
{
    check(decide(1, SET_ON, SET_ON, IMG("C:\\t\\aurora-offscreen-test.exe")) ==
              TRITON_FD_ADMIT_TEST, 12,
          "both switches on: the test is ADMIT_TEST, never ADMIT_DWM");
    check(decide(1, SET_ON, SET_ON, IMG("C:\\Windows\\System32\\dwm.exe")) ==
              TRITON_FD_ADMIT_DWM, 12, "both switches on: dwm.exe is ADMIT_DWM");
    check(TRITON_FD_ADMIT_TEST != TRITON_FD_ADMIT_DWM &&
              TRITON_FD_REFUSE == 0, 12, "the verdicts are distinct, REFUSE is 0");
}

/* A process environment with its two views, for the shared tail. */
struct fake_env {
    int win32, crt;           /* each view reads exactly "1" */
    int fail_win32, fail_crt; /* a change of that view does not take */
    int sets, clears, reads;
};

static int
fake_reads_one(void *ctx)
{
    struct fake_env *e = ctx;

    e->reads++;
    return !e->win32 && e->crt;
}

static void
fake_set_one(void *ctx)
{
    struct fake_env *e = ctx;

    e->sets++;
    /* _putenv_s reaches both views; the block is cleared after it */
    e->win32 = e->fail_win32;
    if (!e->fail_crt)
        e->crt = 1;
}

static void
fake_clear(void *ctx)
{
    struct fake_env *e = ctx;

    e->clears++;
    e->win32 = 0;
    e->crt = 0;
}

static struct triton_fd_env_ops
fake_ops(struct fake_env *e)
{
    struct triton_fd_env_ops ops = {e, fake_reads_one, fake_set_one, fake_clear};
    return ops;
}

static void
row13_twice(void)
{
    struct fake_env e;
    struct triton_fd_env_ops ops;
    const struct img test = IMG("C:\\t\\aurora-offscreen-test.exe");

    check(decide(1, ABSENT, SET_ON, test) == TRITON_FD_ADMIT_TEST &&
              decide(1, ABSENT, SET_ON, test) == TRITON_FD_ADMIT_TEST, 13,
          "a second CreateDevice of the test is ADMIT_TEST again");
    memset(&e, 0, sizeof(e));
    ops = fake_ops(&e);
    check(tritonFdEnvApply(&ops, 0) == TRITON_FD_ENV_SET && e.sets == 1 &&
              !e.win32 && e.crt && e.clears == 0, 13,
          "the first admit writes the table once, the block stays empty");
    check(tritonFdEnvApply(&ops, 1) == TRITON_FD_ENV_KEPT && e.sets == 1 &&
              e.clears == 0, 13, "the second admit keeps them, no second write");
    e.crt = 0; /* removed in between */
    check(tritonFdEnvApply(&ops, 1) == TRITON_FD_ENV_SET && e.sets == 2 &&
              !e.win32 && e.crt, 13, "a removed variable is written again");
    e.win32 = 1; /* something put it where child processes inherit it */
    check(tritonFdEnvApply(&ops, 1) == TRITON_FD_ENV_SET && e.sets == 3 &&
              !e.win32 && e.crt, 13, "a variable in the block is taken out");
    memset(&e, 0, sizeof(e));
    e.win32 = e.crt = 1; /* present, but not written by this DLL */
    ops = fake_ops(&e);
    check(tritonFdEnvApply(&ops, 0) == TRITON_FD_ENV_SET && e.sets == 1, 13,
          "a variable this DLL did not write is written, not trusted");
}

static void
row14_readback(void)
{
    struct fake_env e;
    struct triton_fd_env_ops ops;

    memset(&e, 0, sizeof(e));
    e.fail_win32 = 1;
    ops = fake_ops(&e);
    check(tritonFdEnvApply(&ops, 0) == TRITON_FD_ENV_FAILED && e.clears == 1 &&
              !e.win32 && !e.crt, 14,
          "a Win32 block that keeps it fails and clears both");
    memset(&e, 0, sizeof(e));
    e.fail_crt = 1;
    ops = fake_ops(&e);
    check(tritonFdEnvApply(&ops, 0) == TRITON_FD_ENV_FAILED && e.clears == 1 &&
              !e.win32 && !e.crt, 14,
          "the UCRT view not reading back fails and clears both");
    memset(&e, 0, sizeof(e));
    e.win32 = 1;
    e.fail_crt = 1;
    ops = fake_ops(&e);
    check(tritonFdEnvApply(&ops, 1) == TRITON_FD_ENV_FAILED && e.clears == 1 &&
              e.sets == 1, 14, "a later admit that cannot restore it fails");
    memset(&e, 0, sizeof(e));
    ops = fake_ops(&e);
    check(tritonFdEnvApply(&ops, 0) == TRITON_FD_ENV_SET && e.reads >= 1, 14,
          "the tail reads back after it writes");
    check(tritonFdEnvApply(NULL, 0) == TRITON_FD_ENV_FAILED, 14,
          "no callbacks fails");
    ops.set_one = NULL;
    check(tritonFdEnvApply(&ops, 0) == TRITON_FD_ENV_FAILED, 14,
          "a missing callback fails");
    check(TRITON_FD_ENV_FAILED == 0, 14, "FAILED is 0");
}

static void
row17_gears(void)
{
    const struct img same[] = {
        IMG("C:\\t\\aurora-gears-test.exe"),
        IMG("C:\\t\\AURORA-GEARS-TEST.EXE"),
        IMG("aurora-gears-test.exe"),
    };
    const struct img other[] = {
        IMG("C:\\t\\aurora-gears-test.exe.bak"),
        IMG("C:\\t\\aurora-gears-test"),
        IMG("C:\\t\\xaurora-gears-test.exe"),
        IMG("C:\\t\\\uFF41urora-gears-test.exe"), /* fullwidth a */
        IMG("C:\\aurora-gears-test.exe\\other.exe"),
    };
    size_t i;

    for (i = 0; i < sizeof(same) / sizeof(same[0]); i++) {
        check(decide(1, ABSENT, SET_ON, same[i]) == TRITON_FD_ADMIT_TEST, 17,
              "the gears name with AgxwFirstDrawTest on admits the test");
        check(decide(1, ABSENT, ABSENT, same[i]) == TRITON_FD_REFUSE, 17,
              "the gears name with AgxwFirstDrawTest absent refuses");
        check(decide(1, ABSENT, dw(0x4631334Bu), same[i]) == TRITON_FD_REFUSE,
              17, "the gears name with AgxwFirstDrawTest not on refuses");
        check(decide(1, SET_ON, ABSENT, same[i]) == TRITON_FD_REFUSE, 17,
              "the gears name with only AgxwFirstDrawUmd on refuses");
        check(decide(1, SET_ON, SET_ON, same[i]) == TRITON_FD_ADMIT_TEST, 17,
              "the gears name with both on is the test, never dwm's latch");
    }
    for (i = 0; i < sizeof(other) / sizeof(other[0]); i++)
        check(decide(1, ABSENT, SET_ON, other[i]) == TRITON_FD_REFUSE, 17,
              "an affix or look-alike of the gears name refuses");
    check(decide(1, ABSENT, SET_ON, IMG("C:\\t\\aurora-offscreen-test.exe")) ==
              TRITON_FD_ADMIT_TEST, 17,
          "the off-screen test's own name still admits the test");
}

static enum triton_fd_verdict
decide_all(int key_open, struct triton_fd_dword umd,
           struct triton_fd_dword test, struct triton_fd_dword all,
           struct img image)
{
    struct triton_fd_gate_in in;

    memset(&in, 0, sizeof(in));
    in.key_open = key_open;
    in.umd = umd;
    in.test = test;
    in.all = all;
    in.image = image.p;
    in.image_len = image.n;
    return tritonFdGateDecide(&in);
}

static void
row18_all(void)
{
    const struct img apps[] = {
        IMG("C:\\Windows\\Explorer.EXE"),
        IMG("C:\\Windows\\System32\\Taskmgr.exe"),
        IMG("C:\\Windows\\SystemApps\\Microsoft.Windows.StartMenuExperienceHost\\StartMenuExperienceHost.exe"),
        IMG("C:\\t\\trirender.exe"),
        IMG("app.exe"),
    };
    const struct img bad_paths[] = {
        IMG("C:\\t\\"),
        IMG("C:/t/"),
        IMG("C:\\t\\app.exe\0more"),
        {NULL, 0u},
        {NULL, 8u},
    };
    static const uint32_t bad_vals[] = {0u, 1u, 0x4631334Bu, 0x4A333146u};
    size_t i;

    for (i = 0; i < sizeof(apps) / sizeof(apps[0]); i++) {
        check(decide_all(1, ABSENT, ABSENT, SET_ON, apps[i]) ==
                  TRITON_FD_ADMIT_ALL, 18,
              "AgxwFirstDrawAll admits non-dwm desktop/app processes");
        check(decide_all(1, ABSENT, ABSENT, ABSENT, apps[i]) ==
                  TRITON_FD_REFUSE, 18,
              "non-dwm app refuses when AgxwFirstDrawAll is absent");
        check(decide_all(0, SET_ON, SET_ON, SET_ON, apps[i]) ==
                  TRITON_FD_REFUSE, 18,
              "closed driver key refuses even with AgxwFirstDrawAll on");
    }
    for (i = 0; i < sizeof(bad_vals) / sizeof(bad_vals[0]); i++)
        check(decide_all(1, ABSENT, ABSENT, dw(bad_vals[i]),
                         IMG("C:\\Windows\\Explorer.EXE")) == TRITON_FD_REFUSE,
              18, "AgxwFirstDrawAll refuses values other than 'J13F'");
    check(decide_all(1, ABSENT, ABSENT, tritonFdDwordRead(0L, REG_SZ_, 4u, ON),
                     IMG("C:\\Windows\\Explorer.EXE")) == TRITON_FD_REFUSE,
          18, "AgxwFirstDrawAll refuses wrong registry type");
    /* dwm.exe NEVER bypasses AgxwFirstDrawUmd or its per-boot latch. */
    check(decide_all(1, ABSENT, ABSENT, SET_ON,
                     IMG("C:\\Windows\\System32\\dwm.exe")) == TRITON_FD_REFUSE,
          18, "dwm.exe with only AgxwFirstDrawAll on still refuses");
    check(decide_all(1, SET_ON, ABSENT, SET_ON,
                     IMG("C:\\Windows\\System32\\dwm.exe")) ==
              TRITON_FD_ADMIT_DWM, 18,
          "dwm.exe with AgxwFirstDrawUmd + AgxwFirstDrawAll still gets ADMIT_DWM");
    /* Test images prefer ADMIT_TEST when AgxwFirstDrawTest is on, or ADMIT_ALL
     * when only AgxwFirstDrawAll is on, and never ADMIT_DWM. */
    check(decide_all(1, ABSENT, ABSENT, SET_ON,
                     IMG("C:\\t\\aurora-gears-test.exe")) ==
              TRITON_FD_ADMIT_ALL, 18,
          "gears with only AgxwFirstDrawAll gets ADMIT_ALL (no dwm latch)");
    check(decide_all(1, SET_ON, SET_ON, SET_ON,
                     IMG("C:\\t\\aurora-gears-test.exe")) ==
              TRITON_FD_ADMIT_TEST, 18,
          "gears with Test + All gets ADMIT_TEST (no dwm latch)");
    for (i = 0; i < sizeof(bad_paths) / sizeof(bad_paths[0]); i++)
        check(decide_all(1, SET_ON, SET_ON, SET_ON, bad_paths[i]) ==
                  TRITON_FD_REFUSE, 18,
              "malformed or empty-basename path refuses even with AgxwFirstDrawAll on");
    check(TRITON_FD_ADMIT_ALL != TRITON_FD_ADMIT_DWM &&
              TRITON_FD_ADMIT_ALL != TRITON_FD_ADMIT_TEST &&
              TRITON_FD_ADMIT_ALL != TRITON_FD_REFUSE, 18,
          "TRITON_FD_ADMIT_ALL is distinct from REFUSE, ADMIT_DWM and ADMIT_TEST");
}

int
main(void)
{
    row1_absent();
    row2_type();
    row3_values();
    row4_other_names();
    row5_case();
    row6_affix();
    row7_directory();
    row8_environment();
    row9_dwm();
    row10_image();
    row11_key();
    row12_both();
    row13_twice();
    row14_readback();
    row17_gears();
    row18_all();
    if (g_failed != 0) {
        printf("tritonFdGate host test: %u of %u checks FAILED\n", g_failed,
               g_checks);
        return 1;
    }
    printf("tritonFdGate host test: %u checks OK (rows 1-14, 17-18)\n", g_checks);
    return 0;
}
