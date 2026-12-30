/**
 * playos_input.h — PlayOS logical controller input
 *
 * Games receive hardware-agnostic logical input state.
 * PLAYOS_BUTTON_SYSTEM, PLAYOS_BUTTON_QUICK_MENU and PLAYOS_BUTTON_POWER
 * are reserved and are NEVER delivered to game processes.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PLAYOS_INPUT_H
#define PLAYOS_INPUT_H

#include <stdint.h>

/**
 * Touch (Sprint 17, ADR-0013). The panel is read from evdev, exactly like the
 * controller: no compositor or Wayland involvement, because PlayOS clients do not
 * present as Wayland surfaces. Coordinates are normalised 0..1 across the panel's
 * own range so callers need not know its resolution; raw values are provided for
 * callers that map to pixels.
 */
#define PLAYOS_TOUCH_POINT_MAX 10

typedef struct {
    int     active;
    int32_t id;            /* tracking id, stable while the finger is down */
    float   x, y;          /* 0..1 across the panel */
    int32_t raw_x, raw_y;  /* panel coordinates, for pixel mapping */
} PlayOSTouchPoint;

/**
 * Returns 1 if a touch panel is present, 0 otherwise.
 */
int playos_input_touch_supported(void);

/**
 * Fills up to max_points entries of points with the current touch snapshot.
 *
 * @param[out] points      Destination array.
 * @param[in]  max_points  Capacity of points.
 * @return  Number of active points (0 when the screen is untouched), or -1 if no
 *          panel is present.
 */
int playos_input_get_touch_state(PlayOSTouchPoint *points, int max_points);

