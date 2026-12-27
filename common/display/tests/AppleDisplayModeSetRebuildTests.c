/* SPDX-License-Identifier: MIT */
/*
 * Portable behavioral fixture for AppleDisplay{Source,Target}ModeSetNeedsRebuild.
 *
 * The production helpers use WDDM mode-set interfaces that are unavailable in
 * a host build.  This fixture mirrors their iterator protocol behind a small
 * fake interface and exercises the fixed-point and cleanup rules.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int test_status;

enum {
    TEST_STATUS_SUCCESS = 0,
    TEST_STATUS_NO_MORE = 1,
    TEST_STATUS_FIRST_ERROR = -1,
    TEST_STATUS_NEXT_ERROR = -2,
    TEST_STATUS_RELEASE_ERROR = -3,
    TEST_STATUS_INVALID_SOURCE_SET = -4,
    TEST_STATUS_INVALID_TARGET_SET = -5,
    TEST_STATUS_INVALID_ARGUMENT = -6,
};

enum test_mode_kind {
    TEST_MODE_SOURCE,
    TEST_MODE_TARGET,
};

enum test_pixel_format {
    TEST_PIXEL_A8R8G8B8,
    TEST_PIXEL_X8R8G8B8,
};

enum test_color_basis {
    TEST_COLOR_SCRGB,
    TEST_COLOR_SRGB,
    TEST_COLOR_UNINITIALIZED,
};

struct test_device {
    unsigned width;
    unsigned height;
    unsigned target_signal;
};

struct test_mode {
    enum test_mode_kind kind;
    unsigned id;
    unsigned preference;
    unsigned width;
    unsigned height;
    unsigned stride;
    enum test_pixel_format pixel_format;
    enum test_color_basis color_basis;
    bool direct_access;
    unsigned target_signal;
};

#define TEST_MAX_MODES 4u
#define TEST_NO_INDEX ((size_t)-1)

struct test_mode_set {
    const struct test_mode *modes;
    size_t count;
    test_status first_status;
    size_t next_error_index;
    test_status next_error_status;
    size_t null_next_index;
    size_t release_error_index;
    test_status release_error_status;
    unsigned first_calls;
    unsigned next_calls;
    unsigned release_calls;
    unsigned release_calls_by_index[TEST_MAX_MODES];
    char events[32];
    size_t event_count;
};

struct test_mode_set_interface {
    test_status (*acquire_first)(struct test_mode_set *set,
                                 const struct test_mode **mode);
    test_status (*acquire_next)(struct test_mode_set *set,
                                const struct test_mode *current,
                                const struct test_mode **next);
    test_status (*release)(struct test_mode_set *set,
                           const struct test_mode *mode);
};

typedef bool (*test_mode_matcher)(const struct test_device *device,
                                  const struct test_mode *mode);

static void check(bool condition, const char *what)
{
    if (!condition) {
        printf("apple-display-mode-set-rebuild: FAIL: %s\n", what);
        exit(1);
    }
}

static bool status_success(test_status status)
{
    return status >= TEST_STATUS_SUCCESS;
}

static void record_event(struct test_mode_set *set, char event)
{
    if (set->event_count < sizeof(set->events)) {
        set->events[set->event_count] = event;
        set->event_count++;
    }
}

static size_t mode_index(const struct test_mode_set *set,
                         const struct test_mode *mode)
{
    size_t index;

    for (index = 0; index < set->count; index++) {
        if (&set->modes[index] == mode) {
            return index;
        }
    }
    return TEST_NO_INDEX;
}

static test_status acquire_first(struct test_mode_set *set,
                                 const struct test_mode **mode)
{
    set->first_calls++;
    record_event(set, 'F');
    *mode = NULL;
    if (set->first_status != TEST_STATUS_SUCCESS) {
        return set->first_status;
    }
    if (set->count != 0u) {
        *mode = &set->modes[0];
    }
    return TEST_STATUS_SUCCESS;
}

static test_status acquire_next(struct test_mode_set *set,
                                const struct test_mode *current,
                                const struct test_mode **next)
{
    size_t index = mode_index(set, current);

    set->next_calls++;
    record_event(set, 'N');
    *next = NULL;
    if (index == TEST_NO_INDEX) {
        return TEST_STATUS_NEXT_ERROR;
    }
    if (index == set->next_error_index) {
        return set->next_error_status;
    }
    if (index == set->null_next_index) {
        return TEST_STATUS_SUCCESS;
    }
    if (index + 1u >= set->count) {
        return TEST_STATUS_NO_MORE;
    }
    *next = &set->modes[index + 1u];
    return TEST_STATUS_SUCCESS;
}

static test_status release_mode(struct test_mode_set *set,
                                const struct test_mode *mode)
{
    size_t index = mode_index(set, mode);

    set->release_calls++;
    record_event(set, 'R');
    if (index == TEST_NO_INDEX || index >= TEST_MAX_MODES) {
        return TEST_STATUS_RELEASE_ERROR;
    }
    set->release_calls_by_index[index]++;
    if (index == set->release_error_index) {
        return set->release_error_status;
    }
    return TEST_STATUS_SUCCESS;
}

static const struct test_mode_set_interface test_interface = {
    acquire_first,
    acquire_next,
    release_mode,
};

static struct test_mode_set make_mode_set(const struct test_mode *modes,
                                          size_t count)
{
    struct test_mode_set set;

    memset(&set, 0, sizeof(set));
    set.modes = modes;
    set.count = count;
    set.first_status = TEST_STATUS_SUCCESS;
    set.next_error_index = TEST_NO_INDEX;
    set.next_error_status = TEST_STATUS_NEXT_ERROR;
    set.null_next_index = TEST_NO_INDEX;
    set.release_error_index = TEST_NO_INDEX;
    set.release_error_status = TEST_STATUS_RELEASE_ERROR;
    return set;
}

static bool source_mode_matches(const struct test_device *device,
                                const struct test_mode *mode)
{
    if (mode == NULL || mode->kind != TEST_MODE_SOURCE) {
        return false;
    }
    return mode->width == device->width && mode->height == device->height &&
           (mode->stride == 0u || mode->stride >= device->width * 4u) &&
           (mode->pixel_format == TEST_PIXEL_A8R8G8B8 ||
            mode->pixel_format == TEST_PIXEL_X8R8G8B8) &&
           (mode->color_basis == TEST_COLOR_SCRGB ||
            mode->color_basis == TEST_COLOR_SRGB ||
            mode->color_basis == TEST_COLOR_UNINITIALIZED) &&
           mode->direct_access;
}

static bool target_mode_matches(const struct test_device *device,
                                const struct test_mode *mode)
{
    return mode != NULL && mode->kind == TEST_MODE_TARGET &&
           (mode->target_signal == device->target_signal ||
            mode->target_signal == 0u);
}

static test_status mode_set_needs_rebuild(
    const struct test_device *device,
    const struct test_mode_set_interface *interface,
    struct test_mode_set *set,
    bool *needs_rebuild,
    test_status invalid_set_status,
    test_mode_matcher matches)
{
    const struct test_mode *mode = NULL;
    test_status status;

    if (device == NULL || interface == NULL || set == NULL ||
        needs_rebuild == NULL || matches == NULL) {
        return TEST_STATUS_INVALID_ARGUMENT;
    }
    *needs_rebuild = true;
    status = interface->acquire_first(set, &mode);
    if (status == TEST_STATUS_NO_MORE ||
        (status_success(status) && mode == NULL)) {
        return TEST_STATUS_SUCCESS;
    }
    if (!status_success(status)) {
        return status;
    }
    *needs_rebuild = false;
    for (;;) {
        const struct test_mode *next = NULL;
        test_status release_status;

        if (!matches(device, mode)) {
            *needs_rebuild = true;
        }
        status = interface->acquire_next(set, mode, &next);
        release_status = interface->release(set, mode);
        mode = NULL;
        if (!status_success(release_status)) {
            if (next != NULL) {
                (void)interface->release(set, next);
            }
            return release_status;
        }
        if (status == TEST_STATUS_NO_MORE) {
            return TEST_STATUS_SUCCESS;
        }
        if (!status_success(status)) {
            return status;
        }
        if (next == NULL) {
            return invalid_set_status;
        }
        mode = next;
    }
}

static test_status AppleDisplaySourceModeSetNeedsRebuildPortable(
    const struct test_device *device,
    const struct test_mode_set_interface *interface,
    struct test_mode_set *set,
    bool *needs_rebuild)
{
    return mode_set_needs_rebuild(device, interface, set, needs_rebuild,
                                  TEST_STATUS_INVALID_SOURCE_SET,
                                  source_mode_matches);
}

static test_status AppleDisplayTargetModeSetNeedsRebuildPortable(
    const struct test_device *device,
    const struct test_mode_set_interface *interface,
    struct test_mode_set *set,
    bool *needs_rebuild)
{
    return mode_set_needs_rebuild(device, interface, set, needs_rebuild,
                                  TEST_STATUS_INVALID_TARGET_SET,
                                  target_mode_matches);
}

static struct test_mode source_mode(enum test_pixel_format pixel_format,
                                    enum test_color_basis color_basis,
                                    unsigned id,
                                    unsigned preference)
{
    struct test_mode mode;

    memset(&mode, 0, sizeof(mode));
    mode.kind = TEST_MODE_SOURCE;
    mode.id = id;
    mode.preference = preference;
    mode.width = 3024u;
    mode.height = 1964u;
    mode.stride = 12096u;
    mode.pixel_format = pixel_format;
    mode.color_basis = color_basis;
    mode.direct_access = true;
    return mode;
}

static struct test_mode target_mode(unsigned signal,
                                    unsigned id,
                                    unsigned preference)
{
    struct test_mode mode;

    memset(&mode, 0, sizeof(mode));
    mode.kind = TEST_MODE_TARGET;
    mode.id = id;
    mode.preference = preference;
    mode.target_signal = signal;
    return mode;
}

static void test_compatible_nonempty_sets_are_kept(void)
{
    const struct test_device device = {3024u, 1964u, 0x414u};
    struct test_mode source_modes[2];
    struct test_mode target_modes[2];
    struct test_mode_set set;
    bool rebuild = true;

    /* DMM may retain only the canonical X8/sRGB member of our two-mode set. */
    source_modes[0] = source_mode(TEST_PIXEL_X8R8G8B8, TEST_COLOR_SRGB,
                                  0xf00u, 73u);
    set = make_mode_set(source_modes, 1u);
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) == TEST_STATUS_SUCCESS,
          "source singleton status");
    check(!rebuild, "compatible source singleton is preserved");
    check(set.first_calls == 1u && set.next_calls == 1u &&
              set.release_calls == 1u,
          "source singleton is enumerated and released once");

    source_modes[0] = source_mode(TEST_PIXEL_A8R8G8B8, TEST_COLOR_SCRGB,
                                  1u, 0u);
    source_modes[1] = source_mode(TEST_PIXEL_X8R8G8B8, TEST_COLOR_SRGB,
                                  999u, 99u);
    set = make_mode_set(source_modes, 2u);
    rebuild = true;
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) == TEST_STATUS_SUCCESS,
          "source full set status");
    check(!rebuild, "compatible source set is preserved");
    check(set.release_calls_by_index[0] == 1u &&
              set.release_calls_by_index[1] == 1u,
          "all compatible source members are released");

    /* DMM canonicalizes pixel layout and color basis independently.  These
     * cross-products are valid constraining modes even though the driver's
     * seed modes use the two conventional pairs. */
    source_modes[0] = source_mode(TEST_PIXEL_A8R8G8B8, TEST_COLOR_SRGB,
                                  0x21u, 17u);
    source_modes[1] = source_mode(TEST_PIXEL_X8R8G8B8, TEST_COLOR_SCRGB,
                                  0x22u, 18u);
    set = make_mode_set(source_modes, 2u);
    rebuild = true;
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) == TEST_STATUS_SUCCESS,
          "DMM-canonical source cross-products status");
    check(!rebuild,
          "DMM-canonical source cross-products are preserved");

    target_modes[0] = target_mode(device.target_signal, 4u, 0u);
    target_modes[1] = target_mode(device.target_signal, 4004u, 100u);
    set = make_mode_set(target_modes, 2u);
    rebuild = true;
    check(AppleDisplayTargetModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) == TEST_STATUS_SUCCESS,
          "target compatible status");
    check(!rebuild,
          "functional target match ignores mode identity and preference");

    target_modes[0] = target_mode(0u, 0x31u, 77u);
    set = make_mode_set(target_modes, 1u);
    rebuild = true;
    check(AppleDisplayTargetModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) == TEST_STATUS_SUCCESS,
          "DMM-owned timing-unspecified target status");
    check(!rebuild,
          "DMM-owned timing-unspecified fixed-panel target is preserved");
}

