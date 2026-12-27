# The reference codecs of the IAMF tests, built from the pinned FFmpeg release by
# tools/build_ffmpeg_backend.py --opus-reference: FFmpeg's own Opus decoder, the
# independent decoder of ooa.iamf_opus_reference, and its AAC encoder and
# decoder, which ooa.iamf_aac encodes its streams with and decodes the same
# packets with. Only these tests link it.
set(ooa_opus_reference_receipt "${OOA_OPUS_REFERENCE_PREFIX}/ooa-backend.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_opus_reference_receipt}")
file(READ "${ooa_opus_reference_receipt}" ooa_opus_reference_manifest)
string(JSON ooa_opus_reference_release GET "${ooa_opus_reference_manifest}" release)
string(JSON ooa_opus_reference_built ERROR_VARIABLE ooa_opus_reference_error
    GET "${ooa_opus_reference_manifest}" opus_reference)
string(JSON ooa_opus_reference_configure GET "${ooa_opus_reference_manifest}" configure)
string(JSON ooa_reference_patches LENGTH "${ooa_opus_reference_manifest}" source_patches)
if(ooa_reference_patches OR NOT ooa_opus_reference_release STREQUAL "ffmpeg-9.0.2" OR ooa_opus_reference_error OR NOT ooa_opus_reference_built
        OR NOT ooa_opus_reference_configure MATCHES "\"--enable-encoder=aac\"")
    message(FATAL_ERROR "OOA_OPUS_REFERENCE_PREFIX needs FFmpeg 9.0.2 built with tools/build_ffmpeg_backend.py --opus-reference")
endif()

find_package(Threads REQUIRED)
if(MSVC)
    set(ooa_opus_reference_lib_prefix "")
    set(ooa_opus_reference_lib_suffix .lib)
else()
    set(ooa_opus_reference_lib_prefix lib)
    set(ooa_opus_reference_lib_suffix .a)
endif()
add_library(ooa_opus_reference INTERFACE)
target_include_directories(ooa_opus_reference INTERFACE "${OOA_OPUS_REFERENCE_PREFIX}/include")
foreach(ooa_unit IN ITEMS avcodec swresample avutil)
    target_link_libraries(ooa_opus_reference INTERFACE
        "${OOA_OPUS_REFERENCE_PREFIX}/lib/${ooa_opus_reference_lib_prefix}${ooa_unit}${ooa_opus_reference_lib_suffix}")
endforeach()
target_link_libraries(ooa_opus_reference INTERFACE Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX)
    target_link_libraries(ooa_opus_reference INTERFACE m)
endif()
if(MSVC)
    # The system libraries configure found.
    foreach(ooa_unit IN ITEMS avcodec swresample avutil)
        string(JSON ooa_count ERROR_VARIABLE ooa_missing LENGTH "${ooa_opus_reference_manifest}" extralibs ${ooa_unit})
        if(ooa_missing OR ooa_count EQUAL 0)
            continue()
        endif()
        math(EXPR ooa_last "${ooa_count} - 1")
        foreach(ooa_index RANGE ${ooa_last})
            string(JSON ooa_library GET "${ooa_opus_reference_manifest}" extralibs ${ooa_unit} ${ooa_index})
            target_link_libraries(ooa_opus_reference INTERFACE "${ooa_library}")
        endforeach()
    endforeach()
endif()
