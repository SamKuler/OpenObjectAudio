cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudioInstalledTests LANGUAGES C CXX)
include("../sdk_version.cmake")

if(OOA_EXPECT_IO)
    find_package(OpenObjectAudio ${OOA_TEST_SDK_VERSION} EXACT CONFIG REQUIRED COMPONENTS io)
else()
    find_package(OpenObjectAudio ${OOA_TEST_SDK_VERSION} EXACT CONFIG REQUIRED OPTIONAL_COMPONENTS io)
    if(DEFINED OOA_EXPECT_IO AND TARGET OOA::ooa_io)
        message(FATAL_ERROR "Unexpected installed file component OOA::ooa_io")
    endif()
endif()
set(ooa_installed_cli "${OpenObjectAudio_BIN_DIR}/ooa${CMAKE_EXECUTABLE_SUFFIX}")
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)

enable_testing()

add_executable(ooa_installed_truehd_seek ../truehd_seek_host.cpp)
target_compile_features(ooa_installed_truehd_seek PRIVATE cxx_std_20)
set_target_properties(ooa_installed_truehd_seek PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(ooa_installed_truehd_seek PRIVATE OOA::ooa)
add_test(NAME ooa.installed_truehd_seek COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/../truehd_c_api.py" $<TARGET_FILE:ooa_installed_truehd_seek>)

add_executable(ooa_installed_truehd_feed ../truehd_feed_host.c)
set_target_properties(ooa_installed_truehd_feed PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(ooa_installed_truehd_feed PRIVATE OOA::ooa)
add_test(NAME ooa.installed_truehd_feed COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/../truehd_feed.py" $<TARGET_FILE:ooa_installed_truehd_feed>
    $<TARGET_FILE:OOA::ooa> "${OpenObjectAudio_PYTHON_DIR}")

add_executable(ooa_installed_truehd ../truehd_c_api_tests.c)
set_target_properties(ooa_installed_truehd PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(ooa_installed_truehd PRIVATE OOA::ooa)
if(UNIX)
    target_link_libraries(ooa_installed_truehd PRIVATE m)
endif()
add_executable(ooa_installed_truehd_example ../../examples/c_truehd.c)
target_compile_features(ooa_installed_truehd_example PRIVATE c_std_11)
target_link_libraries(ooa_installed_truehd_example PRIVATE OOA::ooa)
add_test(NAME ooa.installed_truehd COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/../truehd_c_api.py" $<TARGET_FILE:ooa_installed_truehd>
    --example $<TARGET_FILE:ooa_installed_truehd_example>)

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
foreach(minor RANGE 1 8)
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

# The same C11 client negotiates the end of ABI 1.5 from both sides.
# cross.py also runs these executables with the opposite SDK's library.
foreach(version IN ITEMS 1_5 current)
    set(target ooa_installed_abi_${version}_host)
    add_executable(${target} ../abi/1.5/host.c)
    set_target_properties(${target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    if(version STREQUAL "1_5")
        target_include_directories(${target} BEFORE PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../abi/1.5")
    else()
        target_compile_definitions(${target} PRIVATE OOA_CURRENT_HEADER)
    endif()
    target_link_libraries(${target} PRIVATE OOA::ooa ${CMAKE_DL_LIBS})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(${target} PRIVATE _GNU_SOURCE)
    endif()
    add_test(NAME ooa.installed_abi_${version}_host COMMAND ${target} current)
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${target}-$<CONFIG>.txt"
        CONTENT "$<TARGET_FILE:${target}>\n$<TARGET_FILE:OOA::ooa>\n")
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
if(UNIX)
    target_link_libraries(ooa_installed_scene_c_api PRIVATE m)
endif()
add_test(NAME ooa.installed_scene_c_api COMMAND ooa_installed_scene_c_api)
add_test(NAME ooa.installed_c_api_ffi
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_ffi.py" "$<TARGET_FILE:OOA::ooa>"
)

# The installed Python package with the installed library and, when present, CLI.
set(OOA_DTS_TEST_FIXTURE "" CACHE FILEPATH "Optional build-tree ooa_dts_host_fixture for channel and object streams")
set(OOA_TEST_FIXTURE "" CACHE FILEPATH "Optional build-tree ooa_cli_fixture that generates multi-programme inputs")
# The capabilities the SDK must report: a list of ooa_capability_query feature
# names, or "none" for an SDK without backends. Empty skips the comparison.
set(OOA_EXPECTED_FEATURES "" CACHE STRING "Capabilities the installed libooa must report")
set(OOA_AC4_AJOC_TABLES_DIR "" CACHE PATH "Local extract_ac4_ajoc.py output for the wet QMF reference")
option(OOA_EXPECT_STREAMS "Exercise installed ooa streams with AC-4 and MPEG-H inputs" OFF)
if(OOA_EXPECT_STREAMS)
    set(ooa_streams_command "${ooa_installed_cli}" streams)
endif()
set(ooa_python_args --library "$<TARGET_FILE:OOA::ooa>" --python-dir "${OpenObjectAudio_PYTHON_DIR}")
# Both CLI variants use bin/ooa. Only the file CLI provides inspect and segment reports.
if(EXISTS "${ooa_installed_cli}")
    execute_process(COMMAND "${ooa_installed_cli}" inspect --help
        RESULT_VARIABLE ooa_inspect_status OUTPUT_QUIET ERROR_QUIET)
    if(ooa_inspect_status STREQUAL "0")
        set(ooa_file_cli TRUE)
    elseif(ooa_inspect_status STREQUAL "2")
        list(APPEND ooa_python_args --stream-cli)
    else()
        message(FATAL_ERROR "Cannot query ${ooa_installed_cli} inspect --help: ${ooa_inspect_status}")
    endif()
elseif(OOA_EXPECT_STREAMS OR (TARGET OOA::ooa_io AND OOA_EXPECT_IO))
    message(FATAL_ERROR "The requested SDK tests require the installed CLI at ${ooa_installed_cli}")
endif()
if(TARGET OOA::ooa_io)
    add_executable(ooa_installed_io_host ../io_host.c)
    set_target_properties(ooa_installed_io_host PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_link_libraries(ooa_installed_io_host PRIVATE OOA::ooa OOA::ooa_io)
    if(OOA_EXPECTED_FEATURES)
        if("joc" IN_LIST OOA_EXPECTED_FEATURES AND "oamd_render" IN_LIST OOA_EXPECTED_FEATURES)
            set(ooa_io_render 1)
        else()
            set(ooa_io_render 0)
        endif()
    endif()
    add_test(NAME ooa.installed_io COMMAND ooa_installed_io_host
        "${CMAKE_CURRENT_SOURCE_DIR}/../c_api_room.ec3" ${ooa_io_render})
    if(ooa_file_cli AND (OOA_EXPECT_AC4_ASF OR (OOA_EXPECT_DTS_NATIVE AND OOA_DTS_TEST_FIXTURE)))
        add_executable(ooa_installed_io_render ../io_render_host.c)
        target_compile_features(ooa_installed_io_render PRIVATE c_std_11)
        set_target_properties(ooa_installed_io_render PROPERTIES C_EXTENSIONS OFF)
        target_link_libraries(ooa_installed_io_render PRIVATE OOA::ooa OOA::ooa_io)
        set(io_render_args)
        if(OOA_EXPECT_AC4_ASF)
            list(APPEND io_render_args --ac4)
        endif()
        if(OOA_EXPECT_DTS_NATIVE AND OOA_DTS_TEST_FIXTURE)
            list(APPEND io_render_args --fixture "${OOA_DTS_TEST_FIXTURE}")
            if(OOA_EXPECT_DTS_HRA AND "scene_render" IN_LIST OOA_EXPECTED_FEATURES)
                list(APPEND io_render_args --cli "${ooa_installed_cli}")
            endif()
        endif()
        add_test(NAME ooa.installed_io_render COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../io_render.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
            $<TARGET_FILE:ooa_installed_io_render> "${ooa_installed_cli}" ${io_render_args})
    endif()
    if(ooa_file_cli AND (NOT OOA_EXPECTED_FEATURES OR ooa_io_render))
        add_test(NAME ooa.installed_file_io COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../file_io.py" "$<TARGET_FILE:OOA::ooa>"
            "${OpenObjectAudio_PYTHON_DIR}" "${ooa_installed_cli}")
        add_test(NAME ooa.installed_truehd_file_io COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../truehd_file_io.py" "$<TARGET_FILE:OOA::ooa>"
            "${OpenObjectAudio_PYTHON_DIR}" "${ooa_installed_cli}")
    endif()
endif()
set(OOA_ADM_FIXTURE_DIR "" CACHE PATH "Files written by ooa_adm_c_api_fixture, for the Python ADM reader tests")
function(ooa_installed_pcm_host format enabled)
    add_executable(ooa_installed_${format} ../${format}_host.c)
    set_target_properties(ooa_installed_${format} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_link_libraries(ooa_installed_${format} PRIVATE OOA::ooa)
    if(UNIX)
        target_link_libraries(ooa_installed_${format} PRIVATE m)
    endif()
    add_test(NAME ooa.installed_${format} COMMAND ooa_installed_${format} "$<BOOL:${enabled}>")
    if(NOT enabled)
        set(python_args --disabled)
    elseif(format STREQUAL "ac4")
        if(OOA_EXPECT_AC4_AJOC)
            set(python_args --objects)
        endif()
        if("ac4_oamd_anchors" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_anchors COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_anchors.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}" ${python_args})
        endif()
        if("ac4_oamd_width" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_width COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_width.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}" ${python_args})
        endif()
        if("ac4_embedded" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_embedded COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_embedded.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
                ${ooa_streams_command})
        endif()
        if("ac4_grouped_channels" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_grouped_channels COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_grouped_channels.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
                ${ooa_streams_command})
        endif()
        if("ac4_playback" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_playback COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_playback.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}" ${python_args})
        endif()
        if("ac4_presentation" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_presentations COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_presentations.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
                ${ooa_streams_command})
            if(OOA_EXPECT_AC4_AJOC)
                add_test(NAME ooa.installed_ac4_presentation_hfr COMMAND "${Python3_EXECUTABLE}" -B
                    "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_presentation_hfr.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
                    ${ooa_streams_command})
            endif()
        endif()
        if("ac4_hfr" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_hfr COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_hfr.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
                ${ooa_streams_command})
            if(OOA_EXPECT_AC4_AJOC)
                if(OOA_AC4_AJOC_TABLES_DIR)
                    set(ajoc_args --ajoc-header "${OOA_AC4_AJOC_TABLES_DIR}/ooa_ac4_ajoc.hpp")
                endif()
                add_test(NAME ooa.installed_ac4_hfr_ajoc COMMAND "${Python3_EXECUTABLE}" -B
                    "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_hfr_ajoc.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
                    ${ooa_streams_command} ${ajoc_args})
            endif()
        endif()
        if("ac4_ajoc_group_timing" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_group_timing COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_group_timing.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
                ${ooa_streams_command})
        endif()
        if("ac4_oamd_divergence" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_divergence COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_divergence.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
        endif()
        if("ac4_oamd_zones" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_zones COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_zones.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
        endif()
        if("ac4_oamd_precision" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_precision COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_precision.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
                ${ooa_streams_command})
        endif()
        foreach(feature IN ITEMS ac4_direct_qmf ac4_direct_lfe ac4_direct_substreams)
            if(feature IN_LIST OOA_EXPECTED_FEATURES)
                add_test(NAME ooa.installed_${feature} COMMAND "${Python3_EXECUTABLE}" -B
                    "${CMAKE_CURRENT_SOURCE_DIR}/../${feature}.py" host "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
            endif()
        endforeach()
        if("ac4_ajoc_adaptive_core" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_adaptive_core COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_adaptive_core.py" host "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
        endif()
        if("ac4_ajoc_adaptive" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_adaptive COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_adaptive.py" host "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
        endif()
        add_test(NAME ooa.installed_ac4_ajoc COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_ajoc_host.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}" ${python_args})
    endif()
    add_test(NAME ooa.installed_${format}_python COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/../${format}_host.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}" ${python_args})
endfunction()
if(DEFINED OOA_EXPECT_MPEGH_FD)
    ooa_installed_pcm_host(mpegh "${OOA_EXPECT_MPEGH_FD}")
    if("mpegh_fd_mae_position" IN_LIST OOA_EXPECTED_FEATURES AND "mpegh_fd_mae_downmix" IN_LIST OOA_EXPECTED_FEATURES)
        add_test(NAME ooa.installed_mpegh_mae_position COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../mpegh_mae_position.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
    endif()
    if("mpegh_fd_mae" IN_LIST OOA_EXPECTED_FEATURES)
        add_test(NAME ooa.installed_mpegh_mae COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../mpegh_mae.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
    endif()
    if("mpegh_fd_prediction" IN_LIST OOA_EXPECTED_FEATURES)
        add_test(NAME ooa.installed_mpegh_prediction COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../mpegh_prediction.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
            ${ooa_streams_command})
    endif()
    if("mpegh_fd_hoa_vectors" IN_LIST OOA_EXPECTED_FEATURES)
        set(OOA_MPEGH_HOA_HUFFMAN "" CACHE FILEPATH "Local impeghd_hoa_rom.c for installed Huffman tests")
        set(OOA_MPEGH_HOA_CODEBOOK "" CACHE FILEPATH "Local impeghd_hoa_rom.c for installed vector codebook tests")
        set(OOA_MPEGH_HOA_NODES "" CACHE FILEPATH "Local Fliege 900.txt for installed vector codebook tests")
        set(vector_args ${ooa_streams_command})
        if("mpegh_fd_hoa_huffman" IN_LIST OOA_EXPECTED_FEATURES AND OOA_MPEGH_HOA_HUFFMAN)
            list(APPEND vector_args --huffman "${OOA_MPEGH_HOA_HUFFMAN}")
        endif()
        set(codebook_args ${vector_args})
        if("mpegh_fd_hoa_codebook" IN_LIST OOA_EXPECTED_FEATURES AND OOA_MPEGH_HOA_CODEBOOK)
            list(APPEND codebook_args --rom "${OOA_MPEGH_HOA_CODEBOOK}")
            if("mpegh_fd_hoa_directions" IN_LIST OOA_EXPECTED_FEATURES AND OOA_MPEGH_HOA_NODES)
                list(APPEND codebook_args --nodes "${OOA_MPEGH_HOA_NODES}")
            endif()
        endif()
        add_test(NAME ooa.installed_mpegh_codebook COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../mpegh_codebook.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
            ${codebook_args})
        add_test(NAME ooa.installed_mpegh_vectors COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../mpegh_vectors.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}"
            ${vector_args})
    endif()
    if("mpegh_fd_hoa" IN_LIST OOA_EXPECTED_FEATURES)
        add_test(NAME ooa.installed_mpegh_hoa COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../mpegh_hoa.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
    endif()
    if("mpegh_fd_element_lengths" IN_LIST OOA_EXPECTED_FEATURES)
        add_test(NAME ooa.installed_mpegh_lengths COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../mpegh_lengths.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
    endif()
    if("mpegh_fd_spread" IN_LIST OOA_EXPECTED_FEATURES)
        add_test(NAME ooa.installed_mpegh_spread COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../mpegh_spread.py" host "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
    endif()
    if("mpegh_fd_objects" IN_LIST OOA_EXPECTED_FEATURES AND "scene_render" IN_LIST OOA_EXPECTED_FEATURES)
        add_test(NAME ooa.installed_mpegh_oam_render COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../mpegh_oam_render.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
    endif()
endif()
if(DEFINED OOA_EXPECT_AC4_ASF)
    ooa_installed_pcm_host(ac4 "${OOA_EXPECT_AC4_ASF}")
    if(OOA_EXPECT_AC4_ASF)
        if("scene_render" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_ac4_scene COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_scene.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
        endif()
        add_test(NAME ooa.installed_ac4_objects COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_objects_host.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
        add_test(NAME ooa.installed_ac4_surround COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../ac4_surround_host.py" "$<TARGET_FILE:OOA::ooa>" "${OpenObjectAudio_PYTHON_DIR}")
    endif()
endif()
if(DEFINED OOA_EXPECT_DTS_LBR)
    include(../dts_express_host.cmake)
    ooa_express_host_test(ooa.installed_dts_express OOA::ooa "${OOA_EXPECT_DTS_LBR}")
endif()
if(DEFINED OOA_EXPECT_DTS_ACE)
    add_executable(ooa_installed_dts_ace ../dts_ace_host_tests.c)
    target_compile_features(ooa_installed_dts_ace PRIVATE c_std_11)
    set_target_properties(ooa_installed_dts_ace PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_installed_dts_ace PRIVATE OOA::ooa)
    if(OOA_EXPECT_DTS_ACE)
        add_test(NAME ooa.installed_dts_ace COMMAND ooa_installed_dts_ace --enabled)
    else()
        add_test(NAME ooa.installed_dts_ace COMMAND ooa_installed_dts_ace)
    endif()
endif()
if(OOA_DTS_TEST_FIXTURE)
    list(APPEND ooa_python_args --dts-fixture "${OOA_DTS_TEST_FIXTURE}")
    set(dts_dir "${CMAKE_CURRENT_BINARY_DIR}/dts-fixtures")
    add_test(NAME ooa.installed_dts_fixture COMMAND "${OOA_DTS_TEST_FIXTURE}" "${dts_dir}")
    set_tests_properties(ooa.installed_dts_fixture PROPERTIES FIXTURES_SETUP dts_inputs)
    if(DEFINED OOA_EXPECT_DTS_NATIVE)
        add_executable(ooa_installed_dts_native ../dts_native_host_tests.c)
        target_compile_features(ooa_installed_dts_native PRIVATE c_std_11)
        set_target_properties(ooa_installed_dts_native PROPERTIES C_EXTENSIONS OFF)
        target_link_libraries(ooa_installed_dts_native PRIVATE OOA::ooa)
        if(OOA_EXPECT_DTS_NATIVE)
            if(OOA_EXPECT_DTS_HRA)
                set(dts_vq_arg --hra)
            elseif(OOA_EXPECT_DTS_X96)
                set(dts_vq_arg --x96)
            elseif(OOA_EXPECT_DTS_VQ)
                set(dts_vq_arg --vq)
            endif()
            if(OOA_EXPECT_DTS_LBR)
                list(APPEND dts_vq_arg --express)
            endif()
            add_test(NAME ooa.installed_dts_native COMMAND ooa_installed_dts_native "${dts_dir}" ${dts_vq_arg})
            set_tests_properties(ooa.installed_dts_native PROPERTIES FIXTURES_REQUIRED dts_inputs)
        else()
            add_test(NAME ooa.installed_dts_native COMMAND ooa_installed_dts_native)
        endif()
    endif()
    add_executable(ooa_installed_dts ../dts_uhd_host_tests.c)
    set_target_properties(ooa_installed_dts PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_link_libraries(ooa_installed_dts PRIVATE OOA::ooa)
    if(UNIX)
        target_link_libraries(ooa_installed_dts PRIVATE m)
    endif()
    if("dts_uhd_objects" IN_LIST OOA_EXPECTED_FEATURES)
        add_executable(ooa_installed_dts_xll ../dts_standalone_xll_host_tests.c)
        set_target_properties(ooa_installed_dts_xll PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
        target_link_libraries(ooa_installed_dts_xll PRIVATE OOA::ooa)
        add_test(NAME ooa.installed_dts_xll COMMAND ooa_installed_dts_xll "${dts_dir}")
        set_tests_properties(ooa.installed_dts_xll PROPERTIES FIXTURES_REQUIRED dts_inputs)
        add_test(NAME ooa.installed_dts_objects COMMAND ooa_installed_dts "${dts_dir}")
        set_tests_properties(ooa.installed_dts_objects PROPERTIES FIXTURES_REQUIRED dts_inputs)
        if("scene_render" IN_LIST OOA_EXPECTED_FEATURES)
            add_executable(ooa_installed_dts_seek ../dts_uhd_seek_host.cpp)
            target_compile_features(ooa_installed_dts_seek PRIVATE cxx_std_20)
            set_target_properties(ooa_installed_dts_seek PROPERTIES CXX_EXTENSIONS OFF)
            target_link_libraries(ooa_installed_dts_seek PRIVATE OOA::ooa)
            add_test(NAME ooa.installed_dts_seek COMMAND ooa_installed_dts_seek "${dts_dir}")
            set_tests_properties(ooa.installed_dts_seek PROPERTIES FIXTURES_REQUIRED dts_inputs)
        endif()
    endif()
endif()
if(OOA_TEST_FIXTURE)
    list(APPEND ooa_python_args --fixture "${OOA_TEST_FIXTURE}")
endif()
if(OOA_ADM_FIXTURE_DIR)
    list(APPEND ooa_python_args --adm-fixtures "${OOA_ADM_FIXTURE_DIR}")
endif()
# The SDK builder states every optional native DTS decoder, enabled or not.
if(DEFINED OOA_EXPECT_DTS_NATIVE AND DEFINED OOA_EXPECT_DTS_ACE)
    set(ooa_dts_native "")
    if(OOA_EXPECT_DTS_NATIVE)
        list(APPEND ooa_dts_native core xch)
    endif()
    if(OOA_EXPECT_DTS_HRA)
        list(APPEND ooa_dts_native vq x96 hra)
    elseif(OOA_EXPECT_DTS_X96)
        list(APPEND ooa_dts_native vq x96)
    elseif(OOA_EXPECT_DTS_VQ)
        list(APPEND ooa_dts_native vq)
    endif()
    if(OOA_EXPECT_DTS_LBR)
        list(APPEND ooa_dts_native express)
    endif()
    if(OOA_EXPECT_DTS_ACE)
        list(APPEND ooa_dts_native ace)
    endif()
    if(NOT ooa_dts_native)
        set(ooa_dts_native none)
    endif()
    string(REPLACE ";" "," ooa_dts_native "${ooa_dts_native}")
    list(APPEND ooa_python_args --expect-dts-native "${ooa_dts_native}")
endif()
if(OOA_EXPECTED_FEATURES)
    add_executable(ooa_installed_adm_serial ../adm_serial_host_tests.c)
    add_executable(ooa_installed_adm_transports ../adm_transports_host.c)
    add_executable(ooa_installed_adm_multi ../adm_multi_host.c)
    set_target_properties(ooa_installed_adm_serial ooa_installed_adm_transports ooa_installed_adm_multi PROPERTIES
        C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_link_libraries(ooa_installed_adm_serial PRIVATE OOA::ooa)
    target_link_libraries(ooa_installed_adm_transports PRIVATE OOA::ooa)
    target_link_libraries(ooa_installed_adm_multi PRIVATE OOA::ooa)
    if("adm_read" IN_LIST OOA_EXPECTED_FEATURES)
        add_test(NAME ooa.installed_adm_serial COMMAND ooa_installed_adm_serial)
        add_test(NAME ooa.installed_multi_fixture COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../fixtures/adm_sxml.py" --multi "${PROJECT_BINARY_DIR}/adm-multi.wav")
        set_tests_properties(ooa.installed_multi_fixture PROPERTIES FIXTURES_SETUP installed_multi)
        add_test(NAME ooa.installed_adm_transports COMMAND ooa_installed_adm_transports "${PROJECT_BINARY_DIR}/adm-multi.wav")
        set_tests_properties(ooa.installed_adm_transports PROPERTIES FIXTURES_REQUIRED installed_multi)
        set(sxml_args --library "$<TARGET_FILE:OOA::ooa>" --python-dir "${OpenObjectAudio_PYTHON_DIR}")
        add_test(NAME ooa.installed_adm_hoa COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../adm_hoa.py" ${sxml_args})
        add_test(NAME ooa.installed_adm_matrix COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../adm_matrix.py" ${sxml_args})
        add_test(NAME ooa.installed_adm_matrix_chain COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../adm_matrix_chain.py" ${sxml_args})
        add_test(NAME ooa.installed_adm_matrix_dynamic COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../adm_matrix_dynamic.py" ${sxml_args})
        add_test(NAME ooa.installed_adm_matrix_controls COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../adm_matrix_controls.py" ${sxml_args})
        add_test(NAME ooa.installed_adm_matrix_fir COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../adm_matrix_fir.py" ${sxml_args})
        if("scene_render" IN_LIST OOA_EXPECTED_FEATURES)
            add_test(NAME ooa.installed_adm_allocentric COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../adm_allocentric.py" ${sxml_args})
            add_test(NAME ooa.installed_adm_cartesian_direct COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/../adm_cartesian_direct.py" ${sxml_args})
        endif()
        if(OOA_EXPECT_ADM_GZIP)
            list(APPEND sxml_args --gzip)
        endif()
        add_test(NAME ooa.installed_adm_sxml COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../adm_sxml_file.py" ${sxml_args})
        add_test(NAME ooa.installed_adm_multi_python COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../adm_multi.py" ${sxml_args})
        set(multi_dir "${PROJECT_BINARY_DIR}/adm-multi-inputs")
        add_test(NAME ooa.installed_adm_multi_inputs COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/../fixtures/adm_multi.py" "${multi_dir}")
        set_tests_properties(ooa.installed_adm_multi_inputs PROPERTIES FIXTURES_SETUP installed_adm_multi_inputs)
        add_test(NAME ooa.installed_adm_multi COMMAND ooa_installed_adm_multi "${multi_dir}")
        set_tests_properties(ooa.installed_adm_multi PROPERTIES FIXTURES_REQUIRED installed_adm_multi_inputs)
    else()
        add_test(NAME ooa.installed_adm_serial COMMAND ooa_installed_adm_serial --disabled)
        add_test(NAME ooa.installed_adm_transports COMMAND ooa_installed_adm_transports --disabled)
        add_test(NAME ooa.installed_adm_multi COMMAND ooa_installed_adm_multi --disabled)
    endif()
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
    get_property(ooa_installed_tests DIRECTORY PROPERTY TESTS)
    set_tests_properties(${ooa_installed_tests} PROPERTIES
        ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<SHELL_PATH:$<TARGET_FILE_DIR:OOA::ooa>>")
endif()
