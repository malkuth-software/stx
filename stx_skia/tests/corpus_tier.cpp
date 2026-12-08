// Linked into every corpus program (tests/corpora.txt; CMakeLists.txt): with STX_SIMD_LEVEL
// set, the program runs at that SIMD tier instead of the build's baseline.
//
// A corpus program that never calls SkGraphics::Init() runs the baseline kernels
// (include/stx_skia/simd.hpp). When STX_SIMD_LEVEL names a level, this object's initializer
// calls SkGraphics::Init() before main, so the tier's kernels are installed, and prints
// "stx_skia corpus tier: <name>" to standard error. tools/compare_isa.py --tiers runs every
// corpus program at each tier the machine can run and requires the same bytes at every tier.
// Without the variable nothing happens, so the recorded corpora stay the baseline's.

#include "include/core/SkGraphics.h"
#include "stx_skia/simd.hpp"

#include <cstdio>
#include <cstdlib>

namespace {

bool select_requested_tier() {
    if (std::getenv("STX_SIMD_LEVEL") == nullptr) return false;
    SkGraphics::Init();
    std::fprintf(stderr, "stx_skia corpus tier: %s\n",
                 stx_skia::simd::level_name(stx_skia::simd::selected_level()));
    return true;
}

[[maybe_unused]] const bool requested_tier_selected = select_requested_tier();

} // namespace
