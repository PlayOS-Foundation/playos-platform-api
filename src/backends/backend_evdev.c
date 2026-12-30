#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 199309L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
/**
 * backend_evdev.c — evdev prototype backend for ROG Ally controller input
 *
 * Maps Linux evdev event codes to PlayOS logical button/axis contract.
 * Targets the ASUS ROG Ally (2023) built-in controller (Xbox-compatible HID).
 *
 * The Ally exposes its controls across more than one evdev node. The old
 * pre-reset backend opened three of them and this file does the same:
 *
 *   - gamepad node: all four stick axes plus BTN_SOUTH. Carries the standard
 *     face buttons, sticks, triggers, and d-pad.
 *   - home node: BTN_MODE without BTN_SOUTH (the Xbox/Guide button).
 *   - vendor node (hid-asus-ally): KEY_PROG1/KEY_PROG2 and
 *     BTN_TRIGGER_HAPPY1/BTN_TRIGGER_HAPPY2 (Armoury Crate / Command Center)
 *     and the hardware volume keys. This backend reads only the reserved
 *     buttons here; KEY_VOLUMEUP/DOWN are owned by the trusted shell.
 *
 * Button mapping (standard Xbox face buttons):
 *   BTN_SOUTH  → A     → PLAYOS_BUTTON_SOUTH
 *   BTN_EAST   → B     → PLAYOS_BUTTON_EAST
 *   BTN_WEST   → X     → PLAYOS_BUTTON_WEST
 *   BTN_NORTH  → Y     → PLAYOS_BUTTON_NORTH
 *   BTN_START  → START
 *   BTN_SELECT → SELECT
 *   BTN_THUMBL → L3
 *   BTN_THUMBR → R3
 *   BTN_TL     → L1 (left bumper)
 *   BTN_TR     → R1 (right bumper)
 *
 * Reserved buttons (stripped from game-facing snapshots):
 *   BTN_MODE           → PLAYOS_BUTTON_SYSTEM     (Xbox/Guide)
 *   KEY_PROG1          → PLAYOS_BUTTON_SYSTEM     (Armoury Crate / Home)
 *   BTN_TRIGGER_HAPPY1 → PLAYOS_BUTTON_SYSTEM     (Armoury Crate alt)
 *   KEY_PROG2          → PLAYOS_BUTTON_QUICK_MENU (Command Center)
 *   BTN_TRIGGER_HAPPY2 → PLAYOS_BUTTON_QUICK_MENU (Command Center alt)
 *
 * D-pad:
 *   ABS_HAT0X  (-1=left, 1=right) → DPAD_LEFT/RIGHT
 *   ABS_HAT0Y  (-1=up, 1=down)    → DPAD_UP/DOWN
 *
 * Sticks:
 *   ABS_X  → LEFT_X   [-32768, 32767] → normalized to [-1.0, 1.0]
 *   ABS_Y  → LEFT_Y   [-32768, 32767] → normalized to [-1.0, 1.0]
 *   ABS_RX → RIGHT_X  [-32768, 32767] → normalized to [-1.0, 1.0]
 *   ABS_RY → RIGHT_Y  [-32768, 32767] → normalized to [-1.0, 1.0]
 *
 * Triggers:
 *   ABS_Z  → LEFT_TRIGGER  [0, 255] → normalized to [0.0, 1.0]
 *   ABS_RZ → RIGHT_TRIGGER [0, 255] → normalized to [0.0, 1.0]
 *
 * SPDX-License-Identifier: MIT
 */

#include "backend_evdev.h"
#include "gamepad_db.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "playos/playos_logging.h"
#include "playos/playos_device.h"

/* ── Axis calibration ────────────────────────────────────────────── */

/* Xbox-compatible axis ranges (typical) */
#define STICK_MIN    (-32768)
#define STICK_MAX    (32767)
#define TRIGGER_MIN  (0)
#define TRIGGER_MAX  (255)    /* Some drivers use 1023; detect dynamically */

/* Dead zone: ignore stick movement below this fraction */
#define STICK_DEADZONE  0.05f

/* ── Internal state ──────────────────────────────────────────────── */

static int            evdev_fd = -1;              /* Gamepad node */
static int            home_fd = -1;               /* BTN_MODE-only node */
static int            vendor_fd = -1;             /* hid-asus-ally reserved node */
static int            trigger_max = TRIGGER_MAX;  /* Detected trigger range */
static uint64_t       boot_time_us = 0;

/* Sprint 124: controller identity/hotplug and haptics state. The O_RDWR
 * haptic handle is separate from the cached O_RDONLY node table because FF
 * playback writes to the device (O_RDONLY write(EV_FF) fails with EBADF). */
static int            controller_index = -1;
static int            controller_connected_state = 0;
static uint32_t       controller_generation_state = 0;
static char           controller_id_str[PLAYOS_CONTROLLER_ID_MAX];
static char           controller_name_str[PLAYOS_CONTROLLER_NAME_MAX];
static uint32_t       controller_caps_state = 0;
static int            haptic_fd = -1;
static int            haptic_effect_id = -1;
static uint64_t       rumble_deadline_us = 0;

/* ROG Ally built-in controller face-button quirk.
 *
 * The Ally's internal controller enumerates as a standard Xbox 360 pad
 * (name "Microsoft X-Box 360 pad", VID 045e:028e) on the SoC's internal USB
 * port (phys "usb-0000:09:00.3-2/input0"), but its face buttons follow the
 * Linux BTN_X/BTN_Y convention (physical X reports BTN_NORTH, physical Y
 * reports BTN_WEST). This swap fixes the Xbox-standard fallback table for
 * that device. When a SDL_GameControllerDB entry matches, the entry already
 * encodes the correct X/Y and this quirk is disabled (g_remap_from_db).
 * Env override: PLAYOS_ROG_ALLY_FACE_SWAP=1 forces the swap, =0 disables it. */
static int g_rog_ally_face_swap = 0;

/* Per-device remap resolved from the SDL_GameControllerDB (Sprint 13.6).
 * Falls back to the Xbox-standard table when the device has no DB entry. */
static struct playos_db_remap g_remap;
static int g_remap_from_db = 0;

/* Current button bitmap (before reserved-mask stripping) */
static playos_button_mask_t current_buttons = 0;

