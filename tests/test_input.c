/*
 * tests/test_input.c — host tests for S124 input haptics/hotplug/controller info
 *
 * Runs against the stub build with PLAYOS_INPUT_TEST_HOOKS: stub parity is
 * checked with the fake disabled, then the scriptable fake backend drives
 * validation/clamping, error codes, generation/info and lifecycle cleanup.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "playos/playos_input.h"
#include "playos_input_internal.h"

static int failures = 0;

#define CHECK(cond, name)                                                  \
    do {                                                                   \
        if (cond) {                                                        \
            printf("PASS: %s\n", name);                                    \
        } else {                                                           \
            printf("FAIL: %s\n", name);                                    \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static void
test_stub_parity(void)
{
    PlayOSControllerInfo info;

    playos__input_test_reset();

    CHECK(playos_input_haptics_supported() == 0, "stub haptics unsupported");
    CHECK(playos_input_set_rumble(0.5f, 0.5f, 250) == -ENOTSUP,
          "stub set_rumble returns -ENOTSUP");
    CHECK(playos_input_stop_rumble() == -ENOTSUP,
          "stub stop_rumble returns -ENOTSUP");
    CHECK(playos_input_controller_generation() == 0,
          "stub generation is 0");

    memset(&info, 0xFF, sizeof(info));
    CHECK(playos_input_get_controller_info(NULL) == -1,
          "get_controller_info(NULL) returns -1");
    CHECK(playos_input_get_controller_info(&info) == 0,
          "stub get_controller_info returns 0");
    CHECK(info.connected == 0 && info.id[0] == '\0' && info.name[0] == '\0' &&
              info.capabilities == 0 && info.generation == 0,
          "stub controller info is disconnected/zeroed");

    /* Existing stub controller semantics stay unchanged. */
    CHECK(playos_input_controller_connected() == 0,
          "stub controller_connected stays 0");
}

static void
test_validation(void)
{
    playos__input_test_reset();
    playos__input_test_enable(1);
    playos__input_test_set_haptics(1);
    playos__input_test_set_controller(1, "0003:045e:028e",
                                      "Microsoft X-Box 360 pad",
                                      PLAYOS_CONTROLLER_CAP_HAPTICS, 3);

    CHECK(playos_input_set_rumble(NAN, 0.5f, 100) == -EINVAL,
          "NaN low -> -EINVAL");
    CHECK(playos_input_set_rumble(0.5f, NAN, 100) == -EINVAL,
          "NaN high -> -EINVAL");
    CHECK(playos_input_set_rumble(INFINITY, 0.5f, 100) == -EINVAL,
          "+Inf low -> -EINVAL");
    CHECK(playos_input_set_rumble(0.5f, -INFINITY, 100) == -EINVAL,
          "-Inf high -> -EINVAL");
    CHECK(playos__input_test_set_calls() == 0,
          "invalid intensities never reach the backend");

    /* duration 0 stops, but intensities are validated first. */
    CHECK(playos_input_set_rumble(NAN, 0.5f, 0) == -EINVAL,
          "NaN with duration 0 still -> -EINVAL");
    CHECK(playos__input_test_stop_calls() == 0,
          "invalid duration-0 call does not stop");
    CHECK(playos_input_set_rumble(0.0f, 0.0f, 0) == 0,
          "valid duration 0 performs stop");
    CHECK(playos__input_test_stop_calls() == 1,
          "duration 0 routed to stop");
    CHECK(playos__input_test_set_calls() == 0,
          "duration 0 did not start a rumble");
}

static void
test_rumble_scaling(void)
{
    playos__input_test_reset();
    playos__input_test_enable(1);
    playos__input_test_set_haptics(1);
    playos__input_test_set_controller(1, "0003:045e:028e",
                                      "Microsoft X-Box 360 pad",
                                      PLAYOS_CONTROLLER_CAP_HAPTICS, 5);

    CHECK(playos_input_set_rumble(0.4f, 0.8f, 250) == 0,
          "set_rumble accepts bounded pulse");
    CHECK(playos__input_test_set_calls() == 1, "backend set called once");
    CHECK(playos__input_test_last_strong() == (uint16_t)(0.4f * 65535.0f + 0.5f),
          "low maps to strong magnitude");
    CHECK(playos__input_test_last_weak() == (uint16_t)(0.8f * 65535.0f + 0.5f),
          "high maps to weak magnitude");
    CHECK(playos__input_test_last_duration() == 250,
          "duration preserved within range");
    CHECK(playos__input_test_rumble_active() == 1, "rumble marked active");

    CHECK(playos_input_set_rumble(0.5f, 0.5f, 1) == 0,
          "duration lower bound accepted");
    CHECK(playos__input_test_last_strong() == 32768,
          "0.5 rounds to 32768");
    CHECK(playos__input_test_last_weak() == 32768,
          "0.5 rounds to 32768 (weak)");
    CHECK(playos__input_test_last_duration() == 1,
          "duration 1 preserved");

    CHECK(playos_input_set_rumble(-2.0f, 2.0f, 9000) == 0,
          "out-of-range intensities clamp");
    CHECK(playos__input_test_last_strong() == 0,
          "negative intensity clamps to 0");
    CHECK(playos__input_test_last_weak() == 65535,
          ">1 intensity clamps to 65535");
    CHECK(playos__input_test_last_duration() == PLAYOS_RUMBLE_MAX_DURATION_MS,
          "duration clamps to 5000 ms");

    CHECK(playos_input_set_rumble(1.0f, 0.0f, 5000) == 0,
          "duration 5000 accepted");
    CHECK(playos__input_test_last_duration() == 5000,
          "duration 5000 preserved");
}

