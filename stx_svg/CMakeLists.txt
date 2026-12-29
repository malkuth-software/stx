cmake_minimum_required(VERSION 3.24)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(stx_svg VERSION 1.0.0 LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(STX_SVG_TESTS_DEFAULT ON)
else()
    set(STX_SVG_TESTS_DEFAULT ${STX_BUILD_TESTS})
endif()
option(STX_SVG_TESTS "Build the SVG reader tests" ${STX_SVG_TESTS_DEFAULT})
option(STX_SVG_INSTALL "Install stx_svg and export its package" ON)

# stx_svg's only dependency: STXlib (stxlib::xml, stxlib::path_data, the
# number reader and math, all in stxlib::algorithms). Inside the stx build
# the target exists; a standalone build finds an installed STXlib.
if(NOT TARGET stxlib::algorithms)
    find_package(stxlib CONFIG REQUIRED)
endif()

set(_stx_svg_warnings "")
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    set(_stx_svg_warnings -Wall -Wextra -Wpedantic -Wconversion -Wshadow -ffp-contract=off)
elseif(MSVC)
    set(_stx_svg_warnings /W4)
endif()

set(_stx_svg_sources src/drawing.cpp src/values.cpp src/style.cpp src/reader.cpp src/pack.cpp)

add_library(stx_svg STATIC ${_stx_svg_sources})
add_library(stx_svg::stx_svg ALIAS stx_svg)
target_compile_features(stx_svg PUBLIC cxx_std_20)
set_target_properties(stx_svg PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(stx_svg
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(stx_svg PRIVATE stxlib::algorithms)
target_compile_options(stx_svg PRIVATE ${_stx_svg_warnings})

# The reader's objects again, for a consumer that compiles them into its own
# static library instead of linking (and exporting) this one: GUI.Forms Core.
add_library(stx_svg_objects OBJECT ${_stx_svg_sources})
target_compile_features(stx_svg_objects PUBLIC cxx_std_20)
set_target_properties(stx_svg_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(stx_svg_objects
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(stx_svg_objects PRIVATE stxlib::algorithms)
target_compile_options(stx_svg_objects PRIVATE ${_stx_svg_warnings})

# The pack tool a build runs over its SVG files (include/stx_svg/pack.hpp).
add_executable(stx_svg_pack_tool tools/svg_pack.cpp)
add_executable(stx_svg::pack_tool ALIAS stx_svg_pack_tool)
set_target_properties(stx_svg_pack_tool PROPERTIES OUTPUT_NAME stx_svg_pack EXPORT_NAME pack_tool)
target_link_libraries(stx_svg_pack_tool PRIVATE stx_svg stxlib::algorithms)
target_compile_options(stx_svg_pack_tool PRIVATE ${_stx_svg_warnings})

if(STX_SVG_TESTS)
    enable_testing()
    add_executable(stx_svg_tests tests/svg_reader_tests.cpp)
    target_link_libraries(stx_svg_tests PRIVATE stx_svg stxlib::algorithms)
    target_compile_options(stx_svg_tests PRIVATE ${_stx_svg_warnings})
    add_test(NAME stx_svg_tests COMMAND stx_svg_tests)
    # The corpus's drawing bytes against digests recorded once and checked in:
    # the same on every architecture. Until the file is recorded
    # (stx_svg_tests --record tests/svg_corpus_digests.txt) there is no entry.
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/svg_corpus_digests.txt)
        add_test(NAME stx_svg_corpus_digests COMMAND stx_svg_tests --digests
                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/svg_corpus_digests.txt)
    endif()
    add_executable(stx_svg_read_fuzz_tests fuzz/svg_read_fuzz.cpp)
    target_link_libraries(stx_svg_read_fuzz_tests PRIVATE stx_svg stxlib::algorithms)
    target_compile_definitions(stx_svg_read_fuzz_tests PRIVATE STX_SVG_FUZZ_STANDALONE=1)
    add_test(NAME stx_svg_read_fuzz_tests COMMAND stx_svg_read_fuzz_tests)
endif()

if(STX_SVG_INSTALL)
    install(TARGETS stx_svg stx_svg_pack_tool EXPORT stx_svgTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(EXPORT stx_svgTargets NAMESPACE stx_svg::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_svg)
    configure_package_config_file(cmake/stx_svgConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/stx_svgConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_svg)
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/stx_svgConfigVersion.cmake
        VERSION 1.0.0 COMPATIBILITY SameMajorVersion)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/stx_svgConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/stx_svgConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_svg)
    install(FILES LICENSE PROVENANCE.md DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/stx_svg)
endif()
