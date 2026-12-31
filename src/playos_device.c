/**
 * playos_device.c — Device profile loader, capability merge and input mapping
 *
 * Sprint 88. Reads /usr/share/playos/device-profile.json once into immutable
 * static data and exposes the public playos_device_* API. A missing,
 * malformed or unsupported profile falls back to a built-in generic profile
 * and logs one warning; callers never abort or lose input.
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE

#include "playos/playos_device.h"
#include "playos/playos_display.h"
#include "playos/playos_input.h"
#include "playos/playos_logging.h"
#include "playos_device_internal.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/input.h>
#else
#define BTN_SOUTH 304
#define BTN_EAST 305
#define BTN_NORTH 307
#define BTN_WEST 308
#define BTN_START 315
#define BTN_SELECT 314
#define BTN_MODE 316
#define BTN_DPAD_UP 544
#define BTN_DPAD_DOWN 545
#define BTN_DPAD_LEFT 546
#define BTN_DPAD_RIGHT 547
#define KEY_PROG1 148
#define KEY_PROG2 149
#define KEY_VOLUMEUP 115
#define KEY_VOLUMEDOWN 114
#define BTN_TRIGGER_HAPPY1 704
#define BTN_TRIGGER_HAPPY2 705
#define ABS_X 0
#define ABS_Y 1
#define ABS_Z 2
#define ABS_RX 3
#define ABS_RY 4
#define ABS_RZ 5
#endif

#define DEVICE_PROFILE_PATH "/usr/share/playos/device-profile.json"
#define DEVICE_PROFILE_MAX_BYTES 16384
#define DEVICE_INPUT_COUNT 25
#define DEVICE_CAP_COUNT 18

/* Named indices for the required capabilities; the capability list order
 * mirrors schemas/device-profile-v1.json and the exporter (Sprint 124). */
enum {
    DEVICE_CAP_INPUT_BASIC = 0,
    DEVICE_CAP_DISPLAY_INFO = 5
};

/* ── Profile vocabulary (mirrors schemas/device-profile-v1.json) ───────── */

static const char *const INPUT_FIELDS[DEVICE_INPUT_COUNT] = {
    "built_in_controls", "home_button", "quick_settings_button",
    "volume_up", "volume_down", "keyboard", "mouse", "touchpad",
    "touchscreen", "dpad_up", "dpad_down", "dpad_left", "dpad_right",
    "button_a", "button_b", "button_x", "button_y",
    "left_stick_x", "left_stick_y", "right_stick_x", "right_stick_y",
    "left_trigger", "right_trigger", "start", "select"
};

static const PlayOSDeviceInputAction INPUT_ACTIONS[DEVICE_INPUT_COUNT] = {
    PLAYOS_DEVICE_ACTION_UNKNOWN,
    PLAYOS_DEVICE_ACTION_HOME,
    PLAYOS_DEVICE_ACTION_QUICK_SETTINGS,
    PLAYOS_DEVICE_ACTION_VOLUME_UP,
    PLAYOS_DEVICE_ACTION_VOLUME_DOWN,
    PLAYOS_DEVICE_ACTION_UNKNOWN,
    PLAYOS_DEVICE_ACTION_UNKNOWN,
    PLAYOS_DEVICE_ACTION_UNKNOWN,
    PLAYOS_DEVICE_ACTION_UNKNOWN,
    PLAYOS_DEVICE_ACTION_DPAD_UP,
    PLAYOS_DEVICE_ACTION_DPAD_DOWN,
    PLAYOS_DEVICE_ACTION_DPAD_LEFT,
    PLAYOS_DEVICE_ACTION_DPAD_RIGHT,
    PLAYOS_DEVICE_ACTION_BUTTON_A,
    PLAYOS_DEVICE_ACTION_BUTTON_B,
    PLAYOS_DEVICE_ACTION_BUTTON_X,
    PLAYOS_DEVICE_ACTION_BUTTON_Y,
    PLAYOS_DEVICE_ACTION_LEFT_STICK_X,
    PLAYOS_DEVICE_ACTION_LEFT_STICK_Y,
    PLAYOS_DEVICE_ACTION_RIGHT_STICK_X,
    PLAYOS_DEVICE_ACTION_RIGHT_STICK_Y,
    PLAYOS_DEVICE_ACTION_LEFT_TRIGGER,
    PLAYOS_DEVICE_ACTION_RIGHT_TRIGGER,
    PLAYOS_DEVICE_ACTION_START,
    PLAYOS_DEVICE_ACTION_SELECT
};

