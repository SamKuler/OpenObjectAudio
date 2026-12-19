# Source-tree workers share core bit readers. libooa has no dependency
# on the stream tools, the transport ABI or any platform device API.
function(ooa_stream_module name)
    add_library(ooa_${name} STATIC ${ARGN})
    target_link_libraries(ooa_${name} PUBLIC ooa)
    set_target_properties(ooa_${name} PROPERTIES CXX_EXTENSIONS OFF)
endfunction()

ooa_stream_module(dts src/dts/probe.cpp src/dts/hd.cpp src/dts/access_unit.cpp
    src/dts/framer.cpp src/dts/lbr_frame.cpp src/dts/uhd_directory.cpp src/dts/uhd.cpp src/dts/uhd_static.cpp src/dts/xll_synthesis.cpp
    src/dts/uhd_config.cpp src/dts/uhd_mp4.cpp src/dts/xll.cpp src/dts/xll_buffer.cpp src/dts/xll_bed.cpp src/dts/height.cpp
    src/dts/hd_objects.cpp src/dts/hd_fold.cpp src/dts/hd_unfold.cpp src/dts/scene.cpp
    src/dts/mix_resampler.cpp)
ooa_stream_module(dts_uhd_scene src/dts/uhd_objects.cpp
    src/dts/uhd_xll.cpp src/dts/uhd_scene.cpp)
target_link_libraries(ooa_dts_uhd_scene PUBLIC ooa_dts)
ooa_stream_module(ac4 src/ac4/probe.cpp)
ooa_stream_module(mhas src/mpegh/mhas.cpp)
ooa_stream_module(transport src/transport/iec61937.cpp src/transport/truehd_mat.cpp
    src/transport/dts_hd_burst.cpp src/transport/dts_uhd_burst.cpp)
target_link_libraries(ooa_transport PRIVATE ooa_dts)

add_executable(ooa_streams tools/ooa_streams.cpp)
target_link_libraries(ooa_streams PRIVATE ooa_transport_host ooa_ac4 ooa_mhas ooa_dts_uhd_scene)
set_target_properties(ooa_streams PROPERTIES CXX_EXTENSIONS OFF)
# Static linkers resolve libavformat against libavcodec and libavutil
# from left to right. Introduce the file stack before the codec-only path.
if(TARGET ooa_container_io)
    target_link_libraries(ooa_streams PRIVATE ooa_container_io)
    target_compile_definitions(ooa_streams PRIVATE OOA_HAVE_CODED_TRACK)
endif()

