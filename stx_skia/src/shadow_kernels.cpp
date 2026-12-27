// Box shadows (include/stx_skia/shadow_kernels.hpp): Skia's blurred
// rounded-rectangle coverage, computed below the canvas and blended one row
// at a time.
//
// The routes follow the draw core's, file by file (skia/src/core, as
// stx_skia holds it):
// - SkCanvas::onDrawRRect sends a rectangle to drawRect and an oval to
//   drawOval; with a mask filter both become drawPath, whose filterPath tries
//   a nine-patch of one rectangle or two nested ones (filterRectsToNine) and
//   else blurs the whole path (DrawToMask, then filterMask);
// - any other rounded rectangle tries its own nine-patch (filterRRectToNine,
//   drawRRectNinePatch) and else is drawn as a path, as above;
// - a filter that refuses (a sigma below a third gives no box) leaves the
//   path drawn without a blur.
// Each blur is ported from SkMaskBlurFilter.cpp (three box passes for sigma
// of 2 or more, a 0.16 fixed-point Gaussian below; uint16 and uint32
// arithmetic kept, wrapping included) and SkBlurMask.cpp (the rectangle's
// analytic profile, in single precision; this file compiles without
// floating-point contraction, as stx_skia does). The shape's coverage before
// the blur comes from the generators (rrect_coverage, path_coverage), which
// are SkScan's.
//
// The nine-patch is not laid out: each target row is assembled from the
// small mask's row (a corner row, or the middle row stretched) as
// SkMaskFilterDrawNine places its nine pieces, and blended at once.

#include "stx_skia/shadow_kernels.hpp"

#include "include/core/SkPath.h"
#include "include/core/SkPathBuilder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stxlib/math.hpp>

