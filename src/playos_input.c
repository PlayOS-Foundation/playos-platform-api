/**
 * playos_input.c — PlayOS logical controller input implementation
 *
 * Dispatches to the configured backend (evdev for Sprint 3).
 * Strips reserved buttons (SYSTEM, QUICK_MENU, POWER) from game-facing
 * snapshots.
 *
 * Sprint 124 adds controller identity/hotplug and haptics: the public layer
 * validates/clamps rumble intensities and durations, then forwards the scaled
 * values to the backend. The stub backend returns deterministic "unsupported"
 * results; host tests enable PLAYOS_INPUT_TEST_HOOKS for a scriptable fake.
 *
 * SPDX-License-Identifier: MIT
 */

#include "playos_input_internal.h"

#include <errno.h>
#include <float.h>
#include <stdint.h>
#include <string.h>

#ifdef PLAYOS_BACKEND_EVDEV
#include "backends/backend_evdev.h"
#else
#include "backends/backend_stub.h"
#endif

/* Reserved button mask: SYSTEM, QUICK_MENU and POWER must never reach
 * games. POWER is currently only produced by the trusted shell's own evdev
 * path (the backend never opens the ACPI power node), but stripping it here
 * keeps the "reserved buttons are game-invisible" contract airtight if a
 * backend ever maps KEY_POWER. */
#define PLAYOS_RESERVED_BUTTONS \
    (PLAYOS_BUTTON_SYSTEM | PLAYOS_BUTTON_QUICK_MENU | PLAYOS_BUTTON_POWER)

int playos_input_controller_connected(void)
{
#ifdef PLAYOS_BACKEND_EVDEV
    return backend_evdev_controller_connected();
#else
    return 0;
#endif
}

int playos_input_get_controller_state(PlayOSControllerState *state)
{
    if (!state) return -1;

#ifdef PLAYOS_BACKEND_EVDEV
    if (backend_evdev_get_controller_state(state) != 0)
        return -1;
#else
    /* Stub: zero-initialize */
    state->buttons = 0;
    for (int i = 0; i < PLAYOS_AXIS_COUNT; i++)
        state->axes[i] = 0.0f;
    state->timestamp_us = 0;
    return -1;
#endif

    /* Strip reserved buttons from game-facing snapshots */
    state->buttons &= ~PLAYOS_RESERVED_BUTTONS;

    return 0;
}

/* Touch (Sprint 17, ADR-0013): same evdev path as the controller. */
#ifdef PLAYOS_BACKEND_EVDEV
int
playos_input_touch_supported(void)
{
    return backend_evdev_touch_supported();
}

int
playos_input_get_touch_state(PlayOSTouchPoint *points, int max_points)
{
    return backend_evdev_get_touch_state(points, max_points);
}
#else
int
playos_input_touch_supported(void)
{
    return backend_stub_touch_supported();
}

int
playos_input_get_touch_state(PlayOSTouchPoint *points, int max_points)
{
    return backend_stub_get_touch_state(points, max_points);
}
#endif

/* ── Controller identity, hotplug and haptics (Sprint 124) ──────────────── */

static int input_float_finite(float v)
{
    return v == v && v >= -FLT_MAX && v <= FLT_MAX;
}

/* Finite intensity -> 0..65535 (rounded), clamped to 0..1. */
static uint16_t input_rumble_magnitude(float v)
{
    if (v <= 0.0f)
        return 0;
    if (v >= 1.0f)
        return 65535u;
    return (uint16_t)(v * 65535.0f + 0.5f);
}

#ifdef PLAYOS_INPUT_TEST_HOOKS

struct input_fake_state {
    int      haptics_supported;
    int      connected;
    char     id[PLAYOS_CONTROLLER_ID_MAX];
    char     name[PLAYOS_CONTROLLER_NAME_MAX];
    uint32_t capabilities;
    uint32_t generation;
    int      set_rc;
    int      stop_rc;
    int      set_calls;
    int      stop_calls;
    uint16_t last_strong;
    uint16_t last_weak;
    uint32_t last_duration;
    int      rumble_active;
};

static struct input_fake_state g_fake;
static int g_fake_enabled;

static void fake_copy(char *dst, size_t dst_sz, const char *src)
{
    size_t n = 0;
    if (!dst || dst_sz == 0)
        return;
    if (src) {
        while (src[n] != '\0' && n + 1 < dst_sz)
            n++;
    }
    if (n > 0)
        memcpy(dst, src, n);
    dst[n] = '\0';
}

