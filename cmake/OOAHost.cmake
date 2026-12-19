# Composite worker and public C boundary share the same decoding/rendering modules.
if(TARGET ooa_eac3_backend AND TARGET ooa_joc_scene_binding)
    add_library(ooa_decoder_session STATIC src/decoder_session.cpp)
    target_link_libraries(ooa_decoder_session PUBLIC ooa_eac3_backend ooa_joc_scene_binding)
    set_target_properties(ooa_decoder_session PROPERTIES CXX_EXTENSIONS OFF)
    if(BUILD_TESTING AND OOA_ETSI_TABLES_DIR)
        add_executable(ooa_decoder_session_tests tests/decoder_session_tests.cpp)
        target_link_libraries(ooa_decoder_session_tests PRIVATE ooa_decoder_session)
        target_compile_definitions(ooa_decoder_session_tests PRIVATE OOA_TEST_ETSI_HEADER="${ooa_etsi_header}"
            OOA_TEST_PROGRAMME_SCENE_PATH="${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
        add_test(NAME ooa.decoder_session COMMAND ooa_decoder_session_tests)
    endif()
endif()

add_library(ooa_api_objects OBJECT
    src/api/api.cpp src/api/dts.cpp src/api/truehd.cpp src/api/decoder.cpp src/api/frame.cpp src/api/native.cpp src/api/probe.cpp src/api/render.cpp src/api/iamf.cpp src/api/iamf_host.cpp src/api/adm.cpp)
target_link_libraries(ooa_api_objects PRIVATE ooa)
if(TARGET ooa_dts_ace)
    target_sources(ooa_api_objects PRIVATE src/api/dts_ace.cpp)
endif()
target_compile_definitions(ooa_api_objects PRIVATE OOA_BUILD_SHARED OOA_VERSION_STRING="${PROJECT_VERSION}")
set_target_properties(ooa_api_objects PROPERTIES CXX_EXTENSIONS OFF)
set(ooa_host_modules ooa)
foreach(ooa_module_macro IN ITEMS
        "ooa_dts_decoder|OOA_HAVE_DTS"
        "ooa_dts_mix|OOA_HAVE_DTS_CORE"
        "ooa_dts_lbr|OOA_HAVE_DTS_LBR"
        "ooa_dts_ace|OOA_HAVE_DTS_ACE"
        "ooa_dts_uhd_scene|OOA_HAVE_DTS_STREAMS"
        "ooa_decoder_session|OOA_HAVE_DECODER"
        "ooa_joc_scene_binding|OOA_HAVE_BINDING"
        "ooa_renderer|OOA_HAVE_RENDERER"
        "ooa_oamd_renderer|OOA_HAVE_OAMD_RENDERER"
        "ooa_truehd_renderer|OOA_HAVE_TRUEHD_RENDERER"
        "ooa_iamf_adapter|OOA_HAVE_IAMF"
        "ooa_adm_reader|OOA_HAVE_ADM"
        "ooa_scene_binaural|OOA_HAVE_SCENE_BINAURAL")
    string(REPLACE "|" ";" ooa_pair "${ooa_module_macro}")
    list(GET ooa_pair 0 ooa_module)
    list(GET ooa_pair 1 ooa_macro)
    if(TARGET ${ooa_module})
        target_link_libraries(ooa_api_objects PRIVATE ${ooa_module})
        target_compile_definitions(ooa_api_objects PRIVATE ${ooa_macro})
        list(APPEND ooa_host_modules ${ooa_module})
    endif()
endforeach()
if(TARGET ooa_scene_binaural)
    list(REMOVE_ITEM ooa_host_modules ooa_renderer)
elseif(TARGET ooa_oar_renderer)
    list(APPEND ooa_host_modules ooa_oar_renderer)
endif()
# Keep only leaf modules on the final link line; their dependencies carry the core.
if(TARGET ooa_decoder_session OR TARGET ooa_oamd_renderer)
    list(REMOVE_ITEM ooa_host_modules ooa_joc_scene_binding)
endif()
list(LENGTH ooa_host_modules ooa_host_module_count)
if(ooa_host_module_count GREATER 1)
    list(REMOVE_ITEM ooa_host_modules ooa)
endif()
if(OOA_ETSI_TABLES_DIR)
    target_compile_definitions(ooa_api_objects PRIVATE OOA_ETSI_HEADER="${ooa_etsi_header}")
endif()
if(OOA_ETSI_ISF_TABLES_DIR)
    target_compile_definitions(ooa_api_objects PRIVATE OOA_ISF_HEADER="${ooa_isf_header}")
endif()

add_library(ooa_c STATIC $<TARGET_OBJECTS:ooa_api_objects>)
target_link_libraries(ooa_c PRIVATE ${ooa_host_modules})
target_include_directories(ooa_c PUBLIC "${PROJECT_SOURCE_DIR}/include")

add_library(ooa_shared SHARED $<TARGET_OBJECTS:ooa_api_objects>)
target_link_libraries(ooa_shared PRIVATE ${ooa_host_modules})
target_include_directories(ooa_shared PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
set_target_properties(ooa_shared PROPERTIES OUTPUT_NAME ooa EXPORT_NAME ooa
    VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR})
if(APPLE)
    target_link_options(ooa_shared PRIVATE "LINKER:-exported_symbols_list,${PROJECT_SOURCE_DIR}/cmake/ooa.exports")
    set_property(TARGET ooa_shared APPEND PROPERTY LINK_DEPENDS "${PROJECT_SOURCE_DIR}/cmake/ooa.exports")
elseif(UNIX)
    target_link_options(ooa_shared PRIVATE "LINKER:--version-script=${PROJECT_SOURCE_DIR}/cmake/ooa.map")
    set_property(TARGET ooa_shared APPEND PROPERTY LINK_DEPENDS "${PROJECT_SOURCE_DIR}/cmake/ooa.map")
endif()

add_executable(ooa_truehd_seek tools/truehd_seek.cpp)
target_compile_features(ooa_truehd_seek PRIVATE cxx_std_20)
set_target_properties(ooa_truehd_seek PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(ooa_truehd_seek PRIVATE ooa_shared)
if(TARGET ooa_timed_audio)
    target_link_libraries(ooa_truehd_seek PRIVATE ooa_timed_audio)
endif()

if(BUILD_TESTING)
    add_executable(ooa_truehd_seek_host tests/truehd_seek_host.cpp)
    target_compile_features(ooa_truehd_seek_host PRIVATE cxx_std_20)
    set_target_properties(ooa_truehd_seek_host PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(ooa_truehd_seek_host PRIVATE ooa_shared)
    add_test(NAME ooa.truehd_seek_host COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/truehd_c_api.py" $<TARGET_FILE:ooa_truehd_seek_host>)
    add_executable(ooa_truehd_c_api_tests tests/truehd_c_api_tests.c)
    target_compile_features(ooa_truehd_c_api_tests PRIVATE c_std_11)
    set_target_properties(ooa_truehd_c_api_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_truehd_c_api_tests PRIVATE ooa_shared)
    if(UNIX)
        target_link_libraries(ooa_truehd_c_api_tests PRIVATE m)
    endif()
    if(TARGET ooa_truehd_render)
        set(ooa_truehd_reference $<TARGET_FILE:ooa_truehd_render>)
    endif()
    add_test(NAME ooa.truehd_seek COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/truehd_seek.py" $<TARGET_FILE:ooa_truehd_seek> ${ooa_truehd_reference})
    if(TARGET ooa_timed_audio AND TARGET ooa_truehd_render)
        add_test(NAME ooa.truehd_seek_container COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/truehd_seek_container.py" $<TARGET_FILE:ooa_truehd_seek> ${ooa_truehd_reference} ${ooa_truehd_ear_test})
    endif()
    if(TARGET ooa_scene_binaural AND TARGET ooa_truehd_render)
        add_test(NAME ooa.truehd_seek_binaural COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/truehd_seek_binaural.py" $<TARGET_FILE:ooa_truehd_seek> ${ooa_truehd_reference})
    endif()
    add_test(NAME ooa.truehd_c_api COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/truehd_c_api.py" $<TARGET_FILE:ooa_truehd_c_api_tests> ${ooa_truehd_reference})
    add_executable(ooa_c_api_tests tests/c_api_tests.c)
    target_compile_features(ooa_c_api_tests PRIVATE c_std_11)
    set_target_properties(ooa_c_api_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_c_api_tests PRIVATE ooa_shared)
    if(UNIX)
        target_link_libraries(ooa_c_api_tests PRIVATE m)
    endif()
    add_test(NAME ooa.c_api COMMAND ooa_c_api_tests "${PROJECT_SOURCE_DIR}/tests/c_api_mono.ac3"
        "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
    # Compile old hosts with the exact shipped headers and run them against the current binary.
    foreach(minor RANGE 1 8)
        set(target ooa_c_api_abi_1_${minor}_tests)
        add_executable(${target} tests/c_api_tests.c)
        target_compile_features(${target} PRIVATE c_std_11)
        set_target_properties(${target} PROPERTIES C_EXTENSIONS OFF)
        target_include_directories(${target} BEFORE PRIVATE "${PROJECT_SOURCE_DIR}/tests/abi/1.${minor}")
        target_link_libraries(${target} PRIVATE ooa_shared)
        if(UNIX)
            target_link_libraries(${target} PRIVATE m)
        endif()
        add_test(NAME ooa.c_api_abi_1_${minor} COMMAND ${target} "${PROJECT_SOURCE_DIR}/tests/c_api_mono.ac3"
            "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
    endforeach()
    add_executable(ooa_dts_abi_compat tests/dts_abi_compat.c)
    target_include_directories(ooa_dts_abi_compat BEFORE PRIVATE "${PROJECT_SOURCE_DIR}/tests/abi/1.7")
    target_compile_features(ooa_dts_abi_compat PRIVATE c_std_11)
    set_target_properties(ooa_dts_abi_compat PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_dts_abi_compat PRIVATE ooa_shared)
    add_test(NAME ooa.dts_abi_compat COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/truehd_c_api.py" $<TARGET_FILE:ooa_dts_abi_compat>)

    add_executable(ooa_dts_host_fixture tests/dts_host_fixture.cpp)
    add_executable(ooa_dts_ace_host_tests tests/dts_ace_host_tests.c)
    target_compile_features(ooa_dts_ace_host_tests PRIVATE c_std_11)
    set_target_properties(ooa_dts_ace_host_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_dts_ace_host_tests PRIVATE ooa_shared)
    if(TARGET ooa_dts_ace)
        add_test(NAME ooa.dts_ace_host COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_ace_host.py" $<TARGET_FILE:ooa_dts_ace_host_tests> $<TARGET_FILE:ooa_streams>)
    else()
        add_test(NAME ooa.dts_ace_host COMMAND ooa_dts_ace_host_tests)
    endif()
    include(tests/dts_express_host.cmake)
    if(TARGET ooa_dts_lbr)
        ooa_express_host_test(ooa.dts_express_host ooa_shared ON)
        set(ooa_express_fixture "${CMAKE_CURRENT_BINARY_DIR}/dts_express_frame.hpp")
        add_custom_command(OUTPUT "${ooa_express_fixture}"
            COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/dts_express.py"
                --write-header "${ooa_express_fixture}"
            DEPENDS "${PROJECT_SOURCE_DIR}/tests/dts_express.py"
                    "${PROJECT_SOURCE_DIR}/tests/fixtures/dts_lbr_residual.py" VERBATIM)
        target_sources(ooa_dts_host_fixture PRIVATE "${ooa_express_fixture}")
        target_include_directories(ooa_dts_host_fixture PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
        target_compile_definitions(ooa_dts_host_fixture PRIVATE OOA_HAVE_DTS_LBR)
        list(APPEND ooa_dts_vq_test_args --express)
    else()
        ooa_express_host_test(ooa.dts_express_host ooa_shared OFF)
    endif()
    target_compile_features(ooa_dts_host_fixture PRIVATE cxx_std_20)
    set_target_properties(ooa_dts_host_fixture PROPERTIES CXX_EXTENSIONS OFF)
    add_executable(ooa_dts_host_tests tests/dts_host_tests.c)
    target_compile_features(ooa_dts_host_tests PRIVATE c_std_11)
    set_target_properties(ooa_dts_host_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_dts_host_tests PRIVATE ooa_shared)
    if(UNIX)
        target_link_libraries(ooa_dts_host_tests PRIVATE m)
    endif()
    set(dts_fixture_dir "${PROJECT_BINARY_DIR}/dts-fixtures")
    add_test(NAME ooa.dts_fixture COMMAND ooa_dts_host_fixture "${dts_fixture_dir}")
    set_tests_properties(ooa.dts_fixture PROPERTIES FIXTURES_SETUP dts_fixture)
    add_executable(ooa_dts_standalone_xll_host_tests tests/dts_standalone_xll_host_tests.c)
    target_compile_features(ooa_dts_standalone_xll_host_tests PRIVATE c_std_11)
    set_target_properties(ooa_dts_standalone_xll_host_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_dts_standalone_xll_host_tests PRIVATE ooa_shared)
    if(TARGET ooa_dts_uhd_scene)
        add_test(NAME ooa.dts_standalone_xll_host COMMAND ooa_dts_standalone_xll_host_tests "${dts_fixture_dir}")
        set_tests_properties(ooa.dts_standalone_xll_host PROPERTIES FIXTURES_REQUIRED dts_fixture)
    else()
        add_test(NAME ooa.dts_standalone_xll_host COMMAND ooa_dts_standalone_xll_host_tests)
    endif()
    if(ooa_dts_hra_enabled AND TARGET ooa_renderer)
        add_executable(ooa_dts_hra_seek_tests tests/dts_hra_seek_tests.cpp)
        target_compile_features(ooa_dts_hra_seek_tests PRIVATE cxx_std_20)
        set_target_properties(ooa_dts_hra_seek_tests PROPERTIES CXX_EXTENSIONS OFF)
        target_link_libraries(ooa_dts_hra_seek_tests PRIVATE ooa_shared)
        add_test(NAME ooa.dts_hra_seek COMMAND ooa_dts_hra_seek_tests)
    endif()
    add_executable(ooa_dts_native_host_tests tests/dts_native_host_tests.c)
    target_compile_features(ooa_dts_native_host_tests PRIVATE c_std_11)
    set_target_properties(ooa_dts_native_host_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_dts_native_host_tests PRIVATE ooa_shared)
    if(TARGET ooa_dts_core)
        add_executable(ooa_dts_xll_buffer_host_tests tests/dts_xll_buffer_host_tests.cpp)
        target_compile_features(ooa_dts_xll_buffer_host_tests PRIVATE cxx_std_20)
        set_target_properties(ooa_dts_xll_buffer_host_tests PROPERTIES CXX_EXTENSIONS OFF)
        target_link_libraries(ooa_dts_xll_buffer_host_tests PRIVATE ooa_shared)
        add_test(NAME ooa.dts_xll_buffer_host COMMAND ooa_dts_xll_buffer_host_tests)
        add_test(NAME ooa.dts_native_host COMMAND ooa_dts_native_host_tests "${dts_fixture_dir}" ${ooa_dts_vq_test_args})
        set_tests_properties(ooa.dts_native_host PROPERTIES FIXTURES_REQUIRED dts_fixture)
    else()
        add_test(NAME ooa.dts_native_host COMMAND ooa_dts_native_host_tests)
    endif()
    if(TARGET ooa_dts_decoder)
        add_test(NAME ooa.dts_host COMMAND ooa_dts_host_tests "${dts_fixture_dir}")
        set_tests_properties(ooa.dts_host PROPERTIES FIXTURES_REQUIRED dts_fixture)
    else()
        add_test(NAME ooa.dts_host COMMAND ooa_dts_host_tests)
    endif()
    if(TARGET ooa_dts_uhd_scene)
        add_executable(ooa_dts_uhd_host_tests tests/dts_uhd_host_tests.c)
        target_compile_features(ooa_dts_uhd_host_tests PRIVATE c_std_11)
        set_target_properties(ooa_dts_uhd_host_tests PROPERTIES C_EXTENSIONS OFF)
        target_link_libraries(ooa_dts_uhd_host_tests PRIVATE ooa_shared)
        if(UNIX)
            target_link_libraries(ooa_dts_uhd_host_tests PRIVATE m)
        endif()
        add_test(NAME ooa.dts_uhd_host COMMAND ooa_dts_uhd_host_tests "${dts_fixture_dir}")
        set_tests_properties(ooa.dts_uhd_host PROPERTIES FIXTURES_REQUIRED dts_fixture)
        if(TARGET ooa_renderer)
            add_executable(ooa_dts_uhd_seek_host tests/dts_uhd_seek_host.cpp)
            target_compile_features(ooa_dts_uhd_seek_host PRIVATE cxx_std_20)
            set_target_properties(ooa_dts_uhd_seek_host PROPERTIES CXX_EXTENSIONS OFF)
            target_link_libraries(ooa_dts_uhd_seek_host PRIVATE ooa_shared)
            add_test(NAME ooa.dts_uhd_seek_host COMMAND ooa_dts_uhd_seek_host "${dts_fixture_dir}")
            set_tests_properties(ooa.dts_uhd_seek_host PROPERTIES FIXTURES_REQUIRED dts_fixture)
        endif()
    endif()
    add_executable(ooa_frame_threads_tests tests/abi/1.5/frame_threads.cpp)
    target_include_directories(ooa_frame_threads_tests BEFORE PRIVATE "${PROJECT_SOURCE_DIR}/tests/abi/1.5")
    target_compile_features(ooa_frame_threads_tests PRIVATE cxx_std_20)
    target_link_libraries(ooa_frame_threads_tests PRIVATE ooa_c Threads::Threads)
    add_test(NAME ooa.frame_threads COMMAND ooa_frame_threads_tests)
    add_executable(ooa_oamd_plan_c_api_tests tests/oamd_plan_c_api_tests.cpp)
    target_compile_features(ooa_oamd_plan_c_api_tests PRIVATE cxx_std_20)
    target_link_libraries(ooa_oamd_plan_c_api_tests PRIVATE ooa_c Threads::Threads)
    add_test(NAME ooa.oamd_plan_c_api COMMAND ooa_oamd_plan_c_api_tests
        "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
    add_test(NAME ooa.c_api_ffi COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/c_api_ffi.py" "$<TARGET_FILE:ooa_shared>")
    add_executable(ooa_c_api_allocation_tests tests/c_api_allocation_tests.cpp)
    target_compile_features(ooa_c_api_allocation_tests PRIVATE cxx_std_20)
    target_link_libraries(ooa_c_api_allocation_tests PRIVATE ooa_c)
    add_test(NAME ooa.c_api_allocation COMMAND ooa_c_api_allocation_tests "${PROJECT_SOURCE_DIR}/tests/c_api_mono.ac3")
    add_executable(ooa_adm_c_api_tests tests/adm_c_api_tests.c)
    target_compile_features(ooa_adm_c_api_tests PRIVATE c_std_11)
    target_link_libraries(ooa_adm_c_api_tests PRIVATE ooa_shared)
    set_target_properties(ooa_adm_c_api_tests PROPERTIES C_EXTENSIONS OFF)
    if(UNIX)
        target_link_libraries(ooa_adm_c_api_tests PRIVATE m)
    endif()
    set(adm_fixture_dir "${PROJECT_BINARY_DIR}/adm-c-fixtures")
    if(TARGET ooa_adm_reader)
        add_executable(ooa_adm_c_api_fixture tests/adm_c_api_fixture.cpp)
        target_compile_features(ooa_adm_c_api_fixture PRIVATE cxx_std_20)
        add_test(NAME ooa.adm_c_api_fixture COMMAND ooa_adm_c_api_fixture "${adm_fixture_dir}")
        set_tests_properties(ooa.adm_c_api_fixture PROPERTIES FIXTURES_SETUP adm_c_data)
        add_test(NAME ooa.adm_c_api COMMAND ooa_adm_c_api_tests "${adm_fixture_dir}")
        add_executable(ooa_adm_c_api_allocation_tests tests/adm_c_api_allocation_tests.cpp)
        target_compile_features(ooa_adm_c_api_allocation_tests PRIVATE cxx_std_20)
        target_link_libraries(ooa_adm_c_api_allocation_tests PRIVATE ooa_c)
        add_test(NAME ooa.adm_c_api_allocation COMMAND ooa_adm_c_api_allocation_tests "${adm_fixture_dir}/common-stereo.wav")
        set_tests_properties(ooa.adm_c_api ooa.adm_c_api_allocation PROPERTIES FIXTURES_REQUIRED adm_c_data)
        if(TARGET ooa_renderer)
            add_executable(ooa_c_adm_player examples/c_adm_player.c)
            target_compile_features(ooa_c_adm_player PRIVATE c_std_11)
            target_link_libraries(ooa_c_adm_player PRIVATE ooa_shared)
            set_target_properties(ooa_c_adm_player PROPERTIES C_EXTENSIONS OFF)
            if(UNIX)
                target_link_libraries(ooa_c_adm_player PRIVATE m)
            endif()
            add_test(NAME ooa.c_adm_player COMMAND ooa_c_adm_player "${adm_fixture_dir}/common-stereo.wav" stereo)
            set_tests_properties(ooa.c_adm_player PROPERTIES FIXTURES_REQUIRED adm_c_data SKIP_RETURN_CODE 77)
        endif()
    else()
        add_test(NAME ooa.adm_c_api_disabled COMMAND ooa_adm_c_api_tests "${adm_fixture_dir}" --disabled)
    endif()
    # frame_create for ADM DirectSpeakers and fractional polar endpoints; with the ADM
    # reader, frames rebuilt from its views must render as read.
    add_executable(ooa_scene_c_api_tests tests/scene_c_api_tests.c)
    target_compile_features(ooa_scene_c_api_tests PRIVATE c_std_11)
    set_target_properties(ooa_scene_c_api_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_scene_c_api_tests PRIVATE ooa_shared)
    if(UNIX)
        target_link_libraries(ooa_scene_c_api_tests PRIVATE m)
    endif()
    if(TARGET ooa_adm_reader)
        add_test(NAME ooa.scene_c_api COMMAND ooa_scene_c_api_tests "${adm_fixture_dir}")
        set_tests_properties(ooa.scene_c_api PROPERTIES FIXTURES_REQUIRED adm_c_data)
    else()
        add_test(NAME ooa.scene_c_api COMMAND ooa_scene_c_api_tests)
    endif()
    if(TARGET ooa_iamf_adapter)
        add_executable(ooa_iamf_c_api_fixture tests/iamf_c_api_fixture.cpp)
        target_compile_features(ooa_iamf_c_api_fixture PRIVATE cxx_std_20)
        add_executable(ooa_iamf_c_api_tests tests/iamf_c_api_tests.c)
        target_compile_features(ooa_iamf_c_api_tests PRIVATE c_std_11)
        set_target_properties(ooa_iamf_c_api_tests PROPERTIES C_EXTENSIONS OFF)
        target_link_libraries(ooa_iamf_c_api_tests PRIVATE ooa_shared)
        if(UNIX)
            target_link_libraries(ooa_iamf_c_api_tests PRIVATE m)
        endif()
        set(iamf_files "${PROJECT_BINARY_DIR}/c-api-full.iamf" "${PROJECT_BINARY_DIR}/c-api-seek.iamf"
            "${PROJECT_BINARY_DIR}/c-api-masked.iamf")
        add_test(NAME ooa.iamf_c_api_fixture COMMAND ooa_iamf_c_api_fixture ${iamf_files})
        set_tests_properties(ooa.iamf_c_api_fixture PROPERTIES FIXTURES_SETUP iamf_c_data)
        add_test(NAME ooa.iamf_c_api COMMAND ooa_iamf_c_api_tests ${iamf_files})
        set_tests_properties(ooa.iamf_c_api PROPERTIES FIXTURES_REQUIRED iamf_c_data)
        # ABI 1.5: the descriptor catalogue and IAMF tracks of MP4 files, through ooa.h alone.
        add_executable(ooa_iamf_host_c_api_fixture tests/iamf_host_c_api_fixture.cpp)
        target_compile_features(ooa_iamf_host_c_api_fixture PRIVATE cxx_std_20)
        add_executable(ooa_iamf_host_c_api_tests tests/iamf_host_c_api_tests.c)
        target_compile_features(ooa_iamf_host_c_api_tests PRIVATE c_std_11)
        set_target_properties(ooa_iamf_host_c_api_tests PROPERTIES C_EXTENSIONS OFF)
        target_link_libraries(ooa_iamf_host_c_api_tests PRIVATE ooa_shared)
        set(iamf_host_files "${PROJECT_BINARY_DIR}/iamf-host-c-fixtures")
        add_test(NAME ooa.iamf_host_c_api_fixture COMMAND ooa_iamf_host_c_api_fixture "${iamf_host_files}")
        set_tests_properties(ooa.iamf_host_c_api_fixture PROPERTIES FIXTURES_SETUP iamf_host_c_data)
        add_test(NAME ooa.iamf_host_c_api COMMAND ooa_iamf_host_c_api_tests "${iamf_host_files}")
        set_tests_properties(ooa.iamf_host_c_api PROPERTIES FIXTURES_REQUIRED iamf_host_c_data)
    endif()
    add_executable(ooa_c_api_metadata_tests tests/c_api_metadata_tests.cpp)
    target_compile_features(ooa_c_api_metadata_tests PRIVATE cxx_std_20)
    target_link_libraries(ooa_c_api_metadata_tests PRIVATE ooa_shared)
    add_test(NAME ooa.c_api_metadata COMMAND ooa_c_api_metadata_tests)
    if(TARGET ooa_decoder_session AND TARGET ooa_oamd_renderer AND OOA_ETSI_TABLES_DIR)
        add_executable(ooa_abi_1_5_stream_tests tests/abi/1.5/stream.cpp)
        target_include_directories(ooa_abi_1_5_stream_tests BEFORE PRIVATE "${PROJECT_SOURCE_DIR}/tests/abi/1.5")
        target_compile_features(ooa_abi_1_5_stream_tests PRIVATE cxx_std_20)
        target_link_libraries(ooa_abi_1_5_stream_tests PRIVATE ooa_shared)
        add_test(NAME ooa.abi_1_5_stream COMMAND ooa_abi_1_5_stream_tests
            "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
        add_executable(ooa_stream_lifetime_tests tests/stream_lifetime_tests.cpp)
        target_compile_features(ooa_stream_lifetime_tests PRIVATE cxx_std_20)
        target_link_libraries(ooa_stream_lifetime_tests PRIVATE ooa_shared)
        set_target_properties(ooa_stream_lifetime_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.stream_lifetime COMMAND ooa_stream_lifetime_tests
            "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
        # A player through ooa.h alone; the installed SDK builds the same host (tests/installed).
        add_executable(ooa_player_host tests/player_host.c)
        target_compile_features(ooa_player_host PRIVATE c_std_11)
        set_target_properties(ooa_player_host PROPERTIES C_EXTENSIONS OFF)
        target_link_libraries(ooa_player_host PRIVATE ooa_shared)
        if(UNIX)
            target_link_libraries(ooa_player_host PRIVATE m)
        endif()
        add_test(NAME ooa.player_host COMMAND ooa_player_host --seek-exact 1 --switch-exact 0 --repeat 48 "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
        set_tests_properties(ooa.player_host PROPERTIES SKIP_RETURN_CODE 77)
        # The JOC sequence restarts at copies 16 and 32: three configurations.
        add_test(NAME ooa.player_host_configurations COMMAND ooa_player_host --seek-exact 1 --switch-exact 0
            --restart-at 16 --restart-at 32 --repeat 48 "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
        set_tests_properties(ooa.player_host_configurations PROPERTIES SKIP_RETURN_CODE 77)
        # AU 25 stays buffered in the partial reset cycle; its configuration
        # change and the preceding AU's filter tail are only seen by the full read.
        add_test(NAME ooa.player_host_pending_configuration COMMAND ooa_player_host --seek-exact 1 --switch-exact 0
            --restart-at 25 --repeat 48 "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
        set_tests_properties(ooa.player_host_pending_configuration PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    # Generated ADM and IAMF streams read again and again through ooa.h; a count runs the long version.
    if(TARGET ooa_adm_reader AND TARGET ooa_renderer)
        add_executable(ooa_adm_lifetime_tests tests/adm_lifetime_tests.cpp)
        target_compile_features(ooa_adm_lifetime_tests PRIVATE cxx_std_20)
        target_link_libraries(ooa_adm_lifetime_tests PRIVATE ooa_shared)
        set_target_properties(ooa_adm_lifetime_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.adm_lifetime COMMAND ooa_adm_lifetime_tests)
    endif()
    if(TARGET ooa_iamf_adapter AND TARGET ooa_oar_renderer)
        add_executable(ooa_iamf_lifetime_tests tests/iamf_lifetime_tests.cpp)
        target_compile_features(ooa_iamf_lifetime_tests PRIVATE cxx_std_20)
        target_link_libraries(ooa_iamf_lifetime_tests PRIVATE ooa_shared)
        set_target_properties(ooa_iamf_lifetime_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.iamf_lifetime COMMAND ooa_iamf_lifetime_tests)
    endif()
endif()


if(OOA_CLI_BOOST_PREFIX)
    if(NOT TARGET ooa_decoder_session OR NOT TARGET ooa_ffmpeg_file_io)
        message(FATAL_ERROR "The CLI requires KISS FFT and a FFmpeg prefix built with --with-file-io")
    endif()
    include("${PROJECT_SOURCE_DIR}/cmake/OOACliBoost.cmake")
    add_executable(ooa_cli src/cli/main.cpp src/cli/dts.cpp src/cli/dts_hd_input.cpp src/cli/adm.cpp src/cli/truehd.cpp src/cli/metadata.cpp)
    target_compile_features(ooa_cli PRIVATE cxx_std_20)
    target_link_libraries(ooa_cli PRIVATE ooa_shared ooa_timed_audio ooa_container_io ooa_cli_boost ${CMAKE_DL_LIBS})
    if(TARGET ooa_dts)
        target_sources(ooa_cli PRIVATE src/cli/dts_seek.cpp)
        target_link_libraries(ooa_cli PRIVATE ooa_dts)
        target_compile_definitions(ooa_cli PRIVATE OOA_CLI_DTS)
    endif()
    target_include_directories(ooa_cli PRIVATE "${PROJECT_SOURCE_DIR}/examples")
    target_include_directories(ooa_cli BEFORE PRIVATE "${OOA_CLI_BOOST_PREFIX}/include")
    # programmes reuses the session's header-only byte-stream AU assembly.
    target_include_directories(ooa_cli PRIVATE "$<TARGET_PROPERTY:ooa_eac3_backend,INTERFACE_INCLUDE_DIRECTORIES>")
    set_target_properties(ooa_cli PROPERTIES OUTPUT_NAME ooa CXX_EXTENSIONS OFF NO_SYSTEM_FROM_IMPORTED ON)
    ooa_tool_rpath(ooa_cli)
    if(TARGET ooa_iamf_adapter)
        target_sources(ooa_cli PRIVATE src/cli/iamf.cpp)
        target_link_libraries(ooa_cli PRIVATE ooa_iamf_adapter ooa_oar_renderer)
        target_compile_definitions(ooa_cli PRIVATE OOA_CLI_IAMF)
    else()
        target_link_libraries(ooa_cli PRIVATE ooa_iamf_obu)
    endif()
    if(TARGET ooa_adm_reader)
        target_link_libraries(ooa_cli PRIVATE ooa_adm_reader)
        target_compile_definitions(ooa_cli PRIVATE OOA_CLI_ADM)
    endif()
    if(BUILD_TESTING)
        add_executable(ooa_cli_fixture tests/cli_fixture.cpp src/cli/metadata.cpp)
        target_compile_features(ooa_cli_fixture PRIVATE cxx_std_20)
        target_link_libraries(ooa_cli_fixture PRIVATE ooa_shared ooa_container_io ooa_cli_boost ooa_iamf_obu)
        target_include_directories(ooa_cli_fixture BEFORE PRIVATE "${OOA_CLI_BOOST_PREFIX}/include")
        set_property(TARGET ooa_cli_fixture PROPERTY NO_SYSTEM_FROM_IMPORTED ON)
        if(OOA_ETSI_TABLES_DIR)
            # The ISF scene builder checks its JOC rows with the pinned Huffman tables.
            target_compile_definitions(ooa_cli_fixture PRIVATE OOA_TEST_ETSI_HEADER="${ooa_etsi_header}")
        endif()
        set(ooa_cli_test_args --cli "$<TARGET_FILE:ooa_cli>" --fixture "$<TARGET_FILE:ooa_cli_fixture>")
        if(TARGET ooa_dts_uhd_scene)
            list(APPEND ooa_cli_test_args --dts-uhd --dts-fixture "$<TARGET_FILE:ooa_dts_host_fixture>")
            add_test(NAME ooa.dts_standalone_xll_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_standalone_xll_cli.py"
                $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_streams> $<TARGET_FILE:ooa_dts_host_fixture>)
        endif()
        if(TARGET ooa_dts_decoder)
            list(APPEND ooa_cli_test_args --dts)
        endif()
        if("mp4a" IN_LIST ooa_iamf_codecs)
            list(APPEND ooa_cli_test_args --iamf-aac)
        endif()
        if(TARGET ooa_adm_c_api_fixture)
            list(APPEND ooa_cli_test_args --adm-fixture "$<TARGET_FILE:ooa_adm_c_api_fixture>")
        endif()
        if(TARGET ooa_truehd_render)
            add_test(NAME ooa.truehd_cli COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/truehd_cli.py"
                $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_truehd_render> ${ooa_truehd_ear_test})
        endif()
        if(TARGET ooa_dts_lbr)
            add_test(NAME ooa.dts_express_container COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_express_container.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_streams>)
        endif()
        if(TARGET ooa_dts_core)
            add_test(NAME ooa.dts_core_container COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_core_container.py"
                $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_streams> $<TARGET_FILE:ooa_dts_host_fixture>)
            add_test(NAME ooa.dts_ma_container COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_ma_container.py"
                $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_streams> $<TARGET_FILE:ooa_dts_host_fixture>)
            add_test(NAME ooa.dts_xll_buffer_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_xll_buffer_cli.py"
                $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_streams> $<TARGET_FILE:ooa_dts_host_fixture>)
        endif()
        if(TARGET ooa_dts_uhd_scene AND TARGET ooa_renderer)
            if(ooa_dts_hra_enabled)
                add_test(NAME ooa.dts_hra_container COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/dts_hra_container.py"
                    $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_streams> $<TARGET_FILE:ooa_dts_host_fixture>)
            endif()
            add_test(NAME ooa.dts_seek_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_seek_cli.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture>)
            add_test(NAME ooa.dts_mp4_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_mp4_cli.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture>)
        endif()
        if(TARGET ooa_dts_decoder)
            foreach(suite IN ITEMS dts_hd_container_cli dts_hd_mp4_cli)
                add_test(NAME ooa.${suite} COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/${suite}.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture>)
            endforeach()
        endif()
        add_test(NAME ooa.dts_cli COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/dts_cli.py"
            --cli "$<TARGET_FILE:ooa_cli>" --fixture "$<TARGET_FILE:ooa_dts_host_fixture>")
        add_test(NAME ooa.cli COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cli_tests.py"
            ${ooa_cli_test_args})
        add_test(NAME ooa.verify_audio_cli
            COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/verify_audio_tests.py"
                --cli "$<TARGET_FILE:ooa_cli>" --fixture "$<TARGET_FILE:ooa_cli_fixture>")
    endif()
    install(TARGETS ooa_cli RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()

if(BUILD_TESTING AND ooa_dts_hra_enabled)
    set(ooa_exss_args $<TARGET_FILE:ooa_streams> $<TARGET_FILE:ooa_dts_host_fixture>)
    if(TARGET ooa_cli AND TARGET ooa_renderer)
        list(APPEND ooa_exss_args --cli $<TARGET_FILE:ooa_cli>)
    endif()
    add_test(NAME ooa.dts_exss_presentations COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_exss_presentations.py" ${ooa_exss_args})
    add_test(NAME ooa.dts_core_alignment COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_core_alignment.py" ${ooa_exss_args})
    add_test(NAME ooa.dts_exss_chain COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_exss_chain.py" ${ooa_exss_args}
        --library $<TARGET_FILE:ooa_shared> --python-dir "${PROJECT_SOURCE_DIR}/python")
    add_test(NAME ooa.dts_mix_sets COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_mix_sets.py" ${ooa_exss_args})
    add_test(NAME ooa.dts_exss_mix COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_exss_mix.py" ${ooa_exss_args})
endif()

# Omitted ExSS static fields decode through the native XLL bed, which every
# build with the streams tool provides. No ETSI tables are needed.
if(BUILD_TESTING AND TARGET ooa_streams AND TARGET ooa_dts_host_fixture)
    set(ooa_inheritance_args $<TARGET_FILE:ooa_streams> $<TARGET_FILE:ooa_dts_host_fixture>)
    if(TARGET ooa_shared)
        list(APPEND ooa_inheritance_args --library $<TARGET_FILE:ooa_shared>
             --python-dir "${PROJECT_SOURCE_DIR}/python")
    endif()
    add_test(NAME ooa.dts_exss_inheritance COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_exss_inheritance.py" ${ooa_inheritance_args})
endif()

if(OOA_ENABLE_SANITIZERS)
    foreach(ooa_consumer IN ITEMS
            ooa_truehd_seek ooa_truehd_seek_host ooa_truehd_c_api_tests ooa_c_api_tests ooa_c_api_abi_1_1_tests ooa_c_api_abi_1_2_tests ooa_c_api_abi_1_3_tests
            ooa_c_api_abi_1_4_tests ooa_c_api_abi_1_5_tests ooa_c_api_abi_1_6_tests ooa_c_api_abi_1_7_tests ooa_c_api_abi_1_8_tests ooa_abi_1_5_stream_tests
            ooa_dts_abi_compat ooa_dts_host_tests ooa_dts_native_host_tests ooa_dts_ace_host_tests ooa_dts_express_host_tests
            ooa_dts_uhd_host_tests ooa_dts_uhd_seek_host
            ooa_dts_hra_seek_tests ooa_dts_xll_buffer_host_tests ooa_dts_standalone_xll_host_tests
            ooa_frame_threads_tests ooa_oamd_plan_c_api_tests
            ooa_adm_c_api_tests ooa_adm_c_api_allocation_tests ooa_c_adm_player
            ooa_c_api_allocation_tests ooa_c_api_metadata_tests ooa_iamf_c_api_tests
            ooa_stream_lifetime_tests ooa_adm_lifetime_tests ooa_iamf_lifetime_tests ooa_cli ooa_cli_fixture)
        if(TARGET ${ooa_consumer})
            target_compile_options(${ooa_consumer} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${ooa_consumer} PRIVATE -fsanitize=address,undefined)
        endif()
    endforeach()
endif()

install(TARGETS ooa_shared EXPORT OpenObjectAudioTargets
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(FILES include/ooa/ooa.h include/ooa/truehd_seek.hpp include/ooa/dts_seek.hpp
    include/ooa/dts_uhd_seek.hpp DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ooa")
install(DIRECTORY python/ooa DESTINATION "${CMAKE_INSTALL_DATADIR}/OpenObjectAudio/python"
    FILES_MATCHING PATTERN "*.py")
# The C host examples and their CMake project, built against the installed SDK.
install(FILES examples/CMakeLists.txt examples/README.md examples/c_capabilities.c examples/loaded_library.h examples/c_decode.c
    examples/c_render.c examples/c_iamf_player.c examples/c_truehd.c examples/c_dts.c examples/python_decode.py
    DESTINATION "${CMAKE_INSTALL_DATADIR}/OpenObjectAudio/examples")
install(EXPORT OpenObjectAudioTargets NAMESPACE OOA:: DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/OpenObjectAudio")
include(CMakePackageConfigHelpers)
configure_package_config_file("${PROJECT_SOURCE_DIR}/cmake/OpenObjectAudioConfig.cmake.in"
    "${PROJECT_BINARY_DIR}/OpenObjectAudioConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/OpenObjectAudio"
    PATH_VARS CMAKE_INSTALL_DATADIR)
write_basic_package_version_file("${PROJECT_BINARY_DIR}/OpenObjectAudioConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY ExactVersion)
install(FILES "${PROJECT_BINARY_DIR}/OpenObjectAudioConfig.cmake"
    "${PROJECT_BINARY_DIR}/OpenObjectAudioConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/OpenObjectAudio")

include("${CMAKE_CURRENT_LIST_DIR}/OOAInstallNotices.cmake")
