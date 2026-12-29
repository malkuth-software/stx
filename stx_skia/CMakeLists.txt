cmake_minimum_required(VERSION 3.24)
# stx_skia builds on its own or as a subdirectory (the stx root build). As a subdirectory it
# declares no project, takes its test default from the parent's GUI_FORMS_BUILD_TESTS (the stx
# root sets STX_SKIA_TESTS itself) and installs nothing unless asked (STX_SKIA_INSTALL).
set(STX_SKIA_VERSION 1.0.4)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(stx_skia VERSION ${STX_SKIA_VERSION} LANGUAGES C CXX)
    include(CTest)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(stx_skia_top_level ON)
    set(stx_skia_tests_default ${BUILD_TESTING})
else()
    set(stx_skia_top_level OFF)
    set(stx_skia_tests_default ${GUI_FORMS_BUILD_TESTS})
endif()
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(cmake/sources.cmake)
# stx_skia's one dependency: STXlib's stxlib::algorithms, for its transcendental functions
# (stxlib::math, include/stxlib/math.hpp), the same bits on every architecture and compiler.
# SkScalar.h's SkScalarSin and the rest expand to them, so the link is public. Inside a build
# that already has the target (the stx root, cmake/Stxlib.cmake, or GUI.Forms) it is used as
# is; a standalone build finds an installed STXlib (tools/build_native.sh installs the one
# stxlib.lock pins, from cmake/stxlib-package). STXlib compiles in its own tree with its own
# flags, so no profile's flags (cmake/isa.cmake) reach it.
if(NOT TARGET stxlib::algorithms)
    find_package(stxlib CONFIG REQUIRED)
endif()
option(STX_SKIA_TESTS "Build the stx_skia contract and corpus tests" ${stx_skia_tests_default})
option(STX_SKIA_INSTALL "Install the stx_skia package" ${stx_skia_top_level})
option(STX_SKIA_SANITIZE "Instrument the complete library and tests" OFF)
option(STX_SKIA_SWIZZLE_ONLY "Build only the red/blue swap kernel, stx_skia::swizzle" OFF)
# The instruction-set profile. GUI.Forms ships baseline; the others exist so that baseline's
# SIMD paths can be checked against a scalar build and timed against wider x86 builds
# (docs/ISA_PROFILES.md).
#   baseline    the compiler's baseline: SSE2 on x86-64, NEON on arm64, and no run-time
#               dispatch to wider code
#   scalar      the reference: no intrinsics, no skvx vectors, no compiler vectorization
#   x86-64-v2   SSE4.2 and POPCNT (x86-64 only), measured, never shipped
#   x86-64-v3   AVX2 and FMA (x86-64 only), measured, never shipped
set(STX_SKIA_ISA "baseline" CACHE STRING
    "Instruction-set profile: baseline, scalar, x86-64-v2 or x86-64-v3")
set_property(CACHE STX_SKIA_ISA PROPERTY STRINGS baseline scalar x86-64-v2 x86-64-v3)
# cmake/sources.cmake lists the intake's sources; cmake/prune.cmake holds this tree's edits
# to that list.
set(stx_library_root "${CMAKE_CURRENT_SOURCE_DIR}")
set(stx_sources ${STX_SKIA_SOURCES})
if(NOT APPLE)
    list(FILTER stx_sources EXCLUDE REGEX "skia/src/(ports/SkImageGeneratorCG|utils/mac/).*\\.cpp$")
endif()
if(WIN32)
    list(REMOVE_ITEM stx_sources skia/src/ports/SkOSFile_posix.cpp)
    list(APPEND stx_sources skia/src/ports/SkOSFile_win.cpp skia/src/ports/SkLog_win.cpp)
endif()
include(cmake/prune.cmake)
list(TRANSFORM stx_sources PREPEND "${stx_library_root}/")
include(cmake/isa.cmake)
# The red/blue swap kernel links no Skia code and sees only stx_skia's own headers, so a
# Skia include in it fails to compile and a host can link it on its own.
add_library(stx_skia_swizzle STATIC ${stx_library_root}/src/swizzle.cpp)
add_library(stx_skia::swizzle ALIAS stx_skia_swizzle)
set_target_properties(stx_skia_swizzle PROPERTIES EXPORT_NAME swizzle
    POSITION_INDEPENDENT_CODE ON)
