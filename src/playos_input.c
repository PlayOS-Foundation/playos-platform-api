/**
 * playos_input.c — PlayOS logical controller input implementation
 *
 * Dispatches to the configured backend (evdev for Sprint 3).
 * Strips reserved buttons (SYSTEM, QUICK_MENU, POWER) from game-facing
 * snapshots.
 *
 * SPDX-License-Identifier: MIT
 */

#include "playos/playos_input.h"

#ifdef PLAYOS_BACKEND_EVDEV
#include "backends/backend_evdev.h"
#else
/* Stub backend — always reports no controller */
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

