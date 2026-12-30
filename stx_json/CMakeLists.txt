cmake_minimum_required(VERSION 3.24)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(stx_json VERSION 1.0.0 LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(STX_JSON_TESTS_DEFAULT ON)
else()
    set(STX_JSON_TESTS_DEFAULT ${STX_BUILD_TESTS})
endif()
option(STX_JSON_TESTS "Build the JSON reader and writer tests" ${STX_JSON_TESTS_DEFAULT})
option(STX_JSON_INSTALL "Install stx_json and export its package" ON)
option(STX_JSON_BENCH "Build stx_json_bench, the speed comparison tool (not a test)" OFF)
# JSONTestSuite (Nicolas Seriot, MIT): its test_parsing directory of y_, n_
# and i_ files. tests/json_suite_tests.cpp runs every file in it and checks
# each i_ decision recorded there. Unset, the suite test is not built.
set(STX_JSON_TEST_SUITE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JSONTestSuite/test_parsing"
    CACHE PATH "JSONTestSuite's test_parsing directory")

# stx_json's only dependency: STXlib's algorithms, which hold the JSON
# reader core (stxlib/json_tape.hpp, named in json.hpp, so the dependency is
# public) and the process-wide SIMD level that picks its kernels.
if(NOT TARGET stxlib::algorithms)
    find_package(stxlib CONFIG REQUIRED)
endif()

set(_stx_json_warnings "")
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    set(_stx_json_warnings -Wall -Wextra -Wpedantic -Wconversion -Wshadow -ffp-contract=off)
elseif(MSVC)
    set(_stx_json_warnings /W4)
endif()

set(_stx_json_sources src/reader.cpp src/document.cpp src/writer.cpp)

add_library(stx_json STATIC ${_stx_json_sources})
add_library(stx_json::stx_json ALIAS stx_json)
target_compile_features(stx_json PUBLIC cxx_std_20)
set_target_properties(stx_json PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(stx_json
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(stx_json PUBLIC stxlib::algorithms)
target_compile_options(stx_json PRIVATE ${_stx_json_warnings})

# The same objects again, for a consumer that compiles them into its own
# static library instead of linking (and exporting) this one: GUI.Forms Core.
add_library(stx_json_objects OBJECT ${_stx_json_sources})
target_compile_features(stx_json_objects PUBLIC cxx_std_20)
set_target_properties(stx_json_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(stx_json_objects
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(stx_json_objects PUBLIC stxlib::algorithms)
target_compile_options(stx_json_objects PRIVATE ${_stx_json_warnings})

if(STX_JSON_TESTS)
    enable_testing()
    # The number reader's class tests are STXlib's (stxlib_json_number_tests),
    # beside the core.
    foreach(_stx_json_test json_reader_tests json_writer_tests json_rfc8259_tests)
        add_executable(stx_${_stx_json_test} tests/${_stx_json_test}.cpp)
        target_link_libraries(stx_${_stx_json_test} PRIVATE stx_json stxlib::algorithms)
        target_include_directories(stx_${_stx_json_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(stx_${_stx_json_test} PRIVATE ${_stx_json_warnings})
        add_test(NAME stx_${_stx_json_test} COMMAND stx_${_stx_json_test})
    endforeach()

    if(EXISTS "${STX_JSON_TEST_SUITE_DIR}")
        add_executable(stx_json_suite_tests tests/json_suite_tests.cpp)
        target_link_libraries(stx_json_suite_tests PRIVATE stx_json stxlib::algorithms)
        target_compile_options(stx_json_suite_tests PRIVATE ${_stx_json_warnings})
        add_test(NAME stx_json_suite_tests COMMAND stx_json_suite_tests "${STX_JSON_TEST_SUITE_DIR}")
    else()
        message(STATUS "stx_json: no JSONTestSuite at ${STX_JSON_TEST_SUITE_DIR}; stx_json_suite_tests not built")
    endif()

    # The bounded-memory test: its own operator new counts live bytes and
    # ends the process past a cap. "within" reads hostile inputs under the
    # cap read_bytes_bound states and must exit 0; "below" sets the cap one
    # byte under that bound for one input and must die with the cap's report.
    add_executable(stx_json_memory_tests tests/json_memory_tests.cpp)
    target_link_libraries(stx_json_memory_tests PRIVATE stx_json stxlib::algorithms)
    target_compile_options(stx_json_memory_tests PRIVATE ${_stx_json_warnings})
    add_test(NAME stx_json_memory_within COMMAND stx_json_memory_tests within)
    # A CMake script runs the program outside add_test's emulator handling, so
    # the emulator (Emscripten: Node) is passed in, '|'-separated.
    string(JOIN "|" _stx_json_emulator ${CMAKE_CROSSCOMPILING_EMULATOR})
    add_test(NAME stx_json_memory_below
        COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_json_memory_tests> -DCASE=below
                "-DEMULATOR=${_stx_json_emulator}" "-DEXPECT=allocation cap" -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/death_check.cmake)

    add_executable(stx_json_read_fuzz_tests fuzz/json_read_fuzz.cpp)
    target_link_libraries(stx_json_read_fuzz_tests PRIVATE stx_json stxlib::algorithms)
    target_compile_definitions(stx_json_read_fuzz_tests PRIVATE STX_JSON_FUZZ_STANDALONE=1)
    target_compile_options(stx_json_read_fuzz_tests PRIVATE ${_stx_json_warnings})
    add_test(NAME stx_json_read_fuzz_tests COMMAND stx_json_read_fuzz_tests)
endif()

# libFuzzer build of the same entry (Clang): -DSTX_JSON_FUZZ=ON, then
# stx_json_fuzz corpus/ -max_len=65536.
option(STX_JSON_FUZZ "Build stx_json_fuzz under libFuzzer (Clang)" OFF)
if(STX_JSON_FUZZ)
    add_executable(stx_json_fuzz fuzz/json_read_fuzz.cpp ${_stx_json_sources})
    target_include_directories(stx_json_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(stx_json_fuzz PRIVATE stxlib::algorithms)
    target_compile_options(stx_json_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(stx_json_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
endif()

if(STX_JSON_BENCH)
    add_executable(stx_json_bench tools/json_bench.cpp)
    target_link_libraries(stx_json_bench PRIVATE stx_json stxlib::algorithms)
    # The C++ warnings only: yyjson.c is someone else's code.
    target_compile_options(stx_json_bench PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${_stx_json_warnings}>)
    # yyjson for the comparison column: a source checkout given at
    # configure time (MIT), compiled into the tool only.
    set(STX_JSON_BENCH_YYJSON_DIR "" CACHE PATH "A yyjson source checkout, for stx_json_bench's comparison")
    if(STX_JSON_BENCH_YYJSON_DIR)
        enable_language(C)
        target_sources(stx_json_bench PRIVATE ${STX_JSON_BENCH_YYJSON_DIR}/src/yyjson.c)
        target_include_directories(stx_json_bench SYSTEM PRIVATE ${STX_JSON_BENCH_YYJSON_DIR}/src)
        target_compile_definitions(stx_json_bench PRIVATE STX_JSON_BENCH_YYJSON=1)
    endif()
endif()

if(STX_JSON_INSTALL)
    install(TARGETS stx_json EXPORT stx_jsonTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(EXPORT stx_jsonTargets NAMESPACE stx_json::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_json)
    configure_package_config_file(cmake/stx_jsonConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/stx_jsonConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_json)
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/stx_jsonConfigVersion.cmake
        VERSION 1.0.0 COMPATIBILITY SameMajorVersion)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/stx_jsonConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/stx_jsonConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_json)
    install(FILES LICENSE PROVENANCE.md DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/stx_json)
endif()
