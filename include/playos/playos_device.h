/**
 * playos_device.h — PlayOS device profile and capability API (Sprint 88)
 *
 * Read-only view of the active device profile installed at
 * /usr/share/playos/device-profile.json (Sprint 87). The profile is loaded
 * once per process into immutable static data; a missing, malformed or
 * unsupported profile falls back to a built-in generic profile with id
 * "generic" and name "Generic fallback".
 *
 * Capability semantics: `supported` is what the profile declares, `probed`
 * is what runtime hardware probing finds. `playos_device_has_capability()`
 * returns effective = supported AND probed. Unknown capability ids return 0.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PLAYOS_DEVICE_H
#define PLAYOS_DEVICE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Logical input actions resolved from the active profile or built-in defaults. */
typedef enum {
    PLAYOS_DEVICE_ACTION_UNKNOWN = 0,
    PLAYOS_DEVICE_ACTION_HOME,
    PLAYOS_DEVICE_ACTION_QUICK_SETTINGS,
    PLAYOS_DEVICE_ACTION_VOLUME_UP,
    PLAYOS_DEVICE_ACTION_VOLUME_DOWN,
    PLAYOS_DEVICE_ACTION_DPAD_UP,
    PLAYOS_DEVICE_ACTION_DPAD_DOWN,
    PLAYOS_DEVICE_ACTION_DPAD_LEFT,
    PLAYOS_DEVICE_ACTION_DPAD_RIGHT,
    PLAYOS_DEVICE_ACTION_BUTTON_A,
    PLAYOS_DEVICE_ACTION_BUTTON_B,
    PLAYOS_DEVICE_ACTION_BUTTON_X,
    PLAYOS_DEVICE_ACTION_BUTTON_Y,
    PLAYOS_DEVICE_ACTION_LEFT_STICK_X,
    PLAYOS_DEVICE_ACTION_LEFT_STICK_Y,
    PLAYOS_DEVICE_ACTION_RIGHT_STICK_X,
    PLAYOS_DEVICE_ACTION_RIGHT_STICK_Y,
    PLAYOS_DEVICE_ACTION_LEFT_TRIGGER,
    PLAYOS_DEVICE_ACTION_RIGHT_TRIGGER,
    PLAYOS_DEVICE_ACTION_START,
    PLAYOS_DEVICE_ACTION_SELECT
} PlayOSDeviceInputAction;

/**
 * Active profile stable id (e.g. "rog-ally", "generic-desktop").
 * Returns "generic" for the built-in fallback. Valid for process lifetime.
 */
const char *playos_device_profile_id(void);

/**
 * Active profile human-readable name. Returns "Generic fallback" for the
 * built-in fallback. Valid for process lifetime.
 */
const char *playos_device_profile_name(void);

/**
 * Profile schema version: 1 for an installed v1 profile, 0 for the built-in
 * fallback.
 */
int playos_device_profile_schema_version(void);

/**
 * SHA-256 hex digest of the installed device-profile.json bytes, or an empty
 * string when the built-in fallback is active. Valid for process lifetime.
 */
const char *playos_device_profile_hash(void);

/**
 * Effective capability: profile-supported AND runtime-probe-present.
 *
 * @param  id  Capability id, e.g. "power.battery" or "display.brightness".
 * @return  1 if effective, 0 otherwise (unknown ids return 0).
 */
int playos_device_has_capability(const char *id);

/**
 * Whether the active profile declares the capability (built-in fallback
 * declares only the required baseline: input.basic and display.info).
 */
int playos_device_capability_supported(const char *id);

/**
 * Whether runtime probing finds the capability present. Independent of the
 * profile declaration; unknown ids return 0.
 */
int playos_device_capability_probed(const char *id);

/**
 * Resolve an evdev code (BTN_*, KEY_* or ABS_*) to a logical action.
 *
 * Resolution order: active profile input mapping, then built-in Xbox/ASUS
 * defaults (so a missing profile never disables input), then UNKNOWN.
 */
PlayOSDeviceInputAction playos_device_input_action(uint32_t evdev_code);

/**
 * Return the profile's alias string for a logical input field name, e.g.
 * "home_button" -> "asus_armoury", "dpad_up" -> "BTN_DPAD_UP".
 *
 * Returns NULL when the field is absent or the built-in fallback is active;
 * callers apply their built-in alias sets in that case. Valid for process
 * lifetime.
 */
const char *playos_device_input_alias(const char *action);

/** Profile display default width (pixels); fallback 1920. */
int playos_device_display_width(void);

/** Profile display default height (pixels); fallback 1080. */
int playos_device_display_height(void);

/** Profile display default refresh rate (Hz); fallback 60. */
int playos_device_display_refresh_rate(void);

#ifdef __cplusplus
}
#endif

#endif /* PLAYOS_DEVICE_H */
