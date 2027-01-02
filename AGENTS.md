> **License:** see [`README.md`](README.md) `## License`, `LICENSE` and `NOTICE`/`THIRD_PARTY_NOTICES.md`.

# AGENTS.md — playos-platform-api

> **Implementation status:** 🟢 Implemented — public ABI v1, library 0.13.0 (Sprint 140 `playos_storage_get_removable_path()`; Sprint 127 cloud save slots `playos_cloud_save_*`; Sprint 124 controller identity/hotplug/haptics `playos_input_set_rumble()`, Sprint 125 `playos_power_get_quality_recommendation()`, Sprint 25 account API, Sprint 101 account register, Sprint 96 platform_profile read, Sprint 88 device profile API, Sprint 112 cloud services, Sprint 24 trusted store client, Sprint 121 `playos_store_icon_path()`). Real implementations: `playos_system.c` (/proc, /sys, env), `playos_storage.c` (per-game paths from `PLAYOS_GAME_ID`, atomic writes, free space), `playos_logging.c` (structured stderr logs + crash marker), `playos_lifecycle.c` (fd-based lifecycle events), `playos_input.c` (evdev gamepads + controller DB, touch, OSK text entry, S124 haptics/hotplug/controller info via a separate O_RDWR haptic handle), `playos_audio.c` (system master volume/mute via the ALSA mixer), `playos_power.c` (battery/thermal sysfs + perf-profile IPC), `playos_display.c` (EDID preferred timing for display info, backlight read/write), `playos_account.c` (Sprint 25: `PLAYOS_ACCOUNT_FD` tickets + `account.sock` link management; Sprint 112 trusted shell ServiceTicket), `playos_cloud.c` + `playos_cloud_saves.c` (Sprint 112: local-first leaderboards/achievements queue + bounded libcurl transport; Sprint 127: versioned local-first cloud save slots, SHA-256/base64, JSON+base64 HTTP with conflict/sync), `playos_store.c` + `playos_store_json.c` (Sprint 24: trusted store sources/catalog cache + per-request worker spawn/event poll; Sprint 121: read-only `playos_store_icon_path()` cached-icon lookup; `-EACCES` for non-root; host tests enable `PLAYOS_STORE_TEST_HOOKS`), `playos_device.c` (Sprint 88: cached `/usr/share/playos/device-profile.json` loader, `playos_device_*` capability merge/input/display API, built-in generic fallback). `playos_display_set_vsync()` remains a stub by design (the compositor owns display policy). Audio playback is not in libplayos — apps use their own audio framework. Backends: evdev (device) and stub (host/desktop). CMake builds `libplayos.so`; host tests: `test_power`, `test_gamepad_db`, `test_account`, `test_cloud`, `test_cloud_saves`, `test_device`, `test_input`, storage/desktop suites.

**Sprint 135 env overrides:** `PLAYOS_DATA_DIR` (storage root, crash marker, store data dir; default `/data`), `PLAYOS_RUNTIME_DIR` (power control socket; default `/run/playos`), `PLAYOS_DEVICE_PROFILE` (device-profile override) and `PLAYOS_STORE_DATA_DIR` are honoured so the desktop-hosted session uses its own roots; device defaults are unchanged. `playos_input.h` currently exposes controller, touch and OSK text entry only — **no physical keyboard/mouse API** (the parked S20 native-browser foundation BF-1; see `playos-spec/src/sprints/Sprint-20.md`).

This repository contains **libplayos** — the public C ABI that game developers use to interact with the PlayOS runtime. It is the only interface games are allowed to use; they must not call into the compositor, init, or shell directly.

## Specification Reference

