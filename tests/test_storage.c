/* SPDX-License-Identifier: MIT */
/*
 * test_storage.c — Sprint 21 profile-aware storage paths.
 *
 * Built against the stub backend with XDG_DATA_HOME pointing at a temp tree
 * so the layout matches the device (/data vs $XDG_DATA_HOME/playos).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "playos/playos_storage.h"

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
    const char *root = "/tmp/pl-storage-test";
    char expected[512], base[512];

    unsetenv("PLAYOS_SAVE_PATH");
    unsetenv("PLAYOS_CACHE_PATH");
    unsetenv("PLAYOS_PROFILE_ID");
    setenv("PLAYOS_GAME_ID", "com.example.game", 1);
    setenv("XDG_DATA_HOME", root, 1);
    (void)system("rm -rf /tmp/pl-storage-test");

    CHECK(playos_storage_get_profile_id() == NULL,
          "profile id unset returns NULL");
    CHECK(playos_storage_get_saves_path() != NULL &&
          strstr(playos_storage_get_saves_path(),
                 "/playos/profiles/default/saves/com.example.game") != NULL,
          "missing profile id falls back to default save path");

    /* The getters cache once per process, so exercise the profile derivation
     * in a fresh process below; here check the explicit helpers. */
    {
        char out[512];
        snprintf(base, sizeof(base), "%s/playos/profiles/u2", root);
        CHECK(playos_storage_get_profile_dir("u2", out, sizeof(out)) == 0 &&
              strcmp(out, base) == 0,
              "profile dir for a valid id");
        CHECK(playos_storage_get_profile_dir("", out, sizeof(out)) != 0,
              "empty profile id rejected");
        CHECK(playos_storage_get_profile_dir("../x", out, sizeof(out)) != 0,
              "traversal profile id rejected");
        CHECK(playos_storage_get_profile_dir("Upper", out, sizeof(out)) != 0,
              "uppercase profile id rejected");
        CHECK(playos_storage_get_profile_dir("012345678901234567890123456789012",
                                             out, sizeof(out)) != 0,
              ">32 char profile id rejected");
        CHECK(playos_storage_get_profile_dir("u2", out, 4) != 0,
              "short output buffer rejected");
    }

    snprintf(expected, sizeof(expected), "%s/playos/profiles/default/screenshots",
             root);
    CHECK(strcmp(playos_storage_get_screenshots_path(), expected) == 0,
          "screenshots path defaults to default profile");

    setenv("PLAYOS_PROFILE_ID", "u7", 1);
    CHECK(playos_storage_get_profile_id() != NULL &&
          strcmp(playos_storage_get_profile_id(), "u7") == 0,
          "profile id reflects PLAYOS_PROFILE_ID");
    snprintf(expected, sizeof(expected), "%s/playos/profiles/u7/screenshots",
             root);
    CHECK(strcmp(playos_storage_get_screenshots_path(), expected) == 0,
          "screenshots path follows active profile");

    setenv("PLAYOS_PROFILE_ID", "../bad", 1);
    CHECK(playos_storage_get_profile_id() == NULL,
          "invalid PLAYOS_PROFILE_ID is ignored");
    snprintf(expected, sizeof(expected), "%s/playos/profiles/default/screenshots",
             root);
    CHECK(strcmp(playos_storage_get_screenshots_path(), expected) == 0,
          "invalid profile id falls back to default screenshots");

    (void)system("rm -rf /tmp/pl-storage-test");
    if (failures) {
        printf("RESULT: %d failure(s)\n", failures);
        return 1;
    }
    printf("RESULT: all storage tests passed\n");
    return 0;
}