namespace stx_skia::shadow {

// The scratch's buffers, for the kernel's own functions.
class ShadowAccess final {
public:
    [[nodiscard]] static std::uint8_t* source(ShadowScratch& scratch) noexcept { return scratch.source_.data(); }
    [[nodiscard]] static std::uint8_t* blurred(ShadowScratch& scratch) noexcept { return scratch.blurred_.data(); }
    [[nodiscard]] static std::uint8_t* transposed(ShadowScratch& scratch) noexcept {
        return scratch.transposed_.data();
    }
    [[nodiscard]] static std::uint8_t* clip(ShadowScratch& scratch) noexcept { return scratch.clip_.data(); }
    [[nodiscard]] static std::uint8_t* row(ShadowScratch& scratch) noexcept { return scratch.row_.data(); }
    [[nodiscard]] static std::span<std::uint8_t> rows(ShadowScratch& scratch) noexcept {
        return std::span<std::uint8_t>(scratch.rows_.data(), scratch.rows_.size());
    }
    [[nodiscard]] static std::uint32_t* sums(ShadowScratch& scratch) noexcept { return scratch.sums_.data(); }
    [[nodiscard]] static kernels::CoverageScratch& coverage(ShadowScratch& scratch) noexcept {
        return scratch.coverage_;
    }
    // Whether the scratch holds `pixels` pixels of `side` at most; if not, the
    // need is recorded.
    [[nodiscard]] static bool fits(ShadowScratch& scratch, const std::size_t pixels, const std::int32_t side) noexcept {
        if (pixels <= scratch.pixel_capacity_ && side <= scratch.side_capacity_) return true;
        scratch.needed_pixels_ = std::max(pixels, scratch.pixel_capacity_);
        scratch.needed_side_ = std::max(side, scratch.side_capacity_);
        return false;
    }
};

// The box blur's largest window (SkMaskBlurFilter: sigma held to 135) needs
// at most this many sums.
constexpr std::size_t maximum_box_sums = 3U * 256U;

void ShadowScratch::reserve(const std::size_t pixels, const std::int32_t side) {
    const std::size_t room = std::max(pixels, pixel_capacity_);
    const std::int32_t longest = std::max(side, side_capacity_);
    source_.resize(room);
    blurred_.resize(room);
    transposed_.resize(room);
    clip_.resize(room);
    row_.resize(static_cast<std::size_t>(std::max(longest, 1)));
    rows_.resize(std::max(room, static_cast<std::size_t>(std::max(longest, 1))));
    sums_.resize(maximum_box_sums);
    coverage_.reserve(room, 128U);
    pixel_capacity_ = room;
    side_capacity_ = longest;
}

namespace {

// SkMaskBlurFilter::hasNoBlur's cutoff (the historical one).
constexpr double no_blur_sigma = 1.0 / 3.0;
// SkBlurMaskFilterImpl::computeXformedSigma's limit.
constexpr float largest_sigma = 128.0F;
// SkMaskBlurFilter's pin.
constexpr double largest_filter_sigma = 135.0;
// compute_mask_bounds's kMaxMargin.
constexpr std::int32_t largest_clip_margin = 128;
// The nine-patch's coordinate limit (rect_exceeds).
constexpr float nine_patch_limit = 32767.0F;
constexpr double pi = 3.14159265358979323846264338327950288;

// A mask: `bounds` in device pixels, rows `bounds.width()` bytes apart.
struct Mask final {
    std::uint8_t* pixels{};
    SkIRect bounds{};
};

[[nodiscard]] std::size_t area_of(const SkIRect& rect) noexcept {
    return static_cast<std::size_t>(rect.width64()) * static_cast<std::size_t>(rect.height64());
}

// A rectangle side as a size: a negative side (an empty rectangle) is none.
[[nodiscard]] std::size_t extent(const std::int64_t side) noexcept {
    return side > 0 ? static_cast<std::size_t>(side) : 0U;
}

[[nodiscard]] std::int32_t side_of(const SkIRect& rect) noexcept {
    return static_cast<std::int32_t>(std::max(rect.width64(), rect.height64()));
}

[[nodiscard]] std::uint8_t mul_div_255_round(const std::uint32_t first, const std::uint32_t second) noexcept {
    const std::uint32_t product = first * second + 128U;
    return static_cast<std::uint8_t>((product + (product >> 8U)) >> 8U);
}

// ---- SkGaussFilter and the small blur -------------------------------------

constexpr std::size_t gauss_array_maximum = 6U;

struct GaussFactors final {
    std::array<std::uint16_t, gauss_array_maximum> factors{};
    std::int32_t radius{};
};

[[nodiscard]] double bessel_i0(const double t) noexcept {
    const double quarter_squared = t * t / 4.0;
    double sum = 1.0;
    double factor = 1.0;
    double k = 1.0;
    while (factor > 1.0 / 1000000.0) {
        factor *= quarter_squared / (k * k);
        sum += factor;
        k += 1.0;
    }
    return sum;
}

[[nodiscard]] double bessel_i1(const double t) noexcept {
    const double quarter_squared = t * t / 4.0;
    double sum = t / 2.0;
    double factor = sum;
    double k = 1.0;
    while (factor > 1.0 / 1000000.0) {
        factor *= quarter_squared / (k * (k + 1.0));
        sum += factor;
        k += 1.0;
    }
    return sum;
}

// SkGaussFilter(sigma) and prepare_gauss: the factors from the centre
// outward in 0.16 fixed point.
[[nodiscard]] GaussFactors gauss_factors(const double sigma) noexcept {
    const double variance = sigma * sigma;
    const double scale = stxlib::math::exp(variance);
    std::array<double, gauss_array_maximum> bessel{bessel_i0(variance), bessel_i1(variance)};
    std::array<double, gauss_array_maximum> gauss{};
    gauss[0] = bessel[0] / scale;
    gauss[1] = bessel[1] / scale;
    // count stays within [1, gauss_array_maximum): its narrowing below is
    // exact.
    std::size_t count = 1U;
    while (gauss[count] > 1.0 / 100.0 && count + 1U < gauss_array_maximum) {
        bessel[count + 1U] = -(2.0 * static_cast<double>(count) / variance) * bessel[count] + bessel[count - 1U];
        gauss[count + 1U] = bessel[count + 1U] / scale;
        count += 1U;
    }
    // normalize(count, gauss).
    double sum = 0.0;
    for (std::size_t index = count - 1U; index >= 1U; --index) sum += 2.0 * gauss[index];
    sum += gauss[0];
    for (std::size_t index = 0U; index < count; ++index) gauss[index] /= sum;
    sum = 0.0;
    for (std::size_t index = count - 1U; index >= 1U; --index) sum += 2.0 * gauss[index];
    gauss[0] = 1.0 - sum;
    GaussFactors result{};
    result.radius = static_cast<std::int32_t>(count - 1U);
    for (std::size_t index = 0U; index < count; ++index) {
        const double scaled = std::round(gauss[index] * 65536.0);
        result.factors[index] = static_cast<std::uint16_t>(static_cast<std::uint32_t>(scaled));
    }
    return result;
}

// One line of the small blur, as the blur_x and blur_y kernels compute it:
// `count` values `step` apart in, count + 2 * radius values `out_step` apart
// out, each 128 plus the sum of mulhi(value << 8, factor) in 16 bits
// (wrapping as the vector lanes wrap), shifted down by 8.
void gauss_line(const std::uint8_t* source, const std::int32_t count, const std::size_t step, std::uint8_t* out,
                const std::size_t out_step, const GaussFactors& gauss) noexcept {
    const std::int32_t radius = gauss.radius;
    const std::int32_t length = count + 2 * radius;
    for (std::int32_t at = 0; at < length; ++at) {
        std::uint16_t sum = 0x80U;
        const std::int32_t first = std::max(0, at - 2 * radius);
        const std::int32_t last = std::min(count - 1, at);
        for (std::int32_t index = first; index <= last; ++index) {
            const std::int32_t distance = at - index - radius;
            const std::uint32_t factor = gauss.factors[static_cast<std::size_t>(distance < 0 ? -distance : distance)];
            const std::uint32_t value = static_cast<std::uint32_t>(source[static_cast<std::size_t>(index) * step]) << 8U;
            const std::uint16_t term = static_cast<std::uint16_t>((value * factor) >> 16U);
            sum = static_cast<std::uint16_t>(sum + term);
        }
        out[static_cast<std::size_t>(at) * out_step] = static_cast<std::uint8_t>(sum >> 8U);
    }
}

// small_blur: vertically into the destination's middle columns, then
// horizontally in place (through `line`, a copy of the row's source part).
void small_blur(const Mask& source, const double sigma, const Mask& out, std::uint8_t* const line) noexcept {
    const GaussFactors gauss = gauss_factors(sigma);
    const std::int32_t width = source.bounds.width();
    const std::int32_t height = source.bounds.height();
    const std::size_t out_width = static_cast<std::size_t>(out.bounds.width());
    const std::int32_t radius = gauss.radius;
    for (std::int32_t column = 0; column < width; ++column) {
        gauss_line(source.pixels + column, height, static_cast<std::size_t>(width),
                   out.pixels + static_cast<std::size_t>(radius + column), out_width, gauss);
    }
    for (std::int32_t row = 0; row < out.bounds.height(); ++row) {
        std::uint8_t* const pixels = out.pixels + static_cast<std::size_t>(row) * out_width;
        std::memcpy(line, pixels + radius, static_cast<std::size_t>(width));
        gauss_line(line, width, 1U, pixels, 1U, gauss);
    }
}

// ---- PlanGauss: three box passes -------------------------------------------

struct BoxPlan final {
    std::int32_t pass0{};
    std::int32_t pass1{};
    std::int32_t pass2{};
    std::int32_t border{};
    std::int32_t sliding{};
    std::uint64_t weight{};
};

[[nodiscard]] BoxPlan box_plan(const double sigma) noexcept {
    // sigma is pinned to largest_filter_sigma, so the window fits 32 bits.
    const std::int32_t possible = static_cast<std::int32_t>(std::floor(sigma * 3.0 * std::sqrt(2.0 * pi) / 4.0 + 0.5));
    const std::int32_t window = std::max(1, possible);
    BoxPlan plan{};
    plan.pass0 = window - 1;
    plan.pass1 = window - 1;
    plan.pass2 = (window & 1) == 1 ? window - 1 : window;
    plan.border = (window & 1) == 1 ? 3 * ((window - 1) / 2) : 3 * (window / 2) - 1;
    plan.sliding = 2 * plan.border + 1;
    const std::int32_t window2 = window * window;
    const std::int32_t window3 = window2 * window;
    const std::int32_t divisor = (window & 1) == 1 ? window3 : window3 + window2;
    plan.weight =
        static_cast<std::uint64_t>(std::round(1.0 / static_cast<double>(divisor) * static_cast<double>(1ULL << 32U)));
    return plan;
}

[[nodiscard]] inline std::uint8_t final_scale(const BoxPlan& plan, const std::uint32_t sum) noexcept {
    const std::uint64_t rounded = (plan.weight * sum + (static_cast<std::uint64_t>(1) << 31U)) >> 32U;
    return static_cast<std::uint8_t>(rounded);
}

// One sliding-window step: the three running sums take `leading` and give
// back what leaves each window.
struct BoxState final {
    std::uint32_t* buffer0{};
    std::uint32_t* end0{};
    std::uint32_t* buffer1{};
    std::uint32_t* end1{};
    std::uint32_t* buffer2{};
    std::uint32_t* end2{};
    std::uint32_t* cursor0{};
    std::uint32_t* cursor1{};
    std::uint32_t* cursor2{};
    std::uint32_t sum0{};
    std::uint32_t sum1{};
    std::uint32_t sum2{};
};

inline std::uint32_t box_step(BoxState& state, const std::uint32_t leading) noexcept {
    state.sum0 += leading;
    state.sum1 += state.sum0;
    state.sum2 += state.sum1;
    const std::uint32_t result = state.sum2;
    state.sum2 -= *state.cursor2;
    *state.cursor2 = state.sum1;
    state.cursor2 = (state.cursor2 + 1) < state.end2 ? state.cursor2 + 1 : state.buffer2;
    state.sum1 -= *state.cursor1;
    *state.cursor1 = state.sum0;
    state.cursor1 = (state.cursor1 + 1) < state.end1 ? state.cursor1 + 1 : state.buffer1;
    state.sum0 -= *state.cursor0;
    *state.cursor0 = leading;
    state.cursor0 = (state.cursor0 + 1) < state.end0 ? state.cursor0 + 1 : state.buffer0;
    return result;
}

void box_reset(BoxState& state) noexcept {
    std::memset(state.buffer0, 0, static_cast<std::size_t>(state.end2 - state.buffer0) * sizeof(std::uint32_t));
    state.sum0 = 0U;
    state.sum1 = 0U;
    state.sum2 = 0U;
}

// PlanGauss::Scan::blur: `count` values `step` apart in, `out_count` values
// `out_step` apart out; `width` is what makeBlurScan was given.
void box_line(const BoxPlan& plan, const std::int32_t width, std::uint32_t* const buffer, const std::uint8_t* source,
              const std::int32_t count, const std::size_t step, std::uint8_t* const out, const std::size_t out_step,
              const std::int32_t out_count) noexcept {
    BoxState state{};
    state.buffer0 = buffer;
    state.end0 = buffer + plan.pass0;
    state.buffer1 = state.end0;
    state.end1 = state.buffer1 + plan.pass1;
    state.buffer2 = state.end1;
    state.end2 = state.buffer2 + plan.pass2;
    state.cursor0 = state.buffer0;
    state.cursor1 = state.buffer1;
    state.cursor2 = state.buffer2;
    const std::int32_t no_change = plan.sliding > width ? plan.sliding - width : 0;
    box_reset(state);
    std::int32_t forward = 0;
    for (std::int32_t index = 0; index < count; ++index) {
        const std::uint32_t sum = box_step(state, source[static_cast<std::size_t>(index) * step]);
        out[static_cast<std::size_t>(forward) * out_step] = final_scale(plan, sum);
        ++forward;
    }
    for (std::int32_t index = 0; index < no_change; ++index) {
        const std::uint32_t sum = box_step(state, 0U);
        out[static_cast<std::size_t>(forward) * out_step] = final_scale(plan, sum);
        ++forward;
    }
    box_reset(state);
    std::int32_t reverse = out_count;
    std::int32_t at = count;
    while (reverse > forward) {
        --reverse;
        --at;
        const std::uint32_t sum = box_step(state, source[static_cast<std::size_t>(at) * step]);
        out[static_cast<std::size_t>(reverse) * out_step] = final_scale(plan, sum);
    }
}

void large_blur(const Mask& source, const double sigma, const Mask& out, std::uint8_t* const transposed,
                std::uint32_t* const buffer) noexcept {
    const BoxPlan plan = box_plan(sigma);
    const std::int32_t width = source.bounds.width();
    const std::int32_t height = source.bounds.height();
    const std::int32_t out_width = out.bounds.width();
    const std::int32_t out_height = out.bounds.height();
    // Horizontally, each row into a column of the transposed buffer.
    for (std::int32_t row = 0; row < height; ++row) {
        box_line(plan, width, buffer, source.pixels + static_cast<std::size_t>(row) * static_cast<std::size_t>(width),
                 width, 1U, transposed + row, static_cast<std::size_t>(height), out_width);
    }
    // Vertically, each transposed row back into a column.
    for (std::int32_t row = 0; row < out_width; ++row) {
        box_line(plan, height, buffer, transposed + static_cast<std::size_t>(row) * static_cast<std::size_t>(height),
                 height, 1U, out.pixels + row, static_cast<std::size_t>(out_width), out_height);
    }
}

// SkBlurMask::BoxBlur's margin for `sigma` (already through
// computeXformedSigma), or nothing when the filter gives no blur.
[[nodiscard]] std::optional<std::int32_t> blur_border(const float sigma) noexcept {
    const double pinned = std::clamp(static_cast<double>(sigma), 0.0, largest_filter_sigma);
    if (pinned < no_blur_sigma) return std::nullopt;
    if (pinned < 2.0) return gauss_factors(pinned).radius;
    return box_plan(pinned).border;
}

// SkBlurMask::BoxBlur of `source` into `out` (its bounds the source's grown by
// the border).
void box_blur(const Mask& source, const float sigma, const Mask& out, ShadowScratch& scratch) noexcept {
    const double pinned = std::clamp(static_cast<double>(sigma), 0.0, largest_filter_sigma);
    if (pinned < 2.0) {
        small_blur(source, pinned, out, ShadowAccess::row(scratch));
    } else {
        large_blur(source, pinned, out, ShadowAccess::transposed(scratch), ShadowAccess::sums(scratch));
    }
}

// ---- SkBlurMask::BlurRect ----------------------------------------------------

[[nodiscard]] float gaussian_integral(const float x) noexcept {
    if (x > 1.5F) return 0.0F;
    if (x < -1.5F) return 1.0F;
    const float x2 = x * x;
    const float x3 = x2 * x;
    if (x > 0.5F) return 0.5625F - (x3 / 6.0F - 3.0F * x2 * 0.25F + 1.125F * x);
    if (x > -0.5F) return 0.5F - (0.75F * x - x3 / 3.0F);
    return 0.4375F + (-x3 / 6.0F - 3.0F * x2 * 0.25F - 1.125F * x);
}

// sk_float_ceil2int and sk_float_round2int: the callers' values are within
// nine_patch_limit or largest_sigma, so they fit 32 bits.
[[nodiscard]] std::int32_t ceil_to_int(const float value) noexcept {
    return static_cast<std::int32_t>(std::ceil(value));
}

[[nodiscard]] std::int32_t round_to_int(const float value) noexcept {
    return static_cast<std::int32_t>(std::floor(value + 0.5F));
}

// The rectangle blur's profile size and pad.
[[nodiscard]] std::int32_t profile_size_of(const float sigma) noexcept {
    return ceil_to_int(6.0F * sigma);
}

void blur_profile(std::uint8_t* const profile, const std::int32_t size, const float sigma) noexcept {
    const std::int32_t centre = size >> 1;
    const float inverse = 1.F / (2.0F * sigma);
    profile[0] = 255;
    for (std::int32_t x = 1; x < size; ++x) {
        const float scaled = (static_cast<float>(centre - x) - .5F) * inverse;
        const float integral = gaussian_integral(scaled);
        profile[x] = static_cast<std::uint8_t>(255 - static_cast<std::uint8_t>(255.F * integral));
    }
}

[[nodiscard]] std::uint8_t profile_lookup(const std::uint8_t* const profile, const std::int32_t at,
                                          const std::int32_t blurred, const std::int32_t sharp) noexcept {
    const std::int32_t centre = blurred / 2;
    const std::int32_t delta = at - centre;
    const std::int32_t distance = 2 * delta + ((blurred & 1) == 0 ? 1 : 0);
    const std::int32_t absolute = distance < 0 ? -distance : distance;
    const std::int32_t dx = absolute - sharp;
    const std::int32_t offset = dx > 0 ? dx / 2 : 0;
    return profile[offset];
}

// `width` is a mask side (an SkIRect's, so at most INT32_MAX): it and the
// profile size go back to 32-bit signed exactly.
void blurred_scanline(std::uint8_t* const pixels, const std::uint8_t* const profile, const std::uint32_t width,
                      const float sigma) noexcept {
    const std::uint32_t profile_size = static_cast<std::uint32_t>(profile_size_of(sigma));
    if (width < profile_size) {
        const std::int64_t narrow_centre = static_cast<std::int64_t>(profile_size & ~1U) - 1;
        const std::int64_t narrow_extent = static_cast<std::int64_t>(width) - profile_size - narrow_centre;
        for (std::uint32_t x = 0U; x < width; ++x) {
            const std::int64_t distance = 2 * static_cast<std::int64_t>(x) + 1 - static_cast<std::int64_t>(width);
            const std::int64_t absolute = distance < 0 ? -distance : distance;
            const std::int64_t offset = (absolute - narrow_extent) / 2;
            pixels[x] = profile[std::clamp<std::int64_t>(offset, 0, static_cast<std::int64_t>(profile_size) - 1)];
        }
        return;
    }
    const std::uint32_t sharp_width = width - profile_size;
    const std::int32_t centre = static_cast<std::int32_t>(profile_size & ~1U) - 1;
    const std::int32_t sharp_extent = static_cast<std::int32_t>(sharp_width) - centre;
    if (profile_size <= sharp_width) {
        for (std::uint32_t x = 0U; x < width; ++x) {
            pixels[x] = profile_lookup(profile, static_cast<std::int32_t>(x), static_cast<std::int32_t>(width),
                                       sharp_extent);
        }
        return;
    }
    const float span = static_cast<float>(sharp_width) / (2.0F * sigma);
    for (std::uint32_t x = 0U; x < width; ++x) {
        const float position = 1.5F - (static_cast<float>(x) + .5F) / (2.0F * sigma);
        const float coverage = 255.0F * (gaussian_integral(position) - gaussian_integral(position + span));
        pixels[x] = static_cast<std::uint8_t>(coverage);
    }
}

// BlurRect's bounds for `rect`.
[[nodiscard]] SkIRect blur_rect_bounds(const SkRect& rect, const float sigma) noexcept {
    const std::int32_t pad = profile_size_of(sigma) / 2;
    const float padding = static_cast<float>(pad);
    return SkIRect::MakeLTRB(round_to_int(rect.fLeft - padding), round_to_int(rect.fTop - padding),
                             round_to_int(rect.fRight + padding), round_to_int(rect.fBottom + padding));
}

// BlurRect's image into `out` (its bounds blur_rect_bounds), using `line`
// for the profile and the two scanlines (profile size + width + height
// bytes).
void blur_rect(const float sigma, const Mask& out, std::uint8_t* const line) noexcept {
    // The caller sized `out` by blur_rect_bounds: its sides are not negative.
    const std::int32_t size = profile_size_of(sigma);
    const std::int32_t width = out.bounds.width();
    const std::int32_t height = out.bounds.height();
    std::uint8_t* const profile = line;
    std::uint8_t* const horizontal = line + size;
    std::uint8_t* const vertical = horizontal + width;
    blur_profile(profile, size, sigma);
    blurred_scanline(horizontal, profile, static_cast<std::uint32_t>(width), sigma);
    blurred_scanline(vertical, profile, static_cast<std::uint32_t>(height), sigma);
    for (std::int32_t y = 0; y < height; ++y) {
        std::uint8_t* const row = out.pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
        for (std::int32_t x = 0; x < width; ++x) row[x] = mul_div_255_round(horizontal[x], vertical[y]);
    }
}

// ---- coverage of a shape -------------------------------------------------------

// The generator's coverage over `area` copied into `out` (rows area.width()
// apart), zero where it wrote nothing. False when the generator refused.
[[nodiscard]] bool keep_coverage(const kernels::GeneratorStatus status, const kernels::CoverageScratch& coverage,
                                 const SkIRect& area, std::uint8_t* const out) noexcept {
    const std::size_t width = static_cast<std::size_t>(area.width());
    std::memset(out, 0, area_of(area));
    if (status == kernels::GeneratorStatus::nothing) return true;
    if (status != kernels::GeneratorStatus::written) return false;
    const kernels::CoverageView view = coverage.view();
    for (std::int32_t row = 0; row < view.height; ++row) {
        const std::int64_t y = static_cast<std::int64_t>(view.top) + row - area.top();
        const std::int64_t x = static_cast<std::int64_t>(view.left) - area.left();
        if (y < 0 || y >= area.height() || x < 0 || x + view.width > area.width()) return false;
        std::memcpy(out + static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x),
                    view.pixels.data() + static_cast<std::size_t>(row) * view.row_bytes,
                    static_cast<std::size_t>(view.width));
    }
    return true;
}

[[nodiscard]] bool rrect_into(const SkRRect& shape, const SkIRect& area, std::uint8_t* const out,
                              ShadowScratch& scratch) noexcept {
    kernels::CoverageScratch& coverage = ShadowAccess::coverage(scratch);
    const kernels::GeneratorStatus status =
        kernels::rrect_coverage(kernels::identity_map(), shape, kernels::Edges::antialiased, area, coverage);
    return keep_coverage(status, coverage, area, out);
}

[[nodiscard]] bool path_into(const SkPath& path, const SkIRect& area, std::uint8_t* const out,
                             ShadowScratch& scratch) noexcept {
    kernels::CoverageScratch& coverage = ShadowAccess::coverage(scratch);
    const kernels::MappedPath device = kernels::device_path(kernels::identity_map(), path, coverage);
    if (device.status != kernels::GeneratorStatus::written) return keep_coverage(device.status, coverage, area, out);
    const kernels::GeneratorStatus status =
        kernels::path_coverage(device.path, kernels::Edges::antialiased, area, coverage);
    return keep_coverage(status, coverage, area, out);
}

// SkAnalyticEdge's 16.16 of a device coordinate, through its 1/256 (dot6 of
// a quarter pixel, shifted up).
[[nodiscard]] std::int32_t square_edge(const float value) noexcept {
    const std::int32_t dot6 = static_cast<std::int32_t>(value * 4.0F * 64.0F);
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(dot6) << 10U) >> 2;
}