Before touching any header or source file, read:
- [`playos-spec/src/platform-api.md`](https://github.com/PlayOS-Foundation/playos-spec/blob/main/src/platform-api.md) — canonical API spec (all signatures, semantics, error codes)
- [`playos-spec/src/architecture.md`](https://github.com/PlayOS-Foundation/playos-spec/blob/main/src/architecture.md) — system context

## Repository Layout

```
include/playos/
├── playos.h            ← Master include (include this, not individual headers)
├── playos_system.h     ← API version + OS/device/CPU/GPU/memory/locale info
├── playos_lifecycle.h  ← Lifecycle events (fd-based)
├── playos_input.h      ← Gamepad, button bitmasks, axes, touch, OSK text entry
├── playos_display.h    ← Display info, backlight brightness; set_vsync stub
├── playos_storage.h    ← Per-game paths, atomic writes, free space
├── playos_audio.h      ← System master volume/mute (ALSA mixer)
├── playos_power.h      ← Battery, thermal state, performance profile
├── playos_device.h     ← Device profile identity, capability merge, input/display defaults (S88)
├── playos_cloud.h      ← PlayOSUniverse leaderboards/achievements (S112)
├── playos_store.h      ← Trusted store client sources/cache/worker events (S24)
└── playos_logging.h    ← Structured log output + crash marker

src/
├── playos_system.c     ← /proc, /sys, env
├── playos_lifecycle.c  ← Lifecycle events over PLAYOS_LIFECYCLE_FD
├── playos_input.c      ← Dispatches to configured backend (strips reserved buttons)
├── playos_display.c    ← EDID display info + sysfs backlight; set_vsync stub
├── playos_storage.c    ← Per-game paths from PLAYOS_GAME_ID
├── playos_audio.c      ← ALSA mixer master volume/mute
├── playos_power.c      ← Battery/thermal sysfs + perf profile via IPC
├── playos_logging.c    ← Structured stderr logs + crash marker
└── backends/
    ├── backend_stub.c   / backend_stub.h   ← No-op backend (testing / host dev)
    ├── backend_evdev.c  / backend_evdev.h  ← Real evdev input backend for ROG Ally
    └── gamecontrollerdb.inc + gamepad_db.* ← Controller mapping database

tests/
├── test_power.c        ← power info + profile
├── test_device.c       ← device profile loader/capability/input fallback (S88)
├── test_gamepad_db.c   ← controller DB
├── test_desktop_shim.c ← desktop/stub profile
└── input/              ← input tests

CMakeLists.txt
```

## ABI Rules — Critical

- **SONAME is `libplayos.so.0`**. The minor version may increment; the SONAME must not change until a breaking ABI change is intentional and documented in a new ADR.
- **Never remove or rename a public symbol** from any header in `include/playos/`. Deprecate with `PLAYOS_DEPRECATED` macro instead.
- **Never change a function signature** (parameter types, return type, order) without a new ADR and major SONAME bump.
- **`PLAYOS_API_VERSION`** in `playos.h` must be incremented for any additive change to the public API.
- All public functions must be declared `PLAYOS_API` (the visibility macro defined in `playos.h`).

## Code Conventions

- **Standard**: C99. No C11 atomics or VLAs.
- **Naming**: `playos_` prefix for all public symbols. `playos__` (double underscore) for internal-only symbols.
- **Headers**: `extern "C"` guards in every public header for C++ compatibility.
- **Comments**: Doxygen-style (`/** ... */`) on every public function — `@brief`, `@param`, `@return`, `@note` as needed.
- **Errors**: functions return `playos_result_t`. Never return raw errno. Never abort() or exit().
- **No dynamic allocation in the hot path**: input polling and audio write must be allocation-free.

## Build Commands

```sh
# Stub backend (host dev / testing)
cmake -B build -DPLAYOS_BACKEND=stub
cmake --build build
ctest --test-dir build

# Evdev backend (real hardware)
cmake -B build -DPLAYOS_BACKEND=evdev
cmake --build build
```

Current version: **0.12.0** (Sprint 127 additive cloud save-slot APIs `playos_cloud_save_*`, minor 12; Sprint 124 additive `PlayOSControllerInfo`/haptics/hotplug APIs, minor 11; Sprint 125 additive `PlayOSGameQuality`/`playos_power_get_quality_recommendation()`, minor 10; Sprint 121 `playos_store_icon_path()`; Sprint 24 `playos_store.h` trusted store client; integer ABI version stays 1).

## What NOT to Do

- Do not add game logic or UI code here — this is a pure API boundary library.
- Do not link against wlroots, libdrm, or any compositor-side library from this repo.
- Do not read from `/run/playos/` directly in the stub backend — use the IPC helpers from `playos-runtime` when wiring the real backend. The evdev backend (`backend_evdev.c`) is an exception and reads `/dev/input/` directly (this is the canonical Linux input access path and does not depend on PlayOS-specific IPC).
- Do not introduce threading inside libplayos — the API is single-threaded from the game's perspective.
