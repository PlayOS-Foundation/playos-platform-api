/**
 * playos_store.h — PlayOS Store client API (Sprint 24, Part XII)
 *
 * Trusted/shell surface for the on-device marketplace client. Sources and
 * verified catalog caches are managed atomically by libplayos; network
 * fetches, downloads, verification and installation run in the per-request
 * `playos-store-worker` process, whose JSON-line events are drained by
 * playos_store_poll().
 *
 * Trusted only: callers whose euid is not 0 (games run uid 1001) receive
 * -EACCES and can never spawn the worker or read the store cache/keys.
 *
 * Return convention: functions return 0 (or a non-negative list count) on
 * success and a negative errno-style value on failure (-EACCES, -EINVAL,
 * -EEXIST, -ENOENT, -EBUSY, -EIO, -ENOSPC, ...).
 * playos_store_poll() returns 1 when an event was written, 0 when nothing is
 * pending, or a negative errno on error.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PLAYOS_STORE_H
#define PLAYOS_STORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PLAYOS_STORE_SOURCE_MAX 512
#define PLAYOS_STORE_ICON_PATH_MAX 512

typedef struct PlayOSStoreSource {
    char store_id[64];
    char name[128];
    char catalog_url[512];
    char public_key[128];        /* base64 Ed25519 public key */
} PlayOSStoreSource;

typedef struct PlayOSStoreItem {
    char     app_id[128];
    char     type[32];
    char     name[128];
    char     description[256];
    char     version[32];
    char     installed_version[32];  /* empty if not installed */
    uint64_t size;
    char     sha256[65];
    char     url[512];
    char     icon_url[512];          /* empty if absent */
    int      min_api;
    int      installed;              /* 0 none, 1 installed, 2 update available */
} PlayOSStoreItem;

typedef struct PlayOSStoreEvent {
    int  type;                   /* PLAYOS_STORE_EVENT_* */
    char store_id[64];
    char app_id[128];
    int  percent;                /* download/install progress 0..100 */
    char error[64];              /* Part XII §6 error name on ERROR, else "" */
    char message[256];           /* human-readable detail / error text */
} PlayOSStoreEvent;

enum {
    PLAYOS_STORE_EVENT_CATALOG_READY = 0,
    PLAYOS_STORE_EVENT_DOWNLOAD_PROGRESS,
    PLAYOS_STORE_EVENT_INSTALL_PROGRESS,
    PLAYOS_STORE_EVENT_COMPLETE,
    PLAYOS_STORE_EVENT_ERROR
};

/**
 * @brief List configured store sources from `/data/config/stores.json`.
 * @param[out] out  Caller array (may be NULL when max is 0).
 * @param max       Maximum records to write.
 * @return Number of sources written, or negative errno.
 * @note Trusted/shell only (-EACCES otherwise).
 */
int playos_store_list_sources(PlayOSStoreSource *out, int max);

/**
 * @brief Add or validate a store source record atomically.
 * @param src  Validated fields; public_key accepts base64 or 64-hex and is
 *             stored normalized base64. HTTP catalog URLs require the dev
 *             marker `/data/config/allow-http-store`.
 * @return 0 on success, -EEXIST on duplicate store_id, -EINVAL on bad input,
 *         -EACCES for non-root callers, -EIO on write failure.
 */
int playos_store_add_source(const PlayOSStoreSource *src);

/**
 * @brief Remove a configured store source by id.
 * @return 0 on success, -ENOENT when absent, -EINVAL/-EACCES/-EIO.
 */
int playos_store_remove_source(const char *store_id);

/**
 * @brief Read items from a store's verified catalog cache.
 *
 * Reads `/data/stores/<store_id>/catalog.json` (written by the worker after a
 * successful refresh-catalog) and derives `installed`/`installed_version`
 * from `/data/games/<app_id>/manifest.json`. Call after CATALOG_READY.
 *
 * @return Number of items written, -ENOENT when the cache is missing,
 *         -EINVAL/-EACCES/-EIO on error.
 */
int playos_store_list_items(const char *store_id,
                            PlayOSStoreItem *out, int max);

/**
 * @brief Resolve the worker-cached icon path for a catalog item.
 *
 * Trusted/shell only. Returns 0 and writes an absolute path under
 * `<data>/stores/<store_id>/icons/<app_id>/<version>.png` when the regular
 * file exists; -ENOENT when absent; -EINVAL for invalid/unsafe arguments or
 * too-small output buffer; -EACCES for non-root; -EIO on filesystem error.
 * The caller must not construct paths under /data/stores itself.
 */
int playos_store_icon_path(const char *store_id, const char *app_id,
                           const char *version, char *out, size_t out_size);

/**
 * @brief Request a catalog refresh for `store_id` (async worker).
 * Events arrive via playos_store_poll(): CATALOG_READY/COMPLETE or ERROR.
 * @return 0 on request start, -EBUSY when a request is active, -EINVAL,
 *         -EACCES.
 */
int playos_store_refresh_catalog(const char *store_id);

/**
 * @brief Request install of `app_id` from `store_id` (async worker).
 * @return 0 on request start, -EBUSY, -EINVAL, -EACCES.
 */
int playos_store_install(const char *store_id, const char *app_id);

/**
 * @brief Request update of an installed `app_id` (async worker).
 * Requires a valid entitlement record; missing/corrupt yields ERROR
 * `not_entitled`.
 * @return 0 on request start, -EBUSY, -EINVAL, -EACCES.
 */
int playos_store_update(const char *app_id);

/**
 * @brief Request uninstall of `app_id` (async worker; saves are kept).
 * @return 0 on request start, -EBUSY, -EINVAL, -EACCES.
 */
int playos_store_uninstall(const char *app_id);

/**
 * @brief Drain one event from the active worker request (non-blocking).
 * @param[out] ev  Event record.
 * @return 1 when an event was written, 0 when none is available, or a
 *         negative errno (-EACCES non-root, -EINVAL null).
 * @note Dismissing a worker that exits without a terminal event produces a
 *       synthetic ERROR event (error `install_failed`).
 */
int playos_store_poll(PlayOSStoreEvent *ev);

#ifdef __cplusplus
}
#endif

#endif /* PLAYOS_STORE_H */