#ifdef __cplusplus
extern "C" {
#endif

/** Button bitmask type. OR multiple flags to test combinations. */
typedef uint32_t playos_button_mask_t;

/** Button bitmask flags. */
enum {
    PLAYOS_BUTTON_SOUTH       = 1u << 0,   /**< A on Xbox layout */
    PLAYOS_BUTTON_EAST        = 1u << 1,   /**< B */
    PLAYOS_BUTTON_WEST        = 1u << 2,   /**< X */
    PLAYOS_BUTTON_NORTH       = 1u << 3,   /**< Y */
    PLAYOS_BUTTON_START       = 1u << 4,
    PLAYOS_BUTTON_SELECT      = 1u << 5,
    PLAYOS_BUTTON_SYSTEM      = 1u << 6,   /**< Xbox/Guide button — RESERVED, not delivered to games */
    PLAYOS_BUTTON_QUICK_MENU  = 1u << 7,   /**< Ally quick-menu button — RESERVED, not delivered to games */
    PLAYOS_BUTTON_DPAD_UP     = 1u << 8,
    PLAYOS_BUTTON_DPAD_DOWN   = 1u << 9,
    PLAYOS_BUTTON_DPAD_LEFT   = 1u << 10,
    PLAYOS_BUTTON_DPAD_RIGHT  = 1u << 11,
    PLAYOS_BUTTON_L1          = 1u << 12,
    PLAYOS_BUTTON_R1          = 1u << 13,
    PLAYOS_BUTTON_L3          = 1u << 14,  /**< Left stick click */
    PLAYOS_BUTTON_R3          = 1u << 15,  /**< Right stick click */
    PLAYOS_BUTTON_POWER       = 1u << 16,  /**< Ally power button — RESERVED, not delivered to games */
};

/** Axis indices into PlayOSControllerState.axes[]. */
typedef enum {
    PLAYOS_AXIS_LEFT_X        = 0,  /**< Left stick horizontal.  Range: [-1.0, 1.0] */
    PLAYOS_AXIS_LEFT_Y        = 1,  /**< Left stick vertical.    Range: [-1.0, 1.0] (up = negative) */
    PLAYOS_AXIS_RIGHT_X       = 2,  /**< Right stick horizontal. Range: [-1.0, 1.0] */
    PLAYOS_AXIS_RIGHT_Y       = 3,  /**< Right stick vertical.   Range: [-1.0, 1.0] */
    PLAYOS_AXIS_LEFT_TRIGGER  = 4,  /**< Left trigger.  Range: [0.0, 1.0] */
    PLAYOS_AXIS_RIGHT_TRIGGER = 5,  /**< Right trigger. Range: [0.0, 1.0] */
    PLAYOS_AXIS_COUNT         = 6
} PlayOSAxis;

/** Snapshot of controller state at a point in time. */
typedef struct {
    playos_button_mask_t buttons;      /**< Bitmask of button flags currently held */
    float                axes[PLAYOS_AXIS_COUNT];  /**< Axis values (see PlayOSAxis for ranges) */
    uint64_t             timestamp_us; /**< Microseconds since system boot */
} PlayOSControllerState;

/**
 * Returns 1 if the primary controller is connected, 0 otherwise.
 */
int playos_input_controller_connected(void);

/**
 * Fills *state with the current controller snapshot.
 *
 * @param[out] state  Destination for the controller snapshot.
 * @return  0 on success, -1 if no controller is connected or on error.
 */
int playos_input_get_controller_state(PlayOSControllerState *state);

/**
 * Convenience helper: returns non-zero if the given button is held.
 */
static inline int playos_input_button_down(const PlayOSControllerState *state,
                                           playos_button_mask_t button)
{
    return (state->buttons & button) != 0u;
}

/* ── Controller identity, hotplug and haptics (Sprint 124, additive) ──────
 *
 * Games can query which controller is connected, react to hotplug through a
 * monotonic generation counter, and drive rumble on controllers that report
 * force feedback. The API never exposes raw evdev handles or node paths, and
 * the sandbox keeps reserved/EC nodes out of reach through DAC.
 */

/** Maximum NUL-terminated controller id length (bus:vendor:product). */
#define PLAYOS_CONTROLLER_ID_MAX       64

/** Maximum NUL-terminated controller name length. */
#define PLAYOS_CONTROLLER_NAME_MAX     128

/** Controller capability bit: force-feedback rumble is available. */
#define PLAYOS_CONTROLLER_CAP_HAPTICS  (1u << 0)

/** Upper bound for a rumble pulse duration in milliseconds. */
#define PLAYOS_RUMBLE_MAX_DURATION_MS  5000u

/** Snapshot of the primary controller's identity and capabilities. */
typedef struct {
    int      connected;                         /**< 1 when a primary controller is connected */
    char     id[PLAYOS_CONTROLLER_ID_MAX];      /**< "<bus>:<vendor>:<product>" lowercase hex, e.g. "0003:045e:028e"; "" if disconnected */
    char     name[PLAYOS_CONTROLLER_NAME_MAX];  /**< controller name (evdev EVIOCGNAME, truncated/NUL-terminated); "" if disconnected */
    uint32_t capabilities;                      /**< PLAYOS_CONTROLLER_CAP_* bitmask; 0 when disconnected */
    uint32_t generation;                        /**< current hotplug generation */
} PlayOSControllerInfo;

/**
 * Returns 1 when the primary controller reports force feedback and the
 * library can open its writable haptic handle, 0 otherwise (including the
 * stub backend). Never negative. Poll at most once per second.
 */
int playos_input_haptics_supported(void);

/**
 * Starts a bounded rumble pulse on the primary controller.
 *
 * @param[in] low          Low-frequency (strong) motor intensity, clamped 0..1.
 * @param[in] high         High-frequency (weak) motor intensity, clamped 0..1.
 * @param[in] duration_ms  Pulse length in milliseconds; 0 stops any active
 *                         rumble (the intensities are still validated).
 *                         Non-zero values clamp to 1..PLAYOS_RUMBLE_MAX_DURATION_MS.
 * @return  0 accepted, -EINVAL for non-finite intensity, -ENOTSUP when
 *          haptics/rumble is unavailable or the stub backend is active,
 *          -ENODEV when no controller is connected, -EIO on evdev failure.
 *          A new call replaces any active effect.
 */
int playos_input_set_rumble(float low, float high, uint32_t duration_ms);

/**
 * Stops and erases any active rumble effect.
 *
 * @return  0 when stopped or already idle, -ENOTSUP when haptics are
 *          unavailable or on the stub backend, -ENODEV when no controller is
 *          connected, -EIO on evdev failure.
 */
int playos_input_stop_rumble(void);

/**
 * Monotonic hotplug generation for the primary controller.
 *
 * Starts at 0 and increments on connect, disconnect, reconnect or identity
 * change; never resets (compare with !=; wrap is allowed). The stub backend
 * always returns 0.
 */
uint32_t playos_input_controller_generation(void);

/**
 * Fills *out with the current primary controller identity and capabilities.
 *
 * @param[out] out  Destination; filled even when disconnected (connected=0,
 *                  empty id/name, capabilities=0, current generation).
 * @return  0 on success, -1 only when out is NULL.
 */
int playos_input_get_controller_info(PlayOSControllerInfo *out);

/* ── Text entry / on-screen keyboard (Sprint 17, ADR-0013) ────────────────
 *
 * A client asks for text; playos-overlay renders the keyboard and owns the
 * edit buffer; only the committed string - and the live changes the requester
 * mirrors into its own field - come back, and only to the requester. The
 * compositor accepts a request only from the foreground game or the shell.
 *
 * The Wayland transport lives in the raylib PlayOS backend (rcore_playos.c),
 * which already owns the client's connection and the generated playos-v1
 * bindings; this API keeps the public surface and the event queue and reaches
 * the backend through a weak hook. A build without the PlayOS backend (the
 * desktop SDK profile) reports "unsupported" and delivers no events.
 */

/** Maximum committed text this API carries (including the NUL). */
#define PLAYOS_TEXT_MAX 256

/** What the requester asks the overlay to show. */
typedef struct {
    const char *prompt;   /**< label above the keyboard; may be NULL/"" */
    uint32_t    max_len;  /**< maximum committed length; 0 = overlay default */
    int         masked;   /**< non-zero renders the buffer as dots (passwords) */
} PlayOSTextRequest;

/** Event kinds delivered by playos_input_poll_text(). */
typedef enum {
    PLAYOS_TEXT_EVENT_CHANGED = 1, /**< edit buffer changed; text[] is current */
    PLAYOS_TEXT_EVENT_COMMITTED,   /**< text[] is final; the request is over */
    PLAYOS_TEXT_EVENT_CANCELLED,   /**< dismissed without a commit */
} PlayOSTextEventType;

/** One text-entry event. */
typedef struct {
    PlayOSTextEventType type;
    char                text[PLAYOS_TEXT_MAX]; /**< NUL-terminated when present */
} PlayOSTextEvent;

/**
 * Returns 1 if text entry is available on this connection, 0 otherwise
 * (no PlayOS compositor, or a build without the PlayOS backend).
 */
int playos_input_text_supported(void);

/**
 * Raises the OSK for this client and starts a request. Only one request may be
 * active at a time; a second call replaces the first.
 *
 * @param[in] req  Request fields; copied before return (prompt may be NULL).
 * @return  0 if the request was sent, -1 if unavailable.
 */
int playos_input_request_text(const PlayOSTextRequest *req);

/** Aborts an in-flight request (e.g. the field lost focus). */
void playos_input_cancel_text(void);

/** Returns 1 while a request is in flight, 0 otherwise. */
int playos_input_text_active(void);

/**
 * Polls the next text event.
 *
 * @param[out] ev  Destination for the event.
 * @return  1 if an event was written, 0 when none are pending.
 */
int playos_input_poll_text(PlayOSTextEvent *ev);

#ifdef __cplusplus
}
#endif

#endif /* PLAYOS_INPUT_H */
