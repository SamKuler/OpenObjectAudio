cmake_minimum_required(VERSION 3.28)
project(ooa_iamf_dependencies LANGUAGES C)
include(FetchContent)

# Static libiamf for the private OOA IAMF adapter. The pinned archive holds
# libiamf's code/ directory; this recipe compiles it against the liboar prefix
# from third_party/oar instead of libiamf's own OAR submodule, so one OAR is
# linked. Besides LPCM (ipcm), libiamf decodes Opus with the pinned libopus
# and FLAC with the pinned libFLAC, both built here from their release
# archives. With FFMPEG_PREFIX it also decodes AAC-LC, with the AAC decoder of
# that FFmpeg prefix (tools/build_ffmpeg_backend.py), which the consumer links
# after libiamf; without it AAC stays disabled.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_INSTALL_LIBDIR lib CACHE PATH "" FORCE)
set(IAMF_ARCHIVE "" CACHE FILEPATH "Local pinned libiamf code/ tar")
set(OAR_PREFIX "" CACHE PATH "Prefix built by third_party/oar")
set(OPUS_ARCHIVE "" CACHE FILEPATH "Local pinned libopus release archive")
set(FLAC_ARCHIVE "" CACHE FILEPATH "Local pinned libFLAC release archive")
set(FFMPEG_PREFIX "" CACHE PATH "Optional prefix built by tools/build_ffmpeg_backend.py: decode AAC-LC with its AAC decoder")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json")

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json" pin)
string(JSON iamf_sha GET "${pin}" archive_sha256)
string(JSON oar_commit GET "${pin}" oar_commit)
string(JSON opus_sha GET "${pin}" dependencies opus archive_sha256)
string(JSON flac_sha GET "${pin}" dependencies flac archive_sha256)
if(NOT EXISTS "${IAMF_ARCHIVE}" OR NOT EXISTS "${OPUS_ARCHIVE}" OR NOT EXISTS "${FLAC_ARCHIVE}")
    message(FATAL_ERROR "Supply the local IAMF_ARCHIVE, OPUS_ARCHIVE and FLAC_ARCHIVE")
endif()
if(NOT EXISTS "${OAR_PREFIX}/ooa-oar.json")
    message(FATAL_ERROR "OAR_PREFIX must be a prefix installed by third_party/oar")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${OAR_PREFIX}/ooa-oar.json")
file(READ "${OAR_PREFIX}/ooa-oar.json" oar_receipt)
string(JSON oar_prefix_commit GET "${oar_receipt}" commit)
if(NOT oar_prefix_commit STREQUAL oar_commit)
    message(FATAL_ERROR "libiamf 2.0.1 builds against OAR ${oar_commit}, the prefix has ${oar_prefix_commit}")
endif()
file(SHA256 "${OAR_PREFIX}/ooa-oar.json" oar_receipt_sha)
set(ffmpeg_receipt_sha "")
if(FFMPEG_PREFIX)
    set(ffmpeg_receipt "${FFMPEG_PREFIX}/ooa-backend.json")
    if(NOT EXISTS "${ffmpeg_receipt}")
        message(FATAL_ERROR "FFMPEG_PREFIX must be a prefix built by tools/build_ffmpeg_backend.py")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ffmpeg_receipt}")
    file(READ "${ffmpeg_receipt}" ffmpeg_backend)
    string(JSON ffmpeg_release GET "${ffmpeg_backend}" release)
    string(JSON ffmpeg_configure GET "${ffmpeg_backend}" configure)
    if(NOT ffmpeg_release STREQUAL "ffmpeg-9.0.2" OR NOT ffmpeg_configure MATCHES "\"--enable-decoder=aac\"")
        message(FATAL_ERROR "FFMPEG_PREFIX needs FFmpeg 9.0.2 built with its AAC decoder")
    endif()
    file(SHA256 "${ffmpeg_receipt}" ffmpeg_receipt_sha)
endif()
# observer.patch exposes the selected presentation's elements before
# rendering; flac-bounds.patch keeps libiamf's FLAC wrapper within its buffers;
# scalable-layers.patch selects a layer by layout component coverage and
# applies output gain and recon gain according to the selected layer;
# aac-ffmpeg.patch decodes AAC-LC with FFmpeg's AAC decoder instead of
# fdk-aac (its sources compile only with CONFIG_AAC_CODEC).
set(patches "${CMAKE_CURRENT_SOURCE_DIR}/observer.patch" "${CMAKE_CURRENT_SOURCE_DIR}/flac-bounds.patch"
    "${CMAKE_CURRENT_SOURCE_DIR}/scalable-layers.patch" "${CMAKE_CURRENT_SOURCE_DIR}/aac-ffmpeg.patch")
set(patch_shas "")
foreach(patch IN LISTS patches)
    get_filename_component(patch_name "${patch}" NAME)
    file(SHA256 "${patch}" sha)
    string(JSON expected GET "${pin}" patches_sha256 "${patch_name}")
    if(NOT sha STREQUAL expected)
        message(FATAL_ERROR "${patch_name} differs from pinned.json")
    endif()
    string(APPEND patch_shas "${sha}")
