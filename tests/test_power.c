/*
 * tests/test_power.c — Unit test for power/thermal API
 *
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "playos/playos_power.h"
#include "playos_power_internal.h"

static void test_platform_profile_mapping(void)
{
    /* Sprint 96: firmware platform_profile values map onto perf profiles. */
    assert(playos__perf_profile_from_platform("quiet") == PLAYOS_PERF_POWER_SAVE);
    assert(playos__perf_profile_from_platform("balanced") == PLAYOS_PERF_BALANCED);
    assert(playos__perf_profile_from_platform("performance") == PLAYOS_PERF_PERFORMANCE);
    assert(playos__perf_profile_from_platform("custom") == -1);
    assert(playos__perf_profile_from_platform("") == -1);
    assert(playos__perf_profile_from_platform(NULL) == -1);
}

static void test_hwmon_matchers(void)
{
    /* GPU hwmon names: AMD + Intel (Sprint 13 T5) */
    assert(playos__hwmon_name_is_gpu("amdgpu"));
    assert(playos__hwmon_name_is_gpu("i915"));
    assert(playos__hwmon_name_is_gpu("xe"));
    assert(!playos__hwmon_name_is_gpu("k10temp"));
    assert(!playos__hwmon_name_is_gpu("coretemp"));
    assert(!playos__hwmon_name_is_gpu("acpitz"));
    assert(!playos__hwmon_name_is_gpu(NULL));

    /* CPU hwmon names: AMD + Intel (Sprint 13 T5) */
    assert(playos__hwmon_name_is_cpu("k10temp"));
    assert(playos__hwmon_name_is_cpu("coretemp"));
    assert(!playos__hwmon_name_is_cpu("amdgpu"));
    assert(!playos__hwmon_name_is_cpu("i915"));
    assert(!playos__hwmon_name_is_cpu("xe"));
    assert(!playos__hwmon_name_is_cpu(NULL));
}

static PlayOSPowerInfo make_info(PlayOSPowerState ps, int pct,
                                 PlayOSThermalState th, PlayOSPerfProfile pf)
{
    PlayOSPowerInfo i;

    memset(&i, 0, sizeof(i));
    i.power_state = ps;
    i.battery_percent = pct;
    i.minutes_remaining = -1;
    i.thermal_state = th;
    i.cpu_temp_c = -1;
    i.gpu_temp_c = -1;
    i.active_profile = pf;
    return i;
}

static void expect_quality(PlayOSPowerInfo info, PlayOSGameQuality want)
{
    int got = playos__quality_recommend(&info);

    if (got != (int)want) {
        fprintf(stderr,
                "quality: got %d want %d (profile=%d thermal=%d state=%d pct=%d)\n",
                got, (int)want, (int)info.active_profile, (int)info.thermal_state,
                (int)info.power_state, info.battery_percent);
        assert(0);
    }
}

static void test_quality_classifier(void)
{
    /* NULL snapshot -> defensive BALANCED. */
    assert(playos__quality_recommend(NULL) == (int)PLAYOS_QUALITY_BALANCED);

    /* Default/degraded host snapshot (no battery/profile data). */
    expect_quality(make_info(PLAYOS_POWER_STATE_UNKNOWN, -1,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_BALANCED),
                   PLAYOS_QUALITY_BALANCED);

    /* Profile base on AC, NORMAL, full battery. */
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGED, 100,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGED, 100,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_BALANCED),
                   PLAYOS_QUALITY_BALANCED);
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGED, 100,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_POWER_SAVE),
                   PLAYOS_QUALITY_LOW);

    /* Thermal caps: WARM -> BALANCED, HOT/CRITICAL -> LOW. */
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 80,
                             PLAYOS_THERMAL_WARM, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_BALANCED);
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGING, 50,
                             PLAYOS_THERMAL_HOT, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_LOW);
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGING, 50,
                             PLAYOS_THERMAL_CRITICAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_LOW);
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGED, 100,
                             PLAYOS_THERMAL_WARM, PLAYOS_PERF_BALANCED),
                   PLAYOS_QUALITY_BALANCED);

    /* Invalid thermal enum fails safe to LOW; invalid profile -> BALANCED. */
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGED, 100,
                             (PlayOSThermalState)99, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_LOW);
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGED, 100,
                             (PlayOSThermalState)-1, PLAYOS_PERF_BALANCED),
                   PLAYOS_QUALITY_LOW);
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGED, 100,
                             PLAYOS_THERMAL_NORMAL, (PlayOSPerfProfile)99),
                   PLAYOS_QUALITY_BALANCED);

    /* Battery caps on ON_BATTERY: <=20 LOW, 21-40 BALANCED, >40 HIGH. */
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 80,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_BALANCED),
                   PLAYOS_QUALITY_BALANCED);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 80,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 35,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_BALANCED);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 15,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_BALANCED),
                   PLAYOS_QUALITY_LOW);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 0,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_LOW);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 20,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_LOW);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 21,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_BALANCED);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 40,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_BALANCED);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 41,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 100,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);

    /* Unknown / out-of-range battery never caps (incl. -1, -2, 101). */
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, -1,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, -2,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 101,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, -2,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_BALANCED),
                   PLAYOS_QUALITY_BALANCED);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 101,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_BALANCED),
                   PLAYOS_QUALITY_BALANCED);

    /* Battery cap applies only ON_BATTERY (CHARGING/CHARGED/UNKNOWN -> HIGH). */
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGING, 5,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);
    expect_quality(make_info(PLAYOS_POWER_STATE_CHARGED, 5,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);
    expect_quality(make_info(PLAYOS_POWER_STATE_UNKNOWN, 5,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_HIGH);

    /* Combined caps take the minimum. */
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 80,
                             PLAYOS_THERMAL_WARM, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_BALANCED);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 15,
                             PLAYOS_THERMAL_WARM, PLAYOS_PERF_PERFORMANCE),
                   PLAYOS_QUALITY_LOW);
    expect_quality(make_info(PLAYOS_POWER_STATE_ON_BATTERY, 80,
                             PLAYOS_THERMAL_NORMAL, PLAYOS_PERF_POWER_SAVE),
                   PLAYOS_QUALITY_LOW);
}

static void test_quality_public_api(void)
{
    PlayOSGameQuality q = PLAYOS_QUALITY_LOW;

    assert(playos_power_get_quality_recommendation(NULL) == -1);
    assert(playos_power_get_quality_recommendation(&q) == 0);
    assert(q == PLAYOS_QUALITY_LOW || q == PLAYOS_QUALITY_BALANCED ||
           q == PLAYOS_QUALITY_HIGH);
}

int main(void)
{
    PlayOSPowerInfo info;

    /* NULL guard */
    assert(playos_power_get_info(NULL) == -1);

    /* Best-effort info fill should succeed (unknown fields use -1) */
    memset(&info, 0xAA, sizeof(info));
    assert(playos_power_get_info(&info) == 0);
    assert(info.battery_percent >= -1 && info.battery_percent <= 100);
    assert(info.minutes_remaining >= -1);
    assert(info.cpu_temp_c >= -1);
    assert(info.gpu_temp_c >= -1);

    /* Invalid profile enum must be denied without touching IPC */
    assert(playos_power_request_profile((PlayOSPerfProfile)99) == -1);

    test_hwmon_matchers();
    test_platform_profile_mapping();
    test_quality_classifier();
    test_quality_public_api();

    printf("PASS: power API guards, info fill, hwmon matchers, quality recommendations\n");
    return 0;
}