static void
test_errors_and_info(void)
{
    PlayOSControllerInfo info;

    playos__input_test_reset();
    playos__input_test_enable(1);

    /* Disconnected controller: ENODEV, info reports disconnected. */
    playos__input_test_set_controller(0, "stale", "stale",
                                      0, 9);
    CHECK(playos_input_haptics_supported() == 0,
          "disconnected haptics_supported is 0");
    CHECK(playos_input_set_rumble(0.2f, 0.2f, 100) == -ENODEV,
          "disconnected set_rumble -> -ENODEV");
    CHECK(playos_input_stop_rumble() == -ENODEV,
          "disconnected stop_rumble -> -ENODEV");
    CHECK(playos_input_controller_generation() == 9,
          "disconnected generation retained");
    CHECK(playos_input_get_controller_info(&info) == 0,
          "disconnected get_controller_info returns 0");
    CHECK(info.connected == 0 && info.id[0] == '\0' &&
              info.name[0] == '\0' && info.capabilities == 0 &&
              info.generation == 9,
          "disconnected info has empty fields and retained generation");

    /* Connected without haptics: ENOTSUP. */
    playos__input_test_set_controller(1, "0003:045e:028e", "Plain Pad",
                                      0, 10);
    CHECK(playos_input_haptics_supported() == 0,
          "connected without haptics reports unsupported");
    CHECK(playos_input_set_rumble(0.2f, 0.2f, 100) == -ENOTSUP,
          "connected without haptics set -> -ENOTSUP");
    CHECK(playos_input_stop_rumble() == -ENOTSUP,
          "connected without haptics stop -> -ENOTSUP");

    /* Identity/info fields. */
    playos__input_test_set_haptics(1);
    playos__input_test_set_controller(1, "0003:045e:028e",
                                      "Microsoft X-Box 360 pad",
                                      PLAYOS_CONTROLLER_CAP_HAPTICS, 11);
    CHECK(playos_input_haptics_supported() == 1,
          "connected with haptics reports supported");
    CHECK(playos_input_get_controller_info(&info) == 0,
          "connected get_controller_info returns 0");
    CHECK(info.connected == 1, "info connected");
    CHECK(strcmp(info.id, "0003:045e:028e") == 0, "info id");
    CHECK(strcmp(info.name, "Microsoft X-Box 360 pad") == 0, "info name");
    CHECK(info.capabilities == PLAYOS_CONTROLLER_CAP_HAPTICS,
          "info capabilities haptics bit");
    CHECK(info.generation == 11, "info generation");

    /* Backend I/O errors bubble up unchanged. */
    playos__input_test_set_errors(-EIO, -EIO);
    CHECK(playos_input_set_rumble(0.2f, 0.2f, 100) == -EIO,
          "backend set error -> -EIO");
    CHECK(playos_input_stop_rumble() == -EIO,
          "backend stop error -> -EIO");
    playos__input_test_set_errors(0, 0);

    /* Generation transitions observed through the public API. */
    playos__input_test_set_controller(0, "", "", 0, 12);
    CHECK(playos_input_controller_generation() == 12,
          "disconnect generation observed");
    playos__input_test_set_controller(1, "0003:045e:028e", "Pad",
                                      PLAYOS_CONTROLLER_CAP_HAPTICS, 13);
    CHECK(playos_input_controller_generation() == 13,
          "reconnect generation observed");
    CHECK(playos_input_get_controller_info(&info) == 0 &&
              info.generation == 13,
          "info generation tracks reconnect");
}

static void
test_lifecycle_cleanup(void)
{
    int stops;

    playos__input_test_reset();
    playos__input_test_enable(1);
    playos__input_test_set_haptics(1);
    playos__input_test_set_controller(1, "0003:045e:028e", "Pad",
                                      PLAYOS_CONTROLLER_CAP_HAPTICS, 4);

    CHECK(playos_input_set_rumble(0.4f, 0.8f, 250) == 0,
          "rumble active before lifecycle");
    CHECK(playos__input_test_rumble_active() == 1, "rumble marked active");

    stops = playos__input_test_stop_calls();
    playos__input_on_lifecycle(PLAYOS_LIFECYCLE_FOREGROUND);
    playos__input_on_lifecycle(PLAYOS_LIFECYCLE_RESUME);
    CHECK(playos__input_test_stop_calls() == stops &&
              playos__input_test_rumble_active() == 1,
          "FOREGROUND/RESUME do not clear rumble");

    playos__input_on_lifecycle(PLAYOS_LIFECYCLE_BACKGROUND);
    CHECK(playos__input_test_stop_calls() == stops + 1 &&
              playos__input_test_rumble_active() == 0,
          "BACKGROUND stops rumble");

    CHECK(playos_input_set_rumble(0.4f, 0.8f, 250) == 0,
          "rumble re-armed");
    playos__input_on_lifecycle(PLAYOS_LIFECYCLE_SUSPEND);
    CHECK(playos__input_test_stop_calls() == stops + 2 &&
              playos__input_test_rumble_active() == 0,
          "SUSPEND stops rumble");

    CHECK(playos_input_set_rumble(0.4f, 0.8f, 250) == 0,
          "rumble re-armed before terminate");
    playos__input_on_lifecycle(PLAYOS_LIFECYCLE_TERMINATE);
    CHECK(playos__input_test_stop_calls() == stops + 3 &&
              playos__input_test_rumble_active() == 0,
          "TERMINATE stops rumble");
}

int
main(void)
{
    test_stub_parity();
    test_validation();
    test_rumble_scaling();
    test_errors_and_info();
    test_lifecycle_cleanup();

    if (failures) {
        printf("FAIL: %d input test(s) failed\n", failures);
        return 1;
    }
    printf("PASS: input haptics/hotplug/controller info\n");
    return 0;
}