// SnapY: a 16.16 coordinate to the nearest quarter pixel.
[[nodiscard]] std::int32_t square_snap_y(const std::int32_t y) noexcept {
    return static_cast<std::int32_t>(((static_cast<std::uint32_t>(y) + (0x10000U >> 3U)) >> 14U) << 14U);
}

// fixed_to_alpha: a 16.16 fraction times 255, rounded.
[[nodiscard]] std::uint8_t square_alpha(const std::int32_t fraction) noexcept {
    return static_cast<std::uint8_t>((255 * fraction + 0x8000) >> 16);
}

// SkFixedMul.
[[nodiscard]] std::int32_t square_multiply(const std::int32_t a, const std::int32_t b) noexcept {
    return static_cast<std::int32_t>((static_cast<std::int64_t>(a) * b) >> 16);
}

// The square clip's coverage plane over `area` and its columns: whole
// columns from full_left to full_right, partial ones beside them.
struct SquareClipPlane final {
    SkIRect area{};
    std::uint8_t* out{};
    std::int32_t left{};
    std::int32_t right{};
    std::int32_t full_left{};
    std::int32_t full_right{};
    std::int32_t partial_left{};
    std::int32_t partial_right{};
};

void square_put(const SquareClipPlane& plane, const std::int32_t x, const std::int32_t y,
                const std::uint8_t value) noexcept {
    const SkIRect& area = plane.area;
    if (x < area.left() || x >= area.right() || y < area.top() || y >= area.bottom()) return;
    plane.out[static_cast<std::size_t>(y - area.top()) * static_cast<std::size_t>(area.width()) +
              static_cast<std::size_t>(x - area.left())] = value;
}