static int fake_haptics_supported(void)
{
    return (g_fake.connected && g_fake.haptics_supported) ? 1 : 0;
}

static int fake_set_rumble(uint16_t strong, uint16_t weak, uint32_t duration_ms)
{
    g_fake.set_calls++;
    if (!g_fake.connected)
        return -ENODEV;
    if (!g_fake.haptics_supported)
        return -ENOTSUP;
    if (g_fake.set_rc != 0)
        return g_fake.set_rc;
    g_fake.last_strong = strong;
    g_fake.last_weak = weak;
    g_fake.last_duration = duration_ms;
    g_fake.rumble_active = 1;
    return 0;
}

static int fake_stop_rumble(void)
{
    g_fake.stop_calls++;
    if (!g_fake.connected)
        return -ENODEV;
    if (!g_fake.haptics_supported)
        return -ENOTSUP;
    if (g_fake.stop_rc != 0)
        return g_fake.stop_rc;
    g_fake.rumble_active = 0;
    return 0;
}

static uint32_t fake_generation(void)
{
    return g_fake.generation;
}

static int fake_get_info(PlayOSControllerInfo *out)
{
    memset(out, 0, sizeof(*out));
    out->generation = g_fake.generation;
    if (g_fake.connected) {
        out->connected = 1;
        fake_copy(out->id, sizeof(out->id), g_fake.id);
        fake_copy(out->name, sizeof(out->name), g_fake.name);
        out->capabilities = g_fake.capabilities;
    }
    return 0;
}

void playos__input_test_reset(void)
{
    memset(&g_fake, 0, sizeof(g_fake));
    g_fake_enabled = 0;
}

void playos__input_test_enable(int enable)
{
    g_fake_enabled = enable ? 1 : 0;
}

void playos__input_test_set_haptics(int supported)
{
    g_fake.haptics_supported = supported ? 1 : 0;
}

void playos__input_test_set_controller(int connected, const char *id,
                                       const char *name,
                                       uint32_t capabilities, uint32_t generation)
{
    g_fake.connected = connected ? 1 : 0;
    fake_copy(g_fake.id, sizeof(g_fake.id), id ? id : "");
    fake_copy(g_fake.name, sizeof(g_fake.name), name ? name : "");
    g_fake.capabilities = capabilities;
    g_fake.generation = generation;
}

void playos__input_test_set_errors(int set_rc, int stop_rc)
{
    g_fake.set_rc = set_rc;
    g_fake.stop_rc = stop_rc;
}

int playos__input_test_set_calls(void)
{
    return g_fake.set_calls;
}

int playos__input_test_stop_calls(void)
{
    return g_fake.stop_calls;
}

uint16_t playos__input_test_last_strong(void)
{
    return g_fake.last_strong;
}

uint16_t playos__input_test_last_weak(void)
{
    return g_fake.last_weak;
}

uint32_t playos__input_test_last_duration(void)
{
    return g_fake.last_duration;
}

int playos__input_test_rumble_active(void)
{
    return g_fake.rumble_active;
}

#endif /* PLAYOS_INPUT_TEST_HOOKS */

static int input_haptics_supported(void)
{
#ifdef PLAYOS_BACKEND_EVDEV
    return backend_evdev_haptics_supported();
#elif defined(PLAYOS_INPUT_TEST_HOOKS)
    return g_fake_enabled ? fake_haptics_supported()
                          : backend_stub_haptics_supported();
#else
    return backend_stub_haptics_supported();
#endif
}

static int input_set_rumble(uint16_t strong, uint16_t weak, uint32_t duration_ms)
{
#ifdef PLAYOS_BACKEND_EVDEV
    return backend_evdev_set_rumble(strong, weak, duration_ms);
#elif defined(PLAYOS_INPUT_TEST_HOOKS)
    return g_fake_enabled ? fake_set_rumble(strong, weak, duration_ms)
                          : backend_stub_set_rumble(strong, weak, duration_ms);
#else
    return backend_stub_set_rumble(strong, weak, duration_ms);
#endif
}

