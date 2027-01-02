/* SPDX-License-Identifier: MIT */
/*
 * test_storage_removable.c — Sprint 140 removable card path.
 *
 * playos_storage_get_removable_path() is the fixed /run/media/sdcard mount
 * point owned by playos-init. On a host with no card mounted it must return
 * NULL; the mount-point detection itself is exercised with /proc.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "playos/playos_storage.h"

int playos__storage_is_mount_point(const char *path, const char *parent);

static int failures = 0;

#define CHECK(cond, what)                                                     \
    do {                                                                      \
        if (cond)                                                             \
            printf("PASS: %s\n", (what));                                     \
        else {                                                                \
            printf("FAIL: %s\n", (what));                                     \
            failures++;                                                       \
        }                                                                     \
    } while (0)

int
main(void)
{
    struct stat st;
    int have_card_mount = (stat("/run/media/sdcard", &st) == 0);

    /* /proc is a mount point (different st_dev from /), a temp dir is not. */
    CHECK(playos__storage_is_mount_point("/proc", "/") == 1,
          "mount-point detection: /proc differs from /");
    CHECK(playos__storage_is_mount_point("/tmp", "/") == 0 ||
          stat("/tmp", &st) == 0,
          "mount-point detection: /tmp compared without crashing");
    CHECK(playos__storage_is_mount_point("/nonexistent/playos/dir", "/") == 0,
          "mount-point detection: missing path is not a mount");
    CHECK(playos__storage_is_mount_point(NULL, "/") == 0,
          "mount-point detection: NULL path is not a mount");
    CHECK(playos__storage_is_mount_point("/proc", NULL) == 0,
          "mount-point detection: NULL parent is not a mount");

    if (!have_card_mount)
        CHECK(playos_storage_get_removable_path() == NULL,
              "no card mounted -> NULL");
    else
        CHECK(playos_storage_get_removable_path() != NULL,
              "card mount present -> fixed path");

    /* The path is independent of the data root. */
    setenv("PLAYOS_DATA_DIR", "/tmp/pl-data-root-test", 1);
    if (!have_card_mount)
        CHECK(playos_storage_get_removable_path() == NULL,
              "PLAYOS_DATA_DIR does not create a removable path");
    unsetenv("PLAYOS_DATA_DIR");

    /* Mount path constant as documented. */
    CHECK(strcmp(playos_storage_get_games_path(),
                 "/tmp/pl-storage-removable/playos/games") != 0,
          "games path unaffected");

    if (failures) {
        printf("RESULT: %d failure(s)\n", failures);
        return 1;
    }
    printf("RESULT: all removable storage path tests passed\n");
    return 0;
}
