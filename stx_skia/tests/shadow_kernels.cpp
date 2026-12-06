// stx_skia's box shadows (include/stx_skia/shadow_kernels.hpp) against the
// raster canvas they stand in for: opaque white drawn onto transparent
// pixels, so each pixel's alpha is the coverage. Outer: drawRRect with
// SkMaskFilter::MakeBlur(kNormal, sigma, false). Inset: under an antialiased
// clipRRect, drawPath of the even-odd complement of the hole within the
// outer rectangle, with the same paint. The kernel computes Skia's coverage
// with Skia's routes and arithmetic (analytic rectangle profile, nine-patch,
// whole mask; fixed-point Gaussian below sigma 2, three box blurs above).
// It is not yet the canvas's byte for byte: each pixel must be within the
// measured difference of its kind (allowed, below).
//
// The kept form (outer_shadow_coverage, inset_shadow_coverage): the
// coverage made over the whole surface and blended in white gives the
// draw's bytes exactly, in every case.
//
// Shapes: rectangles, rounded rectangles of one radius and of four, on whole
// and fractional pixels, partly off the surface; sigmas from below Skia's
// smallest blur (1/3) to past its 128-pixel cut; inset holes rounded, square
// and empty, clips square (on whole pixels and not) and rounded. Refusals
// (a sigma that is not positive or not finite) and a scratch too small
// write nothing, and the scratch then says what to reserve. GUI.Forms'
// kernel lab proves the kernel against the old painter's pixels
// (gui_forms_tests lab/kernel_lab/shadow_proof).

#include "stx_skia/shadow_kernels.hpp"

#include "include/core/SkBlurTypes.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkGraphics.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkMaskFilter.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkSurface.h"

#include "differential_corpus.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

namespace blit = stx_skia::blit;
namespace shadow = stx_skia::shadow;

namespace {

constexpr std::int32_t surface_width = 96;
constexpr std::int32_t surface_height = 80;
constexpr std::size_t surface_row_bytes = static_cast<std::size_t>(surface_width) * 4U;
constexpr std::size_t cases = 600U;
// The difference allowed per kind (outer, then inset; sigma below 1/3, below
// 2, the box blurs, past the 128-pixel cut): the largest measured over these
// cases. Not yet explained: outer complex rounded rectangles on whole pixels
// at small sigma (up to 13, near the corners) and insets of every shape
// (5 to 7). The kernel lab, against the old painter's own draws, stays within
// 4 for every kind it gates.
constexpr std::array<std::uint32_t, 8> allowed{1U, 13U, 5U, 0U, 7U, 7U, 6U, 2U};

float between(corpus::Sequence& sequence, const float low, const float high) {
    return low + (high - low) * static_cast<float>(sequence.next()) / 4294967296.0F;
}

float make_sigma(corpus::Sequence& sequence) {
    switch (sequence.pick(5U)) {
    case 0U: return between(sequence, 0.05F, 0.4F);
    case 1U: return between(sequence, 0.4F, 2.0F);
    case 2U: return between(sequence, 2.0F, 8.0F);
    case 3U: return between(sequence, 8.0F, 24.0F);
    default: return sequence.pick(4U) == 0U ? between(sequence, 120.0F, 150.0F) : std::floor(between(sequence, 1.0F, 12.0F));
    }
}

SkRRect make_rrect(corpus::Sequence& sequence, const SkRect& rect) {
    SkRRect shape;
    switch (sequence.pick(3U)) {
    case 0U: shape.setRect(rect); break;
    case 1U: {
        const float radius = between(sequence, 0.5F, 14.0F);
        shape.setRectXY(rect, radius, radius);
        break;
    }
    default: {
        std::array<SkVector, 4> radii{};
        for (SkVector& corner : radii) {
            const float radius = sequence.pick(4U) == 0U ? 0.0F : between(sequence, 0.5F, 12.0F);
            corner = SkVector::Make(radius, radius);
        }
        shape.setRectRadii(rect, radii.data());
        break;
    }
    }
    return shape;
}

SkRect make_rect(corpus::Sequence& sequence) {
    float left = between(sequence, -12.0F, 70.0F);
    float top = between(sequence, -12.0F, 60.0F);
    float width = between(sequence, 2.0F, 60.0F);
    float height = between(sequence, 2.0F, 50.0F);
    if (sequence.pick(3U) == 0U) {
        left = std::floor(left);
        top = std::floor(top);
        width = std::floor(width) + 1.0F;
        height = std::floor(height) + 1.0F;
    }
    return SkRect::MakeXYWH(left, top, width, height);
}

// Each pixel's alpha, from the canvas and from the kernel.
struct Drawn final {
    std::vector<std::uint8_t> canvas;
    std::vector<std::uint8_t> kernel;
};

// The largest alpha difference, and where it is.
struct Difference final {
    std::uint32_t largest{};
    std::size_t x{};
    std::size_t y{};
};

Difference compare(const Drawn& drawn) {
    Difference result{};
    for (std::size_t at = 3U; at < drawn.canvas.size(); at += 4U) {
        const std::uint32_t a = drawn.canvas[at];
        const std::uint32_t b = drawn.kernel[at];
        const std::uint32_t difference = a > b ? a - b : b - a;
        if (difference > result.largest) {
            result.largest = difference;
            result.x = (at / 4U) % static_cast<std::size_t>(surface_width);
            result.y = (at / 4U) / static_cast<std::size_t>(surface_width);
        }
    }
    return result;
}

SkPaint blurred_white(const float sigma) {
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setColor(SK_ColorWHITE);
    paint.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, sigma, false).filter);
    return paint;
}