/* Current axis values (raw) */
static int32_t raw_axes[PLAYOS_AXIS_COUNT] = {0};

/* ── Timestamp helpers ───────────────────────────────────────────── */

static uint64_t get_time_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000UL + (uint64_t)ts.tv_nsec / 1000UL;
}

/* ── Bit-array helpers (raw evdev, not libevdev) ─────────────────── */

#define BITS_PER_LONG  (sizeof(unsigned long) * 8)
#define EVDEV_BITS(x)  (((unsigned long)(x) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, array) \
    (((array)[(unsigned long)(bit) / BITS_PER_LONG] >> \
      ((unsigned long)(bit) % BITS_PER_LONG)) & 1)

/* Cached capability snapshot for one event device. */
typedef struct {
    char           name[256];
    char           phys[256];
    struct input_id id;
    unsigned long  ev_bits[EVDEV_BITS(EV_MAX)];
    unsigned long  abs_bits[EVDEV_BITS(ABS_MAX)];
    unsigned long  key_bits[EVDEV_BITS(KEY_MAX)];
    unsigned long  ff_bits[EVDEV_BITS(FF_MAX)];
} evdev_caps_t;

static int evdev_get_caps(int fd, evdev_caps_t *caps)
{
    memset(caps, 0, sizeof(*caps));

    if (ioctl(fd, EVIOCGNAME(sizeof(caps->name) - 1), caps->name) < 0)
        caps->name[0] = '\0';
    if (ioctl(fd, EVIOCGPHYS(sizeof(caps->phys) - 1), caps->phys) < 0)
        caps->phys[0] = '\0';
    if (ioctl(fd, EVIOCGID, &caps->id) < 0)
        memset(&caps->id, 0, sizeof(caps->id));
    if (ioctl(fd, EVIOCGBIT(0, sizeof(caps->ev_bits)), caps->ev_bits) < 0)
        return -1;
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(caps->abs_bits)), caps->abs_bits) < 0)
        return -1;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(caps->key_bits)), caps->key_bits) < 0)
        return -1;
    /* FF bitmap is optional (most nodes lack EV_FF); EVIOCGBIT returns the
     * byte count on success, so only a negative result is an error. */
    if (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(caps->ff_bits)), caps->ff_bits) < 0)
        memset(caps->ff_bits, 0, sizeof(caps->ff_bits));

    return 0;
}

static int caps_has_rumble(const evdev_caps_t *caps)
{
    return TEST_BIT(EV_FF, caps->ev_bits) && TEST_BIT(FF_RUMBLE, caps->ff_bits);
}

static void evdev_copy_str(char *dst, size_t dst_sz, const char *src)
{
    size_t n = 0;

    if (!dst || dst_sz == 0)
        return;
    if (src) {
        while (src[n] != '\0' && n + 1 < dst_sz)
            n++;
    }
    if (n > 0)
        memcpy(dst, src, n);
    dst[n] = '\0';
}

static void controller_format_id(const struct input_id *id, char *out,
                                 size_t out_sz)
{
    char buf[PLAYOS_CONTROLLER_ID_MAX];

    snprintf(buf, sizeof(buf), "%04x:%04x:%04x",
             (unsigned)id->bustype, (unsigned)id->vendor,
             (unsigned)id->product);
    evdev_copy_str(out, out_sz, buf);
}

static void controller_fill_info(int fd)
{
    evdev_caps_t caps;

    if (evdev_get_caps(fd, &caps) == 0) {
        evdev_copy_str(controller_name_str, sizeof(controller_name_str),
                       caps.name);
        controller_caps_state = caps_has_rumble(&caps)
                                    ? PLAYOS_CONTROLLER_CAP_HAPTICS
                                    : 0;
    } else {
        controller_name_str[0] = '\0';
        controller_caps_state = 0;
    }
}

static int haptic_stop_effect(void)
{
    int rc = 0;

    if (haptic_fd >= 0 && haptic_effect_id >= 0) {
        struct input_event ev;

        memset(&ev, 0, sizeof(ev));
        ev.type = EV_FF;
        ev.code = (uint16_t)haptic_effect_id;
        ev.value = 0;
        if (write(haptic_fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev))
            rc = -EIO;
        if (ioctl(haptic_fd, EVIOCRMFF, haptic_effect_id) < 0 && rc == 0)
            rc = -EIO;
    }
    haptic_effect_id = -1;
    rumble_deadline_us = 0;
    if (haptic_fd >= 0) {
        close(haptic_fd);
        haptic_fd = -1;
    }
    return rc;
}

static void haptic_check_deadline(void)
{
    if (haptic_effect_id >= 0 && rumble_deadline_us != 0 &&
        get_time_us() >= rumble_deadline_us)
        (void)haptic_stop_effect();
}

static int haptic_ensure_fd(void)
{
    char path[64];

    if (haptic_fd >= 0) {
        if (fcntl(haptic_fd, F_GETFL) >= 0)
            return haptic_fd;
        haptic_fd = -1;
        haptic_effect_id = -1;
        rumble_deadline_us = 0;
    }
    if (controller_index < 0)
        return -1;
    snprintf(path, sizeof(path), "/dev/input/event%d", controller_index);
    haptic_fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    return haptic_fd;
}

static void controller_note_connected(int index, int fd)
{
    struct input_id id;
    char idbuf[PLAYOS_CONTROLLER_ID_MAX];

    memset(&id, 0, sizeof(id));
    memset(idbuf, 0, sizeof(idbuf));
    if (ioctl(fd, EVIOCGID, &id) == 0)
        controller_format_id(&id, idbuf, sizeof(idbuf));

    controller_index = index;
    controller_connected_state = 1;
    controller_generation_state++;
    evdev_copy_str(controller_id_str, sizeof(controller_id_str), idbuf);
    controller_fill_info(fd);
}

static void controller_note_disconnected(void)
{
    (void)haptic_stop_effect();
    controller_index = -1;
    if (controller_connected_state) {
        controller_connected_state = 0;
        controller_generation_state++;
        controller_id_str[0] = '\0';
        controller_name_str[0] = '\0';
        controller_caps_state = 0;
    }
}

