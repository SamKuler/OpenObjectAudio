# Experimental IAMF/OAR C++ SDK: the IAMF adapter, the OAR renderer and the
# scene types their interfaces use, in one shared library. libiamf, liboar,
# its binaural renderer and Abseil stay private static backends.
add_library(ooa_iamf_shared SHARED
    src/iamf/reader.cpp
    src/iamf/descriptors.cpp
    src/iamf/obu.cpp
    src/iamf/mp4.cpp
    src/iamf/oar_renderer.cpp
    src/scene.cpp
    src/scene_frame.cpp
    src/speaker_layout.cpp
)
target_compile_features(ooa_iamf_shared PUBLIC cxx_std_20)
target_compile_definitions(ooa_iamf_shared PRIVATE OOA_IAMF_CPP_BUILD INTERFACE OOA_IAMF_CPP_USE)
target_include_directories(ooa_iamf_shared PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(ooa_iamf_shared PRIVATE ooa_iamf_dependencies)
set_target_properties(ooa_iamf_shared PROPERTIES
    OUTPUT_NAME ooa_iamf
    EXPORT_NAME iamf
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION}
    CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
if(OOA_ENABLE_SANITIZERS)
    target_compile_options(ooa_iamf_shared PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(ooa_iamf_shared PRIVATE -fsanitize=address,undefined)
endif()
# Only the ooa namespace leaves the library; static backends stay local.
if(APPLE)
    set(ooa_iamf_exports "${CMAKE_CURRENT_LIST_DIR}/ooa-iamf.exports")
    target_link_options(ooa_iamf_shared PRIVATE "LINKER:-exported_symbols_list,${ooa_iamf_exports}")
    set_property(TARGET ooa_iamf_shared APPEND PROPERTY LINK_DEPENDS "${ooa_iamf_exports}")
elseif(UNIX)
    set(ooa_iamf_exports "${CMAKE_CURRENT_LIST_DIR}/ooa-iamf.map")
    target_link_options(ooa_iamf_shared PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:--version-script=${ooa_iamf_exports}")
    set_property(TARGET ooa_iamf_shared APPEND PROPERTY LINK_DEPENDS "${ooa_iamf_exports}")
endif()

include(CMakePackageConfigHelpers)
set(ooa_iamf_package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/OpenObjectAudioIamf")
set(ooa_iamf_notice_dir "${CMAKE_INSTALL_DATADIR}/OpenObjectAudioIamf/licenses")
configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/OpenObjectAudioIamfConfig.cmake.in"
    "${PROJECT_BINARY_DIR}/OpenObjectAudioIamfConfig.cmake"
    INSTALL_DESTINATION "${ooa_iamf_package_dir}"
    PATH_VARS ooa_iamf_notice_dir)
write_basic_package_version_file("${PROJECT_BINARY_DIR}/OpenObjectAudioIamfConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}" COMPATIBILITY ExactVersion)

install(TARGETS ooa_iamf_shared EXPORT OpenObjectAudioIamfTargets
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT OpenObjectAudioIamf
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT OpenObjectAudioIamf
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT OpenObjectAudioIamf)
install(FILES include/ooa/iamf_reader.hpp include/ooa/iamf_mp4.hpp include/ooa/oar_renderer.hpp include/ooa/cpp_export.hpp
    include/ooa/scene.hpp include/ooa/scene_frame.hpp include/ooa/speaker_layout.hpp
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ooa" COMPONENT OpenObjectAudioIamf)
install(EXPORT OpenObjectAudioIamfTargets NAMESPACE OpenObjectAudioIamf::
    DESTINATION "${ooa_iamf_package_dir}" COMPONENT OpenObjectAudioIamf)
install(FILES "${PROJECT_BINARY_DIR}/OpenObjectAudioIamfConfig.cmake"
    "${PROJECT_BINARY_DIR}/OpenObjectAudioIamfConfigVersion.cmake"
    DESTINATION "${ooa_iamf_package_dir}" COMPONENT OpenObjectAudioIamf)

install(FILES "${PROJECT_SOURCE_DIR}/LICENSE"
    DESTINATION "${ooa_iamf_notice_dir}/OpenObjectAudio" COMPONENT OpenObjectAudioIamf)
foreach(component IN ITEMS oar iamf)
    string(TOUPPER "${component}" upper)
    install(DIRECTORY "${OOA_${upper}_PREFIX}/share/licenses/"
        DESTINATION "${ooa_iamf_notice_dir}/${component}" COMPONENT OpenObjectAudioIamf)
    install(DIRECTORY "${OOA_${upper}_PREFIX}/share/ooa-${component}/"
        DESTINATION "${ooa_iamf_notice_dir}/${component}" COMPONENT OpenObjectAudioIamf)
    install(FILES "${OOA_${upper}_PREFIX}/ooa-${component}.json"
        DESTINATION "${ooa_iamf_notice_dir}/${component}" COMPONENT OpenObjectAudioIamf)
endforeach()
# libiamf decodes AAC-LC with the SDK's FFmpeg, which this library links too.
if("mp4a" IN_LIST ooa_iamf_codecs)
    set(entry "{}")
    foreach(key IN ITEMS release source archive_sha256 FFMPEG_LICENSE)
        string(JSON value GET "${ooa_backend_manifest}" ${key})
        string(JSON entry SET "${entry}" ${key} "\"${value}\"")
    endforeach()
    set(hashes "{}")
    foreach(name IN ITEMS "${ooa_ffmpeg_prefix}avcodec${ooa_ffmpeg_suffix}" "${ooa_ffmpeg_prefix}avutil${ooa_ffmpeg_suffix}")
        string(JSON value GET "${ooa_backend_manifest}" sha256 "${name}")
        string(JSON hashes SET "${hashes}" "${name}" "\"${value}\"")
    endforeach()
    string(JSON entry SET "${entry}" sha256 "${hashes}")
    file(GENERATE OUTPUT "${PROJECT_BINARY_DIR}/ooa-iamf-ffmpeg.json" CONTENT "${entry}\n")
    install(FILES "${PROJECT_BINARY_DIR}/ooa-iamf-ffmpeg.json"
        DESTINATION "${ooa_iamf_notice_dir}/ffmpeg" RENAME ffmpeg.json COMPONENT OpenObjectAudioIamf)
    install(FILES "${OOA_FFMPEG_PREFIX}/COPYING.LGPLv2.1"
        DESTINATION "${ooa_iamf_notice_dir}/ffmpeg" COMPONENT OpenObjectAudioIamf)
endif()