// One row of the clip, covered `height` (16.16) of a pixel down.
void square_row(const SquareClipPlane& plane, const std::int32_t y, const std::int32_t height) noexcept {
    if (plane.full_right >= plane.full_left) {
        if (plane.partial_left > 0) {
            square_put(plane, plane.full_left - 1, y, square_alpha(square_multiply(height, plane.partial_left)));
        }
        for (std::int32_t x = plane.full_left; x < plane.full_right; ++x) square_put(plane, x, y, square_alpha(height));
        if (plane.partial_right > 0) {
            square_put(plane, plane.full_right, y, square_alpha(square_multiply(height, plane.partial_right)));
        }
    } else {
        square_put(plane, plane.full_left - 1, y, square_alpha(square_multiply(height, plane.right - plane.left)));
    }
}

// The coverage SkAAClip holds for an antialiased clipRect of `rect` (device
// pixels) over `area`: the rectangle's path filled by the analytic scan
// converter for the clip (SkScan_AAAPath.cpp's aaa_walk_convex_edges, the
// branch for two upright edges): each edge in 1/256 of a pixel
// (SkAnalyticEdge::setLine), the top and bottom snapped to a quarter
// (SnapY), a partial row or column covered by its fraction times 255
// rounded (fixed_to_alpha), a corner by the fractions' product.
void square_clip_into(const SkRect& rect, const SkIRect& area, std::uint8_t* const out) noexcept {
    std::memset(out, 0, area_of(area));
    SquareClipPlane plane{};
    plane.area = area;
    plane.out = out;
    plane.left = std::max(square_edge(rect.fLeft), area.left() * 65536);
    plane.right = std::min(square_edge(rect.fRight), area.right() * 65536);
    const std::int32_t top = std::max(square_snap_y(square_edge(rect.fTop)), area.top() * 65536);
    const std::int32_t bottom = std::min(square_snap_y(square_edge(rect.fBottom)), area.bottom() * 65536);
    if (plane.left >= plane.right || top >= bottom) return;
    plane.full_left = (plane.left + 0xFFFF) >> 16;
    plane.full_right = plane.right >> 16;
    plane.partial_left = plane.full_left * 65536 - plane.left;
    plane.partial_right = plane.right - plane.full_right * 65536;
    const std::int32_t full_top = (top + 0xFFFF) >> 16;
    const std::int32_t full_bottom = bottom >> 16;
    std::int32_t partial_top = full_top * 65536 - top;
    std::int32_t partial_bottom = bottom - full_bottom * 65536;
    if (full_top > full_bottom) {
        partial_top -= 65536 - partial_bottom;
        partial_bottom = 0;
    }
    if (partial_top > 0) square_row(plane, full_top - 1, partial_top);
    for (std::int32_t y = full_top; y < full_bottom; ++y) square_row(plane, y, 65536);
    if (partial_bottom > 0) square_row(plane, full_bottom, partial_bottom);
}

// ---- what is blended ----------------------------------------------------------

// A nine-patch as SkMaskFilterDrawNine draws it: `mask` at the origin,
// stretched over `outer` about the mask pixel `centre`; the middle filled
// whole when `fill_centre`.
struct NinePatch final {
    Mask mask{};
    SkIRect outer{};
    std::int32_t centre_x{};
    std::int32_t centre_y{};
    bool fill_centre{};
};

// The coverage blended: a nine-patch, or a plain mask at its bounds.
struct Coverage final {
    bool nine{};
    NinePatch patch{};
    Mask plane{};
    // Inset shadows: the antialiased clip's coverage over `clip_bounds`
    // (rows clip_bounds.width() apart), multiplied in.
    const std::uint8_t* clip{};
    SkIRect clip_bounds{};
};

[[nodiscard]] SkIRect coverage_bounds(const Coverage& coverage) noexcept {
    return coverage.nine ? coverage.patch.outer : coverage.plane.bounds;
}

// Row y of the nine-patch over [left, right), as its pieces place it.
void nine_row(const NinePatch& patch, const std::int32_t y, const std::int32_t left, const std::int32_t right,
              std::uint8_t* const out) noexcept {
    const std::int32_t mask_width = patch.mask.bounds.width();
    const std::int32_t mask_height = patch.mask.bounds.height();
    const std::int32_t cx = patch.centre_x;
    const std::int32_t cy = patch.centre_y;
    const SkIRect& outer = patch.outer;
    const std::int32_t inner_left = outer.left() + cx;
    const std::int32_t inner_top = outer.top() + cy;
    const std::int32_t inner_right = outer.right() + (cx + 1 - mask_width);
    const std::int32_t inner_bottom = outer.bottom() + (cy + 1 - mask_height);
    std::int32_t mask_row = cy;
    bool middle = false;
    if (y < inner_top) {
        mask_row = y - outer.top();
    } else if (y >= inner_bottom) {
        mask_row = mask_height - (outer.bottom() - y);
    } else {
        middle = true;
    }
    const std::uint8_t* const row = patch.mask.pixels + static_cast<std::size_t>(mask_row) *
                                                            static_cast<std::size_t>(mask_width);
    const std::uint8_t filled = patch.fill_centre ? std::uint8_t{255U} : std::uint8_t{0U};
    const std::uint8_t stretched = middle ? filled : row[cx];
    // Each clipped row has at most two unchanged edge strips and
    // one constant interval. Preserve left-edge priority on narrow cuts.
    const std::int32_t start = std::clamp(inner_left, left, right);
    const std::int32_t end = std::clamp(inner_right, start, right);
    if (left < start) {
        std::memcpy(out, row + (left - outer.left()), static_cast<std::size_t>(start - left));
    }
    std::fill(out + (start - left), out + (end - left), stretched);
    if (end < right) {
        const std::int32_t offset = mask_width - (outer.right() - end);
        std::memcpy(out + (end - left), row + offset, static_cast<std::size_t>(right - end));
    }
}