static void controller_check_identity(void)
{
    struct input_id id;
    char idbuf[PLAYOS_CONTROLLER_ID_MAX];

    if (!controller_connected_state || evdev_fd < 0)
        return;
    memset(&id, 0, sizeof(id));
    memset(idbuf, 0, sizeof(idbuf));
    if (ioctl(evdev_fd, EVIOCGID, &id) == 0)
        controller_format_id(&id, idbuf, sizeof(idbuf));
    if (strcmp(idbuf, controller_id_str) != 0) {
        controller_generation_state++;
        evdev_copy_str(controller_id_str, sizeof(controller_id_str), idbuf);
        controller_fill_info(evdev_fd);
        (void)haptic_stop_effect();
    }
}

static int caps_has_gamepad_sticks(const evdev_caps_t *caps)
{
    return TEST_BIT(EV_ABS, caps->ev_bits) &&
           TEST_BIT(EV_KEY, caps->ev_bits) &&
           TEST_BIT(ABS_X,  caps->abs_bits) &&
           TEST_BIT(ABS_Y,  caps->abs_bits) &&
           TEST_BIT(ABS_RX, caps->abs_bits) &&
           TEST_BIT(ABS_RY, caps->abs_bits);
}

/* ── Button lookup table (reserved buttons only) ──────────────────── */
/* Standard face/aux buttons are resolved per-device through the
 * SDL_GameControllerDB remap (g_remap); see process_event(). */

typedef struct {
    uint16_t               evdev_code;
    playos_button_mask_t   button;
} button_map_t;

static const button_map_t BUTTON_MAP[] = {
    { BTN_MODE,            PLAYOS_BUTTON_SYSTEM      }, /* Xbox button — reserved */
    { KEY_PROG1,           PLAYOS_BUTTON_SYSTEM      }, /* Armoury Crate / Home */
    { KEY_PROG2,           PLAYOS_BUTTON_QUICK_MENU  }, /* Command Center */
    { BTN_TRIGGER_HAPPY1,  PLAYOS_BUTTON_SYSTEM      }, /* Armoury Crate alt */
    { BTN_TRIGGER_HAPPY2,  PLAYOS_BUTTON_QUICK_MENU  }, /* Command Center alt */
};

/* Logical PlayOS button for each database button slot. */
static const playos_button_mask_t DB_BUTTON_MASKS[PLAYOS_DB_BTN_COUNT] = {
    PLAYOS_BUTTON_SOUTH,   /* A */
    PLAYOS_BUTTON_EAST,    /* B */
    PLAYOS_BUTTON_WEST,    /* X */
    PLAYOS_BUTTON_NORTH,   /* Y */
    PLAYOS_BUTTON_SELECT,
    PLAYOS_BUTTON_START,
    PLAYOS_BUTTON_L3,
    PLAYOS_BUTTON_R3,
    PLAYOS_BUTTON_L1,
    PLAYOS_BUTTON_R1,
};

/* ── Normalization ───────────────────────────────────────────────── */

/**
 * Normalize a stick value from [min, max] to [-1.0, 1.0]
 * with dead zone around zero.
 */
static float normalize_stick(int32_t val, int32_t min, int32_t max)
{
    float range = (float)(max - min);
    if (range <= 0.0f) return 0.0f;

    /* Center at 0 */
    float centered = (float)(val - (min + max) / 2);
    float normalized = centered / (range / 2.0f);

    /* Apply dead zone */
    if (normalized > -STICK_DEADZONE && normalized < STICK_DEADZONE)
        return 0.0f;

    return normalized;
}

/**
 * Normalize a trigger value from [min, max] to [0.0, 1.0].
 */
static float normalize_trigger(int32_t val, int32_t min, int32_t max)
{
    float range = (float)(max - min);
    if (range <= 0.0f) return 0.0f;

    float normalized = (float)(val - min) / range;
    if (normalized < 0.0f) normalized = 0.0f;
    if (normalized > 1.0f) normalized = 1.0f;
    return normalized;
}

/* ── Event processing ────────────────────────────────────────────── */

/* Maximum events to drain per call to prevent unbounded blocking */
#define MAX_EVENTS_PER_CALL 64

/**
 * Drain pending events from the evdev fd and update internal state.
 * Capped at MAX_EVENTS_PER_CALL to guarantee bounded latency.
 */
