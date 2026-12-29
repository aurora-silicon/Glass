/* SPDX-License-Identifier: MIT */
/*
 * J813 display-only DMM signal (failure model items 48-54).
 *
 * dxgkrnl itself cannot run on the host, so the target-mode rule is modelled
 * from what this Windows build did on hardware, one row per observation:
 *
 *   driver kind    target signal   pfnAddMode            evidence
 *   display-only   explicit        INVALID_FREQUENCY     J813 boot 73 (0.7.0.0),
 *                                                        J414s AppleDisplay 0.5.1.0
 *   display-only   NOTSPECIFIED    accepted, commits     BasicDisplay on the J813,
 *                                                        every boot (KMDOD sample shape)
 *   full WDDM2     NOTSPECIFIED    INVALID_FREQUENCY     AppleAgxWddm 0.1.155
 *   full WDDM2     explicit        accepted, commits     AppleAgxWddm 0.1.221+
 *
 * and BML commits only when a monitor mode equal to the target, field for
 * field, exists (AppleAgxWddm 0.1.210/0.1.221). BasicDisplay on the J813
 * (boot 74) has the same EDID AppleDisplay builds, whose DTD is explicit, and
 * still commits: its own NOTSPECIFIED monitor mode is the pair. The model is
 * only as good as those rows; the commit itself is proven by the step-2
 * hardware gate.
 */
#include "../AppleDisplayDirectDmmCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum driver_kind { DISPLAY_ONLY, FULL_WDDM2 };

#define MODEL_OK 0
#define MODEL_INVALID_FREQUENCY 0xC01E030Au

static int failures;

static void check(bool condition, const char *what)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static unsigned model_target_add(enum driver_kind kind,
                                 const struct asi_disp_signal *s)
{
    bool specified = asi_disp_signal_frequency_specified(s);

    if (kind == DISPLAY_ONLY)
        return specified ? MODEL_INVALID_FREQUENCY : MODEL_OK;
    return specified ? MODEL_OK : MODEL_INVALID_FREQUENCY;
}

/* A commit needs the target accepted and a monitor mode equal to it. */
static bool model_commits(enum driver_kind kind,
                          const struct asi_disp_signal *target,
                          const struct asi_disp_signal *monitor_modes,
                          size_t count)
{
    size_t i;

    if (model_target_add(kind, target) != MODEL_OK)
        return false;
    for (i = 0; i < count; ++i) {
        if (asi_disp_signal_equal(target, &monitor_modes[i]))
            return true;
    }
    return false;
}

/* 0.7.0.0's J813 target, as boot 73 published it: mu_rb(2560, 1664, 60). */
static struct asi_disp_signal boot73_explicit(void)
{
    struct asi_disp_signal s;

    memset(&s, 0, sizeof(s));
    s.total_cx = 2640;
    s.total_cy = 1688;
    s.active_cx = 2560;
    s.active_cy = 1664;
    s.vsync_numerator = 3342125;
    s.vsync_denominator = 55704;
    s.hsync_numerator = 3342125;
    s.hsync_denominator = 33;
    s.pixel_rate = 267370000u;
    s.progressive = true;
    return s;
}

static void test_sample_shape(void)
{
    struct asi_disp_signal s;

    check(asi_disp_signal_display_only(2560, 1664, &s) == ASI_DISP_DMM_OK,
          "J813 display-only signal builds");
    check(s.total_cx == 2560 && s.total_cy == 1664, "TotalSize is the POST size");
    check(s.active_cx == s.total_cx && s.active_cy == s.total_cy,
          "ActiveSize equals TotalSize (sample)");
    check(s.vsync_numerator == ASI_DISP_SIGNAL_NOTSPECIFIED &&
              s.vsync_denominator == ASI_DISP_SIGNAL_NOTSPECIFIED,
          "VSync NOTSPECIFIED");
    check(s.hsync_numerator == ASI_DISP_SIGNAL_NOTSPECIFIED &&
              s.hsync_denominator == ASI_DISP_SIGNAL_NOTSPECIFIED,
          "HSync NOTSPECIFIED");
    check(s.pixel_rate == (uint64_t)ASI_DISP_SIGNAL_NOTSPECIFIED,
          "PixelRate NOTSPECIFIED, zero-extended as the sample's SIZE_T");
    check(s.progressive, "progressive");
    check(!asi_disp_signal_frequency_specified(&s), "no frequency specified");
    check(ASI_DISP_SIGNAL_NOTSPECIFIED == (uint32_t)~1u,
          "NOTSPECIFIED is (UINT)(~1) as in d3dkmdt.h");
}

