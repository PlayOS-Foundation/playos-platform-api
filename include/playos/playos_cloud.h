/**
 * playos_cloud.h — PlayOSUniverse cloud services (Sprint 112)
 *
 * Game-facing leaderboard and achievement calls are local-first: they write the
 * game's saves/.playos/cloud/ state before any network call and return success
 * when offline or unlinked. Online sync uses a short-lived ticket requested by
 * the trusted account daemon over PLAYOS_ACCOUNT_FD; the game never sees
 * credentials or reads /data/config.
 *
 * Trusted shell functions use /run/playos/account.sock (peer-checked) and may
 * pass an explicit profile/title. JSON out buffers are malloc'd and owned by
 * the caller (free() them).
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PLAYOS_CLOUD_H
#define PLAYOS_CLOUD_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Returns 1 when a game/shell account transport is available, else 0. */
int playos_cloud_supported(void);

/**
 * Submit a score for a board of the running game (title from the game binding).
 * Writes the local best/pending state first. On success writes the server JSON
 * (or local offline JSON) into *json_out when provided. Returns 0 when the
 * local state was recorded (even offline/unlinked), or a negative errno value.
 */
int playos_leaderboard_submit(const char *board, double score,
                              char **json_out, size_t *len);

/** Read top-N / around-me for a board; falls back to local cached state. */
int playos_leaderboard_get(const char *board, int limit, int around_me,
                           char **json_out, size_t *len);

/** Unlock an achievement locally and queue/sync it online (idempotent). */
int playos_achievement_unlock(const char *achievement_id);

/** Advance achievement progress locally (monotonic) and queue/sync it online. */
int playos_achievement_progress(const char *achievement_id, double value);

/** Read the achievement list (online when possible, local cache otherwise). */
int playos_achievement_list(char **json_out, size_t *len);

/**
 * Trusted shell: request a service ticket for an explicit (profile, service,
 * title) over /run/playos/account.sock. No refresh token/credentials returned.
 */
int playos_cloud_service_ticket(const char *profile_id, const char *service,
                                const char *title, char *ticket_out, size_t n);

/** Trusted shell: GET a cloud service path using a service ticket. */
int playos_cloud_shell_get(const char *profile_id, const char *service,
                           const char *title, const char *path,
                           char **json_out, size_t *len);

#ifdef __cplusplus
}
#endif

#endif /* PLAYOS_CLOUD_H */
