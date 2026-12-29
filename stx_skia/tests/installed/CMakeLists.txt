cmake_minimum_required(VERSION 3.24)
project(stx_skia_installed LANGUAGES CXX)
find_package(stx_skia CONFIG REQUIRED)
add_executable(consumer main.cpp)
target_compile_features(consumer PRIVATE cxx_std_20)
target_link_libraries(consumer PRIVATE stx_skia::stx_skia)
add_executable(swizzle_only swizzle_only.cpp)
target_compile_features(swizzle_only PRIVATE cxx_std_20)
target_link_libraries(swizzle_only PRIVATE stx_skia::swizzle)
# The shared libraries the package's imported targets name (stxlib_state's
# DLL on Windows) go beside each program, as any consumer of the installed
# package does: TARGET_RUNTIME_DLLS is empty where there are none.
foreach(program IN ITEMS consumer swizzle_only)
  add_custom_command(TARGET ${program} POST_BUILD
    COMMAND "$<$<BOOL:$<TARGET_RUNTIME_DLLS:${program}>>:${CMAKE_COMMAND};-E;copy_if_different;$<TARGET_RUNTIME_DLLS:${program}>;$<TARGET_FILE_DIR:${program}>>"
    COMMAND_EXPAND_LISTS)
endforeach()