static void process_event(const struct input_event *ev, int face_swap)
{
    size_t i;

    switch (ev->type) {
    case EV_KEY: {
        uint16_t code = ev->code;
        if (face_swap) {
            if (code == BTN_WEST)
                code = BTN_NORTH;
            else if (code == BTN_NORTH)
                code = BTN_WEST;
        }

        /* Standard buttons through the per-device database remap. */
        for (i = 0; i < PLAYOS_DB_BTN_COUNT; i++) {
            if ((int)code == g_remap.buttons[i]) {
                if (ev->value)
                    current_buttons |= DB_BUTTON_MASKS[i];
                else
                    current_buttons &= ~DB_BUTTON_MASKS[i];
                return;
            }
        }

        /* D-pad as buttons (pads without an ABS_HAT). */
        if (g_remap.dpad_hat_x < 0) {
            if ((int)code == g_remap.dpad_btn_up) {
                if (ev->value) { current_buttons |= PLAYOS_BUTTON_DPAD_UP;
                                 current_buttons &= ~PLAYOS_BUTTON_DPAD_DOWN; }
                else current_buttons &= ~PLAYOS_BUTTON_DPAD_UP;
                return;
            }
            if ((int)code == g_remap.dpad_btn_down) {
                if (ev->value) { current_buttons |= PLAYOS_BUTTON_DPAD_DOWN;
                                 current_buttons &= ~PLAYOS_BUTTON_DPAD_UP; }
                else current_buttons &= ~PLAYOS_BUTTON_DPAD_DOWN;
                return;
            }
            if ((int)code == g_remap.dpad_btn_left) {
                if (ev->value) { current_buttons |= PLAYOS_BUTTON_DPAD_LEFT;
                                 current_buttons &= ~PLAYOS_BUTTON_DPAD_RIGHT; }
                else current_buttons &= ~PLAYOS_BUTTON_DPAD_LEFT;
                return;
            }
            if ((int)code == g_remap.dpad_btn_right) {
                if (ev->value) { current_buttons |= PLAYOS_BUTTON_DPAD_RIGHT;
                                 current_buttons &= ~PLAYOS_BUTTON_DPAD_LEFT; }
                else current_buttons &= ~PLAYOS_BUTTON_DPAD_RIGHT;
                return;
            }
        }

        /* Reserved buttons (system / quick menu) — never given to games.
         * Profile action mapping resolves the aliases first; the built-in
         * BUTTON_MAP below remains as the fallback for recovery/missing
         * profiles and vendor keycodes the API does not map. */
        {
            playos_button_mask_t reserved = 0;
            PlayOSDeviceInputAction action = playos_device_input_action(code);

            if (action == PLAYOS_DEVICE_ACTION_HOME)
                reserved = PLAYOS_BUTTON_SYSTEM;
            else if (action == PLAYOS_DEVICE_ACTION_QUICK_SETTINGS)
                reserved = PLAYOS_BUTTON_QUICK_MENU;

            if (reserved == 0) {
                for (i = 0; i < sizeof(BUTTON_MAP) / sizeof(BUTTON_MAP[0]); i++) {
                    if (code == BUTTON_MAP[i].evdev_code) {
                        reserved = BUTTON_MAP[i].button;
                        break;
                    }
                }
            }
            if (reserved != 0) {
                if (ev->value)
                    current_buttons |= reserved;
                else
                    current_buttons &= ~reserved;
            }
        }
        break;
    }

    case EV_ABS:
        /* Sticks and triggers through the per-device remap. */
        if (ev->code == g_remap.abs_left_x)
            raw_axes[PLAYOS_AXIS_LEFT_X] = ev->value;
        else if (ev->code == g_remap.abs_left_y)
            raw_axes[PLAYOS_AXIS_LEFT_Y] = ev->value;
        else if (ev->code == g_remap.abs_right_x)
            raw_axes[PLAYOS_AXIS_RIGHT_X] = ev->value;
        else if (ev->code == g_remap.abs_right_y)
            raw_axes[PLAYOS_AXIS_RIGHT_Y] = ev->value;
        else if (ev->code == g_remap.abs_left_trigger)
            raw_axes[PLAYOS_AXIS_LEFT_TRIGGER] = ev->value;
        else if (ev->code == g_remap.abs_right_trigger)
            raw_axes[PLAYOS_AXIS_RIGHT_TRIGGER] = ev->value;

        /* D-pad via ABS_HAT (mutually exclusive directions). */
        if (g_remap.dpad_hat_x >= 0) {
            if (ev->code == g_remap.dpad_hat_x) {
                if (ev->value < 0) {
                    current_buttons |= PLAYOS_BUTTON_DPAD_LEFT;
                    current_buttons &= ~PLAYOS_BUTTON_DPAD_RIGHT;
                } else if (ev->value > 0) {
                    current_buttons |= PLAYOS_BUTTON_DPAD_RIGHT;
                    current_buttons &= ~PLAYOS_BUTTON_DPAD_LEFT;
                } else {
                    current_buttons &= ~(PLAYOS_BUTTON_DPAD_LEFT | PLAYOS_BUTTON_DPAD_RIGHT);
                }
            } else if (ev->code == g_remap.dpad_hat_x + 1) {
                if (ev->value < 0) {
                    current_buttons |= PLAYOS_BUTTON_DPAD_UP;
                    current_buttons &= ~PLAYOS_BUTTON_DPAD_DOWN;
                } else if (ev->value > 0) {
                    current_buttons |= PLAYOS_BUTTON_DPAD_DOWN;
                    current_buttons &= ~PLAYOS_BUTTON_DPAD_UP;
                } else {
                    current_buttons &= ~(PLAYOS_BUTTON_DPAD_UP | PLAYOS_BUTTON_DPAD_DOWN);
                }
            }
        }
        break;

    default:
        break;
    }
}

static void node_fd_release(int fd);

/* Returns 1 when the fd reports that its device disappeared (s2idle resets
 * the internal USB controller and udev recreates the event node), 0 otherwise. */
static int drain_fd(int fd, int face_swap)
{
    if (fd < 0) return 0;

    struct input_event ev;
    ssize_t n = 0;
    int count = 0;

    while (count < MAX_EVENTS_PER_CALL
           && (n = read(fd, &ev, sizeof(ev))) == sizeof(ev)) {
        count++;
        process_event(&ev, face_swap);
    }
    return n < 0 && (errno == ENODEV || errno == EBADF || errno == EIO);
}

/* Returns 1 when the controller fd died and must be reopened. */
static int drain_events(void)
{
    /* The Ally face-swap only patches the Xbox-standard fallback table.
     * When a DB entry matched, the entry already maps X/Y correctly. */
    int controller_dead = drain_fd(evdev_fd, g_rog_ally_face_swap && !g_remap_from_db);
    if (drain_fd(home_fd, 0)) {
        node_fd_release(home_fd);
        home_fd = -1;
    }
    if (drain_fd(vendor_fd, 0)) {
        node_fd_release(vendor_fd);
        vendor_fd = -1;
    }
    return controller_dead;
}

/* ── Device discovery ────────────────────────────────────────────── */

/**
 * Find and open the controller event device.
 * Returns fd on success, -1 if not found.
 */
/* ── Device discovery ────────────────────────────────────────────── */

typedef int (*evdev_caps_predicate)(const evdev_caps_t *caps);

/* ── Cached device handles ────────────────────────────────────────────────
 * Opening and then closing a /dev/input/eventN node is expensive: close(2)
 * runs evdev_release() → input_close_device() → synchronize_rcu(), which costs
 * tens of milliseconds. Discovery used to open+close up to 32 nodes per pass,
 * and the "missing class" retry ran every 2 s, so a client stalled ~0.4 s
 * every 2 s — measured on the ROG Ally as a process parked in D state in
 * __wait_rcu_gp (see the kernel stack below). Repeatedly closing the hid-asus
 * node also stopped it delivering the Armoury/home button to the shell.
 *
 *   __wait_rcu_gp ← synchronize_rcu_normal ← input_close_device
 *                 ← evdev_release ← __fput ← __x64_sys_close
 *
 * So: open each node at most once, keep the handle, and evaluate discovery
 * predicates against the cached fd. A scan then costs a few ioctls and closes
 * nothing, so it can safely stay on a 2 s retry.
 */
#define EVDEV_NODE_MAX 32
static int s_node_fd[EVDEV_NODE_MAX];
static int s_node_fd_ready;