static void test_arguments(void)
{
    struct asi_disp_signal s;

    check(asi_disp_signal_display_only(0, 1664, &s) == ASI_DISP_DMM_ERR_RANGE,
          "zero width refused");
    check(asi_disp_signal_display_only(2560, 0, &s) == ASI_DISP_DMM_ERR_RANGE,
          "zero height refused");
    check(asi_disp_signal_display_only(ASI_DISP_SIGNAL_NOTSPECIFIED, 1664, &s) ==
              ASI_DISP_DMM_ERR_RANGE,
          "a size equal to NOTSPECIFIED refused");
    check(asi_disp_signal_display_only(0x80000000u, 1664, &s) ==
              ASI_DISP_DMM_ERR_RANGE,
          "a size beyond LONG refused");
    check(asi_disp_signal_display_only(2560, 1664, NULL) ==
              ASI_DISP_DMM_ERR_ARGUMENT,
          "NULL output refused");
    check(!asi_disp_signal_frequency_specified(NULL), "NULL is not specified");
    check(!asi_disp_signal_equal(NULL, NULL), "NULL never equal");
}

static void test_boot73_reproduced_and_fixed(void)
{
    struct asi_disp_signal old = boot73_explicit();
    struct asi_disp_signal now;

    (void)asi_disp_signal_display_only(2560, 1664, &now);
    check(asi_disp_signal_frequency_specified(&old), "boot 73 signal is explicit");
    check(model_target_add(DISPLAY_ONLY, &old) == MODEL_INVALID_FREQUENCY,
          "model reproduces boot 73's INVALID_FREQUENCY");
    check(model_target_add(DISPLAY_ONLY, &now) == MODEL_OK,
          "display-only shape accepted on a KMDOD");
    check(model_target_add(FULL_WDDM2, &now) == MODEL_INVALID_FREQUENCY,
          "the same shape would break AppleAgxWddm: keep it J813/KMDOD-only");
    check(model_target_add(FULL_WDDM2, &old) == MODEL_OK,
          "AppleAgxWddm keeps the explicit signal");
}

static void test_pairing(void)
{
    struct asi_disp_signal target, monitor, edid = boot73_explicit();
    struct asi_disp_signal with_driver_mode[2];

    (void)asi_disp_signal_display_only(2560, 1664, &target);
    (void)asi_disp_signal_display_only(2560, 1664, &monitor);
    check(asi_disp_signal_equal(&target, &monitor),
          "recommended monitor mode equals the target field for field");
    /* 0.7.0.0 at 60 Hz recommended nothing: the EDID DTD was the only mode. */
    check(!model_commits(DISPLAY_ONLY, &target, &edid, 1),
          "EDID DTD alone never pairs with a display-only target (item 49)");
    with_driver_mode[0] = edid;
    with_driver_mode[1] = monitor;
    check(model_commits(DISPLAY_ONLY, &target, with_driver_mode, 2),
          "EDID plus the driver's sample monitor mode commits (BasicDisplay)");
    check(!model_commits(DISPLAY_ONLY, &edid, with_driver_mode, 2),
          "boot 73's explicit target still fails, monitor modes or not");
    check(ASI_DISP_DIRECT_DMM_PUBLISHES_EDID == 1,
          "the J813 keeps BasicDisplay's EDID");
    monitor.active_cx = 2559;
    check(!asi_disp_signal_equal(&target, &monitor), "a size change breaks the pair");
    monitor = target;
    monitor.progressive = false;
    check(!asi_disp_signal_equal(&target, &monitor), "scan order is compared");
}

int main(void)
{
    test_sample_shape();
    test_arguments();
    test_boot73_reproduced_and_fixed();
    test_pairing();
    if (failures) {
        fprintf(stderr, "apple-display-j813-dmm: %d failure(s)\n", failures);
        return 1;
    }
    printf("apple-display-j813-dmm: KMDOD sample shape, boot 73 rejection "
           "reproduced and fixed in the evidence model, target/monitor pair "
           "passed\n");
    return 0;
}
