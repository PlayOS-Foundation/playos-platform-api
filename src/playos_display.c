/**
 * playos_display.c — Display information and backlight control
 *
 * get_info() reads the connected DRM connector's EDID preferred timing;
 * set_vsync() remains a stub (the compositor owns display policy); this file
 * also implements sysfs backlight read/write for the trusted shell's
 * Settings -> Display brightness gauge.
 *
 * SPDX-License-Identifier: MIT
 */

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "playos/playos_display.h"
#include "playos/playos_logging.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* ── 1-second result cache (monotonic) ────────────────────────────────────── */

static long long monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int read_int_file(const char *path)
{
    FILE *f = fopen(path, "r");
    int   v = -1;

    if (!f)
        return -1;
    if (fscanf(f, "%d", &v) != 1)
        v = -1;
    fclose(f);
    return v;
}

/* ── Backlight node discovery ────────────────────────────────────────────── */

static char g_backlight_path[288]; /* e.g. /sys/class/backlight/amdgpu_bl0 */
static int  g_backlight_max = 0;
static int  g_backlight_searched = 0;

static int g_brightness_cached = -1;
static int g_brightness_valid = 0;
static long long g_brightness_ms = 0;

static int g_write_error_logged = 0;

/* Preference order: amdgpu_bl0 -> acpi_video0 -> intel_backlight -> first
 * other non-acpi_ entry. Other acpi_* nodes are deprioritized. */
static int backlight_score(const char *name)
{
    if (strcmp(name, "amdgpu_bl0") == 0)
        return 3;
    if (strcmp(name, "acpi_video0") == 0)
        return 2;
    if (strcmp(name, "intel_backlight") == 0)
        return 1;
    if (strncmp(name, "acpi_", 5) == 0)
        return -1;
    return 0;
}

static int backlight_discover(void)
{
    DIR *d;
    struct dirent *e;
    int best_score = -1;
    char best_path[288] = "";
    int best_max = 0;

    if (g_backlight_searched)
        return (g_backlight_path[0] != '\0') ? 0 : -1;

    g_backlight_searched = 1;

    d = opendir("/sys/class/backlight");
    if (!d)
        return -1;

    while ((e = readdir(d)) != NULL) {
        char path[320];
        int max;
        int score;

        if (e->d_name[0] == '.')
            continue;

        score = backlight_score(e->d_name);
        if (score < 0)
            continue;

        snprintf(path, sizeof(path),
                 "/sys/class/backlight/%s/max_brightness", e->d_name);
        max = read_int_file(path);
        if (max <= 0)
            continue;

        if (score > best_score) {
            best_score = score;
            snprintf(best_path, sizeof(best_path),
                     "/sys/class/backlight/%s", e->d_name);
            best_max = max;
        }
    }

    closedir(d);

    if (best_path[0] == '\0')
        return -1;

    snprintf(g_backlight_path, sizeof(g_backlight_path), "%s", best_path);
    g_backlight_max = best_max;
    PLAYOS_LOG_I("display", "backlight node %s (max %d)",
                 g_backlight_path, g_backlight_max);
    return 0;
}

/* ── Public API ───────────────────────────────────────────────────────────── */

static int
display_parse_edid(const unsigned char *edid, size_t len,
                   PlayOSDisplayInfo *info)
{
    /* The first detailed timing descriptor is the preferred mode (the one
     * the compositor selects); the EDID DTD carries pixel clock, active
     * resolution and blanking, enough to derive the refresh rate. */
    for (int off = 54; off <= 108; off += 18) {
        const unsigned char *d = edid + off;
        unsigned int pclk_khz;
        int ha, hb, va, vb, htotal, vtotal;
        double refresh;

        if ((size_t)(off + 18) > len)
            break;
        pclk_khz = (unsigned int)d[0] | ((unsigned int)d[1] << 8);
        if (pclk_khz == 0)
            continue;
        ha = (int)d[2] | ((int)(d[4] & 0xF0) << 4);
        hb = (int)d[3] | ((int)(d[4] & 0x0F) << 8);
        va = (int)d[5] | ((int)(d[7] & 0xF0) << 4);
        vb = (int)d[6] | ((int)(d[7] & 0x0F) << 8);
        htotal = ha + hb;
        vtotal = va + vb;
        if (ha <= 0 || va <= 0 || htotal <= 0 || vtotal <= 0)
            continue;
        refresh = (double)(pclk_khz * 1000U)
                / ((double)htotal * (double)vtotal);
        if (refresh <= 0.0 || refresh > 1000.0)
            continue;
        info->width = ha;
        info->height = va;
        info->refresh_rate = (float)refresh;
        info->scale = 1.0f;
        info->orientation = ha >= va ? 0 : 1;
        info->hdr_supported = 0;
        return 0;
    }
    return -1;
}

