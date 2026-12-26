/*
 * playos_device_internal.h — internal test seams for the device profile loader
 *
 * Internal API only — not part of the public libplayos headers.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PLAYOS_DEVICE_INTERNAL_H
#define PLAYOS_DEVICE_INTERNAL_H

/* Reset the cached profile and reload state (tests only). */
void playos__device_reset(void);

/*
 * Load a profile from an explicit path, updating the process-wide cache.
 * Returns 0 when the file is a valid v1 profile, -1 when the built-in
 * fallback was installed.
 */
int playos__device_load_path(const char *path);

/* Install a probe override for tests; NULL restores default hardware probes. */
void playos__device_set_probe_hook(int (*hook)(const char *id));

/* Internal capability probes (Sprint 98). Each takes an injectable sysfs
 * directory so host tests can drive it with fixtures. */
int playos__device_battery_limit_supported(const char *power_supply_dir);
int playos__device_tdp_supported(const char *attributes_dir);
int playos__device_panel_overdrive_supported(const char *attributes_dir);
int playos__device_bluetooth_supported(const char *class_dir);

#endif /* PLAYOS_DEVICE_INTERNAL_H */
