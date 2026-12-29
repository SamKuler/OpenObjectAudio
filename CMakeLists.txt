cmake_minimum_required(VERSION 3.20)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" ooa_version)
project(OpenObjectAudio VERSION ${ooa_version} LANGUAGES C CXX)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

option(OOA_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(OOA_BUILD_IO "Build the file I/O C API with the native AC-3 / E-AC-3 decoder" ON)
option(OOA_EXPERIMENTAL_TRUEHD_FIR_STATE "Interpret explicit TrueHD FIR history using the IIR syntax" OFF)
option(OOA_BUILD_FUZZERS "Link the parser fuzz targets with libFuzzer (Clang)" OFF)
option(OOA_EAC3_NATIVE "Decode AC-3 and E-AC-3 with the native KISS FFT backend" OFF)
set(OOA_EAC3_AHT_TABLES_DIR "" CACHE PATH "Optional VQ tables from tools/extract_eac3_aht.py")
set(OOA_KISSFFT_PREFIX "" CACHE PATH "Prefix built by tools/build_kissfft.py")
option(OOA_BUILD_JOC_SIGNAL "Build JOC signal reconstruction when KISS FFT is available" ON)
set(OOA_LIBEAR_PREFIX "" CACHE PATH "Prefix built by tools/build_libear.py")
set(OOA_DTS_CORE_TABLES_DIR "" CACHE PATH "Directory produced by tools/extract_dts_tables.py")
set(OOA_DTS_ACE_TABLES_DIR "" CACHE PATH "Directory produced by tools/extract_dts_ace.py")
set(OOA_AC4_ASF_TABLES_DIR "" CACHE PATH "Directory produced by tools/extract_ac4_asf.py")
set(OOA_AC4_AJOC_TABLES_DIR "" CACHE PATH "Directory produced by tools/extract_ac4_ajoc.py")
set(OOA_AC4_AJOC_PDF "" CACHE FILEPATH "TS 103 190-1 PDF for independent decorrelator table verification")
set(OOA_AC4_ASF_ARCHIVE "" CACHE FILEPATH "Local TS 103 190-1 archive for independent ASF codebook tests")
set(OOA_ETSI_TABLES_DIR "" CACHE PATH "Directory produced by tools/extract_etsi_tables.py")
set(OOA_ETSI_ISF_TABLES_DIR "" CACHE PATH "Directory produced by tools/extract_etsi_isf_tables.py")
set(OOA_ETSI_ISF_ARCHIVE "" CACHE FILEPATH "Local TS 103 190-2 archive for independent ISF table tests")
set(OOA_CLI_BOOST_PREFIX "" CACHE PATH "Prefix built by tools/build_cli_boost.py; enables the file CLI")

set(OOA_OAR_PREFIX "" CACHE PATH "Private liboar prefix built by third_party/oar")
set(OOA_IAMF_PREFIX "" CACHE PATH "Private libiamf prefix built by third_party/iamf")
set(OOA_OPUS_REFERENCE_PREFIX "" CACHE PATH
    "Test-only Opus and AAC reference codecs built with --opus-reference")

set(OOA_ADM_PREFIX "" CACHE PATH "Private ADM/Expat prefix built by third_party/adm")
set(OOA_BW64_PREFIX "" CACHE PATH "Private libbw64 prefix built by third_party/bw64")
set(OOA_ZLIB_PREFIX "" CACHE PATH "Private zlib prefix built by third_party/zlib for compressed BW64 XML and SOFA")
set(OOA_MYSOFA_PREFIX "" CACHE PATH "Private libmysofa prefix built by third_party/mysofa, for SOFA HRTF files")
set(OOA_TEST_SOFA "" CACHE FILEPATH "SADIE II D2 48 or 96 kHz SOFA file for the external HRTF acceptance tests")

include(third_party/OOAReleasePaths.cmake)
ooa_release_paths(${OOA_EAC3_AHT_TABLES_DIR} ${OOA_KISSFFT_PREFIX} ${OOA_LIBEAR_PREFIX}
    ${OOA_DTS_CORE_TABLES_DIR} ${OOA_DTS_ACE_TABLES_DIR} ${OOA_AC4_ASF_TABLES_DIR} ${OOA_AC4_AJOC_TABLES_DIR}
    ${OOA_ETSI_TABLES_DIR} ${OOA_ETSI_ISF_TABLES_DIR} ${OOA_CLI_BOOST_PREFIX}
    ${OOA_OAR_PREFIX} ${OOA_IAMF_PREFIX} ${OOA_ADM_PREFIX} ${OOA_BW64_PREFIX} ${OOA_ZLIB_PREFIX} ${OOA_MYSOFA_PREFIX})
if(APPLE)
    # Mach-O debug maps record the linker's absolute object and archive paths.
    add_link_options("$<$<CONFIG:Release>:LINKER:-S>")
endif()

if(OOA_ENABLE_SANITIZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(AppleClang|Clang|GNU)$")
        message(FATAL_ERROR "OOA_ENABLE_SANITIZERS requires Clang or GCC")
    endif()
    # Standalone tools and callers of the shared ABI do not inherit the
    # private core's usage requirements. Instrument the whole build directory.
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

add_library(ooa STATIC
    src/bit_reader.cpp
    src/mix_resampler.cpp
    src/eac3_access_unit.cpp
    src/eac3_stream_framer.cpp
    src/emdf.cpp
    src/joc_decoder.cpp
    src/joc_reconstruction.cpp
    src/oamd.cpp
    src/oamd_coordinates.cpp
    src/oamd_layout.cpp
    src/scene.cpp
    src/scene_frame.cpp
    src/speaker_layout.cpp
    src/truehd_decoder.cpp
    src/truehd_probe.cpp
    src/truehd_segments.cpp
)
target_compile_features(ooa PUBLIC cxx_std_20)
# The public shared library owns the name ooa (ooa.dll and its ooa.lib import
# library on Windows), so the internal static core uses its own file name.
set_target_properties(ooa PROPERTIES CXX_EXTENSIONS OFF OUTPUT_NAME ooa_core)
target_include_directories(ooa PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
)

if(OOA_EXPERIMENTAL_TRUEHD_FIR_STATE)
    target_compile_definitions(ooa PRIVATE OOA_EXPERIMENTAL_TRUEHD_FIR_STATE)
endif()

# Build-tree tools, independent of the optional file playback backends.
# Compile each command once. Build-tree drivers keep existing tools and
# test fixtures usable while the installed executable dispatches in process.
function(ooa_command name source)
    add_library(${name}_command STATIC ${source})
    target_compile_features(${name}_command PRIVATE cxx_std_20)
    set_target_properties(${name}_command PROPERTIES CXX_EXTENSIONS OFF)
    add_executable(${name} src/cli/standalone.cpp)
    target_compile_definitions(${name} PRIVATE OOA_COMMAND=${name}_main)
    target_link_libraries(${name} PRIVATE ${name}_command)
endfunction()
foreach(tool IN ITEMS truehd_probe truehd_decode)
    ooa_command(ooa_${tool} tools/${tool}.cpp)
endforeach()
# Host-fed DASH segments need no file backend.
add_executable(ooa_truehd_segments tools/truehd_segments.cpp)
target_link_libraries(ooa_truehd_segments PRIVATE ooa)
set_target_properties(ooa_truehd_segments PROPERTIES CXX_EXTENSIONS OFF)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    find_package(Threads REQUIRED)

    add_executable(ooa_access_unit_tests tests/access_unit_tests.cpp)
    target_link_libraries(ooa_access_unit_tests PRIVATE ooa)
    set_target_properties(ooa_access_unit_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.access_unit COMMAND ooa_access_unit_tests)

    add_executable(ooa_stream_framer_tests tests/stream_framer_tests.cpp)
    target_link_libraries(ooa_stream_framer_tests PRIVATE ooa)
    set_target_properties(ooa_stream_framer_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.stream_framer COMMAND ooa_stream_framer_tests)

    foreach(suite IN ITEMS truehd_stream truehd_residual truehd_decoder)
        add_executable(ooa_${suite}_tests tests/${suite}_tests.cpp)
        target_link_libraries(ooa_${suite}_tests PRIVATE ooa)
        set_target_properties(ooa_${suite}_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.${suite} COMMAND ooa_${suite}_tests)
    endforeach()
    add_test(NAME ooa.truehd_probe
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_probe.py"
                $<TARGET_FILE:ooa_truehd_probe>)
    add_test(NAME ooa.truehd_matrix
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_matrix.py"
                $<TARGET_FILE:ooa_truehd_decode>)
    add_test(NAME ooa.truehd_dither
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_dither.py"
                $<TARGET_FILE:ooa_truehd_decode>)
    add_test(NAME ooa.truehd_eight
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_eight.py"
                $<TARGET_FILE:ooa_truehd_decode>)
    add_test(NAME ooa.truehd_fourth
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_fourth.py"
                $<TARGET_FILE:ooa_truehd_decode> $<TARGET_FILE:ooa_truehd_probe>)
    add_test(NAME ooa.truehd_segments
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_segments.py"
                $<TARGET_FILE:ooa_truehd_segments> $<TARGET_FILE:ooa_truehd_decode>)

    add_executable(ooa_emdf_tests tests/emdf_tests.cpp)
    target_link_libraries(ooa_emdf_tests PRIVATE ooa)
    set_target_properties(ooa_emdf_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.emdf COMMAND ooa_emdf_tests)

    add_executable(ooa_scene_geometry_tests tests/scene_geometry_tests.cpp)
    target_link_libraries(ooa_scene_geometry_tests PRIVATE ooa)
    set_target_properties(ooa_scene_geometry_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.scene_geometry COMMAND ooa_scene_geometry_tests)

    add_executable(ooa_scene_frame_tests tests/scene_frame_tests.cpp)
    target_link_libraries(ooa_scene_frame_tests PRIVATE ooa Threads::Threads)
    set_target_properties(ooa_scene_frame_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.scene_frame COMMAND ooa_scene_frame_tests)

    add_executable(ooa_joc_reconstruction_tests tests/joc_reconstruction_tests.cpp)
    target_link_libraries(ooa_joc_reconstruction_tests PRIVATE ooa)
    set_target_properties(ooa_joc_reconstruction_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.joc_reconstruction COMMAND ooa_joc_reconstruction_tests)

    add_executable(ooa_joc_decoder_tests tests/joc_decoder_tests.cpp)
    target_link_libraries(ooa_joc_decoder_tests PRIVATE ooa)
    set_target_properties(ooa_joc_decoder_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.joc_decoder_synthetic COMMAND ooa_joc_decoder_tests)

    add_executable(ooa_oamd_tests tests/oamd_tests.cpp)
    target_link_libraries(ooa_oamd_tests PRIVATE ooa)
    set_target_properties(ooa_oamd_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.oamd COMMAND ooa_oamd_tests)

    add_executable(ooa_oamd_coordinates_tests tests/oamd_coordinates_tests.cpp)
    target_link_libraries(ooa_oamd_coordinates_tests PRIVATE ooa)
    set_target_properties(ooa_oamd_coordinates_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.oamd_coordinates COMMAND ooa_oamd_coordinates_tests)

    add_test(NAME ooa.corpus_manifest
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/corpus_manifest_tests.py"
    )
    add_test(NAME ooa.verify_audio
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_audio_tests.py"
    )
    add_test(NAME ooa.build_sdk
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/build_sdk_tests.py"
    )
    add_test(NAME ooa.dts_native_check
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/dts_native_check_tests.py"
    )
    add_test(NAME ooa.dts_ace_trace_diff
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/dts_ace_trace_diff_tests.py"
    )
endif()

if(OOA_ETSI_TABLES_DIR)
    set(ooa_etsi_pin_file "${PROJECT_SOURCE_DIR}/third_party/etsi/pinned.json")
    set(ooa_etsi_receipt "${OOA_ETSI_TABLES_DIR}/provenance.json")
    set(ooa_etsi_header "${OOA_ETSI_TABLES_DIR}/ooa_etsi_tables.hpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${ooa_etsi_pin_file}" "${ooa_etsi_receipt}" "${ooa_etsi_header}")
    file(READ "${ooa_etsi_pin_file}" ooa_etsi_pin)
    file(READ "${ooa_etsi_receipt}" ooa_etsi_provenance)
    foreach(ooa_etsi_key IN ITEMS archive_sha256 member_sha256)
        string(JSON ooa_expected GET "${ooa_etsi_pin}" "${ooa_etsi_key}")
        string(JSON ooa_generated GET "${ooa_etsi_provenance}" "${ooa_etsi_key}")
        if(NOT ooa_expected STREQUAL ooa_generated)
            message(FATAL_ERROR "ETSI table provenance differs from pinned ${ooa_etsi_key}")
        endif()
    endforeach()
    # Reproducible ASCII/LF header from the pinned TS 103 420 V1.2.1 attachment.
    set(ooa_etsi_header_sha256 "865f82763ba96caa1a94f420f21b8f5f9908c7420e12eaca500d72b769da981d")
    file(SHA256 "${ooa_etsi_header}" ooa_header_digest)
    string(JSON ooa_recorded_digest ERROR_VARIABLE ooa_receipt_error
        GET "${ooa_etsi_provenance}" output_sha256 ooa_etsi_tables.hpp)
    if(ooa_receipt_error OR NOT ooa_header_digest STREQUAL ooa_recorded_digest
            OR NOT ooa_header_digest STREQUAL ooa_etsi_header_sha256)
        message(FATAL_ERROR "ETSI ooa_etsi_tables.hpp SHA-256 differs from the pinned output or its provenance. Regenerate the tables with tools/extract_etsi_tables.py")
    endif()
    if(BUILD_TESTING)
        file(REAL_PATH "${ooa_etsi_header}" ooa_etsi_header)
        add_executable(ooa_joc_decoder_conformance_tests tests/joc_decoder_tests.cpp)
        target_link_libraries(ooa_joc_decoder_conformance_tests PRIVATE ooa)
        target_compile_definitions(ooa_joc_decoder_conformance_tests PRIVATE
            OOA_TEST_ETSI_HEADER="${ooa_etsi_header}")
        set_target_properties(ooa_joc_decoder_conformance_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.joc_decoder_official_tables COMMAND ooa_joc_decoder_conformance_tests)
    endif()
endif()

if(OOA_ETSI_ISF_TABLES_DIR)
    set(ooa_isf_pin_file "${PROJECT_SOURCE_DIR}/third_party/etsi/isf-pinned.json")
    set(ooa_isf_receipt "${OOA_ETSI_ISF_TABLES_DIR}/provenance.json")
    set(ooa_isf_header "${OOA_ETSI_ISF_TABLES_DIR}/ooa_etsi_isf_tables.hpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${ooa_isf_pin_file}" "${ooa_isf_receipt}" "${ooa_isf_header}")
    file(READ "${ooa_isf_pin_file}" ooa_isf_pin)
    file(READ "${ooa_isf_receipt}" ooa_isf_provenance)
    foreach(ooa_isf_key IN ITEMS archive_sha256 member_sha256)
        string(JSON ooa_expected GET "${ooa_isf_pin}" "${ooa_isf_key}")
        string(JSON ooa_generated GET "${ooa_isf_provenance}" "${ooa_isf_key}")
        if(NOT ooa_expected STREQUAL ooa_generated)
            message(FATAL_ERROR "ISF table provenance differs from pinned ${ooa_isf_key}")
        endif()
    endforeach()
    set(ooa_isf_header_sha256 "ec3c429c291490b5d2a9990dd78638629533de08a10638b6caf289e0e093392a")
    file(SHA256 "${ooa_isf_header}" ooa_isf_digest)
    string(JSON ooa_isf_recorded ERROR_VARIABLE ooa_isf_receipt_error
        GET "${ooa_isf_provenance}" generated_header_sha256)
    if(ooa_isf_receipt_error OR NOT ooa_isf_digest STREQUAL ooa_isf_recorded
            OR NOT ooa_isf_digest STREQUAL ooa_isf_header_sha256)
        message(FATAL_ERROR "ISF header SHA-256 differs from the pinned output or its provenance")
    endif()
    file(REAL_PATH "${ooa_isf_header}" ooa_isf_header)
    if(BUILD_TESTING AND OOA_ETSI_ISF_ARCHIVE)
        set(ooa_isf_test_args --cxx "${CMAKE_CXX_COMPILER}")
        if(OOA_LIBEAR_PREFIX)
            list(APPEND ooa_isf_test_args --libear-prefix "${OOA_LIBEAR_PREFIX}")
            if(OOA_ENABLE_SANITIZERS)
                list(APPEND ooa_isf_test_args --sanitizers)
            endif()
        endif()
        add_test(NAME ooa.isf_tables
            COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/isf_tables_tests.py"
                "${OOA_ETSI_ISF_ARCHIVE}" "${OOA_ETSI_ISF_TABLES_DIR}"
                ${ooa_isf_test_args})
    endif()
endif()

if(OOA_KISSFFT_PREFIX)
    include(cmake/OOAKissfft.cmake)
endif()
if(OOA_KISSFFT_PREFIX AND (OOA_BUILD_JOC_SIGNAL OR OOA_AC4_AJOC_TABLES_DIR))
    add_library(ooa_qmf STATIC src/qmf.cpp)
    target_link_libraries(ooa_qmf PUBLIC ooa PRIVATE kissfft::kissfft-double)
    set_target_properties(ooa_qmf PROPERTIES CXX_EXTENSIONS OFF)
endif()
if(TARGET ooa_qmf AND OOA_BUILD_JOC_SIGNAL)
    add_library(ooa_joc_signal STATIC src/joc_signal_decoder.cpp)
    target_link_libraries(ooa_joc_signal PUBLIC ooa PRIVATE ooa_qmf)
    set_target_properties(ooa_joc_signal PROPERTIES CXX_EXTENSIONS OFF)
    add_library(ooa_joc_scene_binding STATIC src/joc_scene_binding.cpp)
    target_link_libraries(ooa_joc_scene_binding PUBLIC ooa_joc_signal)
    set_target_properties(ooa_joc_scene_binding PROPERTIES CXX_EXTENSIONS OFF)
    if(BUILD_TESTING)
        if(OOA_ETSI_TABLES_DIR)
            add_executable(ooa_qmf_tests tests/qmf_tests.cpp)
            target_link_libraries(ooa_qmf_tests PRIVATE ooa_qmf)
            target_compile_definitions(ooa_qmf_tests PRIVATE
                OOA_TEST_ETSI_HEADER="${ooa_etsi_header}")
            set_target_properties(ooa_qmf_tests PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.qmf_official_window COMMAND ooa_qmf_tests)

            add_executable(ooa_joc_signal_tests tests/joc_signal_decoder_tests.cpp)
            target_link_libraries(ooa_joc_signal_tests PRIVATE ooa_joc_signal)
            target_compile_definitions(ooa_joc_signal_tests PRIVATE
                OOA_TEST_ETSI_HEADER="${ooa_etsi_header}")
            set_target_properties(ooa_joc_signal_tests PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.joc_signal COMMAND ooa_joc_signal_tests)

            add_executable(ooa_joc_scene_binding_tests tests/joc_scene_binding_tests.cpp)
            target_link_libraries(ooa_joc_scene_binding_tests PRIVATE ooa_joc_scene_binding)
            target_compile_definitions(ooa_joc_scene_binding_tests PRIVATE
                OOA_TEST_ETSI_HEADER="${ooa_etsi_header}")
            set_target_properties(ooa_joc_scene_binding_tests PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.joc_scene_binding COMMAND ooa_joc_scene_binding_tests)
        else()
            message(STATUS "QMF window validation requires OOA_ETSI_TABLES_DIR")
        endif()
    endif()
endif()

if(OOA_LIBEAR_PREFIX)
    include(cmake/OOALibear.cmake)
    set(ooa_renderer_sources src/renderers/ear_renderer.cpp src/renderers/mix_levels.cpp)
    add_library(ooa_renderer STATIC ${ooa_renderer_sources})
    # The ADM C++ SDK recompiles the same renderer with export annotations.
    add_library(ooa_psr_options INTERFACE)
    target_link_libraries(ooa_renderer PUBLIC ooa PRIVATE ooa_libear ooa_psr_options)
    # Apple uses Dispatch. Other platforms start a small helper pool on
    # the first wide motion batch. OFF keeps all integration on the caller.
    option(OOA_PSR_DISPATCH "Batch wide PSR motion across threads on the renderer worker" ON)
    if(OOA_PSR_DISPATCH)
        target_compile_definitions(ooa_psr_options INTERFACE OOA_PSR_DISPATCH)
        if(NOT APPLE)
            find_package(Threads REQUIRED)
            target_link_libraries(ooa_psr_options INTERFACE Threads::Threads)
        endif()
    endif()
    # OOA-defined approximation for wide PSR motion, off by default. A
    # positive grid step in degrees interpolates direction power between
    # grid corners. The output then differs from per-sample integration.
    set(OOA_PSR_MOTION_GRID "0" CACHE STRING "Interpolate PSR direction power on this azimuth/elevation grid (degrees, 0 = exact)")
    if(NOT OOA_PSR_MOTION_GRID MATCHES "^[0-9]+([.][0-9]+)?$")
        message(FATAL_ERROR "OOA_PSR_MOTION_GRID must be a non-negative number of degrees")
    endif()
    # Pass a decimal literal even when the user spells 8 degrees as 08.
    string(REGEX REPLACE "^0+([0-9])" "\\1" OOA_PSR_MOTION_GRID "${OOA_PSR_MOTION_GRID}")
    if(OOA_PSR_MOTION_GRID GREATER 0)
        if(OOA_PSR_MOTION_GRID GREATER 15)
            message(FATAL_ERROR "OOA_PSR_MOTION_GRID must not exceed 15 degrees")
        endif()
        target_compile_definitions(ooa_psr_options INTERFACE OOA_PSR_MOTION_GRID=${OOA_PSR_MOTION_GRID})
        message(STATUS "PSR motion interpolates direction power on a ${OOA_PSR_MOTION_GRID} degree grid (not bit-exact)")
    endif()
    if(MSVC)
        option(OOA_PSR_MSVC_FORCEINLINE "Force-inline PSR ray integration with MSVC (compare output first)" OFF)
        if(OOA_PSR_MSVC_FORCEINLINE)
            target_compile_definitions(ooa_psr_options INTERFACE OOA_PSR_MSVC_FORCEINLINE)
        endif()
    endif()
    # Keep the pinned Boost headers ahead of inherited host include paths.
    target_include_directories(ooa_renderer BEFORE PRIVATE "${OOA_LIBEAR_PREFIX}/include")
    set_target_properties(ooa_renderer PROPERTIES
        CXX_EXTENSIONS OFF
        NO_SYSTEM_FROM_IMPORTED ON
    )
    if(BUILD_TESTING)
        add_executable(ooa_renderer_tests tests/renderer_tests.cpp)
        target_link_libraries(ooa_renderer_tests PRIVATE ooa_renderer)
        set_target_properties(ooa_renderer_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.renderer COMMAND ooa_renderer_tests)
        foreach(suite IN ITEMS hoa_nfc allocentric allocentric_direct psr_51 psr_extent mix_levels)
            add_executable(ooa_${suite}_tests tests/${suite}_tests.cpp)
            target_link_libraries(ooa_${suite}_tests PRIVATE ooa_renderer)
            set_target_properties(ooa_${suite}_tests PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.${suite} COMMAND ooa_${suite}_tests)
        endforeach()
        # Exercise the optional grid even in exact builds. Seven degrees
        # leaves partial cells at both poles and the rear seam.
        add_executable(ooa_psr_grid_tests tests/psr_grid_tests.cpp)
        target_link_libraries(ooa_psr_grid_tests PRIVATE ooa)
        target_compile_definitions(ooa_psr_grid_tests PRIVATE OOA_PSR_MOTION_GRID=7)
        set_target_properties(ooa_psr_grid_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.psr_grid COMMAND ooa_psr_grid_tests)
        if(OOA_PSR_DISPATCH)
            add_executable(ooa_psr_workers_tests tests/psr_workers_tests.cpp)
            target_link_libraries(ooa_psr_workers_tests PRIVATE ooa Threads::Threads)
            set_target_properties(ooa_psr_workers_tests PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.psr_workers COMMAND ooa_psr_workers_tests)
        endif()
    endif()

    # Native slot gains and interpolation are independent of the carrier.
    add_library(ooa_oamd_dsp STATIC
        src/renderers/oamd_mix.cpp
        src/renderers/oamd_gains.cpp
        src/renderers/oamd_polar.cpp
        src/renderers/oamd_isf.cpp
        src/renderers/oamd_isf_controls.cpp
    )
    target_link_libraries(ooa_oamd_dsp PUBLIC ooa PRIVATE ooa_libear)
    target_include_directories(ooa_oamd_dsp BEFORE PRIVATE "${OOA_LIBEAR_PREFIX}/include")
    set_target_properties(ooa_oamd_dsp PROPERTIES CXX_EXTENSIONS OFF NO_SYSTEM_FROM_IMPORTED ON)

    add_library(ooa_truehd_renderer STATIC src/renderers/truehd_renderer.cpp)
    target_link_libraries(ooa_truehd_renderer PUBLIC ooa PRIVATE ooa_oamd_dsp)
    ooa_command(ooa_truehd_render tools/truehd_render.cpp)
    target_link_libraries(ooa_truehd_render_command PRIVATE ooa_truehd_renderer)
    set_target_properties(ooa_truehd_renderer ooa_truehd_render PROPERTIES CXX_EXTENSIONS OFF)
    if(OOA_ETSI_ISF_TABLES_DIR)
        target_compile_definitions(ooa_truehd_render_command PRIVATE OOA_ISF_HEADER="${ooa_isf_header}")
    endif()
    if(BUILD_TESTING)
        add_executable(ooa_truehd_renderer_tests tests/truehd_renderer_tests.cpp)
        target_link_libraries(ooa_truehd_renderer_tests PRIVATE ooa_truehd_renderer)
        set_target_properties(ooa_truehd_renderer_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.truehd_render_worker
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_render.py"
                    --worker $<TARGET_FILE:ooa_truehd_renderer_tests>)
        foreach(suite IN ITEMS truehd_render truehd_render_clock)
            add_test(NAME ooa.${suite}
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/${suite}.py"
                        $<TARGET_FILE:ooa_truehd_render>)
        endforeach()
        if(OOA_ETSI_ISF_TABLES_DIR)
            add_test(NAME ooa.truehd_render_isf
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_render_isf.py"
                        $<TARGET_FILE:ooa_truehd_render> "${ooa_isf_header}")
        endif()
    endif()

    if(TARGET ooa_joc_scene_binding)
        add_library(ooa_oamd_renderer STATIC src/renderers/oamd_renderer.cpp)
        target_link_libraries(ooa_oamd_renderer PUBLIC ooa_joc_scene_binding PRIVATE ooa_oamd_dsp)
        set_target_properties(ooa_oamd_renderer PROPERTIES CXX_EXTENSIONS OFF)
        if(BUILD_TESTING AND OOA_ETSI_TABLES_DIR)
            add_executable(ooa_oamd_polar_tests tests/oamd_polar_tests.cpp)
            target_link_libraries(ooa_oamd_polar_tests PRIVATE ooa_oamd_renderer ooa_truehd_renderer)
            target_compile_definitions(ooa_oamd_polar_tests PRIVATE
                OOA_TEST_ETSI_HEADER="${ooa_etsi_header}")
            set_target_properties(ooa_oamd_polar_tests PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.oamd_polar
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_render.py"
                        --worker $<TARGET_FILE:ooa_oamd_polar_tests>)
            add_executable(ooa_oamd_renderer_tests tests/oamd_renderer_tests.cpp)
            target_link_libraries(ooa_oamd_renderer_tests PRIVATE ooa_oamd_renderer)
            target_compile_definitions(ooa_oamd_renderer_tests PRIVATE
                OOA_TEST_ETSI_HEADER="${ooa_etsi_header}")
            if(OOA_ETSI_ISF_TABLES_DIR)
                target_compile_definitions(ooa_oamd_renderer_tests PRIVATE
                    OOA_TEST_ISF_HEADER="${ooa_isf_header}")
                add_executable(ooa_oamd_isf_controls_tests tests/oamd_isf_controls_tests.cpp)
                target_link_libraries(ooa_oamd_isf_controls_tests PRIVATE ooa_oamd_renderer)
                target_compile_definitions(ooa_oamd_isf_controls_tests PRIVATE
                    OOA_TEST_ETSI_HEADER="${ooa_etsi_header}" OOA_TEST_ISF_HEADER="${ooa_isf_header}")
                set_target_properties(ooa_oamd_isf_controls_tests PROPERTIES CXX_EXTENSIONS OFF)
                add_test(NAME ooa.oamd_isf_controls COMMAND ooa_oamd_isf_controls_tests)

                add_executable(ooa_oamd_isf_916_tests tests/oamd_isf_916_tests.cpp)
                target_link_libraries(ooa_oamd_isf_916_tests PRIVATE ooa_oamd_renderer)
                target_compile_definitions(ooa_oamd_isf_916_tests PRIVATE
                    OOA_TEST_ISF_HEADER="${ooa_isf_header}")
                set_target_properties(ooa_oamd_isf_916_tests PROPERTIES CXX_EXTENSIONS OFF)
                add_test(NAME ooa.oamd_isf_916 COMMAND ooa_oamd_isf_916_tests)
            endif()
            set_target_properties(ooa_oamd_renderer_tests PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.oamd_renderer COMMAND ooa_oamd_renderer_tests)
            # Prepared plans against process(), and the callback measurement
            # (its timing is informational; an allocation in a callback fails).
            foreach(name oamd_realtime_tests oamd_realtime_measure)
                add_executable(ooa_${name} tests/${name}.cpp)
                target_link_libraries(ooa_${name} PRIVATE ooa_oamd_renderer Threads::Threads)
                target_compile_definitions(ooa_${name} PRIVATE OOA_TEST_ETSI_HEADER="${ooa_etsi_header}")
                set_target_properties(ooa_${name} PROPERTIES CXX_EXTENSIONS OFF)
            endforeach()
            add_test(NAME ooa.oamd_realtime COMMAND ooa_oamd_realtime_tests)
            add_test(NAME ooa.oamd_realtime_measure COMMAND ooa_oamd_realtime_measure --seconds 1)
        endif()
    endif()
endif()

include(GNUInstallDirs)
if(BUILD_TESTING)
    add_executable(ooa_audio_math_tests tests/audio_math_tests.cpp)
    target_compile_features(ooa_audio_math_tests PRIVATE cxx_std_20)
    add_test(NAME ooa.audio_math COMMAND ooa_audio_math_tests)
    add_executable(ooa_sample_time_tests tests/sample_time_tests.cpp)
    target_compile_features(ooa_sample_time_tests PRIVATE cxx_std_20)
    add_test(NAME ooa.sample_time COMMAND ooa_sample_time_tests)
endif()

if(OOA_EAC3_NATIVE AND NOT TARGET kissfft::kissfft-double)
    message(FATAL_ERROR "OOA_EAC3_NATIVE requires OOA_KISSFFT_PREFIX")
endif()
option(OOA_BUILD_STREAMS "Build elementary stream probes and the independent transport module" ON)
if(OOA_BUILD_STREAMS OR OOA_EAC3_NATIVE)
    target_sources(ooa PRIVATE src/backends/eac3_header.cpp)
endif()
if(OOA_BUILD_STREAMS OR OOA_EAC3_NATIVE OR BUILD_TESTING)
    add_library(ooa_wave STATIC src/cli/wave.cpp src/cli/wave_input.cpp)
    target_link_libraries(ooa_wave PUBLIC ooa)
    set_target_properties(ooa_wave PROPERTIES CXX_EXTENSIONS OFF)
    if(BUILD_TESTING)
        add_executable(ooa_wave_writer_tests tests/wave_writer_tests.cpp)
        target_link_libraries(ooa_wave_writer_tests PRIVATE ooa_wave)
        add_test(NAME ooa.wave_writer COMMAND ooa_wave_writer_tests)
        add_executable(ooa_wave_input_tests tests/wave_input_tests.cpp)
        target_link_libraries(ooa_wave_input_tests PRIVATE ooa_wave)
        add_test(NAME ooa.wave_input COMMAND ooa_wave_input_tests
            "${PROJECT_SOURCE_DIR}/tests/c_api_mono.ac3" "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
    endif()
endif()

add_library(ooa_native_container STATIC src/container/reader.cpp src/container/iso_audio.cpp
    src/container/iso_fragments.cpp src/container/matroska_audio.cpp)
target_link_libraries(ooa_native_container PUBLIC ooa)
set_target_properties(ooa_native_container PROPERTIES CXX_EXTENSIONS OFF)
if(BUILD_TESTING)
    foreach(test IN ITEMS iso_audio_tests iso_fragments matroska_audio_tests)
        add_executable(ooa_${test} tests/${test}.cpp)
        target_link_libraries(ooa_${test} PRIVATE ooa_native_container)
        add_test(NAME ooa.${test} COMMAND ooa_${test})
    endforeach()
endif()

if(OOA_EAC3_NATIVE AND (OOA_BUILD_IO OR OOA_CLI_BOOST_PREFIX))
    add_library(ooa_container_io STATIC src/cli/media.cpp)
    target_link_libraries(ooa_container_io PUBLIC ooa_wave ooa_native_container)
    set_target_properties(ooa_container_io PROPERTIES CXX_EXTENSIONS OFF)
endif()

add_library(ooa_timed_audio STATIC src/cli/timed_audio.cpp)
target_link_libraries(ooa_timed_audio PUBLIC ooa PRIVATE ooa_native_container)
set_target_properties(ooa_timed_audio PROPERTIES CXX_EXTENSIONS OFF)
if(TARGET ooa_truehd_render)
    target_link_libraries(ooa_truehd_render_command PRIVATE ooa_timed_audio)
endif()

if(OOA_EAC3_NATIVE)
    add_library(ooa_eac3_backend STATIC
        src/backends/eac3_decoder.cpp
        src/backends/eac3_allocation.cpp
        src/backends/eac3_regions.cpp
        src/backends/joc_payload_selection.cpp)
    target_link_libraries(ooa_eac3_backend PUBLIC ooa)
    include(cmake/OOANativeEac3.cmake)
    target_include_directories(ooa_eac3_backend PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/backends>"
    )
    set_target_properties(ooa_eac3_backend PROPERTIES CXX_EXTENSIONS OFF)
    if(BUILD_TESTING)
        add_executable(ooa_eac3_regions_tests tests/eac3_regions_tests.cpp)
        target_link_libraries(ooa_eac3_regions_tests PRIVATE ooa_eac3_backend)
        set_target_properties(ooa_eac3_regions_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.eac3_regions COMMAND ooa_eac3_regions_tests)

        add_executable(ooa_eac3_dependent_tests tests/eac3_dependent_tests.cpp)
        target_link_libraries(ooa_eac3_dependent_tests PRIVATE ooa_eac3_backend)
        target_compile_definitions(ooa_eac3_dependent_tests PRIVATE
            OOA_TEST_COUPLED_CORE="${PROJECT_SOURCE_DIR}/tests/fixtures/ffmpeg/coupled_core.ac3")
        set_target_properties(ooa_eac3_dependent_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.eac3_dependent COMMAND ooa_eac3_dependent_tests)

        add_executable(ooa_eac3_decoder_tests tests/eac3_decoder_tests.cpp)
        target_link_libraries(ooa_eac3_decoder_tests PRIVATE ooa_eac3_backend)
        set_target_properties(ooa_eac3_decoder_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.eac3_decoder COMMAND ooa_eac3_decoder_tests)

        add_executable(ooa_joc_payload_selection_tests tests/joc_payload_selection_tests.cpp)
        target_link_libraries(ooa_joc_payload_selection_tests PRIVATE ooa_eac3_backend)
        set_target_properties(ooa_joc_payload_selection_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.joc_payload_selection COMMAND ooa_joc_payload_selection_tests)

        if(OOA_LIBEAR_PREFIX)
            add_executable(ooa_decoder_renderer_tests tests/decoder_renderer_tests.cpp)
            target_link_libraries(ooa_decoder_renderer_tests PRIVATE ooa_eac3_backend ooa_renderer)
            set_target_properties(ooa_decoder_renderer_tests PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.decoder_renderer COMMAND ooa_decoder_renderer_tests)
        endif()
    endif()
endif()

# IAMF OBU framing: the IAMF adapter reads with it, and the CLI recognises
# IAMF files with it also when the adapter is not built.
if(OOA_CLI_BOOST_PREFIX OR OOA_IAMF_PREFIX)
    add_library(ooa_iamf_obu STATIC src/iamf/obu.cpp)
    target_link_libraries(ooa_iamf_obu PUBLIC ooa)
    set_target_properties(ooa_iamf_obu PROPERTIES CXX_EXTENSIONS OFF)
endif()

if(OOA_IAMF_PREFIX)
    if(NOT OOA_OAR_PREFIX)
        message(FATAL_ERROR "OOA_IAMF_PREFIX requires the liboar prefix it was built against (OOA_OAR_PREFIX)")
    endif()
    include(cmake/OOAIamf.cmake)
    include(cmake/OOAIamfSdk.cmake)
endif()
if(OOA_MYSOFA_PREFIX AND NOT TARGET ooa_sofa_hrtf)
    message(FATAL_ERROR "OOA_MYSOFA_PREFIX requires OOA_IAMF_PREFIX, OOA_OAR_PREFIX and OOA_LIBEAR_PREFIX")
endif()
if(BUILD_TESTING AND OOA_TEST_SOFA AND NOT OOA_MYSOFA_PREFIX)
    message(FATAL_ERROR "OOA_TEST_SOFA requires OOA_MYSOFA_PREFIX")
endif()
if(TARGET ooa_scene_binaural AND TARGET ooa_truehd_render)
    target_link_libraries(ooa_truehd_render_command PRIVATE ooa_scene_binaural)
    target_compile_definitions(ooa_truehd_render_command PRIVATE OOA_HAVE_SCENE_BINAURAL)
    if(BUILD_TESTING)
        set(ooa_truehd_ear_test --binaural)
        add_test(NAME ooa.truehd_render_binaural
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_render_binaural.py"
                    $<TARGET_FILE:ooa_truehd_render> --library $<TARGET_FILE:ooa_shared>)
    endif()
endif()

if(OOA_ADM_PREFIX)
    include(cmake/OOAAdm.cmake)
endif()
if(OOA_BW64_PREFIX)
    include(cmake/OOABw64.cmake)
endif()
if(TARGET ooa_adm_document)
    include(cmake/OOAAdmReader.cmake)
endif()
if(TARGET ooa_adm_reader AND TARGET ooa_libear)
    include(cmake/OOAAdmSdk.cmake)
endif()

foreach(tool IN ITEMS truehd_probe truehd_decode)
    target_link_libraries(ooa_${tool}_command PRIVATE ooa_timed_audio)
endforeach()
if(BUILD_TESTING)
    add_executable(ooa_timed_audio_inputs tests/timed_audio_inputs.cpp)
    target_link_libraries(ooa_timed_audio_inputs PRIVATE ooa_timed_audio)
    set_target_properties(ooa_timed_audio_inputs PROPERTIES CXX_EXTENSIONS OFF)
endif()
if(BUILD_TESTING AND TARGET ooa_truehd_render)
    add_test(NAME ooa.truehd_fragmented
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_fragmented.py"
                $<TARGET_FILE:ooa_truehd_render> $<TARGET_FILE:ooa_truehd_decode>)
    add_test(NAME ooa.truehd_containers
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/truehd_containers.py"
                $<TARGET_FILE:ooa_truehd_render> $<TARGET_FILE:ooa_truehd_decode> $<TARGET_FILE:ooa_truehd_probe>
                $<TARGET_FILE:ooa_timed_audio_inputs> ${ooa_truehd_ear_test})
endif()
function(ooa_tool_rpath target)
    if(UNIX)
        set(ooa_cli_rpath "${CMAKE_INSTALL_FULL_LIBDIR}")
        if(NOT IS_ABSOLUTE "${CMAKE_INSTALL_BINDIR}" AND NOT IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
            file(RELATIVE_PATH ooa_cli_libdir "/${CMAKE_INSTALL_BINDIR}" "/${CMAKE_INSTALL_LIBDIR}")
            if(APPLE)
                set(ooa_cli_rpath "@loader_path/${ooa_cli_libdir}")
            else()
                set(ooa_cli_rpath "$ORIGIN/${ooa_cli_libdir}")
            endif()
        endif()
        set_property(TARGET ${target} PROPERTY INSTALL_RPATH "${ooa_cli_rpath}")
    endif()
endfunction()

if(OOA_BUILD_STREAMS)
    include(cmake/OOAStreams.cmake)
endif()
include(cmake/MpegHHoa.cmake)
ooa_mpegh_hoa_table(ooa_mpegh_fd OOA_MPEGH_HOA_NODES nodes pinned DIRECTIONS)
ooa_mpegh_hoa_table(ooa_mpegh_fd OOA_MPEGH_HOA_HUFFMAN huffman huffman HUFFMAN)
ooa_mpegh_hoa_table(ooa_mpegh_fd OOA_MPEGH_HOA_CODEBOOK codebook codebook CODEBOOK)
include(cmake/MpegHFdp.cmake)
include(cmake/OOAHost.cmake)
install(FILES VERSION DESTINATION "${CMAKE_INSTALL_DATADIR}/OpenObjectAudio")
include(cmake/OOACommands.cmake)
include(cmake/OOAPkgConfig.cmake)
include(cmake/OOAFuzz.cmake)