static void node_fd_table_init(void)
{
    if (s_node_fd_ready)
        return;
    for (int i = 0; i < EVDEV_NODE_MAX; i++)
        s_node_fd[i] = -1;
    s_node_fd_ready = 1;
}

/* Cached handle for /dev/input/event<index>, opened on first use. */
static int node_fd(int index)
{
    if (index < 0 || index >= EVDEV_NODE_MAX)
        return -1;

    node_fd_table_init();

    if (s_node_fd[index] >= 0) {
        if (fcntl(s_node_fd[index], F_GETFL) >= 0)
            return s_node_fd[index];
        s_node_fd[index] = -1;              /* invalidated — reopen below */
    }

    char path[64];
    snprintf(path, sizeof(path), "/dev/input/event%d", index);
    s_node_fd[index] = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    return s_node_fd[index];
}

/* The only place a device handle is closed: when a *selected* node goes stale,
 * drop it from the cache so the next scan reopens it. */
static void node_fd_release(int fd)
{
    if (fd < 0)
        return;

    node_fd_table_init();
    for (int i = 0; i < EVDEV_NODE_MAX; i++)
        if (s_node_fd[i] == fd)
            s_node_fd[i] = -1;
    close(fd);
}

static int open_matching_device(const char *what, evdev_caps_predicate pred)
{
    for (int i = 0; i < EVDEV_NODE_MAX; i++) {
        int fd = node_fd(i);
        if (fd < 0)
            continue;

        evdev_caps_t caps;
        if (evdev_get_caps(fd, &caps) != 0)
            continue;                       /* keep the handle — do not close */

        if (pred(&caps)) {
            char dev_path[64];
            snprintf(dev_path, sizeof(dev_path), "/dev/input/event%d", i);
            PLAYOS_LOG_I("input", "platform: %s: %s (%s)",
                         what, caps.name[0] ? caps.name : "?", dev_path);
            return fd;
        }
    }

    return -1;
}

static int is_home_node(const evdev_caps_t *caps)
{
    return TEST_BIT(BTN_MODE, caps->key_bits) &&
           !TEST_BIT(BTN_SOUTH, caps->key_bits);
}

static int is_vendor_node(const evdev_caps_t *caps)
{
    int has_reserved_buttons =
        TEST_BIT(KEY_PROG1, caps->key_bits) ||
        TEST_BIT(KEY_PROG2, caps->key_bits) ||
        TEST_BIT(BTN_TRIGGER_HAPPY1, caps->key_bits) ||
        TEST_BIT(BTN_TRIGGER_HAPPY2, caps->key_bits);

    return has_reserved_buttons &&
           !TEST_BIT(BTN_SOUTH, caps->key_bits) &&
           !TEST_BIT(BTN_MODE, caps->key_bits);
}

/**
 * Find and open the controller event device.
 * Returns fd on success, -1 if not found.
 */
static int open_controller(int *index_out)
{
    int best_fd = -1;
    int best_index = -1;

    if (index_out)
        *index_out = -1;

    /* Scan /dev/input/event* for a joystick device */
    for (int i = 0; i < EVDEV_NODE_MAX; i++) {
        int fd = node_fd(i);
        if (fd < 0)
            continue;

        char dev_path[64];
        snprintf(dev_path, sizeof(dev_path), "/dev/input/event%d", i);

        evdev_caps_t caps;
        if (evdev_get_caps(fd, &caps) != 0) {
            PLAYOS_LOG_D("input", "platform: skip %s: ioctl failed", dev_path);
            continue;                       /* keep the handle — do not close */
        }

        if (!caps_has_gamepad_sticks(&caps)) {
            PLAYOS_LOG_D("input", "platform: skip %s (%s): missing gamepad "
                         "sticks/keys", caps.name[0] ? caps.name : "?", dev_path);
            continue;
        }

        if (!TEST_BIT(BTN_SOUTH, caps.key_bits)) {
            PLAYOS_LOG_D("input", "platform: skip %s (%s): missing BTN_SOUTH",
                         caps.name[0] ? caps.name : "?", dev_path);
            continue;
        }

        /* Prefer Xbox/Ally/PlayStation controllers by name */
        int is_preferred =
            strstr(caps.name, "Xbox") || strstr(caps.name, "xbox") ||
            strstr(caps.name, "X-Box") ||
            strstr(caps.name, "Microsoft") ||
            strstr(caps.name, "ASUE") ||
            strstr(caps.name, "ASUS") ||
            strstr(caps.name, "ROG Ally") ||
            strstr(caps.name, "Gamepad") ||
            strstr(caps.name, "Sony") ||
            strstr(caps.name, "DualSense") ||
            strstr(caps.name, "DualShock") ||
            strstr(caps.name, "Wireless Controller");

        if (is_preferred) {
            PLAYOS_LOG_I("input", "platform: found gamepad: %s (%s) fd=%d",
                         caps.name, dev_path, fd);
            /* Detect trigger range from ABS_Z */
            struct input_absinfo abs_info;
            if (ioctl(fd, EVIOCGABS(ABS_Z), &abs_info) == 0) {
                trigger_max = abs_info.maximum;
                PLAYOS_LOG_D("input", "platform: trigger max = %d", trigger_max);
            }
            if (index_out)
                *index_out = i;
            return fd;
        }

        /* Keep the first viable fallback */
        if (best_fd < 0) {
            best_fd = fd;
            best_index = i;
            PLAYOS_LOG_I("input", "platform: found gamepad (fallback): %s (%s) fd=%d",
                         caps.name, dev_path, fd);
        } else {
            PLAYOS_LOG_D("input", "platform: ignoring additional gamepad: %s (%s)",
                         caps.name, dev_path);
        }
    }

    if (best_fd >= 0) {
        struct input_absinfo abs_info;
        if (ioctl(best_fd, EVIOCGABS(ABS_Z), &abs_info) == 0) {
            trigger_max = abs_info.maximum;
        }
        if (index_out)
            *index_out = best_index;
    }

    return best_fd;
}

static int open_home_node(void)
{
    return open_matching_device("home node", is_home_node);
}

static int open_vendor_node(void)
{
    return open_matching_device("vendor node", is_vendor_node);
}

