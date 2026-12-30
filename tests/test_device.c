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
#include <sys/stat.h>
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

static void test_probe_helpers(void)
{
    char dir[] = "/tmp/playos-test-probes-XXXXXX";
    char path[512];
    char attrs[512];
    char psu[512];

    assert(mkdtemp(dir) != NULL);
    snprintf(attrs, sizeof(attrs), "%s/attributes", dir);
    snprintf(psu, sizeof(psu), "%s/power_supply", dir);
    assert(mkdir(attrs, 0755) == 0);
    assert(mkdir(psu, 0755) == 0);

    /* No attributes yet → unsupported. */
    assert(playos__device_battery_limit_supported(psu) == 0);
    assert(playos__device_tdp_supported(attrs) == 0);
    assert(playos__device_panel_overdrive_supported(attrs) == 0);
    assert(playos__device_battery_limit_supported(NULL) == 0);
    assert(playos__device_tdp_supported("") == 0);

    /* Battery discovery works for any BAT* node name. */
    snprintf(path, sizeof(path), "%s/BAT1", psu);
    assert(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/BAT1/charge_control_end_threshold", psu);
    write_file(path, "100\n");
    assert(playos__device_battery_limit_supported(psu) == 1);

    /* TDP requires current/min/default/max for all three PPT attrs. */
    {
        static const char *const attrs_names[3] = {
            "ppt_pl1_spl", "ppt_pl2_sppt", "ppt_pl3_fppt"
        };
        static const char *const files[4] = {
            "current_value", "min_value", "default_value", "max_value"
        };
        for (size_t i = 0; i < 3; i++) {
            char adir[512];
            snprintf(adir, sizeof(adir), "%s/%s", attrs, attrs_names[i]);
            assert(mkdir(adir, 0755) == 0);
            for (size_t j = 0; j < 4; j++) {
                snprintf(path, sizeof(path), "%s/%s", adir, files[j]);
                write_file(path, "1\n");
            }
        }
    }
    assert(playos__device_tdp_supported(attrs) == 1);
    snprintf(path, sizeof(path), "%s/ppt_pl3_fppt/max_value", attrs);
    assert(unlink(path) == 0);
    assert(playos__device_tdp_supported(attrs) == 0);
    write_file(path, "53\n");
    assert(playos__device_tdp_supported(attrs) == 1);

    /* Panel overdrive needs current_value under its attribute. */
    snprintf(path, sizeof(path), "%s/panel_overdrive", attrs);
    assert(mkdir(path, 0755) == 0);
    assert(playos__device_panel_overdrive_supported(attrs) == 0);
    snprintf(path, sizeof(path), "%s/panel_overdrive/current_value", attrs);
    write_file(path, "0\n");
    assert(playos__device_panel_overdrive_supported(attrs) == 1);

    /* Cleanup (best effort). */
    snprintf(path, sizeof(path), "%s/BAT1/charge_control_end_threshold", psu);
    unlink(path);
    snprintf(path, sizeof(path), "%s/BAT1", psu);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/panel_overdrive/current_value", attrs);
    unlink(path);
    snprintf(path, sizeof(path), "%s/panel_overdrive", attrs);
    rmdir(path);
    {
        static const char *const attrs_names[3] = {
            "ppt_pl1_spl", "ppt_pl2_sppt", "ppt_pl3_fppt"
        };
        static const char *const files[4] = {
            "current_value", "min_value", "default_value", "max_value"
        };
        for (size_t i = 0; i < 3; i++) {
            char adir[512];
            snprintf(adir, sizeof(adir), "%s/%s", attrs, attrs_names[i]);
            for (size_t j = 0; j < 4; j++) {
                snprintf(path, sizeof(path), "%s/%s", adir, files[j]);
                unlink(path);
            }
            rmdir(adir);
        }
    }
    rmdir(attrs);
    rmdir(psu);
    rmdir(dir);
}

static void test_bluetooth_probe(void)
{
    const char *dir = "/tmp/playos-test-bt-class";
    char path[256];

    rmdir(dir);
    assert(playos__device_bluetooth_supported(dir) == 0);
    assert(mkdir(dir, 0755) == 0);
    assert(playos__device_bluetooth_supported(dir) == 0);
    snprintf(path, sizeof(path), "%s/hci0", dir);
    write_file(path, "");
    assert(playos__device_bluetooth_supported(dir) == 1);
    unlink(path);
    assert(playos__device_bluetooth_supported(dir) == 0);
    rmdir(dir);
}

static int s124_probe(const char *id)
{
    if (!id)
        return 0;
    return strcmp(id, "input.haptics") == 0 ||
           strcmp(id, "input.hotplug") == 0;
}

static void test_s124_capabilities(void)
{
    const char *path = "/tmp/playos-test-device-s124.json";
    static const char profile[] =
        "{\"schema_version\":1,"
        "\"device\":{\"id\":\"test-s124\",\"name\":\"S124\","
        "\"targetType\":\"runtime-device\"},"
        "\"input\":{},"
        "\"display\":{\"default_width\":1280,\"default_height\":720,"
        "\"refresh_rate\":90},"
        "\"capabilities\":{\"input.basic\":true,\"display.info\":true,"
        "\"input.haptics\":true,\"input.hotplug\":true,\"input.gyro\":true}}";

    /* Fallback keeps only the required baseline capabilities. */
    playos__device_reset();
    assert(playos__device_load_path("/tmp/playos-no-such-s124-profile") == -1);
    assert(playos_device_capability_supported("input.basic") == 1);
    assert(playos_device_capability_supported("display.info") == 1);
    assert(playos_device_capability_supported("input.haptics") == 0);
    assert(playos_device_capability_supported("input.hotplug") == 0);
    assert(playos_device_capability_supported("input.gyro") == 0);

    write_file(path, profile);
    playos__device_reset();
    assert(playos__device_load_path(path) == 0);
    assert(playos_device_capability_supported("input.haptics") == 1);
    assert(playos_device_capability_supported("input.hotplug") == 1);
    assert(playos_device_capability_supported("input.gyro") == 1);
    assert(playos_device_capability_supported("input.unknown") == 0);

    playos__device_set_probe_hook(s124_probe);
    assert(playos_device_capability_probed("input.haptics") == 1);
    assert(playos_device_capability_probed("input.hotplug") == 1);
    assert(playos_device_capability_probed("input.gyro") == 0);
    assert(playos_device_has_capability("input.haptics") == 1);
    assert(playos_device_has_capability("input.hotplug") == 1);
    assert(playos_device_has_capability("input.gyro") == 0);
    playos__device_set_probe_hook(NULL);

    unlink(path);
}

int main(void)
{
    test_valid_profile();
    test_fallbacks();
    test_probe_helpers();
    test_bluetooth_probe();
    test_s124_capabilities();
    playos__device_set_probe_hook(NULL);
    printf("PASS: device profile loader, capability merge, input mapping\n");
    return 0;
}