static const char *const CAPABILITY_IDS[DEVICE_CAP_COUNT] = {
    "input.basic",
    "input.touch",
    "input.keyboard",
    "input.touchpad",
    "input.mouse",
    "display.info",
    "display.brightness",
    "display.panel_overdrive",
    "power.battery",
    "power.firmware_profile",
    "power.suspend_s0i3",
    "power.battery_limit",
    "power.tdp",
    "wireless.bluetooth",
    "system.overlay",
    "input.haptics",
    "input.hotplug",
    "input.gyro"
};

/* Symbolic profile alias -> evdev code. "none" and node aliases (gamepad0,
 * touch0, keyboard0, ...) are intentionally not resolvable to a code. */
struct alias_code {
    const char *alias;
    uint32_t    code;
};

static const struct alias_code ALIAS_CODES[] = {
    { "BTN_SOUTH",          BTN_SOUTH },
    { "BTN_EAST",           BTN_EAST },
    { "BTN_WEST",           BTN_WEST },
    { "BTN_NORTH",          BTN_NORTH },
    { "BTN_DPAD_UP",        BTN_DPAD_UP },
    { "BTN_DPAD_DOWN",      BTN_DPAD_DOWN },
    { "BTN_DPAD_LEFT",      BTN_DPAD_LEFT },
    { "BTN_DPAD_RIGHT",     BTN_DPAD_RIGHT },
    { "BTN_START",          BTN_START },
    { "BTN_SELECT",         BTN_SELECT },
    { "BTN_MODE",           BTN_MODE },
    { "BTN_TRIGGER_HAPPY1", BTN_TRIGGER_HAPPY1 },
    { "BTN_TRIGGER_HAPPY2", BTN_TRIGGER_HAPPY2 },
    { "KEY_PROG1",          KEY_PROG1 },
    { "KEY_PROG2",          KEY_PROG2 },
    { "KEY_VOLUMEUP",       KEY_VOLUMEUP },
    { "KEY_VOLUMEDOWN",     KEY_VOLUMEDOWN },
    { "ABS_X",              ABS_X },
    { "ABS_Y",              ABS_Y },
    { "ABS_RX",             ABS_RX },
    { "ABS_RY",             ABS_RY },
    { "ABS_Z",              ABS_Z },
    { "ABS_RZ",             ABS_RZ },
};

static int alias_to_code(const char *alias, uint32_t *code)
{
    if (!alias || !code)
        return -1;
    for (size_t i = 0; i < sizeof(ALIAS_CODES) / sizeof(ALIAS_CODES[0]); i++) {
        if (strcmp(alias, ALIAS_CODES[i].alias) == 0) {
            *code = ALIAS_CODES[i].code;
            return 0;
        }
    }
    return -1;
}

/* ── Cached profile state ──────────────────────────────────────────────── */

struct device_action_map {
    uint32_t                 code;
    PlayOSDeviceInputAction  action;
};

struct playos_device_state {
    int    loaded;
    int    valid;
    int    schema_version;
    char   id[32];
    char   name[64];
    char   hash[65];
    int    display_width;
    int    display_height;
    int    refresh_rate;
    char   input_value[DEVICE_INPUT_COUNT][64];
    unsigned char input_present[DEVICE_INPUT_COUNT];
    unsigned char capability[DEVICE_CAP_COUNT];
    struct device_action_map actions[DEVICE_INPUT_COUNT];
    int    action_count;
};

static struct playos_device_state g_device;
static int (*g_probe_hook)(const char *id);

/* ── SHA-256 (digest of the exact profile file bytes) ──────────────────── */

struct dev_sha256 {
    uint32_t state[8];
    uint64_t bitlen;
    unsigned char buf[64];
    size_t buflen;
};

static uint32_t rotr32(uint32_t v, int n)
{
    return (v >> n) | (v << (32 - n));
}

static void dev_sha256_transform(struct dev_sha256 *c, const unsigned char d[64])
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    uint32_t a, b, cc, dd, e, f, g, h;

    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)d[i * 4] << 24) |
               ((uint32_t)d[i * 4 + 1] << 16) |
               ((uint32_t)d[i * 4 + 2] << 8) |
               ((uint32_t)d[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = c->state[0]; b = c->state[1]; cc = c->state[2]; dd = c->state[3];
    e = c->state[4]; f = c->state[5]; g = c->state[6]; h = c->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = dd + t1;
        dd = cc; cc = b; b = a; a = t1 + t2;
    }

    c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += dd;
    c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}

static void dev_sha256_init(struct dev_sha256 *c)
{
    c->state[0] = 0x6a09e667u; c->state[1] = 0xbb67ae85u;
    c->state[2] = 0x3c6ef372u; c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu; c->state[5] = 0x9b05688cu;
    c->state[6] = 0x1f83d9abu; c->state[7] = 0x5be0cd19u;
    c->bitlen = 0;
    c->buflen = 0;
}

