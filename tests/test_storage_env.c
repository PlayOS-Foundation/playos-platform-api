/* SPDX-License-Identifier: MIT */
/*
 * test_storage_env.c — init-supplied PLAYOS_SAVE_PATH/CACHE_PATH win.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "playos/playos_storage.h"

int
main(void)
{
    const char *root = "/tmp/pl-storage-env";
    int failures = 0;

    setenv("PLAYOS_GAME_ID", "g1", 1);
    setenv("PLAYOS_PROFILE_ID", "u9", 1);
    setenv("PLAYOS_SAVE_PATH", "/tmp/pl-storage-env/custom/saves/g1", 1);
    setenv("PLAYOS_CACHE_PATH", "/tmp/pl-storage-env/custom/cache/g1", 1);
    setenv("XDG_DATA_HOME", root, 1);
    (void)system("rm -rf /tmp/pl-storage-env");

    if (strcmp(playos_storage_get_saves_path(),
               "/tmp/pl-storage-env/custom/saves/g1") != 0) {
        printf("FAIL: PLAYOS_SAVE_PATH not honored\n");
        failures++;
    } else {
        printf("PASS: PLAYOS_SAVE_PATH honored\n");
    }
    if (strcmp(playos_storage_get_cache_path(),
               "/tmp/pl-storage-env/custom/cache/g1") != 0) {
        printf("FAIL: PLAYOS_CACHE_PATH not honored\n");
        failures++;
    } else {
        printf("PASS: PLAYOS_CACHE_PATH honored\n");
    }

    (void)system("rm -rf /tmp/pl-storage-env");
    return failures ? 1 : 0;
}