// Where a walk's rows go: blended in `colour` onto `target` under `clip`,
// or, with no target, stored into `mask` (one byte a pixel, rows
// `mask_row_bytes` apart, its first byte at device pixel `mask_box`'s
// top-left).
struct RowSink final {
    const blit::BlitTarget* target{};
    const blit::BlitClip* clip{};
    blit::StraightColour colour{};
    std::uint8_t* mask{};
    std::size_t mask_row_bytes{};
    SkIRect mask_box{};
};

void sink_row(const RowSink& sink, const std::uint8_t* const line, const std::int32_t left, const std::int32_t y,
              const std::int32_t width) noexcept {
    if (sink.target == nullptr) {
        std::memcpy(sink.mask + static_cast<std::size_t>(y - sink.mask_box.top()) * sink.mask_row_bytes +
                        static_cast<std::size_t>(left - sink.mask_box.left()),
                    line, static_cast<std::size_t>(width));
        return;
    }
    blit::CoverageRow row{};
    row.coverage = blit::CoverageSource{std::span<const std::uint8_t>(line, static_cast<std::size_t>(width)),
                                        static_cast<std::uint32_t>(width), 1U, static_cast<std::size_t>(width), left, y};
    row.colour = sink.colour;
    static_cast<void>(blit::blend_coverage(*sink.target, *sink.clip, std::span<const blit::CoverageRow>(&row, 1U)));
}

// Walks `coverage` over the pixels of `limit`, a row at a time into `sink`.
// Rows of one width for a sink: into a mask, each copied at once; into a
// target, gathered in `held` (consecutive rows) and blended together when
// it is full, a row breaks the run, or the walk ends.
struct RowBatch final {
    const RowSink& sink;
    std::span<std::uint8_t> held;
    std::int32_t left{};
    std::int32_t width{};
    std::int32_t top{};
    std::int32_t count{};

    void add(const std::uint8_t* const row, const std::int32_t y) noexcept {
        const std::size_t bytes = static_cast<std::size_t>(width);
        if (sink.target == nullptr || held.size() < bytes) {
            sink_row(sink, row, left, y, width);
            return;
        }
        if (count != 0 && (y != top + count || static_cast<std::size_t>(count + 1) * bytes > held.size())) flush();
        if (count == 0) top = y;
        std::memcpy(held.data() + static_cast<std::size_t>(count) * bytes, row, bytes);
        ++count;
    }

    void flush() noexcept {
        if (count == 0) return;
        const std::size_t bytes = static_cast<std::size_t>(width);
        blit::CoverageRow rows{};
        rows.coverage = blit::CoverageSource{std::span<const std::uint8_t>(held.data(), static_cast<std::size_t>(count) * bytes),
                                             static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(count), bytes,
                                             left, top};
        rows.colour = sink.colour;
        static_cast<void>(blit::blend_coverage(*sink.target, *sink.clip, std::span<const blit::CoverageRow>(&rows, 1U)));
        count = 0;
    }
};

// Rows [top, top + count) of a mask region blended into the sink's target
// as they lie: `first` its top-left byte, rows `row_bytes` apart, `width`
// wide, at device column `left`.
void blend_region(const RowSink& sink, const std::uint8_t* const first, const std::size_t row_bytes,
                  const std::int32_t left, const std::int32_t top, const std::int32_t width,
                  const std::int32_t count) noexcept {
    if (width <= 0 || count <= 0) return;
    const std::size_t bytes = static_cast<std::size_t>(count - 1) * row_bytes + static_cast<std::size_t>(width);
    blit::CoverageRow rows{};
    rows.coverage = blit::CoverageSource{std::span<const std::uint8_t>(first, bytes), static_cast<std::uint32_t>(width),
                                         static_cast<std::uint32_t>(count), row_bytes, left, top};
    rows.colour = sink.colour;
    static_cast<void>(blit::blend_coverage(*sink.target, *sink.clip, std::span<const blit::CoverageRow>(&rows, 1U)));
}

// The nine-patch's columns over an area: its left and right strips (mask
// columns `left_column` and `right_column` on), and its stretched middle
// [start, end).
struct NineColumns final {
    std::int32_t left{};
    std::int32_t start{};
    std::int32_t end{};
    std::int32_t right{};
    std::int32_t left_column{};
    std::int32_t right_column{};
    std::int32_t centre_x{};
    std::size_t stride{};
};

// Rows [from, to) of a band above or below the centre rows, mask row
// `first_row` the first one's: the strips as mask regions, the middle one
// value a row (its mask row's centre byte), gathered in `held`.
void nine_band(const RowSink& sink, const NineColumns& columns, const std::uint8_t* const mask,
               const std::int32_t first_row, const std::int32_t from, const std::int32_t to,
               const std::span<std::uint8_t> held, std::uint8_t* const line) noexcept {
    if (from >= to) return;
    const std::uint8_t* const rows = mask + static_cast<std::size_t>(first_row) * columns.stride;
    const std::int32_t count = to - from;
    blend_region(sink, rows + columns.left_column, columns.stride, columns.left, from, columns.start - columns.left,
                 count);
    blend_region(sink, rows + columns.right_column, columns.stride, columns.end, from, columns.right - columns.end,
                 count);
    const std::int32_t middle_width = columns.end - columns.start;
    if (middle_width <= 0) return;
    const std::size_t bytes = static_cast<std::size_t>(middle_width);
    const std::size_t centre = static_cast<std::size_t>(columns.centre_x);
    if (held.size() < bytes) {
        // No room to gather: a row at a time from the scratch row.
        for (std::int32_t row = 0; row < count; ++row) {
            std::memset(line, rows[static_cast<std::size_t>(row) * columns.stride + centre], bytes);
            blend_region(sink, line, bytes, columns.start, from + row, middle_width, 1);
        }
        return;
    }
    const std::int32_t per_call = static_cast<std::int32_t>(held.size() / bytes);
    for (std::int32_t y = from; y < to; y += per_call) {
        const std::int32_t gathered = std::min(per_call, to - y);
        for (std::int32_t row = 0; row < gathered; ++row) {
            const std::uint8_t value = rows[static_cast<std::size_t>(y + row - from) * columns.stride + centre];
            std::memset(held.data() + static_cast<std::size_t>(row) * bytes, value, bytes);
        }
        blend_region(sink, held.data(), bytes, columns.start, y, middle_width, gathered);
    }
}

// The centre rows [from, to) of one strip, `width` wide at column `at`:
// the centre mask row's bytes `source`, the one row gathered as many times
// as `held` holds and blended.
void nine_strip(const RowSink& sink, const std::uint8_t* const source, const std::int32_t at, const std::int32_t width,
                const std::int32_t from, const std::int32_t to, const std::span<std::uint8_t> held) noexcept {
    if (width <= 0 || from >= to) return;
    const std::size_t bytes = static_cast<std::size_t>(width);
    if (held.size() < bytes) {
        for (std::int32_t y = from; y < to; ++y) blend_region(sink, source, bytes, at, y, width, 1);
        return;
    }
    const std::int32_t fill = std::min(static_cast<std::int32_t>(held.size() / bytes), to - from);
    for (std::int32_t row = 0; row < fill; ++row) {
        std::memcpy(held.data() + static_cast<std::size_t>(row) * bytes, source, bytes);
    }
    for (std::int32_t y = from; y < to; y += fill) blend_region(sink, held.data(), bytes, at, y, width, std::min(fill, to - y));
}