static void dev_sha256_update(struct dev_sha256 *c, const unsigned char *data,
                              size_t len)
{
    c->bitlen += (uint64_t)len * 8;
    while (len > 0) {
        size_t take = 64 - c->buflen;
        if (take > len)
            take = len;
        memcpy(c->buf + c->buflen, data, take);
        c->buflen += take;
        data += take;
        len -= take;
        if (c->buflen == 64) {
            dev_sha256_transform(c, c->buf);
            c->buflen = 0;
        }
    }
}

static void dev_sha256_final(struct dev_sha256 *c, unsigned char out[32])
{
    unsigned char pad[64];
    uint64_t bits = c->bitlen;
    size_t padlen;

    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
    dev_sha256_update(c, pad, padlen);
    for (int i = 0; i < 8; i++)
        pad[i] = (unsigned char)(bits >> (56 - i * 8));
    dev_sha256_update(c, pad, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (unsigned char)(c->state[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->state[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->state[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(c->state[i]);
    }
}

static void sha256_hex_string(const unsigned char *data, size_t len,
                              char out[65])
{
    static const char hex[] = "0123456789abcdef";
    struct dev_sha256 c;
    unsigned char digest[32];

    dev_sha256_init(&c);
    dev_sha256_update(&c, data, len);
    dev_sha256_final(&c, digest);
    for (size_t i = 0; i < sizeof(digest); i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out[64] = '\0';
}

/* ── Minimal JSON parser (tolerates unknown keys at runtime) ───────────── */

struct jp {
    const char *p;
    const char *end;
};

static void jp_ws(struct jp *j)
{
    while (j->p < j->end &&
           (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r'))
        j->p++;
}

static int jp_string(struct jp *j, char *out, size_t outsz)
{
    size_t n = 0;

    jp_ws(j);
    if (j->p >= j->end || *j->p != '"')
        return -1;
    j->p++;
    while (j->p < j->end) {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '"') {
            if (out && outsz > 0) {
                if (n >= outsz)
                    return -1;
                out[n] = '\0';
            }
            return 0;
        }
        if (c == '\\') {
            if (j->p >= j->end)
                return -1;
            char esc = *j->p++;
            switch (esc) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                for (int i = 0; i < 4; i++) {
                    if (j->p >= j->end)
                        return -1;
                    char h = *j->p++;
                    if (!((h >= '0' && h <= '9') ||
                          (h >= 'a' && h <= 'f') ||
                          (h >= 'A' && h <= 'F')))
                        return -1;
                }
                c = '?';
                break;
            }
            default:
                return -1;
            }
        }
        if (c < 0x20)
            return -1;
        if (out && outsz > 0) {
            if (n + 1 >= outsz)
                return -1;
            out[n++] = (char)c;
        }
    }
    return -1;
}

static int jp_int(struct jp *j, long *out)
{
    int neg = 0;
    long v = 0;
    int digits = 0;

    jp_ws(j);
    if (j->p < j->end && *j->p == '-') {
        neg = 1;
        j->p++;
    }
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        if (v > 100000000L)
            return -1;
        v = v * 10 + (*j->p - '0');
        j->p++;
        digits++;
    }
    if (!digits)
        return -1;
    *out = neg ? -v : v;
    return 0;
}

static int jp_bool(struct jp *j, int *out)
{
    jp_ws(j);
    if (j->end - j->p >= 4 && strncmp(j->p, "true", 4) == 0) {
        j->p += 4;
        *out = 1;
        return 0;
    }
    if (j->end - j->p >= 5 && strncmp(j->p, "false", 5) == 0) {
        j->p += 5;
        *out = 0;
        return 0;
    }
    return -1;
}

static int jp_skip_value(struct jp *j, int depth)
{
    if (depth > 8)
        return -1;
    jp_ws(j);
    if (j->p >= j->end)
        return -1;
    char c = *j->p;

    if (c == '"')
        return jp_string(j, NULL, 0);

    if (c == '{') {
        j->p++;
        jp_ws(j);
        if (j->p < j->end && *j->p == '}') {
            j->p++;
            return 0;
        }
        for (;;) {
            if (jp_string(j, NULL, 0) != 0)
                return -1;
            jp_ws(j);
            if (j->p >= j->end || *j->p != ':')
                return -1;
            j->p++;
            if (jp_skip_value(j, depth + 1) != 0)
                return -1;
            jp_ws(j);
            if (j->p >= j->end)
                return -1;
            if (*j->p == ',') {
                j->p++;
                continue;
            }
            if (*j->p == '}') {
                j->p++;
                return 0;
            }
            return -1;
        }
    }

    if (c == '[') {
        j->p++;
        jp_ws(j);
        if (j->p < j->end && *j->p == ']') {
            j->p++;
            return 0;
        }
        for (;;) {
            if (jp_skip_value(j, depth + 1) != 0)
                return -1;
            jp_ws(j);
            if (j->p >= j->end)
                return -1;
            if (*j->p == ',') {
                j->p++;
                continue;
            }
            if (*j->p == ']') {
                j->p++;
                return 0;
            }
            return -1;
        }
    }

    if (c == 't' && j->end - j->p >= 4 && strncmp(j->p, "true", 4) == 0) {
        j->p += 4;
        return 0;
    }
    if (c == 'f' && j->end - j->p >= 5 && strncmp(j->p, "false", 5) == 0) {
        j->p += 5;
        return 0;
    }
    if (c == 'n' && j->end - j->p >= 4 && strncmp(j->p, "null", 4) == 0) {
        j->p += 4;
        return 0;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        /* JSON number: integer, fraction and exponent are all skipped. */
        j->p++;
        while (j->p < j->end &&
               ((*j->p >= '0' && *j->p <= '9') || *j->p == '.' ||
                *j->p == 'e' || *j->p == 'E' || *j->p == '+' || *j->p == '-'))
            j->p++;
        return 0;
    }
    return -1;
}

static int input_field_index(const char *key)
{
    for (int i = 0; i < DEVICE_INPUT_COUNT; i++) {
        if (strcmp(key, INPUT_FIELDS[i]) == 0)
            return i;
    }
    return -1;
}

static int capability_index(const char *key)
{
    for (int i = 0; i < DEVICE_CAP_COUNT; i++) {
        if (strcmp(key, CAPABILITY_IDS[i]) == 0)
            return i;
    }
    return -1;
}

static int valid_profile_id(const char *id)
{
    size_t len;

    if (!id)
        return 0;
    len = strlen(id);
    if (len < 2 || len > 32)
        return 0;
    if (!((id[0] >= 'a' && id[0] <= 'z') ||
          (id[0] >= '0' && id[0] <= '9')))
        return 0;
    for (size_t i = 1; i < len; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return 0;
    }
    return 1;
}

static int parse_profile_json(const char *buf, size_t len,
                              struct playos_device_state *out)
{
    struct playos_device_state tmp;
    struct jp j;
    int have_schema = 0, have_device_id = 0, have_name = 0;
    int have_display = 0, display_fields = 0;
    int have_caps = 0, required_caps = 0;

    memset(&tmp, 0, sizeof(tmp));
    j.p = buf;
    j.end = buf + len;
    jp_ws(&j);
    if (j.p >= j.end || *j.p != '{')
        return -1;
    j.p++;
    jp_ws(&j);
    if (j.p >= j.end || *j.p == '}')
        return -1;

    for (;;) {
        char key[40];

        jp_ws(&j);
        if (jp_string(&j, key, sizeof(key)) != 0)
            return -1;
        jp_ws(&j);
        if (j.p >= j.end || *j.p != ':')
            return -1;
        j.p++;
        jp_ws(&j);

        if (strcmp(key, "schema_version") == 0) {
            long v;
            if (jp_int(&j, &v) != 0 || v < -1000 || v > 1000)
                return -1;
            tmp.schema_version = (int)v;
            have_schema = 1;
        } else if (strcmp(key, "device") == 0) {
            if (j.p >= j.end || *j.p != '{')
                return -1;
            j.p++;
            jp_ws(&j);
            if (j.p < j.end && *j.p == '}') {
                j.p++;
            } else {
                for (;;) {
                    char dk[32];
                    jp_ws(&j);
                    if (jp_string(&j, dk, sizeof(dk)) != 0)
                        return -1;
                    jp_ws(&j);
                    if (j.p >= j.end || *j.p != ':')
                        return -1;
                    j.p++;
                    jp_ws(&j);
                    if (strcmp(dk, "id") == 0) {
                        if (jp_string(&j, tmp.id, sizeof(tmp.id)) != 0)
                            return -1;
                        have_device_id = 1;
                    } else if (strcmp(dk, "name") == 0) {
                        if (jp_string(&j, tmp.name, sizeof(tmp.name)) != 0)
                            return -1;
                        have_name = 1;
                    } else {
                        if (jp_skip_value(&j, 1) != 0)
                            return -1;
                    }
                    jp_ws(&j);
                    if (j.p >= j.end)
                        return -1;
                    if (*j.p == ',') {
                        j.p++;
                        continue;
                    }
                    if (*j.p == '}') {
                        j.p++;
                        break;
                    }
                    return -1;
                }
            }
        } else if (strcmp(key, "input") == 0) {
            if (j.p >= j.end || *j.p != '{')
                return -1;
            j.p++;
            jp_ws(&j);
            if (j.p < j.end && *j.p == '}') {
                j.p++;
            } else {
                for (;;) {
                    char ik[32];
                    jp_ws(&j);
                    if (jp_string(&j, ik, sizeof(ik)) != 0)
                        return -1;
                    jp_ws(&j);
                    if (j.p >= j.end || *j.p != ':')
                        return -1;
                    j.p++;
                    jp_ws(&j);
                    int idx = input_field_index(ik);
                    if (idx >= 0) {
                        if (jp_string(&j, tmp.input_value[idx],
                                      sizeof(tmp.input_value[idx])) != 0)
                            return -1;
                        tmp.input_present[idx] = 1;
                    } else {
                        if (jp_skip_value(&j, 1) != 0)
                            return -1;
                    }
                    jp_ws(&j);
                    if (j.p >= j.end)
                        return -1;
                    if (*j.p == ',') {
                        j.p++;
                        continue;
                    }
                    if (*j.p == '}') {
                        j.p++;
                        break;
                    }
                    return -1;
                }
            }
        } else if (strcmp(key, "display") == 0) {
            if (j.p >= j.end || *j.p != '{')
                return -1;
            j.p++;
            jp_ws(&j);
            if (j.p < j.end && *j.p == '}') {
                j.p++;
            } else {
                for (;;) {
                    char dk[32];
                    long v;
                    jp_ws(&j);
                    if (jp_string(&j, dk, sizeof(dk)) != 0)
                        return -1;
                    jp_ws(&j);
                    if (j.p >= j.end || *j.p != ':')
                        return -1;
                    j.p++;
                    jp_ws(&j);
                    if (strcmp(dk, "default_width") == 0) {
                        if (jp_int(&j, &v) != 0)
                            return -1;
                        tmp.display_width = (int)v;
                        display_fields |= 1;
                    } else if (strcmp(dk, "default_height") == 0) {
                        if (jp_int(&j, &v) != 0)
                            return -1;
                        tmp.display_height = (int)v;
                        display_fields |= 2;
                    } else if (strcmp(dk, "refresh_rate") == 0) {
                        if (jp_int(&j, &v) != 0)
                            return -1;
                        tmp.refresh_rate = (int)v;
                        display_fields |= 4;
                    } else {
                        if (jp_skip_value(&j, 1) != 0)
                            return -1;
                    }
                    jp_ws(&j);
                    if (j.p >= j.end)
                        return -1;
                    if (*j.p == ',') {
                        j.p++;
                        continue;
                    }
                    if (*j.p == '}') {
                        j.p++;
                        break;
                    }
                    return -1;
                }
            }
            have_display = 1;
        } else if (strcmp(key, "capabilities") == 0) {
            if (j.p >= j.end || *j.p != '{')
                return -1;
            j.p++;
            jp_ws(&j);
            if (j.p < j.end && *j.p == '}') {
                j.p++;
            } else {
                for (;;) {
                    char ck[32];
                    int bv;
                    jp_ws(&j);
                    if (jp_string(&j, ck, sizeof(ck)) != 0)
                        return -1;
                    jp_ws(&j);
                    if (j.p >= j.end || *j.p != ':')
                        return -1;
                    j.p++;
                    jp_ws(&j);
                    int idx = capability_index(ck);
                    if (idx >= 0) {
                        if (jp_bool(&j, &bv) != 0)
                            return -1;
                        tmp.capability[idx] = (unsigned char)(bv ? 1 : 0);
                        if (idx == DEVICE_CAP_INPUT_BASIC ||
                            idx == DEVICE_CAP_DISPLAY_INFO)
                            required_caps |= (idx == DEVICE_CAP_INPUT_BASIC) ? 1 : 2;
                    } else {
                        if (jp_skip_value(&j, 1) != 0)
                            return -1;
                    }
                    jp_ws(&j);
                    if (j.p >= j.end)
                        return -1;
                    if (*j.p == ',') {
                        j.p++;
                        continue;
                    }
                    if (*j.p == '}') {
                        j.p++;
                        break;
                    }
                    return -1;
                }
            }
            have_caps = 1;
        } else {
            if (jp_skip_value(&j, 1) != 0)
                return -1;
        }

        jp_ws(&j);
        if (j.p >= j.end)
            return -1;
        if (*j.p == ',') {
            j.p++;
            continue;
        }
        if (*j.p == '}') {
            j.p++;
            break;
        }
        return -1;
    }

    jp_ws(&j);
    if (j.p != j.end)
        return -1;

    if (!have_schema || tmp.schema_version != 1)
        return -1;
    if (!have_device_id || !valid_profile_id(tmp.id))
        return -1;
    if (!have_display || display_fields != 7)
        return -1;
    if (tmp.display_width < 320 || tmp.display_width > 7680 ||
        tmp.display_height < 240 || tmp.display_height > 4320 ||
        tmp.refresh_rate < 24 || tmp.refresh_rate > 240)
        return -1;
    if (!have_caps || required_caps != 3)
        return -1;

    if (!have_name || tmp.name[0] == '\0')
        snprintf(tmp.name, sizeof(tmp.name), "%s", tmp.id);

    tmp.action_count = 0;
    for (int i = 0; i < DEVICE_INPUT_COUNT; i++) {
        uint32_t code;
        if (!tmp.input_present[i] || INPUT_ACTIONS[i] == PLAYOS_DEVICE_ACTION_UNKNOWN)
            continue;
        if (alias_to_code(tmp.input_value[i], &code) != 0)
            continue;
        tmp.actions[tmp.action_count].code = code;
        tmp.actions[tmp.action_count].action = INPUT_ACTIONS[i];
        tmp.action_count++;
    }

    *out = tmp;
    return 0;
}

/* ── Fallback + load ───────────────────────────────────────────────────── */

static void install_fallback(struct playos_device_state *st)
{
    memset(st, 0, sizeof(*st));
    st->loaded = 1;
    st->valid = 0;
    st->schema_version = 0;
    snprintf(st->id, sizeof(st->id), "generic");
    snprintf(st->name, sizeof(st->name), "Generic fallback");
    st->display_width = 1920;
    st->display_height = 1080;
    st->refresh_rate = 60;
    /* The required baseline contract only; no optional capabilities. */
    st->capability[DEVICE_CAP_INPUT_BASIC] = 1;   /* input.basic */
    st->capability[DEVICE_CAP_DISPLAY_INFO] = 1;  /* display.info */
    st->action_count = 0;
}

void playos__device_reset(void)
{
    memset(&g_device, 0, sizeof(g_device));
}

int playos__device_load_path(const char *path)
{
    char buf[DEVICE_PROFILE_MAX_BYTES + 1];
    FILE *f;
    size_t n;

    playos__device_reset();

    if (!path) {
        install_fallback(&g_device);
        PLAYOS_LOG_W("device", "profile path is NULL; using built-in generic fallback");
        return -1;
    }

    f = fopen(path, "rb");
    if (!f) {
        install_fallback(&g_device);
        PLAYOS_LOG_W("device", "profile %s unavailable; using built-in generic fallback",
                     path);
        return -1;
    }
    n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n == 0 || n > DEVICE_PROFILE_MAX_BYTES) {
        install_fallback(&g_device);
        PLAYOS_LOG_W("device", "profile %s is empty or too large; using built-in generic fallback",
                     path);
        return -1;
    }

    if (parse_profile_json(buf, n, &g_device) != 0) {
        install_fallback(&g_device);
        PLAYOS_LOG_W("device", "profile %s is malformed or unsupported; using built-in generic fallback",
                     path);
        return -1;
    }

    g_device.loaded = 1;
    g_device.valid = 1;
    sha256_hex_string((const unsigned char *)buf, n, g_device.hash);
    return 0;
}

static void ensure_loaded(void)
{
    if (g_device.loaded)
        return;
    /* Sprint 135: optional PLAYOS_DEVICE_PROFILE path override lets a
     * desktop-hosted session simulate a target device profile. */
    {
        const char *ov = getenv("PLAYOS_DEVICE_PROFILE");
        if (ov && ov[0]) {
            if (playos__device_load_path(ov) == 0)
                return;
            /* Fall through to the shipped profile if the override is bad. */
        }
    }
    (void)playos__device_load_path(DEVICE_PROFILE_PATH);
}

void playos__device_set_probe_hook(int (*hook)(const char *id))
{
    g_probe_hook = hook;
}

/* ── Runtime capability probes ─────────────────────────────────────────── */

static int any_input_event_node(void)
{
    DIR *d = opendir("/dev/input");
    struct dirent *e;
    int found = 0;

    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "event", 5) == 0) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

static int dir_exists(const char *path)
{
    DIR *d = opendir(path);
    if (!d)
        return 0;
    closedir(d);
    return 1;
}

static int file_exists(const char *path)
{
    return access(path, F_OK) == 0;
}

static int file_readable(const char *path)
{
    return access(path, R_OK) == 0;
}

static int mem_sleep_has_s2idle(void)
{
    char buf[128] = {0};
    FILE *f = fopen("/sys/power/mem_sleep", "r");
    size_t n;

    if (!f)
        return 0;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, "s2idle") != NULL;
}