std::vector<std::uint8_t> canvas_pixels(SkSurface& surface) {
    std::vector<std::uint8_t> pixels(surface_row_bytes * static_cast<std::size_t>(surface_height));
    const SkPixmap pixmap = *surface.peekPixels();
    for (std::int32_t row = 0; row < surface_height; ++row) {
        std::memcpy(pixels.data() + static_cast<std::size_t>(row) * surface_row_bytes, pixmap.addr32(0, row),
                    surface_row_bytes);
    }
    return pixels;
}

// A kept shadow: its coverage made once over the whole surface, then
// blended in white onto transparent pixels (what a frame does with the kept
// product). Empty when the coverage call failed.
std::vector<std::uint8_t> kept_blend(const std::vector<std::uint8_t>& mask) {
    std::vector<std::uint8_t> pixels(surface_row_bytes * static_cast<std::size_t>(surface_height), 0U);
    const blit::BlitTarget target{pixels.data(), surface_row_bytes, static_cast<std::uint32_t>(surface_width),
                                  static_cast<std::uint32_t>(surface_height), false};
    blit::CoverageRow row{};
    row.coverage = blit::CoverageSource{std::span<const std::uint8_t>(mask.data(), mask.size()),
                                        static_cast<std::uint32_t>(surface_width),
                                        static_cast<std::uint32_t>(surface_height),
                                        static_cast<std::size_t>(surface_width), 0, 0};
    row.colour = blit::StraightColour{255, 255, 255, 255};
    const blit::BlitClip clip = blit::clip_of_pixels(blit::PixelRect{0, 0, surface_width, surface_height});
    static_cast<void>(blit::blend_coverage(target, clip, std::span<const blit::CoverageRow>(&row, 1U)));
    return pixels;
}

