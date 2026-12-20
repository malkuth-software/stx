cmake_minimum_required(VERSION 3.24)
# STXlib alone, at the commit stxlib.lock pins, installed as the `stxlib`
# package the stx root installs (../Stxlib.cmake: stxlib::state,
# stxlib::boundary, stxlib::algorithms, stxlib::mcp, stxlib::dbus,
# stxlib::audio and the licences). A
# standalone build of a package that depends on STXlib (stx_vorbis,
# stx_raster3d, stx_fontpack) finds it with
# -DCMAKE_PREFIX_PATH=<this install's prefix>; the stx-vorbis workflow
# builds it this way. -DFETCHCONTENT_SOURCE_DIR_STXLIB=<dir> takes a local
# checkout, and -DSTXLIB_STATE_SHARED=OFF a static state library for a
# consumer that is one module.
project(stx_stxlib_package LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
include(${CMAKE_CURRENT_LIST_DIR}/../Stxlib.cmake)
