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
    src/dts/clock_resampler.cpp)
ooa_stream_module(dts_uhd_scene src/dts/uhd_objects.cpp
    src/dts/uhd_xll.cpp src/dts/uhd_scene.cpp)
target_link_libraries(ooa_dts_uhd_scene PUBLIC ooa_dts)
ooa_stream_module(ac4 src/ac4/probe.cpp src/ac4/mp4.cpp src/ac4/esm.cpp)
ooa_stream_module(mhas src/mpegh/mhas.cpp src/mpegh/stream.cpp src/mpegh/mp4.cpp src/mpegh/earcon.cpp)
ooa_stream_module(transport src/transport/iec61937.cpp src/transport/truehd_mat.cpp
    src/transport/dts_hd_burst.cpp src/transport/dts_uhd_burst.cpp src/transport/dts_iv.cpp)
target_link_libraries(ooa_transport PRIVATE ooa_dts)

ooa_command(ooa_streams tools/ooa_streams.cpp)
target_link_libraries(ooa_streams_command PRIVATE ooa_transport_host ooa_transport ooa_dts_uhd_scene)
target_link_libraries(ooa_streams_command PRIVATE ooa_native_container)

if(OOA_AC4_ASF_TABLES_DIR)
    if(NOT OOA_KISSFFT_PREFIX)
        message(FATAL_ERROR "AC-4 ASF synthesis requires OOA_KISSFFT_PREFIX")
    endif()
    set(asf_pin "${PROJECT_SOURCE_DIR}/third_party/etsi/ac4-asf-pinned.json")
    set(asf_header "${OOA_AC4_ASF_TABLES_DIR}/ooa_ac4_asf.hpp")
    set(asf_receipt "${OOA_AC4_ASF_TABLES_DIR}/ooa-ac4-asf.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${asf_pin}" "${asf_header}" "${asf_receipt}")
    file(READ "${asf_pin}" asf_reference)
    file(READ "${asf_receipt}" asf_record)
    string(JSON asf_expected GET "${asf_reference}" header_sha256)
    string(JSON asf_archive GET "${asf_reference}" archive_sha256)
    string(JSON asf_actual_archive GET "${asf_record}" archive_sha256)
    string(JSON asf_recorded GET "${asf_record}" output_sha256 ooa_ac4_asf.hpp)
    file(SHA256 "${asf_header}" asf_actual)
    if(NOT asf_actual STREQUAL asf_expected OR NOT asf_recorded STREQUAL asf_actual OR NOT asf_archive STREQUAL asf_actual_archive)
        message(FATAL_ERROR "Regenerate AC-4 ASF tables from ETSI TS 103 190-1 with tools/extract_ac4_asf.py")
    endif()
    ooa_stream_module(ac4_asf src/ac4/asf.cpp src/ac4/synthesis.cpp
        src/ac4/resampler.cpp src/ac4/asf_metadata.cpp src/ac4/asf_decoder.cpp src/ac4/associated_mix.cpp
        src/ac4/oamd.cpp)
    target_sources(ooa_ac4_asf PRIVATE src/io/ac4_mix.cpp)
    target_include_directories(ooa_ac4_asf PRIVATE "${OOA_AC4_ASF_TABLES_DIR}")
    target_link_libraries(ooa_ac4_asf PRIVATE ooa_ac4 kissfft::kissfft-double)
    target_link_libraries(ooa_streams_command PRIVATE ooa_ac4_asf)
    target_compile_definitions(ooa_streams_command PRIVATE OOA_HAVE_AC4_ASF)
    install(FILES "${asf_receipt}" DESTINATION "${CMAKE_INSTALL_DATADIR}/OOAStreams/ac4-asf"
        COMPONENT stream-tools EXCLUDE_FROM_ALL)
else()
    target_link_libraries(ooa_streams_command PRIVATE ooa_ac4)
endif()