/* ── S98 capability probe helpers (injectable sysfs roots) ─────────── */

static int probe_file_readable(const char *path)
{
    return access(path, R_OK) == 0;
}

int playos__device_battery_limit_supported(const char *power_supply_dir)
{
    DIR *d;
    struct dirent *e;

    if (!power_supply_dir || !power_supply_dir[0])
        return 0;
    d = opendir(power_supply_dir);
    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        char path[512];

        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "%s/%s/charge_control_end_threshold",
                 power_supply_dir, e->d_name);
        if (probe_file_readable(path)) {
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

int playos__device_tdp_supported(const char *attributes_dir)
{
    static const char *const attrs[3] = {
        "ppt_pl1_spl", "ppt_pl2_sppt", "ppt_pl3_fppt"
    };
    static const char *const files[4] = {
        "current_value", "min_value", "default_value", "max_value"
    };

    if (!attributes_dir || !attributes_dir[0])
        return 0;
    for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
        for (size_t j = 0; j < sizeof(files) / sizeof(files[0]); j++) {
            char path[512];

            snprintf(path, sizeof(path), "%s/%s/%s", attributes_dir,
                     attrs[i], files[j]);
            if (!probe_file_readable(path))
                return 0;
        }
    }
    return 1;
}

int playos__device_panel_overdrive_supported(const char *attributes_dir)
{
    char path[512];

    if (!attributes_dir || !attributes_dir[0])
        return 0;
    snprintf(path, sizeof(path), "%s/panel_overdrive/current_value",
             attributes_dir);
    return probe_file_readable(path);
}

