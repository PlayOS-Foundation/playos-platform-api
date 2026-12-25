/*
 * tests/test_device.c — host tests for the device profile loader/API (Sprint 88)
 *
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/input.h>

#include "playos/playos_device.h"
#include "playos_device_internal.h"

static int fake_probe(const char *id)
{
    if (!id)
        return 0;
    return strcmp(id, "power.battery") == 0 ||
           strcmp(id, "input.touch") == 0 ||
           strcmp(id, "display.info") == 0;
}

static void write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(content, 1, strlen(content), f) == strlen(content));
    assert(fclose(f) == 0);
}

static const char *valid_profile =
    "{\n"
    "  \"schema_version\": 1,\n"
    "  \"device\": {\"id\": \"test-device\", \"name\": \"Test Device\",\n"
    "             \"targetType\": \"runtime-device\"},\n"
    "  \"input\": {\"home_button\": \"asus_armoury\",\n"
    "            \"dpad_up\": \"BTN_DPAD_UP\",\n"
    "            \"button_a\": \"BTN_SOUTH\",\n"
    "            \"button_b\": \"BTN_WEST\",\n"
    "            \"right_trigger\": \"ABS_Z\"},\n"
    "  \"display\": {\"default_width\": 1280, \"default_height\": 720,\n"
    "              \"refresh_rate\": 90},\n"
    "  \"capabilities\": {\"input.basic\": true, \"input.touch\": true,\n"
    "                   \"display.info\": true, \"power.battery\": true,\n"
    "                   \"display.brightness\": false},\n"
    "  \"future\": {\"nested\": [1, 2.5, \"x\"], \"flag\": true}\n"
    "}\n";

static void test_valid_profile(void)
{
    const char *path = "/tmp/playos-test-device-valid.json";
    write_file(path, valid_profile);

    playos__device_reset();
    assert(playos__device_load_path(path) == 0);
    assert(strcmp(playos_device_profile_id(), "test-device") == 0);
    assert(strcmp(playos_device_profile_name(), "Test Device") == 0);
    assert(playos_device_profile_schema_version() == 1);
    assert(playos_device_display_width() == 1280);
    assert(playos_device_display_height() == 720);
    assert(playos_device_display_refresh_rate() == 90);
    assert(strlen(playos_device_profile_hash()) == 64);

    /* Hash is deterministic across reloads. */
    char first_hash[65];
    snprintf(first_hash, sizeof(first_hash), "%s", playos_device_profile_hash());
    assert(playos__device_load_path(path) == 0);
    assert(strcmp(playos_device_profile_hash(), first_hash) == 0);

    /* Supported is profile-declared; unknown ids return 0. */
    assert(playos_device_capability_supported("input.basic") == 1);
    assert(playos_device_capability_supported("input.touch") == 1);
    assert(playos_device_capability_supported("power.battery") == 1);
    assert(playos_device_capability_supported("display.brightness") == 0);
    assert(playos_device_capability_supported("power.tdp") == 0);
    assert(playos_device_capability_supported("no.such.cap") == 0);
    assert(playos_device_capability_supported(NULL) == 0);

    /* Probe hook: effective = supported AND probed. */
    playos__device_set_probe_hook(fake_probe);
    assert(playos_device_capability_probed("power.battery") == 1);
    assert(playos_device_capability_probed("display.info") == 1);
    assert(playos_device_capability_probed("display.brightness") == 0);
    assert(playos_device_capability_probed("power.tdp") == 0);
    assert(playos_device_has_capability("power.battery") == 1);
    assert(playos_device_has_capability("input.touch") == 1);
    assert(playos_device_has_capability("display.info") == 1);
    assert(playos_device_has_capability("input.basic") == 0);
    assert(playos_device_has_capability("display.brightness") == 0);
    assert(playos_device_has_capability("no.such.cap") == 0);
    assert(playos_device_capability_probed("no.such.cap") == 0);
    playos__device_set_probe_hook(NULL);

    /* Profile mapping wins over built-in default mapping. */
    assert(playos_device_input_action(BTN_SOUTH) == PLAYOS_DEVICE_ACTION_BUTTON_A);
    assert(playos_device_input_action(BTN_WEST) == PLAYOS_DEVICE_ACTION_BUTTON_B);
    assert(playos_device_input_action(ABS_Z) == PLAYOS_DEVICE_ACTION_RIGHT_TRIGGER);
    /* Unmapped codes keep the built-in Xbox/ASUS defaults. */
    assert(playos_device_input_action(BTN_DPAD_UP) == PLAYOS_DEVICE_ACTION_DPAD_UP);
    assert(playos_device_input_action(BTN_NORTH) == PLAYOS_DEVICE_ACTION_BUTTON_Y);
    assert(playos_device_input_action(KEY_PROG1) == PLAYOS_DEVICE_ACTION_HOME);
    assert(playos_device_input_action(KEY_F17) == PLAYOS_DEVICE_ACTION_HOME);
    assert(playos_device_input_action(KEY_PROG2) == PLAYOS_DEVICE_ACTION_QUICK_SETTINGS);
    assert(playos_device_input_action(KEY_F16) == PLAYOS_DEVICE_ACTION_QUICK_SETTINGS);
    assert(playos_device_input_action(KEY_VOLUMEUP) == PLAYOS_DEVICE_ACTION_VOLUME_UP);
    assert(playos_device_input_action(ABS_X) == PLAYOS_DEVICE_ACTION_LEFT_STICK_X);
    assert(playos_device_input_action(ABS_RX) == PLAYOS_DEVICE_ACTION_RIGHT_STICK_X);
    assert(playos_device_input_action(0xFFFF) == PLAYOS_DEVICE_ACTION_UNKNOWN);

    /* Alias lookup returns profile strings, NULL when absent. */
    assert(strcmp(playos_device_input_alias("home_button"), "asus_armoury") == 0);
    assert(strcmp(playos_device_input_alias("right_trigger"), "ABS_Z") == 0);
    assert(playos_device_input_alias("dpad_down") == NULL);
    assert(playos_device_input_alias("bogus") == NULL);
    assert(playos_device_input_alias(NULL) == NULL);

    unlink(path);
}

