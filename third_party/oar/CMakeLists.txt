cmake_minimum_required(VERSION 3.28)
project(ooa_oar_dependencies LANGUAGES C CXX)
include(FetchContent)

# Static OAR with its binaural renderer (OBR) for the private OOA IAMF/OAR
# modules. Every source is a local archive pinned in pinned.json; nothing is
# downloaded.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Under UBSan GCC rejects constant expressions in Abseil's hash containers
# ("... is not a constant expression"). The C++ parts (Abseil, OBR) keep ASan
# without UBSan; liboar's C sources keep both.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_FLAGS MATCHES "-fsanitize=[^ ]*undefined")
    string(APPEND CMAKE_CXX_FLAGS " -fno-sanitize=undefined")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(CMAKE_INSTALL_LIBDIR lib CACHE PATH "" FORCE)
set(OAR_ARCHIVE "" CACHE FILEPATH "Local pinned liboar archive")
set(ABSEIL_ARCHIVE "" CACHE FILEPATH "Local pinned Abseil archive")
set(GOOGLETEST_ARCHIVE "" CACHE FILEPATH "Local pinned GoogleTest archive")
set(PFFFT_ARCHIVE "" CACHE FILEPATH "Local pinned PFFFT tar")
set(EIGEN_ARCHIVE "" CACHE FILEPATH "Local pinned Eigen archive (the libear pin)")
include("${CMAKE_CURRENT_LIST_DIR}/../OOAReleasePaths.cmake")
ooa_release_paths()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json")

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json" pin)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../libear/pinned.json" ear_pin)
string(JSON oar_sha GET "${pin}" archive_sha256)
string(JSON oar_root GET "${pin}" archive_root)
foreach(dep IN ITEMS abseil googletest pffft)
    string(JSON ${dep}_sha GET "${pin}" dependencies ${dep} archive_sha256)
endforeach()
string(JSON eigen_sha GET "${ear_pin}" dependencies eigen archive_sha256)
# The receipt carries Eigen's full record, so an installed prefix or SDK names
# its version, source and digest without the source tree's libear pin.
string(JSON eigen_record GET "${ear_pin}" dependencies eigen)
string(JSON eigen_record SET "${eigen_record}" pinned_in "\"third_party/libear/pinned.json\"")
string(JSON eigen_record SET "${eigen_record}" use "\"header-only inside the binaural renderer, compiled with EIGEN_MPL2_ONLY\"")
# Relative to the licence directory: share/licenses here, licenses/oar in the IAMF SDK.
string(JSON eigen_record SET "${eigen_record}" installed_licenses "[\"eigen/COPYING.MPL2\", \"eigen/COPYING.README\"]")
foreach(input IN ITEMS OAR ABSEIL GOOGLETEST PFFFT EIGEN)
    if(NOT EXISTS "${${input}_ARCHIVE}")
        message(FATAL_ERROR "Supply the local ${input}_ARCHIVE")
    endif()
endforeach()

# vector_reset() passes a null pointer to memset for an empty vector
# (undefined behaviour reported by UBSan); the pinned patch guards it.
set(patch "${CMAKE_CURRENT_SOURCE_DIR}/null-vector-reset.patch")
file(SHA256 "${patch}" patch_sha)
string(JSON expected GET "${pin}" patches_sha256 null-vector-reset.patch)
if(NOT patch_sha STREQUAL expected)
    message(FATAL_ERROR "null-vector-reset.patch differs from pinned.json")
endif()
find_package(Git REQUIRED)
string(SUBSTRING "${patch_sha}" 0 16 patch_id)

# OBR declares these names with Git sources. The first declaration of a name
# wins, so its later FetchContent calls resolve to the pinned archives.
# Abseil is a top-level project so its install exports the libraries OBR uses.
# GoogleTest only satisfies OBR's test-helper declarations and is not built.
# Eigen is header-only inside OBR; its own CMake (headers, tests) is not run.
FetchContent_Declare(absl URL "${ABSEIL_ARCHIVE}" URL_HASH SHA256=${abseil_sha})
FetchContent_Declare(googletest URL "${GOOGLETEST_ARCHIVE}" URL_HASH SHA256=${googletest_sha} EXCLUDE_FROM_ALL)
FetchContent_Declare(eigen URL "${EIGEN_ARCHIVE}" URL_HASH SHA256=${eigen_sha} SOURCE_SUBDIR ooa-headers-only)
FetchContent_Declare(pffft URL "${PFFFT_ARCHIVE}" URL_HASH SHA256=${pffft_sha})
# OBR's unit tests stay out of the build; the libraries are built explicitly.
FetchContent_Declare(oar URL "${OAR_ARCHIVE}" URL_HASH SHA256=${oar_sha} EXCLUDE_FROM_ALL
    SOURCE_DIR "${CMAKE_BINARY_DIR}/oar-${patch_id}"
    PATCH_COMMAND "${GIT_EXECUTABLE}" apply --whitespace=nowarn "${patch}")