static void test_empty_sets_are_rebuilt(void)
{
    const struct test_device device = {3024u, 1964u, 0x414u};
    struct test_mode_set set = make_mode_set(NULL, 0u);
    bool rebuild = false;

    set.first_status = TEST_STATUS_NO_MORE;
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) == TEST_STATUS_SUCCESS,
          "empty no-more status");
    check(rebuild, "empty no-more source set is rebuilt");
    check(set.release_calls == 0u, "empty source set releases nothing");

    set = make_mode_set(NULL, 0u);
    rebuild = false;
    check(AppleDisplayTargetModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) == TEST_STATUS_SUCCESS,
          "empty success-null status");
    check(rebuild, "empty success-null target set is rebuilt");
    check(set.release_calls == 0u, "empty target set releases nothing");
}

static void test_foreign_members_force_rebuild(void)
{
    const struct test_device device = {3024u, 1964u, 0x414u};
    struct test_mode source_modes[2];
    struct test_mode target_modes[2];
    struct test_mode_set set;
    bool rebuild = false;

    source_modes[0] = source_mode(TEST_PIXEL_X8R8G8B8, TEST_COLOR_SRGB,
                                  1u, 0u);
    source_modes[1] = source_mode(TEST_PIXEL_A8R8G8B8, TEST_COLOR_SRGB,
                                  2u, 0u);
    source_modes[1].direct_access = false;
    set = make_mode_set(source_modes, 2u);
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) == TEST_STATUS_SUCCESS,
          "foreign source status");
    check(rebuild, "foreign source member forces rebuild");
    check(set.release_calls == 2u,
          "foreign source does not truncate enumeration or leak modes");

    target_modes[0] = target_mode(device.target_signal, 1u, 0u);
    target_modes[1] = target_mode(device.target_signal + 1u, 2u, 0u);
    set = make_mode_set(target_modes, 2u);
    rebuild = false;
    check(AppleDisplayTargetModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) == TEST_STATUS_SUCCESS,
          "foreign target status");
    check(rebuild, "foreign target member forces rebuild");
    check(set.release_calls == 2u,
          "foreign target does not truncate enumeration or leak modes");
}

