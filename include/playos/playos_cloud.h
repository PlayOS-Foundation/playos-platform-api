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

/* ── Cloud saves (Sprint 127, additive) ──────────────────────────────────
 *
 * Versioned save slots, local-first: state is written under
 * <saves_path>/.playos/cloud/saves/ before any network call. The cloud is a
 * sync store keyed by verified ticket claims (tenant, account, title, slot);
 * the local profile is implicit through the per-profile account binding.
 * Slot names and prefixes match ^[a-z0-9][a-z0-9._-]{0,63}$; payloads are
 * opaque bytes capped at PLAYOS_CLOUD_SAVE_MAX_BYTES (4 MiB) with at most
 * PLAYOS_CLOUD_SAVE_MAX_SLOTS (32) local slots.
 */

/** Maximum save slot / prefix length in characters. */
#define PLAYOS_CLOUD_SAVE_SLOT_MAX      64u

/** Maximum save payload size per slot (decoded bytes). */
#define PLAYOS_CLOUD_SAVE_MAX_BYTES     (4u * 1024u * 1024u)

/** Maximum number of save slots per game/profile. */
#define PLAYOS_CLOUD_SAVE_MAX_SLOTS     32u

/** Cloud service / ticket audience used for saves. */
#define PLAYOS_CLOUD_SAVE_SERVICE       "saves"

/**
 * List save slots, optionally filtered by prefix.
 *
 * Online: merges the service listing with local pending/conflict state.
 * Offline/unlinked: returns the local slot index with "offline":true.
 * JSON: {"title","offline":bool,"count":N,"slots":[{"slot","version",
 * "sha256","size","updated_at","local":bool,"pending":bool,"conflict":bool}]}.
 *
 * @param[in]  slot_prefix  NULL/"" for all slots, or a valid slot prefix.
 * @param[out] json_out     malloc'd JSON result (caller frees); may be NULL.
 * @param[out] len          Result byte length.
 * @return 0 on success (including offline), or negative errno.
 */
int playos_cloud_save_list(const char *slot_prefix, char **json_out, size_t *len);

/**
 * Upload a save slot (local-first, bounded pulse-free synchronous call).
 *
 * The payload is written atomically locally before the network attempt.
 * Online success returns 0 with {"slot","status":"synced",...}; offline or
 * transport failure returns 0 with {"slot","status":"queued",...,"pending":
 * true,"offline":true}; a stale base version returns -EEXIST with a JSON
 * conflict describing the server copy while preserving the local payload.
 *
 * @param[in]  slot      Slot name (validated).
 * @param[in]  data      Payload bytes (may be NULL only when len == 0).
 * @param[in]  len       Payload length; > PLAYOS_CLOUD_SAVE_MAX_BYTES → -EFBIG.
 * @param[out] json_out  malloc'd JSON result (caller frees); may be NULL.
 * @param[out] json_len  Result byte length.
 * @return 0 (synced or queued), -EEXIST (conflict), -EINVAL, -EFBIG, -ENOSPC,
 *         -EIO, -ENOTSUP when no saves path/title is available, -ENOMEM.
 */
int playos_cloud_save_upload(const char *slot, const void *data, size_t len,
                             char **json_out, size_t *json_len);

/**
 * Download a save slot and update the local copy.
 *
 * Online 200 verifies size/sha256, preserves any dirty/conflicting local
 * payload (conflicts/<slot>.local.bin + previous_local_base64), replaces the
 * local file and returns metadata+payload. Offline returns the local copy with
 * "offline":true, or -ENOENT when no local copy exists.
 *
 * @param[in]  slot      Slot name (validated).
 * @param[out] json_out  malloc'd JSON result (caller frees); may be NULL.
 * @param[out] json_len  Result byte length.
 * @return 0, -ENOENT, -EINVAL, -EIO (integrity mismatch), -ENOTSUP, -ENOMEM.
 */
int playos_cloud_save_download(const char *slot, char **json_out, size_t *json_len);

/**
 * Delete a save slot (local-first with base-version safety).
 *
 * Removes the local slot and queues a tombstone when offline. Online DELETE
 * uses the known base version: 409 conflict returns -EEXIST (server copy is
 * retained; local deletion stands); other network failures queue and return 0.
 *
 * @param[in] slot  Slot name (validated).
 * @return 0 (deleted/queued), -EEXIST (conflict), -EINVAL, -EIO, -ENOTSUP.
 */
int playos_cloud_save_delete(const char *slot);

/**
 * Flush queued save uploads and deletes when online.
 *
 * Processes tombstones then pending slots in sorted order. Version conflicts
 * are recorded as local conflict state (not auto-retried) and counted.
 * JSON: {"synced":N,"conflicts":N,"pending":N,"offline":bool}.
 *
 * @param[out] json_out  malloc'd JSON result (caller frees); may be NULL.
 * @param[out] json_len  Result byte length.
 * @return 0 (including offline), or negative errno for local failures/-ENOTSUP.
 */
int playos_cloud_save_sync(char **json_out, size_t *json_len);

#ifdef __cplusplus
}
#endif

#endif /* PLAYOS_CLOUD_H */