set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
set(ABSL_ENABLE_INSTALL ON CACHE BOOL "" FORCE)
set(ABSL_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(OAR_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OAR_ENABLE_BINAURALIZER ON CACHE BOOL "" FORCE)
set(OAR_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(absl googletest eigen pffft)
add_library(eigen INTERFACE)
target_include_directories(eigen INTERFACE "${eigen_SOURCE_DIR}")
target_compile_definitions(eigen INTERFACE EIGEN_MPL2_ONLY)
FetchContent_MakeAvailable(oar)
add_custom_target(ooa_oar ALL)
add_dependencies(ooa_oar oar obr_capi obr pffft)

# An excluded subproject's own install rules do not run, so the libraries and
# public headers are installed here. libiamf also builds against liboar's
# common containers and peak limiter, whose headers go to include/oar/internal.
install(TARGETS oar obr_capi obr pffft ARCHIVE DESTINATION lib)
install(DIRECTORY "${oar_SOURCE_DIR}/include/" DESTINATION include/oar FILES_MATCHING PATTERN "*.h")
install(DIRECTORY "${oar_SOURCE_DIR}/src/common/" "${oar_SOURCE_DIR}/src/limiter/"
    DESTINATION include/oar/internal FILES_MATCHING PATTERN "*.h")
# The IAMF mixer reuses the pinned OBR encoder, rotator, filters and FFT.
# These headers stay in the private build prefix, with the same Eigen as OBR.
set(obr_headers "${oar_SOURCE_DIR}/src/renderer/obr/obr_capi/obr/obr")
install(DIRECTORY "${obr_headers}/ambisonic_encoder" "${obr_headers}/ambisonic_rotator"
    "${obr_headers}/audio_buffer" "${obr_headers}/common"
    DESTINATION include/oar/internal/obr FILES_MATCHING PATTERN "*.h")
install(FILES "${obr_headers}/renderer/audio_element_config.h" "${obr_headers}/renderer/audio_element_type.h"
    "${obr_headers}/renderer/input_channel_config.h" "${obr_headers}/renderer/loudspeaker_layouts.h"
    DESTINATION include/oar/internal/obr/renderer)
install(FILES "${obr_headers}/ambisonic_binaural_decoder/fft_manager.h"
    "${obr_headers}/ambisonic_binaural_decoder/resampler.h" "${obr_headers}/ambisonic_binaural_decoder/wav.h"
    "${obr_headers}/ambisonic_binaural_decoder/sh_hrir_creator.h"
    DESTINATION include/oar/internal/obr/ambisonic_binaural_decoder)
install(FILES "${oar_SOURCE_DIR}/src/renderer/audio_renderer_api.h"
    "${oar_SOURCE_DIR}/src/renderer/audio_renderer_base.h" "${oar_SOURCE_DIR}/src/renderer/renderer_library_api.h"
    "${oar_SOURCE_DIR}/src/oar_utils.h" "${pffft_SOURCE_DIR}/pffft.h" DESTINATION include/oar/internal)
install(DIRECTORY "${eigen_SOURCE_DIR}/Eigen" DESTINATION include/oar/internal)
install(FILES "${oar_SOURCE_DIR}/LICENSE" "${oar_SOURCE_DIR}/PATENTS" DESTINATION share/licenses/oar)
install(FILES "${absl_SOURCE_DIR}/LICENSE" DESTINATION share/licenses/abseil)
install(FILES "${pffft_SOURCE_DIR}/pffft.h" DESTINATION share/licenses/pffft RENAME LICENSE-header.h)
install(FILES "${eigen_SOURCE_DIR}/COPYING.MPL2" "${eigen_SOURCE_DIR}/COPYING.README" DESTINATION share/licenses/eigen)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/pinned.json" "${patch}" DESTINATION share/ooa-oar)
configure_file(receipt.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/receipt.cmake" @ONLY)
install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/receipt.cmake")
