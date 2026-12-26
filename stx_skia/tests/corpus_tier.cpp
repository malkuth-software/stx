// Linked into every corpus program (tests/corpora.txt; CMakeLists.txt): with STX_SIMD_LEVEL or
// STX_SIMD_PATH set, the program runs at that SIMD tier and path instead of the build's baseline
// intrinsics.
//
// A corpus program that never calls SkGraphics::Init() runs the baseline intrinsics
// (include/stx_skia/simd.hpp). When either variable is set, this object's initializer calls
// SkGraphics::Init() before main, so the selected tier's and path's kernels are installed, and
// prints "stx_skia corpus tier: <level>" and "stx_skia corpus path: <path>" to standard error,
// each on its own line. tools/compare_isa.py --tiers runs every corpus program at each tier the
// machine can run on each path and requires the same bytes everywhere. Without either variable
// nothing happens, so the recorded corpora stay the baseline's.

#include "include/core/SkGraphics.h"
#include "stx_skia/simd.hpp"

#include <cstdio>
#include <cstdlib>

namespace {

bool select_requested_tier() {
    const bool level_requested = std::getenv("STX_SIMD_LEVEL") != nullptr;
    const bool path_requested = std::getenv("STX_SIMD_PATH") != nullptr;
    if (!level_requested && !path_requested) return false;
    SkGraphics::Init();
    std::fprintf(stderr, "stx_skia corpus tier: %s\n",
                 stx_skia::simd::level_name(stx_skia::simd::selected_level()));
    std::fprintf(stderr, "stx_skia corpus path: %s\n",
                 stx_skia::simd::path_name(stx_skia::simd::selected_path()));
    return true;
}

[[maybe_unused]] const bool requested_tier_selected = select_requested_tier();

} // namespace