int playos__device_bluetooth_supported(const char *class_dir)
{
    DIR *d;
    struct dirent *e;
    int found = 0;

    if (!class_dir || !class_dir[0])
        return 0;
    d = opendir(class_dir);
    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "hci", 3) == 0) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

static int default_probe(const char *id)
{
    if (!id)
        return 0;
    if (strcmp(id, "input.basic") == 0)
        return playos_input_controller_connected() || any_input_event_node();
    if (strcmp(id, "input.touch") == 0)
        return playos_input_touch_supported();
    if (strcmp(id, "input.keyboard") == 0 ||
        strcmp(id, "input.mouse") == 0 ||
        strcmp(id, "input.touchpad") == 0)
        return any_input_event_node();
    if (strcmp(id, "display.info") == 0) {
        PlayOSDisplayInfo info;
        return playos_display_get_info(&info) == 0;
    }
    if (strcmp(id, "display.brightness") == 0) {
        int pct = -1;
        return playos_display_get_brightness(&pct) == 0;
    }
    if (strcmp(id, "display.panel_overdrive") == 0)
        return playos__device_panel_overdrive_supported(
            "/sys/class/firmware-attributes/asus-armoury/attributes");
    if (strcmp(id, "power.battery") == 0)
        return file_readable("/sys/class/power_supply/BAT0/capacity");
    if (strcmp(id, "power.firmware_profile") == 0)
        return file_exists("/sys/firmware/acpi/platform_profile");
    if (strcmp(id, "power.suspend_s0i3") == 0)
        return mem_sleep_has_s2idle();
    if (strcmp(id, "power.battery_limit") == 0)
        return playos__device_battery_limit_supported("/sys/class/power_supply");
    if (strcmp(id, "power.tdp") == 0)
        return playos__device_tdp_supported(
            "/sys/class/firmware-attributes/asus-armoury/attributes");
    if (strcmp(id, "wireless.bluetooth") == 0)
        return playos__device_bluetooth_supported("/sys/class/bluetooth");
    if (strcmp(id, "system.overlay") == 0)
        return access("/usr/bin/playos-overlay", X_OK) == 0;
    if (strcmp(id, "input.haptics") == 0)
        return playos_input_haptics_supported();
    if (strcmp(id, "input.hotplug") == 0)
        return any_input_event_node();
    /* input.gyro is declared/reserved; S124 exposes no gyro API. */
    return 0;
}

