# stxc_rewrite: the Clang rules of the STXC sweeping passes
# (tools/stxc_passes/README.md). A development program of its own, built
# against Clang 23's LibTooling and never linked into any product. It
# follows tools/d15_rewrite: LLVM's and Clang's CMake packages and their
# shared libraries (clang-cpp, LLVM), which Homebrew's llvm@23 and Debian's
# llvm-23-dev/libclang-23-dev provide. `stxc_passes.py build-tool` builds it.
cmake_minimum_required(VERSION 3.25)
project(stxc_rewrite LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(LLVM REQUIRED CONFIG)
find_package(Clang REQUIRED CONFIG)
if(NOT LLVM_VERSION_MAJOR STREQUAL "23")
    message(FATAL_ERROR "stxc_rewrite is written for Clang 23; LLVM_DIR found LLVM ${LLVM_PACKAGE_VERSION}")
endif()

add_executable(stxc_rewrite stxc_rewrite.cpp cond_init.cpp managed_profile.cpp)
target_include_directories(stxc_rewrite SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
target_compile_definitions(stxc_rewrite PRIVATE ${LLVM_DEFINITIONS})
# LLVM's own Linux release archive (the pinned LLVM on Linux, template_harness
# harness/linux_llvm.py) has no shared libLLVM: its libclang-cpp carries the
# LLVM it uses, so the tool links libclang-cpp alone there.
target_link_libraries(stxc_rewrite PRIVATE clang-cpp $<TARGET_NAME_IF_EXISTS:LLVM>)
if(NOT LLVM_ENABLE_RTTI)
    target_compile_options(stxc_rewrite PRIVATE -fno-rtti)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(stxc_rewrite PRIVATE -Wall -Wextra -Wpedantic)
endif()