static int input_stop_rumble(void)
{
#ifdef PLAYOS_BACKEND_EVDEV
    return backend_evdev_stop_rumble();
#elif defined(PLAYOS_INPUT_TEST_HOOKS)
    return g_fake_enabled ? fake_stop_rumble()
                          : backend_stub_stop_rumble();
#else
    return backend_stub_stop_rumble();
#endif
}

static uint32_t input_controller_generation(void)
{
#ifdef PLAYOS_BACKEND_EVDEV
    return backend_evdev_controller_generation();
#elif defined(PLAYOS_INPUT_TEST_HOOKS)
    return g_fake_enabled ? fake_generation()
                          : backend_stub_controller_generation();
#else
    return backend_stub_controller_generation();
#endif
}

static int input_get_controller_info(PlayOSControllerInfo *out)
{
#ifdef PLAYOS_BACKEND_EVDEV
    return backend_evdev_get_controller_info(out);
#elif defined(PLAYOS_INPUT_TEST_HOOKS)
    return g_fake_enabled ? fake_get_info(out)
                          : backend_stub_get_controller_info(out);
#else
    return backend_stub_get_controller_info(out);
#endif
}

int playos_input_haptics_supported(void)
{
    return input_haptics_supported() ? 1 : 0;
}

int playos_input_set_rumble(float low, float high, uint32_t duration_ms)
{
    if (!input_float_finite(low) || !input_float_finite(high))
        return -EINVAL;

    if (duration_ms == 0)
        return input_stop_rumble();

    if (duration_ms > PLAYOS_RUMBLE_MAX_DURATION_MS)
        duration_ms = PLAYOS_RUMBLE_MAX_DURATION_MS;

    return input_set_rumble(input_rumble_magnitude(low),
                            input_rumble_magnitude(high), duration_ms);
}

int playos_input_stop_rumble(void)
{
    return input_stop_rumble();
}

uint32_t playos_input_controller_generation(void)
{
    return input_controller_generation();
}

int playos_input_get_controller_info(PlayOSControllerInfo *out)
{
    if (!out)
        return -1;
    return input_get_controller_info(out);
}

void playos__input_on_lifecycle(PlayOSLifecycleEvent ev)
{
    if (ev == PLAYOS_LIFECYCLE_BACKGROUND ||
        ev == PLAYOS_LIFECYCLE_SUSPEND ||
        ev == PLAYOS_LIFECYCLE_TERMINATE)
        (void)playos_input_stop_rumble();
}

/* ── Text entry / OSK (Sprint 17, ADR-0013) ────────────────────────────────
 *
 * The Wayland transport is provided by the raylib PlayOS backend, which owns
 * the client's connection. The hooks are declared weak so this library keeps
 * working — reporting "unsupported" and delivering no events — on builds that
 * do not link the PlayOS backend (the desktop SDK profile, host tests). On
 * device libraylib defines the strong symbols and the dynamic linker binds
 * these references to them.
 */
#if defined(__GNUC__)
#define PLAYOS_WEAK __attribute__((weak))
#else
#define PLAYOS_WEAK
#endif

int  playos__platform_text_supported(void) PLAYOS_WEAK;
int  playos__platform_text_request(const PlayOSTextRequest *req) PLAYOS_WEAK;
void playos__platform_text_cancel(void) PLAYOS_WEAK;
int  playos__platform_text_poll(PlayOSTextEvent *ev) PLAYOS_WEAK;

static int g_text_active;

int
playos_input_text_supported(void)
{
    return playos__platform_text_supported
               ? playos__platform_text_supported()
               : 0;
}

int
playos_input_request_text(const PlayOSTextRequest *req)
{
    if (!req || !playos__platform_text_request)
        return -1;

    if (playos__platform_text_request(req) != 0)
        return -1;

    g_text_active = 1;
    return 0;
}

void
playos_input_cancel_text(void)
{
    if (playos__platform_text_cancel)
        playos__platform_text_cancel();
    g_text_active = 0;
}

int
playos_input_text_active(void)
{
    return g_text_active;
}

int
playos_input_poll_text(PlayOSTextEvent *ev)
{
    if (!ev || !playos__platform_text_poll)
        return 0;

    if (!playos__platform_text_poll(ev))
        return 0;

    if (ev->type == PLAYOS_TEXT_EVENT_COMMITTED ||
        ev->type == PLAYOS_TEXT_EVENT_CANCELLED)
        g_text_active = 0;

    return 1;
}
