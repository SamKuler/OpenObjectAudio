# These sources need the SDK export annotations. The core and C shared
# library compile their existing copies with those annotations disabled.
add_library(ooa_adm_shared SHARED
    src/adm/reader.cpp
    src/adm/matrix_pcm.cpp
    src/adm/serial.cpp
    src/adm/serial_receiver.cpp
    src/adm/writer.cpp
    ${ooa_renderer_sources}
    src/scene.cpp
    src/scene_frame.cpp
    src/speaker_layout.cpp
)
target_compile_features(ooa_adm_shared PUBLIC cxx_std_20)
target_compile_definitions(ooa_adm_shared PRIVATE OOA_ADM_CPP_BUILD INTERFACE OOA_ADM_CPP_USE)
target_include_directories(ooa_adm_shared PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(ooa_adm_shared PRIVATE ooa_adm_timeline ooa_bw64_source ooa_libear ooa_psr_options)
target_include_directories(ooa_adm_shared SYSTEM PRIVATE "${ooa_bw64_include}")
set_target_properties(ooa_adm_shared PROPERTIES
    OUTPUT_NAME ooa_adm
    EXPORT_NAME adm
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION}
    CXX_EXTENSIONS OFF
    NO_SYSTEM_FROM_IMPORTED ON
)

# Combine default-hidden first-party compilation with a linker boundary for
# static backends. Their symbols remain local even in an interposing process.
if(APPLE)
    set(ooa_adm_exports "${CMAKE_CURRENT_LIST_DIR}/ooa-adm.exports")
    target_link_options(ooa_adm_shared PRIVATE "LINKER:-exported_symbols_list,${ooa_adm_exports}")
    set_property(TARGET ooa_adm_shared APPEND PROPERTY LINK_DEPENDS "${ooa_adm_exports}")
elseif(UNIX)
    set(ooa_adm_exports "${CMAKE_CURRENT_LIST_DIR}/ooa-adm.map")
    target_link_options(ooa_adm_shared PRIVATE
        "LINKER:--exclude-libs,ALL"
        "LINKER:--version-script=${ooa_adm_exports}")
    set_property(TARGET ooa_adm_shared APPEND PROPERTY LINK_DEPENDS "${ooa_adm_exports}")
endif()

include(CMakePackageConfigHelpers)
set(ooa_adm_package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/OpenObjectAudioAdm")
set(ooa_adm_notice_dir "${CMAKE_INSTALL_DATADIR}/OpenObjectAudioAdm/licenses")
configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/OpenObjectAudioAdmConfig.cmake.in"
    "${PROJECT_BINARY_DIR}/OpenObjectAudioAdmConfig.cmake"
    INSTALL_DESTINATION "${ooa_adm_package_dir}"
    PATH_VARS ooa_adm_notice_dir)
write_basic_package_version_file("${PROJECT_BINARY_DIR}/OpenObjectAudioAdmConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}" COMPATIBILITY ExactVersion)

install(TARGETS ooa_adm_shared EXPORT OpenObjectAudioAdmTargets
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT OpenObjectAudioAdm
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT OpenObjectAudioAdm
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT OpenObjectAudioAdm)
install(FILES include/ooa/adm_reader.hpp include/ooa/adm_serial.hpp include/ooa/adm_writer.hpp include/ooa/cpp_export.hpp include/ooa/renderer.hpp
    include/ooa/scene.hpp include/ooa/scene_frame.hpp include/ooa/speaker_layout.hpp
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ooa" COMPONENT OpenObjectAudioAdm)
install(EXPORT OpenObjectAudioAdmTargets NAMESPACE OpenObjectAudioAdm::
    DESTINATION "${ooa_adm_package_dir}" COMPONENT OpenObjectAudioAdm)
install(FILES "${PROJECT_BINARY_DIR}/OpenObjectAudioAdmConfig.cmake"
    "${PROJECT_BINARY_DIR}/OpenObjectAudioAdmConfigVersion.cmake"
    DESTINATION "${ooa_adm_package_dir}" COMPONENT OpenObjectAudioAdm)

install(FILES "${PROJECT_SOURCE_DIR}/LICENSE"
    DESTINATION "${ooa_adm_notice_dir}/OpenObjectAudio" COMPONENT OpenObjectAudioAdm)
install(DIRECTORY "${OOA_ADM_PREFIX}/share/licenses/"
    DESTINATION "${ooa_adm_notice_dir}/adm" COMPONENT OpenObjectAudioAdm)
install(FILES "${ooa_adm_pin}" "${ooa_adm_artifacts}"
    "${PROJECT_SOURCE_DIR}/third_party/adm/libadm-dom-bridge.patch"
    DESTINATION "${ooa_adm_notice_dir}/adm" COMPONENT OpenObjectAudioAdm)
install(DIRECTORY "${OOA_BW64_PREFIX}/share/licenses/ooa/libbw64/"
    DESTINATION "${ooa_adm_notice_dir}/libbw64" COMPONENT OpenObjectAudioAdm)
install(FILES "${ooa_bw64_receipt}" "${ooa_bw64_patch}"
    DESTINATION "${ooa_adm_notice_dir}/libbw64" COMPONENT OpenObjectAudioAdm)
if(TARGET ooa_zlib)
    install(FILES "${OOA_ZLIB_PREFIX}/share/licenses/zlib/LICENSE" "${ooa_zlib_receipt}"
        DESTINATION "${ooa_adm_notice_dir}/zlib" COMPONENT OpenObjectAudioAdm)
endif()
install(DIRECTORY "${OOA_LIBEAR_PREFIX}/share/licenses/"
    DESTINATION "${ooa_adm_notice_dir}/libear" COMPONENT OpenObjectAudioAdm)
install(FILES "${ooa_libear_pin_file}" ${ooa_libear_patches}
    DESTINATION "${ooa_adm_notice_dir}/libear" COMPONENT OpenObjectAudioAdm)
string(JSON ooa_adm_ear_sha GET "${ooa_libear_build}" sha256 "${ooa_libear_archive}")
string(JSON ooa_adm_ear_receipt SET "${ooa_libear_pin}" linked_archive_sha256 "\"${ooa_adm_ear_sha}\"")
file(CONFIGURE OUTPUT "${PROJECT_BINARY_DIR}/ooa-adm-libear.json" CONTENT "${ooa_adm_ear_receipt}\n")
install(FILES "${PROJECT_BINARY_DIR}/ooa-adm-libear.json"
    DESTINATION "${ooa_adm_notice_dir}/libear" COMPONENT OpenObjectAudioAdm)
