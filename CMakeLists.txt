cmake_minimum_required(VERSION 3.18)
project(playos-platform-api
    VERSION 0.12.0
    DESCRIPTION "PlayOS public libplayos C ABI and engine adapters"
    LANGUAGES C CXX
)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 11)

# Backend selection (overridden by Buildroot toolchain file)
set(PLAYOS_BACKEND "auto" CACHE STRING "Backend: auto, evdev, stub")

option(PLAYOS_BUILD_TESTS "Build unit tests" ON)

# ── Public headers ──────────────────────────────────────────────────────────
add_library(playos SHARED
    src/playos_system.c
    src/playos_lifecycle.c
    src/playos_input.c
    src/playos_display.c
    src/playos_storage.c
    src/playos_audio.c
    src/playos_power.c
    src/playos_logging.c
    src/playos_device.c
    src/playos_store.c
    src/playos_store_json.c
)

target_include_directories(playos
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

# Canonical IPC framing (playos-init/ipc) — reused, never duplicated.
set(PLAYOS_IPC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../playos-init/ipc"
    CACHE PATH "Path to canonical playos-init IPC framing sources")
target_sources(playos PRIVATE
    src/playos_account.c
    src/playos_cloud.c
    src/playos_cloud_saves.c
    ${PLAYOS_IPC_DIR}/ipc_framing.c
)
target_include_directories(playos PRIVATE ${PLAYOS_IPC_DIR})

set_target_properties(playos PROPERTIES
    SOVERSION 0
    VERSION   0.12.0
    OUTPUT_NAME playos
)

# Backend sources
if(PLAYOS_BACKEND STREQUAL "stub" OR PLAYOS_BACKEND STREQUAL "auto")
    target_sources(playos PRIVATE src/backends/backend_stub.c)
    target_compile_definitions(playos PRIVATE PLAYOS_BACKEND_STUB)

    # The host shim delegates to the evdev backend when a real gamepad is readable
    # (Sprint 15, T5: same code as the device, not a copy), so those sources build
    # with it wherever evdev exists.
    if(UNIX AND NOT APPLE)
        target_sources(playos PRIVATE
            src/backends/backend_evdev.c
            src/backends/gamepad_db.c)
    endif()
endif()

if(PLAYOS_BACKEND STREQUAL "evdev")
    target_sources(playos PRIVATE
        src/backends/backend_evdev.c
        src/backends/gamepad_db.c
    )
    target_compile_definitions(playos PRIVATE PLAYOS_BACKEND_EVDEV)
endif()

# ── ALSA (playos_audio.c master volume/mute mixer) ─────────────────────────
find_library(ALSA_LIBRARY asound REQUIRED)
find_path(ALSA_INCLUDE_DIR alsa/asoundlib.h REQUIRED)
target_include_directories(playos PRIVATE ${ALSA_INCLUDE_DIR})
target_link_libraries(playos PRIVATE ${ALSA_LIBRARY})

# ── libcurl (Sprint 112 cloud services transport) ──────────────────────────
find_package(CURL REQUIRED)
target_link_libraries(playos PRIVATE CURL::libcurl)

# Host test-only seam: allow the stored API tests to run as a non-root user
# (never enabled for device/evdev or test-less builds).
if(PLAYOS_BUILD_TESTS AND PLAYOS_BACKEND STREQUAL "stub" AND UNIX AND NOT APPLE)
    target_compile_definitions(playos PRIVATE PLAYOS_STORE_TEST_HOOKS PLAYOS_INPUT_TEST_HOOKS)
endif()

# ── Install rules ───────────────────────────────────────────────────────────
include(GNUInstallDirs)

install(TARGETS playos
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/playos
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# ── Tests ────────────────────────────────────────────────────────────────────
if(PLAYOS_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
