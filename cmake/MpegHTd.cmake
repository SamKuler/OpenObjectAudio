# SPDX-License-Identifier: Apache-2.0
# Only the local C and header files, CMake entry point and notices are
# needed. Verify the sources before evaluating any dependency build logic.
function(ooa_mpegh_td_backend)
    set(pin f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8)
    set(root "${CMAKE_CURRENT_BINARY_DIR}/libmpegh-${pin}")
    set(source "${OOA_MPEGH_TD_SOURCE}")
    file(GLOB_RECURSE files RELATIVE "${source}" "${source}/decoder/*.h" "${source}/decoder/*.c"
        "${source}/test/*.h" "${source}/test/*.c")
    list(APPEND files CMakeLists.txt LICENSE LICENSE2 README.md)
    list(SORT files)
    set(hashes "")
    foreach(name IN LISTS files)
        file(SHA256 "${source}/${name}" digest)
        string(APPEND hashes "${name}:${digest}\n")
    endforeach()
    string(SHA256 manifest "${hashes}")
    if(NOT manifest STREQUAL "d89e88c38795bffa19bd3ba901d069cf734e89624cef5d80ad7afb7385844954")
        message(FATAL_ERROR "Expected libmpegh ${pin}, with unchanged source, headers and licenses")
    endif()
    foreach(name IN LISTS files)
        configure_file("${source}/${name}" "${root}/${name}" COPYONLY)
    endforeach()

    # The API object and the memory table both store pointers. The upstream
    # allocator advances to the next multiple even for an aligned input.
    set(api "${root}/decoder/impeghd_api.c")
    file(READ "${api}" code)
    string(REPLACE "_size, 4);" "_size, 8);" code "${code}")
    string(REPLACE "malloc_count] & 3)" "malloc_count] & 7)" code "${code}")
    string(REPLACE "4 - pstr_output_config->ui_rem" "8 - pstr_output_config->ui_rem" code "${code}")
    file(WRITE "${api}" "${code}")

    # Keep full-band scratch null in both narrow-band ACELP and TCX calls.
    set(lpc "${root}/decoder/ia_core_coder_lpc.c")
    file(READ "${lpc}" code)
    string(REPLACE "&synth_fb[k *" "synth_fb == NULL ? NULL : &synth_fb[k *" code "${code}")
    file(WRITE "${lpc}" "${code}")

    # Assemble Huffman lookahead words with unsigned shifts.
    foreach(source IN ITEMS bitbuffer spectrum_dec env_extr)
        set(path "${root}/decoder/ia_core_coder_${source}.c")
        file(READ "${path}" code)
        string(REPLACE "*ptr_read_word <<" "(UWORD32)*ptr_read_word <<" code "${code}")
        string(REPLACE "read_word1 = read_word <<" "read_word1 = (UWORD32)read_word <<" code "${code}")
        string(REPLACE "inp = inp <<" "inp = (UWORD32)inp <<" code "${code}")
        file(WRITE "${path}" "${code}")
    endforeach()

    # The two history loops run only while idx1 is inside the delay line.
    set(resampler "${root}/decoder/impeghd_resampler.c")
    file(READ "${resampler}" code)
    string(REPLACE "ptr_delay = &pstr_resampler" "ptr_delay = idx1 >= RESAMPLE_DELAY ? NULL : &pstr_resampler"
        code "${code}")
    file(WRITE "${resampler}" "${code}")

    if(CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
        set(PLAT_PATH "${root}/decoder/armv8")
    endif()
    add_subdirectory("${root}" libmpegh-build EXCLUDE_FROM_ALL)
endfunction()

ooa_mpegh_td_backend()
ooa_stream_module(mpegh_td src/mpegh/td.cpp)
target_link_libraries(ooa_mpegh_td PUBLIC ooa_mhas PRIVATE ia_mpeghd_lib)
add_executable(ooa_mpegh_td_decode tools/ooa_mpegh_td.cpp)
target_link_libraries(ooa_mpegh_td_decode PRIVATE ooa_mpegh_td)