// The nine-patch over `area` blended piece by piece straight from its mask
// (no clip, into a target): the bands above and below the centre rows take
// their corner strips as mask regions and their stretched middles one
// value a row; the centre rows take the centre row's strips (gathered, the
// one row repeated) and their middle as a colour when it is filled. Each
// pixel is nine_row's, blended as walk blends it.
void nine_direct(const RowSink& sink, const NinePatch& patch, const SkIRect& area, ShadowScratch& scratch) noexcept {
    const std::int32_t mask_width = patch.mask.bounds.width();
    const std::int32_t mask_height = patch.mask.bounds.height();
    const SkIRect& outer = patch.outer;
    const std::int32_t inner_left = outer.left() + patch.centre_x;
    const std::int32_t inner_top = outer.top() + patch.centre_y;
    const std::int32_t inner_right = outer.right() + (patch.centre_x + 1 - mask_width);
    const std::int32_t inner_bottom = outer.bottom() + (patch.centre_y + 1 - mask_height);
    NineColumns columns{};
    columns.left = area.left();
    columns.right = area.right();
    columns.start = std::clamp(inner_left, columns.left, columns.right);
    columns.end = std::clamp(inner_right, columns.start, columns.right);
    columns.left_column = columns.left - outer.left();
    columns.right_column = mask_width - (outer.right() - columns.end);
    columns.centre_x = patch.centre_x;
    columns.stride = static_cast<std::size_t>(mask_width);
    // nine_row's order: a row above inner_top is the top band's, else one
    // at or below inner_bottom the bottom band's, else a centre row.
    const std::int32_t top_end = std::clamp(inner_top, area.top(), area.bottom());
    const std::int32_t bottom_start = std::clamp(inner_bottom, top_end, area.bottom());
    const std::span<std::uint8_t> held = ShadowAccess::rows(scratch);
    std::uint8_t* const line = ShadowAccess::row(scratch);
    nine_band(sink, columns, patch.mask.pixels, area.top() - outer.top(), area.top(), top_end, held, line);
    nine_band(sink, columns, patch.mask.pixels, mask_height - (outer.bottom() - bottom_start), bottom_start,
              area.bottom(), held, line);
    if (top_end >= bottom_start) return;
    const std::uint8_t* const centre = patch.mask.pixels + static_cast<std::size_t>(patch.centre_y) * columns.stride;
    nine_strip(sink, centre + columns.left_column, columns.left, columns.start - columns.left, top_end, bottom_start,
               held);
    nine_strip(sink, centre + columns.right_column, columns.end, columns.right - columns.end, top_end, bottom_start,
               held);
    if (columns.end > columns.start && patch.fill_centre) {
        // A middle of coverage 255: blend_colour, blend_coverage's bytes at
        // a coverage of 255.
        const blit::ColourRow row{blit::PixelRect{columns.start, top_end, columns.end, bottom_start}, sink.colour};
        static_cast<void>(blit::blend_colour(*sink.target, *sink.clip, std::span<const blit::ColourRow>(&row, 1U)));
    }
}

ShadowStatus walk(const RowSink& sink, const SkIRect& limit, const Coverage& coverage,
                  ShadowScratch& scratch) noexcept {
    SkIRect area = coverage_bounds(coverage);
    if (!area.intersect(limit)) return ShadowStatus::nothing;
    if (coverage.clip != nullptr && !area.intersect(coverage.clip_bounds)) return ShadowStatus::nothing;
    const std::int32_t width = area.width();
    if (sink.target != nullptr && coverage.clip == nullptr) {
        if (coverage.nine) {
            nine_direct(sink, coverage.patch, area, scratch);
            return ShadowStatus::drawn;
        }
        // A plain mask: its rows over the area blended as they lie.
        const Mask& plane = coverage.plane;
        const std::size_t stride = static_cast<std::size_t>(plane.bounds.width());
        const std::uint8_t* const first =
            plane.pixels + static_cast<std::size_t>(area.top() - plane.bounds.top()) * stride +
            static_cast<std::size_t>(area.left() - plane.bounds.left());
        blend_region(sink, first, stride, area.left(), area.top(), width, area.height());
        return ShadowStatus::drawn;
    }
    // A centre row of a nine-patch repeats vertically. Keep the first
    // one only when no inset clip modifies it. The sink reads it whole.
    const bool repeat = coverage.nine && coverage.clip == nullptr;
    const std::int32_t first = repeat ? std::max(area.top(), coverage.patch.outer.top() +
                                                   coverage.patch.centre_y) : area.bottom();
    const std::int32_t end = repeat ? coverage.patch.outer.bottom() +
        (coverage.patch.centre_y + 1 - coverage.patch.mask.bounds.height()) : area.bottom();
    std::uint8_t* const line = ShadowAccess::row(scratch);
    // Into a target, the rows are gathered and blended together, as many
    // as the scratch holds a call: a blend per row paid its fixed costs
    // (the clip's interior, the colour's operands) once per row.
    RowBatch batch{sink, ShadowAccess::rows(scratch), area.left(), width};
    for (std::int32_t y = area.top(); y < area.bottom(); ++y) {
        if (coverage.nine) {
            if (y <= first || y >= end) {
                nine_row(coverage.patch, y, area.left(), area.right(), line);
            }
        } else {
            const Mask& plane = coverage.plane;
            const std::uint8_t* const source = plane.pixels +
                static_cast<std::size_t>(y - plane.bounds.top()) * static_cast<std::size_t>(plane.bounds.width()) +
                static_cast<std::size_t>(area.left() - plane.bounds.left());
            if (coverage.clip == nullptr) {
                batch.add(source, y);
                continue;
            }
            std::memcpy(line, source, static_cast<std::size_t>(width));
        }
        if (coverage.clip != nullptr) {
            const std::uint8_t* const clip_row =
                coverage.clip +
                static_cast<std::size_t>(y - coverage.clip_bounds.top()) *
                    static_cast<std::size_t>(coverage.clip_bounds.width()) +
                static_cast<std::size_t>(area.left() - coverage.clip_bounds.left());
            for (std::int32_t x = 0; x < width; ++x) line[x] = mul_div_255_round(line[x], clip_row[x]);
        }
        batch.add(line, y);
    }
    batch.flush();
    return ShadowStatus::drawn;
}

// ---- the routes ----------------------------------------------------------------

enum class Route : std::uint8_t { made, too_small, unimplemented, refused };

// filterRectsToNine for one rectangle (fill the centre) or two nested ones.
Route rects_nine(const std::span<const SkRect> rects, const float sigma, NinePatch& patch, ShadowScratch& scratch) {
    const SkRect& outside = rects[0];
    if (!outside.isFinite() || outside.fLeft < -nine_patch_limit || outside.fTop < -nine_patch_limit ||
        outside.fRight > nine_patch_limit || outside.fBottom > nine_patch_limit ||
        outside.width() > nine_patch_limit || outside.height() > nine_patch_limit) {
        return Route::unimplemented;
    }
    const SkIRect source_bounds = outside.roundOut();
    SkIRect out_bounds{};
    if (rects.size() == 1U) {
        if (!(sigma > 0.0F) || outside.isEmpty() || profile_size_of(sigma) <= 0) return Route::refused;
        out_bounds = blur_rect_bounds(outside, sigma);
    } else {
        const std::optional<std::int32_t> border = blur_border(sigma);
        if (!border) return Route::refused;
        out_bounds = source_bounds.makeOutset(*border, *border);
    }
    std::int32_t small_width = out_bounds.width() - source_bounds.width() + 2;
    std::int32_t small_height = out_bounds.height() - source_bounds.height() + 2;
    SkIRect inner{};
    if (rects.size() == 1U) {
        inner = source_bounds;
        patch.centre_x = small_width;
        patch.centre_y = small_height;
    } else {
        rects[1].roundIn(&inner);
        patch.centre_x = small_width + (inner.left() - source_bounds.left());
        patch.centre_y = small_height + (inner.top() - source_bounds.top());
    }
    small_width += 1;
    small_height += 1;
    const float dx = static_cast<float>(inner.width() - small_width);
    const float dy = static_cast<float>(inner.height() - small_height);
    if (dx < 0 || dy < 0) return Route::unimplemented;
    std::array<SkRect, 2> small{};
    small[0].setLTRB(outside.left(), outside.top(), outside.right() - dx, outside.bottom() - dy);
    if (small[0].width() < 2 || small[0].height() < 2) return Route::unimplemented;
    if (rects.size() == 2U) {
        small[1].setLTRB(rects[1].left(), rects[1].top(), rects[1].right() - dx, rects[1].bottom() - dy);
    }
    patch.outer = out_bounds;
    patch.fill_centre = rects.size() == 1U;
    if (rects.size() == 1U) {
        const SkIRect mask_bounds = blur_rect_bounds(small[0], sigma);
        const std::size_t line_bytes = static_cast<std::size_t>(profile_size_of(sigma)) +
                                       static_cast<std::size_t>(mask_bounds.width() + mask_bounds.height());
        if (!ShadowAccess::fits(scratch, area_of(mask_bounds),
                                static_cast<std::int32_t>(std::max<std::size_t>(line_bytes,
                                                                                static_cast<std::size_t>(side_of(out_bounds)))))) {
            return Route::too_small;
        }
        patch.mask = Mask{ShadowAccess::blurred(scratch), SkIRect::MakeWH(mask_bounds.width(), mask_bounds.height())};
        blur_rect(sigma, Mask{patch.mask.pixels, mask_bounds}, ShadowAccess::row(scratch));
        return Route::made;
    }
    // Two rectangles: drawn even-odd into a mask, then box blurred.
    const SkIRect drawn = small[0].roundOut();
    const std::int32_t border = *blur_border(sigma);
    const SkIRect blurred = drawn.makeOutset(border, border);
    if (!ShadowAccess::fits(scratch, std::max(area_of(blurred), extent(blurred.width64()) * extent(drawn.height64())),
                            std::max(side_of(blurred), side_of(out_bounds)))) {
        return Route::too_small;
    }
    SkPathBuilder builder(SkPathFillType::kEvenOdd);
    builder.addRect(small[0]);
    builder.addRect(small[1]);
    const SkPath path = builder.detach();
    std::uint8_t* const source = ShadowAccess::source(scratch);
    if (!path_into(path, drawn, source, scratch)) return Route::refused;
    box_blur(Mask{source, drawn}, sigma, Mask{ShadowAccess::blurred(scratch), blurred}, scratch);
    patch.mask = Mask{ShadowAccess::blurred(scratch), SkIRect::MakeWH(blurred.width(), blurred.height())};
    return Route::made;
}

