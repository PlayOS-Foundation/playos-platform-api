/*
 * playos_input_internal.h — internal input hooks and host test seams
 *
 * Internal API only — not part of the public libplayos headers.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PLAYOS_INPUT_INTERNAL_H
#define PLAYOS_INPUT_INTERNAL_H

#include <stdint.h>

#include "playos/playos_input.h"
#include "playos/playos_lifecycle.h"

/* Clear any active rumble effect on BACKGROUND/SUSPEND/TERMINATE (Sprint 124).
 * Called by playos_lifecycle_poll() and playos_lifecycle_wait() after the
 * event is read; errors are ignored. */
void playos__input_on_lifecycle(PlayOSLifecycleEvent ev);

#ifdef PLAYOS_INPUT_TEST_HOOKS
/* Scriptable fake backend for host tests (stub builds with tests only). */
void     playos__input_test_reset(void);
void     playos__input_test_enable(int enable);
void     playos__input_test_set_haptics(int supported);
void     playos__input_test_set_controller(int connected, const char *id,
                                           const char *name,
                                           uint32_t capabilities,
                                           uint32_t generation);
void     playos__input_test_set_errors(int set_rc, int stop_rc);
int      playos__input_test_set_calls(void);
int      playos__input_test_stop_calls(void);
uint16_t playos__input_test_last_strong(void);
uint16_t playos__input_test_last_weak(void);
uint32_t playos__input_test_last_duration(void);
int      playos__input_test_rumble_active(void);
#endif

#endif /* PLAYOS_INPUT_INTERNAL_H */