if(OOA_DTS_ACE_TABLES_DIR)
    if(NOT OOA_KISSFFT_PREFIX)
        message(FATAL_ERROR "DTS ACE synthesis requires OOA_KISSFFT_PREFIX")
    endif()
    set(ace_pin "${PROJECT_SOURCE_DIR}/third_party/etsi/dts-ace-pinned.json")
    set(ace_header "${OOA_DTS_ACE_TABLES_DIR}/ooa_dts_ace.hpp")
    set(ace_receipt "${OOA_DTS_ACE_TABLES_DIR}/ooa-dts-ace.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ace_pin}" "${ace_header}" "${ace_receipt}")
    file(READ "${ace_pin}" ace_reference)
    file(READ "${ace_receipt}" ace_record)
    string(JSON ace_expected GET "${ace_reference}" header_sha256)
    string(JSON ace_pdf GET "${ace_reference}" pdf_sha256)
    string(JSON ace_actual_pdf GET "${ace_record}" pdf_sha256)
    string(JSON ace_recorded GET "${ace_record}" output_sha256 ooa_dts_ace.hpp)
    file(SHA256 "${ace_header}" ace_actual)
    if(NOT ace_actual STREQUAL ace_expected OR NOT ace_recorded STREQUAL ace_actual OR NOT ace_pdf STREQUAL ace_actual_pdf)
        message(FATAL_ERROR "Regenerate ACE tables from ETSI TS 103 491 with tools/extract_dts_ace.py")
    endif()
    ooa_stream_module(dts_ace src/dts/ace.cpp src/dts/ace_bits.cpp src/dts/ace_layout.cpp
        src/dts/ace_stream.cpp src/dts/ace_allocation.cpp src/dts/ace_bands.cpp
        src/dts/ace_vq.cpp src/dts/ace_synthesis.cpp src/dts/ace_lfe.cpp)
    target_include_directories(ooa_dts_ace PUBLIC "${OOA_DTS_ACE_TABLES_DIR}")
    target_link_libraries(ooa_dts_ace PRIVATE ooa_dts kissfft::kissfft-double)
    target_link_libraries(ooa_streams PRIVATE ooa_dts_ace)
    target_compile_definitions(ooa_streams PRIVATE OOA_HAVE_DTS_ACE)
    install(FILES "${ace_receipt}" DESTINATION "${CMAKE_INSTALL_DATADIR}/OOAStreams/dts-ace"
        COMPONENT stream-tools EXCLUDE_FROM_ALL)
    install(DIRECTORY "${OOA_KISSFFT_PREFIX}/share/licenses/kissfft/"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/OOAStreams/kissfft" COMPONENT stream-tools EXCLUDE_FROM_ALL)
endif()

# Local ETSI TS 102 114 V1.6.1 data, kept separate from the DCA backend.
if(OOA_DTS_CORE_TABLES_DIR)
    set(ooa_dts_pin_file "${PROJECT_SOURCE_DIR}/third_party/etsi/dts-pinned.json")
    set(ooa_dts_table_header "${OOA_DTS_CORE_TABLES_DIR}/ooa_dts_tables.hpp")
    set(ooa_dts_table_receipt "${OOA_DTS_CORE_TABLES_DIR}/provenance.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${ooa_dts_pin_file}" "${ooa_dts_table_header}" "${ooa_dts_table_receipt}")
    file(READ "${ooa_dts_pin_file}" ooa_dts_pin)
    string(JSON ooa_dts_expected_pdf GET "${ooa_dts_pin}" pdf_sha256)
    string(JSON ooa_dts_expected_header GET "${ooa_dts_pin}" header_sha256)
    string(JSON ooa_dts_d9_header GET "${ooa_dts_pin}" d9_header_sha256)
    string(JSON ooa_dts_legacy_header GET "${ooa_dts_pin}" legacy_header_sha256)
    file(READ "${ooa_dts_table_receipt}" ooa_dts_provenance)
    string(JSON ooa_dts_pdf_hash GET "${ooa_dts_provenance}" pdf_sha256)
    string(JSON ooa_dts_recorded GET "${ooa_dts_provenance}" output_sha256 ooa_dts_tables.hpp)
    file(SHA256 "${ooa_dts_table_header}" ooa_dts_header_hash)
    if(NOT ooa_dts_pdf_hash STREQUAL ooa_dts_expected_pdf
       OR (NOT ooa_dts_header_hash STREQUAL ooa_dts_expected_header AND
           NOT ooa_dts_header_hash STREQUAL ooa_dts_d9_header AND
           NOT ooa_dts_header_hash STREQUAL ooa_dts_legacy_header)
       OR NOT ooa_dts_recorded STREQUAL ooa_dts_header_hash)
        message(FATAL_ERROR "Regenerate DTS Core tables from ETSI TS 102 114 with tools/extract_dts_tables.py")
    endif()
    ooa_stream_module(dts_core src/dts/core.cpp src/dts/core_group.cpp src/dts/core_lfe.cpp src/dts/core_subbands.cpp
        src/dts/core_synthesis.cpp)
    target_include_directories(ooa_dts_core PRIVATE "${OOA_DTS_CORE_TABLES_DIR}")
    target_link_libraries(ooa_dts_core PRIVATE ooa_dts)
    # The earlier, pinned Annex D header stops at D.8. Only D.9 carries
    # the 1024-tap prototype for double-rate references.
    if(NOT ooa_dts_header_hash STREQUAL ooa_dts_legacy_header)
        target_compile_definitions(ooa_dts_core PUBLIC OOA_HAVE_DTS_X96)
    endif()
    # The receipt selects the configuration even when a directory is reused.
    string(JSON ooa_dts_vq_info ERROR_VARIABLE ooa_dts_vq_error GET "${ooa_dts_provenance}" vq)
    if(NOT ooa_dts_vq_error)
        set(ooa_dts_vq_header "${OOA_DTS_CORE_TABLES_DIR}/ooa_dts_vq.hpp")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_dts_vq_header}")
        file(SHA256 "${ooa_dts_vq_header}" ooa_dts_vq_hash)
        string(JSON ooa_dts_vq_expected GET "${ooa_dts_pin}" vq)
        string(JSON ooa_dts_vq_pinned GET "${ooa_dts_vq_expected}" header_sha256)
        string(JSON ooa_dts_vq_recorded GET "${ooa_dts_provenance}" output_sha256 ooa_dts_vq.hpp)
        if(NOT ooa_dts_vq_info STREQUAL ooa_dts_vq_expected
           OR NOT ooa_dts_vq_hash STREQUAL ooa_dts_vq_pinned
           OR NOT ooa_dts_vq_recorded STREQUAL ooa_dts_vq_hash)
            message(FATAL_ERROR "Regenerate DTS Core vector tables with tools/extract_dts_tables.py --vq")
        endif()
        target_compile_definitions(ooa_dts_core PUBLIC OOA_HAVE_DTS_VQ)
        set(ooa_dts_vq_test_args --vq)
        if(NOT ooa_dts_header_hash STREQUAL ooa_dts_legacy_header)
            target_sources(ooa_dts_core PRIVATE src/dts/core_x96.cpp)
            set(ooa_dts_x96_enabled TRUE)
            set(ooa_dts_vq_test_args --x96)
        endif()
        if(ooa_dts_header_hash STREQUAL ooa_dts_expected_header)
            target_compile_definitions(ooa_dts_core PUBLIC OOA_HAVE_DTS_HRA)
            target_sources(ooa_dts_core PRIVATE src/dts/core_xbr.cpp src/dts/core_xxch.cpp)
            set(ooa_dts_hra_enabled TRUE)
            set(ooa_dts_vq_test_args --hra)
        endif()
    endif()
    # Express uses clause 9 tables and has no dependency on Core or DCA.
    # Legacy table receipts can still enable the corresponding Core tools.
    string(JSON ooa_dts_lbr_recorded ERROR_VARIABLE ooa_dts_lbr_error
        GET "${ooa_dts_provenance}" output_sha256 ooa_dts_lbr.hpp)
    if(NOT ooa_dts_lbr_error)
        set(ooa_dts_lbr_header "${OOA_DTS_CORE_TABLES_DIR}/ooa_dts_lbr.hpp")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_dts_lbr_header}")
        file(SHA256 "${ooa_dts_lbr_header}" ooa_dts_lbr_hash)
        string(JSON ooa_dts_lbr_pin GET "${ooa_dts_pin}" lbr_header_sha256)
        if(NOT ooa_dts_lbr_hash STREQUAL ooa_dts_lbr_pin OR NOT ooa_dts_lbr_recorded STREQUAL ooa_dts_lbr_hash)
            message(FATAL_ERROR "Regenerate DTS Express tables with tools/extract_dts_tables.py")
        endif()
        ooa_stream_module(dts_lbr src/dts/lbr.cpp src/dts/lbr_tones.cpp src/dts/lbr_residual.cpp
            src/dts/lbr_lfe.cpp src/dts/lbr_synthesis.cpp src/dts/lbr_downmix.cpp)
        target_include_directories(ooa_dts_lbr PRIVATE "${OOA_DTS_CORE_TABLES_DIR}")
        target_link_libraries(ooa_dts_lbr PRIVATE ooa_dts)
        target_compile_definitions(ooa_streams PRIVATE OOA_HAVE_DTS_LBR)
    endif()
    ooa_stream_module(dts_mix src/dts/exss_mix.cpp)
    target_link_libraries(ooa_dts_mix PUBLIC ooa_dts_core)
    if(TARGET ooa_dts_lbr)
        target_link_libraries(ooa_dts_mix PRIVATE ooa_dts_lbr)
        target_compile_definitions(ooa_dts_mix PRIVATE OOA_HAVE_DTS_LBR)
    endif()
    target_link_libraries(ooa_streams PRIVATE ooa_dts_mix)
    target_compile_definitions(ooa_streams PRIVATE OOA_HAVE_DTS_CORE)
    install(FILES "${ooa_dts_table_receipt}" DESTINATION "${CMAKE_INSTALL_DATADIR}/OOAStreams/dts-core"
        COMPONENT stream-tools EXCLUDE_FROM_ALL)