int playos_display_get_info(PlayOSDisplayInfo *info)
{
    DIR *d;
    struct dirent *e;
    int result = -1;

    if (!info) return -1;
    memset(info, 0, sizeof(*info));

    d = opendir("/sys/class/drm");
    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL) {
        char status_path[320];
        char edid_path[320];
        char status[32];
        unsigned char edid[256];
        FILE *f;
        size_t n;

        if (strncmp(e->d_name, "card", 4) != 0 || !strchr(e->d_name, '-'))
            continue;
        snprintf(status_path, sizeof(status_path),
                 "/sys/class/drm/%s/status", e->d_name);
        f = fopen(status_path, "r");
        if (!f)
            continue;
        status[0] = '\0';
        if (!fgets(status, sizeof(status), f)) {
            fclose(f);
            continue;
        }
        fclose(f);
        if (strncmp(status, "connected", 9) != 0)
            continue;
        snprintf(edid_path, sizeof(edid_path),
                 "/sys/class/drm/%s/edid", e->d_name);
        f = fopen(edid_path, "rb");
        if (!f)
            continue;
        n = fread(edid, 1, sizeof(edid), f);
        fclose(f);
        if (n >= 128 && display_parse_edid(edid, n, info) == 0) {
            result = 0;
            break;
        }
    }
    closedir(d);
    return result;
}

int playos_display_set_vsync(int enabled)
{
    (void)enabled;
    return -1;
}

int playos_display_get_brightness(int *percent)
{
    char path[320];
    int raw;
    int pct;

    if (!percent)
        return -1;

    if (backlight_discover() != 0) {
        *percent = -1;
        return -1;
    }

    if (g_brightness_valid && (monotonic_ms() - g_brightness_ms) < 1000) {
        *percent = g_brightness_cached;
        return 0;
    }

    snprintf(path, sizeof(path), "%s/brightness", g_backlight_path);
    raw = read_int_file(path);
    if (raw < 0) {
        g_brightness_valid = 0;
        *percent = -1;
        return -1;
    }

    pct = (raw * 100 + g_backlight_max / 2) / g_backlight_max;
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;

    g_brightness_cached = pct;
    g_brightness_valid = 1;
    g_brightness_ms = monotonic_ms();
    *percent = pct;
    return 0;
}

int playos_display_set_brightness(int percent)
{
    char path[320];
    int raw;
    FILE *f;

    if (backlight_discover() != 0)
        return -1;

    if (percent < 0)
        percent = 0;
    if (percent > 100)
        percent = 100;

    raw = (percent * g_backlight_max + 50) / 100;
    if (raw < 0)
        raw = 0;
    if (raw > g_backlight_max)
        raw = g_backlight_max;

    snprintf(path, sizeof(path), "%s/brightness", g_backlight_path);

    f = fopen(path, "w");
    if (!f) {
        if (!g_write_error_logged) {
            PLAYOS_LOG_W("display", "cannot open %s for write: %s",
                         path, strerror(errno));
            g_write_error_logged = 1;
        }
        return -1;
    }

    if (fprintf(f, "%d\n", raw) < 0) {
        int saved = errno;
        fclose(f);
        if (!g_write_error_logged) {
            PLAYOS_LOG_W("display", "write failed to %s: %s",
                         path, strerror(saved));
            g_write_error_logged = 1;
        }
        return -1;
    }

    if (fclose(f) != 0) {
        if (!g_write_error_logged) {
            PLAYOS_LOG_W("display", "close failed on %s: %s",
                         path, strerror(errno));
            g_write_error_logged = 1;
        }
        return -1;
    }

    g_write_error_logged = 0;
    g_brightness_valid = 0; /* force a fresh read on the next get */
    PLAYOS_LOG_I("display", "brightness set to %d%% (raw %d)", percent, raw);
    return 0;
}
