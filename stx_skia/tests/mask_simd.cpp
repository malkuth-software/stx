// A8 mask blits through the linked baseline and the installed autovectorized
// entry, each compared with per-channel integer arithmetic. Padding and
// guard pixels are part of the comparison.
#include "include/private/SkFeatures.h"
#include "src/core/SkBlitMask.h"
#include "src/core/SkColorPriv.h"
#include "stx_skia/simd.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace {

using MaskBlit = decltype(SkOpts::blit_mask_d32_a8);
constexpr std::size_t maxWidth = 256;
constexpr std::size_t maxHeight = 5;

// The source starts straight. Premultiply with nearest rounding, truncate
// after masking, then truncate the destination share separately.
SkPMColor reference(const SkPMColor dst, const SkColor color, const SkAlpha mask) {
    const unsigned alpha = SkColorGetA(color);
    const unsigned weight = static_cast<unsigned>(mask) + 1U;
    const unsigned covered = alpha * weight / 256U;
    const unsigned remaining = 256U - covered;
    const unsigned red = (SkColorGetR(color) * alpha + 127U) / 255U;
    const unsigned green = (SkColorGetG(color) * alpha + 127U) / 255U;
    const unsigned blue = (SkColorGetB(color) * alpha + 127U) / 255U;
    const unsigned a = covered + SkGetPackedA32(dst) * remaining / 256U;
    const unsigned r = red * weight / 256U + SkGetPackedR32(dst) * remaining / 256U;
    const unsigned g = green * weight / 256U + SkGetPackedG32(dst) * remaining / 256U;
    const unsigned b = blue * weight / 256U + SkGetPackedB32(dst) * remaining / 256U;
    const SkPMColor result = (a << SK_A32_SHIFT) | (r << SK_R32_SHIFT) | (g << SK_G32_SHIFT) | (b << SK_B32_SHIFT);
    return result;
}

using PixelBlock = std::array<SkPMColor, 4 + maxHeight * (maxWidth + 1)>;

struct Tile {
    alignas(16) std::array<SkAlpha, 16 + maxHeight * (maxWidth + 3)> masks{};
    alignas(16) PixelBlock pixels{};
};

struct Shape {
    std::size_t width;
    std::size_t height;
    std::size_t maskOffset;
    std::size_t dstOffset;
    bool repeat;
};

bool check(const Tile& tile, const Shape shape, const SkColor color, const MaskBlit baseline, const MaskBlit installed) {
    const std::size_t dstStride = shape.width + 1;
    const std::size_t maskStride = shape.repeat ? 0 : shape.width + 3;
    const SkAlpha* const mask = tile.masks.data() + shape.maskOffset;
    // Simultaneously vary all legal input and output alignments over
    // successive rows. The unused storage beyond the last row stays live.
    alignas(16) PixelBlock expected = tile.pixels;
    for (std::size_t y = 0; y < shape.height; ++y) {
        for (std::size_t x = 0; x < shape.width; ++x) {
            const std::size_t at = shape.dstOffset + y * dstStride + x;
            expected[at] = reference(tile.pixels[at], color, mask[y * maskStride + x]);
        }
    }
    const std::array<MaskBlit, 2> paths{baseline, installed};
    for (std::size_t path = 0; path < paths.size(); ++path) {
        alignas(16) PixelBlock actual = tile.pixels;
        paths[path](actual.data() + shape.dstOffset, dstStride * sizeof(SkPMColor), mask, maskStride,
                    color, static_cast<int>(shape.width), static_cast<int>(shape.height));
        if (actual == expected) continue;
        std::size_t at = 0;
        while (at < actual.size() && actual[at] == expected[at]) ++at;
        if (at == actual.size()) return false;
        std::fprintf(stderr, "mask path %zu, %zux%zu, mask %zu stride %zu, dst %zu, color %08x, "
                             "word %zu expected %08x got %08x\n", path, shape.width, shape.height,
                     shape.maskOffset, maskStride, shape.dstOffset, static_cast<unsigned>(color),
                     at, static_cast<unsigned>(expected[at]), static_cast<unsigned>(actual[at]));
        return false;
    }
    return true;
}

}  // namespace

int main() {
    const MaskBlit baseline = SkOpts::blit_mask_d32_a8;
    if (!stx_skia::simd::request_path(stx_skia::simd::Path::autovectorized)) return 1;
    SkOpts::Init_BlitMask();
    const MaskBlit installed = SkOpts::blit_mask_d32_a8;
#if defined(SK_CPU_WASM_SIMD128) || defined(SK_ARM_HAS_NEON)
    if (baseline == installed) {
        std::fputs("the mask table kept the baseline entry\n", stderr);
        return 1;
    }
#endif
    Tile tile{};
    for (std::size_t index = 0; index < tile.masks.size(); ++index) {
        tile.masks[index] = static_cast<SkAlpha>((index * 73U + 11U) & 255U);
    }
    for (std::size_t index = 0; index < tile.pixels.size(); ++index) {
        const unsigned alpha = static_cast<unsigned>(index * 43U) & 255U;
        const unsigned red = (alpha * 3U) / 4U;
        const unsigned green = (alpha * 5U) / 8U;
        tile.pixels[index] = (alpha << SK_A32_SHIFT) | (red << SK_R32_SHIFT) | (green << SK_G32_SHIFT) |
                             ((alpha / 3U) << SK_B32_SHIFT);
    }
    constexpr std::array<SkColor, 5> colors{SK_ColorBLACK, 0xfffa198cU, 0x00ff8080U, 0x7fba3d04U, 0x01ffffffU};
    for (std::size_t width = 1; width <= 67; ++width) {
        for (const std::size_t height : {1U, 2U, 5U}) {
            for (std::size_t maskOffset = 0; maskOffset < 16; ++maskOffset) {
                for (std::size_t dstOffset = 0; dstOffset < 4; ++dstOffset) {
                    for (const bool repeat : {false, true}) {
                        const Shape shape{width, height, maskOffset, dstOffset, repeat};
                        for (const SkColor color : colors) {
                            if (!check(tile, shape, color, baseline, installed)) return 1;
                        }
                    }
                }
            }
        }
    }
    // 73 is odd, so the 256 mask bytes below visit every coverage value.
    for (unsigned alpha = 0; alpha < 256; ++alpha) {
        const SkColor color = (alpha << 24U) | 0x00fa17b3U;
        if (!check(tile, Shape{256, 3, 1, 1, true}, color, baseline, installed)) return 1;
    }
    std::puts("A8 mask kernels matched the scalar reference");
    return 0;
}
