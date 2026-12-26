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
string(REPLACE "|" ";" runner "${RUNNER}")
# The same pixels must be produced even when both tables agree on a
# target-specific answer. These are the shared x86, ARM64 and Wasm
# recordings of the 12 scenes, including the legacy selection.
set(default_hash b59e9abcceea1505d528aa21ec060789922f94cfae236e3adaea3d80c8569081)
set(highp_hash 85658f7751820e165c2afc01ee47c8eacc7cc50071993b3ea66dc10460ae5586)
set(legacy_hash f69ea49c61672eaad520aba883958f5ab02c15c9ce1b0499d39ad7f55ca0f9c4)
set(failed FALSE)
foreach(level IN LISTS levels)
    set(skipped FALSE)
    foreach(path IN ITEMS intrinsics autovectorized)
        set(stem ${OUT}/simd-path-${level}-${path})
        set(dispatch --dispatch)
        set(environment STX_SIMD_LEVEL=${level} STX_SIMD_PATH=${path})
        # Emscripten's environment need not inherit the parent process.
        if(runner)
            set(environment --unset=STX_SIMD_LEVEL --unset=STX_SIMD_PATH)
            set(dispatch --dispatch-${path})
        endif()
        execute_process(COMMAND ${CMAKE_COMMAND} -E env ${environment}
                ${runner} ${WORKLOAD} ${dispatch} ${stem}.raw ${stem}-highp.raw ${stem}-legacy.raw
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
        if(NOT skipped)
            if(level STREQUAL "avx2_fma")
                set(strides "raster_highp=8 raster_lowp=16")
            else()
                set(strides "raster_highp=4 raster_lowp=8")
            endif()
            if(NOT errors MATCHES "${strides}\n")
                message(FATAL_ERROR "unexpected raster strides at ${level} on ${path}: ${errors}")
            endif()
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
        foreach(path IN ITEMS intrinsics autovectorized)
            file(SHA256 "${OUT}/simd-path-${level}-${path}${suffix}.raw" actual)
            if(NOT actual STREQUAL "${${label}_hash}")
                message("${level} ${path} ${label} differs from the shared recording: ${actual}")
                set(failed TRUE)
            endif()
        endforeach()
        execute_process(COMMAND ${runner} ${WORKLOAD} --compare ${BOUNDS} ${label}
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
    message(FATAL_ERROR "SIMD path or cross-architecture pixel agreement failed")
endif()
