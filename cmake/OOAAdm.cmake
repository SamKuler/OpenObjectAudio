set(ooa_adm_pin "${PROJECT_SOURCE_DIR}/third_party/adm/pinned.json")
set(ooa_adm_receipt "${OOA_ADM_PREFIX}/share/ooa-adm/pinned.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_adm_pin}" "${ooa_adm_receipt}")
file(SHA256 "${ooa_adm_pin}" ooa_adm_expected)
file(SHA256 "${ooa_adm_receipt}" ooa_adm_installed)
if(NOT ooa_adm_expected STREQUAL ooa_adm_installed)
    message(FATAL_ERROR "OOA_ADM_PREFIX differs from the pinned ADM/Expat recipe")
endif()
set(ooa_adm_artifacts "${OOA_ADM_PREFIX}/share/ooa-adm/artifacts.json")
file(READ "${ooa_adm_artifacts}" ooa_adm_hashes)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ooa_adm_artifacts}")
foreach(path IN ITEMS
        "lib/${CMAKE_STATIC_LIBRARY_PREFIX}adm${CMAKE_STATIC_LIBRARY_SUFFIX}"
        "lib/${CMAKE_STATIC_LIBRARY_PREFIX}expat${CMAKE_STATIC_LIBRARY_SUFFIX}"
        include/expat.h include/rapidxml/rapidxml.hpp include/adm/private/xml_parser.hpp
        include/adm/private/rapidxml_utils.hpp include/adm/private/rapidxml_formatter.hpp
        include/boost/version.hpp include/boost/locale/utf.hpp
        include/boost/rational.hpp include/boost/multiprecision/cpp_int.hpp
        include/boost/charconv/detail/fast_float/fast_float.hpp)
    file(SHA256 "${OOA_ADM_PREFIX}/${path}" digest)
    string(JSON recorded GET "${ooa_adm_hashes}" "${path}")
    if(NOT recorded STREQUAL digest)
        message(FATAL_ERROR "OOA ADM artifact differs from its receipt: ${path}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${OOA_ADM_PREFIX}/${path}")
endforeach()
add_library(ooa_adm_document STATIC
    src/adm/document.cpp src/adm/xml_frontend.cpp src/adm/source_time.cpp)
target_compile_features(ooa_adm_document PUBLIC cxx_std_20)
set_target_properties(ooa_adm_document PROPERTIES CXX_EXTENSIONS OFF)
target_include_directories(ooa_adm_document PUBLIC "${OOA_ADM_PREFIX}/include" "${PROJECT_SOURCE_DIR}/src/adm")
target_link_libraries(ooa_adm_document PRIVATE
    "${OOA_ADM_PREFIX}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}adm${CMAKE_STATIC_LIBRARY_SUFFIX}"
    "${OOA_ADM_PREFIX}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}expat${CMAKE_STATIC_LIBRARY_SUFFIX}"
    ${CMAKE_DL_LIBS})
target_compile_definitions(ooa_adm_document PRIVATE XML_STATIC)
if(BUILD_TESTING)
    add_executable(ooa_adm_xml_tests tests/adm_xml_tests.cpp)
    target_link_libraries(ooa_adm_xml_tests PRIVATE ooa_adm_document Threads::Threads)
    add_test(NAME ooa.adm_xml COMMAND ooa_adm_xml_tests)
endif()
