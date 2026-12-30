/**
 * backend_stub.h — Internal header for the stub input backend
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef BACKEND_STUB_H
#define BACKEND_STUB_H

#include <stddef.h>

#include "playos/playos_input.h"

/**
 * Returns 1 if the primary controller is connected, 0 otherwise.
 * Stub: always returns 0 (no controller).
 */
int backend_stub_controller_connected(void);

/**
 * Fills *state with the current controller snapshot.
 * Stub: zeroes the state and returns -1.
 *
 * @return -1 (no controller available).
 */
int backend_stub_get_controller_state(PlayOSControllerState *state);

/**
 * Pure key -> controller mapping (Sprint 15, T5).
 *
 * Given a bitmap of currently-pressed key codes (indexed by code, `count` bytes),
 * fill *state and return 1 when anything is held. Kept separate from the evdev
 * read so it is unit-testable without hardware.
 */
int backend_stub_state_from_keys(const unsigned char *pressed, size_t count,
                                 PlayOSControllerState *state);

int backend_stub_touch_supported(void);
int backend_stub_get_touch_state(PlayOSTouchPoint *points, int max_points);

/* Sprint 124: deterministic "unsupported" haptics/hotplug results. */
int      backend_stub_haptics_supported(void);
int      backend_stub_set_rumble(uint16_t strong, uint16_t weak,
                                 uint32_t duration_ms);
int      backend_stub_stop_rumble(void);
uint32_t backend_stub_controller_generation(void);
int      backend_stub_get_controller_info(PlayOSControllerInfo *out);

#endif /* BACKEND_STUB_H */