endif()

# Reuse the exact backend already selected for E-AC-3 and IAMF/AAC.
# Prefixes predating DCA still support inspection and transport.
if(TARGET ooa_ffmpeg_dependencies)
    string(JSON ooa_codecs GET "${ooa_backend_manifest}" configure)
    if(ooa_codecs MATCHES "\"--enable-decoder=dca\"")
        ooa_stream_module(dts_decoder src/dts/decoder.cpp)
        target_link_libraries(ooa_dts_decoder PRIVATE ooa_dts ooa_ffmpeg_dependencies)
    endif()
endif()
if(TARGET ooa_dts_decoder)
    target_link_libraries(ooa_streams PRIVATE ooa_dts_decoder)
    target_compile_definitions(ooa_streams PRIVATE OOA_HAVE_DCA)
endif()

add_executable(ooa_hdmi tools/ooa_hdmi.cpp)
target_compile_features(ooa_hdmi PRIVATE cxx_std_20)
target_link_libraries(ooa_hdmi PRIVATE ooa_transport)
set_target_properties(ooa_hdmi PROPERTIES CXX_EXTENSIONS OFF)
if(APPLE)
    target_sources(ooa_hdmi PRIVATE src/platform/coreaudio_probe.cpp)
    target_link_libraries(ooa_hdmi PRIVATE "-framework CoreAudio")
