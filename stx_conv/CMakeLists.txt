cmake_minimum_required(VERSION 3.24)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(stx_conv VERSION 1.0.4 LANGUAGES CXX)
endif()
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(STX_CONV_TESTS_DEFAULT ON)
else()
    set(STX_CONV_TESTS_DEFAULT ${GUI_FORMS_BUILD_TESTS})
endif()
option(STX_CONV_TESTS "Build deterministic algorithm tests" ${STX_CONV_TESTS_DEFAULT})
option(STX_CONV_SANITIZE "Instrument library and tests" OFF)
# The CONV surface. The 1-D plans, the image resize, the stream and the kernel
# collection moved to deprecated_code (STXC J9, "replaced by stxlib::conv");
# GUI.Forms' 3D plots draw stxlib::conv::Surface, which restates this surface
# bit for bit (stx_raster3d/tests/surface_parity.cpp compares the two).
add_library(stx_conv STATIC src/surface.cpp)
add_library(stx_conv::stx_conv ALIAS stx_conv)
target_compile_features(stx_conv PUBLIC cxx_std_20)
set_target_properties(stx_conv PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
target_include_directories(stx_conv PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(stx_conv PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow -ffp-contract=off)
endif()
if(STX_CONV_SANITIZE)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        message(FATAL_ERROR "This sanitizer configuration needs Clang or GCC")
    endif()
    # Every undefined-behaviour report stops the test, as in the repository's
    # sanitizer build (tools/ci_build.py).
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
    # The directory options reach only targets created after this point.
    target_compile_options(stx_conv PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
endif()
if(STX_CONV_TESTS)
    enable_testing()
    # CONV surfaces against the stream model's reference lines, and their
    # interpolation, closure, seam, derivative and refusal contracts.
    add_executable(stx_conv_surface tests/surface/surface.cpp)
    target_link_libraries(stx_conv_surface PRIVATE stx_conv::stx_conv)
    target_compile_options(stx_conv_surface PRIVATE $<$<CXX_COMPILER_ID:Clang,AppleClang,GNU>:-ffp-contract=off>)
    add_test(NAME stx_conv_surface COMMAND stx_conv_surface ${CMAKE_CURRENT_SOURCE_DIR}/tests/surface/line_reference.txt)
endif()
install(TARGETS stx_conv EXPORT stx_convTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT stx_convTargets NAMESPACE stx_conv:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_conv)
configure_package_config_file(cmake/stx_convConfig.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/stx_convConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_conv)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/stx_convConfigVersion.cmake
    VERSION 1.0.4 COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/stx_convConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/stx_convConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_conv)
install(FILES LICENSE PROVENANCE.md DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/stx_conv)
