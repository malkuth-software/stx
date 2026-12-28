# The Emscripten toolchain for stx's own web build (wasm32), the one GUI.Forms'
# browser host builds the stx package with: gui_forms cmake/emscripten.cmake,
# mirrored here so stx's CI meets a wasm32 break before GUI.Forms pins it
# (1cf6fb8: SkRect's 64-bit assertion stopped the package for the browser
# host, and only GUI.Forms' web build saw it). Keep the release and the flags
# in step with GUI.Forms' file and STXlib's (cmake/emscripten.cmake there).
#
#   cmake -S . -B .build/web -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/emscripten.cmake
#   cmake --build .build/web
#   ctest --test-dir .build/web --output-on-failure
#
# ctest runs each test under Node: Emscripten's platform file sets
# CMAKE_CROSSCOMPILING_EMULATOR to emsdk's node. tools/web_ci.sh is the CI
# entry (stx-web.yml).
#
# The emsdk is found through STX_EMSDK (a cache entry or the environment) or
# EMSDK (set by emsdk_env.sh); it must be the pinned release.
#
# The flags every translation unit and link takes, GUI.Forms' set:
#   -pthread             threads as Web Workers sharing the memory
#   -msimd128            WebAssembly's 128-bit SIMD
#   -fwasm-exceptions    native WebAssembly exceptions
#   -sSUPPORT_LONGJMP=wasm  setjmp and longjmp by the same mechanism
# The target is wasm32 (no -m64, no MEMORY64).
set(STX_EMSDK_VERSION "7.0.3" CACHE INTERNAL "The emsdk release stx's web build is built with")

set(_stx_emsdk "")
if(DEFINED STX_EMSDK AND NOT STX_EMSDK STREQUAL "")
    set(_stx_emsdk "${STX_EMSDK}")
elseif(DEFINED ENV{STX_EMSDK})
    set(_stx_emsdk "$ENV{STX_EMSDK}")
elseif(DEFINED ENV{EMSDK})
    set(_stx_emsdk "$ENV{EMSDK}")
endif()
if(_stx_emsdk STREQUAL "")
    message(FATAL_ERROR "Set STX_EMSDK (or source emsdk_env.sh) to emsdk ${STX_EMSDK_VERSION}")
endif()
file(TO_CMAKE_PATH "${_stx_emsdk}" _stx_emsdk)
set(STX_EMSDK "${_stx_emsdk}" CACHE PATH "The emsdk directory (emsdk ${STX_EMSDK_VERSION})")
# STXlib, fetched by cmake/Stxlib.cmake, reads its own variable for the same tree.
set(STXLIB_EMSDK "${_stx_emsdk}" CACHE PATH "The emsdk directory (emsdk ${STX_EMSDK_VERSION})")

set(_stx_emscripten "${_stx_emsdk}/upstream/emscripten")
set(_stx_version_file "${_stx_emscripten}/emscripten-version.txt")
if(NOT EXISTS "${_stx_version_file}")
    message(FATAL_ERROR "${_stx_emsdk} holds no upstream/emscripten tree (activate emsdk ${STX_EMSDK_VERSION})")
endif()
# The file holds the version in quotes: "7.0.3".
file(READ "${_stx_version_file}" _stx_version_text)
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" _stx_version "${_stx_version_text}")
if(NOT _stx_version STREQUAL STX_EMSDK_VERSION)
    message(FATAL_ERROR "stx's web build needs emsdk ${STX_EMSDK_VERSION}; ${_stx_emsdk} is ${_stx_version}")
endif()

# Packages found by find_package (stx_png's stx_zlib, STXlib's own) are this
# build's, outside the emsdk's sysroot; BOTH searches the given paths too.
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)
include("${_stx_emscripten}/cmake/Modules/Platform/Emscripten.cmake")

set(_stx_web_flags "-pthread -msimd128 -fwasm-exceptions -sSUPPORT_LONGJMP=wasm")
set(CMAKE_C_FLAGS_INIT "${_stx_web_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_stx_web_flags}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_stx_web_flags}")
