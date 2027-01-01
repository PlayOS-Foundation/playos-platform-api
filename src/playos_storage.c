/**
 * playos_storage.c — Storage paths and helpers (real implementation)
 *
 * Per-game paths are derived from the PLAYOS_GAME_ID environment variable
 * set by playos-init at game launch. For the shell (no GAME_ID set),
 * playos_storage_get_games_path() provides the library root.
 *
 * SPDX-License-Identifier: MIT
 */

#include "playos/playos_storage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

/* Static buffers — valid for process lifetime */
static char g_install_path[512];
static char g_saves_path[512];
static char g_cache_path[512];
static char g_games_path[512];
static int  g_paths_initialized = 0;

/**
 * The storage root, and the single place the two profiles differ.
 *
 * On the device it is /data: playos-init bind-mounts the game's saves, cache and
 * library under it. A desktop has no such tree, so the shim puts the same layout
 * under XDG_DATA_HOME. Everything below is derived from this function so the two
 * profiles cannot drift apart.
 *
 * Sprint 15, T5: without this the desktop profile handed a game "/data/..." paths
 * that do not exist and a free_bytes() that failed, which broke the SDK's promise
 * that the same source runs on a laptop.
 */
static const char *storage_root(void)
{
    static char root[384];

    if (root[0] != '\0')
        return root;

    /* Sprint 135: PLAYOS_DATA_DIR overrides the root in every build (the
     * desktop-hosted session points it at the session data tree). */
    const char *data_dir = getenv("PLAYOS_DATA_DIR");
    if (data_dir && data_dir[0] != '\0') {
        snprintf(root, sizeof(root), "%s", data_dir);
        return root;
    }
#ifdef PLAYOS_BACKEND_STUB
    const char *base = getenv("XDG_DATA_HOME");
    if (base && base[0] != '\0') {
        snprintf(root, sizeof(root), "%s/playos", base);
    } else {
        const char *home = getenv("HOME");
        if (!home || home[0] == '\0')
            home = "/tmp";
        snprintf(root, sizeof(root), "%s/.local/share/playos", home);
    }
    return root;
#else
    return "/data";
#endif
}

/* mkdir -p, best effort. On the device playos-init has already created (and
 * bind-mounted) these; on the host nobody has, so the shim does. */
static void ensure_dir(const char *path)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", path);

    for (char *q = buf + 1; *q; q++) {
        if (*q != '/')
            continue;
        *q = '\0';
        (void)mkdir(buf, 0755);
        *q = '/';
    }
    (void)mkdir(buf, 0755);
}

