cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudioInstalledTests LANGUAGES C)

find_package(OpenObjectAudio 0.2.0 EXACT CONFIG REQUIRED)
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)

enable_testing()

add_executable(ooa_installed_c_api_tests ../c_api_tests.c)
set_target_properties(ooa_installed_c_api_tests PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
target_link_libraries(ooa_installed_c_api_tests PRIVATE OOA::ooa)
if(UNIX)
    target_link_libraries(ooa_installed_c_api_tests PRIVATE m)
endif()

add_test(NAME ooa.installed_c_api
    COMMAND ooa_installed_c_api_tests "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_mono.ac3"
        "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_room.ec3"
)
# Rebuild the same host with each frozen ABI header and run it on the installed library.
foreach(minor IN ITEMS 1 3 4)
    set(target ooa_installed_c_api_abi_1_${minor}_tests)
    add_executable(${target} ../c_api_tests.c)
    set_target_properties(${target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_include_directories(${target} BEFORE PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../abi/1.${minor}")
    target_link_libraries(${target} PRIVATE OOA::ooa)
    if(UNIX)
        target_link_libraries(${target} PRIVATE m)
    endif()
    add_test(NAME ooa.installed_c_api_abi_1_${minor}
        COMMAND ${target} "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_mono.ac3" "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_room.ec3")
endforeach()

# A minimal player through ooa.h alone: index, programmes, playback, seek with
# pre-roll, target switch and drain; 77 when the SDK does not decode JOC.
add_executable(ooa_installed_player_host ../player_host.c)
set_target_properties(ooa_installed_player_host PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(ooa_installed_player_host PRIVATE OOA::ooa)
if(UNIX)
    target_link_libraries(ooa_installed_player_host PRIVATE m)
endif()
add_test(NAME ooa.installed_player
    COMMAND ooa_installed_player_host --seek-exact 1 --switch-exact 0 --repeat 48 "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_room.ec3")
set_tests_properties(ooa.installed_player PROPERTIES SKIP_RETURN_CODE 77)
# Frames that a host creates: ADM DirectSpeakers and fractional polar endpoints (ABI 1.5).
add_executable(ooa_installed_scene_c_api ../scene_c_api_tests.c)
set_target_properties(ooa_installed_scene_c_api PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(ooa_installed_scene_c_api PRIVATE OOA::ooa)
add_test(NAME ooa.installed_scene_c_api COMMAND ooa_installed_scene_c_api)
add_test(NAME ooa.installed_c_api_ffi
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_ffi.py" "$<TARGET_FILE:OOA::ooa>"
)

# The installed Python package with the installed library and, when present, CLI.
set(OOA_TEST_FIXTURE "" CACHE FILEPATH "Optional build-tree ooa_cli_fixture that generates multi-programme inputs")
# The capabilities the SDK must report: a list of ooa_capability_query feature
# names, or "none" for an SDK without backends. Empty skips the comparison.
set(OOA_EXPECTED_FEATURES "" CACHE STRING "Capabilities the installed libooa must report")
set(ooa_python_args --library "$<TARGET_FILE:OOA::ooa>" --python-dir "${OpenObjectAudio_PYTHON_DIR}")
if(OOA_TEST_FIXTURE)
    list(APPEND ooa_python_args --fixture "${OOA_TEST_FIXTURE}")
endif()
if(OOA_EXPECTED_FEATURES)
    string(REPLACE ";" "," ooa_expected_features "${OOA_EXPECTED_FEATURES}")
    list(APPEND ooa_python_args --expect-features "${ooa_expected_features}")
endif()
add_test(NAME ooa.installed_python
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/../python_wrapper_tests.py" ${ooa_python_args}
)

# Windows resolves DLLs through PATH. Every test uses the installed ooa.dll in
# place, wherever the SDK directory has been moved.
if(WIN32)
    if(CMAKE_VERSION VERSION_LESS 3.22)
        message(FATAL_ERROR "the Windows consumer tests need CMake 3.22 or newer")
    endif()
    set_tests_properties(ooa.installed_c_api ooa.installed_c_api_abi_1_1 ooa.installed_c_api_abi_1_3
        ooa.installed_c_api_abi_1_4 ooa.installed_scene_c_api
        ooa.installed_c_api_ffi ooa.installed_python ooa.installed_player PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<SHELL_PATH:$<TARGET_FILE_DIR:OOA::ooa>>")
endif()