// filterRRectToNine.
Route rrect_nine(const SkRRect& shape, const float sigma, NinePatch& patch, ShadowScratch& scratch) {
    if (shape.isOval() || shape.isEmpty()) return Route::unimplemented;
    const SkRect& rect = shape.rect();
    if (!rect.isFinite() || rect.fLeft < -nine_patch_limit || rect.fTop < -nine_patch_limit ||
        rect.fRight > nine_patch_limit || rect.fBottom > nine_patch_limit || rect.width() > nine_patch_limit ||
        rect.height() > nine_patch_limit) {
        return Route::unimplemented;
    }
    const std::optional<std::int32_t> border = blur_border(sigma);
    if (!border) return Route::refused;
    const std::int32_t margin = *border;
    const SkIRect out_bounds = rect.roundOut().makeOutset(margin, margin);
    const SkVector upper_left = shape.radii(SkRRect::kUpperLeft_Corner);
    const SkVector upper_right = shape.radii(SkRRect::kUpperRight_Corner);
    const SkVector lower_right = shape.radii(SkRRect::kLowerRight_Corner);
    const SkVector lower_left = shape.radii(SkRRect::kLowerLeft_Corner);
    const std::int32_t left = ceil_to_int(std::max(upper_left.fX, lower_left.fX)) + margin;
    const std::int32_t right = ceil_to_int(std::max(upper_right.fX, lower_right.fX)) + margin;
    const std::int32_t small_width = left + right + 1;
    if (static_cast<float>(small_width) >= rect.width()) return Route::unimplemented;
    const std::int32_t top = ceil_to_int(std::max(upper_left.fY, upper_right.fY)) + margin;
    const std::int32_t bottom = ceil_to_int(std::max(lower_left.fY, lower_right.fY)) + margin;
    const std::int32_t small_height = top + bottom + 1;
    if (static_cast<float>(small_height) >= rect.height()) return Route::unimplemented;
    SkRRect small{};
    const std::array<SkVector, 4> radii{upper_left, upper_right, lower_right, lower_left};
    small.setRectRadii(SkRect::MakeWH(static_cast<float>(small_width), static_cast<float>(small_height)),
                       radii.data());
    const SkIRect drawn = small.rect().roundOut();
    const SkIRect blurred = drawn.makeOutset(margin, margin);
    if (!ShadowAccess::fits(scratch, std::max(area_of(blurred), extent(blurred.width64()) * extent(drawn.height64())),
                            std::max(side_of(blurred), side_of(out_bounds)))) {
        return Route::too_small;
    }
    std::uint8_t* const source = ShadowAccess::source(scratch);
    if (!rrect_into(small, drawn, source, scratch)) return Route::refused;
    box_blur(Mask{source, drawn}, sigma, Mask{ShadowAccess::blurred(scratch), blurred}, scratch);
    patch.mask = Mask{ShadowAccess::blurred(scratch), SkIRect::MakeWH(blurred.width(), blurred.height())};
    patch.outer = out_bounds;
    patch.centre_x = margin + left;
    patch.centre_y = margin + top;
    patch.fill_centre = true;
    return Route::made;
}

// DrawToMask then filterMask: the path's coverage over its bounds (within
// the clip's grown by the margin), blurred.
Route whole_mask(const SkPath& path, const SkRect& path_bounds, const SkIRect& clip_bounds, const float sigma,
                 Mask& plane, ShadowScratch& scratch) {
    const std::optional<std::int32_t> border = blur_border(sigma);
    if (!border) return Route::refused;
    SkIRect drawn = path_bounds.makeOutset(0.5F, 0.5F).roundOut();
    const std::int32_t reach = std::min(*border, largest_clip_margin);
    if (!drawn.intersect(clip_bounds.makeOutset(reach, reach))) return Route::refused;
    const SkIRect blurred = drawn.makeOutset(*border, *border);
    if (!ShadowAccess::fits(scratch, std::max(area_of(blurred), extent(blurred.width64()) * extent(drawn.height64())),
                            side_of(blurred))) {
        return Route::too_small;
    }
    std::uint8_t* const source = ShadowAccess::source(scratch);
    if (!path_into(path, drawn, source, scratch)) return Route::refused;
    plane = Mask{ShadowAccess::blurred(scratch), blurred};
    box_blur(Mask{source, drawn}, sigma, plane, scratch);
    return Route::made;
}

[[nodiscard]] bool valid_clip(const blit::BlitClip& clip) noexcept {
    if (!clip.mask.has_value()) return true;
    const blit::CoverageClipView& mask = *clip.mask;
    return mask.coverage.size() >= static_cast<std::size_t>(mask.width) * mask.height;
}

// The pixels a draw may touch: the target within the clip's bounds.
// Whether a device edge lies within an eighth of a pixel of a whole one
// (SkRasterClip.cpp's nearly_integral).
[[nodiscard]] bool nearly_integral(const float edge) noexcept {
    constexpr float domain = 0.25F;
    const float shifted = edge + domain * 0.5F;
    return shifted - std::floor(shifted) < domain;
}

[[nodiscard]] std::optional<SkIRect> drawn_limit(const blit::BlitTarget& target, const SkIRect& clip_bounds) noexcept {
    SkIRect limit = SkIRect::MakeWH(static_cast<std::int32_t>(target.width), static_cast<std::int32_t>(target.height));
    if (!limit.intersect(clip_bounds)) return std::nullopt;
    return limit;
}

} // namespace

std::int32_t box_blur_margin(const float sigma) noexcept {
    const std::optional<std::int32_t> border = blur_border(std::min(sigma, largest_sigma));
    return border ? *border : 0;
}