bool check_shadows(corpus::Sequence& sequence) {
    const SkImageInfo info = SkImageInfo::MakeN32Premul(surface_width, surface_height);
    sk_sp<SkSurface> surface = SkSurfaces::Raster(info);
    SkCanvas& canvas = *(*surface).getCanvas();
    const SkIRect bounds = SkIRect::MakeWH(surface_width, surface_height);
    const blit::BlitClip clip = blit::clip_of_pixels(blit::PixelRect{0, 0, surface_width, surface_height});
    shadow::ShadowScratch scratch;
    std::array<std::uint32_t, 8> largest{};
    bool failed = false;
    for (std::size_t index = 0U; index < cases; ++index) {
        const bool inset = sequence.pick(2U) == 0U;
        const float sigma = make_sigma(sequence);
        const SkRect rect = make_rect(sequence);
        Drawn drawn{};
        int type = -1;
        canvas.clear(SK_ColorTRANSPARENT);
        shadow::ShadowStatus status = shadow::ShadowStatus::invalid;
        std::vector<std::uint8_t> kernel(surface_row_bytes * static_cast<std::size_t>(surface_height), 0U);
        const blit::BlitTarget target{kernel.data(), surface_row_bytes, static_cast<std::uint32_t>(surface_width),
                                      static_cast<std::uint32_t>(surface_height), false};
        const blit::StraightColour white{255, 255, 255, 255};
        std::vector<std::uint8_t> mask(static_cast<std::size_t>(surface_width) * surface_height, 0U);
        shadow::ShadowStatus made = shadow::ShadowStatus::invalid;
        if (!inset) {
            const SkRRect shape = make_rrect(sequence, rect);
            type = static_cast<int>(shape.getType());
            canvas.drawRRect(shape, blurred_white(sigma));
            for (int attempt = 0; attempt < 4; ++attempt) {
                status = shadow::draw_outer_shadow(target, clip, bounds, shadow::OuterShadow{shape, sigma, white}, scratch);
                if (status != shadow::ShadowStatus::scratch_too_small) break;
                scratch.reserve(scratch.needed_pixels(), scratch.needed_side());
            }
            for (int attempt = 0; attempt < 4; ++attempt) {
                made = shadow::outer_shadow_coverage(bounds, shadow::OuterShadow{shape, sigma, white}, mask,
                                                     static_cast<std::size_t>(surface_width), scratch);
                if (made != shadow::ShadowStatus::scratch_too_small) break;
                scratch.reserve(scratch.needed_pixels(), scratch.needed_side());
            }
        } else {
            const SkRRect clip_shape = make_rrect(sequence, rect);
            type = static_cast<int>(clip_shape.getType());
            const float offset_x = between(sequence, -6.0F, 6.0F);
            const float offset_y = between(sequence, -6.0F, 6.0F);
            const float spread = sequence.pick(2U) == 0U ? 0.0F : between(sequence, -3.0F, 5.0F);
            SkRRect hole;
            const SkRect hole_rect = SkRect::MakeLTRB(rect.fLeft + offset_x + spread, rect.fTop + offset_y + spread,
                                                      rect.fRight + offset_x - spread, rect.fBottom + offset_y - spread);
            if (!hole_rect.isEmpty() && sequence.pick(8U) != 0U) hole = make_rrect(sequence, hole_rect);
            const float reach = 3.0F * sigma + 8.0F + std::abs(offset_x) + std::abs(offset_y) + std::abs(spread);
            const SkRect outside = rect.makeOutset(reach, reach);
            SkPathBuilder builder(SkPathFillType::kEvenOdd);
            builder.addRect(outside);
            if (!hole.isEmpty()) builder.addRRect(hole);
            canvas.save();
            canvas.clipRRect(clip_shape, SkClipOp::kIntersect, true);
            canvas.drawPath(builder.detach(), blurred_white(sigma));
            canvas.restore();
            for (int attempt = 0; attempt < 4; ++attempt) {
                status = shadow::draw_inset_shadow(target, clip, bounds,
                                                   shadow::InsetShadow{clip_shape, hole, outside, sigma, white}, scratch);
                if (status != shadow::ShadowStatus::scratch_too_small) break;
                scratch.reserve(scratch.needed_pixels(), scratch.needed_side());
            }
            for (int attempt = 0; attempt < 4; ++attempt) {
                made = shadow::inset_shadow_coverage(bounds, shadow::InsetShadow{clip_shape, hole, outside, sigma, white},
                                                     mask, static_cast<std::size_t>(surface_width), scratch);
                if (made != shadow::ShadowStatus::scratch_too_small) break;
                scratch.reserve(scratch.needed_pixels(), scratch.needed_side());
            }
        }
        if (status != shadow::ShadowStatus::drawn && status != shadow::ShadowStatus::nothing) {
            std::printf("%s shadow case %zu: status %d\n", inset ? "inset" : "outer", index, static_cast<int>(status));
            return false;
        }
        // The kept product blends to the draw's bytes exactly.
        if ((made != shadow::ShadowStatus::drawn && made != shadow::ShadowStatus::nothing) || kept_blend(mask) != kernel) {
            std::printf("%s shadow case %zu: the kept coverage (status %d) does not blend to the draw\n",
                        inset ? "inset" : "outer", index, static_cast<int>(made));
            return false;
        }
        drawn.canvas = canvas_pixels(*surface);
        drawn.kernel = std::move(kernel);
        const Difference difference = compare(drawn);
        const std::size_t kind = (inset ? 4U : 0U) + (sigma < 1.0F / 3.0F ? 0U : sigma < 2.0F ? 1U : sigma < 128.0F ? 2U : 3U);
        largest[kind] = std::max(largest[kind], difference.largest);
        if (difference.largest > allowed[kind]) {
            std::printf("%s shadow case %zu: pixel (%zu, %zu) differs by %u (allowed %u); type %d rect (%g, %g, %g, %g) sigma %g\n",
                        inset ? "inset" : "outer", index, difference.x, difference.y, difference.largest, allowed[kind],
                        type, rect.fLeft, rect.fTop, rect.width(), rect.height(), sigma);
            failed = true;
        }
    }
    std::printf("shadows: largest alpha difference outer %u %u %u %u, inset %u %u %u %u "
                "(sigma below 1/3, below 2, box, past the cut)\n",
                largest[0], largest[1], largest[2], largest[3], largest[4], largest[5], largest[6], largest[7]);
    return !failed;
}