static int capability_probed_index(int idx)
{
    if (g_probe_hook)
        return g_probe_hook(CAPABILITY_IDS[idx]) ? 1 : 0;
    return default_probe(CAPABILITY_IDS[idx]);
}

static int capability_supported_index(int idx)
{
    if (g_device.valid)
        return g_device.capability[idx] ? 1 : 0;
    /* Fallback baseline only: required contract capabilities. */
    return (idx == DEVICE_CAP_INPUT_BASIC ||
            idx == DEVICE_CAP_DISPLAY_INFO) ? 1 : 0;
}

/* ── Public API ────────────────────────────────────────────────────────── */

const char *playos_device_profile_id(void)
{
    ensure_loaded();
    return g_device.id;
}

const char *playos_device_profile_name(void)
{
    ensure_loaded();
    return g_device.name;
}

int playos_device_profile_schema_version(void)
{
    ensure_loaded();
    return g_device.schema_version;
}

const char *playos_device_profile_hash(void)
{
    ensure_loaded();
    return g_device.hash;
}

int playos_device_capability_supported(const char *id)
{
    int idx;

    ensure_loaded();
    if (!id)
        return 0;
    idx = capability_index(id);
    if (idx < 0)
        return 0;
    return capability_supported_index(idx);
}

int playos_device_capability_probed(const char *id)
{
    int idx;

    ensure_loaded();
    if (!id)
        return 0;
    idx = capability_index(id);
    if (idx < 0)
        return 0;
    return capability_probed_index(idx);
}

