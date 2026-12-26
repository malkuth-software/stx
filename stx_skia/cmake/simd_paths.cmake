# The SIMD path comparison (include/stx_skia/simd.hpp, Path; docs/ISA_PROFILES.md "SIMD paths").
# At each level in LEVELS (comma-separated: vector128, and avx2_fma on x86-64 baseline builds),
# runs the instruction-set workload once with STX_SIMD_PATH=intrinsics and once with
# STX_SIMD_PATH=autovectorized, each after SkGraphics::Init(), and compares the recordings
# (default and high precision through the raster pipeline, and legacy through Skia's own blitter
# choice) case by case against tests/simd_path_bounds.txt. Every case's difference is printed. A
# level this machine cannot run is reported as skipped; vector128 always runs.
#   cmake -DWORKLOAD=<program> -DBOUNDS=<bounds file> -DLEVELS=<levels> -DOUT=<directory>
#         -P simd_paths.cmake
string(REPLACE "," ";" levels "${LEVELS}")
set(failed FALSE)
foreach(level IN LISTS levels)
    set(skipped FALSE)
    foreach(path IN ITEMS intrinsics autovectorized)
        set(stem ${OUT}/simd-path-${level}-${path})
        execute_process(COMMAND ${CMAKE_COMMAND} -E env STX_SIMD_LEVEL=${level} STX_SIMD_PATH=${path}
                ${WORKLOAD} --dispatch ${stem}.raw ${stem}-highp.raw ${stem}-legacy.raw
            RESULT_VARIABLE status ERROR_VARIABLE errors OUTPUT_QUIET)
        if(NOT status EQUAL 0)
            message(FATAL_ERROR "the workload at ${level} on ${path} failed (${status}): ${errors}")
        endif()
        string(REGEX MATCH "level=[^\n]*" selected_level "${errors}")
        string(REGEX MATCH "path=[^\n]*" selected_path "${errors}")
        if(NOT selected_path STREQUAL "path=${path}")
            message(FATAL_ERROR "a ${path} request selected '${selected_path}'")
        endif()
        if(level STREQUAL "avx2_fma" AND NOT selected_level STREQUAL "level=avx2-fma-256")
            set(skipped TRUE)
        endif()
        if(level STREQUAL "vector128" AND NOT selected_level MATCHES "^level=(sse2|neon|wasm-simd)-128$")
            message(FATAL_ERROR "a vector128 request selected '${selected_level}'")
        endif()
    endforeach()
    if(skipped)
        message("skipped ${level}: this machine cannot run it")
        continue()
    endif()
    foreach(label IN ITEMS default highp legacy)
        set(suffix "")
        if(NOT label STREQUAL "default")
            set(suffix "-${label}")
        endif()
        execute_process(COMMAND ${WORKLOAD} --compare ${BOUNDS} ${label}
                ${OUT}/simd-path-${level}-intrinsics${suffix}.raw
                ${OUT}/simd-path-${level}-autovectorized${suffix}.raw
            RESULT_VARIABLE status OUTPUT_VARIABLE report)
        message("${level} ${label}:\n${report}")
        if(NOT status EQUAL 0)
            set(failed TRUE)
        endif()
    endforeach()
endforeach()
if(failed)
    message(FATAL_ERROR "the autovectorized path differs from the intrinsics path beyond "
        "tests/simd_path_bounds.txt")
endif()