/* Detect the ROG Ally face-swap quirk for the opened gamepad fd. */
static int platform_rog_ally_face_swap(const char *name, const char *phys)
{
    const char *env = getenv("PLAYOS_ROG_ALLY_FACE_SWAP");
    if (env && env[0]) {
        if (env[0] == '1' || env[0] == 'y' || env[0] == 'Y')
            return 1;
        if (env[0] == '0' || env[0] == 'n' || env[0] == 'N')
            return 0;
    }
    return strstr(name, "X-Box") != NULL &&
           strncmp(phys, "usb-0000:09:00.3-2", 18) == 0;
}

static void platform_detect_face_swap(int fd)
{
    char name[256] = {0};
    char phys[256] = {0};
    ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
    ioctl(fd, EVIOCGPHYS(sizeof(phys) - 1), phys);
    g_rog_ally_face_swap = platform_rog_ally_face_swap(name, phys);
    PLAYOS_LOG_I("input", "platform: gamepad face-swap quirk %s "
                 "(name='%s' phys='%s')",
                 g_rog_ally_face_swap ? "ON" : "off", name, phys);
}

/* Resolve the SDL_GameControllerDB entry for the opened gamepad and install
 * the per-device remap (Sprint 13.6). Falls back to the Xbox-standard table
 * when the device has no entry. */
static void platform_resolve_remap(int fd)
{
    struct input_id id;
    memset(&id, 0, sizeof(id));
    if (ioctl(fd, EVIOCGID, &id) < 0)
        id.bustype = id.vendor = id.product = id.version = 0;

    struct playos_db_evdev_tables tables;
    int ok = playos_db_build_tables(fd, &tables);

    if (ok == 0 &&
        playos_db_resolve(&tables, id.bustype, id.vendor, id.product,
                          id.version, &g_remap) == 0) {
        g_remap_from_db = 1;
        char name[256] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        PLAYOS_LOG_I("input", "platform: gamepad DB entry matched "
                     "(name='%s' bustype=%04x vendor=%04x product=%04x)",
                     name, id.bustype, id.vendor, id.product);
    } else {
        g_remap_from_db = 0;
        playos_db_default_remap(&g_remap);
        char name[256] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        PLAYOS_LOG_I("input", "platform: no gamepad DB entry for '%s' "
                     "(bustype=%04x vendor=%04x product=%04x) — Xbox fallback",
                     name, id.bustype, id.vendor, id.product);
    }

    /* Detect trigger range from the resolved left-trigger axis. */
    if (g_remap.abs_left_trigger >= 0) {
        struct input_absinfo abs_info;
        if (ioctl(fd, EVIOCGABS(g_remap.abs_left_trigger), &abs_info) == 0) {
            trigger_max = abs_info.maximum;
            PLAYOS_LOG_D("input", "platform: trigger max = %d", trigger_max);
        }
    }
}

/* ── Public backend API ──────────────────────────────────────────── */

static int controller_refresh(void)
{
    /* Full /dev/input/event0-31 scans are expensive. A node that is
     * genuinely absent must not turn each poll into an open+ioctl pass over
     * every event device, so failed discovery retries are throttled. */
    const uint64_t RESCAN_INTERVAL_US = 2000000; /* 2s */
    static uint64_t controller_next_retry_us = 0;
    static uint64_t home_next_retry_us = 0;
    static uint64_t vendor_next_retry_us = 0;

    if (evdev_fd >= 0) {
        /* Check if fd is still valid and the device still exists (a deleted
         * evdev node keeps F_GETFL succeeding but EVIOCGNAME returns ENODEV). */
        char probe_name[32];
        if (fcntl(evdev_fd, F_GETFL) < 0 ||
            ioctl(evdev_fd, EVIOCGNAME(sizeof(probe_name)), probe_name) < 0) {
            /* Stale fd — drop it from the cache and re-scan */
            PLAYOS_LOG_W("input", "platform: controller fd stale, re-scanning");
            controller_note_disconnected();
            node_fd_release(evdev_fd);
            evdev_fd = -1;
        }
    }

    if (evdev_fd < 0) {
        uint64_t now = get_time_us();
        if (now < controller_next_retry_us)
            return 0;

        int index = -1;
        evdev_fd = open_controller(&index);
        if (evdev_fd < 0) {
            controller_note_disconnected();
            PLAYOS_LOG_W("input", "platform: no controller device found "
                         "(scanned /dev/input/event0-31)");
            controller_next_retry_us = now + RESCAN_INTERVAL_US;
            return 0;
        }

        platform_detect_face_swap(evdev_fd);
        platform_resolve_remap(evdev_fd);
        controller_note_connected(index, evdev_fd);

        /* Capture boot time on first connection */
        if (boot_time_us == 0) {
            boot_time_us = get_time_us();
        }

        PLAYOS_LOG_I("input", "platform: controller connected (fd=%d)",
                     evdev_fd);
    }

    controller_check_identity();
    haptic_check_deadline();

    /* Best-effort re-scan of the two reserved-button nodes. These are
     * independent evdev streams on the ROG Ally (home + armoury crate),
     * so a missing node must not mask an otherwise healthy controller. */
    if (home_fd >= 0 && fcntl(home_fd, F_GETFL) < 0) {
        PLAYOS_LOG_W("input", "platform: home node fd stale, re-scanning");
        node_fd_release(home_fd);
        home_fd = -1;
    }
    if (home_fd < 0) {
        uint64_t now = get_time_us();
        if (now >= home_next_retry_us) {
            home_fd = open_home_node();
            if (home_fd >= 0) {
                PLAYOS_LOG_I("input", "platform: home node connected (fd=%d)",
                             home_fd);
            }
            home_next_retry_us = now + RESCAN_INTERVAL_US;
        }
    }

    if (vendor_fd >= 0 && fcntl(vendor_fd, F_GETFL) < 0) {
        PLAYOS_LOG_W("input", "platform: vendor node fd stale, re-scanning");
        node_fd_release(vendor_fd);
        vendor_fd = -1;
    }
    if (vendor_fd < 0) {
        uint64_t now = get_time_us();
        if (now >= vendor_next_retry_us) {
            vendor_fd = open_vendor_node();
            if (vendor_fd >= 0) {
                PLAYOS_LOG_I("input", "platform: vendor node connected (fd=%d)",
                             vendor_fd);
            }
            vendor_next_retry_us = now + RESCAN_INTERVAL_US;
        }
    }

    return evdev_fd >= 0 ? 1 : 0;
}