namespace {

// An outer shadow's coverage within `limit` (the pixels it may reach),
// walked into `sink`.
ShadowStatus outer_walk(const RowSink& sink, const SkIRect& limit, const OuterShadow& shadow,
                        ShadowScratch& scratch) noexcept {
    const float sigma = std::min(shadow.sigma, largest_sigma);
    Coverage coverage{};
    Route route = Route::unimplemented;
    if (shadow.shape.isRect()) {
        const SkRect rect = shadow.shape.rect();
        route = rects_nine(std::span<const SkRect>(&rect, 1U), sigma, coverage.patch, scratch);
    } else {
        route = rrect_nine(shadow.shape, sigma, coverage.patch, scratch);
    }
    coverage.nine = route == Route::made;
    if (route == Route::too_small) return ShadowStatus::scratch_too_small;
    if (route == Route::unimplemented) {
        const SkPath path = SkPath::RRect(shadow.shape);
        route = whole_mask(path, shadow.shape.rect(), limit, sigma, coverage.plane, scratch);
        if (route == Route::too_small) return ShadowStatus::scratch_too_small;
    }
    if (route == Route::refused) {
        // No blur: the shape drawn as it is.
        SkIRect drawn = shadow.shape.rect().roundOut();
        if (!drawn.intersect(limit)) return ShadowStatus::nothing;
        if (!ShadowAccess::fits(scratch, area_of(drawn), side_of(drawn))) return ShadowStatus::scratch_too_small;
        if (!rrect_into(shadow.shape, drawn, ShadowAccess::blurred(scratch), scratch)) return ShadowStatus::invalid;
        coverage.nine = false;
        coverage.plane = Mask{ShadowAccess::blurred(scratch), drawn};
    }
    return walk(sink, limit, coverage, scratch);
}

[[nodiscard]] bool valid_outer(const OuterShadow& shadow) noexcept {
    return std::isfinite(shadow.sigma) && shadow.sigma > 0.0F && shadow.shape.rect().isFinite();
}

// An inset shadow's coverage within `frame_limit`, walked into `sink`.
ShadowStatus inset_walk(const RowSink& sink, const SkIRect& frame_limit, const InsetShadow& shadow,
                        ShadowScratch& scratch) noexcept {
    // The antialiased clip: its bounds and coverage, kept apart from the
    // masks. A clip of square corners is the canvas's clipRect: whole pixels
    // when every edge lies within an eighth of one (SkRasterClip's
    // nearly_integral), else the rectangle's path filled antialiased for the
    // clip (SkAAClip::op, square_clip_into), which differs from a drawn
    // rectangle's coverage.
    const bool square = shadow.clip.isRect();
    const SkRect& clip_rect = shadow.clip.rect();
    const bool whole = square && nearly_integral(clip_rect.fLeft) && nearly_integral(clip_rect.fTop) &&
                       nearly_integral(clip_rect.fRight) && nearly_integral(clip_rect.fBottom);
    SkIRect limit = whole ? clip_rect.round() : clip_rect.roundOut();
    if (shadow.clip.isEmpty() || !limit.intersect(frame_limit)) return ShadowStatus::nothing;
    const float sigma = std::min(shadow.sigma, largest_sigma);
    const std::size_t clip_pixels = area_of(limit);
    if (!ShadowAccess::fits(scratch, clip_pixels, side_of(limit))) return ShadowStatus::scratch_too_small;
    Coverage coverage{};
    // The integer rectangle is already intersected with limit. Multiplying
    // each sample by an extra all-255 plane would leave it unchanged.
    if (!whole) {
        coverage.clip = ShadowAccess::clip(scratch);
        coverage.clip_bounds = limit;
        if (square) {
            square_clip_into(clip_rect, limit, ShadowAccess::clip(scratch));
        } else if (!rrect_into(shadow.clip, limit, ShadowAccess::clip(scratch), scratch)) {
            return ShadowStatus::invalid;
        }
    }
    const bool hole = !shadow.hole.isEmpty();
    Route route = Route::unimplemented;
    if (!hole) {
        route = rects_nine(std::span<const SkRect>(&shadow.outside, 1U), sigma, coverage.patch, scratch);
    } else if (shadow.hole.isRect() && shadow.outside.contains(shadow.hole.rect())) {
        const std::array<SkRect, 2> rects{shadow.outside, shadow.hole.rect()};
        route = rects_nine(std::span<const SkRect>(rects.data(), rects.size()), sigma, coverage.patch, scratch);
    }
    coverage.nine = route == Route::made;
    if (route == Route::too_small) return ShadowStatus::scratch_too_small;
    // The rectangle route has everything it needs. Only the fallback
    // needs the even-odd path, whose construction can allocate.
    if (route == Route::made) { return walk(sink, limit, coverage, scratch); }
    SkPathBuilder builder(SkPathFillType::kEvenOdd);
    builder.addRect(shadow.outside);
    if (hole) { builder.addRRect(shadow.hole); }
    const SkPath path = builder.detach();
    if (route == Route::unimplemented) {
        route = whole_mask(path, shadow.outside, limit, sigma, coverage.plane, scratch);
        if (route == Route::too_small) return ShadowStatus::scratch_too_small;
    }
    if (route == Route::refused) {
        if (!ShadowAccess::fits(scratch, clip_pixels, side_of(limit))) return ShadowStatus::scratch_too_small;
        if (!path_into(path, limit, ShadowAccess::blurred(scratch), scratch)) return ShadowStatus::invalid;
        coverage.nine = false;
        coverage.plane = Mask{ShadowAccess::blurred(scratch), limit};
    }
    return walk(sink, limit, coverage, scratch);
}

[[nodiscard]] bool valid_inset(const InsetShadow& shadow) noexcept {
    return std::isfinite(shadow.sigma) && shadow.sigma > 0.0F && shadow.clip.rect().isFinite() &&
           shadow.hole.rect().isFinite() && shadow.outside.isFinite();
}

// A coverage call's sink over `box`, or none when `out` cannot hold it.
[[nodiscard]] std::optional<RowSink> mask_sink(const SkIRect& box, const std::span<std::uint8_t> out,
                                               const std::size_t row_bytes) noexcept {
    if (box.isEmpty() || box.width() < 0 || box.height() < 0) return std::nullopt;
    const std::size_t width = static_cast<std::size_t>(box.width());
    const std::size_t height = static_cast<std::size_t>(box.height());
    if (row_bytes < width || out.size() < (height - 1U) * row_bytes + width) return std::nullopt;
    RowSink sink{};
    sink.mask = out.data();
    sink.mask_row_bytes = row_bytes;
    sink.mask_box = box;
    return sink;
}

// Clears the coverage `out` over `box` (rows row_bytes apart).
void clear_mask(const SkIRect& box, const std::span<std::uint8_t> out, const std::size_t row_bytes) noexcept {
    for (std::int32_t y = 0; y < box.height(); ++y) {
        std::memset(out.data() + static_cast<std::size_t>(y) * row_bytes, 0, static_cast<std::size_t>(box.width()));
    }
}

} // namespace

ShadowStatus draw_outer_shadow(const blit::BlitTarget& target, const blit::BlitClip& clip, const SkIRect& clip_bounds,
                               const OuterShadow& shadow, ShadowScratch& scratch) noexcept {
    if (!blit::valid_target(target) || !valid_clip(clip) || !valid_outer(shadow)) return ShadowStatus::invalid;
    if (shadow.shape.isEmpty()) return ShadowStatus::nothing;
    const std::optional<SkIRect> limit = drawn_limit(target, clip_bounds);
    if (!limit) return ShadowStatus::nothing;
    RowSink sink{};
    sink.target = &target;
    sink.clip = &clip;
    sink.colour = shadow.colour;
    return outer_walk(sink, *limit, shadow, scratch);
}

ShadowStatus draw_inset_shadow(const blit::BlitTarget& target, const blit::BlitClip& clip, const SkIRect& clip_bounds,
                               const InsetShadow& shadow, ShadowScratch& scratch) noexcept {
    if (!blit::valid_target(target) || !valid_clip(clip) || !valid_inset(shadow)) return ShadowStatus::invalid;
    const std::optional<SkIRect> limit = drawn_limit(target, clip_bounds);
    if (!limit) return ShadowStatus::nothing;
    RowSink sink{};
    sink.target = &target;
    sink.clip = &clip;
    sink.colour = shadow.colour;
    return inset_walk(sink, *limit, shadow, scratch);
}

ShadowStatus outer_shadow_coverage(const SkIRect& box, const OuterShadow& shadow, const std::span<std::uint8_t> out,
                                   const std::size_t row_bytes, ShadowScratch& scratch) noexcept {
    const std::optional<RowSink> sink = mask_sink(box, out, row_bytes);
    if (!sink || !valid_outer(shadow)) return ShadowStatus::invalid;
    if (!ShadowAccess::fits(scratch, 0U, box.width())) return ShadowStatus::scratch_too_small;
    clear_mask(box, out, row_bytes);
    if (shadow.shape.isEmpty()) return ShadowStatus::nothing;
    const ShadowStatus status = outer_walk(*sink, box, shadow, scratch);
    // A walk that ran short of scratch may have written rows: cleared again.
    if (status == ShadowStatus::scratch_too_small || status == ShadowStatus::invalid) clear_mask(box, out, row_bytes);
    return status;
}

ShadowStatus inset_shadow_coverage(const SkIRect& box, const InsetShadow& shadow, const std::span<std::uint8_t> out,
                                   const std::size_t row_bytes, ShadowScratch& scratch) noexcept {
    const std::optional<RowSink> sink = mask_sink(box, out, row_bytes);
    if (!sink || !valid_inset(shadow)) return ShadowStatus::invalid;
    if (!ShadowAccess::fits(scratch, 0U, box.width())) return ShadowStatus::scratch_too_small;
    clear_mask(box, out, row_bytes);
    const ShadowStatus status = inset_walk(*sink, box, shadow, scratch);
    if (status == ShadowStatus::scratch_too_small || status == ShadowStatus::invalid) clear_mask(box, out, row_bytes);
    return status;
}

}  // namespace stx_skia::shadow