if(OOA_AC4_AJOC_TABLES_DIR)
    if(NOT TARGET ooa_ac4_asf)
        message(FATAL_ERROR "AC-4 A-JOC reconstruction requires OOA_AC4_ASF_TABLES_DIR")
    endif()
    set(ajoc_pin "${PROJECT_SOURCE_DIR}/third_party/etsi/ac4-ajoc-pinned.json")
    set(ajoc_header "${OOA_AC4_AJOC_TABLES_DIR}/ooa_ac4_ajoc.hpp")
    set(ajoc_receipt "${OOA_AC4_AJOC_TABLES_DIR}/ooa-ac4-ajoc.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ajoc_pin}" "${ajoc_header}" "${ajoc_receipt}")
    file(READ "${ajoc_pin}" ajoc_reference)
    file(READ "${ajoc_receipt}" ajoc_record)
    foreach(part IN ITEMS part1 part2 part1_pdf)
        string(JSON source GET "${ajoc_reference}" ${part})
        string(JSON recorded GET "${ajoc_record}" ${part})
        if(NOT source STREQUAL recorded)
            message(FATAL_ERROR "AC-4 A-JOC ${part} differs from the pinned source. Regenerate with tools/extract_ac4_ajoc.py and --part1-pdf.")
        endif()
    endforeach()
    string(JSON ajoc_expected GET "${ajoc_reference}" header_sha256)
    string(JSON ajoc_recorded GET "${ajoc_record}" output_sha256 ooa_ac4_ajoc.hpp)
    file(SHA256 "${ajoc_header}" ajoc_actual)
    if(NOT ajoc_actual STREQUAL ajoc_expected OR NOT ajoc_recorded STREQUAL ajoc_actual)
        message(FATAL_ERROR "Regenerate A-JOC tables with tools/extract_ac4_ajoc.py")
    endif()
    target_sources(ooa_ac4_asf PRIVATE src/ac4/ajoc_matrix.cpp src/ac4/ajoc_qmf.cpp src/ac4/ajoc_decorr.cpp)
    target_include_directories(ooa_ac4_asf PRIVATE "${OOA_AC4_AJOC_TABLES_DIR}")
    target_link_libraries(ooa_ac4_asf PRIVATE ooa_qmf)
    target_compile_definitions(ooa_ac4_asf PUBLIC OOA_HAVE_AC4_AJOC)
    install(FILES "${ajoc_receipt}" DESTINATION "${CMAKE_INSTALL_DATADIR}/OOAStreams/ac4-ajoc"
        COMPONENT stream-tools EXCLUDE_FROM_ALL)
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
    target_link_libraries(ooa_streams_command PRIVATE ooa_dts_ace)
    target_compile_definitions(ooa_streams_command PRIVATE OOA_HAVE_DTS_ACE)
    install(FILES "${ace_receipt}" DESTINATION "${CMAKE_INSTALL_DATADIR}/OOAStreams/dts-ace"
        COMPONENT stream-tools EXCLUDE_FROM_ALL)
endif()
if(NOT DEFINED OOA_BUILD_MPEGH_FD AND TARGET kissfft::kissfft-double)
    set(OOA_BUILD_MPEGH_FD ON)
endif()
if(OOA_BUILD_MPEGH_FD)
    if(NOT TARGET kissfft::kissfft-double)
        message(FATAL_ERROR "MPEG-H FD requires OOA_KISSFFT_PREFIX")
    endif()
    include(cmake/OOAAacTables.cmake)
    ooa_stream_module(mpegh_fd src/mpegh/fd.cpp src/mpegh/cpe.cpp src/mpegh/oam.cpp src/mpegh/interaction.cpp
        src/mpegh/downmix.cpp)
    target_link_libraries(ooa_mpegh_fd PUBLIC ooa_mhas PRIVATE kissfft::kissfft-double)
    target_link_libraries(ooa_streams_command PRIVATE ooa_mpegh_fd)
    target_compile_definitions(ooa_streams_command PRIVATE OOA_HAVE_MPEGH_FD)