elseif(WIN32)
    target_sources(ooa_hdmi PRIVATE src/platform/wasapi_probe.cpp)
    target_link_libraries(ooa_hdmi PRIVATE ole32)
endif()

# The C boundary has its own soname, exports and opt-in installation component.
add_library(ooa_transport_host SHARED src/transport/host.cpp)
target_link_libraries(ooa_transport_host PRIVATE ooa_transport)
target_compile_definitions(ooa_transport_host PRIVATE OOA_TRANSPORT_BUILD_SHARED)
target_include_directories(ooa_transport_host PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
set_target_properties(ooa_transport_host PROPERTIES CXX_EXTENSIONS OFF
    EXPORT_NAME transport_host SOVERSION 1 VERSION 1.4.0)
if(APPLE)
    target_link_options(ooa_transport_host PRIVATE "LINKER:-exported_symbol,_ooa_transport_get_api")
elseif(UNIX)
    set(ooa_transport_map "${CMAKE_CURRENT_LIST_DIR}/transport.map")
    target_link_options(ooa_transport_host PRIVATE "LINKER:--version-script=${ooa_transport_map}")
    set_property(TARGET ooa_transport_host APPEND PROPERTY LINK_DEPENDS "${ooa_transport_map}")
endif()
install(TARGETS ooa_transport_host EXPORT OOATransportTargets
    COMPONENT transport EXCLUDE_FROM_ALL)
install(FILES include/ooa/transport.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ooa"
    COMPONENT transport EXCLUDE_FROM_ALL)
install(EXPORT OOATransportTargets NAMESPACE OOA:: FILE OOATransportConfig.cmake
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/OOATransport" COMPONENT transport EXCLUDE_FROM_ALL)
install(FILES LICENSE docs/TRANSPORT_API.md DESTINATION "${CMAKE_INSTALL_DATADIR}/OOATransport"
    COMPONENT transport EXCLUDE_FROM_ALL)
install(FILES docs/formats/hdmi.md docs/formats/dts.md
    DESTINATION "${CMAKE_INSTALL_DATADIR}/OOATransport/formats" COMPONENT transport EXCLUDE_FROM_ALL)

# Optional local tools carry the transport runtime. Installing the C SDK
# alone remains independent of the file and decoding backends.
ooa_tool_rpath(ooa_streams)
set(ooa_stream_tools ooa_streams ooa_transport_host ooa_hdmi)
install(TARGETS ${ooa_stream_tools} COMPONENT stream-tools EXCLUDE_FROM_ALL)
set(ooa_stream_docs "${CMAKE_INSTALL_DATADIR}/OOAStreams")
install(FILES LICENSE docs/TRANSPORT_API.md DESTINATION "${ooa_stream_docs}"
    COMPONENT stream-tools EXCLUDE_FROM_ALL)
install(FILES docs/formats/dts.md docs/formats/dts-uhd.md docs/formats/dts-uhd-objects.md
    docs/formats/ac4.md docs/formats/mpegh.md docs/formats/hdmi.md
    DESTINATION "${ooa_stream_docs}/formats" COMPONENT stream-tools EXCLUDE_FROM_ALL)
if(TARGET ooa_container_io OR TARGET ooa_dts_decoder)
    file(GENERATE OUTPUT "${PROJECT_BINARY_DIR}/ooa-streams-ffmpeg.json"
        CONTENT "${ooa_ffmpeg_file_identity}\n")
    install(FILES "${PROJECT_BINARY_DIR}/ooa-streams-ffmpeg.json" "${OOA_FFMPEG_PREFIX}/COPYING.LGPLv2.1"
        DESTINATION "${ooa_stream_docs}/ffmpeg" COMPONENT stream-tools EXCLUDE_FROM_ALL)
endif()

if(BUILD_TESTING)
    function(ooa_stream_test name target)
        add_executable(ooa_${name}_tests tests/${name}_tests.cpp)
        target_link_libraries(ooa_${name}_tests PRIVATE ${target})
        set_target_properties(ooa_${name}_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.${name} COMMAND ooa_${name}_tests)
    endfunction()
    foreach(suite IN ITEMS dts_probe dts_hd dts_uhd dts_uhd_config dts_access_unit dts_height dts_framer dts_mix_resampler)
        ooa_stream_test(${suite} ooa_dts)
    endforeach()
    foreach(suite IN ITEMS dts_uhd_directory dts_uhd_objects dts_uhd_static dts_uhd_static_scene dts_uhd_hoa dts_uhd_bed dts_uhd_point_rem dts_uhd_enhanced dts_uhd_xll dts_uhd_scene dts_uhd_integration dts_uhd_groups dts_uhd_point_activity)
        ooa_stream_test(${suite} ooa_dts_uhd_scene)
    endforeach()
    if(TARGET ooa_renderer)
        foreach(suite IN ITEMS dts_uhd_bed dts_uhd_point_rem dts_uhd_static_scene dts_uhd_scene dts_uhd_integration dts_uhd_groups dts_uhd_point_activity)
            target_link_libraries(ooa_${suite}_tests PRIVATE ooa_renderer)
            target_compile_definitions(ooa_${suite}_tests PRIVATE OOA_TEST_EAR_RENDERER)
        endforeach()
    endif()
    if(TARGET ooa_dts_ace)
        foreach(suite IN ITEMS tables bits layout lfe stream allocation bands vq synthesis)
            ooa_stream_test(dts_ace_${suite} ooa_dts_ace)
        endforeach()
        add_test(NAME ooa.dts_ace COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_ace.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.dts_ace_mp4 COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_ace_mp4.py" $<TARGET_FILE:ooa_streams>)
    endif()
    if(TARGET ooa_dts_lbr)
        foreach(suite IN ITEMS dts_lbr_lfe dts_lbr_synthesis dts_lbr_tones dts_lbr_residual dts_lbr_downmix)
            ooa_stream_test(${suite} ooa_dts_lbr)
            target_include_directories(ooa_${suite}_tests PRIVATE "${OOA_DTS_CORE_TABLES_DIR}")
        endforeach()
        add_test(NAME ooa.dts_native_express COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_express.py" $<TARGET_FILE:ooa_streams> --native)
        add_test(NAME ooa.dts_lbr_short_grid COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_lbr_short_grid.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.dts_express_presentations COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_express_presentations.py" $<TARGET_FILE:ooa_streams>)
    endif()
    if(TARGET ooa_dts_core)
        foreach(suite IN ITEMS dts_core dts_core_lfe dts_core_subbands dts_xll_buffer dts_xll_residual dts_xch)
            ooa_stream_test(${suite} ooa_dts_core)
        endforeach()
        if(ooa_dts_x96_enabled)
            ooa_stream_test(dts_x96 ooa_dts_core)
        endif()
        if(ooa_dts_hra_enabled)
            ooa_stream_test(dts_xbr ooa_dts_core)
            ooa_stream_test(dts_xxch ooa_dts_core)
            ooa_stream_test(dts_xxch_sets ooa_dts_core)
            ooa_stream_test(dts_xxch_joint ooa_dts_core)
            add_test(NAME ooa.dts_xxch_reference COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/streams_cli.py" $<TARGET_FILE:ooa_streams>
                $<TARGET_FILE:ooa_dts_host_fixture> RearJoint)
        endif()
        target_include_directories(ooa_dts_core_lfe_tests PRIVATE "${OOA_DTS_CORE_TABLES_DIR}")
        add_test(NAME ooa.dts_core_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/streams_cli.py" $<TARGET_FILE:ooa_streams>
            $<TARGET_FILE:ooa_dts_host_fixture> NativeCore)
    endif()
    ooa_stream_test(ac4_probe ooa_ac4)
    ooa_stream_test(mhas_probe ooa_mhas)
    foreach(suite IN ITEMS iec61937 truehd_mat dts_hd_burst)
        ooa_stream_test(${suite} ooa_transport)
    endforeach()
    ooa_stream_test(hdmi_formats ooa_transport)
    if(TARGET ooa_dts_decoder)
        target_link_libraries(ooa_dts_uhd_xll_tests PRIVATE ooa_dts_decoder)
        target_compile_definitions(ooa_dts_uhd_xll_tests PRIVATE OOA_TEST_DCA)
        ooa_stream_test(dts_decoder ooa_dts_decoder)
        ooa_stream_test(dts_scene ooa_dts_decoder)
        if(TARGET ooa_scene_binaural)
            target_link_libraries(ooa_dts_scene_tests PRIVATE ooa_scene_binaural)
            target_compile_definitions(ooa_dts_scene_tests PRIVATE OOA_HAVE_SCENE_BINAURAL)
        elseif(TARGET ooa_renderer)
            target_link_libraries(ooa_dts_scene_tests PRIVATE ooa_renderer)
        endif()
        if(TARGET ooa_renderer)
            target_link_libraries(ooa_dts_scene_tests PRIVATE ooa_oamd_dsp)
            target_compile_definitions(ooa_dts_scene_tests PRIVATE OOA_TEST_EAR_RENDERER)
        endif()
        add_test(NAME ooa.dts_express COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_express.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.dts_preroll COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/streams_cli.py" $<TARGET_FILE:ooa_streams>
            $<TARGET_FILE:ooa_dts_host_fixture> DtsPreroll)
        ooa_stream_test(codec_workers ooa_dts_decoder)
        target_link_libraries(ooa_codec_workers_tests PRIVATE ooa_eac3_backend)
    endif()
    ooa_stream_test(dts_xll_bands ooa_dts)
    ooa_stream_test(dts_xll_synthesis ooa_dts)
    foreach(suite IN ITEMS dts_mode1 dts_hd_sources dts_xll_bed)
        if(TARGET ooa_dts_decoder)
            ooa_stream_test(${suite} ooa_dts_decoder)
            target_compile_definitions(ooa_${suite}_tests PRIVATE OOA_TEST_DCA)
        else()
            ooa_stream_test(${suite} ooa_dts)
        endif()
    endforeach()

    add_executable(ooa_transport_host_tests tests/transport_host_tests.c)
    target_compile_features(ooa_transport_host_tests PRIVATE c_std_11)
    target_link_libraries(ooa_transport_host_tests PRIVATE ooa_transport_host)
    if(OOA_ENABLE_SANITIZERS)
        target_compile_options(ooa_transport_host_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(ooa_transport_host_tests PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME ooa.transport_host COMMAND ooa_transport_host_tests
        "${PROJECT_SOURCE_DIR}/tests/c_api_mono.ac3" "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3")
    # Link the worker directly so the allocation counter sees both sides
    # of the API even with a two-level dynamic linker.
    add_executable(ooa_transport_delivery_tests tests/transport_delivery_tests.cpp src/transport/host.cpp)
    target_compile_definitions(ooa_transport_delivery_tests PRIVATE OOA_TRANSPORT_BUILD_SHARED)
    target_link_libraries(ooa_transport_delivery_tests PRIVATE ooa_transport Threads::Threads)
    set_target_properties(ooa_transport_delivery_tests PROPERTIES CXX_EXTENSIONS OFF)
    add_test(NAME ooa.transport_delivery COMMAND ooa_transport_delivery_tests)
    add_test(NAME ooa.transport_cli COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/transport_cli.py" $<TARGET_FILE:ooa_streams>
        $<TARGET_FILE:ooa_hdmi> $<TARGET_FILE:ooa_dts_host_fixture>)
    add_test(NAME ooa.streams_cli COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/streams_cli.py" $<TARGET_FILE:ooa_streams>
        $<TARGET_FILE:ooa_dts_host_fixture> StreamFiles)
endif()