bool check_refusals() {
    std::vector<std::uint8_t> pixels(surface_row_bytes * static_cast<std::size_t>(surface_height), 0x5AU);
    const std::vector<std::uint8_t> untouched = pixels;
    const blit::BlitTarget target{pixels.data(), surface_row_bytes, static_cast<std::uint32_t>(surface_width),
                                  static_cast<std::uint32_t>(surface_height), false};
    const blit::BlitClip clip = blit::clip_of_pixels(blit::PixelRect{0, 0, surface_width, surface_height});
    const SkIRect bounds = SkIRect::MakeWH(surface_width, surface_height);
    const SkRRect shape = SkRRect::MakeRectXY(SkRect::MakeXYWH(10.0F, 10.0F, 50.0F, 40.0F), 6.0F, 6.0F);
    shadow::ShadowScratch scratch;
    bool good = true;
    for (const float sigma : {0.0F, -1.0F, std::nanf("")}) {
        if (shadow::draw_outer_shadow(target, clip, bounds, shadow::OuterShadow{shape, sigma, {0, 0, 0, 255}}, scratch) !=
                shadow::ShadowStatus::invalid ||
            pixels != untouched) {
            std::printf("shadow: sigma %g was not refused whole\n", sigma);
            good = false;
        }
    }
    const shadow::ShadowStatus first =
        shadow::draw_outer_shadow(target, clip, bounds, shadow::OuterShadow{shape, 6.0F, {0, 0, 0, 255}}, scratch);
    if (first != shadow::ShadowStatus::scratch_too_small || pixels != untouched || scratch.needed_pixels() == 0U) {
        std::puts("shadow: an empty scratch did not ask for room, writing nothing");
        good = false;
    }
    scratch.reserve(scratch.needed_pixels(), scratch.needed_side());
    if (shadow::draw_outer_shadow(target, clip, bounds, shadow::OuterShadow{shape, 6.0F, {0, 0, 0, 255}}, scratch) !=
        shadow::ShadowStatus::drawn) {
        std::puts("shadow: the room asked for was not enough");
        good = false;
    }
    std::vector<std::uint8_t> mask(16U, 0x5AU);
    if (shadow::outer_shadow_coverage(bounds, shadow::OuterShadow{shape, 6.0F, {0, 0, 0, 255}}, mask, 4U, scratch) !=
        shadow::ShadowStatus::invalid) {
        std::puts("shadow: a coverage mask too small for its box was not refused");
        good = false;
    }
    if (shadow::box_blur_margin(0.2F) != 0 || shadow::box_blur_margin(4.0F) <= 0) {
        std::puts("shadow: the blur margin is wrong");
        good = false;
    }
    return good;
}

} // namespace

int main() {
    SkGraphics::Init();
    corpus::Sequence sequence;
    const bool passed = check_refusals() && check_shadows(sequence);
    if (!passed) return 1;
    std::puts("shadows: every case is within its allowed difference of the canvas, its kept coverage blends to the draw, every refusal leaves the target");
    return 0;
}