static void test_iterator_error_and_release_discipline(void)
{
    const struct test_device device = {3024u, 1964u, 0x414u};
    struct test_mode modes[2];
    struct test_mode_set set;
    bool rebuild = false;

    modes[0] = source_mode(TEST_PIXEL_X8R8G8B8, TEST_COLOR_SRGB, 1u, 0u);
    modes[1] = source_mode(TEST_PIXEL_A8R8G8B8, TEST_COLOR_SCRGB, 2u, 0u);

    set = make_mode_set(modes, 2u);
    set.first_status = TEST_STATUS_FIRST_ERROR;
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) ==
              TEST_STATUS_FIRST_ERROR,
          "acquire-first error is propagated");
    check(rebuild, "error defaults to rebuild");
    check(set.release_calls == 0u,
          "failed acquire-first has no object to release");

    set = make_mode_set(modes, 2u);
    set.next_error_index = 0u;
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) ==
              TEST_STATUS_NEXT_ERROR,
          "acquire-next error is propagated");
    check(set.release_calls_by_index[0] == 1u,
          "current mode is released after acquire-next error");
    check(set.event_count == 3u && memcmp(set.events, "FNR", 3u) == 0,
          "acquire-next precedes current-mode release");

    set = make_mode_set(modes, 2u);
    set.release_error_index = 0u;
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) ==
              TEST_STATUS_RELEASE_ERROR,
          "release error takes precedence");
    check(set.release_calls_by_index[0] == 1u &&
              set.release_calls_by_index[1] == 1u,
          "newly acquired next mode is released on current release failure");
    check(set.event_count == 4u && memcmp(set.events, "FNRR", 4u) == 0,
          "release-failure cleanup follows production callback order");

    set = make_mode_set(modes, 2u);
    set.null_next_index = 0u;
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, &rebuild) ==
              TEST_STATUS_INVALID_SOURCE_SET,
          "success-null acquire-next is rejected");
    check(set.release_calls_by_index[0] == 1u,
          "success-null still releases the current mode");

    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              NULL, &test_interface, &set, &rebuild) ==
              TEST_STATUS_INVALID_ARGUMENT,
          "NULL device is rejected");
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, NULL, &set, &rebuild) == TEST_STATUS_INVALID_ARGUMENT,
          "NULL interface is rejected");
    check(AppleDisplaySourceModeSetNeedsRebuildPortable(
              &device, &test_interface, &set, NULL) ==
              TEST_STATUS_INVALID_ARGUMENT,
          "NULL output is rejected");
}

int main(void)
{
    test_compatible_nonempty_sets_are_kept();
    test_empty_sets_are_rebuilt();
    test_foreign_members_force_rebuild();
    test_iterator_error_and_release_discipline();
    puts("apple-display-mode-set-rebuild: fixed-point behavior passed");
    return 0;
}