static int valid_profile_id(const char *id)
{
    size_t len;

    if (!id || !id[0])
        return 0;
    len = strlen(id);
    if (len > 32)
        return 0;
    if (!((id[0] >= 'a' && id[0] <= 'z') ||
          (id[0] >= '0' && id[0] <= '9')))
        return 0;
    for (size_t i = 1; i < len; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static const char *active_profile(void)
{
    const char *pid = getenv("PLAYOS_PROFILE_ID");

    if (pid && valid_profile_id(pid))
        return pid;
    return NULL;
}

static void init_paths(void)
{
    if (g_paths_initialized)
        return;
    g_paths_initialized = 1;

    const char *root = storage_root();

    /* The library root exists even outside a game (the shell lists games). */
    snprintf(g_games_path, sizeof(g_games_path), "%s/games", root);
    ensure_dir(g_games_path);

    const char *game_id = getenv("PLAYOS_GAME_ID");
    if (!game_id || game_id[0] == '\0')
        return; /* Not a game process — per-game paths remain empty */

    const char *profile = active_profile();
    if (!profile)
        profile = "default";

    snprintf(g_install_path, sizeof(g_install_path),
             "%s/games/%s", root, game_id);

    /* playos-init passes authoritative paths at launch; a stub/desktop
     * process derives the same profile layout from PLAYOS_PROFILE_ID. */
    {
        const char *env_saves = getenv("PLAYOS_SAVE_PATH");
        const char *env_cache = getenv("PLAYOS_CACHE_PATH");

        if (env_saves && env_saves[0])
            snprintf(g_saves_path, sizeof(g_saves_path), "%s", env_saves);
        else
            snprintf(g_saves_path, sizeof(g_saves_path),
                     "%s/profiles/%s/saves/%s", root, profile, game_id);

        if (env_cache && env_cache[0])
            snprintf(g_cache_path, sizeof(g_cache_path), "%s", env_cache);
        else
            snprintf(g_cache_path, sizeof(g_cache_path),
                     "%s/profiles/%s/cache/%s", root, profile, game_id);
    }

    /* A game writes here without asking, so make sure they exist. */
    ensure_dir(g_install_path);
    ensure_dir(g_saves_path);
    ensure_dir(g_cache_path);
}

const char *playos_storage_get_install_path(void)
{
    init_paths();
    return g_install_path[0] ? g_install_path : NULL;
}

const char *playos_storage_get_saves_path(void)
{
    init_paths();
    return g_saves_path[0] ? g_saves_path : NULL;
}

const char *playos_storage_get_cache_path(void)
{
    init_paths();
    return g_cache_path[0] ? g_cache_path : NULL;
}

const char *playos_storage_get_games_path(void)
{
    init_paths();
    return g_games_path;
}

/* True when `path` is a directory on a different device than `parent`,
 * i.e. something is mounted on it. Exposed for host tests. */
int playos__storage_is_mount_point(const char *path, const char *parent)
{
    struct stat dir_st, parent_st;

    if (!path || !parent)
        return 0;
    if (stat(path, &dir_st) != 0 || !S_ISDIR(dir_st.st_mode))
        return 0;
    if (stat(parent, &parent_st) != 0)
        return 0;
    return dir_st.st_dev != parent_st.st_dev;
}

const char *playos_storage_get_removable_path(void)
{
    /* Sprint 140: fixed read-only card mount owned by playos-init. The
     * device/session roots do not move it; a path that is not a mount point
     * (no card, or the empty directory left behind) returns NULL. */
    static const char path[] = "/run/media/sdcard";

    if (!playos__storage_is_mount_point(path, "/run/media"))
        return NULL;
    return path;
}

const char *playos_storage_get_profile_id(void)
{
    const char *pid = getenv("PLAYOS_PROFILE_ID");

    return (pid && valid_profile_id(pid)) ? pid : NULL;
}

int playos_storage_get_profile_dir(const char *profile_id, char *out,
                                   size_t outsz)
{
    int n;

    if (!out || outsz == 0 || !valid_profile_id(profile_id))
        return -1;
    n = snprintf(out, outsz, "%s/profiles/%s", storage_root(), profile_id);
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    return 0;
}

const char *playos_storage_get_screenshots_path(void)
{
    static char path[512];
    const char *profile = active_profile();

    if (!profile)
        profile = "default";
    snprintf(path, sizeof(path), "%s/profiles/%s/screenshots",
             storage_root(), profile);
    return path;
}

int64_t playos_storage_free_bytes(void)
{
    struct statvfs buf;
    if (statvfs(storage_root(), &buf) != 0)
        return -1;
    return (int64_t)buf.f_bsize * (int64_t)buf.f_bavail;
}

int playos_storage_atomic_replace(const char *src_path, const char *dst_path)
{
    if (rename(src_path, dst_path) != 0)
        return -1;
    return 0;
}

int playos_storage_atomic_write(const char *path, const void *data, size_t len)
{
    /* Write to temp file, then atomic rename */
    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", path, getpid());

    FILE *f = fopen(tmp_path, "wb");
    if (!f)
        return -1;

    size_t written = fwrite(data, 1, len, f);
    fclose(f);

    if (written != len) {
        unlink(tmp_path);
        return -1;
    }

    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }

    return 0;
}