target_compile_features(stx_skia_swizzle PUBLIC cxx_std_20)
target_include_directories(stx_skia_swizzle PUBLIC
    $<BUILD_INTERFACE:${stx_library_root}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(stx_skia_swizzle PRIVATE -fno-exceptions -fno-rtti)
endif()
if(STX_SKIA_SANITIZE)
    target_compile_options(stx_skia_swizzle PUBLIC -fsanitize=address,undefined
        -fno-sanitize=vptr -fno-omit-frame-pointer)
    target_link_options(stx_skia_swizzle PUBLIC -fsanitize=address,undefined)
endif()
# The blitters (include/stx_skia/blit_kernels.hpp), the gradient fill (gradient_kernels.hpp)
# and the glyph run blend (glyph_kernels.hpp): integer kernels over plain pixel and coverage
# rows that link no Skia code either, so a host drawing without Skia (GUI.Forms' shared
# composite) links them beside the swizzle kernel.
set(stx_blit_include "${CMAKE_CURRENT_SOURCE_DIR}/include")
add_library(stx_skia_blit STATIC ${CMAKE_CURRENT_SOURCE_DIR}/src/blit_kernels.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/src/gradient_kernels.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/src/glyph_kernels.cpp)
add_library(stx_skia::blit ALIAS stx_skia_blit)
set_target_properties(stx_skia_blit PROPERTIES EXPORT_NAME blit
    POSITION_INDEPENDENT_CODE ON)
target_compile_features(stx_skia_blit PUBLIC cxx_std_20)
target_include_directories(stx_skia_blit PUBLIC
    $<BUILD_INTERFACE:${stx_blit_include}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
# The texture footprint's hypot (src/blit_kernels.cpp) is STXlib's; the headers show none.
target_link_libraries(stx_skia_blit PRIVATE stxlib::algorithms)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(stx_skia_blit PRIVATE -fno-exceptions -fno-rtti -ffp-contract=off)
endif()
if(STX_SKIA_SANITIZE)
    target_compile_options(stx_skia_blit PUBLIC -fsanitize=address,undefined
        -fno-sanitize=vptr -fno-omit-frame-pointer)
    target_link_options(stx_skia_blit PUBLIC -fsanitize=address,undefined)
endif()
# The package config and version file, installed with whichever targets the export holds.
function(stx_skia_install_package)
    install(FILES LICENSE LICENSE-Skia DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/stx_skia)
    install(EXPORT stx_skiaTargets NAMESPACE stx_skia:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_skia)
    configure_package_config_file(cmake/stx_skiaConfig.cmake.in
        "${CMAKE_CURRENT_BINARY_DIR}/stx_skiaConfig.cmake"
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_skia)
    write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/stx_skiaConfigVersion.cmake"
        VERSION ${STX_SKIA_VERSION} COMPATIBILITY SameMajorVersion)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/stx_skiaConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/stx_skiaConfigVersion.cmake" DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/stx_skia)
endfunction()
# A host that draws without Skia (GUI.Forms with GUI_FORMS_ENABLE_SKIA=OFF) needs only the
# kernel: nothing else is defined or tested, and an install holds the kernel, its header
# directory and the package config (stx_skia::swizzle alone).
if(STX_SKIA_SWIZZLE_ONLY)
    if(STX_SKIA_INSTALL)
        install(TARGETS stx_skia_swizzle stx_skia_blit EXPORT stx_skiaTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
        install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
        stx_skia_install_package()
    endif()
    return()
endif()
add_library(stx_skia STATIC ${stx_sources} ${stx_library_root}/src/pixel_storage.cpp)
# The SIMD tiers (include/stx_skia/simd.hpp) and the drawing kernels
# (include/stx_skia/draw_kernels.hpp), the generators (generator_kernels.hpp) and the box
# shadows (shadow_kernels.hpp).
target_sources(stx_skia PRIVATE src/simd.cpp src/draw_kernels.cpp src/generator_kernels.cpp
                               src/shadow_kernels.cpp)
add_library(stx_skia::stx_skia ALIAS stx_skia)
target_link_libraries(stx_skia PUBLIC stx_skia_swizzle stx_skia_blit stxlib::algorithms)
target_compile_features(stx_skia PUBLIC cxx_std_20)
target_include_directories(stx_skia PUBLIC
    $<BUILD_INTERFACE:${stx_library_root}/skia>
    $<BUILD_INTERFACE:${stx_library_root}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/stx_skia/skia>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_definitions(stx_skia PUBLIC SK_DISABLE_TRACING SK_GAMMA_APPLY_TO_A8)
# Skia's native 32-bit order (kN32_SkColorType, SkPMColor) is BGRA on every host, GUI.Forms'
# one surface format, so its surfaces take Skia's N32 blitters. Skia's default is BGRA only on
# Windows. Public: the order is part of the headers' types.
target_compile_definitions(stx_skia PUBLIC SK_R32_SHIFT=16)
target_compile_definitions(stx_skia PRIVATE SKIA_IMPLEMENTATION=1 SK_ENABLE_PRECOMPILE
    SKCMS_DISABLE_HSW SKCMS_DISABLE_SKX)
target_compile_definitions(stx_skia PUBLIC SK_DISABLE_EFFECT_DESERIALIZATION)
target_compile_definitions(stx_skia PRIVATE STX_SKIA_SIMD_TIERS)
if(stx_skia_ml3_units)
    # cmake/prune.cmake compiled the avx2_fma units; dispatch may install them.
    target_compile_definitions(stx_skia PRIVATE STX_SKIA_ML3_UNITS)
endif()
# The autovectorized units cmake/prune.cmake compiled: each family's init() offers them.
foreach(family IN LISTS stx_skia_autovec_families)
    target_compile_definitions(stx_skia PRIVATE STX_SKIA_AUTOVEC_${family})
endforeach()
foreach(family IN LISTS stx_skia_autovec_ml3_families)
    target_compile_definitions(stx_skia PRIVATE STX_SKIA_AUTOVEC_ML3_${family})
endforeach()
# The SIMD path a process runs when nothing requests one (include/stx_skia/simd.hpp, Path). The
# same cache entry as STXlib's, so the stx root sets both; STX_SIMD_PATH overrides it at run time.
set(STX_SIMD_DEFAULT_PATH "autovectorized" CACHE STRING
    "The default SIMD path: autovectorized or intrinsics (STX_SIMD_PATH overrides it at run time)")
set_property(CACHE STX_SIMD_DEFAULT_PATH PROPERTY STRINGS autovectorized intrinsics)
if(NOT STX_SIMD_DEFAULT_PATH MATCHES "^(autovectorized|intrinsics)$")
    message(FATAL_ERROR "STX_SIMD_DEFAULT_PATH must be autovectorized or intrinsics, not "
        "'${STX_SIMD_DEFAULT_PATH}'")
endif()
if(STX_SIMD_DEFAULT_PATH STREQUAL "intrinsics")
    # SkVx.h selects inline Wasm kernels at compile time. All users of
    # the header must agree, including consumers of the installed target.
    target_compile_definitions(stx_skia PUBLIC STX_SKIA_SIMD_DEFAULT_INTRINSICS=1)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(stx_skia PRIVATE -ffp-contract=off -fno-exceptions -fno-rtti
        -fvisibility=hidden -fvisibility-inlines-hidden -Wno-attributes)
    if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(stx_skia PUBLIC -fms-extensions)
    endif()
endif()
set_target_properties(stx_skia PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(APPLE)
    target_link_libraries(stx_skia PUBLIC "-framework CoreFoundation" "-framework CoreGraphics")
endif()
if(STX_SKIA_SANITIZE)
    # Skia supplies no RTTI, so vptr instrumentation cannot cross this boundary.
    # Do not disable consumer RTTI: GUI.Forms uses it for its own adapter types.
    target_compile_options(stx_skia PUBLIC -fsanitize=address,undefined
        -fno-sanitize=vptr -fno-omit-frame-pointer)
    target_link_options(stx_skia PUBLIC -fsanitize=address,undefined)
endif()
if(STX_SKIA_TESTS)
    enable_testing()
    find_package(Threads REQUIRED)
    # The Release-check trap every stop test must end in (cmake/expect_stop.cmake): Clang's
    # __builtin_trap is an illegal instruction (ud2) on x86-64 and a breakpoint (brk) on arm64,
    # except on Windows arm64, where the windows-11-arm runner reports it as an illegal
    # instruction (STATUS_ILLEGAL_INSTRUCTION; all 41 stop tests, run 47604482894).
    if(EMSCRIPTEN)
        set(stx_skia_release_trap wasm_unreachable)
        # CMake scripts invoke test programs outside add_test's automatic
        # emulator handling. Keep Node arguments as separate list entries.
        string(REPLACE ";" "|" stx_skia_runner "${CMAKE_CROSSCOMPILING_EMULATOR}")
        add_link_options(-sNODERAWFS=1 -sALLOW_MEMORY_GROWTH=1 -sEXIT_RUNTIME=1)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        set(stx_skia_release_trap illegal_instruction)
    elseif(WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        set(stx_skia_release_trap illegal_instruction)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        set(stx_skia_release_trap breakpoint)
    else()
        message(FATAL_ERROR "stx_skia: no Release-check trap is known for processor \"${CMAKE_SYSTEM_PROCESSOR}\"")
    endif()
    add_executable(stx_skia_gradient_geometry_tests tests/gradient_geometry.cpp)
    target_link_libraries(stx_skia_gradient_geometry_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_gradient_geometry_contract COMMAND stx_skia_gradient_geometry_tests)
    set_tests_properties(stx_skia_gradient_geometry_contract PROPERTIES TIMEOUT 60)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_gradient_geometry_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_geometry_primitive_tests tests/geometry_primitives.cpp)
    target_link_libraries(stx_skia_geometry_primitive_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_geometry_primitive_contract COMMAND stx_skia_geometry_primitive_tests)
    set_tests_properties(stx_skia_geometry_primitive_contract PROPERTIES TIMEOUT 60)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_geometry_primitive_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_matrix_transform_tests tests/matrix_transforms.cpp)
    target_link_libraries(stx_skia_matrix_transform_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_matrix_transform_contract COMMAND stx_skia_matrix_transform_tests)
    set_tests_properties(stx_skia_matrix_transform_contract PROPERTIES TIMEOUT 60)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_matrix_transform_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_path_construction_tests tests/path_construction.cpp)
    target_link_libraries(stx_skia_path_construction_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_path_construction_contract COMMAND stx_skia_path_construction_tests)
    set_tests_properties(stx_skia_path_construction_contract PROPERTIES TIMEOUT 120)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_path_construction_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_curve_geometry_tests tests/curve_geometry.cpp)
    target_link_libraries(stx_skia_curve_geometry_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_curve_geometry_contract COMMAND stx_skia_curve_geometry_tests)
    set_tests_properties(stx_skia_curve_geometry_contract PROPERTIES TIMEOUT 120)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_curve_geometry_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_contour_measure_tests tests/contour_measure.cpp)
    target_link_libraries(stx_skia_contour_measure_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_contour_measure_contract COMMAND stx_skia_contour_measure_tests)
    set_tests_properties(stx_skia_contour_measure_contract PROPERTIES TIMEOUT 120)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_contour_measure_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_stroke_geometry_tests tests/stroke_geometry.cpp)
    target_link_libraries(stx_skia_stroke_geometry_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_stroke_geometry_contract COMMAND stx_skia_stroke_geometry_tests)
    set_tests_properties(stx_skia_stroke_geometry_contract PROPERTIES TIMEOUT 180)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_stroke_geometry_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_dash_effect_tests tests/dash_effects.cpp)
    target_link_libraries(stx_skia_dash_effect_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_dash_effect_contract COMMAND stx_skia_dash_effect_tests)
    set_tests_properties(stx_skia_dash_effect_contract PROPERTIES TIMEOUT 180)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_dash_effect_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_path_clipping_tests tests/path_clipping.cpp)
    target_link_libraries(stx_skia_path_clipping_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_path_clipping_contract COMMAND stx_skia_path_clipping_tests)
    set_tests_properties(stx_skia_path_clipping_contract PROPERTIES TIMEOUT 120)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_path_clipping_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_scan_edge_tests tests/scan_edges.cpp)
    target_link_libraries(stx_skia_scan_edge_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_scan_edge_contract COMMAND stx_skia_scan_edge_tests)
    set_tests_properties(stx_skia_scan_edge_contract PROPERTIES TIMEOUT 120)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_scan_edge_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_scan_converter_tests tests/scan_converters.cpp)
    target_link_libraries(stx_skia_scan_converter_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_scan_converter_contract COMMAND stx_skia_scan_converter_tests)
    set_tests_properties(stx_skia_scan_converter_contract PROPERTIES TIMEOUT 180)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_scan_converter_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_aa_scan_converter_tests tests/aa_scan_converters.cpp)
    target_link_libraries(stx_skia_aa_scan_converter_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_aa_scan_converter_contract COMMAND stx_skia_aa_scan_converter_tests)
    set_tests_properties(stx_skia_aa_scan_converter_contract PROPERTIES TIMEOUT 180)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_aa_scan_converter_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_region_clip_tests tests/region_clips.cpp)
    target_link_libraries(stx_skia_region_clip_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_region_clip_contract COMMAND stx_skia_region_clip_tests)
    set_tests_properties(stx_skia_region_clip_contract PROPERTIES TIMEOUT 180)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_region_clip_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_blitter_tests tests/blitters.cpp)
    target_link_libraries(stx_skia_blitter_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_blitter_contract COMMAND stx_skia_blitter_tests)
    set_tests_properties(stx_skia_blitter_contract PROPERTIES TIMEOUT 180)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_blitter_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_canvas_device_tests tests/canvas_device.cpp)
    target_link_libraries(stx_skia_canvas_device_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_canvas_device_contract COMMAND stx_skia_canvas_device_tests)
    set_tests_properties(stx_skia_canvas_device_contract PROPERTIES TIMEOUT 300)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_canvas_device_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_vertices_tests tests/vertices.cpp)
    target_link_libraries(stx_skia_vertices_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_vertices_contract COMMAND stx_skia_vertices_tests)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_vertices_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_m44_tests tests/m44.cpp)
    target_link_libraries(stx_skia_m44_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_m44_contract COMMAND stx_skia_m44_tests)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_m44_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_matrix_invert_tests tests/matrix_invert.cpp)
    target_link_libraries(stx_skia_matrix_invert_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_matrix_invert_contract COMMAND stx_skia_matrix_invert_tests)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_matrix_invert_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_mask_cache_tests tests/mask_cache.cpp)
    target_link_libraries(stx_skia_mask_cache_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_mask_cache_contract COMMAND stx_skia_mask_cache_tests)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_mask_cache_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_image_subset_tests tests/image_subsets.cpp)
    target_link_libraries(stx_skia_image_subset_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_image_subset_contract COMMAND stx_skia_image_subset_tests)
    set_tests_properties(stx_skia_image_subset_contract PROPERTIES TIMEOUT 60)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_image_subset_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_image_sampling_tests tests/image_sampling.cpp)
    target_link_libraries(stx_skia_image_sampling_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_image_sampling_contract COMMAND stx_skia_image_sampling_tests)
    set_tests_properties(stx_skia_image_sampling_contract PROPERTIES TIMEOUT 120)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_image_sampling_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_shader_coordinate_tests tests/shader_coordinates.cpp)
    target_link_libraries(stx_skia_shader_coordinate_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_shader_coordinate_contract COMMAND stx_skia_shader_coordinate_tests)
    set_tests_properties(stx_skia_shader_coordinate_contract PROPERTIES TIMEOUT 30)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_shader_coordinate_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_shader_working_space_tests tests/shader_working_space.cpp)
    target_link_libraries(stx_skia_shader_working_space_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_shader_working_space_contract COMMAND stx_skia_shader_working_space_tests)
    set_tests_properties(stx_skia_shader_working_space_contract PROPERTIES TIMEOUT 30)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_shader_working_space_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_color_plan_tests tests/color_conversion_plan.cpp)
    target_link_libraries(stx_skia_color_plan_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_color_plan_contract COMMAND stx_skia_color_plan_tests)
    set_tests_properties(stx_skia_color_plan_contract PROPERTIES TIMEOUT 30)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_color_plan_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_color_composition_tests tests/color_filter_composition.cpp)
    target_link_libraries(stx_skia_color_composition_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_color_composition_contract COMMAND stx_skia_color_composition_tests)
    set_tests_properties(stx_skia_color_composition_contract PROPERTIES TIMEOUT 30)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_color_composition_tests PRIVATE -fno-rtti)
    endif()
    add_executable(stx_skia_color_adjustment_tests tests/color_adjustments.cpp)
    target_link_libraries(stx_skia_color_adjustment_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_color_adjustment_contract COMMAND stx_skia_color_adjustment_tests)
    set_tests_properties(stx_skia_color_adjustment_contract PROPERTIES TIMEOUT 30)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_color_adjustment_tests PRIVATE -fno-rtti)
    endif()
    add_executable(stx_skia_bitmap_tests tests/bitmap.cpp)
    target_link_libraries(stx_skia_bitmap_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_bitmap_contract COMMAND stx_skia_bitmap_tests)
    set_tests_properties(stx_skia_bitmap_contract PROPERTIES TIMEOUT 30)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_bitmap_tests PRIVATE -fno-rtti)
    endif()
    add_executable(stx_skia_tarray_construction_tests tests/tarray_construction.cpp)
    target_link_libraries(stx_skia_tarray_construction_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_tarray_construction_contract COMMAND stx_skia_tarray_construction_tests)
    set_tests_properties(stx_skia_tarray_construction_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_deque_tests tests/deque.cpp)
    target_link_libraries(stx_skia_deque_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_deque_contract COMMAND stx_skia_deque_tests)
    set_tests_properties(stx_skia_deque_contract PROPERTIES TIMEOUT 60)

    add_executable(stx_skia_aligned_storage_tests tests/aligned_storage.cpp)
    target_link_libraries(stx_skia_aligned_storage_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_aligned_storage_contract COMMAND stx_skia_aligned_storage_tests)
    set_tests_properties(stx_skia_aligned_storage_contract PROPERTIES TIMEOUT 30)

    add_executable(stx_skia_container_capacity_tests tests/container_capacity.cpp)
    target_link_libraries(stx_skia_container_capacity_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_container_capacity_contract COMMAND stx_skia_container_capacity_tests)
    set_tests_properties(stx_skia_container_capacity_contract PROPERTIES TIMEOUT 30)

    add_executable(stx_skia_allocation_primitive_tests tests/allocation_primitives.cpp)
    target_link_libraries(stx_skia_allocation_primitive_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_allocation_primitive_contract COMMAND stx_skia_allocation_primitive_tests)
    set_tests_properties(stx_skia_allocation_primitive_contract PROPERTIES TIMEOUT 30)

    add_executable(stx_skia_template_helper_tests tests/template_helpers.cpp)
    target_link_libraries(stx_skia_template_helper_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_template_helper_contract COMMAND stx_skia_template_helper_tests)
    set_tests_properties(stx_skia_template_helper_contract PROPERTIES TIMEOUT 30)

    add_executable(stx_skia_auto_starray_tests tests/auto_starray.cpp)
    target_link_libraries(stx_skia_auto_starray_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_auto_starray_contract COMMAND stx_skia_auto_starray_tests)
    set_tests_properties(stx_skia_auto_starray_contract PROPERTIES TIMEOUT 30)

    add_executable(stx_skia_auto_stmalloc_tests tests/auto_stmalloc.cpp)
    target_link_libraries(stx_skia_auto_stmalloc_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_auto_stmalloc_contract COMMAND stx_skia_auto_stmalloc_tests)
    set_tests_properties(stx_skia_auto_stmalloc_contract PROPERTIES TIMEOUT 30)

    add_executable(stx_skia_auto_tarray_tests tests/auto_tarray.cpp)
    target_link_libraries(stx_skia_auto_tarray_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_auto_tarray_contract COMMAND stx_skia_auto_tarray_tests)
    set_tests_properties(stx_skia_auto_tarray_contract PROPERTIES TIMEOUT 30)

    add_executable(stx_skia_auto_tmalloc_tests tests/auto_tmalloc.cpp)
    target_link_libraries(stx_skia_auto_tmalloc_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_auto_tmalloc_contract COMMAND stx_skia_auto_tmalloc_tests)
    set_tests_properties(stx_skia_auto_tmalloc_contract PROPERTIES TIMEOUT 30)

    add_executable(stx_skia_auto_malloc_tests tests/auto_malloc.cpp)
    target_link_libraries(stx_skia_auto_malloc_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_auto_malloc_contract COMMAND stx_skia_auto_malloc_tests)
    set_tests_properties(stx_skia_auto_malloc_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_writer32_tests tests/writer32.cpp)
    target_link_libraries(stx_skia_writer32_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_writer32_contract COMMAND stx_skia_writer32_tests)
    set_tests_properties(stx_skia_writer32_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_read_buffer_tests tests/read_buffer.cpp)
    target_link_libraries(stx_skia_read_buffer_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_read_buffer_contract COMMAND stx_skia_read_buffer_tests)
    set_tests_properties(stx_skia_read_buffer_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_flattenable_stream_tests tests/flattenable_stream.cpp)
    target_link_libraries(stx_skia_flattenable_stream_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_flattenable_stream_contract COMMAND stx_skia_flattenable_stream_tests)
    set_tests_properties(stx_skia_flattenable_stream_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_sort_tests tests/sort.cpp)
    target_link_libraries(stx_skia_sort_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_sort_contract COMMAND stx_skia_sort_tests)
    set_tests_properties(stx_skia_sort_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_td_array_tests tests/td_array.cpp)
    target_link_libraries(stx_skia_td_array_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_td_array_contract COMMAND stx_skia_td_array_tests)
    set_tests_properties(stx_skia_td_array_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_synchronization_tests tests/synchronization.cpp)
    target_link_libraries(stx_skia_synchronization_tests PRIVATE stx_skia Threads::Threads)
    add_test(NAME stx_skia_synchronization_contract COMMAND stx_skia_synchronization_tests)
    set_tests_properties(stx_skia_synchronization_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_discardable_pool_tests tests/discardable_pool.cpp)
    target_link_libraries(stx_skia_discardable_pool_tests PRIVATE stx_skia Threads::Threads)
    add_test(NAME stx_skia_discardable_pool_contract COMMAND stx_skia_discardable_pool_tests)
    set_tests_properties(stx_skia_discardable_pool_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_intrusive_list_tests tests/intrusive_list.cpp)
    target_link_libraries(stx_skia_intrusive_list_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_intrusive_list_contract COMMAND stx_skia_intrusive_list_tests)
    set_tests_properties(stx_skia_intrusive_list_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_deferred_image_tests tests/deferred_image.cpp)
    target_link_libraries(stx_skia_deferred_image_tests PRIVATE stx_skia Threads::Threads)
    add_test(NAME stx_skia_deferred_image_contract COMMAND stx_skia_deferred_image_tests)
    add_executable(stx_skia_hash_storage_tests tests/hash_storage.cpp)
    target_link_libraries(stx_skia_hash_storage_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_hash_storage_contract COMMAND stx_skia_hash_storage_tests)
    set_tests_properties(stx_skia_hash_storage_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_cache_invalidation_tests tests/cache_invalidation.cpp)
    target_link_libraries(stx_skia_cache_invalidation_tests PRIVATE stx_skia Threads::Threads)
    add_test(NAME stx_skia_cache_invalidation_contract COMMAND stx_skia_cache_invalidation_tests)
    set_tests_properties(stx_skia_cache_invalidation_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_resource_cache_tests tests/resource_cache.cpp)
    target_link_libraries(stx_skia_resource_cache_tests PRIVATE stx_skia Threads::Threads)
    add_test(NAME stx_skia_resource_cache_contract COMMAND stx_skia_resource_cache_tests)
    set_tests_properties(stx_skia_resource_cache_contract PROPERTIES TIMEOUT 30)
    add_executable(stx_skia_bitmap_cache_tests tests/bitmap_cache.cpp)
    target_link_libraries(stx_skia_bitmap_cache_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_bitmap_cache_contract COMMAND stx_skia_bitmap_cache_tests)
    set_tests_properties(stx_skia_bitmap_cache_contract PROPERTIES TIMEOUT 20)
    # Link the alternate factory explicitly into this test. The default HQ
    # archive object is not extracted; selected_factory verifies that distinction.
    set(stx_mipmap_draw_source skia/src/core/SkMipmapDrawDownSampler.cpp)
    add_executable(stx_skia_mipmap_draw_tests tests/mipmap_draw.cpp ${stx_mipmap_draw_source})
    target_link_libraries(stx_skia_mipmap_draw_tests PRIVATE stx_skia)
    target_compile_definitions(stx_skia_mipmap_draw_tests PRIVATE SK_USE_DRAWING_MIPMAP_DOWNSAMPLER=1)
    add_test(NAME stx_skia_mipmap_draw_contract COMMAND stx_skia_mipmap_draw_tests)
    add_executable(stx_skia_mipmap_tests tests/mipmap.cpp)
    target_link_libraries(stx_skia_mipmap_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_mipmap_contract COMMAND stx_skia_mipmap_tests)
    add_executable(stx_skia_raster_image_tests tests/raster_image.cpp)
    target_link_libraries(stx_skia_raster_image_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_raster_image_contract COMMAND stx_skia_raster_image_tests)
    add_executable(stx_skia_surface_tests tests/surface.cpp)
    target_link_libraries(stx_skia_surface_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_surface_contract COMMAND stx_skia_surface_tests)
    add_executable(stx_skia_external_glyph_mask_tests tests/external_glyph_mask.cpp)
    target_link_libraries(stx_skia_external_glyph_mask_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_external_glyph_mask_contract COMMAND stx_skia_external_glyph_mask_tests)
    if(STX_SKIA_ISA STREQUAL "baseline")
        add_executable(stx_skia_mask_simd_tests tests/mask_simd.cpp)
        target_link_libraries(stx_skia_mask_simd_tests PRIVATE stx_skia)
        add_test(NAME stx_skia_mask_simd_contract COMMAND stx_skia_mask_simd_tests)
    endif()
    add_executable(stx_skia_raster_pipeline_tests tests/raster_pipeline.cpp)
    target_link_libraries(stx_skia_raster_pipeline_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_raster_pipeline_contract COMMAND stx_skia_raster_pipeline_tests)
    add_executable(stx_skia_raster_pipeline_corpus_tests tests/raster_pipeline_corpus.cpp)
    target_link_libraries(stx_skia_raster_pipeline_corpus_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_raster_pipeline_corpus_contract COMMAND stx_skia_raster_pipeline_corpus_tests)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_raster_pipeline_corpus_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_executable(stx_skia_arena_alloc_tests tests/arena_alloc.cpp)
    target_link_libraries(stx_skia_arena_alloc_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_arena_alloc_contract COMMAND stx_skia_arena_alloc_tests)
    add_executable(stx_skia_tblock_list_tests tests/tblock_list.cpp)
    target_link_libraries(stx_skia_tblock_list_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_tblock_list_contract COMMAND stx_skia_tblock_list_tests)
    add_executable(stx_skia_raster_clip_stack_tests tests/raster_clip_stack.cpp)
    target_link_libraries(stx_skia_raster_clip_stack_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_raster_clip_stack_contract COMMAND stx_skia_raster_clip_stack_tests)
    # Each mode violates one Release-checked precondition and must stop the program.
    foreach(mode IN ITEMS resize-saved negative-size negative-construction unmatched-restore)
        add_test(NAME stx_skia_raster_clip_stack_stops_${mode}
                 COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_raster_clip_stack_tests>
                         -DMODE=--${mode} -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    endforeach()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_raster_clip_stack_tests PRIVATE -ffp-contract=off)
    endif()
    add_executable(stx_skia_android_clip_tests tests/android_clip.cpp)
    target_link_libraries(stx_skia_android_clip_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_android_clip_contract COMMAND stx_skia_android_clip_tests)
    # Each mode violates one Release-checked precondition and must stop the program.
    foreach(mode IN ITEMS restrict-twice restrict-in-layer null-region)
        add_test(NAME stx_skia_android_clip_stops_${mode}
                 COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_android_clip_tests>
                         -DMODE=--${mode} -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    endforeach()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_android_clip_tests PRIVATE -ffp-contract=off)
    endif()
    add_executable(stx_skia_patch_utils_tests tests/patch_utils.cpp)
    target_link_libraries(stx_skia_patch_utils_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_patch_utils_contract COMMAND stx_skia_patch_utils_tests)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_patch_utils_tests PRIVATE -ffp-contract=off)
    endif()
    add_executable(stx_skia_memset_tests tests/memset.cpp)
    target_link_libraries(stx_skia_memset_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_memset_contract COMMAND stx_skia_memset_tests)
    add_executable(stx_skia_stream_core_tests tests/stream_core.cpp)
    target_link_libraries(stx_skia_stream_core_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_stream_core_contract COMMAND stx_skia_stream_core_tests)
    add_executable(stx_skia_numeric_core_tests tests/numeric_core.cpp)
    target_link_libraries(stx_skia_numeric_core_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_numeric_core_contract COMMAND stx_skia_numeric_core_tests)
    add_executable(stx_skia_template_core_tests tests/template_core.cpp)
    target_link_libraries(stx_skia_template_core_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_template_core_contract COMMAND stx_skia_template_core_tests)
    # Each mode violates one Release-checked precondition and must stop the program.
    foreach(mode IN ITEMS zip-index zip-subspan zip-first zip-unequal lazy-empty cow-null
                          span-copy-unequal)
        add_test(NAME stx_skia_template_core_stops_${mode}
                 COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_template_core_tests>
                         -DMODE=--${mode} -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    endforeach()
    add_executable(stx_skia_buffer_core_tests tests/buffer_core.cpp)
    target_link_libraries(stx_skia_buffer_core_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_buffer_core_contract COMMAND stx_skia_buffer_core_tests)
    # Each mode violates one Release-checked precondition and must stop the program.
    foreach(mode IN ITEMS write-past-end pad-past-end reader-null-data table-index
                          table-zero-element table-proc-zero-element table-size-overflow)
        add_test(NAME stx_skia_buffer_core_stops_${mode}
                 COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_buffer_core_tests>
                         -DMODE=--${mode} -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    endforeach()
    # SkBorrowedData is stx_skia's own; the stop mode keeps an image past the borrow.
    add_executable(stx_skia_borrowed_data_tests tests/borrowed_data.cpp)
    target_link_libraries(stx_skia_borrowed_data_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_borrowed_data_contract COMMAND stx_skia_borrowed_data_tests)
    add_test(NAME stx_skia_borrowed_data_stops_outlive
             COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_borrowed_data_tests>
                     -DMODE=--outlive -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    # The drawing kernels against the canvas calls they replace, byte for byte.
    add_executable(stx_skia_draw_kernel_tests tests/draw_kernels.cpp)
    target_link_libraries(stx_skia_draw_kernel_tests PRIVATE stx_skia)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_draw_kernel_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_test(NAME stx_skia_draw_kernel_contract COMMAND stx_skia_draw_kernel_tests)
    set_tests_properties(stx_skia_draw_kernel_contract PROPERTIES TIMEOUT 60)
    # The blitters against GUI.Forms' compositor's per-pixel arithmetic, byte for byte; no Skia.
    add_executable(stx_skia_blit_kernel_tests tests/blit_kernels.cpp)
    target_link_libraries(stx_skia_blit_kernel_tests PRIVATE stx_skia_blit)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_blit_kernel_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_test(NAME stx_skia_blit_kernel_contract COMMAND stx_skia_blit_kernel_tests)
    set_tests_properties(stx_skia_blit_kernel_contract PROPERTIES TIMEOUT 60)
    # The generators against the canvas and per-pixel references, and on two threads with
    # separate scratch.
    add_executable(stx_skia_generator_kernel_tests tests/generator_kernels.cpp)
    target_link_libraries(stx_skia_generator_kernel_tests PRIVATE stx_skia Threads::Threads)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_generator_kernel_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_test(NAME stx_skia_generator_kernel_contract COMMAND stx_skia_generator_kernel_tests)
    set_tests_properties(stx_skia_generator_kernel_contract PROPERTIES TIMEOUT 60)
    # The glyph run blend against the old painter's plane and blend, byte for byte; no Skia.
    add_executable(stx_skia_glyph_kernel_tests tests/glyph_kernels.cpp)
    target_link_libraries(stx_skia_glyph_kernel_tests PRIVATE stx_skia_blit)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_glyph_kernel_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_test(NAME stx_skia_glyph_kernel_contract COMMAND stx_skia_glyph_kernel_tests)
    set_tests_properties(stx_skia_glyph_kernel_contract PROPERTIES TIMEOUT 60)
    # The box shadows against the canvas, within the measured difference per kind.
    add_executable(stx_skia_shadow_kernel_tests tests/shadow_kernels.cpp)
    target_link_libraries(stx_skia_shadow_kernel_tests PRIVATE stx_skia)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_shadow_kernel_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_test(NAME stx_skia_shadow_kernel_contract COMMAND stx_skia_shadow_kernel_tests)
    set_tests_properties(stx_skia_shadow_kernel_contract PROPERTIES TIMEOUT 60)
    # The gradient fill against a per-pixel reference, byte for byte; no Skia.
    add_executable(stx_skia_gradient_kernel_tests tests/gradient_kernels.cpp)
    target_link_libraries(stx_skia_gradient_kernel_tests PRIVATE stx_skia_blit stxlib::algorithms)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_gradient_kernel_tests PRIVATE -fno-rtti -ffp-contract=off)
    endif()
    add_test(NAME stx_skia_gradient_kernel_contract COMMAND stx_skia_gradient_kernel_tests)
    set_tests_properties(stx_skia_gradient_kernel_contract PROPERTIES TIMEOUT 60)
    add_executable(stx_skia_canvas_restore_tests tests/canvas_restore.cpp)
    target_link_libraries(stx_skia_canvas_restore_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_canvas_restore_contract COMMAND stx_skia_canvas_restore_tests)
    foreach(mode IN ITEMS restore-empty restore-to-zero restore-to-above)
        add_test(NAME stx_skia_canvas_restore_stops_${mode}
                 COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_canvas_restore_tests>
                         -DMODE=--${mode} -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    endforeach()
    # The process-scope class: Skia's process state is filled only inside the
    # host's scope (tests/process_scope.cpp). Fresh processes: hooked, and
    # the negative control without hooks.
    add_executable(stx_skia_process_scope_tests tests/process_scope.cpp)
    target_link_libraries(stx_skia_process_scope_tests PRIVATE stx_skia Threads::Threads)
    add_test(NAME stx_skia_process_scope_contract COMMAND stx_skia_process_scope_tests hooked)
    add_test(NAME stx_skia_process_scope_control COMMAND stx_skia_process_scope_tests control)
    add_test(NAME stx_skia_process_scope_concurrent COMMAND stx_skia_process_scope_tests concurrent)
    # The same class seen through STXlib's allocator, which Skia's sk_malloc
    # family uses: the worker as a ManagedThread, whose arena must lend
    # nothing once it ends; and that half's negative control.
    if(NOT EMSCRIPTEN)
        add_test(NAME stx_skia_process_scope_managed COMMAND stx_skia_process_scope_tests managed)
        add_test(NAME stx_skia_process_scope_managed_control COMMAND stx_skia_process_scope_tests managed-control)
    endif()
    add_executable(stx_skia_graphics_shutdown_tests tests/graphics_shutdown.cpp)
    target_link_libraries(stx_skia_graphics_shutdown_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_graphics_shutdown_contract COMMAND stx_skia_graphics_shutdown_tests)
    foreach(mode IN ITEMS data-after cache-after surface-after twice restart-running restart-twice
                          data-after-second)
        add_test(NAME stx_skia_graphics_shutdown_stops_${mode}
                 COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_graphics_shutdown_tests>
                         -DMODE=--${mode} -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    endforeach()
    add_test(NAME stx_skia_unpremultiply_stops_alpha_256
             COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_unpremultiply_tests>
                     -DMODE=--alpha-256 -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    add_executable(stx_skia_utf_core_tests tests/utf_core.cpp)
    target_link_libraries(stx_skia_utf_core_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_utf_core_contract COMMAND stx_skia_utf_core_tests)
    add_executable(stx_skia_arena_core_tests tests/arena_core.cpp)
    target_link_libraries(stx_skia_arena_core_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_arena_core_contract COMMAND stx_skia_arena_core_tests)
    add_executable(stx_skia_block_list_core_tests tests/block_list_core.cpp)
    target_link_libraries(stx_skia_block_list_core_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_block_list_core_contract COMMAND stx_skia_block_list_core_tests)
    # A self-steal violates a Release-checked precondition and must stop the program.
    add_test(NAME stx_skia_block_list_core_stops_steal-self
             COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_block_list_core_tests>
                     -DMODE=--steal-self -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    add_executable(stx_skia_tarray_core_tests tests/tarray_core.cpp)
    target_link_libraries(stx_skia_tarray_core_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_tarray_core_contract COMMAND stx_skia_tarray_core_tests)
    # Each mode violates one Release-checked precondition and must stop the program.
    foreach(mode IN ITEMS index-past-end index-negative front-empty back-empty pop-empty
                          append-past-live)
        add_test(NAME stx_skia_tarray_core_stops_${mode}
                 COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_tarray_core_tests>
                         -DMODE=--${mode} -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    endforeach()
    add_executable(stx_skia_string_core_tests tests/string_core.cpp)
    target_link_libraries(stx_skia_string_core_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_string_core_contract COMMAND stx_skia_string_core_tests)
    # Each mode violates one Release-checked precondition and must stop the program. The two
    # too-long modes need lengths past 32 bits, so they exist only where size_t is 64 bits.
    set(stx_skia_string_core_stops insert-null equals-null)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        list(APPEND stx_skia_string_core_stops insert-too-long set-too-long)
    endif()
    foreach(mode IN LISTS stx_skia_string_core_stops)
        add_test(NAME stx_skia_string_core_stops_${mode}
                 COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:stx_skia_string_core_tests>
                         -DMODE=--${mode} -DTRAP=${stx_skia_release_trap} -DRUNNER=${stx_skia_runner}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_stop.cmake)
    endforeach()
    add_executable(stx_skia_tiled_clip_shader_tests tests/tiled_clip_shader.cpp)
    target_link_libraries(stx_skia_tiled_clip_shader_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_tiled_clip_shader_contract COMMAND stx_skia_tiled_clip_shader_tests)
    add_executable(stx_skia_shader_blend_tests tests/shader_blend.cpp)
    target_link_libraries(stx_skia_shader_blend_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_shader_blend_contract COMMAND stx_skia_shader_blend_tests)
    add_executable(stx_skia_paint_tests tests/paint.cpp)
    target_link_libraries(stx_skia_paint_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_paint_contract COMMAND stx_skia_paint_tests)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_paint_tests PRIVATE -ffp-contract=off)
    endif()
    add_executable(stx_skia_layer_tests tests/layers.cpp)
    target_link_libraries(stx_skia_layer_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_layer_contract COMMAND stx_skia_layer_tests)
    add_executable(stx_skia_render_tests tests/render.cpp)
    target_link_libraries(stx_skia_render_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_render_contract COMMAND stx_skia_render_tests)
    # The instruction-set workload (docs/ISA_PROFILES.md): a corpus program, and with
    # --benchmark the timing that tools/measure_isa.py runs.
    add_executable(stx_skia_isa_workload_tests tests/isa_workload.cpp)
    target_link_libraries(stx_skia_isa_workload_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_isa_workload_contract COMMAND stx_skia_isa_workload_tests
        ${CMAKE_CURRENT_BINARY_DIR}/isa-workload-contract.raw
        ${CMAKE_CURRENT_BINARY_DIR}/isa-workload-contract-highp.raw)
    add_test(NAME stx_skia_isa_workload_reader COMMAND stx_skia_isa_workload_tests --check-reader)
    if(STX_SKIA_ISA STREQUAL "baseline" AND "RP" IN_LIST stx_skia_autovec_families)
        foreach(path IN ITEMS default intrinsics autovectorized)
            add_test(NAME stx_skia_raster_pipeline_${path}
                COMMAND stx_skia_raster_pipeline_tests ${path})
        endforeach()
        set_tests_properties(stx_skia_raster_pipeline_default PROPERTIES
            ENVIRONMENT_MODIFICATION "STX_SIMD_PATH=unset:")
    endif()
    # The SIMD tiers (include/stx_skia/simd.hpp): on x86-64 baseline builds, the workload at
    # avx2_fma against vector128, within tests/simd_tier_bounds.txt.
    if(stx_skia_ml3_units)
        foreach(path IN ITEMS intrinsics autovectorized)
            add_test(NAME stx_skia_simd_tier_contract_${path} COMMAND ${CMAKE_COMMAND}
                -DWORKLOAD=$<TARGET_FILE:stx_skia_isa_workload_tests>
                -DBOUNDS=${CMAKE_CURRENT_SOURCE_DIR}/tests/simd_tier_bounds.txt
                -DSIMD_PATH=${path} -DOUT=${CMAKE_CURRENT_BINARY_DIR}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/simd_tiers.cmake)
            set_tests_properties(stx_skia_simd_tier_contract_${path} PROPERTIES SKIP_REGULAR_EXPRESSION "SKIPPED:")
        endforeach()
    endif()
    # The SIMD paths (include/stx_skia/simd.hpp, Path): the workload on the autovectorized path
    # against the intrinsics path at each level this build has, within
    # tests/simd_path_bounds.txt.
    if(STX_SKIA_ISA STREQUAL "baseline")
        set(stx_skia_path_levels vector128)
        if(stx_skia_ml3_units)
            list(APPEND stx_skia_path_levels avx2_fma)
        endif()
        string(REPLACE ";" "," stx_skia_path_level_list "${stx_skia_path_levels}")
        add_test(NAME stx_skia_simd_path_contract COMMAND ${CMAKE_COMMAND}
            -DWORKLOAD=$<TARGET_FILE:stx_skia_isa_workload_tests>
            -DBOUNDS=${CMAKE_CURRENT_SOURCE_DIR}/tests/simd_path_bounds.txt
            -DLEVELS=${stx_skia_path_level_list} -DRUNNER=${stx_skia_runner}
            -DOUT=${CMAKE_CURRENT_BINARY_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/simd_paths.cmake)
    endif()
    add_executable(stx_skia_swizzle_tests tests/swizzle.cpp)
    target_link_libraries(stx_skia_swizzle_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_swizzle_contract COMMAND stx_skia_swizzle_tests)
    add_executable(stx_skia_swizzle_only tests/installed/swizzle_only.cpp)
    target_link_libraries(stx_skia_swizzle_only PRIVATE stx_skia_swizzle)
    add_test(NAME stx_skia_swizzle_without_skia COMMAND stx_skia_swizzle_only)
    add_executable(stx_skia_storage_tests tests/pixel_storage.cpp)
    target_link_libraries(stx_skia_storage_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_pixel_storage COMMAND stx_skia_storage_tests)
    add_executable(stx_skia_data_tests tests/data.cpp)
    target_link_libraries(stx_skia_data_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_data_contract COMMAND stx_skia_data_tests)
    add_executable(stx_skia_pixel_ref_tests tests/pixel_ref.cpp)
    target_link_libraries(stx_skia_pixel_ref_tests PRIVATE stx_skia Threads::Threads)
    add_test(NAME stx_skia_pixel_ref_contract COMMAND stx_skia_pixel_ref_tests)
    add_executable(stx_skia_ownership_view_tests tests/ownership_views.cpp)
    target_link_libraries(stx_skia_ownership_view_tests PRIVATE stx_skia Threads::Threads)
    add_test(NAME stx_skia_ownership_view_contract COMMAND stx_skia_ownership_view_tests)
    add_executable(stx_skia_pixel_extent_tests tests/pixel_extent.cpp)
    target_link_libraries(stx_skia_pixel_extent_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_pixel_extent_contract COMMAND stx_skia_pixel_extent_tests)
    add_executable(stx_skia_oracle_tests tests/oracle.cpp)
    target_link_libraries(stx_skia_oracle_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_oracle_contract COMMAND stx_skia_oracle_tests)
    add_executable(stx_skia_unpremultiply_tests tests/unpremultiply.cpp)
    target_link_libraries(stx_skia_unpremultiply_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_unpremultiply_contract COMMAND stx_skia_unpremultiply_tests)
    add_executable(stx_skia_pixel_conversion_tests tests/pixel_conversion.cpp)
    target_link_libraries(stx_skia_pixel_conversion_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_pixel_conversion_contract COMMAND stx_skia_pixel_conversion_tests)
    add_executable(stx_skia_pixmap_tests tests/pixmap.cpp)
    target_link_libraries(stx_skia_pixmap_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_pixmap_contract COMMAND stx_skia_pixmap_tests)
    add_executable(stx_skia_mask_tests tests/mask.cpp)
    target_link_libraries(stx_skia_mask_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_mask_contract COMMAND stx_skia_mask_tests)
    add_executable(stx_skia_cached_data_tests tests/cached_data.cpp)
    target_link_libraries(stx_skia_cached_data_tests PRIVATE stx_skia Threads::Threads)
    add_test(NAME stx_skia_cached_data_contract COMMAND stx_skia_cached_data_tests)
    add_executable(stx_skia_mask_filter_tests tests/mask_filter.cpp)
    target_link_libraries(stx_skia_mask_filter_tests PRIVATE stx_skia)
    add_test(NAME stx_skia_mask_filter_contract COMMAND stx_skia_mask_filter_tests)
    add_executable(stx_skia_core_bounds_tests tests/core_bounds.cpp)
    target_link_libraries(stx_skia_core_bounds_tests PRIVATE stx_skia)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_core_bounds_tests PRIVATE -fno-rtti)
    endif()
    add_test(NAME stx_skia_core_bounds_contract COMMAND stx_skia_core_bounds_tests)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_auto_malloc_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_auto_tmalloc_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_auto_tarray_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_auto_stmalloc_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_auto_starray_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_template_helper_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_allocation_primitive_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_tarray_construction_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_deque_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_aligned_storage_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_container_capacity_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_writer32_tests PRIVATE -fno-rtti -ffp-contract=off)
        target_compile_options(stx_skia_read_buffer_tests PRIVATE -fno-rtti -ffp-contract=off)
        target_compile_options(stx_skia_flattenable_stream_tests PRIVATE -fno-rtti -ffp-contract=off)
        target_compile_options(stx_skia_sort_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_td_array_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_synchronization_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_discardable_pool_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_intrusive_list_tests PRIVATE -fno-rtti -ffp-contract=off)
        target_compile_options(stx_skia_deferred_image_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_raster_image_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_arena_alloc_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_tblock_list_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_raster_clip_stack_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_android_clip_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_patch_utils_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_memset_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_isa_workload_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_stream_core_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_string_core_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_tarray_core_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_block_list_core_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_arena_core_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_utf_core_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_buffer_core_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_template_core_tests PRIVATE -fno-rtti -ffp-contract=off)
        target_compile_options(stx_skia_numeric_core_tests PRIVATE -fno-rtti -ffp-contract=off)
        target_compile_options(stx_skia_tiled_clip_shader_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_mipmap_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_mipmap_draw_tests PRIVATE -fno-rtti -fno-exceptions -ffp-contract=off)
        target_compile_options(stx_skia_hash_storage_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_cache_invalidation_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_resource_cache_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_bitmap_cache_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_surface_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_paint_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_mask_filter_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_cached_data_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_pixel_ref_tests PRIVATE -fno-rtti)
        target_compile_options(stx_skia_ownership_view_tests PRIVATE -fno-rtti)
    endif()
    # Every corpus program (tests/corpora.txt) takes tests/corpus_tier.cpp's initializer, so
    # STX_SIMD_LEVEL and STX_SIMD_PATH run it at that SIMD tier and path
    # (tools/compare_isa.py --tiers).
    add_library(stx_skia_corpus_tier OBJECT tests/corpus_tier.cpp)
    target_link_libraries(stx_skia_corpus_tier PRIVATE stx_skia)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(stx_skia_corpus_tier PRIVATE -fno-rtti)
    endif()
    file(STRINGS tests/corpora.txt stx_skia_corpus_lines REGEX "^[^#]")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tests/corpora.txt)
    foreach(stx_skia_corpus_line IN LISTS stx_skia_corpus_lines)
        string(REGEX MATCH "^[^ \t]+" stx_skia_corpus_program "${stx_skia_corpus_line}")
        if(NOT TARGET ${stx_skia_corpus_program})
            message(FATAL_ERROR "tests/corpora.txt names ${stx_skia_corpus_program}, which is not a target")
        endif()
        target_sources(${stx_skia_corpus_program} PRIVATE $<TARGET_OBJECTS:stx_skia_corpus_tier>)
    endforeach()
endif()

if(NOT STX_SKIA_INSTALL)
    return()
endif()
install(TARGETS stx_skia stx_skia_swizzle stx_skia_blit EXPORT stx_skiaTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(DIRECTORY skia/include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/stx_skia/skia/include
    FILES_MATCHING PATTERN "*.h"
    PATTERN "android" EXCLUDE
    PATTERN "codec" EXCLUDE
    PATTERN "docs" EXCLUDE
    PATTERN "encode" EXCLUDE
    PATTERN "gpu" EXCLUDE
    PATTERN "ports" EXCLUDE
    PATTERN "svg" EXCLUDE
    PATTERN "third_party" EXCLUDE
    PATTERN "chromium" EXCLUDE
    PATTERN "mac" EXCLUDE
    PATTERN "Sk1DPathEffect.h" EXCLUDE
    PATTERN "Sk2DPathEffect.h" EXCLUDE
    PATTERN "SkCornerPathEffect.h" EXCLUDE
    PATTERN "SkDiscretePathEffect.h" EXCLUDE
    PATTERN "SkHighContrastFilter.h" EXCLUDE
    PATTERN "SkTableMaskFilter.h" EXCLUDE
    PATTERN "SkTrimPathEffect.h" EXCLUDE
    PATTERN "SkPerlinNoiseShader.h" EXCLUDE
    PATTERN "SkAnySubclass.h" EXCLUDE
    PATTERN "SkEncodedInfo.h" EXCLUDE
    PATTERN "SkExif.h" EXCLUDE
    PATTERN "SkGainmapInfo.h" EXCLUDE
    PATTERN "SkHdrMetadata.h" EXCLUDE
    PATTERN "SkJpegGainmapEncoder.h" EXCLUDE
    PATTERN "SkJpegMetadataDecoder.h" EXCLUDE
    PATTERN "SkXmp.h" EXCLUDE)
install(FILES skia/modules/skcms/skcms.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/stx_skia/skia/modules/skcms)
install(FILES skia/modules/skcms/src/skcms_public.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/stx_skia/skia/modules/skcms/src)
stx_skia_install_package()
