#include "include/core/SkGraphics.h"
#include "src/core/SkOpts.h"
#include "src/core/SkMemset.h"
#include "src/core/SkVx.h"
#include "stx_skia/simd.hpp"
#include "src/core/SkRasterPipeline.h"
#include "src/core/SkRasterPipelineOpList.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>

extern bool gForceHighPrecisionRasterPipeline;

namespace {
constexpr size_t stride = 211;
constexpr size_t rows = 5;
constexpr uint32_t sentinel = 0x3f7a9521U;
using Pixels = std::array<uint32_t, stride * rows>;

uint32_t swap_red_blue(uint32_t pixel) {
    const uint32_t kept = pixel & 0xff00ff00U;
    const uint32_t red = (pixel & 0x000000ffU) << 16;
    const uint32_t blue = (pixel & 0x00ff0000U) >> 16;
    const uint32_t swapped = kept | red | blue;
    return swapped;
}

bool check_pixels(const Pixels& source, const Pixels& destination, size_t x, size_t y,
                  size_t width, size_t height) {
    for (size_t row = 0; row < rows; ++row) {
        for (size_t column = 0; column < stride; ++column) {
            uint32_t expected = sentinel;
            const bool live = row >= y && row < y + height && column >= x && column < x + width;
            if (live) expected = swap_red_blue(source[row * stride + column]);
            if (destination[row * stride + column] != expected) return false;
        }
    }
    return true;
}

bool row_case(size_t width, size_t height, size_t x, bool compile) {
    Pixels source{};
    Pixels destination{};
    for (size_t index = 0; index < source.size(); ++index) {
        const uint32_t value = static_cast<uint32_t>(index);
        source[index] = 0xff000000U | ((value * 17U) & 255U) |
                        (((value * 31U) & 255U) << 8) | (((value * 67U) & 255U) << 16);
    }
    destination.fill(sentinel);
    SkRasterPipelineContexts::MemoryCtx input{source.data(), static_cast<int>(stride)};
    SkRasterPipelineContexts::MemoryCtx output{destination.data(), static_cast<int>(stride)};
    // Arenas and context storage outlive every pipeline and compiled borrower.
    SkSTArenaAlloc<1024> inputArena;
    SkSTArenaAlloc<1024> outputArena;
    SkSTArenaAlloc<1024> joinedArena;
    SkRasterPipeline inputPipeline(&inputArena);
    SkRasterPipeline outputPipeline(&outputArena);
    SkRasterPipeline joined(&joinedArena);
    inputPipeline.append(SkRasterPipelineOp::load_8888, &input);
    inputPipeline.append(SkRasterPipelineOp::swap_rb);
    outputPipeline.append(SkRasterPipelineOp::store_8888, &output);
    joined.extend(inputPipeline);
    joined.extend(outputPipeline);
    if (joined.getNumStages() != 3) return false;
    constexpr size_t y = 1;
    if (compile) {
        const std::function<void(size_t, size_t, size_t, size_t)> run = joined.compile();
        run(x, y, width, height);
    } else {
        joined.run(x, y, width, height);
    }
    if (!check_pixels(source, destination, x, y, width, height)) return false;
    if (input.pixels != source.data() || output.pixels != destination.data()) return false;

    joined.reset();
    if (!joined.empty() || joined.getNumStages() != 0) return false;
    destination.fill(sentinel);
    joined.run(x, y, width, height);
    {
        const std::function<void(size_t, size_t, size_t, size_t)> run = joined.compile();
        run(x, y, width, height);
    }
    for (uint32_t pixel : destination) if (pixel != sentinel) return false;
    joined.extend(inputPipeline);
    joined.extend(outputPipeline);
    joined.run(x, y, width, height);
    const bool restored = check_pixels(source, destination, x, y, width, height);
    return restored;
}

// Validate the actual installed stages as well as the process preference.
// This test runs in a fresh process without the corpus initializer.
bool select_tables(const bool portable, const bool use_default) {
    namespace simd = stx_skia::simd;
    const simd::Path path = portable ? simd::Path::autovectorized : simd::Path::intrinsics;
    if (!simd::request_level(simd::Level::vector128)) return false;
    if (!use_default && !simd::request_path(path)) return false;
    const size_t load = static_cast<size_t>(SkRasterPipelineOp::load_8888);
    const SkOpts::StageFn high = SkOpts::ops_highp[load];
    const SkOpts::StageFn low = SkOpts::ops_lowp[load];
    SkGraphics::Init();
    if (simd::selected_path() != path || simd::selected_level() != simd::Level::vector128) return false;
    const size_t high_stride = SkOpts::raster_pipeline_highp_stride;
    const size_t low_stride = SkOpts::raster_pipeline_lowp_stride;
    const bool high_changed = high != SkOpts::ops_highp[load];
    const bool low_changed = low != SkOpts::ops_lowp[load];
    std::printf("path=%s highp=%zu lowp=%zu high_changed=%d low_changed=%d\n",
                simd::path_name(path), high_stride, low_stride, high_changed, low_changed);
    if (high_stride != 4 || low_stride != 8 || high_changed != portable || low_changed != portable) return false;
    if (!SkOpts::ops_highp[load] || !SkOpts::ops_lowp[load]) return false;
    return true;
}

// Nonuniform words catch a mistaken byte splat. Check both sides of
// every vector boundary, row padding, and a one-element offset.
template <typename T>
bool check_fill(void (*fill)(T*, T, int, size_t, int), const T value) {
    constexpr size_t pitch = 43;
    std::array<T, pitch * 3> pixels{};
    for (int count = 0; count <= 40; ++count) {
        pixels.fill(0);
        fill(pixels.data() + 1, value, count, pitch * sizeof(T), 3);
        for (size_t index = 0; index < pixels.size(); ++index) {
            const size_t x = index % pitch;
            const T expected = x > 0 && x <= static_cast<size_t>(count) ? value : T{};
            if (pixels[index] != expected) return false;
        }
    }
    return true;
}
}

