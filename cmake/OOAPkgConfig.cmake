# Installed C libraries. Resolve the prefix from the .pc location, including
# lib/<multiarch>/pkgconfig on Debian and relocatable SDKs on macOS.
function(ooa_pkg_config module target library description requires)
    get_target_property(version ${target} VERSION)
    file(RELATIVE_PATH to_prefix "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig" "${CMAKE_INSTALL_PREFIX}")
    string(REGEX REPLACE "/$" "" to_prefix "${to_prefix}")
    file(RELATIVE_PATH to_lib "${CMAKE_INSTALL_PREFIX}" "${CMAKE_INSTALL_FULL_LIBDIR}")
    file(RELATIVE_PATH to_include "${CMAKE_INSTALL_PREFIX}" "${CMAKE_INSTALL_FULL_INCLUDEDIR}")
    configure_file(cmake/ooa.pc.in "${module}.pc" @ONLY)
    install(FILES "${PROJECT_BINARY_DIR}/${module}.pc"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig" ${ARGN})
endfunction()

if(UNIX)
    ooa_pkg_config(libooa ooa_shared ooa "OpenObjectAudio decoding and rendering" "")
    if(TARGET ooa_io)
        ooa_pkg_config(libooa-io ooa_io ooa_io "OpenObjectAudio file I/O" "libooa = ${PROJECT_VERSION}")
    endif()
    if(TARGET ooa_transport_host)
        ooa_pkg_config(libooa-transport ooa_transport_host ooa_transport_host "OpenObjectAudio transport" ""
            COMPONENT transport EXCLUDE_FROM_ALL)
    endif()
endif()
