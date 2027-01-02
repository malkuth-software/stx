cmake_minimum_required(VERSION 3.24)
# The stx libraries in one build: stx_zlib, stx_png, stx_raster3d, stx_map,
# stx_rtf2md, stx_svg, stx_json, stx_vorbis and stx_skia. Each directory is also a complete CMake package on its own
# (configure it alone, or consume its installed config with find_package);
# this root only adds them together so one configure builds, tests and
# installs all of them into one prefix.
project(stx VERSION 1.0.4 LANGUAGES C CXX)
# Haiku declares its BSD and GNU extensions (malloc_usable_size, which
# Skia's SkMemory_malloc.cpp reads on every Unix) only under _DEFAULT_SOURCE,
# which _GNU_SOURCE implies.
if(CMAKE_SYSTEM_NAME STREQUAL "Haiku")
    add_compile_definitions(_GNU_SOURCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(STX_BUILD_TESTS "Build every package's standalone tests" ON)
option(STX_WITH_VORBIS "Build stx_vorbis (the audio decoder)" ON)
option(STX_WITH_SKIA "Build stx_skia (the CPU Skia derivative)" ON)
# stx_skia's own switch: only its red/blue swap kernel, stx_skia::swizzle (a
# consumer that draws without Skia). Passed through to the package as is.
option(STX_SKIA_SWIZZLE_ONLY "Build only stx_skia's red/blue swap kernel" OFF)

# The packages' own test switches. Under a parent build a package takes its
# default from the parent; here they all follow STX_BUILD_TESTS.
set(STX_ZLIB_TESTS ${STX_BUILD_TESTS} CACHE BOOL "Build standalone codec tests")
set(STX_PNG_TESTS ${STX_BUILD_TESTS} CACHE BOOL "Build standalone codec tests")
set(STX_RASTER3D_TESTS ${STX_BUILD_TESTS} CACHE BOOL "Build the renderer's deterministic tests")
set(STX_MAP_TESTS ${STX_BUILD_TESTS} CACHE BOOL "Build the map decoder's tests")
set(STX_FONTPACK_TESTS ${STX_BUILD_TESTS} CACHE BOOL "Build the font pack tests")
set(STX_RTF2MD_TESTS ${STX_BUILD_TESTS} CACHE BOOL "Build standalone rich-text tests")
set(STX_JSON_TESTS ${STX_BUILD_TESTS} CACHE BOOL "Build the JSON reader and writer tests")
set(STX_VORBIS_TESTS ${STX_BUILD_TESTS} CACHE BOOL "Build standalone codec tests")
set(STX_SKIA_TESTS ${STX_BUILD_TESTS} CACHE BOOL "Build the stx_skia contract and corpus tests")
# Under this root stx_skia is not top level, so its install is asked for here.
set(STX_SKIA_INSTALL ON CACHE BOOL "Install the stx_skia package")

if(STX_BUILD_TESTS)
    enable_testing()
endif()

# Every program and DLL of this build in one directory, as STXlib's own
# build has them: Windows loads a program's DLLs (stxlib_state.dll) from the
# program's directory, with no rpath. A program in its package's directory
# with stxlib_state.dll in bin/ cannot start, and where a desktop is shown
# the loader's "DLL not found" box holds it until ctest's timeout, a hang
# in place of a failure. A consumer's own choice is kept.
if(NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

# Stack canaries on every stx target, every OS: -fstack-protector-strong, as
# GUI.Forms gives its own targets (cmake/Hardening.cmake) and STXlib its own
# (its CMakeLists.txt). Without it macOS took clang's plain -fstack-protector
# and Linux and FreeBSD none, though stx_skia is vendored, uses varargs and
# formats into stack buffers. A directory option for C and C++ only, so it
# reaches the packages this root adds and never a consumer's own code; the
# MSVC target checks the cookie STXlib's startup shim sets.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-fstack-protector-strong>)
endif()

include(GNUInstallDirs)
# STXlib (stxlib.lock, cmake/Stxlib.cmake): stxlib::algorithms holds the
# CONV surface stx_raster3d draws (stxlib::conv::Surface) and the CRC-32C
# stx_fontpack checks with, the shifted FFT stx_vorbis synthesizes
# with, and the transcendental functions stx_skia computes with
# (stxlib::math); without it none of the four is built. It is installed
# beside the packages, so their configs find it, and GUI.Forms takes STXlib
# from there.
option(STX_WITH_STXLIB "Build STXlib, and stx_raster3d, stx_fontpack, stx_vorbis and stx_skia over it" ON)
if(STX_WITH_STXLIB)
    include(cmake/Stxlib.cmake)
endif()

# The web build's test programs (cmake/emscripten.cmake, tools/web_ci.sh) run
# under Node: Node's file system in place of Emscripten's (the corpus tests
# read their files), memory that grows, an exit code at exit, and STXlib's
# thread stack size on the main thread (Emscripten's default is 64 KiB, with
# no guard). stx_skia sets the first three itself as well.
if(EMSCRIPTEN AND STX_BUILD_TESTS)
    add_link_options("SHELL:-s NODERAWFS=1" "SHELL:-s ALLOW_MEMORY_GROWTH=1" "SHELL:-s EXIT_RUNTIME=1"
                     "SHELL:-s STACK_SIZE=4194304")
endif()

# Address and undefined-behaviour sanitizers on every stx package and test
# this root adds (not on STXlib, added above with its own runtime). The
# packages' own tests are only a gate for memory errors when they run
# instrumented: stx_svg's read_drawing use after free (d38d040) was found by
# a sanitized GUI.Forms program although any sanitized run of stx_svg_tests
# would have shown it. The Integrator's NUC run builds this tree with it on.
option(STX_SANITIZE "Build every stx package and test with ASan and UBSan" OFF)
if(STX_SANITIZE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=address,undefined>
        $<$<COMPILE_LANGUAGE:C,CXX>:-fno-sanitize-recover=undefined>
        $<$<COMPILE_LANGUAGE:C,CXX>:-fno-omit-frame-pointer>)
    add_link_options(-fsanitize=address,undefined)
endif()
# ThreadSanitizer instead (it cannot be combined with ASan): the gate for
# stx_skia_process_scope_concurrent and the other threaded contracts, whose
# first-touch races (68479bd) were found only in GUI.Forms' TSan run.
option(STX_SANITIZE_THREAD "Build every stx package and test with TSan" OFF)
if(STX_SANITIZE AND STX_SANITIZE_THREAD)
    message(FATAL_ERROR "STX_SANITIZE and STX_SANITIZE_THREAD cannot be combined")
endif()
if(STX_SANITIZE_THREAD AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=thread>
        $<$<COMPILE_LANGUAGE:C,CXX>:-fno-omit-frame-pointer>)
    add_link_options(-fsanitize=thread)
endif()

# stx_png finds stx_zlib's target when it already exists, so zlib comes first.
add_subdirectory(stx_zlib)
add_subdirectory(stx_png)
# stx_raster3d draws through stxlib::conv::Surface (stxlib::algorithms).
if(STX_WITH_STXLIB)
    add_subdirectory(stx_raster3d)
endif()
add_subdirectory(stx_map)
# stx_fontpack checks its fonts with STXlib's CRC-32C (stxlib::algorithms).
if(STX_WITH_STXLIB)
    add_subdirectory(stx_fontpack)
endif()
add_subdirectory(stx_rtf2md)
# stx_svg reads its XML and path data with STXlib (stxlib::algorithms).
if(STX_WITH_STXLIB)
    add_subdirectory(stx_svg)
endif()
# stx_json, JSON in standard types, wraps STXlib's JSON reader core
# (stxlib::algorithms).
if(STX_WITH_STXLIB)
    add_subdirectory(stx_json)
endif()
# stx_vorbis's inverse MDCT runs on STXlib's shifted FFT (stxlib::algorithms).
if(STX_WITH_VORBIS AND STX_WITH_STXLIB)
    add_subdirectory(stx_vorbis)
endif()
# stx_skia's transcendental functions are STXlib's (stxlib::algorithms, stxlib::math).
if(STX_WITH_SKIA AND STX_WITH_STXLIB)
    add_subdirectory(stx_skia)
endif()

# Every program this build makes finds its DLLs beside it
# (cmake/ProgramDlls.cmake), checked before any test runs.
if(WIN32 AND STX_BUILD_TESTS)
    include(cmake/ProgramDlls.cmake)
    stx_check_program_dlls()
endif()
