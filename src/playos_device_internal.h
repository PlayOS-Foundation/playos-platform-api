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

#endif /* PLAYOS_DEVICE_INTERNAL_H */
