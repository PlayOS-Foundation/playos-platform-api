/* SPDX-License-Identifier: MIT */
/*
 * test_storage_profile.c — fresh-process save/cache derivation from
 * PLAYOS_PROFILE_ID (the getters cache once per process).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "playos/playos_storage.h"

int
main(void)
{
    const char *root = "/tmp/pl-storage-profile";
    char expected[512];
    int failures = 0;

    unsetenv("PLAYOS_SAVE_PATH");
    unsetenv("PLAYOS_CACHE_PATH");
    setenv("PLAYOS_GAME_ID", "com.example.game", 1);
    setenv("PLAYOS_PROFILE_ID", "u3", 1);
    setenv("XDG_DATA_HOME", root, 1);
    (void)system("rm -rf /tmp/pl-storage-profile");

    snprintf(expected, sizeof(expected),
             "%s/playos/profiles/u3/saves/com.example.game", root);
    if (!playos_storage_get_saves_path() ||
        strcmp(playos_storage_get_saves_path(), expected) != 0) {
        printf("FAIL: saves path from PLAYOS_PROFILE_ID (got %s)\n",
               playos_storage_get_saves_path() ? playos_storage_get_saves_path()
                                               : "(null)");
        failures++;
    } else {
        printf("PASS: saves path derived from PLAYOS_PROFILE_ID\n");
    }

    snprintf(expected, sizeof(expected),
             "%s/playos/profiles/u3/cache/com.example.game", root);
    if (!playos_storage_get_cache_path() ||
        strcmp(playos_storage_get_cache_path(), expected) != 0) {
        printf("FAIL: cache path from PLAYOS_PROFILE_ID\n");
        failures++;
    } else {
        printf("PASS: cache path derived from PLAYOS_PROFILE_ID\n");
    }

    (void)system("rm -rf /tmp/pl-storage-profile");
    return failures ? 1 : 0;
}