int main(int argc, char** argv) {
    if (argc == 2) {
        const bool use_default = std::strcmp(argv[1], "default") == 0;
        const bool request_portable = std::strcmp(argv[1], "autovectorized") == 0;
        if (!use_default && !request_portable && std::strcmp(argv[1], "intrinsics") != 0) return 2;
#if defined(STX_SKIA_SIMD_DEFAULT_INTRINSICS)
        constexpr bool default_portable = false;
#else
        constexpr bool default_portable = true;
#endif
        const bool portable = use_default ? default_portable : request_portable;
        if (!select_tables(portable, use_default)) return 3;
    } else if (argc != 1) {
        return 2;
    }
    if (!check_fill<uint16_t>(SkOpts::rect_memset16, 0x1987U) ||
        !check_fill<uint32_t>(SkOpts::rect_memset32, 0x98762345U) ||
        !check_fill<uint64_t>(SkOpts::rect_memset64, 0x0123456789abcdefULL)) return 4;
    const skvx::uint4 one{0U, 0U, 0x80000000U, 0U};
    const skvx::uint4 every{1U, 0x80000000U, 2U, 3U};
    if (!skvx::any(one) || skvx::all(one) || !skvx::all(every)) return 5;
    size_t cases = 0;
    for (int highPrecision = 0; highPrecision < 2; ++highPrecision) {
        gForceHighPrecisionRasterPipeline = highPrecision != 0;
        for (size_t width = 0; width <= 65; ++width) {
            for (size_t height = 0; height <= 3; ++height) {
                for (const size_t x : std::array<size_t, 4>{1, 3, 67, 129}) {
                    for (int compiled = 0; compiled < 2; ++compiled) {
                        if (!row_case(width, height, x, compiled != 0)) return 1;
                        ++cases;
                    }
                }
            }
        }
    }
    gForceHighPrecisionRasterPipeline = false;
    std::printf("raster pipeline: %zu padded-row, extension and reset cases PASS\n", cases);
    return 0;
}