int backend_evdev_controller_connected(void)
{
    return controller_refresh();
}

int backend_evdev_get_controller_state(PlayOSControllerState *state)
{
    if (!state) return -1;

    if (evdev_fd < 0) {
        if (!backend_evdev_controller_connected()) return -1;
    }

    /* Drain pending events; a removed device (s2idle USB reset) must be
     * dropped and re-opened or the game keeps reading a dead fd forever. */
    if (drain_events()) {
        PLAYOS_LOG_W("input", "platform: controller device removed; reopening");
        controller_note_disconnected();
        node_fd_release(evdev_fd);
        evdev_fd = -1;
        current_buttons = 0;
        memset(raw_axes, 0, sizeof(raw_axes));
        if (!backend_evdev_controller_connected()) return -1;
        if (drain_events()) return -1;
    }

    /* Fill state */
    state->buttons     = current_buttons;
    state->timestamp_us = get_time_us();

    /* Normalize axes */
    state->axes[PLAYOS_AXIS_LEFT_X] =
        normalize_stick(raw_axes[PLAYOS_AXIS_LEFT_X], STICK_MIN, STICK_MAX);
    state->axes[PLAYOS_AXIS_LEFT_Y] =
        normalize_stick(raw_axes[PLAYOS_AXIS_LEFT_Y], STICK_MIN, STICK_MAX);
    state->axes[PLAYOS_AXIS_RIGHT_X] =
        normalize_stick(raw_axes[PLAYOS_AXIS_RIGHT_X], STICK_MIN, STICK_MAX);
    state->axes[PLAYOS_AXIS_RIGHT_Y] =
        normalize_stick(raw_axes[PLAYOS_AXIS_RIGHT_Y], STICK_MIN, STICK_MAX);
    state->axes[PLAYOS_AXIS_LEFT_TRIGGER] =
        normalize_trigger(raw_axes[PLAYOS_AXIS_LEFT_TRIGGER],
                          TRIGGER_MIN, trigger_max);
    state->axes[PLAYOS_AXIS_RIGHT_TRIGGER] =
        normalize_trigger(raw_axes[PLAYOS_AXIS_RIGHT_TRIGGER],
                          TRIGGER_MIN, trigger_max);

    return 0;
}

/* ── Controller info/hotplug and haptics (Sprint 124) ─────────────── */

int backend_evdev_haptics_supported(void)
{
    haptic_check_deadline();
    if (!controller_refresh())
        return 0;
    if (!(controller_caps_state & PLAYOS_CONTROLLER_CAP_HAPTICS))
        return 0;
    return haptic_ensure_fd() >= 0 ? 1 : 0;
}

int backend_evdev_set_rumble(uint16_t strong, uint16_t weak,
                             uint32_t duration_ms)
{
    struct ff_effect effect;
    struct input_event ev;

    if (duration_ms == 0)
        return backend_evdev_stop_rumble();
    if (duration_ms > PLAYOS_RUMBLE_MAX_DURATION_MS)
        duration_ms = PLAYOS_RUMBLE_MAX_DURATION_MS;

    haptic_check_deadline();
    if (!controller_refresh())
        return -ENODEV;
    if (!(controller_caps_state & PLAYOS_CONTROLLER_CAP_HAPTICS))
        return -ENOTSUP;

    /* A new call replaces any active effect (stop/erase the old one). */
    if (haptic_effect_id >= 0)
        (void)haptic_stop_effect();
    if (haptic_ensure_fd() < 0)
        return -ENOTSUP;

    memset(&effect, 0, sizeof(effect));
    effect.type = FF_RUMBLE;
    effect.id = -1;
    effect.direction = 0;
    effect.u.rumble.strong_magnitude = strong;
    effect.u.rumble.weak_magnitude = weak;
    effect.replay.length = (uint16_t)duration_ms;
    effect.replay.delay = 0;
    if (ioctl(haptic_fd, EVIOCSFF, &effect) < 0) {
        (void)haptic_stop_effect();
        return -EIO;
    }

    haptic_effect_id = effect.id;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_FF;
    ev.code = (uint16_t)effect.id;
    ev.value = 1;
    if (write(haptic_fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev)) {
        (void)haptic_stop_effect();
        return -EIO;
    }
    rumble_deadline_us = get_time_us() + (uint64_t)duration_ms * 1000u;
    return 0;
}

int backend_evdev_stop_rumble(void)
{
    haptic_check_deadline();
    if (!controller_refresh())
        return -ENODEV;
    if (!(controller_caps_state & PLAYOS_CONTROLLER_CAP_HAPTICS))
        return -ENOTSUP;
    if (haptic_effect_id < 0 && haptic_fd < 0)
        return 0;
    return haptic_stop_effect();
}

uint32_t backend_evdev_controller_generation(void)
{
    (void)controller_refresh();
    return controller_generation_state;
}

int backend_evdev_get_controller_info(PlayOSControllerInfo *out)
{
    if (!out)
        return -1;

    memset(out, 0, sizeof(*out));
    (void)controller_refresh();
    haptic_check_deadline();

    out->generation = controller_generation_state;
    if (controller_connected_state) {
        out->connected = 1;
        evdev_copy_str(out->id, sizeof(out->id), controller_id_str);
        evdev_copy_str(out->name, sizeof(out->name), controller_name_str);
        out->capabilities = controller_caps_state;
    }
    return 0;
}

/* ── Touch (Sprint 17, ADR-0013) ─────────────────────────────────────────────
 *
 * The panel is read exactly like the controller: evdev, in this process, with no
 * compositor or Wayland involvement. The seat is not the path here — PlayOS
 * clients present no Wayland surfaces at all (ADR-0013) — so touch has to arrive
 * the way the gamepad already does.
 *
 * Multitouch arrives as slots: ABS_MT_SLOT selects a slot, ABS_MT_TRACKING_ID
 * opens a point (or closes it, with -1) and ABS_MT_POSITION_X/Y place it. One
 * entry is kept per slot; active ones are exposed normalised to 0..1 across the
 * panel's own range. Panels that report single-touch (BTN_TOUCH + ABS_X/ABS_Y)
 * are exposed as one point so older hardware still works.
 */

#define TOUCH_SLOT_MAX 16

struct touch_slot_state {
    int32_t id;   /* tracking id, -1 when free */
    int32_t x, y;
};