endforeach()
string(SHA256 patch_sha "${patch_shas}")
find_package(Git REQUIRED)

# Static libopus without programs, tests or package files. Intrinsics are off,
# so every machine runs the same C code and decodes to the same samples.
foreach(option OPUS_BUILD_SHARED_LIBRARY OPUS_BUILD_TESTING OPUS_BUILD_PROGRAMS OPUS_INSTALL_PKG_CONFIG_MODULE
        OPUS_INSTALL_CMAKE_CONFIG_MODULE BUILD_TESTING)
    set(${option} OFF CACHE BOOL "" FORCE)
endforeach()
set(OPUS_DISABLE_INTRINSICS ON CACHE BOOL "" FORCE)
FetchContent_Declare(opus URL "${OPUS_ARCHIVE}" URL_HASH SHA256=${opus_sha})
FetchContent_MakeAvailable(opus)

# Static libFLAC (C library only) without Ogg, programs, tests, documents or
# package files; single-threaded and without assembly routines, so every
# machine runs the same C code. Its install rules put lib/FLAC and
# include/FLAC into the prefix.
foreach(option BUILD_CXXLIBS BUILD_PROGRAMS BUILD_EXAMPLES BUILD_DOCS INSTALL_MANPAGES INSTALL_PKGCONFIG_MODULES
        INSTALL_CMAKE_CONFIG_MODULE WITH_OGG ENABLE_MULTITHREADING WITH_ASM BUILD_SHARED_LIBS)
    set(${option} OFF CACHE BOOL "" FORCE)
endforeach()
FetchContent_Declare(flac URL "${FLAC_ARCHIVE}" URL_HASH SHA256=${flac_sha})
FetchContent_MakeAvailable(flac)

# libiamf's own CMake would fetch codecs and build its OAR submodule.
string(SUBSTRING "${patch_sha}" 0 16 patch_id)
FetchContent_Declare(libiamf URL "${IAMF_ARCHIVE}" URL_HASH SHA256=${iamf_sha} SOURCE_SUBDIR ooa-no-upstream-cmake
    SOURCE_DIR "${CMAKE_BINARY_DIR}/libiamf-${patch_id}"
    PATCH_COMMAND "${GIT_EXECUTABLE}" apply --whitespace=nowarn ${patches})
FetchContent_MakeAvailable(libiamf)
set(code "${libiamf_SOURCE_DIR}/code")
file(GLOB_RECURSE sources LIST_DIRECTORIES FALSE "${code}/src/*.c" "${code}/dep_external/src/wav/*.c")
list(SORT sources)
add_library(iamf STATIC ${sources})
set_target_properties(iamf PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_definitions(iamf PRIVATE CONFIG_OPUS_CODEC CONFIG_FLAC_CODEC)
# FLAC::FLAC carries its include directory and, as a static library, FLAC__NO_DLL.
target_link_libraries(iamf PRIVATE opus FLAC::FLAC)
if(FFMPEG_PREFIX)
    # The libavcodec and libavutil archives are the consumer's to link, after libiamf.
    target_compile_definitions(iamf PRIVATE CONFIG_AAC_CODEC)
    target_include_directories(iamf PRIVATE "${FFMPEG_PREFIX}/include")
endif()
# libiamf includes <opus/opus.h>, as libopus installs it; the source tree keeps
# the headers directly in include/.
file(GLOB opus_headers "${opus_SOURCE_DIR}/include/*.h")
file(COPY ${opus_headers} DESTINATION "${CMAKE_BINARY_DIR}/opus-include/opus")
target_include_directories(iamf PRIVATE "${CMAKE_BINARY_DIR}/opus-include")
target_include_directories(iamf PRIVATE
    "${code}/include" "${code}/dep_external/include"
    "${OAR_PREFIX}/include/oar" "${OAR_PREFIX}/include/oar/internal"
    "${code}/src/iamf_dec" "${code}/src/iamf_dec/codec" "${code}/src/iamf_dec/common" "${code}/src/iamf_dec/obu")

install(TARGETS iamf ARCHIVE DESTINATION lib)
install(FILES "${code}/include/IAMF_decoder.h" "${code}/include/IAMF_defines.h" "${code}/include/IAMF_observer.h"
    DESTINATION include/iamf)
install(FILES "${code}/LICENSE" "${code}/PATENTS" DESTINATION share/licenses/libiamf)
install(FILES "${opus_SOURCE_DIR}/COPYING" DESTINATION share/licenses/opus)
install(FILES "${flac_SOURCE_DIR}/COPYING.Xiph" DESTINATION share/licenses/flac)
install(FILES "${code}/src/iamf_dec/resample.license" DESTINATION share/licenses/libiamf RENAME speex-resampler.license)
install(FILES "${code}/dep_external/src/wav/dep_wavwriter.license" DESTINATION share/licenses/libiamf)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json" ${patches} DESTINATION share/ooa-iamf)
configure_file(receipt.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/receipt.cmake" @ONLY)
install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/receipt.cmake")
