add_executable(test_power test_power.c)
target_include_directories(test_power PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_power PRIVATE playos)
add_test(NAME test_power COMMAND test_power)

# gamepad_db is compiled directly (it is not linked into the stub build).
add_executable(test_gamepad_db
    test_gamepad_db.c
    ${CMAKE_SOURCE_DIR}/src/backends/gamepad_db.c
)
target_include_directories(test_gamepad_db PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/backends
)
add_test(NAME test_gamepad_db COMMAND test_gamepad_db)

# Sprint 15, T5: the host shim must let a game run off-device, its lifecycle calls
# must be safe no-ops, and its storage must point at the host. Only built for the
# stub backend - the device build has neither the shim nor the XDG root, and its
# storage assertions would be wrong by design.
if(PLAYOS_BACKEND STREQUAL "stub" AND UNIX AND NOT APPLE)
    add_executable(test_desktop_shim test_desktop_shim.c)
    target_include_directories(test_desktop_shim PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/backends)
    target_link_libraries(test_desktop_shim PRIVATE playos)
    add_test(NAME test_desktop_shim COMMAND test_desktop_shim)
endif()

# Sprint 21: profile-aware storage paths (stub backend exercises the XDG root)
if(PLAYOS_BACKEND STREQUAL "stub" AND UNIX AND NOT APPLE)
    add_executable(test_storage test_storage.c)
    target_link_libraries(test_storage PRIVATE playos)
    add_test(NAME test_storage COMMAND test_storage)

    add_executable(test_storage_profile test_storage_profile.c)
    target_link_libraries(test_storage_profile PRIVATE playos)
    add_test(NAME test_storage_profile COMMAND test_storage_profile)

    add_executable(test_storage_env test_storage_env.c)
    target_link_libraries(test_storage_env PRIVATE playos)
    add_test(NAME test_storage_env COMMAND test_storage_env)

    # Sprint 140: removable SD card path + mount-point detection.
    add_executable(test_storage_removable test_storage_removable.c)
    target_link_libraries(test_storage_removable PRIVATE playos)
    add_test(NAME test_storage_removable COMMAND test_storage_removable)
endif()

add_executable(test_account test_account.c)
target_link_libraries(test_account PRIVATE playos)
add_test(NAME test_account COMMAND test_account)

add_executable(test_device test_device.c)
target_include_directories(test_device PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_device PRIVATE playos)
add_test(NAME test_device COMMAND test_device)

# Sprint 112: cloud services local-first queue + transport (stub backend)
if(PLAYOS_BACKEND STREQUAL "stub" AND UNIX AND NOT APPLE)
    add_executable(test_cloud test_cloud.c)
    target_link_libraries(test_cloud PRIVATE playos)
    add_test(NAME test_cloud COMMAND test_cloud)

    add_executable(test_cloud_saves test_cloud_saves.c)
    target_link_libraries(test_cloud_saves PRIVATE playos)
    add_test(NAME test_cloud_saves COMMAND test_cloud_saves)
endif()

add_executable(test_store test_store.c)
target_link_libraries(test_store PRIVATE playos)
add_test(NAME test_store COMMAND test_store)

# Sprint 124: controller info/hotplug/haptics against the scriptable fake backend
if(PLAYOS_BACKEND STREQUAL "stub" AND UNIX AND NOT APPLE)
    add_executable(test_input test_input.c)
    target_include_directories(test_input PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_compile_definitions(test_input PRIVATE PLAYOS_INPUT_TEST_HOOKS)
    target_link_libraries(test_input PRIVATE playos)
    add_test(NAME test_input COMMAND test_input)
endif()
