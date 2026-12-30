/**
 * backend_evdev.h — Internal header for the evdev input backend
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef BACKEND_EVDEV_H
#define BACKEND_EVDEV_H

#include "playos/playos_input.h"

/**
 * Returns 1 if the primary controller is connected, 0 otherwise.
 */
int backend_evdev_controller_connected(void);

/**
 * Fills *state with the current controller snapshot.
 * Reserved buttons are NOT stripped here — that's done by the public API layer.
 *
 * @return 0 on success, -1 if no controller is connected or on error.
 */
int backend_evdev_get_controller_state(PlayOSControllerState *state);

/**
 * Returns 1 if a touch panel is connected, 0 otherwise.
 */
int backend_evdev_touch_supported(void);

/**
 * Fills up to max_points entries of points with the current touch snapshot.
 *
 * @return Number of active points, or -1 if no panel is present.
 */
int backend_evdev_get_touch_state(PlayOSTouchPoint *points, int max_points);

/* Sprint 124: controller identity/hotplug and haptics. */
int      backend_evdev_haptics_supported(void);
int      backend_evdev_set_rumble(uint16_t strong, uint16_t weak,
                                  uint32_t duration_ms);
int      backend_evdev_stop_rumble(void);
uint32_t backend_evdev_controller_generation(void);
int      backend_evdev_get_controller_info(PlayOSControllerInfo *out);

#endif /* BACKEND_EVDEV_H */
