#pragma once
// Box shadows: the Gaussian blur of a rounded rectangle, outside it or inset
// in it, blended onto a raster.
//
// The kernel GUI.Forms' frame route calls for its shadow paint items. It
// computes the coverage GUI.Forms' old painter (SkiaRaster::draw_box_shadow
// and draw_inset_box_shadow) has Skia compute, with Skia's own arithmetic,
// entered below the canvas as the generators are (generator_kernels.hpp):
// - outer: SkCanvas::drawRRect(shape, paint), the paint one colour,
//   antialiased, with SkMaskFilter::MakeBlur(kNormal, sigma, false);
// - inset: under clipRRect(clip, antialiased), drawPath of the even-odd
//   complement of `hole` within `outside`, with the same paint.
// Skia blurs a rectangle with its analytic profile (SkBlurMask::BlurRect)
// and anything else with three box blurs, or for sigma below 2 a 0.16
// fixed-point Gaussian (SkMaskBlurFilter); it blurs a small copy of the shape
// and stretches it as a nine-patch where the shape has a straight middle
// (SkBlurMaskFilterImpl::filterRRectToNine and filterRectsToNine), and the
// whole shape otherwise (skcpu::DrawToMask). This kernel takes the same
// routes with the same integer and single-precision steps; its coverage is
// within a few levels of Skia's (tests/shadow_kernels.cpp holds the measured
// difference per kind, at most 13 at the corners of an outer complex rounded
// rectangle at small sigma, 7 for insets). It then blends the colour with blit_kernels.hpp's
// coverage blend (blend_coverage), one coverage row at a time, so the
// nine-patch is never laid out as a plane.
//
// Scratch: a ShadowScratch is reserved once and reused; a call that needs
// more returns scratch_too_small, writing nothing, and needed() says how
// much to reserve before calling again. Threads: as the generators.

#include "stx_skia/blit_kernels.hpp"
#include "stx_skia/generator_kernels.hpp"

#include "include/core/SkRRect.h"
#include "include/core/SkRect.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace stx_skia::shadow {

enum class ShadowStatus : std::uint8_t {
    drawn,
    // Nothing reaches the target and the clip.
    nothing,
    // The scratch holds less than the shadow needs (ShadowScratch::needed);
    // nothing written.
    scratch_too_small,
    // A shape or sigma that is not finite, a sigma that is not positive, an
    // invalid target or clip; nothing written.
    invalid,
};

class ShadowScratch final {
public:
    ShadowScratch() = default;
    ~ShadowScratch() = default;
    ShadowScratch(const ShadowScratch&) = delete;
    ShadowScratch& operator=(const ShadowScratch&) = delete;
    ShadowScratch(ShadowScratch&& other) noexcept = default;
    ShadowScratch& operator=(ShadowScratch&& other) noexcept = default;

    // Room for masks of up to `pixels` pixels whose longer side is at most
    // `side`. Sizes only grow. Allocates (the kernel's only allocation).
    void reserve(std::size_t pixels, std::int32_t side);
    [[nodiscard]] std::size_t pixel_capacity() const noexcept { return pixel_capacity_; }
    [[nodiscard]] std::int32_t side_capacity() const noexcept { return side_capacity_; }
    // After scratch_too_small: what reserve must be given.
    [[nodiscard]] std::size_t needed_pixels() const noexcept { return needed_pixels_; }
    [[nodiscard]] std::int32_t needed_side() const noexcept { return needed_side_; }

private:
    friend class ShadowAccess;
    // The shape's coverage before the blur, the blurred mask, the blur's
    // transposed rows, the clip's coverage, one row of coverage, rows of
    // coverage gathered for one blend.
    std::vector<std::uint8_t> source_;
    std::vector<std::uint8_t> blurred_;
    std::vector<std::uint8_t> transposed_;
    std::vector<std::uint8_t> clip_;
    std::vector<std::uint8_t> row_;
    // Rows gathered for one blend (the walk's, as many as fit).
    std::vector<std::uint8_t> rows_;
    std::vector<std::uint32_t> sums_;
    kernels::CoverageScratch coverage_;
    std::size_t pixel_capacity_{};
    std::int32_t side_capacity_{};
    std::size_t needed_pixels_{};
    std::int32_t needed_side_{};
};

// An outer shadow: `shape` in device pixels.
struct OuterShadow final {
    SkRRect shape{};
    float sigma{};
    blit::StraightColour colour{};
};

// An inset shadow: the complement of `hole` within `outside` (a rectangle
// wide enough that its edges never show), under the antialiased clip `clip`;
// all in device pixels. An empty hole leaves `outside` whole.
struct InsetShadow final {
    SkRRect clip{};
    SkRRect hole{};
    SkRect outside{};
    float sigma{};
    blit::StraightColour colour{};
};

// `clip` is the raster's clip (the canvas's device clip the shadow is drawn
// under); `clip_bounds` its pixel bounds, which limit how much of the shape
// Skia blurs when it blurs it whole (skcpu::DrawToMask).
[[nodiscard]] ShadowStatus draw_outer_shadow(const blit::BlitTarget& target, const blit::BlitClip& clip,
                                             const SkIRect& clip_bounds, const OuterShadow& shadow,
                                             ShadowScratch& scratch) noexcept;
[[nodiscard]] ShadowStatus draw_inset_shadow(const blit::BlitTarget& target, const blit::BlitClip& clip,
                                             const SkIRect& clip_bounds, const InsetShadow& shadow,
                                             ShadowScratch& scratch) noexcept;

// The coverage the draws above would blend, made once to be kept (a kept
// product: GUI.Forms' keeper makes it when the picture is written, and a
// frame only blends it): written into `out`, one byte a device pixel of
// `box`, rows `row_bytes` apart, 0 where the shadow does not reach. `box`
// stands for the draw's clip bounds; the colour is not read. Blending the
// mask with blit::blend_coverage under a clip gives the bytes the draw
// gives under that clip within `box`. drawn when written, nothing when the
// shadow reaches no pixel of the box (the mask then all 0);
// scratch_too_small and invalid leave the mask all 0.
[[nodiscard]] ShadowStatus outer_shadow_coverage(const SkIRect& box, const OuterShadow& shadow,
                                                 std::span<std::uint8_t> out, std::size_t row_bytes,
                                                 ShadowScratch& scratch) noexcept;
[[nodiscard]] ShadowStatus inset_shadow_coverage(const SkIRect& box, const InsetShadow& shadow,
                                                 std::span<std::uint8_t> out, std::size_t row_bytes,
                                                 ShadowScratch& scratch) noexcept;

// The pixels Skia's blur of `sigma` spreads beyond a mask on each side
// (SkBlurMask::BoxBlur's margin); 0 when the sigma gives no blur. Exposed for
// tests and for callers sizing their scratch.
[[nodiscard]] std::int32_t box_blur_margin(float sigma) noexcept;

}  // namespace stx_skia::shadow
