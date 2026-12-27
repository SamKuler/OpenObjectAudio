cmake_minimum_required(VERSION 3.20)
project(OpenObjectAudioExamples LANGUAGES C)

file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../VERSION" ooa_version)
find_package(OpenObjectAudio ${ooa_version} EXACT CONFIG REQUIRED)
option(OOA_COPY_RUNTIME_DLLS "Copy the SDK DLL beside each Windows example" ON)

function(copy_dll target)
    # Windows finds DLLs beside the program; elsewhere the build RPATH names the SDK's library directory.
    if(WIN32 AND OOA_COPY_RUNTIME_DLLS AND NOT CMAKE_VERSION VERSION_LESS 3.21)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different $<TARGET_RUNTIME_DLLS:${target}>
                "$<TARGET_FILE_DIR:${target}>"
            COMMAND_EXPAND_LISTS)
    endif()
endfunction()

foreach(example IN ITEMS capabilities decode render iamf_player truehd dts)
    add_executable(ooa_c_${example} c_${example}.c)
    target_compile_features(ooa_c_${example} PRIVATE c_std_11)
    set_target_properties(ooa_c_${example} PROPERTIES C_EXTENSIONS OFF)
    target_link_libraries(ooa_c_${example} PRIVATE OOA::ooa)
    copy_dll(ooa_c_${example})
endforeach()

target_link_libraries(ooa_c_capabilities PRIVATE ${CMAKE_DL_LIBS})

option(OOA_BUILD_PLAYOUT_EXAMPLE "Build the C++20 DTS-UHD PCM playout example" OFF)
if(OOA_BUILD_PLAYOUT_EXAMPLE)
    enable_language(CXX)
    find_package(Threads REQUIRED)
    add_executable(ooa_dts_psr_playout dts_playout.cpp)
    target_compile_features(ooa_dts_psr_playout PRIVATE cxx_std_20)
    set_target_properties(ooa_dts_psr_playout PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(ooa_dts_psr_playout PRIVATE OOA::ooa Threads::Threads)
    copy_dll(ooa_dts_psr_playout)
endif()