static void expect_fallback(const char *path, const char *content)
{
    if (content)
        write_file(path, content);

    playos__device_reset();
    assert(playos__device_load_path(path) == -1);
    assert(strcmp(playos_device_profile_id(), "generic") == 0);
    assert(strcmp(playos_device_profile_name(), "Generic fallback") == 0);
    assert(playos_device_profile_schema_version() == 0);
    assert(strcmp(playos_device_profile_hash(), "") == 0);
    assert(playos_device_display_width() == 1920);
    assert(playos_device_display_height() == 1080);
    assert(playos_device_display_refresh_rate() == 60);
    assert(playos_device_capability_supported("input.basic") == 1);
    assert(playos_device_capability_supported("display.info") == 1);
    assert(playos_device_capability_supported("power.battery") == 0);
    assert(playos_device_capability_supported("input.touch") == 0);
    assert(playos_device_input_alias("home_button") == NULL);
    /* Built-in defaults keep input working with the fallback profile. */
    assert(playos_device_input_action(BTN_SOUTH) == PLAYOS_DEVICE_ACTION_BUTTON_A);
    assert(playos_device_input_action(BTN_DPAD_LEFT) == PLAYOS_DEVICE_ACTION_DPAD_LEFT);
    assert(playos_device_input_action(KEY_PROG1) == PLAYOS_DEVICE_ACTION_HOME);
    assert(playos_device_input_action(ABS_Z) == PLAYOS_DEVICE_ACTION_LEFT_TRIGGER);

    playos__device_set_probe_hook(fake_probe);
    assert(playos_device_capability_probed("power.battery") == 1);
    assert(playos_device_has_capability("power.battery") == 0);
    playos__device_set_probe_hook(NULL);
    if (content)
        unlink(path);
}

static void test_fallbacks(void)
{
    const char *path = "/tmp/playos-test-device-bad.json";

    expect_fallback("/tmp/playos-test-device-missing-file.json", NULL);
    expect_fallback(path, "{ \"schema_version\": 1, \"device\": {");
    expect_fallback(path,
        "{\"schema_version\":2,\"device\":{\"id\":\"test-device\",\"name\":\"X\","
        "\"targetType\":\"runtime-device\"},\"input\":{},\"display\":"
        "{\"default_width\":1280,\"default_height\":720,\"refresh_rate\":90},"
        "\"capabilities\":{\"input.basic\":true,\"display.info\":true}}");
    expect_fallback(path,
        "{\"schema_version\":1,\"device\":{\"id\":\"Bad_ID\",\"name\":\"X\","
        "\"targetType\":\"runtime-device\"},\"input\":{},\"display\":"
        "{\"default_width\":1280,\"default_height\":720,\"refresh_rate\":90},"
        "\"capabilities\":{\"input.basic\":true,\"display.info\":true}}");
    expect_fallback(path,
        "{\"schema_version\":1,\"device\":{\"id\":\"test-device\",\"name\":\"X\","
        "\"targetType\":\"runtime-device\"},\"input\":{},\"display\":"
        "{\"default_width\":1280,\"default_height\":720,\"refresh_rate\":90},"
        "\"capabilities\":{\"input.basic\":true}}");
}

int main(void)
{
    test_valid_profile();
    test_fallbacks();
    playos__device_set_probe_hook(NULL);
    printf("PASS: device profile loader, capability merge, input mapping\n");
    return 0;
}