endif()
if(TARGET ooa_iamf_adapter)
    ooa_install_iamf_notices("${CMAKE_INSTALL_DATADIR}/OOAStreams" stream-tools EXCLUDE_FROM_ALL)
endif()
if(TARGET ooa_mpegh_fd OR TARGET ooa_aac_lc)
    install(FILES ${ooa_aac_notices} DESTINATION "${CMAKE_INSTALL_DATADIR}/OOAStreams/mpegh-aac"
        COMPONENT stream-tools EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET ooa_mpegh_fd)
    target_link_libraries(ooa_streams_command PRIVATE ooa_mhas)
endif()
if(TARGET ooa_dts_ace OR TARGET ooa_ac4_asf OR TARGET ooa_mpegh_fd OR TARGET ooa_aac_lc)
    install(DIRECTORY "${OOA_KISSFFT_PREFIX}/share/licenses/kissfft/"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/OOAStreams/kissfft" COMPONENT stream-tools EXCLUDE_FROM_ALL)
endif()

# Local ETSI TS 102 114 V1.6.1 data for native decoding.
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
        target_compile_definitions(ooa_dts_core PUBLIC OOA_HAVE_DTS_D9)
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
            target_compile_definitions(ooa_dts_core PUBLIC OOA_HAVE_DTS_X96)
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
    # Express uses clause 9 tables and has no dependency on Core.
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
        target_compile_definitions(ooa_streams_command PRIVATE OOA_HAVE_DTS_LBR)
    endif()
    ooa_stream_module(dts_mix src/dts/exss_mix.cpp src/dts/native_auto.cpp)
    target_link_libraries(ooa_dts_mix PUBLIC ooa_dts_core)
    if(TARGET ooa_dts_lbr)
        target_link_libraries(ooa_dts_mix PRIVATE ooa_dts_lbr)
        target_compile_definitions(ooa_dts_mix PUBLIC OOA_HAVE_DTS_LBR)
    endif()
    target_link_libraries(ooa_streams_command PRIVATE ooa_dts_mix)
    target_compile_definitions(ooa_streams_command PRIVATE OOA_HAVE_DTS_CORE)
    install(FILES "${ooa_dts_table_receipt}" DESTINATION "${CMAKE_INSTALL_DATADIR}/OOAStreams/dts-core"
        COMPONENT stream-tools EXCLUDE_FROM_ALL)
endif()

# The historical DTS selectors require all native Core extensions and
# the measured predictors and LFE responses for residual reconstruction.
if(ooa_dts_hra_enabled)
    ooa_stream_module(dts_decoder src/dts/decoder.cpp)
    target_link_libraries(ooa_dts_decoder PRIVATE ooa_dts ooa_dts_mix)
    target_link_libraries(ooa_streams_command PRIVATE ooa_dts_decoder)
    target_compile_definitions(ooa_streams_command PRIVATE OOA_HAVE_DTS)
endif()

ooa_command(ooa_hdmi tools/ooa_hdmi.cpp)
target_link_libraries(ooa_hdmi_command PRIVATE ooa_transport)
if(APPLE)
    target_sources(ooa_hdmi_command PRIVATE src/platform/coreaudio_probe.cpp)
    target_link_libraries(ooa_hdmi_command PRIVATE "-framework CoreAudio")
elseif(WIN32)
    target_sources(ooa_hdmi_command PRIVATE src/platform/wasapi_probe.cpp)
    target_link_libraries(ooa_hdmi_command PRIVATE ole32)
endif()

# The C boundary has its own soname, exports and opt-in installation component.
add_library(ooa_transport_host SHARED src/transport/host.cpp)
target_link_libraries(ooa_transport_host PRIVATE ooa_transport)
target_compile_definitions(ooa_transport_host PRIVATE OOA_TRANSPORT_BUILD_SHARED)
target_include_directories(ooa_transport_host PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
set_target_properties(ooa_transport_host PROPERTIES CXX_EXTENSIONS OFF
    EXPORT_NAME transport_host SOVERSION 1 VERSION 1.10.0)

# Device adapters are separate opt-in packages. The queue stays platform-neutral.
function(ooa_device_adapter name package component)
    add_library(ooa_${name} STATIC src/platform/${name}.cpp)
    target_compile_features(ooa_${name} PUBLIC cxx_std_20)
    target_include_directories(ooa_${name} INTERFACE "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
    set_target_properties(ooa_${name} PROPERTIES EXPORT_NAME ${name} CXX_EXTENSIONS OFF)
    target_link_libraries(ooa_${name} PUBLIC ooa_transport_host ${ARGN})
    if(OOA_ENABLE_SANITIZERS)
        target_compile_options(ooa_${name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(ooa_${name} INTERFACE -fsanitize=address,undefined)
    endif()
    add_library(ooa_${name}_example OBJECT examples/${name}.cpp)
    target_link_libraries(ooa_${name}_example PRIVATE ooa_${name})
    install(TARGETS ooa_${name} EXPORT ${package}Targets COMPONENT ${component} EXCLUDE_FROM_ALL)
    install(FILES include/ooa/${name}.hpp DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ooa"
        COMPONENT ${component} EXCLUDE_FROM_ALL)
    install(FILES examples/${name}.cpp DESTINATION "${CMAKE_INSTALL_DATADIR}/OOATransport/examples"
        COMPONENT ${component} EXCLUDE_FROM_ALL)
    install(EXPORT ${package}Targets NAMESPACE OOA::
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/${package}" COMPONENT ${component} EXCLUDE_FROM_ALL)
    install(FILES cmake/${package}Config.cmake
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/${package}" COMPONENT ${component} EXCLUDE_FROM_ALL)
endfunction()
if(APPLE)
    target_link_options(ooa_transport_host PRIVATE "LINKER:-exported_symbol,_ooa_transport_get_api")
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        ooa_device_adapter(coreaudio_ac3 OOACoreAudio coreaudio-ac3 "-framework CoreAudio")
        install(FILES include/ooa/coreaudio.hpp DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ooa"
            COMPONENT coreaudio-ac3 EXCLUDE_FROM_ALL)
    endif()
elseif(WIN32)
    ooa_device_adapter(wasapi OOAWASAPI wasapi ole32)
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
# Both components install the transport guide with its format references.
set(ooa_transport_formats
    docs/formats/hdmi.md docs/formats/wasapi.md docs/formats/truehd.md
    docs/formats/dts.md docs/formats/dts-uhd.md docs/formats/dts-uhd-objects.md
    docs/formats/dts-independent.md docs/formats/dts-express-residual.md docs/formats/dts-transport-reference.md)
install(FILES ${ooa_transport_formats}
    DESTINATION "${CMAKE_INSTALL_DATADIR}/OOATransport/formats" COMPONENT transport EXCLUDE_FROM_ALL)

# Optional local tools carry the transport runtime. Installing the C SDK
# alone remains independent of the file and decoding backends.
ooa_tool_rpath(ooa_streams)
set(ooa_stream_docs "${CMAKE_INSTALL_DATADIR}/OOAStreams")
install(FILES LICENSE docs/TRANSPORT_API.md DESTINATION "${ooa_stream_docs}"
    COMPONENT stream-tools EXCLUDE_FROM_ALL)
install(FILES ${ooa_transport_formats}
    docs/formats/ac4.md docs/formats/ac4-mp4.md docs/formats/mpegh.md docs/formats/mpegh-mp4.md
    docs/formats/ac4-oamd.md docs/formats/ac4-scene.md docs/formats/ac4-ajoc.md
    docs/formats/mpegh-earcon.md docs/formats/mpegh-reference.md docs/formats/mpegh-main.md
    DESTINATION "${ooa_stream_docs}/formats" COMPONENT stream-tools EXCLUDE_FROM_ALL)

if(BUILD_TESTING)
    function(ooa_stream_test name target)
        add_executable(ooa_${name}_tests tests/${name}_tests.cpp)
        target_link_libraries(ooa_${name}_tests PRIVATE ${target})
        set_target_properties(ooa_${name}_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.${name} COMMAND ooa_${name}_tests)
    endfunction()
    foreach(suite IN ITEMS dts_probe dts_hd dts_uhd dts_uhd_config dts_access_unit dts_height dts_framer dts_mix_resampler dts_clock_resampler)
        ooa_stream_test(${suite} ooa_dts)
    endforeach()
    foreach(suite IN ITEMS dts_uhd_directory dts_uhd_objects dts_uhd_static dts_uhd_static_scene dts_uhd_hoa dts_uhd_bed dts_uhd_point_rem dts_uhd_enhanced dts_uhd_xll dts_uhd_scene dts_uhd_integration dts_uhd_groups dts_uhd_point_activity)
        ooa_stream_test(${suite} ooa_dts_uhd_scene)
    endforeach()
    target_link_libraries(ooa_dts_uhd_integration_tests PRIVATE ooa_transport_host)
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
            add_executable(ooa_dts_hra_activity tools/dts_hra_activity.cpp)
            target_link_libraries(ooa_dts_hra_activity PRIVATE ooa_dts_core ooa_native_container)
            set_target_properties(ooa_dts_hra_activity PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.dts_hra_reference COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_hra_reference.py" $<TARGET_FILE:ooa_streams>
                $<TARGET_FILE:ooa_dts_host_fixture>)
            ooa_stream_test(dts_xbr ooa_dts_core)
            ooa_stream_test(dts_xxch ooa_dts_core)
            ooa_stream_test(dts_xxch_sets ooa_dts_core)
            ooa_stream_test(dts_xxch_joint ooa_dts_core)
            add_test(NAME ooa.dts_xxch_reference COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/streams_cli.py" $<TARGET_FILE:ooa_streams>
                $<TARGET_FILE:ooa_dts_host_fixture> RearJoint)
            add_test(NAME ooa.dts_xxch_reference_extensions COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_xxch_reference_extensions.py" $<TARGET_FILE:ooa_streams>)
        endif()
        target_include_directories(ooa_dts_core_lfe_tests PRIVATE "${OOA_DTS_CORE_TABLES_DIR}")
        add_test(NAME ooa.dts_core_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/streams_cli.py" $<TARGET_FILE:ooa_streams>
            $<TARGET_FILE:ooa_dts_host_fixture> NativeCore)
    endif()
    ooa_stream_test(ac4_probe ooa_ac4)
    ooa_stream_test(ac4_esm ooa_ac4)
    if(TARGET ooa_ac4_asf)
        add_test(NAME ooa.ac4_mp4_selection COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_mp4.py" $<TARGET_FILE:ooa_streams> Ac4Selection)
        ooa_stream_test(ac4_asf ooa_ac4_asf)
        ooa_stream_test(ac4_oamd ooa_ac4_asf)
        ooa_stream_test(ac4_synthesis ooa_ac4_asf)
        ooa_stream_test(ac4_resampler ooa_ac4_asf)
        add_test(NAME ooa.ac4_ajoc_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_ajoc_cli.py" $<TARGET_FILE:ooa_streams>)
        if(OOA_AC4_AJOC_TABLES_DIR)
            ooa_stream_test(ac4_matrix ooa_ac4_asf)
            ooa_stream_test(ac4_decorr ooa_ac4_asf)
            target_include_directories(ooa_ac4_matrix_tests PRIVATE "${OOA_AC4_AJOC_TABLES_DIR}")
            add_test(NAME ooa.ac4_ajoc_objects_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_ajoc_objects_cli.py" $<TARGET_FILE:ooa_streams> "${ajoc_header}")
            add_test(NAME ooa.ac4_direct_qmf_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_direct_qmf.py" cli $<TARGET_FILE:ooa_streams> "${ajoc_header}")
            add_test(NAME ooa.ac4_direct_substreams_qmf COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_direct_substreams.py" qmf $<TARGET_FILE:ooa_streams>)
            add_test(NAME ooa.ac4_direct_substreams_mp4_qmf COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_direct_substreams_mp4.py" qmf $<TARGET_FILE:ooa_streams>)
            add_test(NAME ooa.ac4_direct_lfe_qmf COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_direct_lfe.py" qmf $<TARGET_FILE:ooa_streams>)
            add_test(NAME ooa.ac4_adaptive_core_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_adaptive_core.py" cli $<TARGET_FILE:ooa_streams> "${ajoc_header}")
            add_test(NAME ooa.ac4_adaptive_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_adaptive.py" cli $<TARGET_FILE:ooa_streams> "${ajoc_header}")
            add_test(NAME ooa.ac4_ajoc_wet_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_ajoc_wet_cli.py" $<TARGET_FILE:ooa_streams> "${ajoc_header}")
        endif()
        add_test(NAME ooa.ac4_mono_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_mono_cli.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_stereo_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_stereo_cli.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_objects_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_objects_cli.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_direct_substreams_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_direct_substreams.py" cli $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_direct_substreams_mp4_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_direct_substreams_mp4.py" cli $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_direct_lfe_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_direct_lfe.py" cli $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_surround_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_surround_cli.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_switch_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_switch_cli.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_rate_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_rate_cli.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_movie_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_movie_cli.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.ac4_metadata_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_metadata_cli.py" $<TARGET_FILE:ooa_streams>)
        if(OOA_AC4_ASF_ARCHIVE)
            add_test(NAME ooa.ac4_snf_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_snf_cli.py" $<TARGET_FILE:ooa_streams> "${OOA_AC4_ASF_ARCHIVE}")
            set(asf_args --cxx "${CMAKE_CXX_COMPILER}")
            if(OOA_ENABLE_SANITIZERS)
                list(APPEND asf_args --sanitizers)
            endif()
            add_test(NAME ooa.ac4_asf_tables COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_asf_tables.py"
                "${OOA_AC4_ASF_ARCHIVE}" "${OOA_AC4_ASF_TABLES_DIR}" ${asf_args})
            if(OOA_AC4_AJOC_TABLES_DIR AND OOA_ETSI_ISF_ARCHIVE AND OOA_AC4_AJOC_PDF)
                add_test(NAME ooa.ac4_ajoc_tables COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/ac4_ajoc_tables.py" "${OOA_AC4_ASF_ARCHIVE}"
                    "${OOA_ETSI_ISF_ARCHIVE}" "${OOA_AC4_AJOC_TABLES_DIR}" --part1-pdf "${OOA_AC4_AJOC_PDF}" ${asf_args})
            endif()
        endif()
    endif()
    ooa_stream_test(mhas_probe ooa_mhas)
    if(TARGET ooa_mpegh_fd)
        ooa_stream_test(mpegh_cpe ooa_mpegh_fd)
        add_test(NAME ooa.mpegh_aac COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_aac.py")
        add_test(NAME ooa.mpegh_fd_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_fd_cli.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.mpegh_windows COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_windows.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.mpegh_bed COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_bed.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.mpegh_downmix COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_downmix.py" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.mpegh_spread_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_spread.py" cli $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.mpegh_oam COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_oam.py" $<TARGET_FILE:ooa_streams>)
    endif()
    ooa_stream_test(mpegh_earcon ooa_mhas)
    foreach(suite IN ITEMS iec61937 truehd_mat dts_hd_burst)
        ooa_stream_test(${suite} ooa_transport)
    endforeach()
    ooa_stream_test(hdmi_formats ooa_transport)
    target_link_libraries(ooa_hdmi_formats_tests PRIVATE ooa_transport_host)
    if(TARGET ooa_dts_decoder)
        target_link_libraries(ooa_dts_uhd_xll_tests PRIVATE ooa_dts_decoder)
        target_compile_definitions(ooa_dts_uhd_xll_tests PRIVATE OOA_TEST_DTS)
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
        if(TARGET ooa_eac3_backend)
            ooa_stream_test(codec_workers ooa_dts_decoder)
            target_link_libraries(ooa_codec_workers_tests PRIVATE ooa_eac3_backend)
        endif()
    endif()
    ooa_stream_test(dts_xll_bands ooa_dts)
    ooa_stream_test(dts_xll_synthesis ooa_dts)
    foreach(suite IN ITEMS dts_mode1 dts_hd_sources dts_xll_bed)
        if(TARGET ooa_dts_decoder)
            ooa_stream_test(${suite} ooa_dts_decoder)
            target_compile_definitions(ooa_${suite}_tests PRIVATE OOA_TEST_DTS)
        else()
            ooa_stream_test(${suite} ooa_dts)
        endif()
    endforeach()

    ooa_stream_test(hdmi_ac3 ooa_transport)
    target_link_libraries(ooa_hdmi_ac3_tests PRIVATE ooa_transport_host)
    ooa_stream_test(wasapi ooa_transport)
    target_link_libraries(ooa_wasapi_tests PRIVATE ooa_transport_host)
    if(TARGET ooa_coreaudio_ac3)
        # The test supplies its own HAL. Any new OS calls must first be
        # covered by the mock or the offline executable will fail to link.
        ooa_stream_test(hdmi_coreaudio ooa_transport)
        target_sources(ooa_hdmi_coreaudio_tests PRIVATE src/platform/coreaudio_ac3.cpp)
        target_link_libraries(ooa_hdmi_coreaudio_tests PRIVATE ooa_transport_host)
    endif()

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
    add_test(NAME ooa.hdmi_cli COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/hdmi_cli.py" $<TARGET_FILE:ooa_hdmi> $<TARGET_FILE:ooa_streams>)
    set(mpegh_inspect_options)
    if(TARGET ooa_mpegh_fd)
        set(mpegh_inspect_options --fd)
    endif()
    add_test(NAME ooa.mpegh_mp4 COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/mpegh_mp4.py" $<TARGET_FILE:ooa_streams> ${mpegh_inspect_options})
    add_test(NAME ooa.ac4_mp4 COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/ac4_mp4.py" $<TARGET_FILE:ooa_streams>)
    add_test(NAME ooa.transport_cli COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/transport_cli.py" $<TARGET_FILE:ooa_streams>
        $<TARGET_FILE:ooa_hdmi> $<TARGET_FILE:ooa_dts_host_fixture> $<TARGET_FILE:ooa_transport_host_tests>)
    add_test(NAME ooa.transport_unpack COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/transport_unpack.py" $<TARGET_FILE:ooa_streams>
        $<TARGET_FILE:ooa_dts_host_fixture>)
    add_test(NAME ooa.transport_resync COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/transport_resync.py" $<TARGET_FILE:ooa_streams>
        $<TARGET_FILE:ooa_dts_host_fixture>)
    add_test(NAME ooa.transport_timed COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/transport_timed.py" $<TARGET_FILE:ooa_streams>
        $<TARGET_FILE:ooa_dts_host_fixture> --express=$<TARGET_EXISTS:ooa_dts_lbr>)
    add_test(NAME ooa.streams_cli COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/streams_cli.py" $<TARGET_FILE:ooa_streams>
        $<TARGET_FILE:ooa_dts_host_fixture> StreamFiles)
endif()