static int     touch_fd      = -1;
static int     touch_tried   = 0;
static int     touch_cur     = 0;
static int     touch_single  = 0;   /* panel is single-touch */
static int     touch_down    = 0;   /* BTN_TOUCH state (single-touch only) */
static int32_t touch_sx, touch_sy;
static int32_t touch_min_x, touch_max_x = 1;
static int32_t touch_min_y, touch_max_y = 1;
static struct touch_slot_state touch_slots[TOUCH_SLOT_MAX];

static int
caps_has_multitouch(const evdev_caps_t *caps)
{
    return TEST_BIT(EV_ABS, caps->ev_bits) &&
           TEST_BIT(EV_KEY, caps->ev_bits) &&
           TEST_BIT(ABS_MT_POSITION_X, caps->abs_bits) &&
           TEST_BIT(ABS_MT_POSITION_Y, caps->abs_bits);
}

static int
caps_has_single_touch(const evdev_caps_t *caps)
{
    return TEST_BIT(EV_ABS, caps->ev_bits) &&
           TEST_BIT(EV_KEY, caps->ev_bits) &&
           TEST_BIT(BTN_TOUCH, caps->key_bits) &&
           TEST_BIT(ABS_X, caps->abs_bits) &&
           TEST_BIT(ABS_Y, caps->abs_bits);
}

static void
touch_read_range(void)
{
    struct input_absinfo ai;

    if (ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_X), &ai) == 0 && ai.maximum > ai.minimum) {
        touch_min_x = ai.minimum;
        touch_max_x = ai.maximum;
    } else if (ioctl(touch_fd, EVIOCGABS(ABS_X), &ai) == 0 && ai.maximum > ai.minimum) {
        touch_min_x = ai.minimum;
        touch_max_x = ai.maximum;
    }
    if (ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_Y), &ai) == 0 && ai.maximum > ai.minimum) {
        touch_min_y = ai.minimum;
        touch_max_y = ai.maximum;
    } else if (ioctl(touch_fd, EVIOCGABS(ABS_Y), &ai) == 0 && ai.maximum > ai.minimum) {
        touch_min_y = ai.minimum;
        touch_max_y = ai.maximum;
    }
}

static void
touch_ensure(void)
{
    if (touch_fd >= 0 || touch_tried)
        return;
    touch_tried = 1;

    for (int i = 0; i < EVDEV_NODE_MAX; i++) {
        int fd = node_fd(i);
        evdev_caps_t caps;

        if (fd < 0 || evdev_get_caps(fd, &caps) != 0)
            continue;
        if (caps_has_multitouch(&caps)) {
            touch_fd = fd;
            touch_single = 0;
            PLAYOS_LOG_W("input", "platform: touch panel '%s' (multitouch)", caps.name);
            break;
        }
        if (caps_has_single_touch(&caps)) {
            touch_fd = fd;
            touch_single = 1;
            PLAYOS_LOG_W("input", "platform: touch panel '%s' (single-touch)", caps.name);
            break;
        }
    }

    if (touch_fd < 0) {
        PLAYOS_LOG_W("input", "platform: no touch panel found");
        return;
    }

    for (int i = 0; i < TOUCH_SLOT_MAX; i++)
        touch_slots[i].id = -1;
    touch_read_range();
}

static void
touch_handle_event(const struct input_event *ev)
{
    if (ev->type == EV_ABS) {
        switch (ev->code) {
        case ABS_MT_SLOT:
            if (ev->value >= 0 && ev->value < TOUCH_SLOT_MAX)
                touch_cur = ev->value;
            break;
        case ABS_MT_TRACKING_ID:
            touch_slots[touch_cur].id = (ev->value < 0) ? -1 : ev->value;
            break;
        case ABS_MT_POSITION_X:
            touch_slots[touch_cur].x = ev->value;
            break;
        case ABS_MT_POSITION_Y:
            touch_slots[touch_cur].y = ev->value;
            break;
        case ABS_X:
            if (touch_single)
                touch_sx = ev->value;
            break;
        case ABS_Y:
            if (touch_single)
                touch_sy = ev->value;
            break;
        default:
            break;
        }
    } else if (ev->type == EV_KEY && ev->code == BTN_TOUCH) {
        touch_down = ev->value ? 1 : 0;
    }
}

static void
touch_drain(void)
{
    struct input_event ev[32];
    ssize_t n;

    while ((n = read(touch_fd, ev, sizeof(ev))) > 0) {
        int count = (int)(n / (ssize_t)sizeof(ev[0]));
        for (int i = 0; i < count; i++)
            touch_handle_event(&ev[i]);
    }
}

static float
touch_norm(int32_t v, int32_t min, int32_t max)
{
    float span = (float)(max - min);

    if (span <= 0.0f)
        return 0.0f;
    float f = ((float)(v - min)) / span;
    if (f < 0.0f) f = 0.0f;
    if (f > 1.0f) f = 1.0f;
    return f;
}

int
backend_evdev_touch_supported(void)
{
    touch_ensure();
    return touch_fd >= 0 ? 1 : 0;
}

int
backend_evdev_get_touch_state(PlayOSTouchPoint *points, int max_points)
{
    int n = 0;

    if (!points || max_points <= 0)
        return -1;

    touch_ensure();
    if (touch_fd < 0)
        return -1;

    touch_drain();

    for (int i = 0; i < TOUCH_SLOT_MAX && n < max_points; i++) {
        if (touch_slots[i].id < 0)
            continue;
        points[n].active  = 1;
        points[n].id      = touch_slots[i].id;
        points[n].raw_x   = touch_slots[i].x;
        points[n].raw_y   = touch_slots[i].y;
        points[n].x       = touch_norm(touch_slots[i].x, touch_min_x, touch_max_x);
        points[n].y       = touch_norm(touch_slots[i].y, touch_min_y, touch_max_y);
        n++;
    }

    if (n == 0 && touch_single && touch_down && max_points > 0) {
        points[0].active = 1;
        points[0].id     = 0;
        points[0].raw_x  = touch_sx;
        points[0].raw_y  = touch_sy;
        points[0].x      = touch_norm(touch_sx, touch_min_x, touch_max_x);
        points[0].y      = touch_norm(touch_sy, touch_min_y, touch_max_y);
        n = 1;
    }

    return n;
}
