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
    src/api/ac4.cpp src/api/mpegh.cpp
    src/api/api.cpp src/api/dts.cpp src/api/truehd.cpp src/api/truehd_feed.cpp
    src/api/decoder.cpp src/api/frame.cpp src/api/native.cpp src/api/probe.cpp src/api/render.cpp src/api/iamf.cpp src/api/iamf_host.cpp src/api/adm.cpp)
target_link_libraries(ooa_api_objects PUBLIC ooa)
if(TARGET ooa_zlib AND TARGET ooa_adm_reader)
    target_compile_definitions(ooa_api_objects PRIVATE OOA_HAVE_ZLIB)
endif()
if(TARGET ooa_dts_ace)
    target_sources(ooa_api_objects PRIVATE src/api/dts_ace.cpp)
endif()
target_compile_definitions(ooa_api_objects PRIVATE OOA_BUILD_SHARED OOA_VERSION_STRING="${PROJECT_VERSION}")
set_target_properties(ooa_api_objects PROPERTIES CXX_EXTENSIONS OFF)
foreach(ooa_module_macro IN ITEMS
        "ooa_ac4_asf|OOA_HAVE_AC4_ASF"
        "ooa_mpegh_fd|OOA_HAVE_MPEGH_FD"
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
        target_link_libraries(ooa_api_objects PUBLIC ${ooa_module})
        target_compile_definitions(ooa_api_objects PRIVATE ${ooa_macro})
    endif()
endforeach()
if(TARGET ooa_oar_renderer AND NOT TARGET ooa_scene_binaural)
    target_link_libraries(ooa_api_objects INTERFACE ooa_oar_renderer)
endif()
if(OOA_ETSI_TABLES_DIR)
    target_compile_definitions(ooa_api_objects PRIVATE OOA_ETSI_HEADER="${ooa_etsi_header}")
endif()
if(OOA_ETSI_ISF_TABLES_DIR)
    target_compile_definitions(ooa_api_objects PRIVATE OOA_ISF_HEADER="${ooa_isf_header}")
endif()

add_library(ooa_c STATIC)
target_link_libraries(ooa_c PRIVATE ooa_api_objects)
target_include_directories(ooa_c PUBLIC "${PROJECT_SOURCE_DIR}/include")

# The two C libraries expose independent entry points. Keep all C++ and
# statically linked backend symbols private to the library that owns them.
function(ooa_export_c_library target name exports)
    target_include_directories(${target} PUBLIC
        "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
    set_target_properties(${target} PROPERTIES OUTPUT_NAME ${name} EXPORT_NAME ${name}
        VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR} CXX_EXTENSIONS OFF)
    if(APPLE)
        set(symbols "${CMAKE_CURRENT_LIST_DIR}/${exports}.exports")
        target_link_options(${target} PRIVATE "LINKER:-exported_symbols_list,${symbols}")
    elseif(UNIX)
        set(symbols "${CMAKE_CURRENT_LIST_DIR}/${exports}.map")
        target_link_options(${target} PRIVATE "LINKER:--version-script=${symbols}")
    endif()
    if(UNIX)
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${symbols}")
    endif()
    install(TARGETS ${target} EXPORT OpenObjectAudioTargets
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
endfunction()

add_library(ooa_shared SHARED)
target_link_libraries(ooa_shared PRIVATE ooa_api_objects)
ooa_export_c_library(ooa_shared ooa ooa)

if(OOA_BUILD_IO AND TARGET ooa_container_io)
    add_library(ooa_io SHARED src/io/file.cpp)
    target_compile_definitions(ooa_io PRIVATE OOA_IO_BUILD_SHARED)
    target_include_directories(ooa_io PRIVATE "$<TARGET_PROPERTY:ooa_eac3_backend,INTERFACE_INCLUDE_DIRECTORIES>")
    target_link_libraries(ooa_io PRIVATE ooa_timed_audio ooa_container_io)
    if(TARGET ooa_ac4_asf)
        target_link_libraries(ooa_io PRIVATE ooa_ac4_asf)
        target_compile_definitions(ooa_io PRIVATE OOA_HAVE_AC4_ASF)
    endif()
    if(TARGET ooa_dts_mix)
        target_sources(ooa_io PRIVATE src/io/dts_mix.cpp)
        target_link_libraries(ooa_io PRIVATE ooa_dts_mix)
        target_compile_definitions(ooa_io PRIVATE OOA_HAVE_DTS_CORE)
    elseif(TARGET ooa_dts)
        target_link_libraries(ooa_io PRIVATE ooa_dts)
    endif()
    if(TARGET ooa_dts)
        target_sources(ooa_io PRIVATE src/io/dts_branch.cpp src/cli/dts_hd_input.cpp)
        target_compile_definitions(ooa_io PRIVATE OOA_CLI_DTS)
    endif()
    if(WIN32)
        set_target_properties(ooa_io PROPERTIES PREFIX "")
    endif()
    ooa_export_c_library(ooa_io ooa_io ooa-io)
    install(FILES include/ooa/io.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ooa")
endif()

ooa_command(ooa_truehd_seek tools/truehd_seek.cpp)
target_link_libraries(ooa_truehd_seek_command PRIVATE ooa_shared)
if(TARGET ooa_truehd_renderer)
    target_compile_definitions(ooa_truehd_seek_command PRIVATE OOA_TRUEHD_RENDER_COMMAND)
    if(TARGET ooa_scene_binaural)
        target_compile_definitions(ooa_truehd_seek_command PRIVATE OOA_HAVE_SCENE_BINAURAL)
    endif()
endif()
target_link_libraries(ooa_truehd_seek_command PRIVATE ooa_timed_audio)
if(TARGET ooa_mysofa)
    foreach(command IN ITEMS ooa_truehd_render_command ooa_truehd_seek_command)
        target_link_libraries(${command} PRIVATE ooa_sofa_hrtf)
        target_compile_definitions(${command} PRIVATE OOA_CLI_MYSOFA)
    endforeach()
endif()

if(BUILD_TESTING)
    add_executable(ooa_truehd_seek_host tests/truehd_seek_host.cpp)
    target_compile_features(ooa_truehd_seek_host PRIVATE cxx_std_20)
    set_target_properties(ooa_truehd_seek_host PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(ooa_truehd_seek_host PRIVATE ooa_shared)
    add_test(NAME ooa.truehd_seek_host COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/truehd_c_api.py" $<TARGET_FILE:ooa_truehd_seek_host>)
    add_executable(ooa_truehd_feed_host tests/truehd_feed_host.c)
    target_compile_features(ooa_truehd_feed_host PRIVATE c_std_11)
    set_target_properties(ooa_truehd_feed_host PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_truehd_feed_host PRIVATE ooa_shared)
    add_test(NAME ooa.truehd_feed COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/truehd_feed.py" $<TARGET_FILE:ooa_truehd_feed_host>
        $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")

    add_executable(ooa_truehd_c_api_tests tests/truehd_c_api_tests.c)
    target_compile_features(ooa_truehd_c_api_tests PRIVATE c_std_11)
    set_target_properties(ooa_truehd_c_api_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_truehd_c_api_tests PRIVATE ooa_shared)
    if(UNIX)
        target_link_libraries(ooa_truehd_c_api_tests PRIVATE m)
    endif()
    if(TARGET ooa_truehd_render)
        set(ooa_truehd_reference $<TARGET_FILE:ooa_truehd_render>)
        if(OOA_CLI_BOOST_PREFIX)
            set(ooa_truehd_seek_layout_test --layout-file)
        endif()
    endif()
    add_test(NAME ooa.truehd_seek COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/truehd_seek.py" $<TARGET_FILE:ooa_truehd_seek> ${ooa_truehd_reference}
        ${ooa_truehd_seek_layout_test})
    set_tests_properties(ooa.truehd_eight ooa.truehd_fourth ooa.truehd_seek PROPERTIES
        ENVIRONMENT "OOA_TEST_EXPERIMENTAL_TRUEHD_FIR_STATE=$<BOOL:${OOA_EXPERIMENTAL_TRUEHD_FIR_STATE}>")
    if(TARGET ooa_truehd_render)
        if(OOA_ETSI_ISF_TABLES_DIR)
            set(ooa_truehd_isf_test --isf)
        endif()
        add_test(NAME ooa.truehd_seek_container COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/truehd_seek_container.py" $<TARGET_FILE:ooa_truehd_seek>
            ${ooa_truehd_reference} ${ooa_truehd_ear_test} ${ooa_truehd_isf_test})
    else()
        add_test(NAME ooa.truehd_containers COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/truehd_containers.py" --core $<TARGET_FILE:ooa_truehd_probe>
            $<TARGET_FILE:ooa_truehd_decode> $<TARGET_FILE:ooa_truehd_seek> $<TARGET_FILE:ooa_timed_audio_inputs>)
    endif()
    if(TARGET ooa_scene_binaural AND TARGET ooa_truehd_render)
        add_test(NAME ooa.truehd_seek_binaural COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/truehd_seek_binaural.py" $<TARGET_FILE:ooa_truehd_seek> ${ooa_truehd_reference}
            --library $<TARGET_FILE:ooa_shared>)
    endif()
    add_test(NAME ooa.truehd_c_api COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/truehd_c_api.py" $<TARGET_FILE:ooa_truehd_c_api_tests> ${ooa_truehd_reference})
    function(ooa_pcm_host_test format backend)
        add_executable(ooa_${format}_host tests/${format}_host.c)
        target_compile_features(ooa_${format}_host PRIVATE c_std_11)
        set_target_properties(ooa_${format}_host PROPERTIES C_EXTENSIONS OFF)
        target_link_libraries(ooa_${format}_host PRIVATE ooa_shared)
        if(UNIX)
            target_link_libraries(ooa_${format}_host PRIVATE m)
        endif()
        add_test(NAME ooa.${format}_host COMMAND ooa_${format}_host $<TARGET_EXISTS:${backend}>)
        set(python_args)
        if(NOT TARGET ${backend})
            list(APPEND python_args --disabled)
        elseif(format STREQUAL "ac4")
            add_test(NAME ooa.ac4_divergence_python COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_divergence.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
            add_test(NAME ooa.ac4_zones_python COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_zones.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
            add_test(NAME ooa.ac4_precision_python COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_precision.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
            add_test(NAME ooa.ac4_embedded COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_embedded.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
            add_test(NAME ooa.ac4_grouped_channels COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_grouped_channels.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
            add_test(NAME ooa.ac4_presentations COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_presentations.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
            add_test(NAME ooa.ac4_associated_mix COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_associated_mix.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
            add_test(NAME ooa.ac4_hfr COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_hfr.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
            if(OOA_AC4_AJOC_TABLES_DIR)
                add_test(NAME ooa.ac4_presentation_hfr COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/ac4_presentation_hfr.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
                add_test(NAME ooa.ac4_hfr_ajoc COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/ac4_hfr_ajoc.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>
                    --ajoc-header "${OOA_AC4_AJOC_TABLES_DIR}/ooa_ac4_ajoc.hpp")
                add_test(NAME ooa.ac4_hfr_movie COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/ac4_hfr_movie.py" $<TARGET_FILE:ooa_streams>)
                list(APPEND python_args --objects)
                add_test(NAME ooa.ac4_group_timing_python COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/ac4_group_timing.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
                add_test(NAME ooa.ac4_direct_qmf_python COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/ac4_direct_qmf.py" host $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
                add_test(NAME ooa.ac4_adaptive_core_python COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/ac4_adaptive_core.py" host $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
                add_test(NAME ooa.ac4_adaptive_python COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/ac4_adaptive.py" host $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
            endif()
            add_test(NAME ooa.ac4_anchors_python COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_anchors.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" ${python_args})
            add_test(NAME ooa.ac4_width_python COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_width.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" ${python_args})
            add_test(NAME ooa.ac4_playback COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_playback.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" ${python_args})
            add_test(NAME ooa.ac4_ajoc_python COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_ajoc_host.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" ${python_args})
        endif()
        add_test(NAME ooa.${format}_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/${format}_host.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" ${python_args})
    endfunction()
    ooa_pcm_host_test(ac4 ooa_ac4_asf)
    ooa_pcm_host_test(mpegh ooa_mpegh_fd)
    if(TARGET ooa_mpegh_fd)
        add_test(NAME ooa.mpegh_mae_position_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_mae_position.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.mpegh_mae_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_mae.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
        add_test(NAME ooa.mpegh_prediction_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_prediction.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_streams>)
        set(fdp_options)
        if(OOA_MPEGH_FDP)
            set(fdp_options --rom "${OOA_MPEGH_FDP}")
        endif()
        add_test(NAME ooa.mpegh_fdp_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_fdp.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python"
            $<TARGET_FILE:ooa_streams> ${fdp_options})
        set(hoa_fdp_options ${fdp_options})
        if(OOA_MPEGH_HOA_NODES)
            list(APPEND hoa_fdp_options --nodes "${OOA_MPEGH_HOA_NODES}")
        endif()
        add_test(NAME ooa.mpegh_hoa_fdp_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_hoa_fdp.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python"
            ${hoa_fdp_options})
        if(OOA_MPEGH_HOA_NODES)
            add_test(NAME ooa.mpegh_spatial_prediction COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/mpegh_spatial_prediction.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python"
                "${OOA_MPEGH_HOA_NODES}")
            add_test(NAME ooa.mpegh_directions_python COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/mpegh_directions.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python"
                "${OOA_MPEGH_HOA_NODES}" $<TARGET_FILE:ooa_streams>)
        endif()
        set(vector_options "")
        if(OOA_MPEGH_HOA_HUFFMAN)
            list(APPEND vector_options --huffman "${OOA_MPEGH_HOA_HUFFMAN}")
        endif()
        set(codebook_options ${vector_options})
        if(OOA_MPEGH_HOA_CODEBOOK)
            list(APPEND codebook_options --rom "${OOA_MPEGH_HOA_CODEBOOK}")
        endif()
        if(OOA_MPEGH_HOA_NODES)
            list(APPEND codebook_options --nodes "${OOA_MPEGH_HOA_NODES}")
        endif()
        add_test(NAME ooa.mpegh_codebook_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_codebook.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python"
            $<TARGET_FILE:ooa_streams> ${codebook_options})
        add_test(NAME ooa.mpegh_vectors_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_vectors.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python"
            $<TARGET_FILE:ooa_streams> ${vector_options})
        add_test(NAME ooa.mpegh_hoa_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_hoa.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
        # The file driver only needs the CLI and its optional direction-table setting.
        # Keep ASan on the executable and the separate in-process reader test.
        add_test(NAME ooa.mpegh_hoa_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_hoa.py" --cli $<TARGET_FILE:ooa_streams>
            --directions=$<BOOL:${OOA_MPEGH_HOA_NODES}>)
        add_test(NAME ooa.mpegh_lengths_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_lengths.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
        add_test(NAME ooa.mpegh_spread_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_spread.py" host $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
    endif()
    if(TARGET ooa_mpegh_fd AND TARGET ooa_renderer)
        add_test(NAME ooa.mpegh_oam_render COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/mpegh_oam_render.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
    endif()
    if(TARGET ooa_ac4_asf)
        if(TARGET ooa_renderer)
            add_test(NAME ooa.ac4_scene COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/ac4_scene.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
        endif()
        add_test(NAME ooa.ac4_objects_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_objects_host.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
        add_test(NAME ooa.ac4_direct_substreams_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_direct_substreams.py" host $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
        add_test(NAME ooa.ac4_direct_substreams_mp4_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_direct_substreams_mp4.py" host $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
        add_test(NAME ooa.ac4_direct_lfe_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_direct_lfe.py" host $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
        add_test(NAME ooa.ac4_surround_python COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/ac4_surround_host.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python")
    endif()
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
            "${PROJECT_SOURCE_DIR}/tests/dts_ace_host.py" $<TARGET_FILE:ooa_dts_ace_host_tests> $<TARGET_FILE:ooa_streams>
            --library $<TARGET_FILE:ooa_shared> --python-dir "${PROJECT_SOURCE_DIR}/python")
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
    add_executable(ooa_dts_native_auto_tests tests/dts_native_auto_tests.cpp)
    target_link_libraries(ooa_dts_native_auto_tests PRIVATE ooa_shared)
    target_compile_features(ooa_dts_native_auto_tests PRIVATE cxx_std_20)
    set_target_properties(ooa_dts_native_auto_tests PROPERTIES CXX_EXTENSIONS OFF)
    if(TARGET ooa_dts_core)
        add_test(NAME ooa.dts_native_auto COMMAND ooa_dts_native_auto_tests "${dts_fixture_dir}")
        set_tests_properties(ooa.dts_native_auto PROPERTIES FIXTURES_REQUIRED dts_fixture)
    else()
        add_test(NAME ooa.dts_native_auto COMMAND ooa_dts_native_auto_tests)
    endif()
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
            add_executable(ooa_dts_psr_playout examples/dts_playout.cpp)
            target_include_directories(ooa_dts_psr_playout PRIVATE tests)
            target_compile_definitions(ooa_dts_psr_playout PRIVATE OOA_PLAYOUT_CHECK_ALLOCATIONS=1)
            target_compile_features(ooa_dts_psr_playout PRIVATE cxx_std_20)
            set_target_properties(ooa_dts_psr_playout PROPERTIES CXX_EXTENSIONS OFF)
            target_link_libraries(ooa_dts_psr_playout PRIVATE ooa_shared Threads::Threads)
            add_executable(ooa_pcm_periods_tests tests/pcm_periods_tests.cpp)
            target_compile_features(ooa_pcm_periods_tests PRIVATE cxx_std_20)
            set_target_properties(ooa_pcm_periods_tests PROPERTIES CXX_EXTENSIONS OFF)
            add_test(NAME ooa.pcm_periods COMMAND ooa_pcm_periods_tests)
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
    if(TARGET ooa_renderer)
        add_test(NAME ooa.psr_motion COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/psr_motion.py" --library "$<TARGET_FILE:ooa_shared>")
    endif()
    add_executable(ooa_c_api_allocation_tests tests/c_api_allocation_tests.cpp)
    target_compile_features(ooa_c_api_allocation_tests PRIVATE cxx_std_20)
    target_link_libraries(ooa_c_api_allocation_tests PRIVATE ooa_c)
    add_test(NAME ooa.c_api_allocation COMMAND ooa_c_api_allocation_tests "${PROJECT_SOURCE_DIR}/tests/c_api_mono.ac3")
    add_executable(ooa_adm_serial_host_tests tests/adm_serial_host_tests.c)
    target_compile_features(ooa_adm_serial_host_tests PRIVATE c_std_11)
    set_target_properties(ooa_adm_serial_host_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_adm_serial_host_tests PRIVATE ooa_shared)
    add_executable(ooa_adm_transports_host tests/adm_transports_host.c)
    target_compile_features(ooa_adm_transports_host PRIVATE c_std_11)
    set_target_properties(ooa_adm_transports_host PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_adm_transports_host PRIVATE ooa_shared)
    add_executable(ooa_adm_multi_host tests/adm_multi_host.c)
    target_compile_features(ooa_adm_multi_host PRIVATE c_std_11)
    set_target_properties(ooa_adm_multi_host PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_adm_multi_host PRIVATE ooa_shared)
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
        add_test(NAME ooa.adm_serial_host COMMAND ooa_adm_serial_host_tests)
        set(ooa_sxml_args --library "$<TARGET_FILE:ooa_shared>" --python-dir "${PROJECT_SOURCE_DIR}/python")
        add_test(NAME ooa.adm_hoa COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/adm_hoa.py" ${ooa_sxml_args})
        add_test(NAME ooa.adm_matrix COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/adm_matrix.py" ${ooa_sxml_args})
        add_test(NAME ooa.adm_matrix_chain COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/adm_matrix_chain.py" ${ooa_sxml_args})
        add_test(NAME ooa.adm_matrix_dynamic COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/adm_matrix_dynamic.py" ${ooa_sxml_args})
        add_test(NAME ooa.adm_matrix_controls COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/adm_matrix_controls.py" ${ooa_sxml_args})
        add_test(NAME ooa.adm_matrix_fir COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/adm_matrix_fir.py" ${ooa_sxml_args})
        add_test(NAME ooa.adm_serial_live_matrix COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/adm_serial_live_matrix.py" ${ooa_sxml_args})
        if(TARGET ooa_renderer)
            add_test(NAME ooa.adm_allocentric COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/adm_allocentric.py" ${ooa_sxml_args})
            add_test(NAME ooa.adm_cartesian_direct COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/adm_cartesian_direct.py" ${ooa_sxml_args})
        endif()
        if(TARGET ooa_zlib)
            list(APPEND ooa_sxml_args --gzip)
        endif()
        add_test(NAME ooa.adm_sxml_file COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/adm_sxml_file.py" ${ooa_sxml_args})
        add_test(NAME ooa.adm_multi COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/adm_multi.py" ${ooa_sxml_args})
        set(ooa_multi_dir "${PROJECT_BINARY_DIR}/adm-multi-inputs")
        add_test(NAME ooa.adm_multi_inputs COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/fixtures/adm_multi.py" "${ooa_multi_dir}")
        set_tests_properties(ooa.adm_multi_inputs PROPERTIES FIXTURES_SETUP adm_multi_inputs)
        add_test(NAME ooa.adm_multi_host COMMAND ooa_adm_multi_host "${ooa_multi_dir}")
        set_tests_properties(ooa.adm_multi_host PROPERTIES FIXTURES_REQUIRED adm_multi_inputs)
        add_test(NAME ooa.adm_sxml_fixture COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/fixtures/adm_sxml.py" "${PROJECT_BINARY_DIR}/adm-serial.wav"
            --multi "${PROJECT_BINARY_DIR}/adm-multi.wav")
        set_tests_properties(ooa.adm_sxml_fixture PROPERTIES FIXTURES_SETUP adm_serial_data)
        add_test(NAME ooa.adm_transports_host COMMAND ooa_adm_transports_host "${PROJECT_BINARY_DIR}/adm-multi.wav")
        set_tests_properties(ooa.adm_transports_host PROPERTIES FIXTURES_REQUIRED adm_serial_data)
        add_test(NAME ooa.adm_c_api COMMAND ooa_adm_c_api_tests "${adm_fixture_dir}")
        add_executable(ooa_adm_c_api_allocation_tests tests/adm_c_api_allocation_tests.cpp)
        target_compile_features(ooa_adm_c_api_allocation_tests PRIVATE cxx_std_20)
        target_link_libraries(ooa_adm_c_api_allocation_tests PRIVATE ooa_c)
        add_test(NAME ooa.adm_c_api_allocation COMMAND ooa_adm_c_api_allocation_tests
            "${adm_fixture_dir}/common-stereo.wav" "${PROJECT_BINARY_DIR}/adm-serial.wav")
        set_tests_properties(ooa.adm_c_api PROPERTIES FIXTURES_REQUIRED adm_c_data)
        set_tests_properties(ooa.adm_c_api_allocation PROPERTIES FIXTURES_REQUIRED "adm_c_data;adm_serial_data")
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
        add_test(NAME ooa.adm_serial_host_disabled COMMAND ooa_adm_serial_host_tests --disabled)
        add_test(NAME ooa.adm_transports_disabled COMMAND ooa_adm_transports_host --disabled)
        add_test(NAME ooa.adm_multi_disabled COMMAND ooa_adm_multi_host --disabled)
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
        if(TARGET ooa_aac_lc)
            add_executable(ooa_iamf_native_aac_fixture tests/iamf_native_aac.cpp)
            target_compile_features(ooa_iamf_native_aac_fixture PRIVATE cxx_std_20)
            add_executable(ooa_iamf_native_aac tests/iamf_native_aac_host.c)
            target_compile_features(ooa_iamf_native_aac PRIVATE c_std_11)
            target_link_libraries(ooa_iamf_native_aac PRIVATE ooa_shared)
            if(UNIX)
                target_link_libraries(ooa_iamf_native_aac PRIVATE m)
            endif()
            set(aac_files "${PROJECT_BINARY_DIR}/iamf-aac-fixtures")
            add_test(NAME ooa.iamf_native_aac_fixture COMMAND ooa_iamf_native_aac_fixture "${aac_files}")
            add_test(NAME ooa.iamf_native_aac COMMAND ooa_iamf_native_aac "${aac_files}")
            set_tests_properties(ooa.iamf_native_aac_fixture PROPERTIES FIXTURES_SETUP iamf_native_aac)
            set_tests_properties(ooa.iamf_native_aac PROPERTIES FIXTURES_REQUIRED iamf_native_aac)
        endif()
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
        # Seeks with 0 to 4 AUs of pre-roll, cancellations, target switches,
        # JOC restarts and resets in a seeded order; an iteration count runs
        # the long version and records process memory.
        add_executable(ooa_joc_soak_tests tests/joc_soak_tests.cpp)
        target_compile_features(ooa_joc_soak_tests PRIVATE cxx_std_20)
        target_link_libraries(ooa_joc_soak_tests PRIVATE ooa_shared)
        set_target_properties(ooa_joc_soak_tests PROPERTIES CXX_EXTENSIONS OFF)
        add_test(NAME ooa.joc_soak COMMAND ooa_joc_soak_tests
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
    if(NOT TARGET ooa_decoder_session OR NOT TARGET ooa_container_io)
        message(FATAL_ERROR "The file CLI requires native E-AC-3, KISS FFT and JOC tables")
    endif()
    include("${PROJECT_SOURCE_DIR}/cmake/OOACliBoost.cmake")
    if(TARGET ooa_truehd_render_command)
        foreach(command IN ITEMS ooa_truehd_render_command ooa_truehd_seek_command)
            target_link_libraries(${command} PRIVATE ooa_cli_boost)
            target_compile_definitions(${command} PRIVATE OOA_HAVE_LAYOUT_FILE)
        endforeach()
    endif()
    # Several commands share static codec libraries. Let CMake avoid repeat
    # archives on linkers that can resolve backward references.
    if(POLICY CMP0156)
        cmake_policy(SET CMP0156 NEW)
    endif()
    if(POLICY CMP0179)
        cmake_policy(SET CMP0179 NEW)
    endif()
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
        if(TARGET ooa_mysofa)
            add_test(NAME ooa.truehd_sofa COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/truehd_sofa.py" $<TARGET_FILE:ooa_cli>)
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
        if(OOA_MPEGH_FDP)
            list(APPEND ooa_cli_test_args --mpegh-fdp)
        endif()
        if(TARGET ooa_adm_c_api_fixture)
            list(APPEND ooa_cli_test_args --adm-fixture "$<TARGET_FILE:ooa_adm_c_api_fixture>")
        endif()
        if(TARGET ooa_truehd_render)
            if(NOT TARGET ooa_streams_command)
                set(ooa_truehd_extract_test --no-extract)
            endif()
            add_test(NAME ooa.truehd_cli COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/truehd_cli.py"
                $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_truehd_render> ${ooa_truehd_ear_test} ${ooa_truehd_isf_test}
                ${ooa_truehd_extract_test})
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
            if(TARGET ooa_dts_ace)
                add_test(NAME ooa.dts_ace_file_cli COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/dts_ace_file_cli.py" $<TARGET_FILE:ooa_cli>)
            endif()
            add_test(NAME ooa.dts_uhd_edits COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_uhd_edits.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture>)
            add_test(NAME ooa.dts_mp4_cli COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_mp4_cli.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture>)
            add_test(NAME ooa.dts_uhd_psr COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_uhd_psr.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture>)
            add_test(NAME ooa.dts_psr_51_horizontal COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_uhd_psr.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture> --psr-51)
            add_test(NAME ooa.dts_psr_51_virtual COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_uhd_psr.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture> --psr-51 --virtual)
            add_test(NAME ooa.dts_psr_extent COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_uhd_psr.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture> --extent
                --playout $<TARGET_FILE:ooa_dts_psr_playout>)
            add_test(NAME ooa.dts_psr_auto COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_uhd_psr.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture> --psr-auto)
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

if(BUILD_TESTING AND TARGET ooa_io)
    add_executable(ooa_io_host_tests tests/io_host.c)
    target_compile_features(ooa_io_host_tests PRIVATE c_std_11)
    set_target_properties(ooa_io_host_tests PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_io_host_tests PRIVATE ooa_shared ooa_io)
    if(UNIX)
        target_link_libraries(ooa_io_host_tests PRIVATE m)
    endif()
    if(TARGET ooa_streams AND (TARGET ooa_ac4_asf OR TARGET ooa_dts_mix))
        add_executable(ooa_io_render_host tests/io_render_host.c)
        target_compile_features(ooa_io_render_host PRIVATE c_std_11)
        set_target_properties(ooa_io_render_host PROPERTIES C_EXTENSIONS OFF)
        target_link_libraries(ooa_io_render_host PRIVATE ooa_shared ooa_io)
        set(io_render_args)
        if(TARGET ooa_ac4_asf)
            list(APPEND io_render_args --ac4)
        endif()
        if(TARGET ooa_dts_mix)
            list(APPEND io_render_args --fixture $<TARGET_FILE:ooa_dts_host_fixture>)
            if(ooa_dts_hra_enabled AND TARGET ooa_cli AND TARGET ooa_renderer)
                list(APPEND io_render_args --cli $<TARGET_FILE:ooa_cli>)
            endif()
        endif()
        add_test(NAME ooa.io_render COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/io_render.py" $<TARGET_FILE:ooa_shared> "${PROJECT_SOURCE_DIR}/python"
            $<TARGET_FILE:ooa_io_render_host> $<TARGET_FILE:ooa_streams> ${io_render_args})
    endif()
    set(ooa_io_render 0)
    if(TARGET ooa_decoder_session AND TARGET ooa_oamd_renderer AND OOA_ETSI_TABLES_DIR)
        set(ooa_io_render 1)
        if(TARGET ooa_cli)
            add_test(NAME ooa.file_io COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/file_io.py" $<TARGET_FILE:ooa_shared>
                "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_cli>)
        endif()
    endif()
    if(TARGET ooa_cli AND TARGET ooa_truehd_renderer)
        add_test(NAME ooa.truehd_file_io COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/truehd_file_io.py" $<TARGET_FILE:ooa_shared>
            "${PROJECT_SOURCE_DIR}/python" $<TARGET_FILE:ooa_cli>)
    endif()
    add_test(NAME ooa.io_host COMMAND ooa_io_host_tests
        "${PROJECT_SOURCE_DIR}/tests/c_api_room.ec3" ${ooa_io_render})
endif()

if(BUILD_TESTING AND ooa_dts_hra_enabled)
    set(ooa_exss_args $<TARGET_FILE:ooa_streams> $<TARGET_FILE:ooa_dts_host_fixture>)
    if(TARGET ooa_cli AND TARGET ooa_renderer)
        list(APPEND ooa_exss_args --cli $<TARGET_FILE:ooa_cli>)
        add_test(NAME ooa.dts_mix_host_cli COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_mix_host_cli.py" ${ooa_exss_args}
            --library $<TARGET_FILE:ooa_shared> --python-dir "${PROJECT_SOURCE_DIR}/python")
        add_test(NAME ooa.dts_mix_seek COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_mix_seek.py" $<TARGET_FILE:ooa_cli> $<TARGET_FILE:ooa_dts_host_fixture>)
    endif()
    add_test(NAME ooa.dts_hd_file COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_hd_file.py" ${ooa_exss_args})
    add_test(NAME ooa.dts_hd_programmes COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_hd_programmes.py" ${ooa_exss_args})
    add_test(NAME ooa.dts_hd_programme_edges COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_hd_programme_edges.py" ${ooa_exss_args})
    if(TARGET ooa_cli)
        add_test(NAME ooa.dts_hd_markers COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/dts_hd_markers.py" $<TARGET_FILE:ooa_streams>
            $<TARGET_FILE:ooa_dts_host_fixture> --cli $<TARGET_FILE:ooa_cli>)
        if(TARGET ooa_renderer)
            add_test(NAME ooa.dts_hd_branch COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/dts_hd_branch.py" $<TARGET_FILE:ooa_streams>
                $<TARGET_FILE:ooa_dts_host_fixture> --cli $<TARGET_FILE:ooa_cli>)
        endif()
    endif()
    add_test(NAME ooa.dts_exss_presentations COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_exss_presentations.py" ${ooa_exss_args})
    add_test(NAME ooa.dts_core_alignment COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_core_alignment.py" ${ooa_exss_args})
    add_test(NAME ooa.dts_exss_chain COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_exss_chain.py" ${ooa_exss_args}
        --library $<TARGET_FILE:ooa_shared> --python-dir "${PROJECT_SOURCE_DIR}/python")
    add_test(NAME ooa.dts_mix_sets COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_mix_sets.py" ${ooa_exss_args} MixSets)
    add_test(NAME ooa.dts_exss_mix COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_exss_mix.py" ${ooa_exss_args})
endif()
if(BUILD_TESTING AND TARGET ooa_dts_mix)
    # An independent programme added to the mix needs only the Core tables.
    add_test(NAME ooa.dts_exss_external_mix COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_exss_external_mix.py" $<TARGET_FILE:ooa_streams>
        $<TARGET_FILE:ooa_dts_host_fixture>)
endif()
if(BUILD_TESTING AND TARGET ooa_streams)
    # Replacement versions with downmix matrices in standalone XLL. Unlike
    # ooa.dts_mix_sets, this case needs no HRA tables.
    add_test(NAME ooa.dts_mix_sets_standalone COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/dts_mix_sets.py" $<TARGET_FILE:ooa_streams>
        $<TARGET_FILE:ooa_dts_host_fixture> StandaloneMatrices)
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
            ooa_ac4_host ooa_mpegh_host ooa_truehd_seek ooa_truehd_seek_host ooa_truehd_feed_host ooa_truehd_c_api_tests ooa_c_api_tests ooa_c_api_abi_1_1_tests ooa_c_api_abi_1_2_tests ooa_c_api_abi_1_3_tests
            ooa_c_api_abi_1_4_tests ooa_c_api_abi_1_5_tests ooa_c_api_abi_1_6_tests ooa_c_api_abi_1_7_tests ooa_c_api_abi_1_8_tests ooa_abi_1_5_stream_tests
            ooa_dts_abi_compat ooa_dts_host_tests ooa_dts_native_host_tests ooa_dts_ace_host_tests ooa_dts_express_host_tests
            ooa_dts_uhd_host_tests ooa_dts_uhd_seek_host
            ooa_dts_hra_seek_tests ooa_dts_xll_buffer_host_tests ooa_dts_standalone_xll_host_tests ooa_dts_native_auto_tests
            ooa_frame_threads_tests ooa_oamd_plan_c_api_tests
            ooa_adm_serial_host_tests ooa_adm_transports_host ooa_adm_multi_host
            ooa_adm_c_api_tests ooa_adm_c_api_allocation_tests ooa_c_adm_player ooa_scene_c_api_tests
            ooa_c_api_allocation_tests ooa_c_api_metadata_tests ooa_iamf_c_api_tests
            ooa_iamf_host_c_api_tests ooa_iamf_native_aac
            ooa_stream_lifetime_tests ooa_joc_soak_tests ooa_adm_lifetime_tests ooa_iamf_lifetime_tests ooa_io_host_tests ooa_io_render_host ooa_cli ooa_cli_fixture)
        if(TARGET ${ooa_consumer})
            target_compile_options(${ooa_consumer} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${ooa_consumer} PRIVATE -fsanitize=address,undefined)
        endif()
    endforeach()
endif()

install(FILES include/ooa/ooa.h include/ooa/truehd_seek.hpp include/ooa/dts_seek.hpp
    include/ooa/dts_uhd_seek.hpp DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ooa")
install(DIRECTORY python/ooa DESTINATION "${CMAKE_INSTALL_DATADIR}/OpenObjectAudio/python"
    FILES_MATCHING PATTERN "*.py")
# Host examples and their standalone CMake project.
install(FILES examples/CMakeLists.txt examples/README.md examples/c_capabilities.c examples/loaded_library.h examples/c_decode.c
    examples/c_render.c examples/c_iamf_player.c examples/c_truehd.c examples/c_dts.c examples/python_decode.py
    examples/dts_playout.cpp examples/pcm_periods.hpp examples/playout_timing.hpp
    DESTINATION "${CMAKE_INSTALL_DATADIR}/OpenObjectAudio/examples")
if(OOA_CLI_BOOST_PREFIX AND TARGET ooa_oamd_renderer)
    install(FILES examples/layouts/22.2.json
        DESTINATION "${CMAKE_INSTALL_DATADIR}/OpenObjectAudio/examples/layouts")
endif()
install(EXPORT OpenObjectAudioTargets NAMESPACE OOA:: DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/OpenObjectAudio")
include(CMakePackageConfigHelpers)
configure_package_config_file("${PROJECT_SOURCE_DIR}/cmake/OpenObjectAudioConfig.cmake.in"
    "${PROJECT_BINARY_DIR}/OpenObjectAudioConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/OpenObjectAudio"
    PATH_VARS CMAKE_INSTALL_DATADIR CMAKE_INSTALL_BINDIR)
write_basic_package_version_file("${PROJECT_BINARY_DIR}/OpenObjectAudioConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY ExactVersion)
install(FILES "${PROJECT_BINARY_DIR}/OpenObjectAudioConfig.cmake"
    "${PROJECT_BINARY_DIR}/OpenObjectAudioConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/OpenObjectAudio")

include("${CMAKE_CURRENT_LIST_DIR}/OOAInstallNotices.cmake")