int playos_device_has_capability(const char *id)
{
    int idx;

    ensure_loaded();
    if (!id)
        return 0;
    idx = capability_index(id);
    if (idx < 0)
        return 0;
    return capability_supported_index(idx) && capability_probed_index(idx);
}

static PlayOSDeviceInputAction default_action_for_code(uint32_t code)
{
    switch (code) {
    case BTN_MODE:
    case KEY_PROG1:
    case BTN_TRIGGER_HAPPY1:
    case KEY_F17: /* ROG Ally Armoury Crate / Home (hid-asus) */
        return PLAYOS_DEVICE_ACTION_HOME;
    case KEY_PROG2:
    case BTN_TRIGGER_HAPPY2:
    case KEY_F16: /* ROG Ally Command Center (hid-asus) */
        return PLAYOS_DEVICE_ACTION_QUICK_SETTINGS;
    case KEY_VOLUMEUP:
        return PLAYOS_DEVICE_ACTION_VOLUME_UP;
    case KEY_VOLUMEDOWN:
        return PLAYOS_DEVICE_ACTION_VOLUME_DOWN;
    case BTN_DPAD_UP:
        return PLAYOS_DEVICE_ACTION_DPAD_UP;
    case BTN_DPAD_DOWN:
        return PLAYOS_DEVICE_ACTION_DPAD_DOWN;
    case BTN_DPAD_LEFT:
        return PLAYOS_DEVICE_ACTION_DPAD_LEFT;
    case BTN_DPAD_RIGHT:
        return PLAYOS_DEVICE_ACTION_DPAD_RIGHT;
    case BTN_SOUTH:
        return PLAYOS_DEVICE_ACTION_BUTTON_A;
    case BTN_EAST:
        return PLAYOS_DEVICE_ACTION_BUTTON_B;
    case BTN_WEST:
        return PLAYOS_DEVICE_ACTION_BUTTON_X;
    case BTN_NORTH:
        return PLAYOS_DEVICE_ACTION_BUTTON_Y;
    case BTN_START:
        return PLAYOS_DEVICE_ACTION_START;
    case BTN_SELECT:
        return PLAYOS_DEVICE_ACTION_SELECT;
    case ABS_X:
        return PLAYOS_DEVICE_ACTION_LEFT_STICK_X;
    case ABS_Y:
        return PLAYOS_DEVICE_ACTION_LEFT_STICK_Y;
    case ABS_RX:
        return PLAYOS_DEVICE_ACTION_RIGHT_STICK_X;
    case ABS_RY:
        return PLAYOS_DEVICE_ACTION_RIGHT_STICK_Y;
    case ABS_Z:
        return PLAYOS_DEVICE_ACTION_LEFT_TRIGGER;
    case ABS_RZ:
        return PLAYOS_DEVICE_ACTION_RIGHT_TRIGGER;
    default:
        return PLAYOS_DEVICE_ACTION_UNKNOWN;
    }
}

PlayOSDeviceInputAction playos_device_input_action(uint32_t evdev_code)
{
    ensure_loaded();
    if (g_device.valid) {
        for (int i = 0; i < g_device.action_count; i++) {
            if (g_device.actions[i].code == evdev_code)
                return g_device.actions[i].action;
        }
    }
    return default_action_for_code(evdev_code);
}

const char *playos_device_input_alias(const char *action)
{
    int idx;

    ensure_loaded();
    if (!g_device.valid || !action)
        return NULL;
    idx = input_field_index(action);
    if (idx < 0 || !g_device.input_present[idx])
        return NULL;
    return g_device.input_value[idx];
}

int playos_device_display_width(void)
{
    ensure_loaded();
    return g_device.display_width;
}

int playos_device_display_height(void)
{
    ensure_loaded();
    return g_device.display_height;
}

int playos_device_display_refresh_rate(void)
{
    ensure_loaded();
    return g_device.refresh_rate;
}
